"""Package a DWOriginsVR release ZIP for direct distribution.

Usage (from repo root):
    python tools/package_release.py --version 0.1.0 \
        --asi build/native-stereo/DWOriginsVR.asi \
        [--asi-loader "<path>/dinput8.dll"]

Outputs into dist/<version>/:
    DWOriginsVR-<version>.zip      mod package (DWOriginsVR.asi, plus optional dinput8.dll)
"""
import argparse
import hashlib
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def sha256_of(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--version", required=True, help="Mod version, e.g. 0.1.0 or 0.2.0-beta.1")
    p.add_argument("--asi", required=True, type=Path, help="Built DWOriginsVR.asi plugin")
    p.add_argument("--asi-loader", type=Path, help="Optional Ultimate ASI Loader x64 dinput8.dll to bundle")
    args = p.parse_args()

    version = args.version.lstrip("vV")
    if not args.asi.is_file():
        raise SystemExit(f"--asi not found: {args.asi}")
    if args.asi_loader and not args.asi_loader.is_file():
        raise SystemExit(f"--asi-loader not found: {args.asi_loader}")

    out_dir = ROOT / "dist" / version
    out_dir.mkdir(parents=True, exist_ok=True)

    zip_name = f"DWOriginsVR-{version}.zip"
    zip_path = out_dir / zip_name
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        z.write(args.asi, "DWOriginsVR.asi")
        if args.asi_loader:
            z.write(args.asi_loader, "dinput8.dll")

    print(f"Package : {zip_path}")
    print(f"  ASI   : {sha256_of(args.asi)}")
    if args.asi_loader:
        print(f"  Loader: {sha256_of(args.asi_loader)}")
    print(f"  ZIP   : {zip_path.stat().st_size} bytes, SHA-256={sha256_of(zip_path)}")


if __name__ == "__main__":
    main()
