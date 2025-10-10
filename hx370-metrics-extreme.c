#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <time.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <dirent.h>

// Cache in tmpfs
#define CACHE_FILE "/tmp/.hx370_metrics_cache"
#define CACHE_MAGIC 0x48583337
#define MAX_CORES 12

// Zen 5c cores (compact/efficiency) - CPU 4-11
#define AFFINITY_CORE 4

// Performance hints
#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define ALWAYS_INLINE __attribute__((always_inline)) inline
#define HOT __attribute__((hot))
#define COLD __attribute__((cold, noinline))
#define PURE __attribute__((pure))
#define RESTRICT __restrict
#define PREFETCH(addr) __builtin_prefetch(addr, 0, 3)

// Active core detection strategies
#define ACTIVE_METHOD_FREQ_ANY      0  // freq > 0 (fast, shows scheduler view)
#define ACTIVE_METHOD_FREQ_THRESHOLD 1  // freq > threshold (balanced, filters idle)
#define ACTIVE_METHOD_CSTATE        2  // C0 state check (accurate, slower)

// Choose detection method (compile-time)
#ifndef ACTIVE_DETECTION_METHOD
#define ACTIVE_DETECTION_METHOD ACTIVE_METHOD_FREQ_THRESHOLD
#endif

// Threshold for "active" frequency (1.4 GHz filters light idle states)
#define ACTIVE_FREQ_THRESHOLD 1400000

// Ultra-compact metrics (total: 14 bytes)
typedef struct __attribute__((packed, aligned(2))) {
    uint8_t active_cores;       // 0-12
    uint16_t avg_freq_mhz;      // 0-5100
    uint8_t cpu_power_w;        // 0-54 watts (HX370 max)
    uint8_t cpu_temp;           // 0-120°C typical
    uint16_t gpu_freq_mhz;      // 0-2900
    uint8_t gpu_power_w;        // 0-25 watts typical
    uint8_t gpu_temp;           // 0-120°C
    uint16_t fan_rpm;           // 0-6000 typical
    uint8_t _pad[2];            // Align to 16 bytes
} metrics_t;

// Path cache
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t cache_time;
    char k10temp_base[56];
    char amdgpu_base[56];
    char gpdfan_base[56];
    char cpu_freq[MAX_CORES][64];
    char cpu_online[MAX_CORES][64];
    uint8_t max_cores;
    uint8_t _pad[3];
} cache_t;

static cache_t g_cache __attribute__((aligned(64))) = {0};

// Ultra-fast atoi with bounds checking
static ALWAYS_INLINE uint32_t fast_atoi_bounded(const char * RESTRICT s, uint32_t max) {
    uint32_t val = 0;
    while (likely(*s >= '0' && *s <= '9')) {
        uint32_t new_val = (val << 3) + (val << 1) + (*s++ - '0');
        if (unlikely(new_val > max)) return max;
        val = new_val;
    }
    return val;
}

// Optimized sysfs read
static ALWAYS_INLINE uint32_t read_u32_fast(const char * RESTRICT path, uint32_t max) {
    char buf[16] __attribute__((aligned(8)));
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOATIME);
    if (unlikely(fd < 0)) return 0;
    
    ssize_t n = pread(fd, buf, 15, 0);
    close(fd);
    
    if (unlikely(n <= 0)) return 0;
    buf[n] = 0;
    return fast_atoi_bounded(buf, max);
}

// Inline read for hot paths
static ALWAYS_INLINE uint32_t read_u32(const char * RESTRICT path) {
    return read_u32_fast(path, UINT32_MAX);
}

// Faster existence check
static ALWAYS_INLINE int exists_fast(const char * RESTRICT path) {
    return likely(access(path, R_OK) == 0);
}

// Find hwmon device
static COLD void find_hwmon(const char * RESTRICT pattern, char * RESTRICT out, size_t len) {
    DIR *dir = opendir("/sys/class/hwmon");
    if (unlikely(!dir)) return;
    
    struct dirent *entry;
    char path[256] __attribute__((aligned(8)));
    char name[64] __attribute__((aligned(8)));
    
    while ((entry = readdir(dir))) {
        if (entry->d_name[0] == '.') continue;
        
        size_t path_len = (size_t)snprintf(path, sizeof(path), "/sys/class/hwmon/%s/name", entry->d_name);
        if (unlikely(path_len >= sizeof(path))) continue;
        
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        
        ssize_t n = read(fd, name, 63);
        close(fd);
        
        if (n > 0) {
            name[n] = 0;
            if (name[n-1] == '\n') name[n-1] = 0;
            
            if (strstr(name, pattern)) {
                snprintf(out, len, "/sys/class/hwmon/%s", entry->d_name);
                break;
            }
        }
    }
    closedir(dir);
}

// Build cache
static COLD void build_cache(cache_t * RESTRICT c) {
    memset(c, 0, sizeof(cache_t));
    c->magic = CACHE_MAGIC;
    c->cache_time = (uint32_t)time(NULL);
    
    find_hwmon("k10temp", c->k10temp_base, sizeof(c->k10temp_base));
    find_hwmon("amdgpu", c->amdgpu_base, sizeof(c->amdgpu_base));
    find_hwmon("gpdfan", c->gpdfan_base, sizeof(c->gpdfan_base));
    
    // Detect cores
    c->max_cores = 0;
    for (uint8_t i = 0; i < MAX_CORES; i++) {
        char test[96];
        snprintf(test, sizeof(test), "/sys/devices/system/cpu/cpu%u/cpufreq/scaling_cur_freq", i);
        
        if (!exists_fast(test)) break;
        
        memcpy(c->cpu_freq[i], test, strlen(test) + 1);
        snprintf(c->cpu_online[i], sizeof(c->cpu_online[i]),
                "/sys/devices/system/cpu/cpu%u/online", i);
        c->max_cores = i + 1;
    }
}

// Fast validation
static ALWAYS_INLINE int validate_cache_fast(const cache_t * RESTRICT c) {
    if (unlikely(c->magic != CACHE_MAGIC)) return 0;
    if (unlikely(!c->k10temp_base[0])) return 0;
    
    char test[96];
    snprintf(test, sizeof(test), "%s/temp1_input", c->k10temp_base);
    return exists_fast(test);
}

// Load cache
static COLD int load_cache(cache_t * RESTRICT c) {
    int fd = open(CACHE_FILE, O_RDONLY | O_CLOEXEC);
    if (unlikely(fd < 0)) return 0;
    
    ssize_t n = read(fd, c, sizeof(cache_t));
    close(fd);
    
    if (unlikely(n != sizeof(cache_t))) return 0;
    return validate_cache_fast(c);
}

// Save cache
static COLD void save_cache(const cache_t * RESTRICT c) {
    int fd = open(CACHE_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (likely(fd >= 0)) {
        write(fd, c, sizeof(cache_t));
        close(fd);
    }
}

// Set process to lowest priority and pin to Zen 5c core
static COLD void set_low_priority_affinity(void) {
    // Set CPU affinity to Zen 5c core (compact/efficiency)
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(AFFINITY_CORE, &cpuset);
    sched_setaffinity(0, sizeof(cpuset), &cpuset);
    
    // Set to SCHED_IDLE - uses zero CPU budget, lowest priority
    struct sched_param param = { .sched_priority = 0 };
    sched_setscheduler(0, SCHED_IDLE, &param);
    
    // Also set nice value as backup
    setpriority(PRIO_PROCESS, 0, 19);
}

// Initialize
static COLD void init(void) {
    set_low_priority_affinity();
    
    if (unlikely(!load_cache(&g_cache))) {
        build_cache(&g_cache);
        save_cache(&g_cache);
    }
    
    PREFETCH(&g_cache);
}

// Check if core is in C0 (active) state
static ALWAYS_INLINE int is_core_in_c0(uint8_t core_id) {
    char path[96];
    
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/cpuidle/state0/time", core_id);
    if (!exists_fast(path)) return -1;
    
    uint64_t c0_time = (uint64_t)read_u32(path);
    
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/cpuidle/state2/time", core_id);
    uint64_t deep_time = (uint64_t)read_u32(path);
    
    return c0_time > deep_time;
}

// Get CPU metrics - active cores and frequency
static HOT void get_cpu_metrics(metrics_t * RESTRICT m) {
    uint32_t total_freq = 0;
    uint8_t active = 0;
    
    for (uint8_t i = 0; i < g_cache.max_cores; i++) {
        // Check if core is online (hotplugged)
        if (i > 0 && g_cache.cpu_online[i][0]) {
            uint32_t online = read_u32_fast(g_cache.cpu_online[i], 1);
            if (unlikely(!online)) continue;
        }
        
        // Read current frequency
        uint32_t freq = read_u32_fast(g_cache.cpu_freq[i], 5100000);
        if (unlikely(freq == 0)) continue;
        
        int is_active = 0;
        
        #if ACTIVE_DETECTION_METHOD == ACTIVE_METHOD_FREQ_ANY
            // Method 0: Any non-zero frequency
            is_active = 1;
        
        #elif ACTIVE_DETECTION_METHOD == ACTIVE_METHOD_FREQ_THRESHOLD
            // Method 1: Frequency threshold (DEFAULT)
            is_active = (freq > ACTIVE_FREQ_THRESHOLD);
        
        #elif ACTIVE_DETECTION_METHOD == ACTIVE_METHOD_CSTATE
            // Method 2: C-state check
            int c0_state = is_core_in_c0(i);
            if (c0_state >= 0) {
                is_active = c0_state;
            } else {
                is_active = (freq > ACTIVE_FREQ_THRESHOLD);
            }
        #endif
        
        if (likely(is_active)) {
            total_freq += freq;
            active++;
        }
    }
    
    m->active_cores = active;
    m->avg_freq_mhz = likely(active > 0) ? (uint16_t)(total_freq / (active * 1000)) : 0;
}

// Get CPU temp
static ALWAYS_INLINE void get_cpu_thermal(metrics_t * RESTRICT m) {
    if (unlikely(!g_cache.k10temp_base[0])) return;
    
    char path[96] __attribute__((aligned(8)));
    snprintf(path, sizeof(path), "%s/temp1_input", g_cache.k10temp_base);
    uint32_t temp = read_u32_fast(path, 120000);
    m->cpu_temp = (uint8_t)(temp / 1000);
}

// Get CPU power
static ALWAYS_INLINE void get_cpu_power(metrics_t * RESTRICT m) {
    if (unlikely(!g_cache.amdgpu_base[0])) return;
    
    char path[96] __attribute__((aligned(8)));
    
    snprintf(path, sizeof(path), "%s/power1_average", g_cache.amdgpu_base);
    uint32_t power = read_u32_fast(path, 54000000);
    
    if (!power) {
        snprintf(path, sizeof(path), "%s/power1_input", g_cache.amdgpu_base);
        power = read_u32_fast(path, 54000000);
    }
    
    m->cpu_power_w = (uint8_t)((power + 500000) / 1000000);
}

// Get GPU metrics
static HOT void get_gpu_metrics(metrics_t * RESTRICT m) {
    if (unlikely(!g_cache.amdgpu_base[0])) return;
    
    char path[96] __attribute__((aligned(8)));
    
    // GPU temperature
    snprintf(path, sizeof(path), "%s/temp1_input", g_cache.amdgpu_base);
    uint32_t temp = read_u32_fast(path, 120000);
    m->gpu_temp = (uint8_t)(temp / 1000);
    
    // GPU frequency
    snprintf(path, sizeof(path), "%s/freq1_input", g_cache.amdgpu_base);
    uint32_t freq = read_u32_fast(path, 2900000000);
    
    if (!freq) {
        snprintf(path, sizeof(path), "%s/device/pp_dpm_sclk", g_cache.amdgpu_base);
        FILE *f = fopen(path, "r");
        if (f) {
            char line[128] __attribute__((aligned(8)));
            while (fgets(line, sizeof(line), f)) {
                if (strchr(line, '*')) {
                    freq = fast_atoi_bounded(line, 2900) * 1000000;
                    break;
                }
            }
            fclose(f);
        }
    }
    
    m->gpu_freq_mhz = (uint16_t)(freq / 1000000);
    
    // GPU power
    snprintf(path, sizeof(path), "%s/power2_average", g_cache.amdgpu_base);
    uint32_t power = read_u32_fast(path, 25000000);
    
    if (!power) {
        snprintf(path, sizeof(path), "%s/power2_input", g_cache.amdgpu_base);
        power = read_u32_fast(path, 25000000);
    }
    
    m->gpu_power_w = (uint8_t)((power + 500000) / 1000000);
}

// Get fan speed
static ALWAYS_INLINE void get_fan_metrics(metrics_t * RESTRICT m) {
    if (unlikely(!g_cache.gpdfan_base[0])) return;
    
    char path[96] __attribute__((aligned(8)));
    snprintf(path, sizeof(path), "%s/fan1_input", g_cache.gpdfan_base);
    m->fan_rpm = (uint16_t)read_u32_fast(path, 6000);
}

// Collect all metrics
static HOT void collect_metrics(metrics_t * RESTRICT m) {
    uint64_t *p = (uint64_t *)m;
    p[0] = 0;
    p[1] = 0;
    
    get_cpu_metrics(m);
    get_cpu_thermal(m);
    get_cpu_power(m);
    get_gpu_metrics(m);
    get_fan_metrics(m);
}

// Optimized output formatting
static ALWAYS_INLINE void print_metrics(const metrics_t * RESTRICT m) {
    char buf[256] __attribute__((aligned(8)));
    char *p = buf;
    
    // CPU: [cores]x[freq]@[power]W|[temp]°C
    if (m->avg_freq_mhz >= 1000) {
        p += sprintf(p, "%ux%.1fG@%uW|%u°C ",
                    m->active_cores,
                    m->avg_freq_mhz / 1000.0,
                    m->cpu_power_w,
                    m->cpu_temp);
    } else {
        p += sprintf(p, "%ux%uM@%uW|%u°C ",
                    m->active_cores,
                    m->avg_freq_mhz,
                    m->cpu_power_w,
                    m->cpu_temp);
    }
    
    // GPU: [freq]@[power]W [temp]°C
    if (m->gpu_freq_mhz > 0) {
        if (m->gpu_freq_mhz >= 1000) {
            p += sprintf(p, "%.1fG@%uW %u°C ",
                        m->gpu_freq_mhz / 1000.0,
                        m->gpu_power_w,
                        m->gpu_temp);
        } else {
            p += sprintf(p, "%uM@%uW %u°C ",
                        m->gpu_freq_mhz,
                        m->gpu_power_w,
                        m->gpu_temp);
        }
    }
    
    // Fan
    if (m->fan_rpm > 0) {
        p += sprintf(p, " %uRPM", m->fan_rpm);
    }
    
    puts(buf);
}

int main(void) HOT;
int main(void) {
    init();
    
    metrics_t m __attribute__((aligned(16)));
    collect_metrics(&m);
    print_metrics(&m);
    
    _exit(0);
}
