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
