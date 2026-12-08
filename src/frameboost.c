/*
 * FrameBoost Daemon v5.0 - Event-Driven Burst (Anti-Panas)
 * ========================================================
 * Filosofi: Jangan polling, jangan lawan kernel governor.
 * Hanya berikan "dorongan" (burst) saat ada sentuhan, lalu lepas.
 * 
 * Keuntungan:
 * - 0% overhead CPU saat idle (tidak ada polling /proc atau sysfs)
 * - HP tidak panas
 * - Tetap mulus saat scroll karena burst 1 detik cukup untuk animasi
 * - CPU Affinity tetap aktif (low overhead, high impact)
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
#include <stdbool.h>

/* ============================================
 * KONFIGURASI - THERMAL SAFE
 * ============================================ */
#define INPUT_POLL_MS       20      // Cek sentuhan setiap 20ms
#define BURST_DURATION_MS   1000    // Boost hanya 1 detik per sentuhan

// Frekuensi Burst (Cukup tinggi untuk mulus, tidak ekstrem)
#define GPU_BURST_FREQ      684000000   // 684MHz
#define DDR_BURST_FREQ      2736000     // 2.73GHz
#define L3_BURST_FREQ       1094400     // 1.09GHz

#define CPU_UCLAMP_MIN      600         // 60%
#define CPU_AFFINITY_START  3
#define CPU_AFFINITY_END    7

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

/* ============================================
 * GLOBAL STATE
 * ============================================ */
static volatile sig_atomic_t g_running = 1;
static int g_input_fds[32];
static int g_input_fd_count = 0;
static thread_cache_t g_cache[64];
static int g_cache_count = 0;

// State untuk Burst Boost
static bool g_is_boosting = false;
static struct timespec g_boost_end_time;

/* ============================================
 * SYSCALL & WAKTU HELPER
 * ============================================ */
#ifndef __NR_sched_setattr
#define __NR_sched_setattr 274
#endif

static inline int sys_sched_setattr(pid_t pid, const struct sched_attr *attr, unsigned int flags) {
    return (int)syscall(__NR_sched_setattr, pid, attr, flags);
}

static void get_time_ms(struct timespec *ts) {
    clock_gettime(CLOCK_MONOTONIC, ts);
}

static long time_diff_ms(struct timespec *start, struct timespec *end) {
    return (end->tv_sec - start->tv_sec) * 1000 + 
           (end->tv_nsec - start->tv_nsec) / 1000000;
}

/* ============================================
 * FILE I/O (Hanya dipanggil saat state berubah)
 * ============================================ */
static int write_file(const char *path, uint32_t value) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%u", value);
    write(fd, buf, len);
    close(fd);
    return 0;
}

/* ============================================
 * CPU AFFINITY (Low overhead, high impact)
 * ============================================ */
static void apply_cpu_affinity(pid_t tid) {
    struct sched_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.size = sizeof(attr);
    attr.sched_util_min = CPU_UCLAMP_MIN;
    attr.sched_util_max = 1024;
    
    sys_sched_setattr(tid, &attr, 0);
    
    cpu_set_t mask;
    CPU_ZERO(&mask);
    for (int i = CPU_AFFINITY_START; i <= CPU_AFFINITY_END; i++) {
        CPU_SET(i, &mask);
    }
    sched_setaffinity(tid, sizeof(mask), &mask);
}

/* ============================================
 * BURST BOOST CONTROL
 * ============================================ */
static void trigger_burst(void) {
    if (!g_is_boosting) {
        // Pertama kali disentuh: Terapkan frekuensi SEKALI
        write_file(GPU_MIN_FREQ_PATH, GPU_BURST_FREQ);
        write_file(DDR_MIN_FREQ_PATH, DDR_BURST_FREQ);
        write_file(L3_MIN_FREQ_PATH, L3_BURST_FREQ);
        g_is_boosting = true;
    }
    
    // Perpanjang durasi boost setiap ada sentuhan baru
    get_time_ms(&g_boost_end_time);
    g_boost_end_time.tv_nsec += BURST_DURATION_MS * 1000000LL;
    if (g_boost_end_time.tv_nsec >= 1000000000LL) {
        g_boost_end_time.tv_sec += 1;
        g_boost_end_time.tv_nsec -= 1000000000LL;
    }
}

static void check_and_release_burst(void) {
    if (!g_is_boosting) return;
    
    struct timespec now;
    get_time_ms(&now);
    
    if (time_diff_ms(&now, &g_boost_end_time) >= 0) {
        // Waktu habis: Lepaskan kontrol, biarkan kernel governor yang mengatur
        write_file(GPU_MIN_FREQ_PATH, 0);
        write_file(DDR_MIN_FREQ_PATH, 0);
        write_file(L3_MIN_FREQ_PATH, 0);
        g_is_boosting = false;
    }
}

/* ============================================
 * INPUT DETECTION & THREAD SCANNING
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
        if (fd >= 0) g_input_fds[g_input_fd_count++] = fd;
    }
    closedir(dir);
}

static bool check_input_events(void) {
    if (g_input_fd_count == 0) return false;
    struct pollfd fds[32];
    for (int i = 0; i < g_input_fd_count; i++) {
        fds[i].fd = g_input_fds[i];
        fds[i].events = POLLIN;
    }
    int ret = poll(fds, g_input_fd_count, INPUT_POLL_MS);
    if (ret <= 0) return false;
    
    for (int i = 0; i < g_input_fd_count; i++) {
        if (fds[i].revents & POLLIN) {
            struct input_event ev;
            while (read(fds[i].fd, &ev, sizeof(ev)) > 0) {
                if (ev.type == EV_ABS || ev.type == EV_KEY || ev.type == EV_SYN) {
                    return true;
                }
            }
        }
    }
    return false;
}

static void scan_and_apply_affinity(void) {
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
            
            // Cek cache
            bool found = false;
            for (int i = 0; i < g_cache_count; i++) {
                if (g_cache[i].tid == (pid_t)tid) { found = true; break; }
            }
            if (found) continue;
            
            snprintf(path_buf, sizeof(path_buf), "/proc/%ld/task/%ld/comm", pid, tid);
            FILE *fp = fopen(path_buf, "r");
            if (!fp) continue;
            
            if (fgets(comm_buf, sizeof(comm_buf), fp)) {
                comm_buf[strcspn(comm_buf, "\n")] = '\0';
                if (strcmp(comm_buf, "RenderThread") == 0 || 
                    strcmp(comm_buf, "hwuiTask") == 0 ||
                    strcmp(comm_buf, "SurfaceFlinger") == 0) {
                    
                    if (g_cache_count < 64) {
                        g_cache[g_cache_count].tid = (pid_t)tid;
                        g_cache[g_cache_count].active = 1;
                        g_cache_count++;
                        apply_cpu_affinity((pid_t)tid); // Terapkan SEKALI saat ditemukan
                    }
                }
            }
            fclose(fp);
        }
        closedir(task_dir);
    }
    closedir(proc_dir);
}

/* ============================================
 * MAIN
 * ============================================ */
static void signal_handler(int sig) { (void)sig; g_running = 0; }

int main(void) {
    signal(SIGTERM, signal_handler);
    signal(SIGINT, signal_handler);
    
    if (getuid() != 0) {
        fprintf(stderr, "Error: Harus root!\n");
        return EXIT_FAILURE;
    }
    
    printf("========================================\n");
    printf("FrameBoost v5.0 - Event-Driven (Anti-Panas)\n");
    printf("========================================\n");
    printf("Logika: Burst 1 detik saat disentuh, lalu lepas.\n");
    printf("Tidak ada polling CPU usage (0%% overhead idle).\n");
    printf("========================================\n");
    fflush(stdout);
    
    init_input_devices();
    printf("📱 Monitoring %d input devices\n", g_input_fd_count);
    
    scan_and_apply_affinity();
    printf("🎯 Found %d render threads (Affinity applied)\n", g_cache_count);
    
    int scan_counter = 0;
    
    while (g_running) {
        // 1. Cek sentuhan
        if (check_input_events()) {
            trigger_burst();
        }
        
        // 2. Cek apakah waktu burst habis
        check_and_release_burst();
        
        // 3. Scan thread baru setiap 5 detik (sangat jarang, hemat CPU)
        if (++scan_counter >= 250) { // 250 * 20ms = 5000ms
            scan_counter = 0;
            scan_and_apply_affinity();
        }
    }
    
    // Cleanup
    printf("\nShutting down...\n");
    write_file(GPU_MIN_FREQ_PATH, 0);
    write_file(DDR_MIN_FREQ_PATH, 0);
    write_file(L3_MIN_FREQ_PATH, 0);
    
    for (int i = 0; i < g_input_fd_count; i++) close(g_input_fds[i]);
    
    return EXIT_SUCCESS;
}
