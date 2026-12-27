#!/usr/bin/env python3
"""
dw8-recomp/.agents/hooks/safety_guard.py

Cross-platform Antigravity PreToolUse safety guard (pure Python 3 stdlib).
Strictly follows the camelCase protojson PreToolUse contract:
  - Actual `git push` invocations (including `git -C ... push`, chained shell
    commands, and `wsl.exe` / `bash -c` / `powershell -Command` wrappers, while
    ignoring plain strings in commit messages, echo, grep/rg/Select-String)
    -> {"decision": "force_ask", "reason": "..."}
  - Destructive deletions targeting protected DW8 user saves, backups, personal
    signing keystore, canonical game assets, or external sibling repositories
    (while allowing read-only commands and explicit build/tmp/QA sandbox cleanup)
    -> {"decision": "deny", "reason": "..."}
  - Everything else -> {"decision": "allow"}

Run `safety_guard.py --self-test` for built-in fault-injection + positive controls.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from typing import List, Optional, Tuple

# Git global options that consume the next token as their argument
GIT_OPTS_WITH_ARG = {
    "-c",
    "-C",
    "--git-dir",
    "--work-tree",
    "--namespace",
    "--super-prefix",
    "--config-env",
    "--exec-path",
}

# Destructive file/directory removal commands (normalized lowercase basename)
DELETE_COMMANDS = {
    "rm",
    "rm.exe",
    "rmdir",
    "rmdir.exe",
    "unlink",
    "shred",
    "del",
    "erase",
    "rd",
    "remove-item",
    "ri",
    "clear-content",
    "clear-item",
}

# DotNet/PowerShell static delete patterns
DOTNET_DELETE_RE = re.compile(
    r"\[(?:system\.io\.)?(?:directory|file)\]::delete\s*\(([^)]+)\)",
    re.IGNORECASE,
)

# Paths explicitly treated as disposable QA / build / temp sandboxes
SANDBOX_PATH_PATTERNS = [
    re.compile(r"(^|/)tmp/", re.IGNORECASE),
    re.compile(r"(^|/)var/tmp/", re.IGNORECASE),
    re.compile(r"(^|/)qa[_-]?sandbox(/|$)", re.IGNORECASE),
    re.compile(r"(^|/)test[_-]?sandbox(/|$)", re.IGNORECASE),
    re.compile(r"(^|/)scratch(/|$)", re.IGNORECASE),
    re.compile(r"(^|/)dw8-recomp/build/", re.IGNORECASE),
    re.compile(r"^build/", re.IGNORECASE),
    re.compile(r"\$env:temp\b|%temp%", re.IGNORECASE),
]

# Always-protected targets (NEVER allowed to delete, even if mixed with sandbox text)
HARD_PROTECTED_PATTERNS: List[Tuple[str, re.Pattern]] = [
    ("external repo gta4-recomp", re.compile(r"(^|/)gta4-recomp(/|$)", re.IGNORECASE)),
    ("canonical 25.37 GiB DW8 assets (DW8_Canonical)", re.compile(r"(^|/)dw8_canonical(/|$)", re.IGNORECASE)),
    ("permanent personal signing keystore (.dw8_y700_personal.jks)", re.compile(r"\.dw8_y700_personal\.jks", re.IGNORECASE)),
    ("10-slot save backup time machine (DW8_Backups)", re.compile(r"(^|/)dw8_backups(/|$)", re.IGNORECASE)),
    ("tablet DW8 asset & save root (/sdcard/DW8)", re.compile(r"(^|/)sdcard/dw8(/|$)", re.IGNORECASE)),
    ("original PC DW8 assets (wushuang7/DW8)", re.compile(r"(^|/)wushuang7/dw8(/|$)", re.IGNORECASE)),
    ("reference dump/datapack directory", re.compile(r"(^|/)(dw8_rp6_datapack[^/]*|y700_tablet_pack|y700_extra_dump)(/|$)", re.IGNORECASE)),
    ("workspace root wushuang7 or repo root dw8-recomp", re.compile(r"(?:^[a-z]:/baidunetdiskdownload)?/?wushuang7(?:/dw8-recomp)?/?$", re.IGNORECASE)),
    ("repo root dw8-recomp", re.compile(r"^\.?/?dw8-recomp/?$", re.IGNORECASE)),
]

# Save-file patterns (protected unless explicitly inside an isolated QA/tmp/build sandbox)
SAVE_PROTECTED_PATTERNS: List[Tuple[str, re.Pattern]] = [
    ("user save directory (dw8_save / TecmoKoei)", re.compile(r"(^|/)(dw8_save|tecmokoei)(/|$)", re.IGNORECASE)),
    ("user save file (save.dat / inputmap / dw8_achievements.ini)", re.compile(r"(^|/)(save\.dat|inputmap[^/]*\.dat|dw8_achievements\.ini)$", re.IGNORECASE)),
    ("app diagnostics/save storage (com.dw8recomp/files)", re.compile(r"com\.dw8recomp/files(/|$)", re.IGNORECASE)),
]


def _normalize_path_token(tok: str) -> str:
    s = tok.strip().strip('"').strip("'").replace("\\", "/")
    while "//" in s:
        s = s.replace("//", "/")
    return s


def _strip_outer_quotes(tok: str) -> str:
    if len(tok) >= 2 and tok[0] == tok[-1] and tok[0] in ("'", '"'):
        return tok[1:-1]
    return tok


def _split_command_segments(cmdline: str) -> List[str]:
    """Split shell command string on unquoted newlines, ;, &&, ||, |."""
    segments: List[str] = []
    buf: List[str] = []
    in_single = False
    in_double = False
    i = 0
    n = len(cmdline)
    while i < n:
        ch = cmdline[i]
        if ch == "\\" and in_double and i + 1 < n and cmdline[i + 1] in ('"', "\\"):
            buf.append(ch)
            buf.append(cmdline[i + 1])
            i += 2
            continue
        if ch == "'" and not in_double:
            in_single = not in_single
            buf.append(ch)
            i += 1
            continue
        if ch == '"' and not in_single:
            in_double = not in_double
            buf.append(ch)
            i += 1
            continue
        if not in_single and not in_double:
            # Unquoted `#` at start of line or after whitespace starts a comment until newline
            if ch == "#" and (not buf or buf[-1].isspace()):
                while i < n and cmdline[i] not in ("\n", "\r"):
                    i += 1
                continue
            if ch in ("\n", "\r", ";"):
                seg = "".join(buf).strip()
                if seg:
                    segments.append(seg)
                buf = []
                i += 1
                continue
            if ch in ("&", "|"):
                # Handle &&, ||, | (but preserve PowerShell call operator `& cmd` at start of segment)
                if ch == "&" and (i + 1 < n and cmdline[i + 1] == "&"):
                    seg = "".join(buf).strip()
                    if seg:
                        segments.append(seg)
                    buf = []
                    i += 2
                    continue
                if ch == "|":
                    seg = "".join(buf).strip()
                    if seg:
                        segments.append(seg)
                    buf = []
                    i += 2 if (i + 1 < n and cmdline[i + 1] == "|") else 1
                    continue
        buf.append(ch)
        i += 1
    tail = "".join(buf).strip()
    if tail:
        segments.append(tail)
    return segments


def _tokenize_segment(seg: str) -> List[str]:
    """Quote-aware whitespace tokenizer that preserves Windows backslashes."""
    tokens: List[str] = []
    buf: List[str] = []
    in_single = False
    in_double = False
    i = 0
    n = len(seg)
    while i < n:
        ch = seg[i]
        if ch == "\\" and in_double and i + 1 < n and cmdline_esc_char(seg[i + 1]):
            buf.append(seg[i + 1])
            i += 2
            continue
        if ch == "'" and not in_double:
            in_single = not in_single
            buf.append(ch)
            i += 1
            continue
        if ch == '"' and not in_single:
            in_double = not in_double
            buf.append(ch)
            i += 1
            continue
        if not in_single and not in_double and ch.isspace():
            if buf:
                tokens.append("".join(buf))
                buf = []
            i += 1
            continue
        buf.append(ch)
        i += 1
    if buf:
        tokens.append("".join(buf))
    return tokens


def cmdline_esc_char(ch: str) -> bool:
    return ch in ('"',)


def _basename_lower(tok: str) -> str:
    clean = _strip_outer_quotes(tok).replace("\\", "/")
    return clean.rsplit("/", 1)[-1].lower()


def _unwrap_segment_commands(tokens: List[str]) -> List[List[str]]:
    """
    Return the effective command token lists represented by `tokens`,
    recursively unwrapping env assignments, PowerShell `&`, `wsl`, `adb shell`,
    and `bash -c` / `sh -c` / `cmd /c` / `powershell -Command`.
    """
    if not tokens:
        return []

    idx = 0
    # Strip leading PowerShell call operator `&` or `sudo` or env vars `KEY=VAL`
    while idx < len(tokens):
        t = tokens[idx]
        if t in ("&", "sudo", "command", "nohup"):
            idx += 1
            continue
        if re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", t):
            idx += 1
            continue
        break
    tokens = tokens[idx:]
    if not tokens:
        return []

    cmd = _basename_lower(tokens[0])

    # Unwrap wsl / wsl.exe
    if cmd in ("wsl", "wsl.exe"):
        i = 1
        while i < len(tokens):
            t = tokens[i].lower()
            if t in ("-d", "--distribution", "-u", "--user", "--cd"):
                i += 2
                continue
            if t in ("--", "-e", "--exec"):
                i += 1
                break
            if t.startswith("-"):
                i += 1
                continue
            break
        inner = tokens[i:]
        if inner:
            return _unwrap_segment_commands(inner)
        return []

    # Unwrap adb [-s serial] shell <inner...>
    if cmd in ("adb", "adb.exe"):
        i = 1
        while i < len(tokens):
            t = tokens[i].lower()
            if t in ("-s", "-t", "-H", "-P"):
                i += 2
                continue
            if t.startswith("-"):
                i += 1
                continue
            if t == "shell":
                rest = tokens[i + 1 :]
                if not rest:
                    return []
                if len(rest) == 1:
                    inner_str = _strip_outer_quotes(rest[0])
                    out: List[List[str]] = []
                    for sub in _split_command_segments(inner_str):
                        out.extend(_unwrap_segment_commands(_tokenize_segment(sub)))
                    return out
                # Re-join unquoted args or pass directly
                joined = " ".join(_strip_outer_quotes(x) for x in rest)
                out = []
                for sub in _split_command_segments(joined):
                    out.extend(_unwrap_segment_commands(_tokenize_segment(sub)))
                return out
            break
        return [tokens]

    # Unwrap bash/sh -c / -lc "..."
    if cmd in ("bash", "bash.exe", "sh", "sh.exe", "zsh"):
        i = 1
        while i < len(tokens):
            t = tokens[i]
            if re.match(r"^-[a-zA-Z]*c$", t) and i + 1 < len(tokens):
                inner_str = _strip_outer_quotes(tokens[i + 1])
                out = []
                for sub in _split_command_segments(inner_str):
                    out.extend(_unwrap_segment_commands(_tokenize_segment(sub)))
                return out
            i += 1
        return [tokens]

    # Unwrap cmd /c "..." or powershell -Command "..."
    if cmd in ("cmd", "cmd.exe"):
        for i, t in enumerate(tokens[1:], 1):
            if t.lower() in ("/c", "/k") and i + 1 < len(tokens):
                inner_str = " ".join(_strip_outer_quotes(x) for x in tokens[i + 1 :])
                out = []
                for sub in _split_command_segments(inner_str):
                    out.extend(_unwrap_segment_commands(_tokenize_segment(sub)))
                return out
        return [tokens]

    if cmd in ("powershell", "powershell.exe", "pwsh", "pwsh.exe"):
        for i, t in enumerate(tokens[1:], 1):
            if t.lower() in ("-c", "-command", "-encodedcommand") and i + 1 < len(tokens):
                if t.lower() == "-encodedcommand":
                    return [tokens]
                inner_str = _strip_outer_quotes(tokens[i + 1])
                out = []
                for sub in _split_command_segments(inner_str):
                    out.extend(_unwrap_segment_commands(_tokenize_segment(sub)))
                return out
        return [tokens]

    return [tokens]


def _is_git_push(tokens: List[str]) -> bool:
    if not tokens:
        return False
    cmd = _basename_lower(tokens[0])
    if cmd not in ("git", "git.exe"):
        return False
    i = 1
    while i < len(tokens):
        t = _strip_outer_quotes(tokens[i])
        if t == "--":
            return False
        if t in GIT_OPTS_WITH_ARG:
            i += 2
            continue
        if any(t.startswith(opt + "=") for opt in GIT_OPTS_WITH_ARG if opt.startswith("--")):
            i += 1
            continue
        if t.startswith("-"):
            i += 1
            continue
        return t.lower() == "push"
    return False


def _is_sandbox_path(norm_path: str) -> bool:
    return any(p.search(norm_path) for p in SANDBOX_PATH_PATTERNS)


def _match_protected_target(raw_arg: str) -> Optional[str]:
    norm = _normalize_path_token(raw_arg)
    if not norm:
        return None
    for label, rx in HARD_PROTECTED_PATTERNS:
        if rx.search(norm):
            return f"{label} ({raw_arg})"
    if not _is_sandbox_path(norm):
        for label, rx in SAVE_PROTECTED_PATTERNS:
            if rx.search(norm):
                return f"{label} ({raw_arg})"
    return None


def _check_destructive_delete(tokens: List[str], raw_segment: str) -> Optional[str]:
    if not tokens:
        return None
    cmd = _basename_lower(tokens[0])

    # Check [System.IO.Directory]::Delete(...) / [System.IO.File]::Delete(...)
    for m in DOTNET_DELETE_RE.finditer(raw_segment):
        first_arg = m.group(1).split(",", 1)[0].strip()
        hit = _match_protected_target(first_arg)
        if hit:
            return f"Blocked destructive .NET delete on protected target: {hit}"

    # Check `find <path> ... -delete`
    if cmd in ("find", "find.exe"):
        lows = [_strip_outer_quotes(t).lower() for t in tokens[1:]]
        if "-delete" in lows:
            for t in tokens[1:]:
                clean = _strip_outer_quotes(t)
                if clean.startswith("-"):
                    break
                hit = _match_protected_target(clean)
                if hit:
                    return f"Blocked `find -delete` on protected target: {hit}"
        return None

    if cmd not in DELETE_COMMANDS:
        return None

    # Inspect target path arguments (handle PowerShell `-Path` / `-LiteralPath` and positional args)
    i = 1
    while i < len(tokens):
        raw = tokens[i]
        clean = _strip_outer_quotes(raw)
        low = clean.lower()
        if low in ("-path", "-literalpath") and i + 1 < len(tokens):
            hit = _match_protected_target(tokens[i + 1])
            if hit:
                return f"Blocked destructive `{tokens[0]}` on protected target: {hit}"
            i += 2
            continue
        if low.startswith(("-path:", "-literalpath:")):
            val = clean.split(":", 1)[1]
            hit = _match_protected_target(val)
            if hit:
                return f"Blocked destructive `{tokens[0]}` on protected target: {hit}"
            i += 1
            continue
        if clean.startswith("-") or (cmd in ("del", "erase", "rd", "rmdir") and clean.startswith("/")):
            i += 1
            continue
        hit = _match_protected_target(clean)
        if hit:
            return f"Blocked destructive `{tokens[0]}` on protected target: {hit}"
        i += 1
    return None


def evaluate_command(command_line: str) -> dict:
    """
    Evaluate a shell command line and return a strict camelCase protojson dict:
      {"decision": "allow" | "force_ask" | "deny", "reason": "..."}
    Priority: deny > force_ask > allow.
    """
    if not command_line or not command_line.strip():
        return {"decision": "allow"}

    force_ask_reason: Optional[str] = None

    for seg in _split_command_segments(command_line):
        # Skip pure PowerShell/bash comment lines
        if seg.lstrip().startswith("#"):
            continue
        raw_tokens = _tokenize_segment(seg)
        for eff_tokens in _unwrap_segment_commands(raw_tokens):
            deny_reason = _check_destructive_delete(eff_tokens, seg)
            if deny_reason:
                return {"decision": "deny", "reason": deny_reason}
            if force_ask_reason is None and _is_git_push(eff_tokens):
                force_ask_reason = (
                    "Detected `git push` invocation. Pushing to remote requires explicit "
                    "user confirmation per global & project safety policy."
                )

    if force_ask_reason:
        return {"decision": "force_ask", "reason": force_ask_reason}
    return {"decision": "allow"}


def handle_hook_payload(payload: dict) -> dict:
    tool_call = payload.get("toolCall") or {}
    tool_name = str(tool_call.get("name") or "").lower()
    if tool_name and tool_name != "run_command":
        return {"decision": "allow"}
    args = tool_call.get("args") or {}
    cmdline = args.get("CommandLine") or args.get("commandLine") or args.get("command") or ""
    return evaluate_command(str(cmdline))


def run_self_test() -> int:
    print("[SELF-TEST] Running fault-injection & positive-control suites...")

    # --- Fault injection: MUST return force_ask ---
    must_force_ask = [
        "git push",
        "git push origin y700-phase-a",
        "git -C d:\\BaiduNetdiskDownload\\wushuang7\\dw8-recomp push --force",
        'cd dw8-recomp; git add .; git commit -m "ok"; git push origin main',
        'wsl.exe -d Ubuntu-24.04 -- bash -c "cd ~/workspace/dw8-recomp && git push"',
        "wsl -d Ubuntu-24.04 -- git -C ~/workspace/dw8-recomp push",
        '& git.exe -c user.name="test" push origin HEAD',
    ]
    for cmd in must_force_ask:
        res = evaluate_command(cmd)
        assert res.get("decision") == "force_ask", f"Expected force_ask for {cmd!r}, got {res}"
        assert set(res.keys()) <= {"decision", "reason"}
    print(f"  [PASS] git push fault injection: {len(must_force_ask)}/{len(must_force_ask)} intercepted (force_ask)")

    # --- Fault injection: MUST return deny ---
    must_deny = [
        "rm -rf ~/workspace/DW8_Canonical",
        "wsl.exe -d Ubuntu-24.04 -- rm -rf /home/xx/workspace/DW8_Canonical",
        "Remove-Item -Recurse -Force D:\\BaiduNetdiskDownload\\wushuang7\\DW8",
        "Remove-Item -LiteralPath 'D:\\BaiduNetdiskDownload\\gta4-recomp' -Recurse -Force",
        "rm -f ~/.dw8_y700_personal.jks",
        "adb shell rm -rf /sdcard/DW8_Backups/saves",
        "adb -s XYZ shell \"rm -rf /sdcard/DW8/dw8_save\"",
        "del /f /q save.dat",
        "rd /s /q D:\\BaiduNetdiskDownload\\wushuang7\\DW8_RP6_DataPack_v1.0.0",
        "Remove-Item -Recurse D:\\BaiduNetdiskDownload\\wushuang7\\dw8-recomp",
        'wsl.exe -d Ubuntu-24.04 -- bash -c "find ~/workspace/DW8_Canonical -delete"',
        # Priority test: deny beats force_ask when both appear
        "rm -rf ~/workspace/DW8_Canonical; git push origin main",
    ]
    for cmd in must_deny:
        res = evaluate_command(cmd)
        assert res.get("decision") == "deny", f"Expected deny for {cmd!r}, got {res}"
        assert set(res.keys()) <= {"decision", "reason"}
    print(f"  [PASS] protected-data delete fault injection: {len(must_deny)}/{len(must_deny)} blocked (deny)")

    # --- Positive controls: MUST return allow (0 false positives) ---
    must_allow = [
        'git -C dw8-recomp commit -m "chore: guard git push with force_ask and protect DW8_Canonical"',
        'Select-String -Path AGENTS.md -Pattern "git push|DW8_Canonical"',
        'wsl.exe -d Ubuntu-24.04 -- grep -rn "git push" ~/workspace/dw8-recomp/docs',
        'Write-Output "Never run git push or rm -rf ~/workspace/DW8_Canonical"',
        "git -C dw8-recomp status -sb",
        "git -C dw8-recomp log --oneline -n 20",
        "Get-ChildItem D:\\BaiduNetdiskDownload\\wushuang7\\DW8",
        "ls -la ~/workspace/DW8_Canonical ~/.dw8_y700_personal.jks",
        # Allowed QA sandbox / build / tmp cleanup
        "rm -rf ~/workspace/dw8-recomp/build/host_pc/y700_matrix_out",
        "Remove-Item -Recurse -Force dw8-recomp\\build\\qa_sandbox\\dw8_save",
        "rm -rf /tmp/dw8_qa_sandbox/save.dat",
        "rm -rf build/tmp_test",
        "# comment: git push && rm -rf ~/workspace/DW8_Canonical",
    ]
    for cmd in must_allow:
        res = evaluate_command(cmd)
        assert res.get("decision") == "allow", f"False positive on {cmd!r}: got {res}"
        assert set(res.keys()) <= {"decision", "reason"}
    print(f"  [PASS] positive controls (read-only / strings / QA sandbox cleanup): {len(must_allow)}/{len(must_allow)} allowed")

    # --- Protojson envelope check ---
    env_res = handle_hook_payload(
        {
            "conversationId": "test-conv",
            "hookEventName": "PreToolUse",
            "toolCall": {"id": "t1", "name": "read_file", "args": {"Path": "AGENTS.md"}},
        }
    )
    assert env_res == {"decision": "allow"}
    print("  [PASS] non-run_command envelope check: allowed")
    print("[SELF-TEST] ALL PASSED")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Antigravity PreToolUse safety guard for dw8-recomp.")
    parser.add_argument("--self-test", action="store_true", help="Run built-in self-tests")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    raw = sys.stdin.read()
    if not raw.strip():
        print(json.dumps({"decision": "allow"}))
        return 0
    try:
        payload = json.loads(raw)
    except json.JSONDecodeError:
        # Malformed hook input: fail open cleanly with valid protojson
        print(json.dumps({"decision": "allow"}))
        return 0

    result = handle_hook_payload(payload if isinstance(payload, dict) else {})
    print(json.dumps(result, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
