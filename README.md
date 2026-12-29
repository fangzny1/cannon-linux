# cannon-linux

Mainline Linux `7.3.0` kernel patches, config, initramfs helpers, and GitHub Actions build pipeline for the **Xiaomi Redmi Note 9 5G (`cannon`, M2007J22C / MT6853T)**.

> **Disclaimer**: Experimental hobbyist/community port. **Flash at your own risk.** Never flash `preloader`, `lk`, `lk2`, `dtbo`, `vbmeta`, or `super` from untrusted sources, and always keep a backup of your stock `boot.img` / `recovery.img`.

---

## Upstream Credits

This repository is a small patchset (`30` files) on top of existing community work — not an original mainline port from scratch:

- **MT6853 mainline kernel base**: [`mt6853-mainline/linux`](https://github.com/mt6853-mainline/linux) at commit `a2c1f8d119fda19741930d655a9db241f61ffc9f` (Linux `7.3.0`, originally targeting OPPO `PECM30` / MT6853)
- **Xiaomi `cannon` device/panel/touch references**: [`xiaomi-mt6853-devs`](https://github.com/xiaomi-mt6853-devs) (`android_kernel_xiaomi_cannon`, `android_device_xiaomi_cannon`)
- **Wayland shell & Android runtime**: [`denialwm/denial`](https://github.com/denialwm/denial) and [`denialwm/droidloom`](https://github.com/denialwm/droidloom)

---

## Hardware Status (`persist27` / `#77` baseline)

| Component | Status | Notes |
| --- | --- | --- |
| Boot / UFS / Persistent rootfs | Working | `switch_root` from initramfs onto `userdata` ext4 |
| Display (`j22_43_03_0c,vdo`, 1080×2340@60Hz) | Working | Native MIPI-DSI video mode |
| GPU (Panfrost / Mali-G57) | Working | `DRIVER_SYNCOBJ_TIMELINE` enabled for Droidloom |
| Backlight (`LM36273`) & DPMS | Working | Linked to DRM panel blank/unblank |
| Touchscreen (`FT8720M` over SPI) | Working | Firmware loaded from `/lib/firmware/focaltech_ts_fw_xinli3th.bin` (not included here); sleeps (`0xA5=0x03`) with IRQ disabled on blank and resets to recalibrate baseline on wake |
| Memory & ZRAM | Working | `~5.42 GiB` visible (unused `zmc-default` removed) + `zstd` ZRAM |
| Wi-Fi & Hotspot (`gen4m` + `iwd` / `hostapd`) | Working | Concurrent STA+AP supported; `BBR` + `fq` + `TCPMSS` enabled |
| Bluetooth | Working | Powered via `mtk-consys` |
| Battery / Charger / Torch / Keys / Haptics | Working | `mt6360_charger` with BC1.2 (`USBCHGEN`) disabled to keep USB gadget stable |
| MicroSD (`mmc1`) | Working | Tested with 128 GB exFAT card |
| Thermal / AUXADC / eFUSE | Working | `thermal_zone0` (battery), `auxadc`, `nvmem0` |
| Audio (3.5mm Headphone & Earpiece) | Partial | `card 0: mt6853mt6359` works; bottom speaker PA (`aw87359`/`aw87519`) still silent |
| Speaker PA / Camera / Fingerprint / NFC / Cellular | Not working | Not yet adapted |

---

## Repository Layout

- `patches/cannon-v7.3.patch` — Unified diff applied on top of `mt6853-mainline/linux@a2c1f8d1` (excludes proprietary touchscreen firmware blobs)
- `config/cannon.config` — Kernel config for `cannon` Linux `7.3.0`
- `initramfs/` — Minimal `switch_root` init script (`rt-init-persist`) and freestanding aarch64 C helpers (`wdping.c`, `lm36273on.c`, `rxfile.c`)
- `tools/` — Reproducible `make_initramfs.py`, `wrap_dtb.py`, and standalone `pack_boot_image.py` (no proprietary stock `boot.img` required)
- `userspace/` — Optional clean rootfs helpers:
  - `minilogind.py` — Minimal `org.freedesktop.login1` (including `ListInhibitors`), `timedate1`, `locale1`, and `systemd1` (for `droidloom.service`) D-Bus shims for non-systemd PID 1
  - `boot.sh` — Persistent rootfs boot script
  - `tools.sh` — Interactive CLI for SSH, dual-band Wi-Fi hotspot, and optional `dnsmasq` adblock
- `.github/workflows/build.yml` — Automated GitHub Actions workflow producing `Image`, `cannon-rt.dtb`, `initramfs-persist.cpio.gz`, `cannon-boot.img`, and `SHA256SUMS.txt`

---

## Building via GitHub Actions

Every push to `main` (or manual **Run workflow**) builds `cannon-boot.img` using `LLVM=19` on `ubuntu-latest` and uploads it as an Actions artifact (`cannon-linux-7.3-boot`).

To publish a pre-release, trigger **Build cannon Linux 7.3 boot image** manually with `create_release: true` and a `release_tag` (e.g. `v0.2-persist27`).

---

## License

Kernel patches and build helpers are distributed under the **GNU General Public License v2.0** (`GPL-2.0-only`). See [LICENSE](LICENSE).
