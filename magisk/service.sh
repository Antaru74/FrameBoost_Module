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


CONF_DIR=/data/adb/frameboost
mkdir -p "$CONF_DIR"
[ -f "$CONF_DIR/frameboost.conf" ] || cp "$MODDIR/frameboost.conf" "$CONF_DIR/frameboost.conf"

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
