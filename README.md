# Droidian 101 (Halium 11.0 / API 30) Adaptation for Realme SM7125

Community Droidian port for Realme SM7125 (`atoll`) devices. See the [Droidian porting docs](https://docs.droidian.org/) for general porting background.

## Supported Devices

| Model | Codename | Config | DTS | Overlays |
| --- | --- | --- | --- | --- |
| Realme 6 Pro | `RMX2061` | `deviceinfo-RMX2061` | `19721` | `RMX2061` (side FP, dual pill cutout) |
| Realme 7 Pro | `RMX2170` | `deviceinfo-RMX2170` | `206B1` | `RMX2170 udfps` (optical UDFPS, hole-punch) |
| Realme 8 Pro | `RMX3081` | `deviceinfo-RMX3081` | `20711` | `RMX3081 udfps` (optical UDFPS, hole-punch) |

## Repository Layout

- `deviceinfo-<codename>` — Halium 11.0 config, offsets, `deviceinfo_overlays`, and kernel cmdline
- `debian/` — packaging for `adaptation-droidian-realme-sm7125`, `rmx2061`, `rmx2170`, and `rmx3081`
- `sparse/` — shared Droidian rootfs files (USB configfs/NCM, gbinder, ofono, udev, systemd, flashlight sysfs nodes, subsys init)
- `device-overlays/` — per-device cutout/UDFPS configs (`<codename>/`), AMOLED manual brightness cap (`amoled/`), and `sm7125-udfpsd` (`udfps/`, `RMX2170`/`RMX3081` only)
- `ramdisk-overlay/` — Halium initrd overlay
- `bootanimation/bootanimation.zip` — placeholder passed via `TARGET_BOOTANIMATION`
- `patches/` — Halium 11.0 source patches and `apply-patches.sh`
- `templates/` — recovery/fastboot installer and instruction templates
- `build.sh` — standalone builder and packager

## Building

Host prerequisites: Halium 11.0 build deps plus `repo`, `git`, `curl`, `unzip`, `cpio`, `gzip`, `e2fsprogs`, `python3`, `zip`, `sha256sum` (plus `docker` to cross-build `sm7125-udfpsd`, or Debian packaging/Wayland/Cairo/systemd dev libs for `--deb-only` on arm64 Trixie).

```bash
mkdir -p halium && cd halium
repo init -u https://github.com/Halium/android.git -b halium-11.0 --git-lfs
git clone -b halium/11.0 https://github.com/realme-atoll/<CODENAME>-manifest.git .repo/local_manifests
repo sync -c -j$(nproc) --force-sync --no-clone-bundle --no-tags
./adaptation-droidian-realme-sm7125/build.sh -d <CODENAME> --variant userdebug
```

- Flags: `[--variant <user|userdebug|eng>] [--hal-only | --boot-only | --rootfs-only | --udfps-only | --deb-only | --package-only]`
- Env vars: `DROIDIAN_OFFLINE=1` reuses cached initrd/rootfs downloads.
- `--deb-only` builds all 4 adaptation `.deb` packages.

## Flashing

The recovery ZIP bundles the official API 30 `data/rootfs.img` so clean installs and updates use the same single archive. The `-fastboot.zip` stays base-image-only. See `FLASH_INSTRUCTIONS.txt` inside the ZIP for full steps.

- **Clean flash:** back up files, format Data as `ext4` in recovery, flash `Droidian-*-recovery.zip` via ADB sideload or external SD, and reboot.
- **Update (dirty flash):** do **not** format Data, flash the same recovery ZIP, and reboot. Updates `boot`/`dtbo`/`super` while preserving `/data/rootfs.img` and userdata.
- **Repair rootfs (if needed):** `e2fsck -fy /data/rootfs.img && resize2fs -f /data/rootfs.img 8G`

## Notes

- Never pass `systempart=` on the kernel command line — it breaks Droidian's rootfs mount.
- `build.sh` packages the Halium images and official rootfs ZIP; install the `--deb-only` adaptation `.deb` packages separately (or inject them into `rootfs.img`).
- Verify `sm7125-brightness-cap` (`org.gnome.settings-daemon.plugins.power ambient-enabled`) and `phosh-notch/halium.json` (`corner-radii`) on live Droidian Trixie.
- `sm7125-udfpsd` uses `zwlr_layer_shell_v1` `LAYER_OVERLAY`; Phosh's `ext-session-lock-v1` lockscreen sits above layer-shell overlays until integrated with Phosh.
- On `halium/11.0`, `BiometricsFingerprint::setActiveGroup()` forwards `storePath` directly while the Oplus Goodix HAL expects `/data/vendor_de/0/fpdata`.
