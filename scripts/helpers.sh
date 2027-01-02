# Shared shell helpers for adaptation-droidian-realme-sm7125/build.sh.
# Sourced by build.sh after SCRIPT_DIR, TREE_ROOT, OUT_STAGE, CACHE_DIR,
# and deviceinfo-<CODENAME> are loaded.

PKG_STAGE=""

cleanup_stage() {
    if [[ -n "$PKG_STAGE" && -d "$PKG_STAGE" ]]; then
        rm -rf "$PKG_STAGE"
        PKG_STAGE=""
    fi
}

download_cached() {
    local url="$1" dest="$2" label="$3"
    local tmp="${dest}.part"
    if [[ -s "$dest" ]]; then
        if [[ "${DROIDIAN_OFFLINE:-0}" == "1" ]]; then
            echo ">>> Using cached ${label} (DROIDIAN_OFFLINE=1): $dest"
            return 0
        fi
        echo ">>> Checking for newer ${label}..."
        rm -f "$tmp"
        if curl -fL -z "$dest" -o "$tmp" "$url"; then
            if [[ -s "$tmp" ]]; then
                mv -f "$tmp" "$dest"
                echo ">>> Updated ${label}: $dest"
            else
                rm -f "$tmp"
                echo ">>> Cached ${label} is already up to date: $dest"
            fi
        else
            rm -f "$tmp"
            echo "WARNING: Failed to check/refresh ${label}; keeping cached $dest" >&2
        fi
        return 0
    fi
    echo ">>> Downloading ${label}: $url"
    rm -f "$tmp"
    curl -fL -o "$tmp" "$url"
    mv -f "$tmp" "$dest"
}

apply_patches() {
    if [[ -f "$TREE_ROOT/hybris-patches/apply-patches.sh" ]]; then
        if git -C "$TREE_ROOT/bionic" log -n 30 --format=%s 2>/dev/null | grep -qF "(hybris) Add support for get and list of properties."; then
            echo ">>> Halium hybris-patches already applied; skipping"
        else
            echo ">>> Applying Halium hybris-patches"
            bash "$TREE_ROOT/hybris-patches/apply-patches.sh" --mb
        fi
    fi
    echo ">>> Applying SM7125 Droidian patches"
    bash "$SCRIPT_DIR/patches/apply-patches.sh" "$TREE_ROOT"
}

resolve_latest_droidian_rootfs() {
    local api_level="${deviceinfo_droidian_api_level:-30}"
    if [[ -n "${DROIDIAN_ROOTFS_URL_OVERRIDE:-}" ]]; then
        DROIDIAN_ROOTFS_URL="$DROIDIAN_ROOTFS_URL_OVERRIDE"
        return 0
    fi
    if [[ "${DROIDIAN_OFFLINE:-0}" == "1" ]]; then
        return 0
    fi
    local allow_pre=0
    [[ "${DROIDIAN_CHANNEL:-stable}" == "nightly" ]] && allow_pre=1
    local resolved=""
    resolved="$(python3 "$SCRIPT_DIR/scripts/resolve_release.py" "$api_level" "$allow_pre" 2>/dev/null || true)"
    if [[ "$resolved" == *"|"* ]]; then
        local new_rel="${resolved%%|*}"
        local new_url="${resolved#*|}"
        if [[ "$new_url" != "$DROIDIAN_ROOTFS_URL" ]]; then
            echo ">>> Upgrading Droidian rootfs: ${DROIDIAN_RELEASE} -> ${new_rel}"
        else
            echo ">>> Latest Droidian rootfs (api${api_level}): ${new_rel}"
        fi
        DROIDIAN_RELEASE="$new_rel"
        DROIDIAN_ROOTFS_URL="$new_url"
    else
        echo "WARNING: Could not query latest Droidian api${api_level} release; keeping ${DROIDIAN_RELEASE}." >&2
    fi
}

build_udfps() {
    case " ${deviceinfo_overlays:-} " in
        *" udfps "*) ;;
        *)
            echo ">>> ${deviceinfo_codename} has no optical UDFPS overlay; skipping sm7125-udfpsd build."
            return 0
            ;;
    esac
    local udfps_src="$SCRIPT_DIR/device-overlays/udfps/src"
    local stamp cache_dir out_bin
    stamp="$(sha256sum "$udfps_src/sm7125-udfpsd.c" "$udfps_src/Makefile" "$udfps_src/protocols/wlr-layer-shell-unstable-v1.xml" | sha256sum | awk '{print $1}')"
    cache_dir="$CACHE_DIR/udfps-${stamp:0:12}"
    out_bin="$cache_dir/sm7125-udfpsd"

    if [[ ! -s "$out_bin" ]]; then
        echo ">>> Building sm7125-udfpsd from source (Debian Trixie arm64)..."
        mkdir -p "$cache_dir"
        if command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
            docker run --rm --platform linux/arm64 \
                -v "$udfps_src:/src:ro" \
                -v "$cache_dir:/out" \
                debian:trixie sh -euc '
                    export DEBIAN_FRONTEND=noninteractive
                    apt-get update -qq
                    apt-get install -y -qq --no-install-recommends gcc make libc6-dev pkg-config libwayland-dev wayland-protocols libcairo2-dev libsystemd-dev >/dev/null
                    cp -a /src /tmp/b && cd /tmp/b
                    make -j"$(nproc)"
                    install -m 0755 sm7125-udfpsd /out/sm7125-udfpsd
                '
        elif [[ "$(uname -m)" == "aarch64" || "$(uname -m)" == "arm64" ]]; then
            local bdir
            bdir="$(mktemp -d "${OUT_STAGE}/.udfps-build.XXXXXX")"
            cp -a "$udfps_src" "$bdir/src"
            make -C "$bdir/src" -j"$(nproc)"
            install -m 0755 "$bdir/src/sm7125-udfpsd" "$out_bin"
            rm -rf "$bdir"
        else
            echo "ERROR: Building arm64 sm7125-udfpsd on $(uname -m) requires Docker (or run --deb-only inside an arm64 Debian Trixie chroot)." >&2
            exit 1
        fi
    fi

    install -m 0755 "$out_bin" "$OUT_STAGE/sm7125-udfpsd"
    echo ">>> Built sm7125-udfpsd: $OUT_STAGE/sm7125-udfpsd"
}
