from __future__ import annotations

import xml.etree.ElementTree as ET

from scripts import fork_sync


def test_apply_overlay_adds_missing_translations_and_keeps_upstream(tmp_path, monkeypatch):
    monkeypatch.setattr(fork_sync, "REPO", tmp_path)
    path = tmp_path / "app/assets/i18n/gd3.en_US.ts"
    path.parent.mkdir(parents=True)
    path.write_text(
        '<?xml version="1.0" encoding="utf-8"?>\n'
        "<!DOCTYPE TS>\n"
        '<TS version="2.1" language="en_US">\n'
        "  <context>\n"
        "    <name>SettingPage</name>\n"
        "    <message>\n"
        "      <source>已有文案</source>\n"
        "      <translation>Upstream value</translation>\n"
        "    </message>\n"
        "  </context>\n"
        "</TS>\n",
        encoding="utf-8",
    )
    overlay = {
        "en_US": {
            "SettingPage": {
                "已有文案": "Fork value",
                "动画节拍对齐": "Animation Beat Alignment",
                "说明": "Beat aligner description",
            }
        }
    }

    fork_sync.applyOverlay("en_US", overlay["en_US"])

    root = ET.parse(path).getroot()
    entries = fork_sync.parseTranslations(root)
    assert entries[("SettingPage", "已有文案")] == ("Upstream value", None)
    assert entries[("SettingPage", "动画节拍对齐")] == ("Animation Beat Alignment", None)
    assert entries[("SettingPage", "说明")] == ("Beat aligner description", None)
    fork_sync.verifyOverlay(overlay)


def test_apply_overlay_fills_unfinished_upstream_translation(tmp_path, monkeypatch):
    monkeypatch.setattr(fork_sync, "REPO", tmp_path)
    path = tmp_path / "app/assets/i18n/gd3.en_US.ts"
    path.parent.mkdir(parents=True)
    path.write_text(
        '<?xml version="1.0" encoding="utf-8"?>\n'
        "<!DOCTYPE TS>\n"
        '<TS version="2.1" language="en_US">\n'
        "  <context>\n"
        "    <name>SettingPage</name>\n"
        "    <message>\n"
        "      <source>动画节拍对齐</source>\n"
        '      <translation type="unfinished"></translation>\n'
        "    </message>\n"
        "  </context>\n"
        "</TS>\n",
        encoding="utf-8",
    )

    fork_sync.applyOverlay("en_US", {"SettingPage": {"动画节拍对齐": "Animation Beat Alignment"}})

    entries = fork_sync.parseTranslations(ET.parse(path).getroot())
    assert entries[("SettingPage", "动画节拍对齐")] == ("Animation Beat Alignment", None)


def test_only_generated_translation_conflicts_are_auto_resolved():
    assert fork_sync.allowedConflict("app/assets/i18n/gd3.en_US.qm")
    assert fork_sync.allowedConflict("app/assets/i18n/gd3.zh_CN.ts")
    assert fork_sync.allowedConflict("app/assets/resources.rcc")
    assert not fork_sync.allowedConflict("app/platform/windows.py")
    assert not fork_sync.allowedConflict("README.md")
