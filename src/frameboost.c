/*
 * FrameBoost Daemon v3.0 - Ultra-Responsive Frame-Aware Scheduling
 * =================================================================
 * Optimasi untuk SM8635 (Snapdragon 8s Gen 3)
 * CPU Topology: 0-2 (Little), 3-6 (Big), 7 (Prime)
 * 
 * Fitur utama:
 * 1. Input detection (20ms poll) - super responsif
 * 2. SurfaceFlinger jank detection via DRM stats (bukan popen!)
 * 3. Smart GPU boost (684MHz, bukan max 1100MHz)
 * 4. CPU affinity ke big/prime cores (CPU 3-7)
 * 5. Memory bandwidth boost (DDR/L3/LLCC)
 * 6. Tidak hardcore - moderat dan hemat baterai
 * 
 * Compile: aarch64-linux-android30-clang -O3 -static -fPIE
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
#include <sys/stat.h>
#include <errno.h>
#include <sched.h>
#include <stdint.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <linux/input.h>

/* ============================================
 * KONFIGURASI - SM8635 OPTIMIZED
 * ============================================ */

// Timing (super responsif)
#define INPUT_POLL_MS       20      // 20ms - sangat cepat
#define THREAD_CHECK_MS     100     // 100ms
#define SF_CHECK_MS         100     // 100ms - deteksi jank cepat
#define BOOST_DURATION_MS   300     // 300ms boost (singkat, hemat)

// CPU boost (moderat, tidak hardcore)
#define CPU_UCLAMP_MIN      600     // ~60% dari 1024
#define CPU_AFFINITY_START  3       // Big cores start
#define CPU_AFFINITY_END    7       // Prime core

// GPU boost (menengah, bukan max)
// Available: 255, 353, 500, 633, 684, 736, 835, 900, 950, 1000, 1100 MHz
#define GPU_MIN_FREQ_BOOST  684000000  // 684MHz (menengah, cukup untuk blur)

// Memory bandwidth boost (75% dari max, tidak hardcore)
// DDR max: 4224MHz, kita boost ke 3187MHz
#define DDR_FREQ_BOOST      3187000
// L3 max: 1593MHz, kita boost ke 1209MHz
#define L3_FREQ_BOOST       1209600
// LLCC max: 1066MHz, kita boost ke 806MHz
#define LLCC_FREQ_BOOST     806000

// Jank detection threshold
#define SF_CPU_USAGE_THRESHOLD  30  // Jika SF CPU usage > 30%, anggap jank

/* ============================================
 * PATHS - SM8635 SPECIFIC
 * ============================================ */

// GPU paths
#define GPU_MIN_FREQ_PATH   "/sys/class/kgsl/kgsl-3d0/devfreq/min_freq"
#define GPU_CUR_FREQ_PATH   "/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq"

// Memory paths
#define DDR_MIN_FREQ_PATH   "/sys/devices/system/cpu/bus_dcvs/DDR/min_freq"
#define L3_MIN_FREQ_PATH    "/sys/devices/system/cpu/bus_dcvs/L3/min_freq"
#define LLCC_MIN_FREQ_PATH  "/sys/devices/system/cpu/bus_dcvs/LLCC/min_freq"

// DRM paths untuk jank detection
#define DRM_MEASURED_FPS    "/sys/class/drm/card0/sde-crtc-0/measured_fps"
#define DRM_UNDERRUN_COUNT  "/sys/class/drm/card0/sde-crtc-0/underrun_count"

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

/* ============================================
 * GLOBAL STATE
 * ============================================ */
static volatile sig_atomic_t g_running = 1;
static int g_input_fds[32];
static int g_input_fd_count = 0;
static thread_cache_t g_cache[64];
static int g_cache_count = 0;
static int g_boost_active = 0;
static struct timespec g_boost_end_time;
static pid_t g_sf_pid = -1;
static long long g_sf_prev_cpu_time = 0;
static struct timespec g_sf_prev_check_time;
static int g_drm_available = 0;
static long g_prev_underrun_count = -1;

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

static int is_boost_expired(void) {
    struct timespec now;
    get_time_ms(&now);
    return time_diff_ms(&now, &g_boost_end_time) >= 0;
}

/* ============================================
 * FILE I/O HELPER
 * ============================================ */
static int write_file(const char *path, const char *value) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    
    int ret = write(fd, value, strlen(value));
    close(fd);
    return ret;
}

static int read_file_long(const char *path, long *value) {
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    
    if (fscanf(fp, "%ld", value) != 1) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    return 0;
}

/* ============================================
 * CPU BOOST (uclamp + affinity)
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
    
    // Set CPU affinity ke big/prime cores (CPU 3-7)
    cpu_set_t mask;
    CPU_ZERO(&mask);
    for (int i = CPU_AFFINITY_START; i <= CPU_AFFINITY_END; i++) {
        CPU_SET(i, &mask);
    }
    
    if (sched_setaffinity(tid, sizeof(mask), &mask) == -1) {
        // Affinity gagal, tapi uclamp berhasil, tetap OK
        return 0;
    }
    
    return 0;
}

/* ============================================
 * GPU BOOST (Smart, tidak hardcore)
 * ============================================ */
static void boost_gpu(int enable) {
    char value[32];
    
    if (enable) {
        snprintf(value, sizeof(value), "%d", GPU_MIN_FREQ_BOOST);
    } else {
        snprintf(value, sizeof(value), "0");
    }
    
    write_file(GPU_MIN_FREQ_PATH, value);
}

/* ============================================
 * MEMORY BANDWIDTH BOOST
 * ============================================ */
static void boost_memory(int enable) {
    char value[32];
    
    if (enable) {
        // DDR
        snprintf(value, sizeof(value), "%d", DDR_FREQ_BOOST);
        write_file(DDR_MIN_FREQ_PATH, value);
        
        // L3
        snprintf(value, sizeof(value), "%d", L3_FREQ_BOOST);
        write_file(L3_MIN_FREQ_PATH, value);
        
        // LLCC
        snprintf(value, sizeof(value), "%d", LLCC_FREQ_BOOST);
        write_file(LLCC_MIN_FREQ_PATH, value);
    } else {
        // Reset ke 0 (governor yang mengatur)
        write_file(DDR_MIN_FREQ_PATH, "0");
        write_file(L3_MIN_FREQ_PATH, "0");
        write_file(LLCC_MIN_FREQ_PATH, "0");
    }
}

/* ============================================
 * BOOST CONTROL
 * ============================================ */
static void activate_boost(void) {
    if (g_boost_active) {
        // Perpanjang durasi boost
        get_time_ms(&g_boost_end_time);
        g_boost_end_time.tv_nsec += BOOST_DURATION_MS * 1000000LL;
        if (g_boost_end_time.tv_nsec >= 1000000000LL) {
            g_boost_end_time.tv_sec += 1;
            g_boost_end_time.tv_nsec -= 1000000000LL;
        }
        return;
    }
    
    // Aktifkan CPU boost
    for (int i = 0; i < g_cache_count; i++) {
        if (g_cache[i].active) {
            apply_cpu_boost(g_cache[i].tid, CPU_UCLAMP_MIN);
        }
    }
    
    // Aktifkan GPU boost
    boost_gpu(1);
    
    // Aktifkan memory boost
    boost_memory(1);
    
    g_boost_active = 1;
    get_time_ms(&g_boost_end_time);
    g_boost_end_time.tv_nsec += BOOST_DURATION_MS * 1000000LL;
    if (g_boost_end_time.tv_nsec >= 1000000000LL) {
        g_boost_end_time.tv_sec += 1;
        g_boost_end_time.tv_nsec -= 1000000000LL;
    }
}

static void deactivate_boost(void) {
    if (!g_boost_active) return;
    
    // Reset CPU
    for (int i = 0; i < g_cache_count; i++) {
        if (g_cache[i].active) {
            apply_cpu_boost(g_cache[i].tid, 0);
        }
    }
    
    // Reset GPU
    boost_gpu(0);
    
    // Reset memory
    boost_memory(0);
    
    g_boost_active = 0;
}

/* ============================================
 * DETEKSI 1: INPUT EVENT (20ms poll)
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
    
    // Poll dengan timeout 20ms (super cepat!)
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
 * DETEKSI 2: SURFACEFLINGER JANK (via DRM stats)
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

static int check_drm_jank(void) {
    // Cek underrun count (indikator jank paling reliable)
    long underrun_count = 0;
    if (read_file_long(DRM_UNDERRUN_COUNT, &underrun_count) == 0) {
        if (g_prev_underrun_count >= 0 && underrun_count > g_prev_underrun_count) {
            g_prev_underrun_count = underrun_count;
            return 1; // Ada underrun baru = jank!
        }
        g_prev_underrun_count = underrun_count;
    }
    
    return 0;
}

static int check_sf_cpu_jank(void) {
    if (g_sf_pid < 0) return 0;
    
    // Baca CPU time SurfaceFlinger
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
        long cpu_usage_percent = (cpu_delta * 10) * 100 / time_delta_ms;
        
        g_sf_prev_cpu_time = current_cpu_time;
        get_time_ms(&g_sf_prev_check_time);
        
        return cpu_usage_percent > SF_CPU_USAGE_THRESHOLD;
    }
    
    g_sf_prev_cpu_time = current_cpu_time;
    get_time_ms(&g_sf_prev_check_time);
    
    return 0;
}

static int detect_jank(void) {
    // Prioritas 1: DRM underrun detection (paling reliable)
    if (g_drm_available && check_drm_jank()) {
        return 1;
    }
    
    // Prioritas 2: SurfaceFlinger CPU usage
    if (check_sf_cpu_jank()) {
        return 1;
    }
    
    return 0;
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
                    strcmp(comm_buf, "SurfaceFlinger") == 0 ||
                    strcmp(comm_buf, "Composer") == 0) {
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
    printf("FrameBoost v3.0 - Ultra-Responsive\n");
    printf("========================================\n");
    printf("SM8635 Optimized (SD 8s Gen 3)\n");
    printf("CPU: 0-2 (Little), 3-6 (Big), 7 (Prime)\n");
    printf("----------------------------------------\n");
    printf("Deteksi:\n");
    printf("  ✓ Input events (20ms poll)\n");
    printf("  ✓ SurfaceFlinger jank (DRM stats)\n");
    printf("  ✓ SF CPU usage fallback\n");
    printf("----------------------------------------\n");
    printf("Boost:\n");
    printf("  • CPU: uclamp_min=600, affinity=3-7\n");
    printf("  • GPU: min_freq=684MHz\n");
    printf("  • DDR: 3187MHz, L3: 1209MHz\n");
    printf("  • Duration: 300ms\n");
    printf("========================================\n");
    fflush(stdout);
    
    // Inisialisasi
    init_input_devices();
    printf("📱 Monitoring %d input devices\n", g_input_fd_count);
    
    scan_render_threads();
    printf("🎯 Found %d render threads\n", g_cache_count);
    
    g_sf_pid = find_surfaceflinger_pid();
    if (g_sf_pid > 0) {
        printf("🖥️  SurfaceFlinger PID: %d\n", g_sf_pid);
    }
    
    // Cek apakah DRM stats available
    long test_value;
    if (read_file_long(DRM_UNDERRUN_COUNT, &test_value) == 0) {
        g_drm_available = 1;
        printf("✅ DRM jank detection available\n");
    } else {
        printf("⚠️  DRM not available, using SF CPU fallback\n");
    }
    
    printf("========================================\n");
    printf("🚀 FrameBoost active!\n");
    printf("========================================\n");
    fflush(stdout);
    
    int check_counter = 0;
    
    // Main loop - EVENT DRIVEN
    while (g_running) {
        // 1. DETEKSI INPUT (20ms poll - super cepat!)
        if (check_input_events()) {
            activate_boost();
        }
        
        // 2. DETEKSI JANK (setiap 100ms)
        check_counter++;
        if (check_counter >= 5) { // 5 * 20ms = 100ms
            check_counter = 0;
            
            // Rescan threads setiap 50 iterasi (1 detik)
            static int scan_counter = 0;
            if (++scan_counter >= 50) {
                scan_counter = 0;
                scan_render_threads();
                
                // Refresh SF PID jika perlu
                if (g_sf_pid < 0) {
                    g_sf_pid = find_surfaceflinger_pid();
                }
            }
            
            // Cek jank
            if (detect_jank()) {
                activate_boost();
            }
        }
        
        // 3. CEK EXPIRED BOOST
        if (g_boost_active && is_boost_expired()) {
            deactivate_boost();
        }
    }
    
    // Cleanup
    printf("\nShutting down...\n");
    deactivate_boost();
    
    for (int i = 0; i < g_input_fd_count; i++) {
        close(g_input_fds[i]);
    }
    
    printf("✅ All resources released.\n");
    return EXIT_SUCCESS;
}

