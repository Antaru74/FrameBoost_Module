/*
 * FrameBoost Daemon - Native C Implementation
 * ============================================
 * Optimasi penjadwalan frame system-wide untuk Android kernel 6.1+ (GKI)
 * 
 * Cara kerja:
 * 1. Scan semua thread di sistem via /proc
 * 2. Cari thread bernama "RenderThread" atau "hwuiTask"
 * 3. Terapkan uclamp_min via syscall sched_setattr
 * 4. Berikan cooldown untuk menghemat baterai
 * 
 * Compile dengan: aarch64-linux-android30-clang -O3 -static -fPIE -pie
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

/* ============================================
 * KONFIGURASI
 * ============================================ */
#define BOOST_LEVEL         716     // ~70% dari 1024 (core Performance)
#define BOOST_DURATION_SEC  2       // Durasi boost dalam detik
#define COOLDOWN_SEC        1       // Durasi cooldown dalam detik
#define MAX_THREADS         256     // Maksimum thread yang di-track

/* ============================================
 * STRUKTUR DATA
 * ============================================ */

// Struktur sched_attr untuk syscall sched_setattr
struct sched_attr {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t  sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime;
    uint64_t sched_deadline;
    uint64_t sched_period;
    uint32_t sched_util_min;  // uclamp_min (0-1024)
    uint32_t sched_util_max;  // uclamp_max (0-1024)
};

// Cache untuk thread yang sudah ditemukan (mengurangi overhead)
typedef struct {
    pid_t tid;
    char  name[64];
    int   active;
} thread_cache_t;

/* ============================================
 * SYSCALL WRAPPER
 * ============================================ */

// Syscall number untuk arm64 (aarch64)
#ifndef __NR_sched_setattr
#define __NR_sched_setattr 274
#endif

#ifndef __NR_sched_getattr
#define __NR_sched_getattr 275
#endif

// Wrapper untuk syscall sched_setattr
static inline int sys_sched_setattr(pid_t pid, const struct sched_attr *attr, unsigned int flags) {
    return (int)syscall(__NR_sched_setattr, pid, attr, flags);
}

/* ============================================
 * GLOBAL STATE
 * ============================================ */
static volatile sig_atomic_t g_running = 1;
static thread_cache_t g_cache[MAX_THREADS];
static int g_cache_count = 0;

/* ============================================
 * SIGNAL HANDLER
 * ============================================ */
static void signal_handler(int sig) {
    (void)sig;
    g_running = 0;
}

/* ============================================
 * UCLAMP FUNCTIONS
 * ============================================ */

// Terapkan uclamp_min ke thread tertentu
static int apply_uclamp(pid_t tid, uint32_t util_min) {
    struct sched_attr attr;
    memset(&attr, 0, sizeof(attr));
    
    attr.size = sizeof(attr);
    attr.sched_flags = 0;
    attr.sched_util_min = util_min;
    attr.sched_util_max = 1024;
    
    if (sys_sched_setattr(tid, &attr, 0) == -1) {
        return -1;  // Thread mungkin sudah mati atau tidak punya izin
    }
    return 0;
}

// Cek apakah thread sudah ada di cache
static int cache_find(pid_t tid) {
    for (int i = 0; i < g_cache_count; i++) {
        if (g_cache[i].tid == tid && g_cache[i].active) {
            return i;
        }
    }
    return -1;
}

// Tambahkan thread ke cache
static void cache_add(pid_t tid, const char *name) {
    if (g_cache_count >= MAX_THREADS) return;
    
    g_cache[g_cache_count].tid = tid;
    strncpy(g_cache[g_cache_count].name, name, sizeof(g_cache[g_cache_count].name) - 1);
    g_cache[g_cache_count].name[sizeof(g_cache[g_cache_count].name) - 1] = '\0';
    g_cache[g_cache_count].active = 1;
    g_cache_count++;
}

// Invalidate cache entry
static void cache_invalidate(pid_t tid) {
    for (int i = 0; i < g_cache_count; i++) {
        if (g_cache[i].tid == tid) {
            g_cache[i].active = 0;
            return;
        }
    }
}

/* ============================================
 * THREAD SCANNING
 * ============================================ */

// Scan dan boost semua thread rendering
static void scan_and_boost(uint32_t util_min) {
    DIR *proc_dir = opendir("/proc");
    if (!proc_dir) return;
    
    struct dirent *proc_entry;
    char path_buf[256];
    char comm_buf[64];
    
    // Iterasi semua proses
    while ((proc_entry = readdir(proc_dir)) != NULL) {
        // Hanya proses direktori (PID)
        if (proc_entry->d_type != DT_DIR) continue;
        
        // Parse PID
        char *endptr;
        long pid = strtol(proc_entry->d_name, &endptr, 10);
        if (*endptr != '\0') continue;
        if (pid <= 0) continue;
        
        // Buka direktori task (thread) dari proses ini
        snprintf(path_buf, sizeof(path_buf), "/proc/%ld/task", pid);
        DIR *task_dir = opendir(path_buf);
        if (!task_dir) continue;
        
        struct dirent *task_entry;
        
        // Iterasi semua thread dalam proses ini
        while ((task_entry = readdir(task_dir)) != NULL) {
            if (task_entry->d_type != DT_DIR) continue;
            
            // Parse TID
            long tid = strtol(task_entry->d_name, &endptr, 10);
            if (*endptr != '\0') continue;
            if (tid <= 0) continue;
            
            // Cek cache dulu (optimasi)
            int cache_idx = cache_find((pid_t)tid);
            if (cache_idx >= 0) {
                // Thread sudah dikenal, langsung boost
                if (apply_uclamp((pid_t)tid, util_min) == -1) {
                    cache_invalidate((pid_t)tid);
                }
                continue;
            }
            
            // Baca nama thread
            snprintf(path_buf, sizeof(path_buf), "/proc/%ld/task/%ld/comm", pid, tid);
            FILE *fp = fopen(path_buf, "r");
            if (!fp) continue;
            
            if (fgets(comm_buf, sizeof(comm_buf), fp)) {
                // Hapus newline
                comm_buf[strcspn(comm_buf, "\n")] = '\0';
                
                // Cek apakah ini thread rendering
                if (strcmp(comm_buf, "RenderThread") == 0 || 
                    strcmp(comm_buf, "hwuiTask") == 0 ||
                    strcmp(comm_buf, "sf") == 0 ||
                    strcmp(comm_buf, "SurfaceFlinger") == 0) {
                    
                    // Terapkan uclamp_min
                    if (apply_uclamp((pid_t)tid, util_min) == 0) {
                        cache_add((pid_t)tid, comm_buf);
                    }
                }
            }
            fclose(fp);
        }
        closedir(task_dir);
    }
    closedir(proc_dir);
}

// Reset semua thread yang di-boost ke normal
static void reset_all_boosted(void) {
    for (int i = 0; i < g_cache_count; i++) {
        if (g_cache[i].active) {
            apply_uclamp(g_cache[i].tid, 0);
        }
    }
}

/* ============================================
 * MAIN
 * ============================================ */
int main(void) {
    // Setup signal handlers untuk graceful shutdown
    signal(SIGTERM, signal_handler);
    signal(SIGINT, signal_handler);
    
    // Pastikan berjalan sebagai root
    if (getuid() != 0) {
        fprintf(stderr, "Error: Daemon harus dijalankan sebagai root!\n");
        return EXIT_FAILURE;
    }
    
    // Logging startup
    printf("========================================\n");
    printf("FrameBoost Daemon v1.0\n");
    printf("========================================\n");
    printf("Target threads:\n");
    printf("  - RenderThread\n");
    printf("  - hwuiTask\n");
    printf("  - sf (SurfaceFlinger)\n");
    printf("  - SurfaceFlinger\n");
    printf("Boost level: %d/1024 (%.1f%%)\n", BOOST_LEVEL, (BOOST_LEVEL * 100.0) / 1024.0);
    printf("Cycle: %ds boost, %ds cooldown\n", BOOST_DURATION_SEC, COOLDOWN_SEC);
    printf("========================================\n");
    fflush(stdout);
    
    // Loop utama daemon
    while (g_running) {
        // FASE 1: BOOST
        scan_and_boost(BOOST_LEVEL);
        
        // Sleep dengan interrupt check
        for (int i = 0; i < BOOST_DURATION_SEC && g_running; i++) {
            sleep(1);
        }
        if (!g_running) break;
        
        // FASE 2: COOLDOWN
        reset_all_boosted();
        
        for (int i = 0; i < COOLDOWN_SEC && g_running; i++) {
            sleep(1);
        }
    }
    
    // Cleanup sebelum exit
    printf("\nFrameBoost Daemon shutting down...\n");
    reset_all_boosted();
    printf("All threads reset to normal.\n");
    
    return EXIT_SUCCESS;
}
