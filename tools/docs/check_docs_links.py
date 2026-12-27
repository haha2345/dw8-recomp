#!/usr/bin/env python3
"""
tools/docs/check_docs_links.py

Repository documentation link & size-budget gate:
  1. Verifies ZERO broken Markdown links ([text](target)) and Antigravity
     includes (@[label](target)) across repo docs, README.md, AGENTS.md,
     and parent workspace AGENTS.md bridge (when present).
  2. Verifies size invariants:
     - dw8-recomp/AGENTS.md: 3 KB .. 6 KB (3072 .. 6144 bytes)
     - Slim master index docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md: < 30 KB
     - Every docs/specs/*.md: < 45 KB
     - docs/PROGRESS_ROADMAP.md exists and is non-empty
  3. Includes --self-test with both fault injection (broken relative/file links,
     oversized AGENTS/spec/index) and positive controls (0 false positives).
"""

from __future__ import annotations

import argparse
import os
import re
import sys
import tempfile
from pathlib import Path
from typing import List, Tuple
from urllib.parse import unquote

# Matches Markdown links [label](target) and @[label](target), skipping code blocks
FENCE_RE = re.compile(r"^\s*(```|~~~)")
LINK_RE = re.compile(r"(?<!!)\[[^\]]*\]\(([^)\r\n]+)\)")
IMG_LINK_RE = re.compile(r"!\[[^\]]*\]\(([^)\r\n]+)\)")

EXCLUDED_DIRS = {
    ".git",
    "third_party",
    "build",
    "node_modules",
    "__pycache__",
    ".gradle",
    "generated",
}

MASTER_INDEX_REL = Path("docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md")
ROADMAP_REL = Path("docs/PROGRESS_ROADMAP.md")
AGENTS_REL = Path("AGENTS.md")
SPECS_DIR_REL = Path("docs/specs")

AGENTS_MIN_BYTES = 3 * 1024
AGENTS_MAX_BYTES = 6 * 1024
MASTER_MAX_BYTES = 30 * 1024
SPEC_MAX_BYTES = 45 * 1024


def _strip_code_spans(line: str) -> str:
    """Remove inline `...` code spans so regex/example text is not treated as a link."""
    return re.sub(r"`[^`]*`", "", line)


def extract_links(md_path: Path) -> List[Tuple[int, str]]:
    """Return list of (line_no, raw_target) outside fenced code blocks."""
    results: List[Tuple[int, str]] = []
    in_fence = False
    text = md_path.read_text(encoding="utf-8", errors="replace")
    for idx, line in enumerate(text.splitlines(), 1):
        if FENCE_RE.match(line):
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        cleaned = _strip_code_spans(line)
        for rx in (LINK_RE, IMG_LINK_RE):
            for m in rx.finditer(cleaned):
                target = m.group(1).strip()
                # Strip optional markdown title: target "title"
                if ' "' in target:
                    target = target.split(' "', 1)[0].strip()
                elif " '" in target:
                    target = target.split(" '", 1)[0].strip()
                if target.startswith("<") and target.endswith(">"):
                    target = target[1:-1].strip()
                results.append((idx, target))
    return results


def resolve_target(md_path: Path, raw_target: str) -> Tuple[bool, str]:
    """Check whether raw_target exists. Returns (ok, resolved_desc)."""
    if not raw_target:
        return False, "<empty>"
    lower = raw_target.lower()
    if lower.startswith(("http://", "https://", "mailto:", "tel:", "conversation://")):
        return True, raw_target
    if raw_target.startswith("#"):
        return True, raw_target

    # Strip fragment (#L12-L34 or #section) and query
    path_part = raw_target.split("#", 1)[0].split("?", 1)[0]
    if not path_part:
        return True, raw_target

    if lower.startswith("file:///"):
        decoded = unquote(path_part[len("file:///"):])
        # Windows drive path like d:/... -> D:\... on Windows, /mnt/d/... on WSL
        if len(decoded) >= 2 and decoded[1] == ":":
            if os.name == "nt":
                candidate = Path(decoded.replace("/", "\\"))
            else:
                drive = decoded[0].lower()
                rest = decoded[2:].lstrip("/")
                candidate = Path(f"/mnt/{drive}/{rest}")
        else:
            candidate = Path("/" + decoded.lstrip("/"))
        return candidate.exists(), str(candidate)

    decoded_rel = unquote(path_part)
    candidate = (md_path.parent / decoded_rel).resolve()
    return candidate.exists(), str(candidate)


def iter_repo_markdown_files(repo_root: Path, include_parent_bridge: bool = True) -> List[Path]:
    md_files: List[Path] = []
    for root, dirs, files in os.walk(repo_root):
        dirs[:] = [d for d in dirs if d not in EXCLUDED_DIRS]
        for f in sorted(files):
            if f.lower().endswith(".md"):
                md_files.append(Path(root) / f)
    if include_parent_bridge:
        parent_agents = repo_root.parent / "AGENTS.md"
        if parent_agents.is_file():
            md_files.append(parent_agents)
    return md_files


def audit_repo(repo_root: Path, include_parent_bridge: bool = True) -> Tuple[List[str], dict]:
    errors: List[str] = []
    stats = {
        "files_checked": 0,
        "links_checked": 0,
        "broken_links": 0,
        "size_violations": 0,
    }

    md_files = iter_repo_markdown_files(repo_root, include_parent_bridge=include_parent_bridge)
    for md in md_files:
        stats["files_checked"] += 1
        for line_no, target in extract_links(md):
            stats["links_checked"] += 1
            ok, resolved = resolve_target(md, target)
            if not ok:
                stats["broken_links"] += 1
                try:
                    rel = md.relative_to(repo_root.parent)
                except ValueError:
                    rel = md
                errors.append(f"BROKEN LINK: {rel}:{line_no} -> ({target}) [resolved: {resolved}]")

    # Size & presence invariants
    agents_path = repo_root / AGENTS_REL
    if not agents_path.is_file():
        stats["size_violations"] += 1
        errors.append(f"MISSING: {AGENTS_REL}")
    else:
        sz = agents_path.stat().st_size
        if not (AGENTS_MIN_BYTES <= sz <= AGENTS_MAX_BYTES):
            stats["size_violations"] += 1
            errors.append(
                f"SIZE VIOLATION: {AGENTS_REL} is {sz} B (expected {AGENTS_MIN_BYTES}..{AGENTS_MAX_BYTES} B)"
            )

    roadmap_path = repo_root / ROADMAP_REL
    if not roadmap_path.is_file() or roadmap_path.stat().st_size == 0:
        stats["size_violations"] += 1
        errors.append(f"MISSING/EMPTY: {ROADMAP_REL}")

    master_path = repo_root / MASTER_INDEX_REL
    if not master_path.is_file():
        stats["size_violations"] += 1
        errors.append(f"MISSING: {MASTER_INDEX_REL}")
    else:
        msz = master_path.stat().st_size
        if msz >= MASTER_MAX_BYTES:
            stats["size_violations"] += 1
            errors.append(
                f"SIZE VIOLATION: {MASTER_INDEX_REL} is {msz} B (must be < {MASTER_MAX_BYTES} B)"
            )

    specs_dir = repo_root / SPECS_DIR_REL
    if not specs_dir.is_dir():
        stats["size_violations"] += 1
        errors.append(f"MISSING DIR: {SPECS_DIR_REL}")
    else:
        spec_files = sorted(specs_dir.glob("*.md"))
        if not spec_files:
            stats["size_violations"] += 1
            errors.append(f"EMPTY DIR: {SPECS_DIR_REL} has no *.md files")
        for sf in spec_files:
            ssz = sf.stat().st_size
            if ssz >= SPEC_MAX_BYTES:
                stats["size_violations"] += 1
                errors.append(
                    f"SIZE VIOLATION: {sf.relative_to(repo_root)} is {ssz} B (must be < {SPEC_MAX_BYTES} B)"
                )

    return errors, stats


def run_self_test() -> int:
    print("[SELF-TEST] Running fault-injection & positive-control tests...")
    with tempfile.TemporaryDirectory(prefix="dw8_doc_gate_test_") as td:
        root = Path(td)
        repo = root / "repo"
        (repo / "docs" / "specs").mkdir(parents=True)

        # Positive control fixture
        (repo / "AGENTS.md").write_text("# AGENTS\n" + ("a" * 3500) + "\n", encoding="utf-8")
        (repo / "docs" / "PROGRESS_ROADMAP.md").write_text(
            "# Roadmap\n- [Master](Y700_商业上线差距审计与超越级全内容闭环实施方案.md)\n",
            encoding="utf-8",
        )
        valid_spec = repo / "docs" / "specs" / "01_valid.md"
        valid_spec.write_text("# Spec\n- [Back](../PROGRESS_ROADMAP.md#top)\n", encoding="utf-8")
        uri_spec = valid_spec.resolve().as_uri()
        (repo / MASTER_INDEX_REL).write_text(
            f"# Master\n- [Spec](specs/01_valid.md)\n- [FileLink]({uri_spec}#L1-L2)\n"
            f"- [Web](https://example.com/ok)\n- `ignored [fake](no_such_file.md)`\n"
            f"```\n[fenced](also_ignored.md)\n```\n",
            encoding="utf-8",
        )
        (root / "AGENTS.md").write_text("@[Project](repo/AGENTS.md)\n", encoding="utf-8")

        errs, stats = audit_repo(repo, include_parent_bridge=True)
        assert not errs, f"Positive control unexpectedly failed: {errs}"
        assert stats["broken_links"] == 0 and stats["size_violations"] == 0
        print(f"  [PASS] Positive control: {stats['files_checked']} files, {stats['links_checked']} links, 0 errors")

        # Fault 1: Broken relative link
        (repo / "docs" / "PROGRESS_ROADMAP.md").write_text(
            "# Roadmap\n- [Broken](does_not_exist.md)\n", encoding="utf-8"
        )
        errs1, stats1 = audit_repo(repo, include_parent_bridge=True)
        assert stats1["broken_links"] == 1, f"Fault 1 not caught: {errs1}"
        print("  [PASS] Fault injection 1 (broken relative link): caught")

        # Fault 2: Broken file:/// link
        (repo / "docs" / "PROGRESS_ROADMAP.md").write_text(
            f"# Roadmap\n- [BrokenFile]({uri_spec}.missing.md#L1)\n", encoding="utf-8"
        )
        errs2, stats2 = audit_repo(repo, include_parent_bridge=True)
        assert stats2["broken_links"] == 1, f"Fault 2 not caught: {errs2}"
        print("  [PASS] Fault injection 2 (broken file:/// link): caught")
        # Restore valid roadmap
        (repo / "docs" / "PROGRESS_ROADMAP.md").write_text("# Roadmap\n", encoding="utf-8")

        # Fault 3: Oversized spec (> 45 KB) + Oversized AGENTS.md (> 6 KB)
        (repo / "docs" / "specs" / "02_huge.md").write_text("x" * (46 * 1024), encoding="utf-8")
        (repo / "AGENTS.md").write_text("y" * (7 * 1024), encoding="utf-8")
        errs3, stats3 = audit_repo(repo, include_parent_bridge=True)
        assert stats3["size_violations"] == 2, f"Fault 3 not caught (expected 2): {errs3}"
        print("  [PASS] Fault injection 3 (oversized spec & AGENTS.md): caught")

    print("[SELF-TEST] ALL PASSED")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify DW8 docs links and size budgets.")
    parser.add_argument(
        "--repo",
        default=str(Path(__file__).resolve().parents[2]),
        help="Path to dw8-recomp git repo root",
    )
    parser.add_argument("--self-test", action="store_true", help="Run fault-injection & positive self-tests")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    repo_root = Path(args.repo).resolve()
    errors, stats = audit_repo(repo_root, include_parent_bridge=True)
    print(
        f"[DOCS-GATE] checked_files={stats['files_checked']} "
        f"checked_links={stats['links_checked']} "
        f"broken_links={stats['broken_links']} "
        f"size_violations={stats['size_violations']}"
    )
    if errors:
        for e in errors:
            print(f"  [FAIL] {e}")
        return 1
    print("[DOCS-GATE] PASS (0 broken links, all size budgets compliant)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
