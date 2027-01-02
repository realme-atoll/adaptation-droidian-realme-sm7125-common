#!/usr/bin/env python3
"""Resolve the latest Droidian official phosh rootfs zip for a given Halium API level."""

from __future__ import annotations

import json
import os
import re
import sys
import urllib.request

RELEASES_URL = "https://api.github.com/repos/droidian-images/droidian/releases?per_page=30"


def main() -> int:
    api_level = sys.argv[1] if len(sys.argv) > 1 else "30"
    allow_pre = (sys.argv[2] == "1") if len(sys.argv) > 2 else False
    pattern = re.compile(rf"^droidian-OFFICIAL-phosh-phone-rootfs-api{re.escape(api_level)}-arm64-.*\.zip$")

    headers = {
        "Accept": "application/vnd.github+json",
        "User-Agent": "sm7125-droidian-builder",
    }
    token = os.environ.get("GITHUB_TOKEN", "").strip()
    if token:
        headers["Authorization"] = f"Bearer {token}"

    req = urllib.request.Request(RELEASES_URL, headers=headers)
    with urllib.request.urlopen(req, timeout=20) as resp:
        releases = json.load(resp)

    for rel in releases:
        if rel.get("draft"):
            continue
        if rel.get("prerelease") and not allow_pre:
            continue
        for asset in rel.get("assets", []):
            name = str(asset.get("name") or "")
            dl_url = str(asset.get("browser_download_url") or "")
            if pattern.match(name) and dl_url:
                tag = str(rel.get("tag_name") or "").removeprefix("droidian/") or name
                print(f"{tag}|{dl_url}")
                return 0
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
