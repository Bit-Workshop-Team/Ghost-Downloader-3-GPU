from __future__ import annotations

import hashlib
import json

import pytest

from scripts.fork_manifest import updateManifest


def test_update_manifest_lists_windows_archives_and_preserves_packs(tmp_path):
    assets = tmp_path / "assets"
    assets.mkdir()
    for architecture in ("x86_64", "arm64"):
        (assets / f"Ghost-Downloader-v4.8.0-Windows-{architecture}.zip").write_bytes(architecture.encode())
    manifest = tmp_path / "versions.json"
    manifest.write_text(
        json.dumps({
            "app": {"version": "4.7.0", "patches": {"Windows-x86_64": {"from": "4.7.0"}}, "full": {}},
            "packs": {"http_pack": {"version": "1.2.6", "file": "http_pack.zip", "sha256": "abc"}},
        }),
        encoding="utf-8",
    )

    app = updateManifest(manifest, assets, "4.8.0")

    assert app["version"] == "4.8.0"
    assert app["patches"] == {}
    assert set(app["full"]) == {"Windows-x86_64", "Windows-arm64"}
    assert app["full"]["Windows-x86_64"] == {
        "file": "Ghost-Downloader-v4.8.0-Windows-x86_64.zip",
        "sha256": hashlib.sha256(b"x86_64").hexdigest(),
        "size": len(b"x86_64"),
    }
    saved = json.loads(manifest.read_text(encoding="utf-8"))
    assert saved["packs"]["http_pack"]["version"] == "1.2.6"


def test_update_manifest_rejects_incomplete_release(tmp_path):
    assets = tmp_path / "assets"
    assets.mkdir()
    (assets / "Ghost-Downloader-v4.8.0-Windows-x86_64.zip").write_bytes(b"x")
    manifest = tmp_path / "versions.json"
    manifest.write_text('{"app": {}, "packs": {}}', encoding="utf-8")

    with pytest.raises(FileNotFoundError, match="Windows-arm64.zip"):
        updateManifest(manifest, assets, "4.8.0")
