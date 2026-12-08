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
