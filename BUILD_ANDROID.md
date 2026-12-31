# Build Android ARM64 APK via GitHub Actions

Repositori privat `voxasss30-dotcom/Free-Fire-Ob47` ini berisi proyek lengkap host Android NDK (`arm64-v8a`) + OpenGL ES 3.0 (aman untuk GPU Mali/MediaTek) + Storage Access Framework `.iso` picker + Virtual Touch Buttons (`sceCtrlData`) + overlay Settings + GitHub Actions workflow `.github/workflows/build.yml`.

## Konfigurasi Release Privat (Sudah Dipasang)

- **Release Tag**: `3rd-birthday-raw`
- **Asset**: `3rd.Birthday.The.USA.zip`
- **SHA-256**: `5df848cdee9f12a8ccb09bb16a01c6017a09abf61a4a7b07fd7c6f749ea83728`
- **Autentikasi**: Menggunakan `gh release download` dengan `GH_TOKEN: ${{ secrets.GITHUB_TOKEN }}` (aman untuk repositori privat).

## Fitur Settings di Dalam Aplikasi Android

Bisa dibuka dari **layar awal** maupun tombol **Menu** saat game berjalan (tersimpan di `SharedPreferences`):
1. **Grafis**: Resolution Scale (`1x` / `2x` / `3x`), Frame Limiter (`30 FPS` / `60 FPS`), dan toggle **Show FPS**.
2. **Kontrol Sentuh**: Mode **Edit Posisi (Drag)** langsung di layar untuk setiap grup tombol, slider **Ukuran**, slider **Opacity/Transparansi**, toggle **Getar (Haptic Feedback)**, dan tombol **Reset Layout**.
3. **Audio & Sistem**: Toggle **Audio On/Off** dan pemilihan **Lokasi Folder Save Data PSP** via SAF (`OpenDocumentTree`).

## Cara Menjalankan Build

1. Push seluruh file proyek ke branch `main` di `voxasss30-dotcom/Free-Fire-Ob47`.
2. GitHub Actions akan otomatis memicu workflow **Build The 3rd Birthday Android ARM64 APK** (atau jalankan manual dari tab **Actions → Run workflow**).
3. Setelah selesai, download artifact `the-3rd-birthday-arm64-apk` dan `psprecomp-3rd-birthday-analysis`.
