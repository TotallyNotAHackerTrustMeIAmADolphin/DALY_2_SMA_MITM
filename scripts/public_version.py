"""
PlatformIO pre-build script for [env:public]: takes the version the installer
shows from the BRIDGE_VERSION environment variable, so firmware and
manifest (scripts/make_installer.py) always carry the same one.
"""
Import("env")

import os

env.Append(CPPDEFINES=[("BRIDGE_VERSION", env.StringifyMacro(os.environ.get("BRIDGE_VERSION") or "dev"))])
