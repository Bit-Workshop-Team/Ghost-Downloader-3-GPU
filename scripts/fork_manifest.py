"""Write fork Windows release entries into the application update manifest."""

from __future__ import annotations

import argparse
import hashlib
import json
import re
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
ARCHITECTURES = ("x86_64", "arm64")


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def buildFull(assets: Path, version: str) -> dict[str, dict[str, object]]:
    full: dict[str, dict[str, object]] = {}
    for architecture in ARCHITECTURES:
        name = f"Ghost-Downloader-v{version}-Windows-{architecture}.zip"
        path = assets / name
        if not path.is_file():
            raise FileNotFoundError(f"Release archive missing: {path}")
        full[f"Windows-{architecture}"] = {
            "file": name,
            "sha256": sha256(path),
            "size": path.stat().st_size,
        }
    return full


def updateManifest(manifest: Path, assets: Path, version: str) -> dict:
    data = json.loads(manifest.read_text(encoding="utf-8"))
    data["app"] = {
        "version": version,
        "patches": {},
        "full": buildFull(assets, version),
    }
    manifest.write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return data["app"]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True)
    parser.add_argument("--assets", required=True, type=Path)
    parser.add_argument("--manifest", type=Path, default=REPO / "versions.json")
    args = parser.parse_args()
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", args.version):
        parser.error(f"Unsupported release version: {args.version}")
    print(json.dumps(updateManifest(args.manifest, args.assets, args.version), indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
