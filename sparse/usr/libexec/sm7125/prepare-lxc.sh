#!/bin/sh
# Prepare SM7125 firmware search path, ION/KGSL permissions, and merged ueventd.rc
# before Android LXC starts. Android 11 ueventd opens /vendor/ueventd.rc with
# O_NOFOLLOW (failing ELOOP on the symlink to /vendor/etc/ueventd.rc), which
# breaks vendor.qti.media.c2@1.0-service loading venus.mdt/cdsp.mdt on boot.

if [ -d /android/vendor/firmware_mnt/image ] && [ -w /sys/module/firmware_class/parameters/path ]; then
    printf '%s' "/android/vendor/firmware_mnt/image" > /sys/module/firmware_class/parameters/path 2>/dev/null || true
fi

chmod 0666 /dev/ion /dev/kgsl-3d0 2>/dev/null || true

SYS_UEV=""
VND_UEV=""
for p in /android/system/etc/ueventd.rc /var/lib/lxc/android/rootfs/system/etc/ueventd.rc; do
    [ -r "$p" ] && { SYS_UEV="$p"; break; }
done
for p in /android/vendor/etc/ueventd.rc /var/lib/lxc/android/rootfs/vendor/etc/ueventd.rc; do
    [ -r "$p" ] && { VND_UEV="$p"; break; }
done

if [ -n "$SYS_UEV" ] && [ -n "$VND_UEV" ]; then
    if { cat "$SYS_UEV"; echo; cat "$VND_UEV"; } > /run/sm7125-ueventd.rc.tmp 2>/dev/null; then
        chmod 0644 /run/sm7125-ueventd.rc.tmp 2>/dev/null || true
        mv -f /run/sm7125-ueventd.rc.tmp /run/sm7125-ueventd.rc
    else
        rm -f /run/sm7125-ueventd.rc.tmp 2>/dev/null || true
    fi
fi

LXC_CFG="/var/lib/lxc/android/config"
ENTRY="lxc.mount.entry = /run/sm7125-ueventd.rc system/etc/ueventd.rc none ro,bind,optional 0 0"
if [ -f "$LXC_CFG" ] && [ -s /run/sm7125-ueventd.rc ] && ! grep -qF "/run/sm7125-ueventd.rc" "$LXC_CFG" 2>/dev/null; then
    LXC_TMP="${LXC_CFG}.sm7125.tmp"
    if { cat "$LXC_CFG"; printf '\n# SM7125: expose merged system+vendor ueventd.rc (avoids O_NOFOLLOW ELOOP)\n%s\n' "$ENTRY"; } > "$LXC_TMP" 2>/dev/null; then
        chmod 0644 "$LXC_TMP" 2>/dev/null || true
        mv -f "$LXC_TMP" "$LXC_CFG" 2>/dev/null || rm -f "$LXC_TMP" 2>/dev/null || true
    else
        rm -f "$LXC_TMP" 2>/dev/null || true
    fi
fi
exit 0
