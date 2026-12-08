/*
 * FrameBoost Daemon v4.0 - Adaptive Performance Scaling
 * =====================================================
 * Bukan lagi "fixed boost", tapi SMART frequency scaling berdasarkan beban UI.
 * 
 * Cara kerja:
 * 1. Monitor CPU usage SurfaceFlinger setiap 100ms
 * 2. Map usage ke frequency tier (low/medium/high)
 * 3. Adjust GPU & DDR frequency secara dinamis
 * 4. Smooth transition untuk menghindari stutter
 * 
 * Keuntungan:
 * - Baterai hemat saat idle (GPU 353MHz)
 * - Performa optimal saat dibutuhkan (GPU 900MHz)
 * - Tidak ada "stuck" frequency
 * - Lebih mirip ColorOS/OPlus
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <errno.h>
#include <sched.h>
#include <stdint.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <linux/input.h>

/* ============================================
 * KONFIGURASI - ADAPTIVE SCALING
 * ============================================ */

// Timing
#define INPUT_POLL_MS       20      // 20ms input detection
#define SF_CHECK_MS         100     // 100ms SF usage check
#define ADJUST_INTERVAL_MS  100     // 100ms frequency adjustment

// CPU boost (fixed, tidak berubah)
#define CPU_UCLAMP_MIN      600     // 60% dari 1024
#define CPU_AFFINITY_START  3       // Big cores
#define CPU_AFFINITY_END    7       // Prime core

// Frequency tiers berdasarkan SF CPU usage
// Tier 0: Idle (SF usage < 10%)
#define GPU_FREQ_TIER0      353000000   // 353MHz
#define DDR_FREQ_TIER0      768000      // 768MHz
#define L3_FREQ_TIER0       614400      // 614MHz

// Tier 1: Light (SF usage 10-30%)
#define GPU_FREQ_TIER1      500000000   // 500MHz
#define DDR_FREQ_TIER1      1555000     // 1.55GHz
#define L3_FREQ_TIER1       806400      // 806MHz

// Tier 2: Medium (SF usage 30-60%)
#define GPU_FREQ_TIER2      684000000   // 684MHz
#define DDR_FREQ_TIER2      2736000     // 2.73GHz
#define L3_FREQ_TIER2       1094400     // 1.09GHz

// Tier 3: Heavy (SF usage > 60%)
#define GPU_FREQ_TIER3      900000000   // 900MHz
#define DDR_FREQ_TIER3      3686000     // 3.68GHz
#define L3_FREQ_TIER3       1344000     // 1.34GHz

// Thresholds
#define SF_USAGE_THRESHOLD_1  10
#define SF_USAGE_THRESHOLD_2  30
#define SF_USAGE_THRESHOLD_3  60

/* ============================================
 * PATHS
 * ============================================ */
#define GPU_MIN_FREQ_PATH   "/sys/class/kgsl/kgsl-3d0/devfreq/min_freq"
#define DDR_MIN_FREQ_PATH   "/sys/devices/system/cpu/bus_dcvs/DDR/min_freq"
#define L3_MIN_FREQ_PATH    "/sys/devices/system/cpu/bus_dcvs/L3/min_freq"

/* ============================================
 * STRUKTUR DATA
 * ============================================ */
struct sched_attr {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t  sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime;
    uint64_t sched_deadline;
    uint64_t sched_period;
    uint32_t sched_util_min;
    uint32_t sched_util_max;
};

typedef struct {
    pid_t tid;
    char  name[64];
    int   active;
} thread_cache_t;

typedef struct {
    uint32_t gpu_freq;
    uint32_t ddr_freq;
    uint32_t l3_freq;
} frequency_tier_t;

/* ============================================
 * GLOBAL STATE
 * ============================================ */
static volatile sig_atomic_t g_running = 1;
static int g_input_fds[32];
static int g_input_fd_count = 0;
static thread_cache_t g_cache[64];
static int g_cache_count = 0;
static pid_t g_sf_pid = -1;
static long long g_sf_prev_cpu_time = 0;
static struct timespec g_sf_prev_check_time;
static int g_current_tier = 0;
static struct timespec g_last_adjust_time;

/* ============================================
 * SYSCALL WRAPPER
 * ============================================ */
#ifndef __NR_sched_setattr
#define __NR_sched_setattr 274
#endif

static inline int sys_sched_setattr(pid_t pid, const struct sched_attr *attr, unsigned int flags) {
    return (int)syscall(__NR_sched_setattr, pid, attr, flags);
}

/* ============================================
 * WAKTU HELPER
 * ============================================ */
static void get_time_ms(struct timespec *ts) {
    clock_gettime(CLOCK_MONOTONIC, ts);
}

static long time_diff_ms(struct timespec *start, struct timespec *end) {
    return (end->tv_sec - start->tv_sec) * 1000 + 
           (end->tv_nsec - start->tv_nsec) / 1000000;
}

/* ============================================
 * FILE I/O HELPER
 * ============================================ */
static int write_file(const char *path, uint32_t value) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%u", value);
    int ret = write(fd, buf, len);
    close(fd);
    return ret;
}

/* ============================================
 * CPU BOOST (fixed, tidak berubah)
 * ============================================ */
static int apply_cpu_boost(pid_t tid, uint32_t util_min) {
    struct sched_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.size = sizeof(attr);
    attr.sched_util_min = util_min;
    attr.sched_util_max = 1024;
    
    if (sys_sched_setattr(tid, &attr, 0) == -1) {
        return -1;
    }
    
    // Set CPU affinity ke big/prime cores
    cpu_set_t mask;
    CPU_ZERO(&mask);
    for (int i = CPU_AFFINITY_START; i <= CPU_AFFINITY_END; i++) {
        CPU_SET(i, &mask);
    }
    
    sched_setaffinity(tid, sizeof(mask), &mask);
    
    return 0;
}

/* ============================================
 * ADAPTIVE FREQUENCY SCALING
 * ============================================ */
static frequency_tier_t get_frequency_tier(int sf_usage_percent) {
    frequency_tier_t tier;
    
    if (sf_usage_percent < SF_USAGE_THRESHOLD_1) {
        // Tier 0: Idle
        tier.gpu_freq = GPU_FREQ_TIER0;
        tier.ddr_freq = DDR_FREQ_TIER0;
        tier.l3_freq = L3_FREQ_TIER0;
    } else if (sf_usage_percent < SF_USAGE_THRESHOLD_2) {
        // Tier 1: Light
        tier.gpu_freq = GPU_FREQ_TIER1;
        tier.ddr_freq = DDR_FREQ_TIER1;
        tier.l3_freq = L3_FREQ_TIER1;
    } else if (sf_usage_percent < SF_USAGE_THRESHOLD_3) {
        // Tier 2: Medium
        tier.gpu_freq = GPU_FREQ_TIER2;
        tier.ddr_freq = DDR_FREQ_TIER2;
        tier.l3_freq = L3_FREQ_TIER2;
    } else {
        // Tier 3: Heavy
        tier.gpu_freq = GPU_FREQ_TIER3;
        tier.ddr_freq = DDR_FREQ_TIER3;
        tier.l3_freq = L3_FREQ_TIER3;
    }
    
    return tier;
}

static void apply_frequency_tier(frequency_tier_t tier) {
    // Apply GPU
    write_file(GPU_MIN_FREQ_PATH, tier.gpu_freq);
    
    // Apply DDR
    write_file(DDR_MIN_FREQ_PATH, tier.ddr_freq);
    
    // Apply L3
    write_file(L3_MIN_FREQ_PATH, tier.l3_freq);
}

/* ============================================
 * SURFACEFLINGER CPU USAGE MONITORING
 * ============================================ */
static pid_t find_surfaceflinger_pid(void) {
    DIR *dir = opendir("/proc");
    if (!dir) return -1;
    
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_type != DT_DIR) continue;
        
        char *endptr;
        long pid = strtol(entry->d_name, &endptr, 10);
        if (*endptr != '\0') continue;
        
        char path[256];
        snprintf(path, sizeof(path), "/proc/%ld/comm", pid);
        FILE *fp = fopen(path, "r");
        if (!fp) continue;
        
        char comm[64];
        if (fgets(comm, sizeof(comm), fp)) {
            comm[strcspn(comm, "\n")] = '\0';
            if (strcmp(comm, "surfaceflinger") == 0) {
                fclose(fp);
                closedir(dir);
                return (pid_t)pid;
            }
        }
        fclose(fp);
    }
    closedir(dir);
    return -1;
}

static int calculate_sf_cpu_usage(void) {
    if (g_sf_pid < 0) return 0;
    
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", g_sf_pid);
    
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    
    char buf[2048];
    if (!fgets(buf, sizeof(buf), fp)) {
        fclose(fp);
        return 0;
    }
    fclose(fp);
    
    // Parse field 14 (utime) dan 15 (stime)
    char *p = strrchr(buf, ')');
    if (!p) return 0;
    p += 2;
    
    long long fields[50];
    int count = 0;
    char *token = strtok(p, " ");
    while (token && count < 50) {
        fields[count++] = strtoll(token, NULL, 10);
        token = strtok(NULL, " ");
    }
    
    if (count < 13) return 0;
    
    long long current_cpu_time = fields[11] + fields[12]; // utime + stime
    
    // Hitung delta
    struct timespec now;
    get_time_ms(&now);
    long time_delta_ms = time_diff_ms(&g_sf_prev_check_time, &now);
    
    if (time_delta_ms > 0 && g_sf_prev_cpu_time > 0) {
        long long cpu_delta = current_cpu_time - g_sf_prev_cpu_time;
        // Convert jiffies ke ms (asumsi 100Hz = 10ms per jiffy)
        int cpu_usage_percent = (int)((cpu_delta * 10) * 100 / time_delta_ms);
        
        g_sf_prev_cpu_time = current_cpu_time;
        get_time_ms(&g_sf_prev_check_time);
        
        return cpu_usage_percent;
    }
    
    g_sf_prev_cpu_time = current_cpu_time;
    get_time_ms(&g_sf_prev_check_time);
    
    return 0;
}

/* ============================================
 * ADAPTIVE ADJUSTMENT
 * ============================================ */
static void adaptive_adjust(void) {
    // Hitung SF CPU usage
    int sf_usage = calculate_sf_cpu_usage();
    
    // Dapatkan frequency tier berdasarkan usage
    frequency_tier_t tier = get_frequency_tier(sf_usage);
    
    // Tentukan tier index (0-3)
    int new_tier;
    if (sf_usage < SF_USAGE_THRESHOLD_1) new_tier = 0;
    else if (sf_usage < SF_USAGE_THRESHOLD_2) new_tier = 1;
    else if (sf_usage < SF_USAGE_THRESHOLD_3) new_tier = 2;
    else new_tier = 3;
    
    // Hanya apply jika tier berubah (mengurangi overhead)
    if (new_tier != g_current_tier) {
        printf("📊 SF usage: %d%% → Tier %d (GPU: %uMHz, DDR: %uMHz)\n",
               sf_usage, new_tier, tier.gpu_freq / 1000000, tier.ddr_freq / 1000);
        fflush(stdout);
        
        apply_frequency_tier(tier);
        g_current_tier = new_tier;
    }
}

/* ============================================
 * INPUT EVENT DETECTION
 * ============================================ */
static void init_input_devices(void) {
    DIR *dir = opendir("/dev/input");
    if (!dir) return;
    
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && g_input_fd_count < 32) {
        if (strncmp(entry->d_name, "event", 5) != 0) continue;
        
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
        
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) {
            g_input_fds[g_input_fd_count++] = fd;
        }
    }
    closedir(dir);
}

static int check_input_events(void) {
    if (g_input_fd_count == 0) return 0;
    
    struct pollfd fds[32];
    for (int i = 0; i < g_input_fd_count; i++) {
        fds[i].fd = g_input_fds[i];
        fds[i].events = POLLIN;
    }
    
    int ret = poll(fds, g_input_fd_count, INPUT_POLL_MS);
    if (ret <= 0) return 0;
    
    int touch_detected = 0;
    for (int i = 0; i < g_input_fd_count; i++) {
        if (fds[i].revents & POLLIN) {
            struct input_event ev;
            while (read(fds[i].fd, &ev, sizeof(ev)) > 0) {
                if (ev.type == EV_ABS || ev.type == EV_KEY || ev.type == EV_SYN) {
                    touch_detected = 1;
                }
            }
        }
    }
    
    return touch_detected;
}

/* ============================================
 * THREAD CACHE MANAGEMENT
 * ============================================ */
static int cache_find(pid_t tid) {
    for (int i = 0; i < g_cache_count; i++) {
        if (g_cache[i].tid == tid && g_cache[i].active) return i;
    }
    return -1;
}

static void cache_add(pid_t tid, const char *name) {
    if (g_cache_count >= 64) return;
    g_cache[g_cache_count].tid = tid;
    strncpy(g_cache[g_cache_count].name, name, sizeof(g_cache[g_cache_count].name) - 1);
    g_cache[g_cache_count].name[sizeof(g_cache[g_cache_count].name) - 1] = '\0';
    g_cache[g_cache_count].active = 1;
    g_cache_count++;
}

static void scan_render_threads(void) {
    DIR *proc_dir = opendir("/proc");
    if (!proc_dir) return;
    
    struct dirent *proc_entry;
    char path_buf[256];
    char comm_buf[64];
    
    while ((proc_entry = readdir(proc_dir)) != NULL) {
        if (proc_entry->d_type != DT_DIR) continue;
        
        char *endptr;
        long pid = strtol(proc_entry->d_name, &endptr, 10);
        if (*endptr != '\0' || pid <= 0) continue;
        
        snprintf(path_buf, sizeof(path_buf), "/proc/%ld/task", pid);
        DIR *task_dir = opendir(path_buf);
        if (!task_dir) continue;
        
        struct dirent *task_entry;
        while ((task_entry = readdir(task_dir)) != NULL) {
            if (task_entry->d_type != DT_DIR) continue;
            
            long tid = strtol(task_entry->d_name, &endptr, 10);
            if (*endptr != '\0' || tid <= 0) continue;
            
            if (cache_find((pid_t)tid) >= 0) continue;
            
            snprintf(path_buf, sizeof(path_buf), "/proc/%ld/task/%ld/comm", pid, tid);
            FILE *fp = fopen(path_buf, "r");
            if (!fp) continue;
            
            if (fgets(comm_buf, sizeof(comm_buf), fp)) {
                comm_buf[strcspn(comm_buf, "\n")] = '\0';
                
                if (strcmp(comm_buf, "RenderThread") == 0 || 
                    strcmp(comm_buf, "hwuiTask") == 0 ||
                    strcmp(comm_buf, "sf") == 0 ||
                    strcmp(comm_buf, "SurfaceFlinger") == 0) {
                    cache_add((pid_t)tid, comm_buf);
                }
            }
            fclose(fp);
        }
        closedir(task_dir);
    }
    closedir(proc_dir);
}

/* ============================================
 * SIGNAL HANDLER
 * ============================================ */
static void signal_handler(int sig) {
    (void)sig;
    g_running = 0;
}

/* ============================================
 * MAIN
 * ============================================ */
int main(void) {
    signal(SIGTERM, signal_handler);
    signal(SIGINT, signal_handler);
    
    if (getuid() != 0) {
        fprintf(stderr, "Error: Daemon harus dijalankan sebagai root!\n");
        return EXIT_FAILURE;
    }
    
    printf("========================================\n");
    printf("FrameBoost v4.0 - Adaptive Scaling\n");
    printf("========================================\n");
    printf("SMART frequency scaling berdasarkan\n");
    printf("beban CPU SurfaceFlinger\n");
    printf("----------------------------------------\n");
    printf("Tier 0 (Idle):   GPU 353MHz, DDR 768MHz\n");
    printf("Tier 1 (Light):  GPU 500MHz, DDR 1.55GHz\n");
    printf("Tier 2 (Medium): GPU 684MHz, DDR 2.73GHz\n");
    printf("Tier 3 (Heavy):  GPU 900MHz, DDR 3.68GHz\n");
    printf("----------------------------------------\n");
    printf("Update interval: 100ms\n");
    printf("========================================\n");
    fflush(stdout);
    
    // Inisialisasi
    init_input_devices();
    printf("📱 Monitoring %d input devices\n", g_input_fd_count);
    
    scan_render_threads();
    printf("🎯 Found %d render threads\n", g_cache_count);
    
    // Apply CPU boost ke semua render threads
    for (int i = 0; i < g_cache_count; i++) {
        if (g_cache[i].active) {
            apply_cpu_boost(g_cache[i].tid, CPU_UCLAMP_MIN);
        }
    }
    printf("✅ CPU affinity set to cores 3-7\n");
    
    g_sf_pid = find_surfaceflinger_pid();
    if (g_sf_pid > 0) {
        printf("🖥️  SurfaceFlinger PID: %d\n", g_sf_pid);
    } else {
        printf("⚠️  SurfaceFlinger not found!\n");
    }
    
    // Set initial tier ke 0 (idle)
    frequency_tier_t initial_tier = get_frequency_tier(0);
    apply_frequency_tier(initial_tier);
    g_current_tier = 0;
    printf("🚀 Initial tier: 0 (Idle)\n");
    
    printf("========================================\n");
    printf("🎯 Adaptive FrameBoost active!\n");
    printf("========================================\n");
    fflush(stdout);
    
    get_time_ms(&g_last_adjust_time);
    int scan_counter = 0;
    
    // Main loop
    while (g_running) {
        // 1. Deteksi input (20ms poll)
        check_input_events();
        
        // 2. Adaptive adjustment setiap 100ms
        struct timespec now;
        get_time_ms(&now);
        if (time_diff_ms(&g_last_adjust_time, &now) >= ADJUST_INTERVAL_MS) {
            adaptive_adjust();
            get_time_ms(&g_last_adjust_time);
        }
        
        // 3. Rescan threads setiap 5 detik
        if (++scan_counter >= 50) {
            scan_counter = 0;
            scan_render_threads();
            
            // Re-apply CPU boost ke thread baru
            for (int i = 0; i < g_cache_count; i++) {
                if (g_cache[i].active) {
                    apply_cpu_boost(g_cache[i].tid, CPU_UCLAMP_MIN);
                }
            }
            
            // Refresh SF PID jika perlu
            if (g_sf_pid < 0) {
                g_sf_pid = find_surfaceflinger_pid();
            }
        }
        
        // Sleep 20ms untuk menghemat CPU daemon
        usleep(20000);
    }
    
    // Cleanup
    printf("\nShutting down...\n");
    
    // Reset frequency ke default
    write_file(GPU_MIN_FREQ_PATH, 0);
    write_file(DDR_MIN_FREQ_PATH, 0);
    write_file(L3_MIN_FREQ_PATH, 0);
    
    // Reset CPU boost
    for (int i = 0; i < g_cache_count; i++) {
        if (g_cache[i].active) {
            apply_cpu_boost(g_cache[i].tid, 0);
        }
    }
    
    for (int i = 0; i < g_input_fd_count; i++) {
        close(g_input_fds[i]);
    }
    
    printf("✅ All resources released.\n");
    return EXIT_SUCCESS;
}

