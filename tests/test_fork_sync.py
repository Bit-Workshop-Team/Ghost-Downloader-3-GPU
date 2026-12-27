from __future__ import annotations

import xml.etree.ElementTree as ET
from subprocess import CompletedProcess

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
                "分支说明标签": "Fork label",
                "说明": "Fork description",
            }
        }
    }

    fork_sync.applyOverlay("en_US", overlay["en_US"])

    root = ET.parse(path).getroot()
    entries = fork_sync.parseTranslations(root)
    assert entries[("SettingPage", "已有文案")] == ("Upstream value", None)
    assert entries[("SettingPage", "分支说明标签")] == ("Fork label", None)
    assert entries[("SettingPage", "说明")] == ("Fork description", None)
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
        "      <source>分支说明标签</source>\n"
        '      <translation type="unfinished"></translation>\n'
        "    </message>\n"
        "  </context>\n"
        "</TS>\n",
        encoding="utf-8",
    )

    fork_sync.applyOverlay("en_US", {"SettingPage": {"分支说明标签": "Fork label"}})

    entries = fork_sync.parseTranslations(ET.parse(path).getroot())
    assert entries[("SettingPage", "分支说明标签")] == ("Fork label", None)


def test_only_generated_translation_conflicts_are_auto_resolved():
    assert fork_sync.allowedConflict("app/assets/i18n/gd3.en_US.qm")
    assert fork_sync.allowedConflict("app/assets/i18n/gd3.zh_CN.ts")
    assert fork_sync.allowedConflict("app/assets/resources.rcc")
    assert not fork_sync.allowedConflict("app/platform/windows.py")
    assert not fork_sync.allowedConflict("README.md")


def test_merge_branch_merges_upstream_head_without_release_version_check(monkeypatch):
    def unexpectedVersionRead():
        raise AssertionError("branch sync must not require the release version")

    monkeypatch.setattr(fork_sync, "readVersion", unexpectedVersionRead)
    monkeypatch.setattr(fork_sync, "loadOverlay", lambda: {})
    calls = []

    def fakeGit(*args, check=True):
        calls.append(args)
        if args[:2] == ("rev-parse", "--verify"):
            return CompletedProcess(args, 0, "upstream-sha\n", "")
        if args[:2] == ("merge-base", "--is-ancestor"):
            return CompletedProcess(args, 1, "", "")
        if args[0] in {"fetch", "status", "merge", "ls-tree"}:
            return CompletedProcess(args, 0, "", "")
        if args[:3] == ("diff", "--name-only", "--diff-filter=U"):
            return CompletedProcess(args, 0, "", "")
        raise AssertionError(f"unexpected git call: {args}")

    monkeypatch.setattr(fork_sync, "git", fakeGit)

    assert fork_sync.mergeBranch("main")
    assert ("fetch", "--no-tags", fork_sync.UPSTREAM_URL,
            "+refs/heads/main:refs/fork-upstream/branch/main") in calls
    assert ("merge", "--no-ff", "--no-commit", "-m",
            "chore(sync): 同步上游分支 main", "upstream-sha") in calls


def test_finalize_branch_commits_with_branch_message(monkeypatch):
    monkeypatch.setattr(fork_sync, "loadOverlay", lambda: {})
    monkeypatch.setattr(fork_sync, "verifyOverlay", lambda overlay: None)
    calls = []

    def fakeGit(*args, check=True):
        calls.append(args)
        if args[:2] == ("rev-parse", "--verify"):
            return CompletedProcess(args, 0, "", "")
        if args[:3] == ("diff", "--name-only", "--diff-filter=U"):
            return CompletedProcess(args, 0, "", "")
        if args[0] in {"add", "commit"}:
            return CompletedProcess(args, 0, "", "")
        if args[:2] == ("log", "-1"):
            return CompletedProcess(args, 0, "abc1234 chore(sync): 同步上游分支 main\n", "")
        raise AssertionError(f"unexpected git call: {args}")

    monkeypatch.setattr(fork_sync, "git", fakeGit)

    assert fork_sync.finalizeSync(branch="main")
    assert ("commit", "-m", "chore(sync): 同步上游分支 main") in calls


def test_validate_branch_rejects_option_like_names():
    for branch in ("--upload-pack=x", "main..feature", ""):
        try:
            fork_sync.validateBranch(branch)
        except RuntimeError:
            continue
        raise AssertionError(f"branch should be rejected: {branch!r}")
