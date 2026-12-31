"""Generate release notes from fork commits, grouped by conventional commit type."""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SECTIONS = (
    ("feat", "新功能"),
    ("fix", "问题修复"),
    ("perf", "性能优化"),
    ("refactor", "重构"),
    ("docs", "文档"),
    ("test", "测试"),
    ("build", "构建"),
    ("ci", "持续集成"),
    ("style", "代码风格"),
    ("chore", "杂项"),
    ("revert", "回退"),
)
SECTION_TITLES = dict(SECTIONS)
OTHER_TITLE = "其他"
COMMIT_PATTERN = re.compile(r"^(?P<type>[A-Za-z]+)(?:\((?P<scope>[^)]*)\))?!?:\s*(?P<subject>.+)$")


def git(*args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(["git", *args], cwd=REPO, capture_output=True, text=True, encoding="utf-8")
    if check and result.returncode != 0:
        raise RuntimeError(f"git {' '.join(args)} failed:\n{result.stdout}{result.stderr}")
    return result


def verifyCommit(ref: str) -> str:
    result = git("rev-parse", "--verify", "-q", f"{ref}^{{commit}}", check=False)
    if result.returncode != 0:
        raise RuntimeError(f"Unknown git ref: {ref}")
    return result.stdout.strip()


def collectSubjects(current: str, previous: str | None, excluded: tuple[str, ...] = ()) -> list[str]:
    verifyCommit(current)
    args = ["log", "--no-merges", "--format=%s", current]
    if previous:
        verifyCommit(previous)
        args.append(f"^{previous}")
    for ref in excluded:
        verifyCommit(ref)
        args.append(f"^{ref}")
    output = git(*args).stdout
    return [line for line in output.splitlines() if line.strip()]


def parseCommit(subject: str) -> tuple[str, str | None, str]:
    text = subject.strip()
    match = COMMIT_PATTERN.match(text)
    if match is None or match.group("type").lower() not in SECTION_TITLES:
        return OTHER_TITLE, None, text
    return match.group("type").lower(), match.group("scope") or None, match.group("subject").strip()


def renderNotes(tag: str, previous: str | None, repository: str | None, subjects: list[str]) -> str:
    groups: dict[str, list[str]] = {}
    for subject in subjects:
        kind, scope, summary = parseCommit(subject)
        bullet = f"- **{scope}**: {summary}" if scope else f"- {summary}"
        groups.setdefault(kind, []).append(bullet)

    lines = ["## 更新日志", ""]
    if not subjects:
        lines.append("本分支没有新的提交。")
    else:
        for kind, title in SECTIONS:
            entries = groups.pop(kind, None)
            if entries:
                lines.extend([f"### {title}", *entries, ""])
        entries = groups.pop(OTHER_TITLE, None)
        if entries:
            lines.extend([f"### {OTHER_TITLE}", *entries, ""])
    if previous and repository:
        lines.append(f"**Full Changelog**: https://github.com/{repository}/compare/{previous}...{tag}")
    return "\n".join(lines).rstrip() + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", required=True)
    parser.add_argument("--previous-tag")
    parser.add_argument("--repository")
    parser.add_argument("--current", default="HEAD")
    parser.add_argument("--exclude-ref", action="append", default=[])
    args = parser.parse_args()
    previous = args.previous_tag or None
    repository = args.repository or None
    try:
        subjects = collectSubjects(args.current, previous, tuple(args.exclude_ref))
    except RuntimeError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(renderNotes(args.tag, previous, repository, subjects), end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
