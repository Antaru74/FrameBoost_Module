/*
 * FrameBoost v9.0 - Frame-pressure + display-commit feedback daemon
 * ===================================================
 *
 * Ide dasar: jangan menebak beban dari sentuhan saja. Ukur langsung
 * seberapa "tertekan" thread kritis penghasil frame, lalu naikkan kapasitas
 * seperlunya dan turunkan lagi secepat mungkin.
 *
 *  IDLE   : blok di epoll(-1) pada touchscreen -> 0 wakeup, 0% CPU.
 *  ACTIVE : tick ~16ms. Tiap tick:
 *           1. baca /proc/<tid>/schedstat thread kritis
 *              (UI thread, RenderThread, engine game, SurfaceFlinger)
 *           2. pressure = %running + k * %runnable-tapi-menunggu  (permil)
 *           3. level 0..3: naik instan, turun bertahap (hysteresis)
 *           4. level -> uclamp.min per-thread + floor GPU/DDR/L3
 *           5. thermal guard membatasi level maksimum
 *           6. frame monitor: baca penanda commit display dari ftrace
 *              instance privat (aktif hanya saat ACTIVE). Commit telat
 *              + pipeline sibuk = jank -> level naik langsung.
 *  Tidak ada affinity paksa: scheduler (EAS) tetap bebas menempatkan thread,
 *  uclamp hanya memberi petunjuk kapasitas minimum.
 *
 * Build : lihat .github/workflows (clang NDK, -Wall -Wextra -Werror)
 * Pakai : frameboost_daemon [-c /data/adb/frameboost/frameboost.conf] [-v]
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define FB_VERSION "7.0"
#define CONF_DIR   "/data/adb/frameboost"
#define LOCK_PATH  CONF_DIR "/frameboost.lock"
#define DEF_CONF   CONF_DIR "/frameboost.conf"

#define FB_MAX_TRACK  24
#define FB_MAX_INPUT  8
#define FB_MAX_FREQ   32
#define FB_MAX_EXTRA  8
#define NS_PER_MS  1000000ULL
#define FB_TRACE_BUF_KB 64

#ifndef __NR_sched_setattr
#define __NR_sched_setattr 274
#endif
#ifndef __NR_sched_getattr
#define __NR_sched_getattr 275
#endif

#define FB_KEEP_POLICY 0x08u
#define FB_KEEP_PARAMS 0x10u
#define FB_CLAMP_MIN   0x20u

struct fb_attr {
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

/* ============================================================
 * KONFIGURASI
 * ============================================================ */
typedef struct {
    int verbose;
    int sample_ms, idle_ms, gap_ms, kick_ms, kick_level;
    int thr[3];          /* ambang pressure L1..L3 (permil)            */
    int hyst;            /* hysteresis turun (permil)                  */
    int down_ms;         /* waktu tahan sebelum turun 1 level          */
    int wait_weight;     /* bobot waktu runnable-menunggu              */
    int uclamp[3];       /* util_min per level (0..1024)               */
    int gpu_thr[3];      /* ambang gpu busy % untuk L1..L3             */
    int gpu_poll_ms;
    int temp_c[3];       /* suhu: batasi ke L2, batasi ke L1, matikan  */
    int thermal_ms, discover_ms;
    int gpu_pct[3], ddr_pct[3], l3_pct[3];       /* posisi di tabel freq */
    int64_t gpu_abs[3], ddr_abs[3], l3_abs[3];   /* override freq absolut */
    char thermal_type[48];
    char gpu_min[128], gpu_avail[128], gpu_busy[128];
    char ddr_min[128], ddr_avail[128];
    char l3_min[128], l3_avail[128];
    char extra[128];
    int frame_trace;        /* 1 = frame monitor aktif                    */
    int jank_ratio;         /* commit dianggap telat jika > ratio% tipikal */
    int jank_press;         /* pipeline 'sibuk' jika pressure >= ini       */
    int jank_cooldown_ms;   /* jeda minimum antar bump                     */
    char trace_dir[96];
    char frame_event[64];
    char frame_marker[64];
} cfg_t;

static cfg_t g_cfg;
static int g_down_n = 1, g_down_n_gpu = 1;

enum { K_INT, K_I3, K_L3, K_STR };
typedef struct {
    const char *key;
    int kind;
    void *p;
    size_t n;
} opt_t;

static const opt_t k_opts[] = {
    {"verbose",        K_INT, &g_cfg.verbose,      0},
    {"sample_ms",      K_INT, &g_cfg.sample_ms,    0},
    {"idle_ms",        K_INT, &g_cfg.idle_ms,      0},
    {"gap_ms",         K_INT, &g_cfg.gap_ms,       0},
    {"kick_ms",        K_INT, &g_cfg.kick_ms,      0},
    {"kick_level",     K_INT, &g_cfg.kick_level,   0},
    {"pressure_thr",   K_I3,  g_cfg.thr,           0},
    {"hyst",           K_INT, &g_cfg.hyst,         0},
    {"down_ms",        K_INT, &g_cfg.down_ms,      0},
    {"wait_weight",    K_INT, &g_cfg.wait_weight,  0},
    {"uclamp",         K_I3,  g_cfg.uclamp,        0},
    {"gpu_busy_thr",   K_I3,  g_cfg.gpu_thr,       0},
    {"gpu_poll_ms",    K_INT, &g_cfg.gpu_poll_ms,  0},
    {"temp_c",         K_I3,  g_cfg.temp_c,        0},
    {"thermal_ms",     K_INT, &g_cfg.thermal_ms,   0},
    {"discover_ms",    K_INT, &g_cfg.discover_ms,  0},
    {"gpu_pct",        K_I3,  g_cfg.gpu_pct,       0},
    {"ddr_pct",        K_I3,  g_cfg.ddr_pct,       0},
    {"l3_pct",         K_I3,  g_cfg.l3_pct,        0},
    {"gpu_hz",         K_L3,  g_cfg.gpu_abs,       0},
    {"ddr_khz",        K_L3,  g_cfg.ddr_abs,       0},
    {"l3_khz",         K_L3,  g_cfg.l3_abs,        0},
    {"thermal_zone",   K_STR, g_cfg.thermal_type,  sizeof g_cfg.thermal_type},
    {"extra_threads",  K_STR, g_cfg.extra,         sizeof g_cfg.extra},
    {"gpu_min",        K_STR, g_cfg.gpu_min,       sizeof g_cfg.gpu_min},
    {"gpu_avail",      K_STR, g_cfg.gpu_avail,     sizeof g_cfg.gpu_avail},
    {"gpu_busy",       K_STR, g_cfg.gpu_busy,      sizeof g_cfg.gpu_busy},
    {"ddr_min",        K_STR, g_cfg.ddr_min,       sizeof g_cfg.ddr_min},
    {"ddr_avail",      K_STR, g_cfg.ddr_avail,     sizeof g_cfg.ddr_avail},
    {"l3_min",         K_STR, g_cfg.l3_min,        sizeof g_cfg.l3_min},
    {"l3_avail",       K_STR, g_cfg.l3_avail,      sizeof g_cfg.l3_avail},
    {"frame_trace",    K_INT, &g_cfg.frame_trace,  0},
    {"jank_ratio",     K_INT, &g_cfg.jank_ratio,   0},
    {"jank_press",     K_INT, &g_cfg.jank_press,   0},
    {"jank_cooldown_ms", K_INT, &g_cfg.jank_cooldown_ms, 0},
    {"trace_dir",      K_STR, g_cfg.trace_dir,     sizeof g_cfg.trace_dir},
    {"frame_event",    K_STR, g_cfg.frame_event,   sizeof g_cfg.frame_event},
    {"frame_marker",   K_STR, g_cfg.frame_marker,  sizeof g_cfg.frame_marker},
};

/* ============================================================
 * UTIL
 * ============================================================ */
static volatile sig_atomic_t g_running = 1;
static void on_signal(int s) { (void)s; g_running = 0; }

static void flog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void flog(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}
#define LOGV(...) do { if (g_cfg.verbose) flog(__VA_ARGS__); } while (0)

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static void set3(int d[3], int a, int b, int c) { d[0] = a; d[1] = b; d[2] = c; }
static void scopy(char *dst, size_t n, const char *src) { snprintf(dst, n, "%s", src); }
static bool tbit(const uint8_t *a, int bit) { return (a[bit >> 3] >> (bit & 7)) & 1; }

/* baca file kecil, buang whitespace di ujung. return panjang, -1 jika gagal */
static ssize_t read_small(const char *path, char *buf, size_t n) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t r = read(fd, buf, n - 1);
    close(fd);
    if (r < 0) return -1;
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r' || buf[r - 1] == ' ')) r--;
    buf[r] = '\0';
    return r;
}

static bool pread_long(int fd, long *out) {
    char b[48];
    ssize_t r = pread(fd, b, sizeof b - 1, 0);
    if (r <= 0) return false;
    b[r] = '\0';
    char *e;
    long v = strtol(b, &e, 10);
    if (e == b) return false;
    *out = v;
    return true;
}

/* ============================================================
 * CONFIG LOADER
 * ============================================================ */
static void cfg_defaults(void) {
    memset(&g_cfg, 0, sizeof g_cfg);
    g_cfg.sample_ms = 16;   g_cfg.idle_ms = 400;  g_cfg.gap_ms = 250;
    g_cfg.kick_ms = 120;    g_cfg.kick_level = 2;
    set3(g_cfg.thr, 250, 500, 750);
    g_cfg.hyst = 80;        g_cfg.down_ms = 200;  g_cfg.wait_weight = 3;
    set3(g_cfg.uclamp, 256, 448, 640);
    set3(g_cfg.gpu_thr, 40, 65, 85);
    g_cfg.gpu_poll_ms = 50;
    set3(g_cfg.temp_c, 42, 44, 46);
    g_cfg.thermal_ms = 2000; g_cfg.discover_ms = 3000;
    set3(g_cfg.gpu_pct, 20, 45, 70);
    set3(g_cfg.ddr_pct, 30, 50, 70);
    set3(g_cfg.l3_pct, 30, 50, 70);
    scopy(g_cfg.gpu_min,   sizeof g_cfg.gpu_min,   "/sys/class/kgsl/kgsl-3d0/devfreq/min_freq");
    scopy(g_cfg.gpu_avail, sizeof g_cfg.gpu_avail, "/sys/class/kgsl/kgsl-3d0/devfreq/available_frequencies");
    scopy(g_cfg.gpu_busy,  sizeof g_cfg.gpu_busy,  "/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage");
    scopy(g_cfg.ddr_min,   sizeof g_cfg.ddr_min,   "/sys/devices/system/cpu/bus_dcvs/DDR/hw_min_freq");
    scopy(g_cfg.ddr_avail, sizeof g_cfg.ddr_avail, "/sys/devices/system/cpu/bus_dcvs/DDR/available_frequencies");
    scopy(g_cfg.l3_min,    sizeof g_cfg.l3_min,    "/sys/devices/system/cpu/bus_dcvs/L3/hw_min_freq");
    scopy(g_cfg.l3_avail,  sizeof g_cfg.l3_avail,  "/sys/devices/system/cpu/bus_dcvs/L3/available_frequencies");
    g_cfg.frame_trace = 1;
    g_cfg.jank_ratio = 150;
    g_cfg.jank_press = 150;
    g_cfg.jank_cooldown_ms = 100;
    scopy(g_cfg.frame_event,  sizeof g_cfg.frame_event,  "sde/tracing_mark_write");
    scopy(g_cfg.frame_marker, sizeof g_cfg.frame_marker, "sde_kms_complete_commit");
}

static bool parse3(const char *s, int64_t out[3]) {
    for (int i = 0; i < 3; i++) {
        char *e;
        long long v = strtoll(s, &e, 10);
        if (e == s) return false;
        out[i] = (int64_t)v;
        s = e;
        while (*s == ',' || *s == ' ' || *s == '\t') s++;
    }
    return true;
}

static void cfg_set(const char *key, const char *val) {
    for (size_t i = 0; i < sizeof k_opts / sizeof k_opts[0]; i++) {
        const opt_t *o = &k_opts[i];
        if (strcmp(o->key, key) != 0) continue;
        int64_t v[3];
        switch (o->kind) {
        case K_INT:
            *(int *)o->p = atoi(val);
            break;
        case K_I3:
            if (parse3(val, v))
                for (int j = 0; j < 3; j++) ((int *)o->p)[j] = (int)v[j];
            break;
        case K_L3:
            if (parse3(val, v)) memcpy(o->p, v, sizeof v);
            break;
        case K_STR:
            scopy((char *)o->p, o->n, val);
            break;
        }
        return;
    }
    flog("config: key tidak dikenal '%s'\n", key);
}

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r'))
        s[--n] = '\0';
    return s;
}

static void cfg_load(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        flog("config '%s' tidak ada, pakai default\n", path);
        return;
    }
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *h = strchr(line, '#');
        if (h) *h = '\0';
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = trim(line);
        char *v = trim(eq + 1);
        if (*k) cfg_set(k, v);
    }
    fclose(f);
}

static char g_extra[FB_MAX_EXTRA][16];
static int g_nextra;

static void cfg_sanitize(void) {
    g_cfg.sample_ms   = clampi(g_cfg.sample_ms, 4, 100);
    g_cfg.idle_ms     = clampi(g_cfg.idle_ms, 50, 5000);
    g_cfg.gap_ms      = clampi(g_cfg.gap_ms, 50, 5000);
    g_cfg.kick_ms     = clampi(g_cfg.kick_ms, 0, 2000);
    g_cfg.kick_level  = clampi(g_cfg.kick_level, 0, 3);
    g_cfg.hyst        = clampi(g_cfg.hyst, 0, 500);
    g_cfg.down_ms     = clampi(g_cfg.down_ms, g_cfg.sample_ms, 5000);
    g_cfg.wait_weight = clampi(g_cfg.wait_weight, 0, 10);
    g_cfg.gpu_poll_ms = clampi(g_cfg.gpu_poll_ms, 16, 1000);
    g_cfg.thermal_ms  = clampi(g_cfg.thermal_ms, 500, 60000);
    g_cfg.discover_ms = clampi(g_cfg.discover_ms, 500, 60000);
    g_cfg.jank_ratio  = clampi(g_cfg.jank_ratio, 110, 400);
    g_cfg.jank_press  = clampi(g_cfg.jank_press, 0, 1000);
    g_cfg.jank_cooldown_ms = clampi(g_cfg.jank_cooldown_ms, 20, 1000);
    for (int i = 0; i < 3; i++) {
        g_cfg.uclamp[i] = clampi(g_cfg.uclamp[i], 0, 1024);
        g_cfg.gpu_pct[i] = clampi(g_cfg.gpu_pct[i], 0, 100);
        g_cfg.ddr_pct[i] = clampi(g_cfg.ddr_pct[i], 0, 100);
        g_cfg.l3_pct[i]  = clampi(g_cfg.l3_pct[i], 0, 100);
    }
    g_down_n     = clampi(g_cfg.down_ms / g_cfg.sample_ms, 1, 1000);
    g_down_n_gpu = clampi(g_cfg.down_ms / g_cfg.gpu_poll_ms, 1, 1000);

    /* extra_threads=name1,name2 (prefix comm, maks 15 char) */
    char tmp[128];
    scopy(tmp, sizeof tmp, g_cfg.extra);
    char *save = NULL;
    for (char *t = strtok_r(tmp, ", ", &save); t && g_nextra < FB_MAX_EXTRA; t = strtok_r(NULL, ", ", &save)) {
        scopy(g_extra[g_nextra], sizeof g_extra[0], t);
        g_nextra++;
    }
}

/* Terapkan chmod 644 pada semua path sysfs yang terdaftar di config */
static void chmod_config_paths(void) {
    const char *paths[] = {
        g_cfg.gpu_min,
        g_cfg.gpu_avail,
        g_cfg.gpu_busy,
        g_cfg.ddr_min,
        g_cfg.ddr_avail,
        g_cfg.l3_min,
        g_cfg.l3_avail
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        if (paths[i][0]) {
            if (chmod(paths[i], 0644) != 0) {
                LOGV("chmod 644 %s gagal: %s\n", paths[i], strerror(errno));
            }
        }
    }
}

/* ============================================================
 * KNOB SYSFS (GPU / DDR / L3 min_freq)
 * ============================================================ */
typedef struct {
    const char *name;
    int fd;
    char orig[32];       /* teks nilai asli, ditulis balik saat release */
    int64_t f[4];        /* f[1..3] = freq per level                    */
    int64_t cur;         /* -2 belum diketahui, -1 = nilai asli          */
} knob_t;

static knob_t g_k_gpu, g_k_ddr, g_k_l3;

static int cmp64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* isi tabel freq ascending. Prioritas: available_frequencies, lalu
 * interpolasi hw_min_freq..hw_max_freq di direktori yang sama. */
static int load_table(const char *avail, const char *min_path, int64_t *tbl) {
    char buf[512];
    int n = 0;
    if (avail[0] && read_small(avail, buf, sizeof buf) > 0) {
        char *p = buf;
        while (*p && n < FB_MAX_FREQ) {
            char *e;
            long long v = strtoll(p, &e, 10);
            if (e == p) { p++; continue; }
            if (v > 0) tbl[n++] = (int64_t)v;
            p = e;
        }
        qsort(tbl, (size_t)n, sizeof tbl[0], cmp64);
        if (n > 0) return n;
    }
    const char *sl = strrchr(min_path, '/');
    if (!sl) return 0;
    char dir[128], p1[160], p2[160], b1[32], b2[32];
    size_t dl = (size_t)(sl - min_path);
    if (dl >= sizeof dir) return 0;
    memcpy(dir, min_path, dl);
    dir[dl] = '\0';
    snprintf(p1, sizeof p1, "%s/hw_min_freq", dir);
    snprintf(p2, sizeof p2, "%s/hw_max_freq", dir);
    if (read_small(p1, b1, sizeof b1) <= 0 || read_small(p2, b2, sizeof b2) <= 0) return 0;
    long long lo = atoll(b1), hi = atoll(b2);
    if (lo <= 0 || hi <= lo) return 0;
    for (int i = 0; i < 9; i++) tbl[n++] = (int64_t)(lo + (hi - lo) * i / 8);
    return n;
}

static void knob_init(knob_t *k, const char *name, const char *minp, const char *availp,
                      const int pct[3], const int64_t abs3[3]) {
    memset(k, 0, sizeof *k);
    k->name = name;
    k->fd = -1;
    k->cur = -2;
    if (!minp[0]) return;

    int fd = open(minp, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        flog("[%s] %s tidak bisa dibuka (%s) -> knob nonaktif\n", name, minp, strerror(errno));
        return;
    }
    ssize_t r = pread(fd, k->orig, sizeof k->orig - 1, 0);
    if (r <= 0) {
        flog("[%s] gagal baca nilai asli -> knob nonaktif\n", name);
        close(fd);
        return;
    }
    while (r > 0 && (k->orig[r - 1] == '\n' || k->orig[r - 1] == ' ')) r--;
    k->orig[r] = '\0';

    int64_t tbl[FB_MAX_FREQ];
    int n = load_table(availp, minp, tbl);

    if (abs3[0] > 0 && abs3[1] > 0 && abs3[2] > 0) {
        for (int i = 0; i < 3; i++) k->f[i + 1] = abs3[i];
    } else if (n > 0) {
        for (int i = 0; i < 3; i++) {
            int idx = (int)(((int64_t)(n - 1) * pct[i] + 50) / 100);
            k->f[i + 1] = tbl[idx];
        }
    } else {
        flog("[%s] tabel freq tidak ditemukan (isi *_hz/*_khz di config) -> nonaktif\n", name);
        close(fd);
        k->fd = -1;
        return;
    }
    for (int i = 2; i <= 3; i++)
        if (k->f[i] < k->f[i - 1]) k->f[i] = k->f[i - 1];

    /* sisa boost dari instance yang crash? kalau nilai sekarang == salah satu
     * floor kita, anggap nilai asli = freq terendah. */
    if (n > 0) {
        long long cur = atoll(k->orig);
        if (cur == k->f[1] || cur == k->f[2] || cur == k->f[3]) {
            snprintf(k->orig, sizeof k->orig, "%lld", (long long)tbl[0]);
            flog("[%s] floor sisa boost terdeteksi, orig dianggap %s\n", name, k->orig);
        }
    }
    k->fd = fd;
    flog("[%s] L1=%lld L2=%lld L3=%lld (orig=%s)\n", name,
         (long long)k->f[1], (long long)k->f[2], (long long)k->f[3], k->orig);
}

static void knob_set(knob_t *k, int lvl) {
    if (k->fd < 0) return;
    int64_t want = lvl > 0 ? k->f[lvl] : -1;
    if (want == k->cur) return;
    char buf[40];
    int len;
    if (want < 0) len = snprintf(buf, sizeof buf, "%s", k->orig);
    else          len = snprintf(buf, sizeof buf, "%lld", (long long)want);
    if (len > 0 && pwrite(k->fd, buf, (size_t)len, 0) < 0)
        LOGV("[%s] write '%s' gagal: %s\n", k->name, buf, strerror(errno));
    k->cur = want;   /* tetap dicatat agar tidak spam syscall */
}

/* ============================================================
 * THREAD TRACKING + UCLAMP
 * ============================================================ */
typedef struct {
    pid_t tid;
    int fd;              /* /proc/<pid>/task/<tid>/schedstat */
    int32_t cur_min;     /* -1 = nilai asli */
    uint32_t orig_min;
    uint32_t gen;
    bool primed;
    uint64_t run, wait;
} track_t;

static track_t g_tr[FB_MAX_TRACK];
static int g_ntr;
static uint32_t g_gen;
static bool g_uclamp_ok = true;
static int g_cur_cpu_lvl, g_cur_gpu_lvl;

static int uclamp_set(pid_t tid, uint32_t v) {
    if (!g_uclamp_ok) return -1;
    struct fb_attr a;
    memset(&a, 0, sizeof a);
    a.size = sizeof a;
    a.sched_flags = FB_KEEP_POLICY | FB_KEEP_PARAMS | FB_CLAMP_MIN;
    a.sched_util_min = v;
    a.sched_util_max = 1024;
    long r = syscall(__NR_sched_setattr, (long)tid, &a, 0L);
    if (r < 0 && (errno == EOPNOTSUPP || errno == ENOSYS)) {
        g_uclamp_ok = false;
        flog("kernel tidak mendukung uclamp per-task -> hanya floor GPU/DDR/L3\n");
    }
    return (int)r;
}

static int uclamp_get(pid_t tid, uint32_t *out) {
    struct fb_attr a;
    memset(&a, 0, sizeof a);
    long r = syscall(__NR_sched_getattr, (long)tid, &a, (long)sizeof a, 0L);
    if (r < 0 || a.size < sizeof a) return -1;
    *out = a.sched_util_min;
    return 0;
}

static bool is_our_clamp(uint32_t v) {
    for (int i = 0; i < 3; i++)
        if (v == (uint32_t)g_cfg.uclamp[i]) return true;
    return false;
}

static void track_apply(track_t *t, int lvl) {
    int32_t want = lvl > 0 ? g_cfg.uclamp[lvl - 1] : -1;
    if (want == t->cur_min) return;
    (void)uclamp_set(t->tid, want < 0 ? t->orig_min : (uint32_t)want);
    t->cur_min = want;
}

static track_t *track_find(pid_t tid) {
    for (int i = 0; i < g_ntr; i++)
        if (g_tr[i].tid == tid) return &g_tr[i];
    return NULL;
}

static void track_add(pid_t pid, pid_t tid) {
    char p[96];
    snprintf(p, sizeof p, "/proc/%d/task/%d/schedstat", (int)pid, (int)tid);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    track_t *t = &g_tr[g_ntr++];
    memset(t, 0, sizeof *t);
    t->tid = tid;
    t->fd = fd;
    t->cur_min = -1;
    t->gen = g_gen;
    uint32_t m = 0;
    if (uclamp_get(tid, &m) != 0 || is_our_clamp(m)) m = 0;
    t->orig_min = m;
    track_apply(t, g_cur_cpu_lvl);
}

static void untrack(int i, bool restore) {
    track_t *t = &g_tr[i];
    if (restore && t->cur_min >= 0) (void)uclamp_set(t->tid, t->orig_min);
    close(t->fd);
    *t = g_tr[--g_ntr];
}

/* ---- pemilihan thread kritis ---- */
static const char *const k_app_pfx[] = {
    "RenderThread", "UnityMain", "UnityGfx", "GameThread", "RHIThread",
    "GLThread", "io.flutter.ui", "io.flutter.ras", "1.ui", "1.raster"
};
static const char *const k_sf_pfx[] = {"surfaceflinger", "RenderEngine"};

static bool match_list(const char *comm, const char *const *list, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (strncmp(comm, list[i], strlen(list[i])) == 0) return true;
    return false;
}

static bool match_extra(const char *comm) {
    for (int i = 0; i < g_nextra; i++)
        if (strncmp(comm, g_extra[i], strlen(g_extra[i])) == 0) return true;
    return false;
}

static bool is_fg(pid_t pid) {
    char p[64], b[16];
    snprintf(p, sizeof p, "/proc/%d/oom_score_adj", (int)pid);
    return read_small(p, b, sizeof b) > 0 && atoi(b) == 0;
}

/* PID app foreground: anggota cgroup top-app dengan oom_score_adj == 0.
 * Fallback (tanpa cgroup top-app): scan /proc. */
static int fg_pids(pid_t *out, int max) {
    static const char *const cg[] = {
        "/dev/cpuset/top-app/cgroup.procs", "/dev/cpuctl/top-app/cgroup.procs"
    };
    char buf[4096];
    ssize_t r = -1;
    int n = 0;
    for (size_t i = 0; i < sizeof cg / sizeof cg[0] && r < 0; i++)
        r = read_small(cg[i], buf, sizeof buf);

    if (r >= 0) {
        char *p = buf;
        while (*p && n < max) {
            char *e;
            long pid = strtol(p, &e, 10);
            if (e == p) { p++; continue; }
            if (pid > 0 && is_fg((pid_t)pid)) out[n++] = (pid_t)pid;
            p = e;
        }
        return n;
    }
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < max) {
        char *end;
        long pid = strtol(e->d_name, &end, 10);
        if (*end || pid <= 1) continue;
        if (is_fg((pid_t)pid)) out[n++] = (pid_t)pid;
    }
    closedir(d);
    return n;
}

static pid_t find_sf(void) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    pid_t found = 0;
    while ((e = readdir(d)) != NULL) {
        char *end;
        long pid = strtol(e->d_name, &end, 10);
        if (*end || pid <= 1) continue;
        char p[64], c[32];
        snprintf(p, sizeof p, "/proc/%ld/comm", pid);
        if (read_small(p, c, sizeof c) > 0 && strcmp(c, "surfaceflinger") == 0) {
            found = (pid_t)pid;
            break;
        }
    }
    closedir(d);
    return found;
}

static void scan_threads(pid_t pid, bool sf) {
    char path[96];
    snprintf(path, sizeof path, "/proc/%d/task", (int)pid);
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char *end;
        long tid = strtol(e->d_name, &end, 10);
        if (*end || tid <= 0) continue;
        track_t *t = track_find((pid_t)tid);
        if (t) { t->gen = g_gen; continue; }
        if (g_ntr >= FB_MAX_TRACK) break;

        bool want = false;
        if (!sf && tid == (long)pid) {
            want = true;                    /* UI / main thread */
        } else {
            char cp[128], comm[32];
            snprintf(cp, sizeof cp, "/proc/%d/task/%ld/comm", (int)pid, tid);
            if (read_small(cp, comm, sizeof comm) > 0) {
                if (sf) want = match_list(comm, k_sf_pfx, sizeof k_sf_pfx / sizeof k_sf_pfx[0]);
                else    want = match_list(comm, k_app_pfx, sizeof k_app_pfx / sizeof k_app_pfx[0])
                               || match_extra(comm);
            }
        }
        if (want) track_add(pid, (pid_t)tid);
    }
    closedir(d);
}

static pid_t g_sf_pid;
static uint64_t g_sf_try_ns, g_last_discover;

static void discover(uint64_t now) {
    g_gen++;
    pid_t pids[16];
    int n = fg_pids(pids, 16);
    for (int i = 0; i < n; i++) scan_threads(pids[i], false);

    if ((g_sf_pid <= 0 || (kill(g_sf_pid, 0) != 0 && errno == ESRCH)) &&
        now - g_sf_try_ns > 10000ULL * NS_PER_MS) {
        g_sf_try_ns = now;
        g_sf_pid = find_sf();
    }
    if (g_sf_pid > 0) scan_threads(g_sf_pid, true);

    for (int i = 0; i < g_ntr;) {
        if (g_tr[i].gen != g_gen) untrack(i, true);
        else i++;
    }
    g_last_discover = now;
    LOGV("discover: fg=%d tracked=%d sf=%d\n", n, g_ntr, (int)g_sf_pid);
}

/* ============================================================
 * PRESSURE
 * ============================================================ */
static uint64_t g_last_sample;
static bool g_have_stat;

static bool parse_schedstat(const char *buf, uint64_t *run, uint64_t *wait) {
    char *e;
    unsigned long long a = strtoull(buf, &e, 10);
    if (e == buf) return false;
    const char *p = e;
    unsigned long long b = strtoull(p, &e, 10);
    if (e == p) return false;
    *run = a;
    *wait = b;
    return true;
}

/* pressure maksimum (0..1000 permil) di antara semua thread kritis */
static int sample_pressure(uint64_t now) {
    uint64_t dt = now - g_last_sample;
    int best = 0;
    for (int i = 0; i < g_ntr;) {
        track_t *t = &g_tr[i];
        char buf[96];
        uint64_t run, wait;
        ssize_t n = pread(t->fd, buf, sizeof buf - 1, 0);
        if (n <= 0) { untrack(i, false); continue; }   /* thread mati */
        buf[n] = '\0';
        if (!parse_schedstat(buf, &run, &wait)) { untrack(i, false); continue; }

        if (t->primed && dt > 0) {
            uint64_t u = (run - t->run) * 1000ULL / dt;
            uint64_t w = (wait - t->wait) * 1000ULL / dt;
            if (u > 1000) u = 1000;
            if (w > 1000) w = 1000;
            int p = (int)u + g_cfg.wait_weight * (int)w;
            if (p > 1000) p = 1000;
            if (p > best) best = p;
        }
        t->run = run;
        t->wait = wait;
        t->primed = true;
        i++;
    }
    g_last_sample = now;
    return best;
}

/* kontroler level 0..3: naik instan, turun 1 level tiap down_n sampel
 * berturut-turut di bawah (ambang - hysteresis) */
typedef struct { int level, down; } ctl_t;

static void ctl_update(ctl_t *c, int val, const int thr[3], int hyst, int down_n) {
    int target = 0;
    for (int l = 3; l >= 1; l--) {
        if (val >= thr[l - 1]) { target = l; break; }
    }
    if (target > c->level) {
        c->level = target;
        c->down = 0;
    } else if (target < c->level) {
        if (val < thr[c->level - 1] - hyst) {
            if (++c->down >= down_n) { c->level--; c->down = 0; }
        } else {
            c->down = 0;
        }
    } else {
        c->down = 0;
    }
}

/* ============================================================
 * THERMAL GUARD
 * ============================================================ */
static int g_therm_fd = -1;
static int g_cap = 3;
static long g_temp_mc;
static uint64_t g_last_thermal;

static void thermal_open(void) {
    const char *pref[7];
    int np = 0;
    if (g_cfg.thermal_type[0]) pref[np++] = g_cfg.thermal_type;
    pref[np++] = "skin-msm-therm";
    pref[np++] = "skin-therm";
    pref[np++] = "quiet-therm";
    pref[np++] = "xo-therm";
    pref[np++] = "battery";

    for (int k = 0; k < np && g_therm_fd < 0; k++) {
        for (int z = 0; z < 128; z++) {
            char p[96], ty[48];
            snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/type", z);
            if (read_small(p, ty, sizeof ty) <= 0 || strcmp(ty, pref[k]) != 0) continue;
            snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/temp", z);
            g_therm_fd = open(p, O_RDONLY | O_CLOEXEC);
            if (g_therm_fd >= 0) {
                flog("thermal: zone '%s' (%s)\n", ty, p);
                return;
            }
        }
    }
    flog("thermal: zone tidak ditemukan -> thermal guard nonaktif\n");
}

static int cap_for(long t_mc, long h_mc) {
    if (t_mc >= g_cfg.temp_c[2] * 1000L - h_mc) return 0;
    if (t_mc >= g_cfg.temp_c[1] * 1000L - h_mc) return 1;
    if (t_mc >= g_cfg.temp_c[0] * 1000L - h_mc) return 2;
    return 3;
}

static void thermal_update(uint64_t now) {
    g_last_thermal = now;
    long t;
    if (g_therm_fd < 0 || !pread_long(g_therm_fd, &t)) return;
    if (t > -100 && t < 200) t *= 1000;      /* sebagian zone melapor dalam derajat */
    g_temp_mc = t;
    int up = cap_for(t, 0);       /* ketat seketika */
    int rel = cap_for(t, 1000);   /* longgar hanya jika < ambang - 1C */
    if (up < g_cap) g_cap = up;
    else if (rel > g_cap) g_cap = rel;
}

/* ============================================================
 * INPUT (touchscreen)
 * ============================================================ */
static int g_ep = -1;
static int g_in[FB_MAX_INPUT];
static int g_nin;

static void input_init(void) {
    g_ep = epoll_create1(EPOLL_CLOEXEC);
    if (g_ep < 0) return;
    DIR *d = opendir("/dev/input");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && g_nin < FB_MAX_INPUT) {
        if (strncmp(e->d_name, "event", 5) != 0) continue;
        char path[320];
        snprintf(path, sizeof path, "/dev/input/%s", e->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        uint8_t abs[ABS_MAX / 8 + 1];
        memset(abs, 0, sizeof abs);
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs) < 0 || !tbit(abs, ABS_MT_POSITION_X)) {
            close(fd);
            continue;
        }
        struct epoll_event ev;
        memset(&ev, 0, sizeof ev);
        ev.events = EPOLLIN;
        ev.data.fd = fd;
        if (epoll_ctl(g_ep, EPOLL_CTL_ADD, fd, &ev) != 0) {
            close(fd);
            continue;
        }
        char name[64] = "?";
        if (ioctl(fd, EVIOCGNAME(sizeof name), name) < 0) scopy(name, sizeof name, "?");
        flog("input: %s (%s)\n", path, name);
        g_in[g_nin++] = fd;
    }
    closedir(d);
}

static bool input_drain(void) {
    bool any = false;
    struct input_event ev[64];
    for (int i = 0; i < g_nin; i++) {
        for (;;) {
            ssize_t n = read(g_in[i], ev, sizeof ev);
            if (n <= 0) break;
            any = true;
            if ((size_t)n < sizeof ev) break;
        }
    }
    return any;
}

/* ============================================================
 * KONTROL LEVEL
 * ============================================================ */
static ctl_t g_cpu, g_gpu;
static int g_ema, g_gpu_busy;
static int g_gpu_fd = -1;
static uint64_t g_kick_until, g_last_input, g_last_gpu;

/* ============================================================
 * FRAME MONITOR - penanda commit display via ftrace instance privat
 * Event hanya di-enable saat ACTIVE (idle = 0 overhead, 0 wakeup).
 * Tiap tick: baca trace_pipe non-blocking, ambil timestamp marker
 * "begin" commit, hitung interval antar commit.
 * ============================================================ */
static int g_ft_en = -1, g_ft_pipe = -1;
static char g_ft_inst[224];
static bool g_ft_on;
static char g_fbuf[8192];
static size_t g_flen;
static uint64_t g_fc_last, g_fc_typ, g_fc_jank_at, g_fc_stat_ns;
static int g_fc_late_run, g_fc_frames, g_fc_jank;

static void wr_file(const char *dir, const char *name, const char *val) {
    char p[320];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    int fd = open(p, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t w = write(fd, val, strlen(val));
    (void)w;
    close(fd);
}

static void frame_init(void) {
    if (!g_cfg.frame_trace || !g_cfg.frame_marker[0] || !g_cfg.frame_event[0]) return;
    const char *cand[2];
    int nc = 0;
    if (g_cfg.trace_dir[0]) {
        cand[nc++] = g_cfg.trace_dir;
    } else {
        cand[nc++] = "/sys/kernel/tracing";
        cand[nc++] = "/sys/kernel/debug/tracing";
    }
    for (int i = 0; i < nc && g_ft_en < 0; i++) {
        char p[320];
        snprintf(g_ft_inst, sizeof g_ft_inst, "%s/instances/frameboost", cand[i]);
        if (mkdir(g_ft_inst, 0755) != 0 && errno != EEXIST) {
            g_ft_inst[0] = '\0';
            continue;
        }
        snprintf(p, sizeof p, "%s/events/%s/enable", g_ft_inst, g_cfg.frame_event);
        g_ft_en = open(p, O_WRONLY | O_CLOEXEC);
        if (g_ft_en < 0) {
            (void)rmdir(g_ft_inst);
            g_ft_inst[0] = '\0';
        }
    }
    if (g_ft_en < 0) {
        flog("frame: tracefs/event '%s' tidak tersedia -> frame monitor nonaktif\n", g_cfg.frame_event);
        return;
    }
    char kb[16];
    snprintf(kb, sizeof kb, "%d", FB_TRACE_BUF_KB);
    wr_file(g_ft_inst, "tracing_on", "1");
    wr_file(g_ft_inst, "buffer_size_kb", kb);
    wr_file(g_ft_inst, "options/markers", "0");   /* buang noise trace_marker userspace */
    wr_file(g_ft_inst, "trace_clock", "mono");
    ssize_t w = pwrite(g_ft_en, "0", 1, 0);       /* bersihkan sisa enable dari crash */
    (void)w;

    char pp[320];
    snprintf(pp, sizeof pp, "%s/trace_pipe", g_ft_inst);
    g_ft_pipe = open(pp, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (g_ft_pipe < 0) {
        flog("frame: trace_pipe tidak bisa dibuka (%s) -> frame monitor nonaktif\n", strerror(errno));
        close(g_ft_en);
        g_ft_en = -1;
        (void)rmdir(g_ft_inst);
        g_ft_inst[0] = '\0';
        return;
    }
    flog("frame: monitor aktif, event=%s marker=%s\n", g_cfg.frame_event, g_cfg.frame_marker);
}

static void frame_drain(void) {
    char tmp[1024];
    while (g_ft_pipe >= 0 && read(g_ft_pipe, tmp, sizeof tmp) > 0) {
    }
    g_flen = 0;
}

static void frame_enable(bool on) {
    if (g_ft_en < 0 || g_ft_on == on) return;
    if (on) {
        frame_drain();
        g_fc_last = 0;
        g_fc_late_run = 0;
        g_fc_frames = 0;
        g_fc_jank = 0;
        g_fc_stat_ns = now_ns();
    }
    ssize_t w = pwrite(g_ft_en, on ? "1" : "0", 1, 0);
    (void)w;
    g_ft_on = on;
}

static void frame_shutdown(void) {
    frame_enable(false);
    if (g_ft_pipe >= 0) close(g_ft_pipe);
    if (g_ft_en >= 0) close(g_ft_en);
    g_ft_pipe = g_ft_en = -1;
    if (g_ft_inst[0]) (void)rmdir(g_ft_inst);
    g_ft_inst[0] = '\0';
}

/* baris: "<comm>-<pid> [cpu] flags <sec>.<frac>: tracing_mark_write: B|pid|<marker>|0"
 * true hanya untuk marker BEGIN; ts diisi dalam ns */
static bool frame_line_ts(const char *line, uint64_t *ts) {
    const char *mk = strstr(line, g_cfg.frame_marker);
    if (!mk) return false;
    const char *b = strstr(line, ": B|");
    if (!b || b > mk) return false;
    const char *q = strstr(line, "] ");
    if (!q || q > b) return false;
    q += 2;
    while (*q && *q != ' ') q++;      /* flags */
    while (*q == ' ') q++;
    char *e;
    unsigned long long sec = strtoull(q, &e, 10);
    if (e == q || *e != '.') return false;
    const char *f = e + 1;
    unsigned long long frac = strtoull(f, &e, 10);
    int digits = (int)(e - f);
    if (digits <= 0 || digits > 9) return false;
    for (int i = digits; i < 9; i++) frac *= 10;
    *ts = (uint64_t)sec * 1000000000ULL + (uint64_t)frac;
    return true;
}

static void ctl_bump(ctl_t *c, int min_level) {
    if (c->level < min_level) c->level = min_level;
    else if (c->level < 3) c->level++;
    c->down = 0;
}

/* frame telat. Hanya dihitung jika pipeline sibuk (CPU atau GPU); kalau santai,
 * berarti app memang tidak memproduksi frame (fling selesai, layar diam) */
static void frame_jank(uint64_t now) {
    g_fc_jank++;
    bool gpu_busy = g_gpu_fd >= 0 && g_gpu_busy >= g_cfg.gpu_thr[0];
    bool cpu_busy = !g_have_stat || g_ema >= g_cfg.jank_press;
    if (!cpu_busy && !gpu_busy) return;
    if (now - g_fc_jank_at < (uint64_t)g_cfg.jank_cooldown_ms * NS_PER_MS) return;
    g_fc_jank_at = now;
    ctl_bump(&g_cpu, 2);
    if (g_ema < g_cfg.thr[g_cpu.level - 1]) g_ema = g_cfg.thr[g_cpu.level - 1];
    if (gpu_busy) ctl_bump(&g_gpu, 1);
    LOGV("jank: bump cpu=%d gpu=%d (press=%d gpu%%=%d)\n", g_cpu.level, g_gpu.level, g_ema, g_gpu_busy);
}

static void frame_on_commit(uint64_t ts, uint64_t now) {
    uint64_t last = g_fc_last;
    g_fc_last = ts;
    g_fc_frames++;
    if (last == 0 || ts <= last) return;
    uint64_t d = ts - last;
    if (d < 2 * NS_PER_MS) return;                       /* commit ganda */
    if (d > 100 * NS_PER_MS) { g_fc_late_run = 0; return; } /* jeda panjang, bukan jank */
    if (g_fc_typ == 0) { g_fc_typ = d; return; }

    if (d * 100 <= g_fc_typ * (uint64_t)g_cfg.jank_ratio) {
        g_fc_late_run = 0;
        if (d < g_fc_typ) g_fc_typ -= (g_fc_typ - d) / (d * 4 < g_fc_typ * 3 ? 3 : 8);
        else              g_fc_typ += (d - g_fc_typ) / 8;
        return;
    }
    if (++g_fc_late_run >= 4) {   /* ritme baru (mis. LTPO turun refresh), bukan jank */
        g_fc_typ = d;
        g_fc_late_run = 0;
        return;
    }
    frame_jank(now);
}

static void frame_parse(uint64_t now) {
    g_fbuf[g_flen] = '\0';
    char *line = g_fbuf;
    char *nl;
    while ((nl = memchr(line, '\n', (size_t)(g_fbuf + g_flen - line))) != NULL) {
        *nl = '\0';
        uint64_t ts;
        if (frame_line_ts(line, &ts)) frame_on_commit(ts, now);
        line = nl + 1;
    }
    size_t rest = (size_t)(g_fbuf + g_flen - line);
    memmove(g_fbuf, line, rest);
    g_flen = rest;
}

static void frame_poll(uint64_t now) {
    if (!g_ft_on) return;
    for (;;) {
        if (g_flen >= sizeof g_fbuf - 1) g_flen = 0;     /* tanpa newline: buang */
        ssize_t n = read(g_ft_pipe, g_fbuf + g_flen, sizeof g_fbuf - 1 - g_flen);
        if (n <= 0) break;
        g_flen += (size_t)n;
        frame_parse(now);
    }
}

static void frame_stats(uint64_t now) {
    if (!g_cfg.verbose || !g_ft_on || now - g_fc_stat_ns < 1000 * NS_PER_MS) return;
    flog("frame: commits=%d jank=%d typ=%lluus\n", g_fc_frames, g_fc_jank,
         (unsigned long long)(g_fc_typ / 1000));
    g_fc_frames = 0;
    g_fc_jank = 0;
    g_fc_stat_ns = now;
}

static void apply_levels(int cpu_lvl, int gpu_lvl) {
    g_cur_cpu_lvl = cpu_lvl;
    g_cur_gpu_lvl = gpu_lvl;
    for (int i = 0; i < g_ntr; i++) track_apply(&g_tr[i], cpu_lvl);
    knob_set(&g_k_ddr, cpu_lvl);
    knob_set(&g_k_l3, cpu_lvl);
    knob_set(&g_k_gpu, gpu_lvl);
}

static void update_levels(uint64_t now) {
    int c = g_cpu.level, g = g_gpu.level;
    if (g_cfg.kick_level > 0 && now < g_kick_until) {
        if (c < g_cfg.kick_level) c = g_cfg.kick_level;
        if (g < 1) g = 1;
    }
    if (c > g_cap) c = g_cap;
    if (g > g_cap) g = g_cap;
    if (c != g_cur_cpu_lvl || g != g_cur_gpu_lvl)
        LOGV("lvl cpu=%d gpu=%d | press=%d gpu%%=%d cap=%d temp=%ldmC thr=%d\n",
             c, g, g_ema, g_gpu_busy, g_cap, g_temp_mc, g_ntr);
    apply_levels(c, g);
}

static void gpu_update(uint64_t now) {
    g_last_gpu = now;
    long b;
    if (!pread_long(g_gpu_fd, &b)) return;
    g_gpu_busy = (int)b;
    ctl_update(&g_gpu, g_gpu_busy, g_cfg.gpu_thr, 10, g_down_n_gpu);
}

static void go_idle(void) {
    memset(&g_cpu, 0, sizeof g_cpu);
    memset(&g_gpu, 0, sizeof g_gpu);
    g_ema = 0;
    apply_levels(0, 0);
    frame_enable(false);
    LOGV("idle\n");
}

static void wake(uint64_t now) {
    g_kick_until = now + (uint64_t)g_cfg.kick_ms * NS_PER_MS;
    if (g_therm_fd >= 0 && now - g_last_thermal >= (uint64_t)g_cfg.thermal_ms * NS_PER_MS)
        thermal_update(now);
    update_levels(now);                       /* kick segera, sebelum scan thread */
    frame_enable(true);
    if (g_have_stat) {
        discover(now);
        for (int i = 0; i < g_ntr; i++) g_tr[i].primed = false;
        (void)sample_pressure(now);           /* baseline counter */
        update_levels(now);                   /* terapkan ke thread baru */
    }
}

/* return false = masuk IDLE */
static bool tick(uint64_t now) {
    if (input_drain()) {
        if (!g_have_stat || now - g_last_input > (uint64_t)g_cfg.gap_ms * NS_PER_MS)
            g_kick_until = now + (uint64_t)g_cfg.kick_ms * NS_PER_MS;
        g_last_input = now;
    }
    if (g_have_stat && now - g_last_discover >= (uint64_t)g_cfg.discover_ms * NS_PER_MS)
        discover(now);
    if (g_therm_fd >= 0 && now - g_last_thermal >= (uint64_t)g_cfg.thermal_ms * NS_PER_MS)
        thermal_update(now);
    if (g_gpu_fd >= 0 && now - g_last_gpu >= (uint64_t)g_cfg.gpu_poll_ms * NS_PER_MS)
        gpu_update(now);

    if (g_have_stat) {
        int p = sample_pressure(now);
        if (p > g_ema) g_ema = p;                 /* attack instan */
        else           g_ema -= (g_ema - p) >> 2; /* decay 25%/sampel */
        ctl_update(&g_cpu, g_ema, g_cfg.thr, g_cfg.hyst, g_down_n);
    }
    frame_poll(now);      /* umpan balik jank dari commit display */
    frame_stats(now);
    update_levels(now);

    if (g_cur_cpu_lvl == 0 && g_cur_gpu_lvl == 0 && now >= g_kick_until &&
        now - g_last_input >= (uint64_t)g_cfg.idle_ms * NS_PER_MS) {
        if (input_drain()) {
            g_last_input = now;
        } else {
            go_idle();
            return false;
        }
    }
    return true;
}

/* ============================================================
 * SETUP
 * ============================================================ */
/* daemon sendiri jalan di core kapasitas terkecil agar tidak membangunkan big core */
static void pin_self_little(void) {
    long ncpu = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu < 2) return;
    if (ncpu > 32) ncpu = 32;
    long caps[32];
    long min_cap = -1;
    for (int i = 0; i < ncpu; i++) {
        char p[80], b[16];
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpu_capacity", i);
        if (read_small(p, b, sizeof b) <= 0) return;
        caps[i] = atol(b);
        if (min_cap < 0 || caps[i] < min_cap) min_cap = caps[i];
    }
    cpu_set_t m;
    CPU_ZERO(&m);
    for (int i = 0; i < ncpu; i++)
        if (caps[i] == min_cap) CPU_SET(i, &m);
    (void)sched_setaffinity(0, sizeof m, &m);
}

static void shutdown_all(void) {
    apply_levels(0, 0);
    frame_shutdown();
    while (g_ntr > 0) untrack(g_ntr - 1, true);
}

int main(int argc, char **argv) {
    const char *conf = DEF_CONF;
    int force_verbose = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0) force_verbose = 1;
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) conf = argv[++i];
        else {
            fprintf(stderr, "pakai: %s [-c config] [-v]\n", argv[0]);
            return 2;
        }
    }
    if (getuid() != 0) {
        fprintf(stderr, "harus root\n");
        return 2;
    }

    cfg_defaults();
    cfg_load(conf);
    if (force_verbose) g_cfg.verbose = 1;
    cfg_sanitize();
    chmod_config_paths(); /* Terapkan permission 644 ke path sysfs */
    flog("FrameBoost v" FB_VERSION " start (sample=%dms idle=%dms)\n", g_cfg.sample_ms, g_cfg.idle_ms);

    mkdir(CONF_DIR, 0755);
    int lk = open(LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lk >= 0 && flock(lk, LOCK_EX | LOCK_NB) != 0) {
        flog("instance lain sudah berjalan\n");
        return 2;
    }

    /* sinyal diblok kecuali saat tidur (ppoll/epoll_pwait) -> tanpa race */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    sigset_t blocked, unblocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGTERM);
    sigaddset(&blocked, SIGINT);
    sigprocmask(SIG_BLOCK, &blocked, NULL);
    sigemptyset(&unblocked);

    (void)setpriority(PRIO_PROCESS, 0, -8);
    pin_self_little();

    input_init();
    if (g_nin == 0) {
        flog("touchscreen tidak ditemukan di /dev/input\n");
        return 2;
    }

    char tmp[16];
    g_have_stat = read_small("/proc/self/schedstat", tmp, sizeof tmp) > 0;
    if (!g_have_stat)
        flog("/proc/<tid>/schedstat tidak ada -> mode touch-kick saja (tanpa load-aware)\n");

    knob_init(&g_k_gpu, "gpu", g_cfg.gpu_min, g_cfg.gpu_avail, g_cfg.gpu_pct, g_cfg.gpu_abs);
    knob_init(&g_k_ddr, "ddr", g_cfg.ddr_min, g_cfg.ddr_avail, g_cfg.ddr_pct, g_cfg.ddr_abs);
    knob_init(&g_k_l3,  "l3",  g_cfg.l3_min,  g_cfg.l3_avail,  g_cfg.l3_pct,  g_cfg.l3_abs);
    if (g_cfg.gpu_busy[0]) {
        g_gpu_fd = open(g_cfg.gpu_busy, O_RDONLY | O_CLOEXEC);
        if (g_gpu_fd < 0) flog("gpu busy tidak bisa dibaca -> GPU hanya ikut kick\n");
    }
    thermal_open();
    frame_init();
    if (g_have_stat) g_sf_pid = find_sf();
    flog("surfaceflinger pid=%d\n", (int)g_sf_pid);

    apply_levels(0, 0);   /* paksa nilai asli (bersihkan sisa boost) */

    bool active = false;
    uint64_t next = 0;
    const uint64_t period = (uint64_t)g_cfg.sample_ms * NS_PER_MS;

    while (g_running) {
        if (!active) {
            struct epoll_event ev[4];
            int n = epoll_pwait(g_ep, ev, 4, -1, &unblocked);   /* idle: 0 wakeup */
            if (n <= 0) continue;
            uint64_t now = now_ns();
            (void)input_drain();
            g_last_input = now;
            wake(now);
            active = true;
            next = now + period;
        } else {
            uint64_t now = now_ns();
            if (next > now) {
                uint64_t rem = next - now;
                struct timespec ts;
                ts.tv_sec = (time_t)(rem / 1000000000ULL);
                ts.tv_nsec = (long)(rem % 1000000000ULL);
                ppoll(NULL, 0, &ts, &unblocked);
            }
            if (!g_running) break;
            now = now_ns();
            if (!tick(now)) { active = false; continue; }
            next += period;
            if (next <= now) next = now + period;
        }
    }

    flog("shutdown, mengembalikan nilai asli\n");
    shutdown_all();
    return 0;
}
