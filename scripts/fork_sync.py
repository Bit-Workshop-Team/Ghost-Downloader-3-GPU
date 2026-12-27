"""Merge an upstream release into this fork while preserving fork-owned translations."""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path
from xml.sax.saxutils import escape

REPO = Path(__file__).resolve().parent.parent
UPSTREAM_URL = "https://github.com/XiaoYouChR/Ghost-Downloader-3.git"
OVERLAY_PATH = REPO / "scripts" / "fork_i18n.json"
I18N_PREFIX = "app/assets/i18n/"
SOURCE_LOCALE = "zh_CN"
GENERATED_CONFLICT = re.compile(r"^app/assets/i18n/gd3\.[A-Za-z0-9_]+\.(?:qm|ts)$")
GENERATED_RESOURCE = "app/assets/resources.rcc"
TAG_PATTERN = re.compile(r"^v[0-9]+\.[0-9]+\.[0-9]+$")
BRANCH_PATTERN = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._/-]*$")


def git(*args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(["git", *args], cwd=REPO, capture_output=True, text=True, encoding="utf-8")
    if check and result.returncode != 0:
        raise RuntimeError(f"git {' '.join(args)} failed:\n{result.stdout}{result.stderr}")
    return result


def validateTag(tag: str) -> None:
    if not TAG_PATTERN.fullmatch(tag):
        raise RuntimeError(f"Upstream release tag is not a stable vX.Y.Z tag: {tag!r}")


def validateBranch(branch: str) -> None:
    if not BRANCH_PATTERN.fullmatch(branch) or ".." in branch:
        raise RuntimeError(f"Invalid upstream branch name: {branch!r}")


def upstreamRef(tag: str) -> str:
    return f"refs/fork-upstream/{tag}"


def branchRef(branch: str) -> str:
    return f"refs/fork-upstream/branch/{branch}"


def readVersion() -> str:
    text = (REPO / "app" / "config" / "constants.py").read_text(encoding="utf-8")
    match = re.search(r'^VERSION = "([^"]+)"', text, flags=re.MULTILINE)
    if match is None:
        raise RuntimeError("VERSION not found in app/config/constants.py")
    return match.group(1)


def loadOverlay() -> dict[str, dict[str, dict[str, str]]]:
    data = json.loads(OVERLAY_PATH.read_text(encoding="utf-8"))
    return data["translations"]


def tsPath(locale: str) -> Path:
    return REPO / I18N_PREFIX / f"gd3.{locale}.ts"


def parseTranslations(root: ET.Element) -> dict[tuple[str, str], tuple[str, str | None]]:
    entries: dict[tuple[str, str], tuple[str, str | None]] = {}
    for context in root.findall("context"):
        contextName = context.findtext("name") or ""
        for message in context.findall("message"):
            node = message.find("translation")
            entries[(contextName, message.findtext("source") or "")] = (
                (node.text or "") if node is not None else "",
                node.get("type") if node is not None else None,
            )
    return entries


def isTranslated(text: str, kind: str | None) -> bool:
    return kind is None and bool(text.strip())


def insertMessages(text: str, contextName: str, messages: dict[str, str]) -> str:
    newline = "\r\n" if "\r\n" in text else "\n"
    lines = ["    <message>", "      <source>{}</source>", "      <translation>{}</translation>", "    </message>"]
    for source, translation in messages.items():
        rendered = newline.join(lines).format(escape(source), escape(translation))
        pattern = re.compile(
            rf"(  <context>\r?\n\s*<name>{re.escape(contextName)}</name>.*?)(  </context>)",
            flags=re.DOTALL,
        )
        match = pattern.search(text)
        if match is not None:
            block = match.group(1)
            if not block.endswith(newline):
                block += newline
            text = text[: match.start()] + block + rendered + newline + match.group(2) + text[match.end() :]
            continue
        context = newline.join(
            ["  <context>", f"    <name>{escape(contextName)}</name>", rendered, "  </context>"]
        )
        closing = f"</TS>"
        index = text.rfind(closing)
        if index < 0:
            raise RuntimeError("Invalid TS document: missing </TS>")
        prefix = text[:index]
        if prefix and not prefix.endswith(newline):
            prefix += newline
        text = prefix + context + newline + text[index:]
    return text


def applyOverlay(locale: str, entries: dict[str, dict[str, str]]) -> None:
    path = tsPath(locale)
    if not path.is_file():
        print(f"Skipping overlay for absent locale: {locale}")
        return
    original = path.read_text(encoding="utf-8")
    existing = parseTranslations(ET.fromstring(original.encode("utf-8")))
    absent = {
        context: {
            source: translation
            for source, translation in messages.items()
            if (context, source) not in existing
        }
        for context, messages in entries.items()
    }
    text = original
    for context, messages in absent.items():
        if messages:
            text = insertMessages(text, context, messages)
    replace = {
        (context, source)
        for context, messages in entries.items()
        for source in messages
        if (context, source) in existing and not isTranslated(*existing[(context, source)])
    }
    if replace:
        root = ET.fromstring(text.encode("utf-8"))
        for context in root.findall("context"):
            contextName = context.findtext("name") or ""
            for message in context.findall("message"):
                key = (contextName, message.findtext("source") or "")
                if key not in replace:
                    continue
                node = message.find("translation")
                if node is None:
                    raise RuntimeError(f"Malformed message without translation: {locale} {key}")
                node.text = entries[contextName][key[1]]
                node.attrib.pop("type", None)
        ET.indent(root, space="  ")
        text = '<?xml version="1.0" encoding="utf-8"?>\n<!DOCTYPE TS>\n' + ET.tostring(root, encoding="unicode") + "\n"
    if text != original:
        ET.fromstring(text.encode("utf-8"))
        path.write_text(text, encoding="utf-8", newline="")
        print(f"Reapplied fork translations: {locale}")


def verifyOverlay(overlay: dict[str, dict[str, dict[str, str]]]) -> None:
    for locale, contexts in overlay.items():
        path = tsPath(locale)
        if not path.is_file():
            continue
        entries = parseTranslations(ET.parse(path).getroot())
        for context, messages in contexts.items():
            for source, expected in messages.items():
                actual = entries.get((context, source))
                if actual is None or not isTranslated(*actual):
                    raise RuntimeError(f"Fork translation missing after sync: {locale} / {context} / {source}")
                if actual[0] != expected:
                    print(f"Using upstream translation for {locale} / {context} / {source}")


def allowedConflict(path: str) -> bool:
    return path == GENERATED_RESOURCE or bool(GENERATED_CONFLICT.fullmatch(path))


def mergeTarget(ref: str, message: str, expectedVersion: str | None = None) -> bool:
    target = git("rev-parse", "--verify", f"{ref}^{{commit}}").stdout.strip()
    ancestor = git("merge-base", "--is-ancestor", target, "HEAD", check=False)
    if ancestor.returncode == 0:
        print(f"Upstream {ref} is already merged into main")
        return False
    if ancestor.returncode != 1:
        raise RuntimeError(f"Cannot compare {ref} with HEAD: {ancestor.stderr}")
    if git("status", "--porcelain", "--untracked-files=no").stdout.strip():
        raise RuntimeError("Working tree must be clean before syncing")
    result = git("merge", "--no-ff", "--no-commit", "-m", message, target, check=False)
    print(result.stdout + result.stderr, end="")
    if result.returncode not in (0, 1):
        git("merge", "--abort", check=False)
        raise RuntimeError(f"git merge failed with exit code {result.returncode}")
    conflicts = git("diff", "--name-only", "--diff-filter=U").stdout.splitlines()
    unsupported = [path for path in conflicts if not allowedConflict(path)]
    if unsupported:
        git("merge", "--abort", check=False)
        raise RuntimeError("Unresolvable code conflicts; main was left unchanged:\n" + "\n".join(f"  {path}" for path in unsupported))
    print("Auto-resolving generated conflicts: " + (", ".join(conflicts) if conflicts else "none"))
    for path in conflicts:
        git("checkout", ref, "--", path)
    tsPaths = [
        path
        for path in git("ls-tree", "-r", "--name-only", ref, "--", I18N_PREFIX).stdout.splitlines()
        if path.endswith(".ts")
    ]
    for path in tsPaths:
        git("checkout", ref, "--", path)
    overlay = loadOverlay()
    for locale, entries in overlay.items():
        if locale != SOURCE_LOCALE:
            applyOverlay(locale, entries)
    if expectedVersion is not None:
        version = readVersion()
        if version != expectedVersion:
            git("merge", "--abort", check=False)
            raise RuntimeError(f"Release tag {ref} contains VERSION {version!r}, expected {expectedVersion!r}")
    return True


def mergeRelease(tag: str) -> bool:
    validateTag(tag)
    ref = upstreamRef(tag)
    git("fetch", "--no-tags", UPSTREAM_URL, f"+refs/tags/{tag}:{ref}")
    return mergeTarget(ref, f"chore(sync): 同步上游发行版 {tag}", tag.removeprefix("v"))


def mergeBranch(branch: str) -> bool:
    validateBranch(branch)
    ref = branchRef(branch)
    git("fetch", "--no-tags", UPSTREAM_URL, f"+refs/heads/{branch}:{ref}")
    return mergeTarget(ref, f"chore(sync): 同步上游分支 {branch}")


def finalizeSync(tag: str | None = None, branch: str | None = None) -> bool:
    if (tag is None) == (branch is None):
        raise RuntimeError("Specify exactly one of tag or branch")
    if tag is not None:
        validateTag(tag)
        expected = tag.removeprefix("v")
        version = readVersion()
        if version != expected:
            raise RuntimeError(f"Expected VERSION {expected!r}, found {version!r}")
        message = f"chore(sync): 同步上游发行版 {tag}"
    else:
        assert branch is not None
        validateBranch(branch)
        message = f"chore(sync): 同步上游分支 {branch}"
    merged = git("rev-parse", "--verify", "-q", "MERGE_HEAD", check=False).returncode == 0
    verifyOverlay(loadOverlay())
    if merged:
        if git("diff", "--name-only", "--diff-filter=U").stdout.strip():
            raise RuntimeError("Unresolved conflicts remain")
        git("add", "-A")
        git("commit", "-m", message)
        print(git("log", "-1", "--oneline").stdout.strip())
    return merged


def writeOutputs(**values: object) -> None:
    target = os.environ.get("GITHUB_OUTPUT")
    if not target:
        return
    with open(target, "a", encoding="utf-8") as stream:
        for key, value in values.items():
            stream.write(f"{key}={str(value).lower() if isinstance(value, bool) else value}\n")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    merge = commands.add_parser("merge", help="fetch and merge upstream code without committing")
    mergeTargetArgs = merge.add_mutually_exclusive_group(required=True)
    mergeTargetArgs.add_argument("--tag")
    mergeTargetArgs.add_argument("--branch")
    finalize = commands.add_parser("finalize", help="verify generated translations and commit the merge")
    finalizeTargetArgs = finalize.add_mutually_exclusive_group(required=True)
    finalizeTargetArgs.add_argument("--tag")
    finalizeTargetArgs.add_argument("--branch")
    args = parser.parse_args()
    try:
        if args.command == "merge":
            merged = mergeRelease(args.tag) if args.tag else mergeBranch(args.branch)
            writeOutputs(merged=merged)
        else:
            merged = finalizeSync(args.tag, args.branch)
            writeOutputs(version=readVersion(), merged=merged)
    except RuntimeError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
