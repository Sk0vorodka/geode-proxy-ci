#!/usr/bin/env python3
"""Builds fake .geode archives in the temp folder and checks verify-package.py
accepts the right ones and rejects the broken ones. Run from the repo root:

    python3 scripts/test-verify-package.py
"""
import json
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
VERIFY = HERE / "verify-package.py"

MOD_JSON = {
    "id": "artem.geode_proxy",
    "version": "v0.3.0",
    "geode": "6.0.0",
    "gd": {"win": "2.2091", "android": "2.2091"},
}


def fake_pe(machine=0x8664):
    data = bytearray(b"MZ" + b"\x00" * 0x3A + b"\x00" * 4)
    struct.pack_into("<I", data, 0x3C, 0x40)
    data = data.ljust(0x40, b"\x00") + b"PE\x00\x00" + struct.pack("<H", machine)
    return bytes(data)


def fake_elf(machine=0xB7, elf_class=2):
    data = bytearray(b"\x7fELF" + bytes([elf_class, 1, 1, 0]) + b"\x00" * 8)
    data += struct.pack("<H", 2)  # e_type
    data += struct.pack("<H", machine)
    return bytes(data)


def build(directory, name, binary_name, binary, mod_json=MOD_JSON, extra=None):
    path = Path(directory) / name
    with zipfile.ZipFile(path, "w") as package:
        package.writestr("mod.json", json.dumps(mod_json))
        package.writestr(binary_name, binary)
        for key, value in (extra or {}).items():
            package.writestr(key, value)
    return path


def run(path, platform):
    result = subprocess.run(
        [sys.executable, "-I", str(VERIFY), str(path), "--platform", platform],
        capture_output=True,
        text=True,
    )
    return result.returncode, (result.stdout + result.stderr).strip()


def main():
    temp = Path(tempfile.mkdtemp(prefix="geode-proxy-"))
    failures = []

    def expect(ok, label, path, platform):
        code, output = run(path, platform)
        if ok and code != 0:
            failures.append(f"{label}: expected PASS, got:\n{output}")
        if not ok and code == 0:
            failures.append(f"{label}: expected FAIL, but it passed:\n{output}")
        print(f"{'ok  ' if (code == 0) == ok else 'FAIL'} {label}")

    try:
        expect(True, "windows x64", build(temp, "win.geode", "artem.geode_proxy.dll", fake_pe()), "win")
        expect(True, "android arm64", build(temp, "a64.geode", "artem.geode_proxy.android64.so", fake_elf()), "android64")
        expect(True, "android arm32", build(temp, "a32.geode", "artem.geode_proxy.android32.so", fake_elf(0x28, 1)), "android32")

        expect(False, "wrong platform binary", build(temp, "wrong.geode", "artem.geode_proxy.android64.so", fake_elf()), "win")
        expect(False, "missing platform in mod.json", build(
            temp, "nomob.geode", "artem.geode_proxy.android32.so", fake_elf(0x28, 1),
            mod_json={**MOD_JSON, "gd": {"win": "2.2091"}}), "android32")
        expect(False, "token inside the archive", build(
            temp, "token.geode", "artem.geode_proxy.dll", fake_pe(),
            extra={"notes.txt": "CCIPAT_abcdef"}), "win")
        expect(False, "unsafe member path", build(
            temp, "unsafe.geode", "artem.geode_proxy.dll", fake_pe(),
            extra={"../escape.txt": "x"}), "win")
        expect(False, "not a PE image", build(
            temp, "notpe.geode", "artem.geode_proxy.dll", b"nope"), "win")
        expect(False, "arm32 binary in the android64 package", build(
            temp, "mixed.geode", "artem.geode_proxy.android64.so", fake_elf(0x28, 1)), "android64")
    finally:
        shutil.rmtree(temp, ignore_errors=True)

    if failures:
        print("\n".join(failures), file=sys.stderr)
        return 1
    print("verify-package.py behaves as expected")
    return 0


if __name__ == "__main__":
    sys.exit(main())
