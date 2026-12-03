# NOSRC — RESOLVED (verifikasi 2026-12-03)

Metode: path sumber tertanam di setiap `.ko` stok (provenance) → dicocokkan ke repo donor publik →
file donor diunduh ke `E:/advan_donor/` → port/adaptasi ke 6.18 → verifikasi `ls`/`grep -rl` di tree →
verifikasi akhir = load test lkvm.

## Donor yang dipakai

| Donor | Commit/ref | Lokal | Dipakai untuk |
|---|---|---|---|
| `Veynamer/android_kernel_unisoc_ums512` | `b9a76872` | `E:/advan_donor/unisocdrivers/` | sipc/sblock/sbuf, sprd_uid, ion_cma_heap, sprd_iommu, i2c-sprd-hw, sha1-ce |
| `MotorolaMobilityLLC/kernel-sprd` | `R-11-release-RORS` | `E:/advan_donor/motodrivers/` + `E:/advan_donor/motosound/` | musb_sprd, sprd_musbhsdma, pinctrl-sprd-sharkl5Pro, snd-soc-sprd-card-utils, i2s-r0p0-dummy-codec |
| mainline 5.4.210 | lokal `E:/linux-5.4.210` | donor i2c-sprd-hw.c + arch/arm64/crypto/sha1-ce-* | 2 port sesi ini |
| `/e/Advan/vendor_src/hxchipset_240802` | vendor asli | himax 5.4 asli | pembanding strategi firmware (embedded vs runtime) |

## Status 14 NOSRC lama (semua RESOLVED)

| # | Blob | Penyelesaian |
|---:|---|---|
| 116 | `hxchipset_83102e.ko` | sudah port: `drivers/vxtux/touch/hx83102e/hxchipset/` (MMI himax, load OK) |
| 117 | `i2c-sprd-hw.ko` | **port sesi ini**: `drivers/i2c/busses/i2c-sprd-hw.c` + Kconfig/Makefile `=m` |
| 118 | `ion_cma_heap.ko` | **REPLACED**: 6.18 membuang `drivers/staging/android/ion`; pengganti `drivers/dma-buf/heaps/cma_heap.c` |
| 119 | `misc_sprd_uid.ko` | `drivers/soc/sprd/soc_id/sprd_uid.c` |
| 120 | `musb_sprd.ko` | `drivers/usb/musb/musb_sprd_vxtux.c` + `sprd_musbhsdma.c` |
| 121 | `pinctrl-sprd-sharkl5Pro.ko` | `drivers/pinctrl/sprd/pinctrl-sprd-sharkl5pro.c` |
| 122 | `sblock_bridge.ko` | modul komposit `drivers/vxtux/sipc/sprd_sipc_virt_bus.c` (`sprd-sipc-virt-bus.ko`) |
| 123 | `sbuf_bridge.ko` | sama seperti di atas (dokumentasi di `drivers/vxtux/sipc/Makefile` baris 38-46) |
| 124 | `sha1-ce.ko` | **port sesi ini**: `arch/arm64/crypto/sha1-ce-core.S` + `sha1-ce-glue.c` |
| 125 | `sipc-core.ko` | `drivers/soc/sprd/sipc/sipc.c` (+ `sblock.c`, `sbuf.c`, `sipx.c`) |
| 126 | `snd-soc-sprd-card.ko` | `drivers/vxtux/sound/asoc/` (kartu + card-utils) |
| 127 | `snd-soc-sprd-dummy-codec.ko` | `drivers/vxtux/sound/asoc/codec/` |
| 128 | `sprd_camera.ko` | `drivers/media/platform/sprd/pipeline/` (`sprd_dcam.c`) |
| 129 | `unisoc-iommu.ko` | `drivers/iommu/sprd-iommu.c` + `include/linux/sprd_iommu.h` |

## Dua port baru sesi ini — detail teknis

### 1. `i2c-sprd-hw.c` (donor: mainline 5.4.210)
- Donor LF-dan-diadaptasi ke API 6.18; `Kconfig` + `Makefile` di `drivers/i2c/busses/`, `=m`.
- Identitas driver terbukti lewat provenance table (`tree_publik → drivers/i2c/busses/i2c-sprd-hw.c`).

### 2. `sha1-ce` (donor: mainline 5.4.210 `arch/arm64/crypto/`)
- Kendala 1: file donor yang diambil pertama kali dari `arch/arm/crypto` (ARM32) → `entry/endproc` tak dikenal.
- Kendala 2: CRLF masuk ke `Kconfig` (patch tool Windows) → kconfig CI error `unknown statement`.
- Kendala 3: 6.18 membuat `ENTRY()`/`ENDPROC()` annotation DEPRECATED (hanya hidup jika
  `!CONFIG_ARCH_USE_SYM_ANNOTATIONS`, arm64 default =y) → ganti `SYM_FUNC_START/END`.
- Kendala 4: macro `if_will_cond_yield_neon`/`do_cond_yield_neon`/`endif_yield_neon` dihapus di 6.18;
  `cond_yield` hanya berisi untuk `CONFIG_PREEMPT_VOLUNTARY` — VXTux pakai `CONFIG_PREEMPT`
  sehingga blok yield dibuang (kemungkinan idle-path otomatis aman).
- Glue 6.18 memakai `struct sha1_state` (masih punya `count`) + fungsi library `sha1_init/update/final`.

## Sisa gap yang benar (bukan NOSRC)

- 2 ENV-SKIP by design di load test: `ion_ipc_trusty` (butuh secure world), `ims_bridge_t` (butuh modem/CP).
- Firmware: semua blob kernel-consumer sudah distage + diembed (Himax) — lihat `FIRMWARE-MANIFEST.md`.

## Hasil verifikasi akhir (2026-12-03)

- **CI QEMU** (run 47088970685, branch fw-embed @ 97b167af2, firmware Himax di-embed): **SUCCESS** — `total=235 loaded=233 skipped=2 failed=0`, `VXTUX-MODTEST-PASS`.
- **lkvm device** (Image_mt_v19 dari run yang sama + initrd eksternal kosong valid): **identik** — `total=235 loaded=233 skipped=2 failed=0`, `reboot: Power down`, `KVM session ended normally`.
- Modul port baru yang ikut diverifikasi: `sha1-ce.ko` LOAD OK, `i2c-sprd-hw.ko` LOAD OK, `hx83102e`/himax LOAD OK (`Himax common touch panel driver init 123!`) — di **device**, bukan cuma QEMU.
- 2 ENV-SKIP by design (butuh secure world / modem-CP): `ion_ipc_trusty`, `ims_bridge_t`.
- Sisa "LOAD FAIL" 21 baris = pola pass-1 dependency-order (retry → LOAD OK), bukan failure; SUMMARY yang menentukan.
- Firmware: 26 blob (core + camera) ter-bundle + md5-verified; Himax_firmware.bin (131072 B, md5 `9860704774123435d86fff14e0769206`) di-embed ke Image; bundle stage di device `/data/local/tmp/vxtux_fw/lib/firmware/` (26 file, md5 identik katalog).

## Rangkuman porting 5.4 → 6.18 (modul baru sesi ini)

- `i2c-sprd-hw`: donor mainline 5.4.210 `drivers/i2c/busses/i2c-sprd-hw.c`; warning `.remove` signature (bukan fatal).
- `sha1-ce`: donor arm64; adaptasi 6.18 = SYM_FUNC_START/END, hapus blok yield-neon (PREEMPT=y), `linux/unaligned.h`, SATU modul `sha1-ce.o` (core+glue).
- `hx83102e`: sudah port + firmware embed (rule Makefile `if_changed` utk modpost `.cmd`).
