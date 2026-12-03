# Firmware Manifest — ADVAN Tab VX Lite (T618/UMS512) → VXTux 6.18.52

Katalog diambil dari perangkat (su + md5sum): `/vendor/firmware` (635 file) dan `/odm/firmware` (10 file).
Bundle staged lokal: `E:/vxtux_fw_bundle/firmware` (28 blob) + `E:/vxtux_fw_bundle/camera` (8 direktori sensor).
Verifikasi: **26/26 blob yang dipakai kernel md5 identik host↔device, 0 mismatch**.

## Firmware yang dikonsumsi driver di tree VXTux

| blob | ukuran | md5 (12) | path di device | konsumen di tree |
|---|---:|---|---|---|
| bt_configure_pskey.ini | 5,442 | e13e57135fd7 | /odm/firmware/bt_configure_pskey.ini | WCN BT — /odm/firmware, dibuka HAL BT vendor |
| bt_configure_pskey_aa.ini | 5,442 | e13e57135fd7 | /odm/firmware/bt_configure_pskey_aa.ini | WCN BT variant AA |
| bt_configure_rf.ini | 3,114 | 2d9b55ca1d08 | /odm/firmware/bt_configure_rf.ini | WCN BT RF |
| bt_configure_rf_aa.ini | 3,116 | de4dc1083c32 | /odm/firmware/bt_configure_rf_aa.ini | WCN BT RF variant AA |
| fm_board_config.ini | 994 | e2c32579f802 | /odm/firmware/fm_board_config.ini | fm_rf_marlin3.c → SYSTEM_FM_CONFIG_FILE /vendor/etc/fm_board_config.ini |
| gatekeeper.elf | 78,160 | a559340d5bfa | /odm/firmware/gatekeeper.elf | Trusty gatekeeper TA — userspace (/odm/firmware) |
| gnssmodem.bin | 595,116 | d723f40cd74c | /odm/firmware/gnssmodem.bin | wcn_boot.c (GNSS/PMEM) |
| wcnmodem.bin | 947,120 | 72862f3b7c00 | /odm/firmware/wcnmodem.bin | drivers/vxtux/net/wireless/sprdwcn/platform/wcn_boot.c (WCN bootstrap) |
| wifi_board_config.ini | 7,015 | 577528be5e8e | /odm/firmware/wifi_board_config.ini | rf_marlin3.c → /vendor/etc/wifi_board_config.ini |
| wifi_board_config_aa.ini | 7,023 | 2cb8e2c23f29 | /odm/firmware/wifi_board_config_aa.ini | rf_marlin3.c → /vendor/etc/wifi_board_config_aa.ini |
| Himax_firmware.bin | 131,072 | 986070477412 | /vendor/firmware/Himax_firmware.bin | himax_common.c (hx83102e) — runtime request_firmware(), atau embedded via CONFIG_TOUCHSCREEN_HIMAX_EMBEDDED_FIRMWARE |
| faceid_fw.bin | 2,742,868 | 209139f971f7 | /vendor/firmware/faceid_fw.bin | drivers/vxtux/npu/vdsp/Cadence/xrp/xrp_faceid.h |
| hdcp.elf | 373,072 | 9283cb871ad6 | /vendor/firmware/hdcp.elf | HDMI HDCP TA — userspace |
| network_coeff_fd_o.bin | 501,760 | fe6f6e6c5bcc | /vendor/firmware/network_coeff_fd_o.bin | xrp_faceid.c (VDSP facial detect) |
| network_coeff_fd_p.bin | 73,984 | 6d1b8f05cd05 | /vendor/firmware/network_coeff_fd_p.bin | xrp_faceid.c |
| network_coeff_fd_r.bin | 186,624 | bed0f9426e80 | /vendor/firmware/network_coeff_fd_r.bin | xrp_faceid.c |
| network_coeff_flv.bin | 1,091,328 | 76ac98b6ac12 | /vendor/firmware/network_coeff_flv.bin | xrp_faceid.c |
| network_coeff_fp.bin | 849,792 | 2eaa88d65185 | /vendor/firmware/network_coeff_fp.bin | xrp_faceid.c |
| network_coeff_fv.bin | 974,208 | 4ffd1e4057d3 | /vendor/firmware/network_coeff_fv.bin | xrp_faceid.c |
| novatek_ts_fw.bin | 196,608 | 4da0ee9802a4 | /vendor/firmware/novatek_ts_fw.bin | drivers/input/touchscreen/novatek_nvt_ts_spi (nt36xxx.h) |
| regulatory.db | 3,940 | 060c6dd5ae29 | /vendor/firmware/regulatory.db | net/wireless/reg.c (cfg80211) — firmware_class default /lib/firmware |
| regulatory.db.p7s | 1,182 | aa31717ccc9a | /vendor/firmware/regulatory.db.p7s | net/wireless/reg.c |
| soter.elf | 368,976 | 7c57dcc4959c | /vendor/firmware/soter.elf | Trusty TA — dibuka userspace HAL (trusty_ta), path /vendor/firmware |
| sprdnnhal.bin | 3,395,968 | 1c84a21b1536 | /vendor/firmware/sprdnnhal.bin | NPU HAL vendor (userspace /vendor/lib64) — bukan request kernel |
| tui_ta_demo.elf | 389,456 | 616d751eaa14 | /vendor/firmware/tui_ta_demo.elf | Trusty TUI TA — userspace |
| vdsp_firmware.bin | 947,949 | 5cbbcc9b99a0 | /vendor/firmware/vdsp_firmware.bin | drivers/vxtux/npu/vdsp (SPRD_VDSP) |

## Penempatan firmware

1. **Device nyata**: semua blob sudah ada di partisi vendor/odm — tidak ada yang perlu dipindah. Yang penting driver VXTux memakai path yang sama dengan vendor: `wifi_board_config*.ini` → `/vendor/etc/`, `fm_board_config.ini` → `/vendor/etc/`, sisanya `/vendor/firmware` atau `/odm/firmware`.
2. **Guest lkvm**: stage bundle ke `/lib/firmware` di rootfs guest (firmware_class default) — dipakai saat probe driver, bukan saat insmod.
3. **Embedded (build-time)**: `Himax_firmware.bin` disalin ke `drivers/vxtux/touch/hx83102e/hxchipset/` lalu `CONFIG_TOUCHSCREEN_HIMAX_EMBEDDED_FIRMWARE=y` → FW touch ikut di dalam Image (parity vendor 5.4 yang memakai tabel embedded `gHimax_firmware_list` di `himax_firmware.c`).
4. **Trusty TA** (soter/gatekeeper/tui_ta_demo/hdcp `.elf`): tidak ada string request di driver tree VXTux — dibuka HAL userspace, jadi cukup tersedia di partisi.
5. **Camera**: 8 direktori sensor (gc05a2, gc5025, gc8034, ov8856_shine, s5k4h5, s5k4h7yx, sc500kmj, sc500sj + `cfg.xml`) sudah di-stage untuk port `sprd_camera` yang masih NOSRC.

## Yang tidak ada di device

- `Himax_mpfw.bin`, `registrar.elf`: tidak ditemukan di partisi → MMI mpfw/keystore jatuh ke firmware primer (catatan, bukan blocker build).
- `/etc/firmware/ICNL9911*.bin`: string default driver Chipone (ICNL9911) — perangkat ini memakai panel Himax HX83102E, file tersebut tidak ada (dan tidak dibutuhkan).
