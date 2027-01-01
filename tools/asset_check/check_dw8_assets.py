#!/usr/bin/env python3
"""Pre-flight hard-fail gate for D-01 Option B (full 25.37 GiB DW8XLCE dataset)."""
import json
import os
import struct
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

EXPECTED_CORE_SIZES = {
    "Launch.exe": 7_347_648,
    "LINKDATA.IDX": 1_306_464,
    "LINKDATA0.BIN": 2_030_114_304,
    "LINKDATA1.BIN": 2_040_569_344,
    "LINKDATA2.BIN": 1_823_848_192,
    "LINKDATA3.BIN": 1_243_733_760,
}

EXPECTED_DLC_SIZES = {
    "DW8_DLC_00.dpk": 3_768_513_088,
    "DW8_DLC_01.dpk": 3_799_649_920,
    "DW8_DLC_02.dpk": 3_799_066_496,
    "DW8_DLC_03.dpk": 873_718_912,
}

EXPECTED_HBIN_NAMES = {f"H{i:05d}.bin" for i in range(48) if i != 35}
EXPECTED_HBIN_TOTAL_BYTES = 5_582_332_871
EXPECTED_DLC_TOTAL_BYTES = 12_240_948_416

DPK_MAGIC = b"DW8DPK01"
DPK_VERSION = 1
DPK_HEADER_FMT = "<8sIIQQ"
DPK_HEADER_SIZE = struct.calcsize(DPK_HEADER_FMT)
DPK_TOC_FMT = "<48sQQ"
DPK_TOC_SIZE = struct.calcsize(DPK_TOC_FMT)
DPK_MAX_PARTS = 16
CANONICAL_DPK_NAMES = {f"DW8_DLC_{i:02d}.dpk" for i in range(DPK_MAX_PARTS)}
SKIP_TOP_LEVEL_DIRS = {"build", "dw8_save", "{PREWARM_SAVE_DIR}", ".git"}
SAMPLE_CAP = 20

ERROR_CLASSES = (
    "loose_case_collisions",
    "loose_bad_path_chars",
    "dpk_filename_noncanonical",
    "dpk_corrupt_headers",
    "dpk_toc_noncanonical",
    "dpk_toc_unsorted",
    "dpk_intra_collisions",
    "dpk_payload_bounds_errors",
    "dpk_cross_collisions",
    "loose_dpk_shadow_collisions",
)


def _align_up(value: int, align: int = 64) -> int:
    return (value + align - 1) & ~(align - 1)


def _ascii_lower(text: str) -> str:
    return "".join(chr(ord(c) + 32) if "A" <= c <= "Z" else c for c in text)


def _normalize_rel_for_collision(rel_b: bytes) -> str:
    s = rel_b.decode("ascii", errors="replace").replace("\\", "/")
    while "//" in s:
        s = s.replace("//", "/")
    s = s.strip("/")
    return _ascii_lower(s)


def _has_bad_path_char(name: str) -> bool:
    for ch in name:
        code = ord(ch)
        if ch == "\\" or code < 0x20 or code >= 0x7F:
            return True
    return False


def _is_canonical_dlc_rel(rel_norm: str) -> bool:
    parts = rel_norm.split("/")
    if len(parts) != 2:
        return False
    top, name = parts
    if top not in ("res", "res_emp"):
        return False
    return name.endswith(".bin") and (name.startswith("d") or name.startswith("3"))


def _sample_windows(sz: int) -> List[Tuple[int, int]]:
    if sz <= 49152:
        return [(0, sz)] if sz > 0 else []
    mid_start = sz // 2 - 8192
    return [
        (0, 16384),
        (mid_start, 16384),
        (sz - 16384, 16384),
    ]


def scan_asset_case_and_collisions(
    game_dir: Path,
    forbid_loose_dpk_mirrors: bool = False,
) -> Tuple[dict, List[str]]:
    counts: Dict[str, int] = {k: 0 for k in ERROR_CLASSES}
    samples: Dict[str, List[str]] = {k: [] for k in ERROR_CLASSES}
    errors: List[str] = []

    def record(key: str, message: str) -> None:
        counts[key] += 1
        bucket = samples[key]
        if len(bucket) < SAMPLE_CAP:
            bucket.append(message)

    loose_files_scanned = 0
    loose_dirs_scanned = 0
    dpk_parts_scanned = 0
    dpk_entries_scanned = 0
    loose_dpk_identical_mirrors = 0
    loose_rel_lower_map: Dict[str, Tuple[str, int]] = {}
    discovered_dpks: List[Tuple[str, Path]] = []

    if game_dir.is_dir():
        stack: List[Tuple[str, str]] = [(str(game_dir), "")]
        while stack:
            cur_path, rel_dir = stack.pop()
            try:
                with os.scandir(cur_path) as it:
                    entries = sorted(it, key=lambda e: e.name)
            except OSError as exc:
                record("loose_bad_path_chars", f"LOOSE_DIR_UNREADABLE {rel_dir or '.'!r}: {exc}")
                continue

            seen_in_dir: Dict[str, str] = {}
            rel_dir_lower = _ascii_lower(rel_dir) if rel_dir else ""
            for entry in entries:
                name = entry.name
                is_symlink = entry.is_symlink()
                try:
                    is_dir = entry.is_dir(follow_symlinks=False)
                except OSError:
                    is_dir = False

                if rel_dir == "" and is_dir and name in SKIP_TOP_LEVEL_DIRS:
                    continue

                rel_path = f"{rel_dir}/{name}" if rel_dir else name
                low_name = _ascii_lower(name)

                if _has_bad_path_char(name):
                    record("loose_bad_path_chars", f"LOOSE_BAD_PATH_CHAR {rel_path!r}")

                if low_name in seen_in_dir:
                    record(
                        "loose_case_collisions",
                        f"LOOSE_CASE_COLLISION {seen_in_dir[low_name]!r} vs {rel_path!r}",
                    )
                else:
                    seen_in_dir[low_name] = rel_path

                if is_dir:
                    loose_dirs_scanned += 1
                    stack.append((entry.path, rel_path))
                    continue

                # Skip broken symlinks safely without failing stat/open.
                if is_symlink and not os.path.exists(entry.path):
                    continue

                try:
                    is_file = entry.is_file(follow_symlinks=True)
                except OSError:
                    continue
                if not is_file:
                    continue

                loose_files_scanned += 1
                if rel_dir == "" and low_name.endswith(".dpk"):
                    discovered_dpks.append((name, Path(entry.path)))
                    continue
                if rel_dir == "" and low_name.endswith(".log"):
                    continue

                rel_lower = f"{rel_dir_lower}/{low_name}" if rel_dir_lower else low_name
                if rel_lower not in loose_rel_lower_map:
                    try:
                        loose_size = entry.stat(follow_symlinks=True).st_size
                    except OSError:
                        continue
                    loose_rel_lower_map[rel_lower] = (rel_path, loose_size)

    discovered_dpks.sort(key=lambda item: item[0])
    dpk_seen_paths: Dict[str, Tuple[str, str]] = {}

    for dpk_name, dpk_path in discovered_dpks:
        dpk_parts_scanned += 1
        if dpk_name not in CANONICAL_DPK_NAMES:
            record(
                "dpk_filename_noncanonical",
                f"DPK_FILENAME_NONCANONICAL {dpk_name!r}",
            )

        try:
            file_size = dpk_path.stat().st_size
        except OSError as exc:
            record("dpk_corrupt_headers", f"DPK_CORRUPT_HEADER {dpk_name}: stat failed: {exc}")
            continue

        if file_size < DPK_HEADER_SIZE:
            record(
                "dpk_corrupt_headers",
                f"DPK_CORRUPT_HEADER {dpk_name}: file_size={file_size} < {DPK_HEADER_SIZE}",
            )
            continue

        try:
            with dpk_path.open("rb") as f:
                header_bytes = f.read(DPK_HEADER_SIZE)
                magic, version, count, toc_off, data_off = struct.unpack(DPK_HEADER_FMT, header_bytes)
                expected_data_off = _align_up(DPK_HEADER_SIZE + count * DPK_TOC_SIZE, 64)
                if (
                    magic != DPK_MAGIC
                    or version != DPK_VERSION
                    or toc_off != DPK_HEADER_SIZE
                    or data_off != expected_data_off
                    or data_off > file_size
                ):
                    record(
                        "dpk_corrupt_headers",
                        f"DPK_CORRUPT_HEADER {dpk_name}: magic={magic!r} version={version} "
                        f"count={count} toc_off={toc_off} data_off={data_off} "
                        f"expected_data_off={expected_data_off} file_size={file_size}",
                    )
                    continue
                f.seek(toc_off)
                toc_bytes = f.read(count * DPK_TOC_SIZE)
                if len(toc_bytes) != count * DPK_TOC_SIZE:
                    record(
                        "dpk_corrupt_headers",
                        f"DPK_CORRUPT_HEADER {dpk_name}: truncated TOC got={len(toc_bytes)} expected={count * DPK_TOC_SIZE}",
                    )
                    continue

                prev_rel_bytes: Optional[bytes] = None
                intra_seen: Dict[str, str] = {}
                intervals: List[Tuple[int, int, int, str]] = []
                pending_mirrors: List[Tuple[int, int, int, str, str, str, int]] = []

                for i in range(count):
                    dpk_entries_scanned += 1
                    raw_rel, off, sz = struct.unpack_from(DPK_TOC_FMT, toc_bytes, i * DPK_TOC_SIZE)
                    nul = raw_rel.find(b"\x00")
                    reasons: List[str] = []
                    if nul < 0:
                        reasons.append("missing_nul")
                        rel_b = raw_rel
                    else:
                        rel_b = raw_rel[:nul]
                        if any(b != 0 for b in raw_rel[nul + 1 :]):
                            reasons.append("nonzero_after_nul")

                    rel_str = rel_b.decode("ascii", errors="replace")
                    if len(rel_b) == 0:
                        reasons.append("empty_path")
                    else:
                        if any(b < 0x20 or b >= 0x7F for b in rel_b):
                            reasons.append("non_ascii_or_ctrl")
                        if any(0x41 <= b <= 0x5A for b in rel_b):
                            reasons.append("uppercase_ascii")
                        if b"\\" in rel_b:
                            reasons.append("backslash")
                        if rel_str.startswith("/") or rel_str.endswith("/"):
                            reasons.append("leading_or_trailing_slash")
                        if "//" in rel_str:
                            reasons.append("double_slash")
                        if any(seg in (".", "..") for seg in rel_str.split("/")):
                            reasons.append("dot_segment")

                    if reasons:
                        record(
                            "dpk_toc_noncanonical",
                            f"DPK_TOC_NONCANONICAL {dpk_name}[{i}] {rel_b!r}: {','.join(reasons)}",
                        )

                    if prev_rel_bytes is not None and rel_b < prev_rel_bytes:
                        record(
                            "dpk_toc_unsorted",
                            f"DPK_TOC_UNSORTED {dpk_name}[{i}] {rel_b!r} < prev {prev_rel_bytes!r}",
                        )
                    prev_rel_bytes = rel_b

                    rel_norm = _normalize_rel_for_collision(rel_b)
                    tag = f"{dpk_name}[{i}]:{rel_str}"

                    if rel_norm in intra_seen:
                        record(
                            "dpk_intra_collisions",
                            f"DPK_INTRA_COLLISION {dpk_name}[{i}] {rel_str!r} collides with {intra_seen[rel_norm]}",
                        )
                    else:
                        intra_seen[rel_norm] = tag

                    if rel_norm in dpk_seen_paths:
                        prev_part, prev_tag = dpk_seen_paths[rel_norm]
                        if prev_part != dpk_name:
                            record(
                                "dpk_cross_collisions",
                                f"DPK_CROSS_COLLISION {dpk_name}[{i}] {rel_str!r} collides with {prev_tag}",
                            )
                    else:
                        dpk_seen_paths[rel_norm] = (dpk_name, tag)

                    if rel_norm in loose_rel_lower_map:
                        loose_rel, loose_size = loose_rel_lower_map[rel_norm]
                        pending_mirrors.append((off, sz, i, rel_str, rel_norm, loose_rel, loose_size))

                    if off < data_off or (off % 64) != 0 or off + sz > file_size:
                        record(
                            "dpk_payload_bounds_errors",
                            f"DPK_PAYLOAD_BOUNDS {dpk_name}[{i}] {rel_str!r}: off={off} size={sz} "
                            f"data_off={data_off} file_size={file_size}",
                        )
                    if sz > 0:
                        intervals.append((off, off + sz, i, rel_str))

                if pending_mirrors:
                    pending_mirrors.sort(key=lambda item: item[0])
                    for off, sz, i, rel_str, rel_norm, loose_rel, loose_size in pending_mirrors:
                        if forbid_loose_dpk_mirrors:
                            record(
                                "loose_dpk_shadow_collisions",
                                f"LOOSE_DPK_SHADOW_COLLISION {dpk_name}[{i}] {rel_str!r} "
                                f"shadows loose {loose_rel!r} (forbid_loose_dpk_mirrors=True)",
                            )
                            continue
                        if not _is_canonical_dlc_rel(rel_norm):
                            record(
                                "loose_dpk_shadow_collisions",
                                f"LOOSE_DPK_SHADOW_COLLISION {dpk_name}[{i}] {rel_str!r} "
                                f"shadows non-DLC loose {loose_rel!r}",
                            )
                            continue
                        if loose_size != sz:
                            record(
                                "loose_dpk_shadow_collisions",
                                f"LOOSE_DPK_SHADOW_MISMATCH {dpk_name}[{i}] {rel_str!r} "
                                f"size dpk={sz} != loose {loose_rel!r} size={loose_size}",
                            )
                            continue
                        if off < data_off or (off % 64) != 0 or off + sz > file_size:
                            record(
                                "loose_dpk_shadow_collisions",
                                f"LOOSE_DPK_SHADOW_MISMATCH {dpk_name}[{i}] {rel_str!r} "
                                f"invalid bounds off={off} size={sz} data_off={data_off} file_size={file_size}",
                            )
                            continue

                        loose_path = game_dir / loose_rel
                        mismatch_reason: Optional[str] = None
                        try:
                            with loose_path.open("rb") as lf:
                                for win_off, win_len in _sample_windows(sz):
                                    f.seek(off + win_off)
                                    dpk_chunk = f.read(win_len)
                                    lf.seek(win_off)
                                    loose_chunk = lf.read(win_len)
                                    if (
                                        len(dpk_chunk) != win_len
                                        or len(loose_chunk) != win_len
                                        or dpk_chunk != loose_chunk
                                    ):
                                        mismatch_reason = (
                                            f"content mismatch at window [{win_off},{win_off + win_len})"
                                        )
                                        break
                        except OSError as exc:
                            mismatch_reason = f"read failed: {exc}"

                        if mismatch_reason is not None:
                            record(
                                "loose_dpk_shadow_collisions",
                                f"LOOSE_DPK_SHADOW_MISMATCH {dpk_name}[{i}] {rel_str!r} "
                                f"vs loose {loose_rel!r}: {mismatch_reason}",
                            )
                        else:
                            loose_dpk_identical_mirrors += 1
        except OSError as exc:
            record("dpk_corrupt_headers", f"DPK_CORRUPT_HEADER {dpk_name}: read failed: {exc}")
            continue

        intervals.sort(key=lambda item: (item[0], item[1]))
        prev_end = -1
        prev_info: Optional[Tuple[int, int, int, str]] = None
        for start, end, idx, rstr in intervals:
            if prev_info is not None and start < prev_end:
                p_idx, p_start, p_end, p_rstr = prev_info
                record(
                    "dpk_payload_bounds_errors",
                    f"DPK_PAYLOAD_BOUNDS {dpk_name}[{idx}] {rstr!r} [{start},{end}) "
                    f"overlaps [{p_idx}] {p_rstr!r} [{p_start},{p_end})",
                )
            if end > prev_end:
                prev_end = end
                prev_info = (idx, start, end, rstr)

    for key in ERROR_CLASSES:
        cnt = counts[key]
        if cnt:
            errors.extend(samples[key])
            if cnt > len(samples[key]):
                errors.append(f"... ({cnt - len(samples[key])} more {key})")

    case_scan = {
        "loose_files_scanned": loose_files_scanned,
        "loose_dirs_scanned": loose_dirs_scanned,
        "dpk_parts_scanned": dpk_parts_scanned,
        "dpk_entries_scanned": dpk_entries_scanned,
        "loose_dpk_identical_mirrors": loose_dpk_identical_mirrors,
        **counts,
        "samples": {k: v for k, v in samples.items() if v},
    }
    return case_scan, errors


def verify_assets(
    game_dir: Path,
    out_json: Path,
    allow_sd_fallback: bool = False,
    forbid_loose_dpk_mirrors: bool = False,
) -> int:
    errors = []
    if allow_sd_fallback:
        errors.append("FORBIDDEN: --allow-sd-fallback is prohibited under D-01 Option B")

    for name, want_size in EXPECTED_CORE_SIZES.items():
        p = game_dir / name
        if not p.is_file() or p.stat().st_size != want_size:
            got = p.stat().st_size if p.is_file() else -1
            errors.append(f"CORE_MISMATCH {name}: got={got}, expected={want_size}")

    res_dir = game_dir / "RES"
    found_hbin = {}
    if res_dir.is_dir():
        for name in sorted(EXPECTED_HBIN_NAMES):
            hp = res_dir / name
            if hp.is_file() and hp.stat().st_size > 0:
                found_hbin[name] = hp.stat().st_size
    else:
        errors.append("MISSING_DIR RES")

    missing_hbin = sorted(EXPECTED_HBIN_NAMES - set(found_hbin.keys()))
    hbin_total = sum(found_hbin.values())
    if missing_hbin:
        errors.append(f"MISSING_HBIN count={len(missing_hbin)} sample={missing_hbin[:5]}")
    if hbin_total != EXPECTED_HBIN_TOTAL_BYTES:
        errors.append(f"HBIN_TOTAL_MISMATCH got={hbin_total}, expected={EXPECTED_HBIN_TOTAL_BYTES}")

    dlc_total = 0
    dlc_count = 0
    for name, want_size in EXPECTED_DLC_SIZES.items():
        dp = game_dir / name
        if not dp.is_file() or dp.stat().st_size != want_size:
            got = dp.stat().st_size if dp.is_file() else -1
            errors.append(f"DLC_MISMATCH {name}: got={got}, expected={want_size}")
        else:
            dlc_total += dp.stat().st_size
            dlc_count += 1

    case_scan, case_errors = scan_asset_case_and_collisions(
        game_dir,
        forbid_loose_dpk_mirrors=forbid_loose_dpk_mirrors,
    )
    errors.extend(case_errors)

    report = {
        "game_dir": str(game_dir),
        "d01_mode": "OPTION_B_COMPLETE_47_HBIN",
        "hbin_count": len(found_hbin),
        "hbin_total_bytes": hbin_total,
        "dlc_count": dlc_count,
        "dlc_total_bytes": dlc_total,
        "ok": len(errors) == 0,
        "errors": errors,
        "case_scan": case_scan,
    }
    out_json.parent.mkdir(parents=True, exist_ok=True)
    out_json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    if errors:
        print(f"[check_dw8_assets] FAIL: {errors}", file=sys.stderr)
        return 2
    print(
        f"[check_dw8_assets] PASS: hbin={len(found_hbin)} ({hbin_total} B), "
        f"dlc={dlc_count} ({dlc_total} B), "
        f"loose={case_scan['loose_files_scanned']} files/{case_scan['loose_dirs_scanned']} dirs, "
        f"dpk_entries={case_scan['dpk_entries_scanned']}, "
        f"loose_dpk_mirrors={case_scan['loose_dpk_identical_mirrors']} -> {out_json}"
    )
    return 0


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print(
            "usage: check_dw8_assets.py <game_dir> <preflight_assets.json> [--forbid-loose-dpk-mirrors]",
            file=sys.stderr,
        )
        sys.exit(2)
    extra_args = set(sys.argv[3:])
    sys.exit(
        verify_assets(
            Path(sys.argv[1]),
            Path(sys.argv[2]),
            allow_sd_fallback="--allow-sd-fallback" in extra_args,
            forbid_loose_dpk_mirrors="--forbid-loose-dpk-mirrors" in extra_args,
        )
    )
