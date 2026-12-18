# TODO & Timeline Dual-Boot HyperOS + Darwin 27 (`veux` / Redmi Note 11 Pro 5G)

Dokumen ini disusun sebagai acuan permanen lintas sesi agar progres porting, diagnosa hardware, dan rencana dual-boot tetap aman dan terdokumentasi meski konteks/token habis.

---

## 1. Pembersihan Disk Mac (Selesai)

Sebelum pembersihan, disk macOS tersisa **`1.6 GiB` (99% penuh)**. Yang **sudah dihapus** (aman, tidak merusak toolchain maupun image boot aktif):

- `/Users/zatwasdead/hakios-sd695/iPhone12,1_27.2_24B119_Restore.ipsw` (**10 GB**) — sudah selesai diekstrak ke `ios27/`.
- `/Users/zatwasdead/hakios-sd695/ios27/image-tree-prune` (**4.1 GB**) — staging tree yang sudah dikemas ke [`system27-prune.apfs`](file:///Users/zatwasdead/hakios-sd695/ios27/system27-prune.apfs).
- `/Users/zatwasdead/hakios-sd695/mu-silicium-xiaomi-sm6375/Build` (**133 MB**) — artefak build UEFI intermediate (`veux-loader-usb-v3.img` tetap disimpan).
- File eksperimen loader & logdump lama (**~14 MB**): `test-shim-loader.img`, `test-silicium-only.img`, `veux-boot-v3.img`, `veux-loader-only-v3.img`, `veux-logdump.bin`, `veux-logdump-2.bin`, `veux-logdump-3.bin`.

**Hasil `df -h` setelah hapus:** **`18 GiB` tersedia** (`108Gi` dipakai dari `143Gi`, 86%).

### Folder besar yang sengaja MASIH disimpan (kandidat hapus opsional nanti)
- `ios27/rootfs` (`12 GB`), `ios27/cryptex` (`7.0 GB`), `ios27/dyld-strip` (`5.7 GB`) — masih diperlukan jika ingin membangun ulang [`root26-darwin.apfs`](file:///Users/zatwasdead/hakios-sd695/ios27/root26-darwin.apfs) (`root26-darwin.sh`) atau membuat image `--metal` (`.metallib` sistem lewat [`mkimage26.py`](file:///Users/zatwasdead/hakios-sd695/hakios/darwin/tools/mkimage26.py)).
- `mu-silicium-xiaomi-sm6375` (`~2.0 GB` repo UEFI sumber), `hakios-sm7325` (`99 MB`).

---

## 2. Status Dual-Boot Aman Saat Ini (HyperOS Utuh)

- **`slot a` (`boot_a` + `userdata`)**: **HyperOS Android** (tidak disentuh sama sekali; data Android aman).
- **`slot b` (`boot_b`)**: **`xnuloader`** ([`veux-loader-usb-v3.img`](file:///Users/zatwasdead/hakios-sd695/veux-loader-usb-v3.img), `1.5 MB`).
- **Cara pindah OS sementara (RAM-only)**:
  - Kembali ke **HyperOS**: masuk Fastboot (**Volume Bawah + Power**) -> `fastboot set_active a && fastboot reboot`.
  - Masuk **xnuloader** untuk boot iOS: masuk Fastboot -> `fastboot set_active b && fastboot reboot`.
- **Catatan USB penting**:
  - Port USB `@14400000` stabil mengirim penuh 9 chunk (`4.2 GiB`); port `@14200000` pernah terputus di chunk 5.
  - Jangan pernah memotong output `fastboot getvar all` dengan `| head` (menyebabkan `SIGPIPE` dan endpoint USB ABL fastboot nyangkut).

---

## 3. Apa yang Sudah Selesai

1. **Boot Darwin 27.2 (`24B119`) ke SpringBoard (CPU / software renderer)**
   - [`system27-prune.apfs`](file:///Users/zatwasdead/hakios-sd695/ios27/system27-prune.apfs) (`4.2 GB`) dan [`root26-darwin.apfs`](file:///Users/zatwasdead/hakios-sd695/ios27/root26-darwin.apfs) (`32 MB`).
   - Multi-core SMP (`cpus=8`), CPU frequency (`cpufreq-epss`), tombol (`buttons-pmic`), RTC (`PMK8350`), display `1080x2400`, dan touchscreen **Goodix GT9896** (`touch-goodix-i2c`) sudah berjalan.
2. **Build Mesa 25.0.7 + `HakiosMetal.bundle` (`arm64e`)**
   - Bison 3.8.2 & shim [`host-bin`](file:///Users/zatwasdead/hakios-sd695/host-bin) + fix [`metal.sh`](file:///Users/zatwasdead/hakios-sd695/hakios/darwin/userland/metal.sh) (`/dev/stdin` -> `-`).
   - [`HakiosMetal`](file:///Users/zatwasdead/hakios-sd695/ios27/obj/HakiosMetal) (`9,245,472` bytes) terpasang di `root26-darwin.apfs` bersama firmware `a630_sqe.fw` dan `a615_zap.{mdt,b00,b01,b02}`.
3. **Porting Kernel Driver GPU Adreno 619 & RPM GLINK**
   - Capability `"gpu-a619"` (`HAKIOS_HAS_GPU_A619`) ditambahkan di [`board.h`](file:///Users/zatwasdead/hakios-sd695/hakios/drivers/board/board.h), [`boards.py`](file:///Users/zatwasdead/hakios-sd695/hakios/tools/boards.py), dan [`board.dts`](file:///Users/zatwasdead/hakios-sd695/hakios/arch/arm64/boot/dts/veux/board.dts).
   - Driver [`adreno_a619.c`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/dev/board/adreno_a619.c) & [`rpm_glink.c`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/dev/board/rpm_glink.c) terintegrasi ke [`adreno.c`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/dev/board/adreno.c), [`drivers.c`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/dev/board/drivers.c), [`loader_return.c`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/osfmk/arm64/loader_return.c), dan kernel berhasil dibangun (`mach.development.bcm2837`).
4. **Skrip Boot Chunking**
   - [`boot_veux_darwin27.py`](file:///Users/zatwasdead/.gemini/antigravity-cli/brain/f334593a-c8ad-4253-bdf8-28e53a4faf59/scratch/boot_veux_darwin27.py) mengirim `system27-prune.apfs` per 512 MiB chunk dan mendukung `--fast` (1,6 detik upload kernel saja).

---

## 4. Diagnosa & Progres Driver Saat Ini

1. **CrashDump `05c6:900e` Terisolasi (`rpm_glink.c`):**
   - Uji `gpu=0 metal=0` tanpa `rpm_glink=0` masih masuk CrashDump `05c6:900e`, sedangkan **`--gpu 0 --metal 0 --extra rpm_glink=0`** berhasil **boot bersih sampai SpringBoard** (`result: running 999 0`).
   - Penyebab CrashDump pada firmware HyperOS terisolasi di [`rpm_glink.c`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/dev/board/rpm_glink.c). Toggle `rpm_stage=0..3` + `#define printf say` sudah ditambahkan ke `rpm_glink.c` untuk menemukan offset/akses mana (`0x045f0000` 16K mapping, FIFO index, atau IPCC `0x00208000`) yang ditolak TrustZone HyperOS.
2. **GPU Adreno 619 (`adreno_a619.c`) Stage 1–4 Lolos (`532 MHz`), Tertahan di `secvid_trust=0x1`:**
   - Pada uji `--gpu 1 --metal 0 --extra rpm_glink=0`, seluruh tahap berikut **sudah berjalan tanpa CrashDump** (`/tmp/veux_gpu_v2.log`):
     - `stage 1`: `fuse=0xb1`, rail `PM6125 S8` aktif (`vset=784 mV status1=0x8f en_ctl=0x80`), CX+GX GDSC & clock GPUCC menyala.
     - `stage 2`: SMMU `cb4` & GMMU 39-bit aktif (`SCTLR=0x67`, `TTBR0=0x20b4b8000`).
     - `stage 3`: `holi_hw_init` + `CP_ME_INIT` sukses.
     - `stage 4`: PLL0 terkunci dan clock core terukur **`532 MHz` (`measured 532 MHz`)**.
   - **Temuan blocker `stage 5` (`zap_load`):** setelah menambahkan `#define printf say` di [`adreno_a619.c`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/dev/board/adreno_a619.c), log `oem log` menampilkan **`a619: zap authenticated, secvid_trust=0x1` -> `a619: zap load failed`**. Artinya ketiga panggilan TrustZone PAS (`INIT_IMAGE`, `MEM_SETUP`, `AUTH_AND_RESET`) sukses, tetapi setelah `CP_SET_SECURE_MODE 0`, register `RBBM_SECVID_TRUST_CNTL` (`0xf400`) masih membaca `0x1` sehingga shader `HakiosMetal` belum dibuka.
   - Build kernel terbaru (`mach.development.bcm2837`) baru saja ditambahkan pemetaan `ml_io_map_unmappable` untuk GMU wrapper (`A619_GMUW_PA = 0x0596a000`), flush ring buffer penuh sebelum `CP_SET_SECURE_MODE 0`, serta log diagnostik `sptprac`, `rptr`/`wptr`/`ok`, `hw_fault`, `rbbm_status`, dan `SMMU sGFSR/cb_fsr`.

---

## 5. Timeline TODO yang Kurang (Urutan Eksekusi)

### Fase 1 — Baseline Boot (`rpm_glink=0`)
- [x] Keluar dari CrashDump & boot baseline dengan `--gpu 0 --metal 0 --extra rpm_glink=0` sampai SpringBoard iOS (`result: running 999 0`).
- [x] Tambah `rpm_stage=0..3` & `#define printf say` di [`rpm_glink.c`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/dev/board/rpm_glink.c) serta lewati tunggu 4 detik RPM di [`adreno_a619.c`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/dev/board/adreno_a619.c) saat `rpm_glink=0`.

### Fase 2 — Aktifkan GPU Adreno 619 & Hardware Metal (`gpu=1`, `metal=1`) [SEDANG BERJALAN]
- [x] Verifikasi `gpu=1 metal=0 rpm_glink=0` lolos `stage 1`–`4` (`532 MHz`, GMMU aktif, `PM6125 S8 784 mV`) dan isolasi kegagalan ke `secvid_trust=0x1` pada `stage 5`.
- [ ] Uji kernel diagnostik terbaru untuk melihat apakah `CP_SET_SECURE_MODE 0` stall (`rptr` tidak bergerak / `SP/TP` off) atau tidak clear `secvid_trust`, lalu perbaiki hingga `stage 5` (`zap ok=1`) & `stage 6` (`Adreno 619 ready`, `HakiosGPUStart`) lolos.
- [ ] Uji `--gpu 1 --metal 1 --extra rpm_glink=0`: verifikasi log `HakiosMetal`, FPS, `oem screenshot`, dan hilangnya glitch visual UI (Liquid Glass & jam lock screen). Jika CoreAnimation butuh `.metallib`, bangun ulang rootfs lewat `mkimage26.py --prune --metal`.

### Fase 3 — Perbaiki `rpm_glink.c` di HyperOS (`rpm_stage=1` -> `3`)
- [ ] Uji `--gpu 1 --metal 0 --extra "rpm_glink=1 rpm_stage=1"` untuk membaca FIFO index `0x045f0000` dengan aman lewat `oem log`, lalu lanjut `rpm_stage=2` & `3`.
- [ ] Perbaiki akses `0x045f0000` / `0x00208000` yang memicu `05c6:900e` di HyperOS agar [`hakios_rpm_glink_ready()`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/dev/board/rpm_glink.h#L12) aktif (membuka boost GPU >650 MHz, regulator Bluetooth, dan Wi-Fi).

### Fase 4 — Porting Wi-Fi & Bluetooth `WCN3990` (Read-Only ke Partisi Android)
- [ ] Tambah capability `HAKIOS_HAS_WIFI_WCN3990` di `board.h`, [`boards.py`](file:///Users/zatwasdead/hakios-sd695/hakios/tools/boards.py), dan [`board.dts`](file:///Users/zatwasdead/hakios-sd695/hakios/arch/arm64/boot/dts/veux/board.dts).
- [ ] Porting dari [`0019-modem-and-adsp.patch`](file:///Users/zatwasdead/hakios-sd695/IOS-veux/xnu/patches/0019-modem-and-adsp.patch) & [`0008-storage-and-firmware.patch`](file:///Users/zatwasdead/hakios-sd695/IOS-veux/xnu/patches/0008-storage-and-firmware.patch):
  - SMEM (`0x80900000`), SMP2P, GLINK, QRTR ke `MPSS` (`PAS 4`, `0x8b800000`).
  - `TFTP` read-only dari `modem_a` & `rmtfs` read-only dari `modemst1`/`modemst2` ke RAM via [`hakios_ufs_read_partition`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/dev/board/ufs.c#L1488) (write modem tetap hanya di RAM).
  - Power rail WCN via [`hakios_rpm_glink_enable_wcn()`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/dev/board/rpm_glink.h#L14) dan layanan QMI `WLFW` (`0x45`).
- [ ] Porting radio `WCN3990` dari [`0021-wifi-and-networking.patch`](file:///Users/zatwasdead/hakios-sd695/IOS-veux/xnu/patches/0021-wifi-and-networking.patch) (`veux_wlan.c` + `topaz_sta.c`) ke kontrak HakiOS [`sta.h`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/sys/board/sta.h) dan [`net.h`](file:///Users/zatwasdead/hakios-sd695/xnu-12377-hakios/bsd/sys/board/net.h).
  - **Penting**: Jangan pakai `RADIO_POOL_PA = 0xe8000000` secara hardcoded karena menabrak `lowdma=0xe8000000 lowdma_mb=128`; alokasikan lewat `IOMallocContiguous`/`kmem_alloc_contig` + page table S1 SMMU `apps_smmu` (`0x0c600000`, SID `0x80`).
- [ ] Porting **Bluetooth (`WCN3990` UART)** dari [`0017-bluetooth.patch`](file:///Users/zatwasdead/hakios-sd695/IOS-veux/xnu/patches/0017-bluetooth.patch) + `hakios_rpm_glink_enable_wcn()` + integrasi `bt_uart.c`.
- [ ] Uji scan Wi-Fi, join WPA2, DHCP `en0`, serta toggle/pairing Bluetooth di iOS.

### Fase 5 — Dual Boot Mandiri / Permanen (Opsional, Setelah GPU + Metal + Wi-Fi + BT Stabil)
- [ ] Saat ini `boot_veux_darwin27.py` mewajibkan Mac lewat USB setiap boot karena rootFS Darwin 27 (`4.2 GiB`) dimuat di RAM.
- [ ] Agar bisa dual boot tanpa Mac/USB terus-menerus:
  - Evaluasi jalur DSU (`oem dsu`, extent-mapped file di `userdata` tanpa format Android) atau partisi `darwin` (lihat [`darwin-write.py`](file:///Users/zatwasdead/hakios-sd695/hakios/darwin/tools/darwin-write.py) & `Documentation/darwin27-ubuntu.ru.md`) + `mkimage26.py --prune --metal` (`dyld-strip/` & `cryptex/` masih dipertahankan untuk ini).
  - **Aturan keselamatan**: jangan ubah tabel partisi/`userdata` tanpa backup penuh terlebih dahulu, dan selalu jaga `slot a` (HyperOS) tetap utuh.
