# cannon-linux

Mainline Linux `7.3.0` kernel patches, config, out-of-tree modules, initramfs/userspace helpers, and GitHub Actions build pipeline for the **Xiaomi Redmi Note 9 5G (`cannon`, M2007J22C / MT6853T)**.

> **Disclaimer**: Experimental hobbyist/community port. **Flash at your own risk.** Never flash `preloader`, `lk`, `lk2`, `dtbo`, `vbmeta`, or `super` from untrusted sources, and always keep a backup of your stock `boot.img` / `recovery.img`.

---

## Upstream Credits

This repository is a patchset (`41` files) plus out-of-tree experimental modules on top of existing community work — not an original mainline port from scratch:

- **MT6853 mainline kernel base**: [`mt6853-mainline/linux`](https://github.com/mt6853-mainline/linux) at commit `a2c1f8d119fda19741930d655a9db241f61ffc9f` (Linux `7.3.0`, originally targeting OPPO `PECM30` / MT6853)
- **Modem / DPMAIF reference**: [`mt6853-mainline/modemmanager-mt6853`](https://github.com/mt6853-mainline/modemmanager-mt6853)
- **Xiaomi `cannon` device/panel/touch references**: [`xiaomi-mt6853-devs`](https://github.com/xiaomi-mt6853-devs) (`android_kernel_xiaomi_cannon`, `android_device_xiaomi_cannon`)
- **Wayland shell & Android runtime**: [`denialwm/denial`](https://github.com/denialwm/denial) and [`denialwm/droidloom`](https://github.com/denialwm/droidloom)

---

## Hardware Status (`v3` / `ci-875f311` + `ac1adfe` + `2602819`)

| Component | Status | Notes |
| --- | --- | --- |
| Boot / UFS / Persistent rootfs | Working | `switch_root` from initramfs onto `userdata` ext4 |
| Display (`j22_43_03_0c,vdo`, 1080×2340@60Hz) | Working | Native MIPI-DSI video mode |
| GPU (Panfrost / Mali-G57 MC3) | Working | `DRIVER_SYNCOBJ_TIMELINE` enabled for DroidLoom (Android 17); GLES path used (PanVK not usable on Mesa 26.3.3 here) |
| Backlight (`LM36273`) & DPMS | Working | Linked to DRM panel blank/unblank |
| Touchscreen (`FT8720M` over SPI) | Working | Firmware loaded from `/lib/firmware/focaltech_ts_fw_xinli3th.bin` (not included here); sleep (`0xA5=0x03`) & wake recalibration; `boot.sh` binds by `*11018000.spi*` address after SPI2 was enabled |
| Memory & ZRAM | Working | `~5.42 GiB` visible (unused `zmc-default` removed) + ZRAM (`zstd`/`lzo-rle` supported) |
| Wi-Fi & Hotspot (`gen4m` + `iwd` / `hostapd`) | Working | Concurrent STA+AP, 5 GHz preferred, `BBR` + `fq` + `TCPMSS`, `NET_SCH_INGRESS`, container netns notifier fix |
| Bluetooth | Working | Powered via `mtk-consys` |
| Battery & Fast Charging (PD + QC/HVDCP) | Working | USB Type-C/PD via `mt6360-tcpc` + `CONFIG_USB` (PC 5V/3A `[PD]`); A-port QC/HVDCP 9V auto via T-PHY `BC11_SW_EN` (`qc_soc_limit=90` default; `bc12_enable` runtime toggle) |
| Shutdown / Poweroff | Working | Clears MT6359 `PPCCTL0` (`0xa08`) `RG_PWRHOLD` on `POWER_OFF_PREPARE` for true PMIC power cut; short press 1–2 s powers on (`bootreason=PowerKey`) |
| Torch / Keys / Haptics | Working | `mt6360` FLED torch, PMIC/GPIO keys, haptic motor |
| Auto-Rotate (`Bosch BMI220` on `spi2@11012000`) | Working | Mainline `bmi270_core`/`bmi270_spi` modules + `/lib/firmware/bmi220-init-data.fw` (not included here); 4-way rotation, lock & DPMS tested with `cannon-sensord` (`org.steinerd.Sensors1`) |
| MicroSD (`mmc1`) | Working | UHS-I SDR104, exFAT auto-mount |
| Thermal / AUXADC / eFUSE | Working | `thermal_zone0` (battery), `11001000.adc`, `nvmem0` |
| Audio (Speaker PA, 3.5mm HP, Earpiece, Mic) | Working | `card 0: mt6853mt6359`; bottom speaker PA `aw87519@58` (`GPIO 140`) with `Speaker Amp Gain`; Main Mic capture verified for VoNR uplink; `cannon-audio-mute` powers down DAC/PA when sink volume is 0 or muted (small-volume analog noise floor & ~3 s DroidLoom cork delay remain) |
| Cellular 5G NR Data | Working | Out-of-tree `cannon-ccci.ko` + `cannon-dpmaif.ko` (read-only NV + tmpfs COW, dual PDN `ccmni0`/`ccmni1`, kernel `XFRM/IPsec`); tested on China Telecom 5G; LTE-only attach not working yet |
| VoNR / IMS Voice & SMS | Working (userspace) | `cannon_imsd` + `cannon-dmail-bridge` (`org.dmail`) + GTK4 phone/SMS app: SIP/IPsec/AKA auth, voice calls (G.711 A-law RTP), 3GPP SMS over IMS (`RP-DATA`/`RP-ACK`, long SMS concat/split); no SMS status reports yet |
| Camera (`cam2` `OV8856` 8MP ultra-wide) | Partial | Native 2-lane `CSI0A` V4L2 via `ov8856.ko` + `cannon-fan53870.ko` + `cannon-camsv.ko` (`3264×2448` / `1640×1232` `SBGGR10`; `0x4837=0x0b` merged for 3280 in `ac1adfe`, 1640 mode quirk used in `v3` rootfs); PipeWire/DroidLoom bridge verified in GrapheneOS Camera (`1080×1440` preview/photo). `cam0`/`cam1`/`cam3` ID-probed only; `mtk-isp5` not integrated |
| Fingerprint / NFC / HW Video Decode / Deep Sleep / GPS / ALS & Compass | Not working | MT6853 VDEC depends on closed-source `vpud` and lacks mainline SCP/IOMMU/vcodec support |

> **Note on proprietary blobs & `v3` release parity**: Firmware files extracted from stock partitions (`focaltech_ts_fw_xinli3th.bin`, `bmi220-init-data.fw`, and per-device NVRAM `WIFI`/`BT_Addr`) are intentionally excluded from this repository. The `cannon-denial` `v3` clean release (`2027-01-01`) ships `ci-875f311` as `boot.img` plus the `1640×1232` `ov8856.ko` quirk, `cannon-audio-mute` (`2602819`), `cannon-sensord`, `cannon-netd`, `cannon-dmail-bridge`, `cannon_imsd.py`, `cannon-phone`, and camera integration scripts.

---

## Repository Layout

- `patches/cannon-v7.3.patch` — Unified diff (`41` files) applied on top of `mt6853-mainline/linux@a2c1f8d1` (excludes proprietary firmware blobs)
- `config/cannon.config` — Kernel config for `cannon` Linux `7.3.0` (`MODULES`, `XFRM/IPsec`, `TYPEC_TCPM`, `USB`, `MEDIA_SUPPORT`/`CAMSV`/`ISP5`/`OV8856`, `IKCONFIG_PROC`, etc.)
- `modules/` — Out-of-tree experimental kernel modules:
  - `cannon-md-probe.c` / `cannon-md-loader.c` — Early read-only probe & loader helpers for MD1
  - `cannon-ccci.c` — MT6853 CCCI HS1/HS2 + CMUX/FS/RPC/CTL runtime transport
  - `cannon-dpmaif.c` (+ headers) — MT6853/MT6297 DPMAIF raw-IP `ccmni` multi-PDN data plane
  - `cannon-fan53870.c` — Safe I2C camera PMIC / `vcamio` / 24 MHz MCLK helper
  - `camsv/` (`mtk-camsv.c`, tables) — Out-of-tree `cannon-camsv.ko` driver for `OV8856` CSI0A capture
- `initramfs/` — Minimal `switch_root` init script (`rt-init-persist`) and freestanding aarch64 C helpers (`wdping.c`, `lm36273on.c`, `rxfile.c`)
- `tools/` — Reproducible `make_initramfs.py`, `wrap_dtb.py`, and standalone `pack_boot_image.py` (no proprietary stock `boot.img` required)
- `userspace/` — Optional clean rootfs helpers:
  - `boot.sh` — Persistent rootfs boot script (binds FTS touch by SPI address `*11018000.spi*`, autoloads BMI220 IMU)
  - `cannon-audio-mute` — Daemon that powers down MT6359 outputs & AW87519 PA while default sink volume is 0 or muted
  - `cannon-spk-test.sh` — Speaker PA (`aw87359`/`aw87519`) register test helper
  - `cannon-usb-gadget.sh` — USB composite gadget helper (`serial` default / RNDIS+ACM)
  - `cannon-wifi-init.sh` — Per-boot read-only NV extraction & Wi-Fi/hotspot initialization
  - `minilogind.py` — Minimal `org.freedesktop.login1` (including `ListInhibitors`), `timedate1`, `locale1`, and `systemd1` (for `droidloom.service`) D-Bus shims for non-systemd PID 1
  - `tools.sh` — Interactive CLI for SSH, dual-band Wi-Fi hotspot, and optional `dnsmasq` adblock
- `.github/workflows/build.yml` — Automated GitHub Actions workflow producing `Image`, `cannon-rt.dtb`, `initramfs-persist.cpio.gz`, `cannon-boot.img`, kernel & out-of-tree `.ko` modules, and `SHA256SUMS.txt`

---

## Building via GitHub Actions

Every push to `main` (or manual **Run workflow**) builds `cannon-boot.img` and kernel/out-of-tree `.ko` modules using `LLVM=19` on `ubuntu-latest` and uploads them as an Actions artifact (`cannon-linux-7.3-boot`).

To publish a pre-release, trigger **Build cannon Linux 7.3 boot image** manually with `create_release: true` and a `release_tag` (e.g. `v0.3-cannon`).

---

## License

Kernel patches, modules, and build helpers are distributed under the **GNU General Public License v2.0** (`GPL-2.0-only`). See [LICENSE](LICENSE).
