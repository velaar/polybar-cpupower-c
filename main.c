#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sched.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/resource.h>

/*
 * polybar-cpupower-c -- HX370 efficiency metrics
 *
 * License: Beerware.
 *   As long as you retain this notice you can do whatever you want with this
 *   stuff. If we meet some day, and you think this stuff is worth it, you can
 *   buy me a beer in return.  Velaar <v@alamos.link>
 *
 * This build is laser-focused on AMD Ryzen HX370 systems. It deliberately
 * constrains execution to a Zen 5c (efficiency) core, assumes AMD telemetry
 * interfaces, and avoids allocating dynamic memory to minimize its polybar
 * footprint.
 */

#define CACHE_FILE "/tmp/.hx370_metrics_cache"
#define CACHE_MAGIC 0x48583337u
#define MAX_CORES 12
#define AFFINITY_CORE 4
#define ACTIVE_FREQ_THRESHOLD 1400000u
#define MIN_SAMPLE_NS 5000000000ull
#define AMD_VENDOR "AuthenticAMD"

#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define ALWAYS_INLINE __attribute__((always_inline)) inline
#define HOT __attribute__((hot))
#define COLD __attribute__((cold, noinline))
#define PREFETCH(addr) __builtin_prefetch((addr), 0, 3)

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t magic;
    uint8_t max_cores;
    uint8_t _pad0[3];
    char freq_path[MAX_CORES][64];
    char online_path[MAX_CORES][64];
    char temp_input[64];
    char energy_uj[96];
    char fan_rpm[64];
    char fan_pwm[64];
    char fan_pwm_max[64];
    uint64_t last_energy_uj;
    uint64_t last_timestamp_ns;
    uint16_t last_power_centiw;
    uint8_t _pad1[6];
} cache_t;

typedef struct __attribute__((packed, aligned(2))) {
    uint8_t active_cores;
    uint16_t avg_freq_mhz;
    uint16_t power_centiw;
    uint8_t cpu_temp_c;
    uint16_t fan_rpm;
    uint8_t fan_percent;
} metrics_t;

static cache_t g_cache __attribute__((aligned(64)));

static ALWAYS_INLINE uint32_t fast_atou32(const char *s) {
    uint32_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = (v << 3) + (v << 1) + (uint32_t)(*s - '0');
        ++s;
    }
    return v;
}

static ALWAYS_INLINE uint64_t fast_atou64(const char *s) {
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = (v << 3) + (v << 1) + (uint64_t)(*s - '0');
        ++s;
    }
    return v;
}

static ALWAYS_INLINE ssize_t read_text(const char *path, char *buf, size_t len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOATIME);
    if (unlikely(fd < 0)) return -1;
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (unlikely(n <= 0)) return -1;
    buf[n] = '\0';
    return n;
}

static ALWAYS_INLINE uint32_t read_u32_limited(const char *path, uint32_t limit) {
    char buf[32];
    ssize_t n = read_text(path, buf, sizeof(buf));
    if (unlikely(n < 0)) return 0;
    uint32_t v = fast_atou32(buf);
    return likely(v <= limit) ? v : limit;
}

static ALWAYS_INLINE uint64_t read_u64(const char *path) {
    char buf[32];
    ssize_t n = read_text(path, buf, sizeof(buf));
    if (unlikely(n < 0)) return 0;
    return fast_atou64(buf);
}

static COLD void set_low_priority_affinity(void) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(AFFINITY_CORE, &set);
    sched_setaffinity(0, sizeof(set), &set);

    struct sched_param param = { .sched_priority = 0 };
    sched_setscheduler(0, SCHED_IDLE, &param);
    setpriority(PRIO_PROCESS, 0, 19);
}

static COLD int cpu_is_amd(void) {
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (!f) return 0;
    char line[256];
    int ok = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "vendor_id") && strstr(line, AMD_VENDOR)) {
            ok = 1;
            break;
        }
    }
    fclose(f);
    return ok;
}

static COLD void find_hwmon_path(const char *needle, char *out, size_t out_len, const char *leaf) {
    DIR *dir = opendir("/sys/class/hwmon");
    if (!dir) return;

    struct dirent *entry;
    char name_path[256];
    char name_buf[128];

    while ((entry = readdir(dir))) {
        if (entry->d_name[0] == '.') continue;

        snprintf(name_path, sizeof(name_path), "/sys/class/hwmon/%s/name", entry->d_name);
        if (read_text(name_path, name_buf, sizeof(name_buf)) < 0) continue;

        size_t len = strlen(name_buf);
        if (len && name_buf[len - 1] == '\n') name_buf[len - 1] = '\0';

        if (strstr(name_buf, needle)) {
            snprintf(out, out_len, "/sys/class/hwmon/%s/%s", entry->d_name, leaf);
            break;
        }
    }
    closedir(dir);
}

static COLD void find_powercap_energy(char *out, size_t len) {
    DIR *dir = opendir("/sys/class/powercap");
    if (!dir) return;

    struct dirent *entry;
    char candidate[256];

    while ((entry = readdir(dir))) {
        if (entry->d_name[0] == '.') continue;

        snprintf(candidate, sizeof(candidate), "/sys/class/powercap/%s/energy_uj", entry->d_name);
        if (access(candidate, R_OK) == 0) {
            strncpy(out, candidate, len);
            out[len - 1] = '\0';
            break;
        }

        snprintf(candidate, sizeof(candidate), "/sys/class/powercap/%s/", entry->d_name);
        DIR *sub = opendir(candidate);
        if (!sub) continue;

        struct dirent *sub_entry;
        char sub_candidate[384];
        while ((sub_entry = readdir(sub))) {
            if (sub_entry->d_name[0] == '.') continue;
            snprintf(sub_candidate, sizeof(sub_candidate), "%s%s/energy_uj", candidate, sub_entry->d_name);
            if (access(sub_candidate, R_OK) == 0) {
                strncpy(out, sub_candidate, len);
                out[len - 1] = '\0';
                closedir(sub);
                closedir(dir);
                return;
            }
        }
        closedir(sub);
    }
    closedir(dir);
}

static COLD void build_cache(cache_t *c) {
    memset(c, 0, sizeof(*c));
    c->magic = CACHE_MAGIC;

    // Frequency paths
    for (uint8_t i = 0; i < MAX_CORES; ++i) {
        char test[96];
        snprintf(test, sizeof(test), "/sys/devices/system/cpu/cpu%u/cpufreq/scaling_cur_freq", i);
        if (access(test, R_OK) != 0) break;
        strncpy(c->freq_path[i], test, sizeof(c->freq_path[i]));
        c->freq_path[i][sizeof(c->freq_path[i]) - 1] = '\0';

        snprintf(test, sizeof(test), "/sys/devices/system/cpu/cpu%u/online", i);
        if (access(test, R_OK) == 0) {
            strncpy(c->online_path[i], test, sizeof(c->online_path[i]));
            c->online_path[i][sizeof(c->online_path[i]) - 1] = '\0';
        }
        c->max_cores = i + 1;
    }

    find_hwmon_path("k10temp", c->temp_input, sizeof(c->temp_input), "temp1_input");
    find_hwmon_path("gpdfan", c->fan_rpm, sizeof(c->fan_rpm), "fan1_input");
    find_hwmon_path("gpdfan", c->fan_pwm, sizeof(c->fan_pwm), "pwm1");
    find_hwmon_path("gpdfan", c->fan_pwm_max, sizeof(c->fan_pwm_max), "pwm1_max");
    find_powercap_energy(c->energy_uj, sizeof(c->energy_uj));
}

static COLD int load_cache(cache_t *c) {
    int fd = open(CACHE_FILE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, c, sizeof(*c));
    close(fd);
    if (n != (ssize_t)sizeof(*c)) return 0;
    return c->magic == CACHE_MAGIC;
}

static COLD void save_cache(const cache_t *c) {
    int fd = open(CACHE_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    write(fd, c, sizeof(*c));
    close(fd);
}

static HOT void get_cpu_metrics(metrics_t *m) {
    uint32_t total_freq = 0;
    uint8_t active = 0;

    for (uint8_t i = 0; i < g_cache.max_cores; ++i) {
        if (!g_cache.freq_path[i][0]) break;
        if (i > 0 && g_cache.online_path[i][0]) {
            uint32_t online = read_u32_limited(g_cache.online_path[i], 1);
            if (!online) continue;
        }
        uint32_t freq = read_u32_limited(g_cache.freq_path[i], 5100000u);
        if (freq == 0) continue;
        if (freq > ACTIVE_FREQ_THRESHOLD) {
            total_freq += freq;
            ++active;
        }
    }

    m->active_cores = active;
    m->avg_freq_mhz = active ? (uint16_t)(total_freq / (active * 1000u)) : 0;
}

static HOT void get_cpu_temperature(metrics_t *m) {
    if (!g_cache.temp_input[0]) return;
    uint32_t temp_milli = read_u32_limited(g_cache.temp_input, 140000u);
    m->cpu_temp_c = (uint8_t)(temp_milli / 1000u);
}

static HOT void get_cpu_power(metrics_t *m) {
    if (!g_cache.energy_uj[0]) return;

    uint64_t now_energy = read_u64(g_cache.energy_uj);
    if (!now_energy) return;

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;

    if (g_cache.last_energy_uj && g_cache.last_timestamp_ns) {
        uint64_t delta_energy = (now_energy >= g_cache.last_energy_uj)
            ? (now_energy - g_cache.last_energy_uj)
            : 0;
        uint64_t delta_ns = now_ns - g_cache.last_timestamp_ns;

        if (delta_ns >= MIN_SAMPLE_NS && delta_energy > 0) {
            uint64_t centiw = (delta_energy * 100000ull) / delta_ns; // (uj * 1000 / ns) *100
            if (centiw > 99999u) centiw = 99999u;
            g_cache.last_power_centiw = (uint16_t)centiw;
        }
    }

    g_cache.last_energy_uj = now_energy;
    g_cache.last_timestamp_ns = now_ns;
    m->power_centiw = g_cache.last_power_centiw;
}

static HOT void get_fan_metrics(metrics_t *m) {
    if (g_cache.fan_rpm[0]) {
        m->fan_rpm = (uint16_t)read_u32_limited(g_cache.fan_rpm, 8000u);
    }
    if (g_cache.fan_pwm[0] && g_cache.fan_pwm_max[0]) {
        uint32_t pwm = read_u32_limited(g_cache.fan_pwm, 65535u);
        uint32_t pwm_max = read_u32_limited(g_cache.fan_pwm_max, 65535u);
        if (pwm_max > 0) {
            uint32_t percent = (pwm * 100u + pwm_max / 2u) / pwm_max;
            if (percent > 100u) percent = 100u;
            m->fan_percent = (uint8_t)percent;
        }
    }
}

static HOT void collect_metrics(metrics_t *m) {
    memset(m, 0, sizeof(*m));
    get_cpu_metrics(m);
    get_cpu_temperature(m);
    get_cpu_power(m);
    get_fan_metrics(m);
}

static HOT void print_metrics(const metrics_t *m) {
    char buf[160];
    char *p = buf;

    const char cpu_icon[] = "";
    const char fan_icon[] = "󰈐";

    p += sprintf(p, "%s ", cpu_icon);
    if (m->avg_freq_mhz >= 1000u) {
        p += sprintf(p, "%ux%.1fG", m->active_cores, m->avg_freq_mhz / 1000.0);
    } else {
        p += sprintf(p, "%ux%uM", m->active_cores, m->avg_freq_mhz);
    }

    double watts = m->power_centiw / 100.0;
    p += sprintf(p, "@%.2fW %u°C %s %urpm  ", watts, m->cpu_temp_c, fan_icon, m->fan_rpm);
    p += sprintf(p, "[%u%%]", m->fan_percent);

    puts(buf);
}

static COLD void init(void) {
    memset(&g_cache, 0, sizeof(g_cache));
    if (!cpu_is_amd()) {
        fputs("polybar-cpupower-c: AMD Ryzen HX370 only\n", stderr);
        _exit(0);
    }

    set_low_priority_affinity();

    if (!load_cache(&g_cache)) {
        build_cache(&g_cache);
    }
    PREFETCH(&g_cache);
}

int main(void) HOT;
int main(void) {
    init();

    metrics_t metrics;
    collect_metrics(&metrics);
    save_cache(&g_cache);
    print_metrics(&metrics);

    _exit(0);
}
