#!/usr/bin/env python3
"""
Puts the browser installer together: installer/index.html, the public
firmware and the ESP Web Tools library, ready to be served over https.

    BRIDGE_VERSION=1.0.0 pio run -e public
    BRIDGE_VERSION=1.0.0 python3 scripts/make_installer.py <output dir>

.github/workflows/installer.yml does this for the published page.
"""
import base64
import hashlib
import io
import json
import os
import re
import shutil
import sys
import tarfile
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, ".pio", "build", "public")

# Served from our own page, not a CDN, and pinned by hash: this code sees the
# WiFi password.
TOOLS_URL = "https://registry.npmjs.org/esp-web-tools/-/esp-web-tools-10.5.2.tgz"
TOOLS_SHA512 = "i5qsHv1bnrb/9gmKEN7qIaDTMOMy6OctrgFVXStrU2s79erY2Z7IKydveNk0eDhQTarfwyR4eXspOUIF6kYawg=="

# Flash offsets of the ESP32 Arduino core's default partition table. The
# settings (NVS, at 0x9000) lie between two parts and are left alone.
PARTS = [("bootloader.bin", 0x1000), ("partitions.bin", 0x8000), ("boot_app0.bin", 0xE000), ("firmware.bin", 0x10000)]


def boot_app0():
    core = os.environ.get("PLATFORMIO_CORE_DIR") or os.path.expanduser("~/.platformio")
    return os.path.join(core, "packages", "framework-arduinoespressif32", "tools", "partitions", "boot_app0.bin")


def check_no_secrets(firmware):
    """Refuses a binary that contains this checkout's own WiFi credentials."""
    path = os.path.join(ROOT, "include", "secrets.h")
    if not os.path.isfile(path):
        return
    with open(path, encoding="utf-8") as f:
        values = re.findall(r'char\s*\*\s*(?:ssid|password)\s*=\s*"([^"]*)"', f.read())
    for value in values:
        if value and value.encode() in firmware:
            sys.exit("firmware.bin contains a WiFi credential from include/secrets.h - not packaging it")


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = sys.argv[1]
    version = os.environ.get("BRIDGE_VERSION") or "dev"
    os.makedirs(out, exist_ok=True)

    with open(os.path.join(BUILD, "firmware.bin"), "rb") as f:
        firmware = f.read()
    # Equal versions would make the installer offer "update" forever, or never.
    if version.encode() + b"\0" not in firmware:
        sys.exit("firmware.bin was not built with BRIDGE_VERSION=%s" % version)
    check_no_secrets(firmware)

    for name, _ in PARTS:
        src = boot_app0() if name == "boot_app0.bin" else os.path.join(BUILD, name)
        shutil.copy(src, os.path.join(out, name))
    # Needed to decode a core dump of this version (bridge-diagnostics skill).
    shutil.copy(os.path.join(BUILD, "firmware.elf"), os.path.join(out, "firmware.elf"))
    shutil.copy(os.path.join(ROOT, "installer", "index.html"), out)

    # "name" must equal ImprovSerial::Session::kFirmwareName().
    manifest = {
        "name": "BMS Bridge",
        "version": version,
        # Ask before erasing (default: no) instead of always doing it: a board
        # that already runs in its system must keep its limits.
        "new_install_prompt_erase": True,
        "new_install_improv_wait_time": 20,
        "builds": [{"chipFamily": "ESP32", "parts": [{"path": n, "offset": o} for n, o in PARTS]}],
    }
    with open(os.path.join(out, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=2)

    data = urllib.request.urlopen(TOOLS_URL, timeout=60).read()
    if base64.b64encode(hashlib.sha512(data).digest()).decode() != TOOLS_SHA512:
        sys.exit("esp-web-tools download doesn't match its pinned hash")
    tools = os.path.join(out, "esp-web-tools")
    os.makedirs(tools, exist_ok=True)
    with tarfile.open(fileobj=io.BytesIO(data)) as tar:
        for m in tar.getmembers():
            name = os.path.basename(m.name)
            if m.isfile() and (m.name == "package/dist/web/" + name or m.name == "package/LICENSE"):
                with open(os.path.join(tools, name), "wb") as f:
                    f.write(tar.extractfile(m).read())
    print("Installer %s written to %s" % (version, out))


if __name__ == "__main__":
    main()
