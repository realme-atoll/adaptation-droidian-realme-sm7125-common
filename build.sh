#!/usr/bin/env bash
# Standalone Droidian 101 (Halium 11.0 / API 30) builder for Realme SM7125 (RMX2061, RMX2170, RMX3081).
# Follows the official Droidian / Halium 11.0 deviceinfo build flow with zero external script dependencies.
#
# Usage (from the Halium 11.0 source root):
#   ./adaptation-droidian-realme-sm7125/build.sh [-d <codename>] [--variant <user|userdebug|eng>]
#       [--hal-only | --boot-only | --rootfs-only | --udfps-only | --deb-only | --package-only]

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TREE_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
TARGET_CODENAME="RMX2170"
export BUILD_VARIANT="${BUILD_VARIANT:-userdebug}"
MODE="all"

usage() {
    echo "Usage: $0 [-d <codename>] [--variant <user|userdebug|eng>] [--hal-only | --boot-only | --rootfs-only | --udfps-only | --deb-only | --package-only]" >&2
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        -d|--device)
            [[ $# -ge 2 ]] || usage
            TARGET_CODENAME="$2"
            shift 2
            ;;
        --variant)
            [[ $# -ge 2 ]] || usage
            export BUILD_VARIANT="$2"
            shift 2
            ;;
        --hal-only) MODE="hal"; shift ;;
        --boot-only) MODE="boot"; shift ;;
        --rootfs-only) MODE="rootfs"; shift ;;
        --udfps-only) MODE="udfps"; shift ;;
        --deb-only) MODE="deb"; shift ;;
        --package-only) MODE="package"; shift ;;
        all|--all) MODE="all"; shift ;;
        *) usage ;;
    esac
done

case "$BUILD_VARIANT" in
    user|userdebug|eng) ;;
    *)
        echo "ERROR: Invalid build variant '$BUILD_VARIANT' (expected user, userdebug, or eng)." >&2
        exit 1
        ;;
esac

DEVICEINFO="$SCRIPT_DIR/deviceinfo-${TARGET_CODENAME}"
if [[ ! -f "$DEVICEINFO" ]]; then
    echo "ERROR: $DEVICEINFO not found." >&2
    exit 1
fi

OUT_STAGE="$TREE_ROOT/out/droidian-${TARGET_CODENAME}"
CACHE_DIR="$TREE_ROOT/.droidian-cache"

# shellcheck disable=SC1090
source "$DEVICEINFO"

DROIDIAN_RELEASE="${deviceinfo_droidian_release:-101}"
DROIDIAN_ROOTFS_URL="${deviceinfo_rootfs_url:-}"

mkdir -p "$OUT_STAGE" "$CACHE_DIR"
cd "$TREE_ROOT"

# shellcheck source=scripts/helpers.sh
source "$SCRIPT_DIR/scripts/helpers.sh"

build_hal() {
    local hal_marker="$TREE_ROOT/out/.hal_done_droidian_${deviceinfo_codename}"
    rm -f "$hal_marker"
    apply_patches
    set +u
    # shellcheck disable=SC1091
    source build/envsetup.sh
    lunch "halium_${deviceinfo_codename}-${BUILD_VARIANT}"
    export ALLOW_MISSING_DEPENDENCIES=true
    export LC_ALL="C.UTF-8"
    if [[ -f "$SCRIPT_DIR/bootanimation/bootanimation.zip" ]]; then
        # Skip vendor/lineage bootanimation.tar extraction (toybox 0.8.3 tar segfaults on glibc 2.35)
        export TARGET_BOOTANIMATION="$SCRIPT_DIR/bootanimation/bootanimation.zip"
    fi
    m -j"$(nproc)" bootimage dtboimage systemimage vendorimage odmimage
    set -u
    mkdir -p "$TREE_ROOT/out"
    printf 'os_type=droidian\ndevice=%s\nvariant=%s\n' "$deviceinfo_codename" "$BUILD_VARIANT" > "$hal_marker"
}

build_boot() {
    local prod_out="$TREE_ROOT/out/target/product/${deviceinfo_codename}"
    local initrd_name="halium-boot-ramdisk.img"
    [[ "$deviceinfo_prebuilt_boot_ramdisk_source" == *"dynparts-lvm"* ]] && initrd_name="halium-boot-ramdisk-lvm.img"
    local initrd="$CACHE_DIR/$initrd_name"
    local ramdisk_for_boot="$initrd"
    local ramdisk_overlay="$SCRIPT_DIR/ramdisk-overlay"
    local kernel_img="$prod_out/obj/KERNEL_OBJ/arch/arm64/boot/${deviceinfo_kernel_image_name:-Image.gz}"
    local dtb_img="$prod_out/dtb.img"
    local mkbootimg_bin="$TREE_ROOT/out/host/linux-x86/bin/mkbootimg"

    for tool in curl cpio gzip stat; do
        command -v "$tool" >/dev/null 2>&1 || { echo "ERROR: Missing required host tool '$tool'." >&2; exit 1; }
    done

    [[ -f "$kernel_img" ]] || kernel_img="$prod_out/kernel"
    [[ -f "$kernel_img" ]] || { echo "ERROR: $kernel_img not found; run with --hal-only first." >&2; exit 1; }
    [[ -f "$dtb_img" ]] || { echo "ERROR: $dtb_img not found; run with --hal-only first." >&2; exit 1; }
    if [[ ! -x "$mkbootimg_bin" ]]; then
        mkbootimg_bin="$(command -v mkbootimg || true)"
        [[ -n "$mkbootimg_bin" ]] || { echo "ERROR: Missing 'mkbootimg'." >&2; exit 1; }
    fi

    download_cached "$deviceinfo_prebuilt_boot_ramdisk_source" "$initrd" "Halium dynparts initrd"

    if [[ -d "$ramdisk_overlay" ]]; then
        echo ">>> Appending ramdisk-overlay to initrd (official cpio append)"
        ramdisk_for_boot="$OUT_STAGE/halium-boot-ramdisk-merged.img"
        cp -f "$initrd" "$ramdisk_for_boot"
        (cd "$ramdisk_overlay" && find . | cpio -o -H newc | gzip -9 >> "$ramdisk_for_boot")
    fi

    local os_ver="${deviceinfo_bootimg_os_version:-11}"
    [[ "$os_ver" =~ ^[0-9]+$ ]] && os_ver="${os_ver}.0.0"

    local cmdline
    cmdline="$(printf '%s' "$deviceinfo_kernel_cmdline" | tr ' ' '\n' | grep -v '^systempart=' | paste -sd ' ' -)"

    echo ">>> Packing Droidian boot.img (without systempart=)"
    "$mkbootimg_bin" \
        --kernel "$kernel_img" \
        --ramdisk "$ramdisk_for_boot" \
        --dtb "$dtb_img" \
        --header_version "$deviceinfo_bootimg_header_version" \
        --pagesize "$deviceinfo_flash_pagesize" \
        --base "$deviceinfo_flash_offset_base" \
        --kernel_offset "$deviceinfo_flash_offset_kernel" \
        --ramdisk_offset "$deviceinfo_flash_offset_ramdisk" \
        --tags_offset "$deviceinfo_flash_offset_tags" \
        --dtb_offset "$deviceinfo_flash_offset_dtb" \
        --os_version "$os_ver" \
        --os_patch_level "$deviceinfo_bootimg_os_patch_level" \
        --board "$deviceinfo_bootimg_board" \
        --cmdline "$cmdline" \
        -o "$OUT_STAGE/boot.img"

    local size
    size="$(stat -c%s "$OUT_STAGE/boot.img")"
    if (( size > deviceinfo_bootimg_partition_size )); then
        echo "ERROR: boot.img ($size) exceeds partition size ($deviceinfo_bootimg_partition_size)" >&2
        exit 1
    fi
}

fetch_rootfs() {
    local zip_name dest api_level
    command -v curl >/dev/null 2>&1 || { echo "ERROR: Missing 'curl'." >&2; exit 1; }
    api_level="${deviceinfo_droidian_api_level:-30}"
    resolve_latest_droidian_rootfs
    zip_name="$(basename "$DROIDIAN_ROOTFS_URL")"
    dest="$CACHE_DIR/$zip_name"
    download_cached "$DROIDIAN_ROOTFS_URL" "$dest" "Droidian ${DROIDIAN_RELEASE} rootfs"
    find "$CACHE_DIR" "$OUT_STAGE" -maxdepth 1 -type f -name "droidian-OFFICIAL-phosh-phone-rootfs-api${api_level}-arm64-*.zip" ! -name "$zip_name" -delete 2>/dev/null || true
    cp -f "$dest" "$OUT_STAGE/$zip_name"
    echo ">>> Official Droidian rootfs zip staged for embedding in the recovery package: $OUT_STAGE/$zip_name"
}

build_deb() {
    command -v dpkg-buildpackage >/dev/null 2>&1 || {
        echo "ERROR: Missing 'dpkg-buildpackage' (install dpkg-dev and debhelper)." >&2
        exit 1
    }
    local work_tmp deb_out
    work_tmp="$(mktemp -d "${OUT_STAGE}/.deb-build.XXXXXX")"
    cp -a "$SCRIPT_DIR" "$work_tmp/pkg"
    rm -rf "$work_tmp/pkg/.git"
    find "$work_tmp/pkg" -depth \( -name '__pycache__' -o -name '*.py[cod]' \) -exec rm -rf {} +
    echo ">>> Building Droidian adaptation .deb packages (adaptation-droidian-realme-sm7125 + RMX2061 + RMX2170 + RMX3081)"
    (cd "$work_tmp/pkg" && dpkg-buildpackage -b -us -uc -aarm64)
    for deb_out in "$work_tmp"/*.deb; do
        [[ -f "$deb_out" ]] || continue
        cp -f "$deb_out" "$OUT_STAGE/"
        echo ">>> Built Debian package: $OUT_STAGE/$(basename "$deb_out")"
    done
    rm -rf "$work_tmp"
}

package_zips() {
    local prod_out="$TREE_ROOT/out/target/product/${deviceinfo_codename}"
    local stage="$OUT_STAGE/.pkg_stage"
    local stamp rel hal_ver api_level os_name rootfs_zip fb_zip rec_zip staged_rootfs parsed_rel
    stamp="$(date +%Y%m%d)"
    hal_ver="${deviceinfo_halium_version:-11}"
    api_level="${deviceinfo_droidian_api_level:-30}"
    staged_rootfs="$(ls -1t "$OUT_STAGE"/droidian-OFFICIAL-phosh-phone-rootfs-api"${api_level}"-arm64-*.zip 2>/dev/null | head -n1 || true)"
    if [[ -z "$staged_rootfs" ]]; then
        fetch_rootfs
        staged_rootfs="$(ls -1t "$OUT_STAGE"/droidian-OFFICIAL-phosh-phone-rootfs-api"${api_level}"-arm64-*.zip 2>/dev/null | head -n1 || true)"
    fi
    [[ -n "$staged_rootfs" && -s "$staged_rootfs" ]] || { echo "ERROR: Official Droidian API${api_level} rootfs ZIP was not staged." >&2; exit 1; }
    rootfs_zip="$(basename "$staged_rootfs")"
    parsed_rel="${rootfs_zip#"droidian-OFFICIAL-phosh-phone-rootfs-api${api_level}-arm64-"}"
    parsed_rel="${parsed_rel%%_*}"
    parsed_rel="${parsed_rel%.zip}"
    rel="${parsed_rel:-$DROIDIAN_RELEASE}"
    os_name="Droidian ${rel} (Halium ${hal_ver}.0)"
    fb_zip="$OUT_STAGE/Droidian-${rel}-Halium${hal_ver}-${deviceinfo_codename}-${stamp}-fastboot.zip"
    rec_zip="$OUT_STAGE/Droidian-${rel}-Halium${hal_ver}-${deviceinfo_codename}-${stamp}-recovery.zip"

    for tool in zip sha256sum python3; do
        command -v "$tool" >/dev/null 2>&1 || { echo "ERROR: Missing '$tool'." >&2; exit 1; }
    done

    rm -rf "$stage"
    PKG_STAGE="$stage"
    trap cleanup_stage EXIT
    mkdir -p "$stage/META-INF/com/google/android" "$stage/images"

    local boot_src="$OUT_STAGE/boot.img"
    [[ -f "$boot_src" ]] || { echo "ERROR: $boot_src not found; run --boot-only first." >&2; exit 1; }
    cp -f "$boot_src" "$stage/images/boot.img"

    for img in system.img vendor.img odm.img dtbo.img; do
        if [[ -f "$OUT_STAGE/$img" ]]; then
            cp -f "$OUT_STAGE/$img" "$stage/images/$img"
        elif [[ -f "$prod_out/$img" ]]; then
            cp -f "$prod_out/$img" "$stage/images/$img"
        fi
    done
    [[ -f "$stage/images/system.img" ]] || { echo "ERROR: system.img not found; run --hal-only first." >&2; exit 1; }

    # Put the official first-boot rootfs payload into this recovery ZIP.
    # Keep the original official ZIP cached separately, but do not make users
    # sideload a second archive after formatting Data.
    command -v unzip >/dev/null 2>&1 || { echo "ERROR: Missing 'unzip'." >&2; exit 1; }
    mkdir -p "$stage/data"
    echo ">>> Embedding official Droidian rootfs payload: $rootfs_zip"
    unzip -p "$staged_rootfs" data/rootfs.img > "$stage/data/rootfs.img" || {
        echo "ERROR: Could not extract data/rootfs.img from $rootfs_zip." >&2
        exit 1
    }
    [[ -s "$stage/data/rootfs.img" ]] || { echo "ERROR: Official rootfs payload is empty." >&2; exit 1; }

    export PATH="$PATH:/usr/sbin:/sbin"
    local mkfs_bin
    mkfs_bin="$(command -v mkfs.ext4 || command -v mke2fs || true)"
    if [[ -n "$mkfs_bin" ]]; then
        truncate -s 16M "$stage/images/dummy-ext4.img"
        "$mkfs_bin" -F -q -t ext4 -b 4096 -L dummy "$stage/images/dummy-ext4.img"
    fi

    python3 "$SCRIPT_DIR/scripts/render_installer.py" \
        "$SCRIPT_DIR/templates" "$stage" "$os_name" "$deviceinfo_codename" "$hal_ver" "$api_level" "$rootfs_zip"

    rm -f "$OUT_STAGE"/Droidian-*-"${deviceinfo_codename}"-*-recovery.zip \
          "$OUT_STAGE"/Droidian-*-"${deviceinfo_codename}"-*-fastboot.zip
    cp -f "$stage/FLASH_INSTRUCTIONS_REC.txt" "$stage/FLASH_INSTRUCTIONS.txt"
    (cd "$stage" && sha256sum data/rootfs.img images/* > SHA256SUMS && zip -r -3 "$rec_zip" META-INF data images FLASH_INSTRUCTIONS.txt SHA256SUMS)
    rm -f "$stage/data/rootfs.img"
    cp -f "$stage/FLASH_INSTRUCTIONS_FB.txt" "$stage/images/FLASH_INSTRUCTIONS.txt"
    (cd "$stage/images" && sha256sum *.img > SHA256SUMS && zip -r -3 "$fb_zip" *.img FLASH_INSTRUCTIONS.txt SHA256SUMS)
    cleanup_stage
    trap - EXIT
    echo ">>> Single-flash recovery zip (adaptation + Droidian rootfs): $rec_zip"
    echo ">>> Fastboot zip: $fb_zip"
}

case "$MODE" in
    hal) build_hal ;;
    boot) build_boot ;;
    rootfs) fetch_rootfs ;;
    udfps) build_udfps ;;
    deb) build_deb ;;
    package) package_zips ;;
    all)
        build_hal
        build_boot
        fetch_rootfs
        package_zips
        ;;
esac

echo ">>> Output artifacts in: $OUT_STAGE"
ls -lh "$OUT_STAGE"
