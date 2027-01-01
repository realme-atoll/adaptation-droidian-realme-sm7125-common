#!/usr/bin/env python3
"""Cap manual AMOLED brightness to normal max while letting auto-brightness reach HBM."""

import os
import signal
import subprocess
import sys
import time

CAP_NODE = "/sys/kernel/oppo_display/max_brightness"
BACKLIGHT = "/sys/class/backlight/panel0-backlight/brightness"
MAX_BACKLIGHT = "/sys/class/backlight/panel0-backlight/max_brightness"
SCHEMA = "org.gnome.settings-daemon.plugins.power"
KEY = "ambient-enabled"


def read_int(path):
    with open(path, encoding="ascii") as fh:
        return int(fh.read().strip())


def auto_enabled():
    out = subprocess.check_output(
        ["gsettings", "get", SCHEMA, KEY],
        text=True,
        stderr=subprocess.DEVNULL,
        timeout=5,
    ).strip()
    if out == "true":
        return True
    if out == "false":
        return False
    raise ValueError(f"unexpected gsettings value for {SCHEMA} {KEY}: {out!r}")


def sync_cap(previous, manual_cap):
    target = 0 if auto_enabled() else manual_cap
    if previous == manual_cap and target == 0:
        # Wait briefly for any brightness fade above manual_cap to settle so
        # toggling auto-brightness on indoors does not flash HBM.
        deadline = time.monotonic() + 1.5
        while time.monotonic() < deadline:
            if read_int(BACKLIGHT) <= manual_cap:
                break
            time.sleep(0.02)
        if not auto_enabled():
            return previous
    if target != previous:
        with open(CAP_NODE, "w", encoding="ascii") as node:
            node.write(f"{target}\n")
        print(f"AMOLED brightness cap: {target}", flush=True)
    return target


def main():
    if not os.path.exists(CAP_NODE) or not os.path.exists(MAX_BACKLIGHT):
        return 0
    hw_max = read_int(MAX_BACKLIGHT)
    manual_cap = read_int(CAP_NODE)
    if manual_cap <= 0 or manual_cap >= hw_max:
        # LCD panel or kernel without a separate normal/HBM range.
        return 0
    try:
        previous = sync_cap(None, manual_cap)
    except (subprocess.CalledProcessError, FileNotFoundError):
        # Schema or gsettings unavailable in this session; do not crash-loop.
        return 0

    with subprocess.Popen(
        ["gsettings", "monitor", SCHEMA, KEY],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
    ) as monitor:
        try:
            for line in monitor.stdout:
                if line.strip():
                    previous = sync_cap(previous, manual_cap)
        finally:
            monitor.terminate()
            try:
                monitor.wait(timeout=2)
            except subprocess.TimeoutExpired:
                monitor.kill()
    return 1


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    try:
        rc = main()
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(f"sm7125-brightness-cap: {exc}")
    if rc:
        sys.exit("sm7125-brightness-cap: gsettings monitor disconnected")
