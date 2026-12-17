#!/usr/bin/env python3
"""Write the ESP Web Tools manifests for the web flasher, then check them.

Called by .github/workflows/pages.yml against the directory holding the unified
factory image downloaded from a release:

    build_flasher_manifests.py site/firmware 2026.12.0-gmg
"""

import json
import sys
from pathlib import Path

MANIFEST_NAMES = (
    ("manifest.json", "Unified ESP32-S3"),
    ("manifest-default.json", "ESP32-S3-Zero"),
    ("manifest-n8r8.json", "ESP32-S3-DevKitC-1"),
)

# A factory image is ~1.2MB. Anything far below that is a truncated download or
# an error page saved under a .bin name.
MIN_PLAUSIBLE_BYTES = 500_000


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(f"usage: {argv[0]} <firmware-dir> <version>", file=sys.stderr)
        return 2

    firmware_dir, version = Path(argv[1]), argv[2]
    filename = f"esp-apc-{version}-factory.bin"

    for manifest_name, label in MANIFEST_NAMES:
        manifest = {
            "name": f"ESP32 - APC UPS ({label})",
            "version": version,
            "new_install_prompt_erase": True,
            "builds": [
                {
                    "chipFamily": "ESP32-S3",
                    "parts": [
                        {"path": filename, "offset": 0}
                    ],
                }
            ],
        }
        path = firmware_dir / manifest_name
        path.write_text(json.dumps(manifest, indent=2) + "\n")

    return verify(firmware_dir, version)


def verify_factory_binary(path: Path, binary: Path) -> bool:
    """Verify binary exists, has plausible size, and carries ESP32-S3 factory markers."""
    if not binary.is_file():
        print(f"::error file={path}::missing firmware {binary.name}")
        return False
    size = binary.stat().st_size
    print(f"{path.name} -> {binary.name} ({size:,} bytes)")
    if size < MIN_PLAUSIBLE_BYTES:
        print(
            f"::error file={path}::{binary.name} is only {size} bytes, "
            "which is too small to be a factory image"
        )
        return False

    with binary.open("rb") as fh:
        hdr = fh.read(16)
        if len(hdr) < 16 or hdr[0] != 0xE9 or hdr[12:14] != b"\x09\x00":
            print(
                f"::error file={path}::{binary.name} does not have an ESP32-S3 bootloader header at 0x0"
            )
            return False
        fh.seek(0x8000)
        part_tbl = fh.read(2)
        if part_tbl != b"\xAA\x50":
            print(
                f"::error file={path}::{binary.name} is missing the ESP partition table magic (0xAA50) at 0x8000"
            )
            return False

    return True


def verify(firmware_dir: Path, version: str) -> int:
    """Read every manifest back the way the browser will, and prove it resolves."""
    failed = False

    manifests = sorted(firmware_dir.glob("manifest*.json"))
    if len(manifests) != len(MANIFEST_NAMES):
        print(
            f"::error::wrote {len(MANIFEST_NAMES)} manifests but found {len(manifests)}"
        )
        return 1

    for path in manifests:
        try:
            manifest = json.loads(path.read_text())
        except json.JSONDecodeError as exc:
            print(f"::error file={path}::invalid JSON: {exc}")
            failed = True
            continue

        if manifest.get("version") != version:
            print(
                f"::error file={path}::manifest version {manifest.get('version')!r} != {version!r}"
            )
            failed = True
        if manifest.get("new_install_prompt_erase") is not True:
            print(
                f"::error file={path}::new_install_prompt_erase must be true"
            )
            failed = True

        builds = manifest.get("builds") or []
        if not builds:
            print(f"::error file={path}::manifest has no builds")
            failed = True
            continue

        for build in builds:
            if build.get("chipFamily") != "ESP32-S3":
                print(
                    f"::error file={path}::chipFamily {build.get('chipFamily')!r} != 'ESP32-S3'"
                )
                failed = True
            parts = build.get("parts") or []
            if not parts:
                print(f"::error file={path}::build has no parts")
                failed = True
                continue
            for part in parts:
                if part.get("offset") != 0:
                    print(
                        f"::error file={path}::part offset {part.get('offset')!r} != 0"
                    )
                    failed = True
                binary = firmware_dir / part["path"]
                if not verify_factory_binary(path, binary):
                    failed = True

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
