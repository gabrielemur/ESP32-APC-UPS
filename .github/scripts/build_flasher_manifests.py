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
            "name": f"esp-apc ({label})",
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

    return verify(firmware_dir)


def verify(firmware_dir: Path) -> int:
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

        for build in manifest["builds"]:
            for part in build["parts"]:
                binary = firmware_dir / part["path"]
                if not binary.is_file():
                    print(f"::error file={path}::missing firmware {part['path']}")
                    failed = True
                    continue
                size = binary.stat().st_size
                print(f"{path.name} -> {part['path']} ({size:,} bytes)")
                if size < MIN_PLAUSIBLE_BYTES:
                    print(
                        f"::error file={path}::{part['path']} is only {size} bytes, "
                        "which is too small to be a factory image"
                    )
                    failed = True

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
