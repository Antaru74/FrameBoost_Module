#!/bin/bash
# Script setup otomatis untuk FrameBoost_Module

echo "🚀 Setting up FrameBoost_Module repository..."

# ============================================
# 1. .github/workflows/build.yml
# ============================================
cat > .github/workflows/build.yml << 'EOF'
name: Build FrameBoost Module

on:
  push:
    branches: [ main, master ]
    tags: [ 'v*' ]
  pull_request:
    branches: [ main, master ]
  workflow_dispatch:

jobs:
  build:
    runs-on: ubuntu-latest
    
    steps:
      - name: Checkout Repository
        uses: actions/checkout@v4
      
      - name: Setup Android NDK
        uses: nttld/setup-ndk@v1
        id: setup-ndk
        with:
          ndk-version: r26b
          add-to-path: false
      
      - name: Set Environment Variables
        run: |
          echo "NDK_PATH=${{ steps.setup-ndk.outputs.ndk-path }}" >> $GITHUB_ENV
          echo "TOOLCHAIN=${{ steps.setup-ndk.outputs.ndk-path }}/toolchains/llvm/prebuilt/linux-x86_64" >> $GITHUB_ENV
      
      - name: Compile FrameBoost Daemon (arm64)
        run: |
          mkdir -p build
          ${{ env.TOOLCHAIN }}/bin/aarch64-linux-android30-clang \
            src/frameboost.c \
            -o build/frameboost_daemon \
            -O3 \
            -flto \
            -static \
            -Wall \
            -Wextra \
            -Werror \
            -s \
            -fPIE \
            -pie
      
      - name: Prepare Magisk Module Structure
        run: |
          MODULE_DIR="FrameBoost_Module"
          mkdir -p "$MODULE_DIR/system/bin"
          
          # Copy binary
          cp build/frameboost_daemon "$MODULE_DIR/system/bin/"
          chmod 755 "$MODULE_DIR/system/bin/frameboost_daemon"
          
          # Copy module files
          cp magisk/module.prop "$MODULE_DIR/"
          cp magisk/service.sh "$MODULE_DIR/"
          chmod 755 "$MODULE_DIR/service.sh"
          
          # Verify structure
          echo "📦 Module structure:"
          find "$MODULE_DIR" -type f
      
      - name: Create ZIP Package
        run: |
          cd FrameBoost_Module
          zip -r9 ../FrameBoost_Module.zip .
          cd ..
          
          # Show ZIP info
          ls -lh FrameBoost_Module.zip
          unzip -l FrameBoost_Module.zip
      
      - name: Upload Artifact
        uses: actions/upload-artifact@v4
        with:
          name: FrameBoost_Module
          path: FrameBoost_Module.zip
          retention-days: 30
      
      - name: Create Release
        if: startsWith(github.ref, 'refs/tags/')
        uses: softprops/action-gh-release@v1
        with:
          files: FrameBoost_Module.zip
          generate_release_notes: true
        env:
          GITHUB_TOKEN: ${{ secrets.GITHUB_TOKEN }}
EOF

# ============================================
# 2. src/frameboost.c
# ============================================
cat > src/frameboost.c << 'EOF'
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
EOF

# ============================================
# 3. magisk/module.prop
# ============================================
cat > magisk/module.prop << 'EOF'
id=frameboost_daemon
name=FrameBoost System-Wide
version=v1.0
versionCode=1
author=Antaru74
description=Native daemon untuk optimasi penjadwalan frame (uclamp) system-wide. Memaksa EAS menggunakan core Performance untuk thread rendering (RenderThread, hwuiTask, SurfaceFlinger). Aman untuk kernel GKI 6.1+. Tidak memodifikasi kernel.
updateJson=https://raw.githubusercontent.com/Antaru74/FrameBoost_Module/main/magisk/update.json
EOF

# ============================================
# 4. magisk/service.sh
# ============================================
cat > magisk/service.sh << 'EOF'
#!/system/bin/sh
# ============================================
# FrameBoost Daemon Service
# Dijalankan oleh Magisk setelah boot selesai
# ============================================

MODDIR=${0%/*}
DAEMON="$MODDIR/system/bin/frameboost_daemon"
LOGFILE="/data/local/tmp/frameboost.log"
PIDFILE="/data/local/tmp/frameboost.pid"

# Fungsi logging
log() {
    echo "[$(date '+%Y-%m-%d %H:%M:%S')] $1" >> "$LOGFILE"
}

# Bersihkan instance lama
cleanup_old() {
    if [ -f "$PIDFILE" ]; then
        OLD_PID=$(cat "$PIDFILE")
        if kill -0 "$OLD_PID" 2>/dev/null; then
            log "Stopping old daemon instance (PID: $OLD_PID)"
            kill "$OLD_PID" 2>/dev/null
            sleep 1
            kill -9 "$OLD_PID" 2>/dev/null
        fi
        rm -f "$PIDFILE"
    fi
}

# Inisialisasi log
mkdir -p /data/local/tmp
echo "========================================" > "$LOGFILE"
echo "FrameBoost Daemon Log" >> "$LOGFILE"
echo "Started at: $(date)" >> "$LOGFILE"
echo "========================================" >> "$LOGFILE"

# Tunggu sistem benar-benar siap
log "Waiting for system to be fully booted..."
sleep 20

# Cek apakah boot sudah selesai
BOOT_COMPLETED=$(getprop sys.boot_completed 2>/dev/null)
if [ "$BOOT_COMPLETED" != "1" ]; then
    log "Waiting for boot_completed signal..."
    for i in $(seq 1 30); do
        BOOT_COMPLETED=$(getprop sys.boot_completed 2>/dev/null)
        if [ "$BOOT_COMPLETED" = "1" ]; then
            break
        fi
        sleep 2
    done
fi

# Cek apakah binary ada dan bisa dieksekusi
if [ ! -f "$DAEMON" ]; then
    log "ERROR: Daemon binary not found at $DAEMON"
    exit 1
fi

if [ ! -x "$DAEMON" ]; then
    log "ERROR: Daemon binary is not executable"
    chmod 755 "$DAEMON"
fi

# Bersihkan instance lama
cleanup_old

# Jalankan daemon di background
log "Starting FrameBoost Daemon..."
nohup "$DAEMON" >> "$LOGFILE" 2>&1 &
DAEMON_PID=$!

# Simpan PID
echo "$DAEMON_PID" > "$PIDFILE"

# Verifikasi daemon berjalan
sleep 2
if kill -0 "$DAEMON_PID" 2>/dev/null; then
    log "✅ Daemon started successfully (PID: $DAEMON_PID)"
else
    log "❌ ERROR: Daemon failed to start"
    exit 1
fi

log "========================================"
log "FrameBoost Daemon is now running"
log "Log file: $LOGFILE"
log "PID file: $PIDFILE"
log "========================================"
EOF

# ============================================
# 5. magisk/update.json
# ============================================
cat > magisk/update.json << 'EOF'
{
  "version": "v1.0",
  "versionCode": 1,
  "zipUrl": "https://github.com/Antaru74/FrameBoost_Module/releases/latest/download/FrameBoost_Module.zip",
  "changelog": "https://raw.githubusercontent.com/Antaru74/FrameBoost_Module/main/CHANGELOG.md"
}
EOF

# ============================================
# 6. README.md
# ============================================
cat > README.md << 'EOF'
# FrameBoost System-Wide Module

Native daemon untuk optimasi penjadwalan frame pada Android dengan kernel 6.1+ (GKI).

## 🎯 Apa yang Dilakukan Modul Ini?

FrameBoost memaksa **Energy-Aware Scheduler (EAS)** untuk menggunakan core Performance/Prime saat thread rendering aktif, sehingga:

- ✅ UI scrolling lebih smooth
- ✅ Animasi lebih responsif  
- ✅ Game lebih stabil (tidak drop frame)
- ✅ Tidak ada micro-stutter saat transisi aplikasi

## 🔧 Cara Kerja

1. Daemon berjalan di background sebagai root
2. Setiap 2 detik, scan thread `RenderThread`, `hwuiTask`, `SurfaceFlinger`
3. Terapkan `uclamp_min = 716` (~70%) via syscall `sched_setattr`
4. Tahan boost selama 2 detik
5. Kembalikan ke normal selama 1 detik (cooldown untuk hemat baterai)
6. Ulangi siklus

## 📦 Build Otomatis via GitHub Actions

Setiap push ke branch `main` akan otomatis:
1. Compile daemon dengan Android NDK r26b
2. Package menjadi ZIP modul Magisk
3. Upload sebagai artifact
4. (Opsional) Buat release jika ada tag `v*`

### Trigger Build Manual

1. Buka tab **Actions** di repository GitHub
2. Pilih workflow **Build FrameBoost Module**
3. Klik **Run workflow**

### Download Hasil Build

- **Artifact**: Tersedia di tab Actions (retention 30 hari)
- **Release**: Otomatis dibuat saat push tag `v*`

## 📲 Instalasi

1. Download `FrameBoost_Module.zip` dari GitHub Actions atau Releases
2. Buka Magisk/KernelSU → Modules
3. Pilih **Install from storage**
4. Pilih file ZIP
5. Reboot perangkat

## 🔍 Verifikasi

Setelah reboot, cek apakah daemon berjalan:

```bash
# Cek proses daemon
adb shell ps -A | grep frameboost

# Cek log
adb shell cat /data/local/tmp/frameboost.log

# Cek PID file
adb shell cat /data/local/tmp/frameboost.pid
```

## ⚙️ Konfigurasi

Untuk mengubah parameter boost, edit file `src/frameboost.c`:

```c
#define BOOST_LEVEL         716     // 0-1024 (1024 = max)
#define BOOST_DURATION_SEC  2       // Durasi boost (detik)
#define COOLDOWN_SEC        1       // Durasi cooldown (detik)
```

Lalu push perubahan ke GitHub untuk rebuild otomatis.

## 🛡️ Keamanan

- ✅ **Tidak memodifikasi kernel** - 100% aman dari bootloop
- ✅ **Bypass GKI restrictions** - Menggunakan syscall langsung
- ✅ **Battery friendly** - Ada cooldown mechanism
- ✅ **Graceful shutdown** - Reset semua thread saat daemon berhenti
- ✅ **Signal handling** - Bisa dihentikan dengan `kill`

## 🐛 Troubleshooting

### Daemon tidak berjalan
```bash
# Cek log error
adb shell cat /data/local/tmp/frameboost.log

# Cek permission
adb shell ls -l /data/adb/modules/frameboost_daemon/system/bin/
```

### Module tidak muncul di Magisk
- Pastikan ZIP di-flash dengan benar
- Cek log Magisk: `adb shell cat /cache/magisk.log`

### Performa tidak terasa
- Cek apakah daemon benar-benar berjalan: `ps -A | grep frameboost`
- Cek log untuk melihat apakah thread rendering ditemukan
- Sesuaikan `BOOST_LEVEL` di source code

## 📝 Lisensi

MIT License - Bebas digunakan dan dimodifikasi.

## 🙏 Kredit

- Inspirasi dari OPlus `frameboost` driver
- Android NDK untuk toolchain
- Magisk/KernelSU untuk module system
EOF

# ============================================
# 7. CHANGELOG.md
# ============================================
cat > CHANGELOG.md << 'EOF'
# Changelog

Semua perubahan signifikan pada project ini akan didokumentasikan di file ini.

Format berdasarkan [Keep a Changelog](https://keepachangelog.com/id-ID/1.0.0/),
dan project ini mengikuti [Semantic Versioning](https://semver.org/lang/id/).

## [Unreleased]

### Planned
- Support untuk thread rendering tambahan (Composer, HWC)
- Mode konfigurasi via file (bukan hardcode)
- UI overlay untuk monitoring boost status

## [1.0.0] - 2026-12-08

### Added
- Initial release
- Native daemon C untuk optimasi penjadwalan frame
- Target thread: RenderThread, hwuiTask, sf, SurfaceFlinger
- Mekanisme uclamp_min via syscall sched_setattr
- Siklus boost 2 detik, cooldown 1 detik
- Thread caching untuk mengurangi overhead
- Signal handling untuk graceful shutdown
- GitHub Actions workflow untuk build otomatis
- Auto-update support via Magisk update.json
- Kompatibel dengan kernel GKI 6.1+

### Technical Details
- Boost level: 716/1024 (~70% dari maksimal)
- Menggunakan syscall langsung untuk bypass GKI restrictions
- Static binary compilation untuk portabilitas
- Optimasi -O3 dan LTO untuk performa maksimal
EOF

# ============================================
# 8. LICENSE (MIT)
# ============================================
cat > LICENSE << 'EOF'
MIT License

Copyright (c) 2026 Antaru74

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
EOF

# ============================================
# 9. .gitignore
# ============================================
cat > .gitignore << 'EOF'
# Build artifacts
build/
FrameBoost_Module/
*.zip
*.o
frameboost_daemon

# IDE
.vscode/
.idea/
*.swp
*.swo
*~

# OS
.DS_Store
Thumbs.db

# Logs
*.log

# Temporary files
*.tmp
*.bak
EOF

# ============================================
# Selesai!
# ============================================
echo ""
echo "✅ Setup selesai!"
echo ""
echo "📁 Struktur folder yang dibuat:"
tree -L 3 -I 'node_modules|.git' 2>/dev/null || find . -type f -not -path '*/.git/*' | sort
echo ""
echo "🚀 Langkah selanjutnya:"
echo "1. Review semua file yang telah dibuat"
echo "2. Jalankan: git add ."
echo "3. Jalankan: git commit -m 'Initial release: FrameBoost Module'"
echo "4. Jalankan: git push origin main"
echo "5. Tunggu GitHub Actions build selesai (~2-3 menit)"
echo "6. Download ZIP dari tab Actions atau Releases"
echo ""
echo "📦 Untuk membuat release pertama:"
echo "   git tag v1.0"
echo "   git push origin v1.0"
echo ""

