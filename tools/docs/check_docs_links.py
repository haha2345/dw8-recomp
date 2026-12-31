#!/usr/bin/env python3
"""
tools/docs/check_docs_links.py

Repository documentation link, anti-entropy, and size-budget gate:
  1. Verifies ZERO broken Markdown links ([text](target)) across repo docs,
     README.md, AGENTS.md, and parent workspace AGENTS.md bridge (when present).
  2. Verifies size & anti-entropy invariants:
     - dw8-recomp/AGENTS.md: 3 KB .. 6 KB (3072 .. 6144 bytes)
     - docs/STAGE_PLAN.md: exists, non-empty, <= 8 KB (8192 bytes)
     - docs/PROGRESS_ROADMAP.md: exists, non-empty, <= 8 KB (8192 bytes)
     - Forbidden zombie directories do NOT exist:
       docs/archive, docs/specs, tools/sim, runtime/sim
  3. Includes --self-test with fault injection and positive controls.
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

AGENTS_REL = Path("AGENTS.md")
STAGE_PLAN_REL = Path("docs/STAGE_PLAN.md")
ROADMAP_REL = Path("docs/PROGRESS_ROADMAP.md")

ZOMBIE_DIRS = (
    Path("docs/archive"),
    Path("docs/specs"),
    Path("tools/sim"),
    Path("runtime/sim"),
)

AGENTS_MIN_BYTES = 3 * 1024
AGENTS_MAX_BYTES = 6 * 1024
DOC_MAX_BYTES = 8 * 1024


def _strip_code_spans(line: str) -> str:
    return re.sub(r"`[^`]*`", "", line)


def extract_links(md_path: Path) -> List[Tuple[int, str]]:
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
                if ' "' in target:
                    target = target.split(' "', 1)[0].strip()
                elif " '" in target:
                    target = target.split(" '", 1)[0].strip()
                if target.startswith("<") and target.endswith(">"):
                    target = target[1:-1].strip()
                results.append((idx, target))
    return results


def resolve_target(md_path: Path, raw_target: str) -> Tuple[bool, str]:
    if not raw_target:
        return False, "<empty>"
    lower = raw_target.lower()
    if lower.startswith(("http://", "https://", "mailto:", "tel:", "conversation://")):
        return True, raw_target
    if raw_target.startswith("#"):
        return True, raw_target

    path_part = raw_target.split("#", 1)[0].split("?", 1)[0]
    if not path_part:
        return True, raw_target

    if lower.startswith("file:///"):
        decoded = unquote(path_part[len("file:///"):])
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
        "zombie_violations": 0,
    }

    for zdir in ZOMBIE_DIRS:
        zp = repo_root / zdir
        if zp.exists():
            stats["zombie_violations"] += 1
            errors.append(f"ZOMBIE DIR FORBIDDEN: {zdir}")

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

    for rel in (STAGE_PLAN_REL, ROADMAP_REL):
        dp = repo_root / rel
        if not dp.is_file() or dp.stat().st_size == 0:
            stats["size_violations"] += 1
            errors.append(f"MISSING/EMPTY: {rel}")
        else:
            dsz = dp.stat().st_size
            if dsz > DOC_MAX_BYTES:
                stats["size_violations"] += 1
                errors.append(f"SIZE VIOLATION: {rel} is {dsz} B (must be <= {DOC_MAX_BYTES} B)")

    return errors, stats


def run_self_test() -> int:
    print("[SELF-TEST] Running fault-injection & positive-control tests...")
    with tempfile.TemporaryDirectory(prefix="dw8_doc_gate_test_") as td:
        root = Path(td)
        repo = root / "repo"
        (repo / "docs").mkdir(parents=True)

        # Positive control fixture
        (repo / "AGENTS.md").write_text("# AGENTS\n" + ("a" * 3500) + "\n", encoding="utf-8")
        plan_file = repo / STAGE_PLAN_REL
        plan_file.write_text(
            f"# Plan\n- [Roadmap](PROGRESS_ROADMAP.md)\n- [Web](https://example.com/ok)\n"
            f"- `ignored [fake](no_such_file.md)`\n```\n[fenced](also_ignored.md)\n```\n",
            encoding="utf-8",
        )
        uri_plan = plan_file.resolve().as_uri()
        (repo / ROADMAP_REL).write_text(
            f"# Roadmap\n- [Plan](STAGE_PLAN.md#top)\n- [FileLink]({uri_plan}#L1)\n",
            encoding="utf-8",
        )
        (root / "AGENTS.md").write_text("@[Project](repo/AGENTS.md)\n", encoding="utf-8")

        errs, stats = audit_repo(repo, include_parent_bridge=True)
        assert not errs, f"Positive control unexpectedly failed: {errs}"
        assert stats["broken_links"] == 0 and stats["size_violations"] == 0 and stats["zombie_violations"] == 0
        print(f"  [PASS] Positive control: {stats['files_checked']} files, {stats['links_checked']} links, 0 errors")

        # Fault 1: Broken relative link
        (repo / ROADMAP_REL).write_text("# Roadmap\n- [Broken](does_not_exist.md)\n", encoding="utf-8")
        errs1, stats1 = audit_repo(repo, include_parent_bridge=True)
        assert stats1["broken_links"] == 1, f"Fault 1 not caught: {errs1}"
        print("  [PASS] Fault injection 1 (broken relative link): caught")

        # Fault 2: Oversized STAGE_PLAN.md (> 8 KiB) + Oversized AGENTS.md (> 6 KiB)
        (repo / STAGE_PLAN_REL).write_text("x" * (9 * 1024), encoding="utf-8")
        (repo / ROADMAP_REL).write_text("# Roadmap\n", encoding="utf-8")
        (repo / "AGENTS.md").write_text("y" * (7 * 1024), encoding="utf-8")
        errs2, stats2 = audit_repo(repo, include_parent_bridge=True)
        assert stats2["size_violations"] == 2, f"Fault 2 not caught (expected 2): {errs2}"
        print("  [PASS] Fault injection 2 (oversized STAGE_PLAN.md & AGENTS.md): caught")

        # Fault 3: Re-appearance of forbidden zombie directory docs/archive/
        (repo / "AGENTS.md").write_text("# AGENTS\n" + ("a" * 3500) + "\n", encoding="utf-8")
        (repo / STAGE_PLAN_REL).write_text("# Plan\n", encoding="utf-8")
        (repo / "docs" / "archive").mkdir(parents=True)
        errs3, stats3 = audit_repo(repo, include_parent_bridge=True)
        assert stats3["zombie_violations"] == 1, f"Fault 3 not caught: {errs3}"
        print("  [PASS] Fault injection 3 (re-appearance of docs/archive/): caught")

    print("[SELF-TEST] ALL PASSED")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify DW8 docs links and anti-entropy size budgets.")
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
        f"size_violations={stats['size_violations']} "
        f"zombie_violations={stats['zombie_violations']}"
    )
    if errors:
        for e in errors:
            print(f"  [FAIL] {e}")
        return 1
    print("[DOCS-GATE] PASS (0 broken links, 0 zombie dirs, all size budgets compliant)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
