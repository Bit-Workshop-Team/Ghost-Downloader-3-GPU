from __future__ import annotations

import subprocess
from subprocess import CompletedProcess

from scripts import release_notes


def test_collect_subjects_excludes_previous_and_upstream(monkeypatch):
    calls = []

    def fakeGit(*args, check=True):
        calls.append(args)
        if args[0] == "rev-parse":
            return CompletedProcess(args, 0, "sha\n", "")
        if args[0] == "log":
            return CompletedProcess(args, 0, "feat: 本分支功能\nfix: 本分支修复\n", "")
        raise AssertionError(f"unexpected git call: {args}")

    monkeypatch.setattr(release_notes, "git", fakeGit)

    subjects = release_notes.collectSubjects(
        "HEAD",
        "v4.7.1",
        ("refs/fork-upstream/branch/main",),
    )

    logArgs = next(args for args in calls if args[0] == "log")
    assert "--no-merges" in logArgs
    assert "HEAD" in logArgs
    assert "^v4.7.1" in logArgs
    assert "^refs/fork-upstream/branch/main" in logArgs
    assert subjects == ["feat: 本分支功能", "fix: 本分支修复"]


def test_collect_subjects_omits_upstream_commits(tmp_path, monkeypatch):
    monkeypatch.setattr(release_notes, "REPO", tmp_path)

    def run(*args):
        subprocess.run(["git", *args], cwd=tmp_path, check=True, capture_output=True)

    run("init", "-q")
    run("config", "user.email", "test@example.com")
    run("config", "user.name", "Test")
    (tmp_path / "upstream.txt").write_text("1", encoding="utf-8")
    run("add", "upstream.txt")
    run("commit", "-q", "-m", "feat: 上游功能")
    run("branch", "upstream")
    (tmp_path / "fork.txt").write_text("2", encoding="utf-8")
    run("add", "fork.txt")
    run("commit", "-q", "-m", "fix: 本分支修复")

    subjects = release_notes.collectSubjects("HEAD", None, ("upstream",))

    assert subjects == ["fix: 本分支修复"]


def test_render_notes_groups_commits_by_type():
    notes = release_notes.renderNotes(
        "v4.8.0",
        "v4.7.1",
        "Bit-Workshop-Team/Ghost-Downloader-3",
        [
            "feat(ui): 新增按钮",
            "fix: 修复崩溃",
            "docs: 更新说明",
            "chore(deps): 升级依赖",
            "自定义提交",
        ],
    )

    assert notes.startswith("## 更新日志\n")
    assert notes.index("### 新功能") < notes.index("### 问题修复") < notes.index("### 文档")
    assert notes.index("### 文档") < notes.index("### 杂项") < notes.index("### 其他")
    assert "- **ui**: 新增按钮" in notes
    assert "- 修复崩溃" in notes
    assert "- **deps**: 升级依赖" in notes
    assert "- 自定义提交" in notes
    assert (
        "**Full Changelog**: "
        "https://github.com/Bit-Workshop-Team/Ghost-Downloader-3/compare/v4.7.1...v4.8.0"
    ) in notes


def test_render_notes_without_commits_or_previous():
    notes = release_notes.renderNotes("v4.8.0", None, None, [])

    assert "## 更新日志" in notes
    assert "本分支没有新的提交。" in notes
    assert "Full Changelog" not in notes
