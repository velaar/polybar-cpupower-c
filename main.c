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
#include <errno.h>
#include <sys/stat.h>
#include <sys/resource.h>

/*
 * polybar-cpupower-c -- HX370 efficiency metrics
 * Fixed version with debug mode
 */

#define CACHE_FILE "/tmp/.hx370_metrics_cache"
#define CACHE_MAGIC 0x48583338u
#define MAX_CORES 12
#define AFFINITY_CORE 4
#define ACTIVE_FREQ_THRESHOLD 1400000u
#define MIN_SAMPLE_NS 5000000000ull
#define AMD_VENDOR "AuthenticAMD"

#define DEBUG_PRINT(...) ((void)0)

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
    uint16_t fan_pwm_max_cached;
    uint8_t flags;
    uint8_t _pad1[3];
} cache_t;

#define CACHE_FLAG_POWER_IS_DIRECT    0x01u
#define CACHE_FLAG_HAS_FAN_PWM_MAX    0x02u
#define CACHE_FLAG_VENDOR_CHECKED     0x04u
#define CACHE_FLAG_VENDOR_IS_AMD      0x08u
#define CACHE_FLAG_SCHED_CONFIGURED   0x10u

typedef struct __attribute__((packed, aligned(2))) {
    uint8_t active_cores;
    uint16_t avg_freq_mhz;
    uint16_t power_centiw;
    uint8_t cpu_temp_c;
    uint16_t fan_rpm;
    uint8_t fan_percent;
} metrics_t;

static cache_t g_cache __attribute__((aligned(64)));

static ALWAYS_INLINE char *append_char(char *p, char c) {
    *p++ = c;
    return p;
}

static ALWAYS_INLINE char *append_str(char *p, const char *s) {
    while (*s) {
        *p++ = *s++;
    }
    return p;
}

static ALWAYS_INLINE char *append_u32(char *p, uint32_t v) {
    char tmp[10];
    char *end = tmp + sizeof(tmp);
    char *cur = end;

    do {
        *(--cur) = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v);

    size_t len = (size_t)(end - cur);
    memcpy(p, cur, len);
    return p + len;
}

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
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (unlikely(fd < 0)) {
        DEBUG_PRINT("  [WARN] Cannot open: %s (errno=%d)\n", path, errno);
        return -1;
    }
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (unlikely(n <= 0)) {
        DEBUG_PRINT("  [WARN] Cannot read: %s (errno=%d)\n", path, errno);
        return -1;
    }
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
    if (sched_setaffinity(0, sizeof(set), &set) == 0) {
        DEBUG_PRINT("[INFO] CPU affinity set to core %d\n", AFFINITY_CORE);
    } else {
        DEBUG_PRINT("[WARN] Failed to set CPU affinity\n");
    }

    struct sched_param param = { .sched_priority = 0 };
    if (sched_setscheduler(0, SCHED_IDLE, &param) == 0) {
        DEBUG_PRINT("[INFO] Scheduler set to SCHED_IDLE\n");
    }
    
    if (setpriority(PRIO_PROCESS, 0, 19) == 0) {
        DEBUG_PRINT("[INFO] Nice value set to 19\n");
    }
}

static COLD int cpu_is_amd(void) {
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (!f) {
        DEBUG_PRINT("[ERROR] Cannot open /proc/cpuinfo\n");
        return 0;
    }
    char line[256];
    int ok = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "vendor_id") && strstr(line, AMD_VENDOR)) {
            ok = 1;
            DEBUG_PRINT("[INFO] AMD CPU detected\n");
            break;
        }
    }
    fclose(f);
    if (!ok) {
        DEBUG_PRINT("[ERROR] Not an AMD CPU\n");
    }
    return ok;
}

static COLD void find_hwmon_path(const char *needle, char *out, size_t out_len, const char *leaf) {
    DIR *dir = opendir("/sys/class/hwmon");
    if (!dir) {
        DEBUG_PRINT("[WARN] Cannot open /sys/class/hwmon\n");
        return;
    }

    struct dirent *entry;
    char name_path[256];
    char name_buf[128];

    DEBUG_PRINT("[INFO] Searching hwmon for '%s'...\n", needle);

    while ((entry = readdir(dir))) {
        if (entry->d_name[0] == '.') continue;

        snprintf(name_path, sizeof(name_path), "/sys/class/hwmon/%s/name", entry->d_name);
        if (read_text(name_path, name_buf, sizeof(name_buf)) < 0) continue;

        size_t len = strlen(name_buf);
        if (len && name_buf[len - 1] == '\n') name_buf[len - 1] = '\0';

        DEBUG_PRINT("  Checking %s: %s\n", entry->d_name, name_buf);

        if (strstr(name_buf, needle)) {
            snprintf(out, out_len, "/sys/class/hwmon/%s/%s", entry->d_name, leaf);
            DEBUG_PRINT("  [OK] Found: %s\n", out);
            break;
        }
    }
    closedir(dir);
}

static COLD void find_gpd_fan(char *rpm_out, size_t rpm_len, char *pwm_out, size_t pwm_len, char *pwm_max_out, size_t pwm_max_len) {
    // Try GPD platform device first (most common on GPD Win devices)
    const char *platform_patterns[] = {
        "/sys/devices/platform/gpd_fan/hwmon/hwmon",
        "/sys/devices/platform/gpd-fan/hwmon/hwmon",
        NULL
    };
    
    DEBUG_PRINT("[INFO] Searching for GPD fan...\n");
    
    for (int i = 0; platform_patterns[i]; i++) {
        char base_path[128];
        snprintf(base_path, sizeof(base_path), "%s", platform_patterns[i]);
        
        // Try hwmon0 through hwmon9
        for (int j = 0; j < 10; j++) {
            char test_path[256];
            snprintf(test_path, sizeof(test_path), "%s%d/fan1_input", base_path, j);
            
            DEBUG_PRINT("  Trying: %s\n", test_path);
            
            if (access(test_path, R_OK) == 0) {
                snprintf(rpm_out, rpm_len, "%s%d/fan1_input", base_path, j);
                snprintf(pwm_out, pwm_len, "%s%d/pwm1", base_path, j);
                snprintf(pwm_max_out, pwm_max_len, "%s%d/pwm1_max", base_path, j);
                
                DEBUG_PRINT("  [OK] Found GPD fan at: %s\n", rpm_out);
                return;
            }
        }
    }
    
    DEBUG_PRINT("[WARN] GPD fan not found in platform devices\n");
}

static COLD void find_powercap_energy(char *out, size_t len) {
    DIR *dir = opendir("/sys/class/powercap");
    if (!dir) {
        DEBUG_PRINT("[WARN] Cannot open /sys/class/powercap (may need root)\n");
        return;
    }

    struct dirent *entry;
    char candidate[256];

    DEBUG_PRINT("[INFO] Searching powercap for energy_uj...\n");

    while ((entry = readdir(dir))) {
        if (entry->d_name[0] == '.') continue;

        snprintf(candidate, sizeof(candidate), "/sys/class/powercap/%s/energy_uj", entry->d_name);
        if (access(candidate, R_OK) == 0) {
            strncpy(out, candidate, len);
            out[len - 1] = '\0';
            DEBUG_PRINT("  [OK] Found: %s\n", out);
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
                DEBUG_PRINT("  [OK] Found: %s\n", out);
                closedir(sub);
                closedir(dir);
                return;
            }
        }
        closedir(sub);
    }
    closedir(dir);
}

static COLD void cache_fan_pwm_properties(cache_t *c) {
    c->fan_pwm_max_cached = 255u;

    if (!c->fan_pwm[0]) {
        c->flags &= ~CACHE_FLAG_HAS_FAN_PWM_MAX;
        return;
    }

    if (!c->fan_pwm_max[0]) {
        c->flags &= ~CACHE_FLAG_HAS_FAN_PWM_MAX;
        return;
    }

    uint32_t pwm_max = read_u32_limited(c->fan_pwm_max, 65535u);
    if (pwm_max > 0u) {
        c->fan_pwm_max_cached = (uint16_t)pwm_max;
        c->flags |= CACHE_FLAG_HAS_FAN_PWM_MAX;
    } else {
        c->flags &= ~CACHE_FLAG_HAS_FAN_PWM_MAX;
    }
}

static COLD void build_cache(cache_t *c) {
    memset(c, 0, sizeof(*c));
    c->magic = CACHE_MAGIC;
    c->fan_pwm_max_cached = 255u;

    DEBUG_PRINT("\n[INFO] Building cache...\n");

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
    DEBUG_PRINT("[INFO] Found %d CPU cores\n", c->max_cores);

    // Temperature - k10temp for AMD
    find_hwmon_path("k10temp", c->temp_input, sizeof(c->temp_input), "temp1_input");
    if (!c->temp_input[0]) {
        DEBUG_PRINT("[WARN] k10temp not found, trying alternatives...\n");
        find_hwmon_path("coretemp", c->temp_input, sizeof(c->temp_input), "temp1_input");
    }
    if (!c->temp_input[0]) {
        DEBUG_PRINT("[WARN] Temperature sensor not found\n");
    }

    // GPD Fan - try platform device first
    find_gpd_fan(c->fan_rpm, sizeof(c->fan_rpm),
                 c->fan_pwm, sizeof(c->fan_pwm),
                 c->fan_pwm_max, sizeof(c->fan_pwm_max));
    if (c->fan_pwm[0]) {
        cache_fan_pwm_properties(c);
    }

    // If GPD fan not found, try other fan controllers
    if (!c->fan_rpm[0]) {
        DEBUG_PRINT("[INFO] Trying alternative fan controllers...\n");
        find_hwmon_path("thinkpad", c->fan_rpm, sizeof(c->fan_rpm), "fan1_input");
        if (c->fan_rpm[0]) {
            find_hwmon_path("thinkpad", c->fan_pwm, sizeof(c->fan_pwm), "pwm1");
            find_hwmon_path("thinkpad", c->fan_pwm_max, sizeof(c->fan_pwm_max), "pwm1_max");
            if (c->fan_pwm[0]) {
                cache_fan_pwm_properties(c);
            }
        }
    }

    if (!c->fan_rpm[0]) {
        find_hwmon_path("asus", c->fan_rpm, sizeof(c->fan_rpm), "fan1_input");
        if (c->fan_rpm[0]) {
            find_hwmon_path("asus", c->fan_pwm, sizeof(c->fan_pwm), "pwm1");
            find_hwmon_path("asus", c->fan_pwm_max, sizeof(c->fan_pwm_max), "pwm1_max");
            if (c->fan_pwm[0]) {
                cache_fan_pwm_properties(c);
            }
        }
    }

    if (!c->fan_rpm[0]) {
        DEBUG_PRINT("[WARN] No fan sensor found\n");
    }

    // Power - try amdgpu first (works like cpupower.c)
    DEBUG_PRINT("[INFO] Searching for power sensors...\n");
    find_hwmon_path("amdgpu", c->energy_uj, sizeof(c->energy_uj), "power1_average");
    if (!c->energy_uj[0]) {
        find_hwmon_path("amdgpu", c->energy_uj, sizeof(c->energy_uj), "power1_input");
    }

    // If amdgpu not found, try powercap as fallback
    if (!c->energy_uj[0]) {
        DEBUG_PRINT("[INFO] amdgpu power not found, trying powercap...\n");
        find_powercap_energy(c->energy_uj, sizeof(c->energy_uj));
    }

    if (!c->energy_uj[0]) {
        DEBUG_PRINT("[WARN] Power measurement not available\n");
        c->flags &= ~CACHE_FLAG_POWER_IS_DIRECT;
    } else {
        DEBUG_PRINT("[OK] Power sensor: %s\n", c->energy_uj);
        if (strstr(c->energy_uj, "power1_")) {
            c->flags |= CACHE_FLAG_POWER_IS_DIRECT;
        } else {
            c->flags &= ~CACHE_FLAG_POWER_IS_DIRECT;
        }
    }

    DEBUG_PRINT("[INFO] Cache built successfully\n\n");
}

static COLD int load_cache(cache_t *c) {
    int fd = open(CACHE_FILE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        DEBUG_PRINT("[INFO] Cache file not found, will build new cache\n");
        return 0;
    }
    ssize_t n = read(fd, c, sizeof(*c));
    close(fd);
    if (n != (ssize_t)sizeof(*c)) {
        DEBUG_PRINT("[WARN] Cache file corrupted, rebuilding\n");
        return 0;
    }
    if (c->magic != CACHE_MAGIC) {
        DEBUG_PRINT("[WARN] Cache magic mismatch, rebuilding\n");
        return 0;
    }
    DEBUG_PRINT("[INFO] Cache loaded from %s\n", CACHE_FILE);
    return 1;
}

static COLD void save_cache(const cache_t *c) {
    int fd = open(CACHE_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        DEBUG_PRINT("[WARN] Cannot save cache to %s\n", CACHE_FILE);
        return;
    }
    write(fd, c, sizeof(*c));
    close(fd);
    DEBUG_PRINT("[INFO] Cache saved to %s\n", CACHE_FILE);
}

static HOT void get_cpu_metrics(metrics_t *m) {
    uint32_t total_freq = 0;
    uint8_t active = 0;

    DEBUG_PRINT("[CPU] Scanning cores:\n");

    for (uint8_t i = 0; i < g_cache.max_cores; ++i) {
        if (!g_cache.freq_path[i][0]) break;
        
        if (i > 0 && g_cache.online_path[i][0]) {
            uint32_t online = read_u32_limited(g_cache.online_path[i], 1);
            if (!online) {
                DEBUG_PRINT("  CPU%d: offline\n", i);
                continue;
            }
        }
        
        uint32_t freq = read_u32_limited(g_cache.freq_path[i], 5100000u);
        DEBUG_PRINT("  CPU%d: %u kHz", i, freq);
        
        if (freq == 0) {
            DEBUG_PRINT(" (deep sleep)\n");
            continue;
        }
        
        if (freq > ACTIVE_FREQ_THRESHOLD) {
            total_freq += freq;
            ++active;
            DEBUG_PRINT(" [ACTIVE]\n");
        } else {
            DEBUG_PRINT(" (idle)\n");
        }
    }

    m->active_cores = active;
    m->avg_freq_mhz = active ? (uint16_t)(total_freq / (active * 1000u)) : 0;
    DEBUG_PRINT("[CPU] Active: %d cores, Avg freq: %u MHz\n", active, m->avg_freq_mhz);
}

static HOT void get_cpu_temperature(metrics_t *m) {
    if (!g_cache.temp_input[0]) return;
    uint32_t temp_milli = read_u32_limited(g_cache.temp_input, 140000u);
    m->cpu_temp_c = (uint8_t)(temp_milli / 1000u);
    DEBUG_PRINT("[TEMP] %u°C (raw: %u)\n", m->cpu_temp_c, temp_milli);
}

static HOT void get_cpu_power(metrics_t *m) {
    if (!g_cache.energy_uj[0]) {
        DEBUG_PRINT("[POWER] No power sensor available\n");
        return;
    }

    if (g_cache.flags & CACHE_FLAG_POWER_IS_DIRECT) {
        // Direct power reading in microwatts (like cpupower.c)
        uint64_t power_uw = read_u64(g_cache.energy_uj);
        if (power_uw > 0) {
            // Convert microwatts to centiwatts (uw / 10000)
            uint64_t centiw = power_uw / 10000ull;
            if (centiw > 99999u) centiw = 99999u;
            m->power_centiw = (uint16_t)centiw;
            g_cache.last_power_centiw = (uint16_t)centiw;
            DEBUG_PRINT("[POWER] Direct reading: %.2f W (from %llu µW)\n", 
                       centiw / 100.0, (unsigned long long)power_uw);
        } else {
            DEBUG_PRINT("[POWER] Failed to read power sensor\n");
        }
    } else {
        // Energy-based calculation (for powercap sensors)
        uint64_t now_energy = read_u64(g_cache.energy_uj);
        if (!now_energy) {
            DEBUG_PRINT("[POWER] Failed to read energy\n");
            return;
        }

        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;

        if (g_cache.last_energy_uj && g_cache.last_timestamp_ns) {
            uint64_t delta_energy = (now_energy >= g_cache.last_energy_uj)
                ? (now_energy - g_cache.last_energy_uj)
                : 0;
            uint64_t delta_ns = now_ns - g_cache.last_timestamp_ns;

            DEBUG_PRINT("[POWER] Delta: %llu µJ over %llu ns (%.2f sec)\n", 
                       (unsigned long long)delta_energy, 
                       (unsigned long long)delta_ns,
                       delta_ns / 1e9);

            if (delta_ns >= MIN_SAMPLE_NS && delta_energy > 0) {
                uint64_t centiw = (delta_energy * 100000ull) / delta_ns;
                if (centiw > 99999u) centiw = 99999u;
                g_cache.last_power_centiw = (uint16_t)centiw;
                DEBUG_PRINT("[POWER] Calculated: %.2f W\n", centiw / 100.0);
            } else if (delta_ns < MIN_SAMPLE_NS) {
                DEBUG_PRINT("[POWER] Sample interval too short (need 5+ seconds)\n");
            }
        } else {
            DEBUG_PRINT("[POWER] First run - initializing baseline\n");
        }

        g_cache.last_energy_uj = now_energy;
        g_cache.last_timestamp_ns = now_ns;
        m->power_centiw = g_cache.last_power_centiw;
    }
}

static HOT void get_fan_metrics(metrics_t *m) {
    if (g_cache.fan_rpm[0]) {
        m->fan_rpm = (uint16_t)read_u32_limited(g_cache.fan_rpm, 8000u);
        DEBUG_PRINT("[FAN] RPM: %u\n", m->fan_rpm);
    } else {
        DEBUG_PRINT("[FAN] No RPM sensor\n");
    }

    if (g_cache.fan_pwm[0]) {
        uint32_t pwm = read_u32_limited(g_cache.fan_pwm, 65535u);
        uint32_t pwm_max = 255u;  // Standard PWM max

        if (g_cache.flags & CACHE_FLAG_HAS_FAN_PWM_MAX) {
            pwm_max = g_cache.fan_pwm_max_cached;
        } else if (g_cache.fan_pwm_max[0]) {
            uint32_t read_max = read_u32_limited(g_cache.fan_pwm_max, 65535u);
            if (read_max > 0) {
                pwm_max = read_max;
                g_cache.fan_pwm_max_cached = (uint16_t)read_max;
                g_cache.flags |= CACHE_FLAG_HAS_FAN_PWM_MAX;
            }
        }

        if (pwm_max > 0) {
            uint32_t percent = (pwm * 100u + pwm_max / 2u) / pwm_max;
            if (percent > 100u) percent = 100u;
            m->fan_percent = (uint8_t)percent;
            DEBUG_PRINT("[FAN] PWM: %u/%u (%u%%)\n", pwm, pwm_max, percent);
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
    static const char fan_icon[] = "󰈐";
    char buf[160];
    char *p = buf;

    if (m->active_cores) {
        p = append_u32(p, m->active_cores);
    } else {
        p = append_char(p, '0');
    }

    p = append_char(p, 'x');

    if (m->avg_freq_mhz >= 1000u) {
        uint32_t whole = m->avg_freq_mhz / 1000u;
        uint32_t rem = m->avg_freq_mhz % 1000u;
        uint32_t tenths = (rem + 50u) / 100u;
        if (tenths >= 10u) {
            ++whole;
            tenths -= 10u;
        }
        p = append_u32(p, whole);
        p = append_char(p, '.');
        p = append_char(p, (char)('0' + tenths));
        p = append_char(p, 'G');
    } else {
        p = append_u32(p, m->avg_freq_mhz);
        p = append_char(p, 'M');
    }

    p = append_char(p, ' ');
    p = append_char(p, '@');

    uint32_t centiw = m->power_centiw;
    uint32_t watts_whole = centiw / 100u;
    uint32_t watts_frac = centiw % 100u;

    p = append_u32(p, watts_whole);
    p = append_char(p, '.');
    p = append_char(p, (char)('0' + (watts_frac / 10u)));
    p = append_char(p, (char)('0' + (watts_frac % 10u)));
    p = append_char(p, 'W');
    p = append_char(p, ' ');

    p = append_u32(p, m->cpu_temp_c);
    p = append_char(p, (char)0xC2);
    p = append_char(p, (char)0xB0);
    p = append_char(p, 'C');
    p = append_char(p, ' ');

    p = append_str(p, fan_icon);
    p = append_char(p, ' ');
    p = append_u32(p, m->fan_rpm);
    p = append_str(p, "rpm  [");
    p = append_u32(p, m->fan_percent);
    p = append_char(p, '%');
    p = append_char(p, ']');
    p = append_char(p, '\n');

    write(STDOUT_FILENO, buf, (size_t)(p - buf));
}

static COLD void init(void) {
    memset(&g_cache, 0, sizeof(g_cache));
    if (!load_cache(&g_cache)) {
        build_cache(&g_cache);
    }

    if (!(g_cache.flags & CACHE_FLAG_VENDOR_CHECKED)) {
        if (cpu_is_amd()) {
            g_cache.flags |= CACHE_FLAG_VENDOR_CHECKED | CACHE_FLAG_VENDOR_IS_AMD;
        } else {
            g_cache.flags |= CACHE_FLAG_VENDOR_CHECKED;
            g_cache.flags &= ~CACHE_FLAG_VENDOR_IS_AMD;
        }
    }

    if (!(g_cache.flags & CACHE_FLAG_VENDOR_IS_AMD)) {
        fputs("polybar-cpupower-c: AMD Ryzen HX370 optimized (works on other AMD CPUs too)\n", stderr);
    }

    if (!(g_cache.flags & CACHE_FLAG_SCHED_CONFIGURED)) {
        set_low_priority_affinity();
        g_cache.flags |= CACHE_FLAG_SCHED_CONFIGURED;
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

    return 0;
}
