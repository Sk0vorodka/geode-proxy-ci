"""Validate a built .geode archive without loading or executing its binary.

Checks that the package contains the expected platform binary, a sane mod.json
and nothing private. Written with explicit failures instead of asserts, so the
checks still run under `python -O`.
"""
import argparse
import hashlib
import json
import struct
import sys
import zipfile
from pathlib import Path

ELF_MACHINES = {
    # e_machine -> (display name, expected ELF class)
    0x3E: ("x86_64", 2),
    0xB7: ("aarch64", 2),
    0x28: ("arm", 1),
}
PE_MACHINES = {
    0x8664: "Windows x64",
    0xAA64: "Windows arm64",
}
PRIVATE_MARKERS = ("token", "credential", "github_cli", "private/")


class CheckError(Exception):
    pass


def require(condition, message):
    if not condition:
        raise CheckError(message)


def check(path, platform):
    expected_json_platform, expected_suffix = {
        "win": ("win", ".dll"),
        "android64": ("android", ".android64.so"),
        "android32": ("android", ".android32.so"),
    }[platform]

    with zipfile.ZipFile(path) as package:
        names = package.namelist()
        require("mod.json" in names, "Missing mod.json")
        for name in names:
            parts = Path(name).parts
            require(not Path(name).is_absolute() and ".." not in parts, f"Unsafe member path: {name}")

        metadata = json.loads(package.read("mod.json"))
        require(metadata["id"] == "artem.geode_proxy", "Unexpected mod ID")
        require(metadata["geode"] == "6.0.0", "Unexpected Geode target")
        require(
            expected_json_platform in metadata["gd"],
            f"mod.json does not declare the '{expected_json_platform}' platform",
        )
        require(metadata["gd"][expected_json_platform] == "2.2091", "Unexpected GD target")

        binaries = [name for name in names if name.lower().endswith((".dll", ".so"))]
        require(len(binaries) == 1, f"Expected exactly one mod binary, found {len(binaries)}")

        binary_name = binaries[0]
        require(
            binary_name.endswith(expected_suffix),
            f"Expected a '{expected_suffix}' binary for {platform}, found '{binary_name}'",
        )
        binary = package.read(binary_name)

        if platform == "win":
            require(binary[:2] == b"MZ", "Not a PE image")
            pe = struct.unpack_from("<I", binary, 0x3C)[0]
            require(binary[pe:pe + 4] == b"PE\0\0", "Invalid PE header")
            machine = struct.unpack_from("<H", binary, pe + 4)[0]
            require(
                machine in PE_MACHINES,
                f"Unexpected PE machine 0x{machine:04x}, expected a Windows x64 build",
            )
            described_binary = PE_MACHINES[machine]
        else:
            require(binary[:4] == b"\x7fELF", "Not an ELF image")
            elf_class = binary[4]
            machine = struct.unpack_from("<H", binary, 18)[0]
            require(machine in ELF_MACHINES, f"Unexpected ELF machine 0x{machine:04x}")
            described, expected_class = ELF_MACHINES[machine]
            require(
                elf_class == expected_class,
                f"{described} binary has ELF class {elf_class}, expected {expected_class}",
            )
            described_binary = f"Android {described}"

        if platform == "android64":
            require(machine == 0xB7, "android64 package must contain an aarch64 binary")
        if platform == "android32":
            require(machine == 0x28, "android32 package must contain an arm binary")

        for name in names:
            if name == "mod.json":
                continue
            lowered = name.lower()
            for marker in PRIVATE_MARKERS:
                require(marker not in lowered, f"Unexpected private file: {name}")
            require(
                b"CCIPAT_" not in package.read(name),
                f"Credential marker inside {name}",
            )

        print(f"PASS: {metadata['id']} {metadata['version']}, {described_binary}, Geode 6.0.0")
        print(f"Binary: {binary_name}, {len(binary):,} bytes")

    print(f"SHA256: {hashlib.sha256(Path(path).read_bytes()).hexdigest()}")


def main(argv):
    parser = argparse.ArgumentParser(description="Validate a Geode mod package")
    parser.add_argument("package")
    parser.add_argument(
        "--platform",
        required=True,
        choices=["win", "android64", "android32"],
        help="Target platform the package was built for",
    )
    args = parser.parse_args(argv)

    try:
        check(args.package, args.platform)
    except (CheckError, KeyError, ValueError, zipfile.BadZipFile) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
