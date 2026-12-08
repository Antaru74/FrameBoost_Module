/*
 * FrameBoost Daemon v7.0 - Adaptive Hysteresis (Spike & Sustained)
 * =================================================================
 * Menyelesaikan masalah "infinite boost" saat gaming.
 * 
 * Mekanisme 3 Fase:
 * 1. SPIKE (1 detik): 75% max freq + 100% uclamp (Untuk responsivitas awal UI/Game)
 * 2. SUSTAINED (Selama disentuh terus): 50% max freq + 60% uclamp (Stabil, anti-panas untuk gaming)
 * 3. IDLE (Lepas 200ms): 0% (Pendinginan maksimal)
 * 
 * Tetap 100% Hardware Agnostic (Auto-discover max freq).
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
 * KONFIGURASI HYSTERESIS
 * ============================================ */
#define INPUT_POLL_MS           20
#define RELEASE_TIMEOUT_MS      200     // Anggap lepas jika tidak ada sentuhan selama 200ms
#define SPIKE_DURATION_MS       1000    // Durasi fase SPIKE (1 detik)

// Persentase dari Max Frequency perangkat
#define SPIKE_FREQ_PERCENT      0.75    // 75% untuk responsivitas awal
#define SUSTAINED_FREQ_PERCENT  0.50    // 50% untuk stabilitas gaming jangka panjang (anti-panas)

#define UCLAMP_SPIKE            1024    // 100% prioritas
#define UCLAMP_SUSTAINED        600     // 60% prioritas
#define UCLAMP_IDLE             0

#define CPU_AFFINITY_START      3
#define CPU_AFFINITY_END        7

/* ============================================
 * PATHS
 * ============================================ */
#define GPU_AVAIL_FREQ_PATH     "/sys/class/kgsl/kgsl-3d0/devfreq/available_frequencies"
#define GPU_MAX_FREQ_PATH       "/sys/class/kgsl/kgsl-3d0/devfreq/max_freq"
#define GPU_MIN_FREQ_PATH       "/sys/class/kgsl/kgsl-3d0/devfreq/min_freq"

#define DDR_MAX_FREQ_PATH       "/sys/devices/system/cpu/bus_dcvs/DDR/hw_max_freq"
#define DDR_MIN_FREQ_PATH       "/sys/devices/system/cpu/bus_dcvs/DDR/min_freq"

#define L3_MAX_FREQ_PATH        "/sys/devices/system/cpu/bus_dcvs/L3/hw_max_freq"
#define L3_MIN_FREQ_PATH        "/sys/devices/system/cpu/bus_dcvs/L3/min_freq"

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

typedef enum {
    STATE_IDLE,
    STATE_SPIKE,
    STATE_SUSTAINED
} boost_state_t;

/* ============================================
 * GLOBAL STATE
 * ============================================ */
static volatile sig_atomic_t g_running = 1;
static int g_input_fds[32];
static int g_input_fd_count = 0;
static thread_cache_t g_cache[64];
static int g_cache_count = 0;

// Dinamis
static uint32_t g_gpu_spike_target = 0, g_gpu_sustained_target = 0;
static uint32_t g_ddr_spike_target = 0, g_ddr_sustained_target = 0;
static uint32_t g_l3_spike_target = 0, g_l3_sustained_target = 0;

// State Machine
static boost_state_t g_current_state = STATE_IDLE;
static struct timespec g_spike_end_time;
static struct timespec g_last_touch_time;

/* ============================================
 * HELPER FUNCTIONS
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

static int write_file(const char *path, uint32_t value) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%u", value);
    write(fd, buf, len);
    close(fd);
    return 0;
}

static uint32_t read_max_freq(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    uint32_t val = 0;
    fscanf(fp, "%u", &val);
    fclose(fp);
    return val;
}

static uint32_t read_highest_avail_freq(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    uint32_t max_val = 0, current_val = 0;
    while (fscanf(fp, "%u", &current_val) == 1) {
        if (current_val > max_val) max_val = current_val;
    }
    fclose(fp);
    return max_val > 0 ? max_val : read_max_freq(path);
}

/* ============================================
 * STATE MACHINE & APPLY
 * ============================================ */
static void apply_hardware_state(boost_state_t state) {
    uint32_t gpu_target, ddr_target, l3_target, uclamp_val;

    switch (state) {
        case STATE_SPIKE:
            gpu_target = g_gpu_spike_target;
            ddr_target = g_ddr_spike_target;
            l3_target = g_l3_spike_target;
            uclamp_val = UCLAMP_SPIKE;
            break;
        case STATE_SUSTAINED:
            gpu_target = g_gpu_sustained_target;
            ddr_target = g_ddr_sustained_target;
            l3_target = g_l3_sustained_target;
            uclamp_val = UCLAMP_SUSTAINED;
            break;
        case STATE_IDLE:
        default:
            gpu_target = 0;
            ddr_target = 0;
            l3_target = 0;
            uclamp_val = UCLAMP_IDLE;
            break;
    }

    // Tulis ke sysfs HANYA jika berubah (mengurangi I/O overhead)
    write_file(GPU_MIN_FREQ_PATH, gpu_target);
    write_file(DDR_MIN_FREQ_PATH, ddr_target);
    write_file(L3_MIN_FREQ_PATH, l3_target);

    // Terapkan ke semua RenderThread
    for (int i = 0; i < g_cache_count; i++) {
        if (g_cache[i].active) {
            struct sched_attr attr;
            memset(&attr, 0, sizeof(attr));
            attr.size = sizeof(attr);
            attr.sched_util_min = uclamp_val;
            attr.sched_util_max = 1024;
            sys_sched_setattr(g_cache[i].tid, &attr, 0);

            if (uclamp_val > 0) {
                cpu_set_t mask;
                CPU_ZERO(&mask);
                for (int c = CPU_AFFINITY_START; c <= CPU_AFFINITY_END; c++) CPU_SET(c, &mask);
                sched_setaffinity(g_cache[i].tid, sizeof(mask), &mask);
            }
        }
    }
}

static void transition_to_state(boost_state_t new_state) {
    if (g_current_state == new_state) return;
    
    g_current_state = new_state;
    apply_hardware_state(new_state);
}

/* ============================================
 * INPUT & THREAD SCANNING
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
    
    bool touched = false;
    for (int i = 0; i < g_input_fd_count; i++) {
        if (fds[i].revents & POLLIN) {
            struct input_event ev;
            while (read(fds[i].fd, &ev, sizeof(ev)) > 0) {
                if (ev.type == EV_ABS || ev.type == EV_KEY || ev.type == EV_SYN) {
                    touched = true;
                }
            }
        }
    }
    
    if (touched) {
        get_time_ms(&g_last_touch_time);
    }
    return touched;
}

static void scan_and_cache_threads(void) {
    DIR *proc_dir = opendir("/proc");
    if (!proc_dir) return;
    struct dirent *proc_entry;
    char path_buf[256], comm_buf[64];
    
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
    printf("FrameBoost v7.0 - Adaptive Hysteresis\n");
    printf("========================================\n");
    printf("Mekanisme: Spike (1s) -> Sustained (Gaming) -> Idle\n");
    printf("========================================\n");
    fflush(stdout);
    
    // 1. Auto-Discovery
    uint32_t gpu_max = read_highest_avail_freq(GPU_AVAIL_FREQ_PATH);
    uint32_t ddr_max = read_max_freq(DDR_MAX_FREQ_PATH);
    uint32_t l3_max = read_max_freq(L3_MAX_FREQ_PATH);
    
    if (gpu_max > 0) {
        g_gpu_spike_target = (uint32_t)(gpu_max * SPIKE_FREQ_PERCENT);
        g_gpu_sustained_target = (uint32_t)(gpu_max * SUSTAINED_FREQ_PERCENT);
    }
    if (ddr_max > 0) {
        g_ddr_spike_target = (uint32_t)(ddr_max * SPIKE_FREQ_PERCENT);
        g_ddr_sustained_target = (uint32_t)(ddr_max * SUSTAINED_FREQ_PERCENT);
    }
    if (l3_max > 0) {
        g_l3_spike_target = (uint32_t)(l3_max * SPIKE_FREQ_PERCENT);
        g_l3_sustained_target = (uint32_t)(l3_max * SUSTAINED_FREQ_PERCENT);
    }
    
    printf("✅ GPU: Spike %uMHz / Sustained %uMHz\n", g_gpu_spike_target/1000000, g_gpu_sustained_target/1000000);
    printf("✅ DDR: Spike %uMHz / Sustained %uMHz\n", g_ddr_spike_target/1000, g_ddr_sustained_target/1000);
    
    init_input_devices();
    scan_and_cache_threads();
    printf("🎯 Found %d render threads\n", g_cache_count);
    
    int scan_counter = 0;
    get_time_ms(&g_last_touch_time);
    
    // 2. Main Loop
    while (g_running) {
        bool is_touched = check_input_events();
        struct timespec now;
        get_time_ms(&now);
        
        if (is_touched) {
            if (g_current_state == STATE_IDLE) {
                // Mulai SPIKE
                transition_to_state(STATE_SPIKE);
                g_spike_end_time = now;
                g_spike_end_time.tv_nsec += SPIKE_DURATION_MS * 1000000LL;
                if (g_spike_end_time.tv_nsec >= 1000000000LL) {
                    g_spike_end_time.tv_sec += 1;
                    g_spike_end_time.tv_nsec -= 1000000000LL;
                }
            } else if (g_current_state == STATE_SPIKE) {
                // Cek apakah waktu SPIKE habis
                if (time_diff_ms(&now, &g_spike_end_time) >= 0) {
                    // Turun ke SUSTAINED (Anti-panas untuk gaming)
                    transition_to_state(STATE_SUSTAINED);
                }
            }
            // Jika sudah STATE_SUSTAINED, tetap di sana selama disentuh
        } else {
            // Tidak ada sentuhan
            if (g_current_state != STATE_IDLE && time_diff_ms(&g_last_touch_time, &now) >= RELEASE_TIMEOUT_MS) {
                // Lepas setelah 200ms tidak disentuh
                transition_to_state(STATE_IDLE);
            }
        }
        
        // Scan thread baru setiap 5 detik
        if (++scan_counter >= 250) {
            scan_counter = 0;
            scan_and_cache_threads();
        }
    }
    
    // Cleanup
    printf("\nShutting down...\n");
    transition_to_state(STATE_IDLE);
    for (int i = 0; i < g_input_fd_count; i++) close(g_input_fds[i]);
    
    return EXIT_SUCCESS;
}

