#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Written by an AI (Claude), see "Made with AI" in README.md.
"""Fetches AMD's FSR libraries and switches the fsr_upscaler addon on.

  python addons/fsr_upscaler/setup.py [--from FOLDER]   fetch, verify, switch on
  python addons/fsr_upscaler/setup.py --check           exit 0 when everything is in place
  python addons/fsr_upscaler/setup.py --remove          switch the addon off again

AMD's two libraries (36 MB) are not kept in the repository. They come from the
tagged release of AMD's own SDK repository, and only files with exactly the
SHA-256 below are ever written to bin/. Then fsr_upscaler.gdextension is made
from its template: without that file Godot does not know the addon's native
part and everything runs with the engine's FSR 2. Run `godot --headless
--import` afterwards (or open the editor once).

--from takes the files from a folder instead (Kits/FidelityFX/signedbin of an
FSR SDK checkout); the same checksums apply.
"""
from __future__ import annotations

import argparse
import hashlib
import shutil
import sys
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
BIN = HERE / "bin"
TEMPLATE = HERE / "fsr_upscaler.gdextension.in"
EXTENSION = HERE / "fsr_upscaler.gdextension"
SDK = "v2.4.0"
URL = f"https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/{SDK}/Kits/FidelityFX/signedbin/"
FILES = {
    # name: (bytes, SHA-256); both signed by Advanced Micro Devices, Inc.
    "amd_fidelityfx_loader_vk.dll": (39184, "38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9"),
    "amd_fidelityfx_upscaler_vk.dll": (36135696, "4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7"),
}
OWN = ["fsr_upscaler.dll", "fsr_upscaler_layer.json"]


def good(path: Path, size: int, digest: str) -> bool:
    return path.is_file() and path.stat().st_size == size and hashlib.sha256(path.read_bytes()).hexdigest() == digest


def missing() -> list[str]:
    bad = [n for n, (size, digest) in FILES.items() if not good(BIN / n, size, digest)]
    return bad + [n for n in OWN if not (BIN / n).is_file()]


def fetch(name: str, size: int, digest: str, source: Path | None) -> None:
    part = BIN / (name + ".part")
    try:
        if source is not None:
            shutil.copyfile(source / name, part)
        else:
            print(f"fsr_upscaler: fetching {name} ({size / 1e6:.1f} MB, FSR SDK {SDK})", flush=True)
            with urllib.request.urlopen(URL + name, timeout=60) as r, part.open("wb") as f:
                shutil.copyfileobj(r, f)
        if not good(part, size, digest):
            raise SystemExit(f"fsr_upscaler: {name} is not the expected file (checksum differs), nothing was changed")
        part.replace(BIN / name)
    finally:
        part.unlink(missing_ok=True)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--from", dest="source", type=Path, help="folder with AMD's signed DLLs")
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--remove", action="store_true")
    a = ap.parse_args()
    if a.remove:
        EXTENSION.unlink(missing_ok=True)
        print("fsr_upscaler: off (the engine's FSR 2 runs)")
        return 0
    if a.check:
        bad = missing() + ([] if EXTENSION.is_file() else [EXTENSION.name])
        print("fsr_upscaler: ready" if not bad else "fsr_upscaler: missing " + ", ".join(bad))
        return 1 if bad else 0
    for name, (size, digest) in FILES.items():
        if not good(BIN / name, size, digest):
            fetch(name, size, digest, a.source)
    bad = missing()
    if bad:
        print("fsr_upscaler: missing " + ", ".join(bad) + " (see native/build.bat)", file=sys.stderr)
        return 1
    text = TEMPLATE.read_text(encoding="utf-8")
    if not EXTENSION.is_file() or EXTENSION.read_text(encoding="utf-8") != text:
        EXTENSION.write_text(text, encoding="utf-8", newline="\n")
    print("fsr_upscaler: ready")
    return 0


if __name__ == "__main__":
    sys.exit(main())
