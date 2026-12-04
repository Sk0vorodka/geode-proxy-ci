"""Validate the mod archive without loading or executing its DLL."""
import hashlib
import json
from pathlib import Path
import struct
import sys
import zipfile


def check(path):
    with zipfile.ZipFile(path) as package:
        names = package.namelist()
        assert "mod.json" in names, "Missing mod.json"
        for name in names:
            assert not Path(name).is_absolute() and ".." not in Path(name).parts, "Unsafe member path"
        metadata = json.loads(package.read("mod.json"))
        assert metadata["id"] == "artem.geode_proxy", "Unexpected mod ID"
        assert metadata["geode"] == "6.0.0", "Unexpected Geode target"
        assert metadata["gd"]["win"] == "2.2091", "Unexpected GD target"
        binaries = [name for name in names if name.lower().endswith((".dll", ".so"))]
        assert len(binaries) == 1, "Expected exactly one mod binary"
        binary = package.read(binaries[0])
        if binaries[0].lower().endswith(".dll"):
            assert binary[:2] == b"MZ", "Not a PE image"
            pe = struct.unpack_from("<I", binary, 0x3c)[0]
            assert binary[pe:pe + 4] == b"PE\0\0", "Invalid PE header"
            assert struct.unpack_from("<H", binary, pe + 4)[0] == 0x8664, "DLL is not Windows x64"
        else:
            assert binary[:4] == b"\x7fELF", "Not an ELF image"
        for name in names:
            assert not any(part in name.lower() for part in [".env", "token", "credential", "github_cli", "private/"]), "Unexpected private file"
            data = package.read(name)
            assert b"CCIPAT_" not in data, "Credential marker in archive"
        print(f"PASS: {metadata['id']} {metadata['version']}, Windows x64, Geode 6.0.0")
        print(f"Binary: {binaries[0]}, {len(binary):,} bytes")
    print(f"SHA256: {hashlib.sha256(Path(path).read_bytes()).hexdigest()}")


if __name__ == "__main__":
    check(sys.argv[1])
