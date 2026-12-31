# Profile: `3rd_birthday`

Direktori ini disiapkan untuk menyimpan output **analisis & static recompilation nyata** dari executable *The 3rd Birthday* (`BOOT.BIN` / `EBOOT.BIN` yang sudah didekripsi) menggunakan framework `jessicanataliagta/PSPRecomp`.

- **TIDAK ada** offset, alamat fungsi, atau NID karangan di dalam repositori ini.
- Saat GitHub Actions (`.github/workflows/build.yml`) dijalankan dengan file `.iso` atau `BOOT.BIN`/`EBOOT.BIN` terdekripsi Anda:
  1. `scripts/extract_psp_boot.py` memvalidasi header ELF (`\x7fELF`) dan mencetak `e_entry`, `e_machine`, jumlah section/program header asli.
  2. `scripts/run_psprecomp.sh` menjalankan `psp_analyze` dan `psp_recomp` langsung pada executable tersebut.
  3. Hasil analisis tersimpan di `profiles/3rd_birthday/analysis/`, dan unit C++ hasil recomp masuk ke `app/src/main/cpp/generated/` beserta `generated_sources.cmake` agar otomatis ikut dikompilasi ke `lib3rdbirthday.so` (`arm64-v8a`).
