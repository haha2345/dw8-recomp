#!/usr/bin/env python3
"""
tools/sim/audit_rss_soak.py

Phase C M3.8 (WP-C7): Single-process 10-battle RSS soak linear-regression
& peak auditor.

Supports two input formats (auto-detected or via --format):
  1. JSONL battle-boundary records (one JSON object per line):
       {
         "battle_idx": 1,
         "stage_id": 0,
         "rss_mib": 2250.0,
         "vhwm_mib": 2310.0,
         "madv_dontneed_calls": 4,
         "madv_dontneed_bytes": 33554432,
         "skeleton_nan_count": 0,
         "audio_true_peak_dbtp": -1.8,
         "audio_clipped_samples": 0
       }
  2. Raw host stdout log lines containing `[RSS_SOAK]` / `dontneed_calls=` / `VmRSS:`.

Hard gates (Phase C M3.8 & Appendix 08 §3.5):
  - Minimum battles >= 10 (warmup drop first 2; OLS slope on battles 3..N)
  - Post-warmup OLS RSS slope <= 0.50 MiB/battle
  - Peak RSS across all battles <= 3.20 GiB (3276.8 MiB)
  - MADV_DONTNEED calls > 0 and increasing across transitions
  - Skeleton NaN/Inf count == 0
  - Audio true-peak <= -1.0 dBTP and clipped samples == 0

Exit codes:
  0  PASS
  1  Any gate failure (`RSS_LEAK_FAIL` / `AUDIO_CLIP_OR_SILENT` / `FAIL`)
  2  Input error / unreadable file / unparseable records
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SCHEMA_VERSION = "dw8-rss-soak-audit/v1"

DEFAULT_MIN_BATTLES = 10
DEFAULT_WARMUP_DROP = 2
DEFAULT_MAX_SLOPE_MIB = 0.50
DEFAULT_MAX_PEAK_GIB = 3.20
DEFAULT_MAX_PEAK_MIB = DEFAULT_MAX_PEAK_GIB * 1024.0  # 3276.8 MiB
DEFAULT_MAX_AUDIO_TP_DBTP = -1.0

_KV_RE = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)=([-+]?\d+(?:\.\d+)?)")
_VMRSS_KB_RE = re.compile(r"\bVmRSS:\s*(\d+)\s*kB\b", flags=re.IGNORECASE)
_VMHWM_KB_RE = re.compile(r"\bVmHWM:\s*(\d+)\s*kB\b", flags=re.IGNORECASE)


def _is_finite(val: Any) -> bool:
    if isinstance(val, bool) or not isinstance(val, (int, float)):
        return False
    return math.isfinite(float(val))


def parse_soak_records(text: str, fmt: str = "auto") -> List[Dict[str, Any]]:
    """Parse JSONL or raw `[RSS_SOAK]` / `VmRSS:` stdout log lines into battle records."""
    lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
    if not lines:
        return []

    if fmt == "auto":
        json_like = sum(1 for ln in lines if ln.startswith("{") and ln.endswith("}"))
        fmt = "jsonl" if json_like > 0 else "log"

    records: List[Dict[str, Any]] = []
    if fmt == "jsonl":
        for idx, ln in enumerate(lines, 1):
            try:
                obj = json.loads(ln)
            except json.JSONDecodeError as exc:
                raise ValueError(f"invalid JSONL on line {idx}: {exc}") from exc
            if not isinstance(obj, dict):
                raise ValueError(f"JSONL line {idx} must be an object")
            records.append(obj)
        return records

    # Raw log parsing: extract `[RSS_SOAK]` records, falling back to `VmRSS:`/`dontneed_calls=`
    auto_idx = 0
    pending: Dict[str, Any] = {}
    for ln in lines:
        if "[RSS_SOAK]" in ln or "rss_mib=" in ln:
            kv = {k.lower(): float(v) for k, v in _KV_RE.findall(ln)}
            if "rss_mib" not in kv:
                vm = _VMRSS_KB_RE.search(ln)
                if vm:
                    kv["rss_mib"] = float(vm.group(1)) / 1024.0
            if "rss_mib" not in kv:
                continue
            auto_idx += 1
            rec: Dict[str, Any] = {
                "battle_idx": int(kv.get("battle_idx", kv.get("battle", auto_idx))),
                "stage_id": int(kv["stage_id"]) if "stage_id" in kv else (int(kv["stage"]) if "stage" in kv else None),
                "rss_mib": kv["rss_mib"],
            }
            if "vhwm_mib" in kv:
                rec["vhwm_mib"] = kv["vhwm_mib"]
            if "madv_dontneed_calls" in kv:
                rec["madv_dontneed_calls"] = int(kv["madv_dontneed_calls"])
            elif "dontneed_calls" in kv:
                rec["madv_dontneed_calls"] = int(kv["dontneed_calls"])
            if "madv_dontneed_bytes" in kv:
                rec["madv_dontneed_bytes"] = int(kv["madv_dontneed_bytes"])
            elif "dontneed_bytes" in kv:
                rec["madv_dontneed_bytes"] = int(kv["dontneed_bytes"])
            if "skeleton_nan_count" in kv:
                rec["skeleton_nan_count"] = int(kv["skeleton_nan_count"])
            elif "skel_nan" in kv:
                rec["skeleton_nan_count"] = int(kv["skel_nan"])
            if "audio_true_peak_dbtp" in kv:
                rec["audio_true_peak_dbtp"] = kv["audio_true_peak_dbtp"]
            elif "tp_dbtp" in kv:
                rec["audio_true_peak_dbtp"] = kv["tp_dbtp"]
            if "audio_clipped_samples" in kv:
                rec["audio_clipped_samples"] = int(kv["audio_clipped_samples"])
            elif "clipped" in kv:
                rec["audio_clipped_samples"] = int(kv["clipped"])
            records.append(rec)
            continue

        # Multi-line fallback: VmRSS / VmHWM / dontneed_calls
        vm = _VMRSS_KB_RE.search(ln)
        if vm:
            if "rss_mib" in pending:
                auto_idx += 1
                pending.setdefault("battle_idx", auto_idx)
                records.append(pending)
                pending = {}
            pending["rss_mib"] = float(vm.group(1)) / 1024.0
        vh = _VMHWM_KB_RE.search(ln)
        if vh:
            pending["vhwm_mib"] = float(vh.group(1)) / 1024.0
        if "dontneed_calls=" in ln or "madv_dontneed_calls=" in ln:
            kv = {k.lower(): float(v) for k, v in _KV_RE.findall(ln)}
            if "madv_dontneed_calls" in kv:
                pending["madv_dontneed_calls"] = int(kv["madv_dontneed_calls"])
            elif "dontneed_calls" in kv:
                pending["madv_dontneed_calls"] = int(kv["dontneed_calls"])
            if "madv_dontneed_bytes" in kv:
                pending["madv_dontneed_bytes"] = int(kv["madv_dontneed_bytes"])
            elif "dontneed_bytes" in kv:
                pending["madv_dontneed_bytes"] = int(kv["dontneed_bytes"])

    if "rss_mib" in pending:
        auto_idx += 1
        pending.setdefault("battle_idx", auto_idx)
        records.append(pending)

    return records


def compute_ols_slope(xs: List[float], ys: List[float]) -> Tuple[float, float]:
    """Compute ordinary least-squares (slope, intercept) for paired sequences."""
    n = len(xs)
    if n < 2:
        raise ValueError(f"OLS requires >= 2 points, got {n}")
    mean_x = sum(xs) / n
    mean_y = sum(ys) / n
    denom = sum((x - mean_x) ** 2 for x in xs)
    if denom <= 0.0:
        raise ValueError("OLS x variance is zero")
    numer = sum((x - mean_x) * (y - mean_y) for x, y in zip(xs, ys))
    slope = numer / denom
    intercept = mean_y - slope * mean_x
    return slope, intercept


def audit_rss_soak_records(
    records: List[Dict[str, Any]],
    min_battles: int = DEFAULT_MIN_BATTLES,
    warmup_drop: int = DEFAULT_WARMUP_DROP,
    max_slope_mib: float = DEFAULT_MAX_SLOPE_MIB,
    max_peak_mib: float = DEFAULT_MAX_PEAK_MIB,
    max_audio_tp_dbtp: float = DEFAULT_MAX_AUDIO_TP_DBTP,
) -> Dict[str, Any]:
    reasons: List[str] = []
    rss_failed = False
    audio_failed = False

    ordered = sorted(
        enumerate(records, 1),
        key=lambda pair: int(pair[1]["battle_idx"]) if isinstance(pair[1].get("battle_idx"), (int, float)) else pair[0],
    )
    recs = [r for _, r in ordered]
    n_total = len(recs)

    if n_total < min_battles:
        reasons.append(f"insufficient_battles: got {n_total} < required {min_battles}")

    # Validate RSS values & compute peak across ALL battles (including warmup)
    all_rss: List[float] = []
    peak_rss_mib: Optional[float] = None
    for i, r in enumerate(recs, 1):
        rv = r.get("rss_mib")
        if not _is_finite(rv) or float(rv) < 0.0:
            reasons.append(f"battle_{i}: invalid rss_mib={rv!r}")
            rss_failed = True
            continue
        rf = float(rv)
        all_rss.append(rf)
        cand = rf
        vh = r.get("vhwm_mib")
        if _is_finite(vh) and float(vh) > cand:
            cand = float(vh)
        if peak_rss_mib is None or cand > peak_rss_mib:
            peak_rss_mib = cand

    if peak_rss_mib is not None and peak_rss_mib > max_peak_mib:
        reasons.append(
            f"peak_rss_exceeded: {peak_rss_mib:.2f} MiB ({peak_rss_mib / 1024.0:.3f} GiB) > "
            f"{max_peak_mib:.2f} MiB ({max_peak_mib / 1024.0:.2f} GiB)"
        )
        rss_failed = True

    # Post-warmup OLS slope over battles (warmup_drop + 1 .. N)
    post = recs[warmup_drop:] if n_total > warmup_drop else []
    ols_slope: Optional[float] = None
    ols_intercept: Optional[float] = None
    if len(post) < 2:
        reasons.append(
            f"insufficient_post_warmup_battles: total={n_total} warmup_drop={warmup_drop} post={len(post)} (< 2)"
        )
        rss_failed = True
    else:
        xs: List[float] = []
        ys: List[float] = []
        for idx, r in enumerate(post, start=warmup_drop + 1):
            rv = r.get("rss_mib")
            if _is_finite(rv):
                bx = float(r["battle_idx"]) if _is_finite(r.get("battle_idx")) else float(idx)
                xs.append(bx)
                ys.append(float(rv))
        if len(xs) >= 2:
            try:
                ols_slope, ols_intercept = compute_ols_slope(xs, ys)
            except ValueError as exc:
                reasons.append(f"ols_slope_error: {exc}")
                rss_failed = True
            else:
                if not math.isfinite(ols_slope):
                    reasons.append(f"ols_slope_nonfinite: {ols_slope!r}")
                    rss_failed = True
                elif ols_slope > max_slope_mib:
                    reasons.append(
                        f"rss_slope_exceeded: {ols_slope:.4f} MiB/battle > {max_slope_mib:.4f} MiB/battle"
                    )
                    rss_failed = True

    # MADV_DONTNEED verification: must be > 0 and non-decreasing with at least 1 increase
    dontneed_vals = [int(r["madv_dontneed_calls"]) for r in recs if isinstance(r.get("madv_dontneed_calls"), (int, float)) and not isinstance(r.get("madv_dontneed_calls"), bool)]
    dontneed_bytes_vals = [int(r["madv_dontneed_bytes"]) for r in recs if isinstance(r.get("madv_dontneed_bytes"), (int, float)) and not isinstance(r.get("madv_dontneed_bytes"), bool)]
    max_dn_calls = max(dontneed_vals) if dontneed_vals else 0
    dn_delta = (dontneed_vals[-1] - dontneed_vals[0]) if len(dontneed_vals) >= 2 else 0
    max_dn_bytes = max(dontneed_bytes_vals) if dontneed_bytes_vals else 0
    if not dontneed_vals:
        reasons.append("madv_dontneed_missing: no madv_dontneed_calls telemetry recorded")
        rss_failed = True
    elif max_dn_calls <= 0:
        reasons.append(f"madv_dontneed_zero: madv_dontneed_calls={max_dn_calls} (expected > 0)")
        rss_failed = True
    elif len(dontneed_vals) >= 2:
        if any(dontneed_vals[i] < dontneed_vals[i - 1] for i in range(1, len(dontneed_vals))):
            reasons.append("madv_dontneed_regressed: counter decreased between battles")
            rss_failed = True
        elif dn_delta <= 0:
            reasons.append(
                f"madv_dontneed_stalled: counter did not increase across transitions ({dontneed_vals[0]} -> {dontneed_vals[-1]})"
            )
            rss_failed = True

    # Skeleton NaN/Inf verification
    nan_total = 0
    for i, r in enumerate(recs, 1):
        nv = r.get("skeleton_nan_count", 0)
        if isinstance(nv, bool) or not isinstance(nv, (int, float)) or nv < 0:
            reasons.append(f"battle_{i}: invalid skeleton_nan_count={nv!r}")
            continue
        nan_total += int(nv)
    if nan_total != 0:
        reasons.append(f"skeleton_nan_detected: total={nan_total} (expected 0)")

    # Audio true-peak & clipping verification
    tp_vals: List[float] = []
    clipped_total = 0
    for i, r in enumerate(recs, 1):
        tp = r.get("audio_true_peak_dbtp")
        if tp is not None:
            if not _is_finite(tp):
                reasons.append(f"battle_{i}: non-finite audio_true_peak_dbtp={tp!r}")
                audio_failed = True
            else:
                tp_vals.append(float(tp))
        cl = r.get("audio_clipped_samples")
        if cl is not None:
            if isinstance(cl, bool) or not isinstance(cl, (int, float)) or cl < 0:
                reasons.append(f"battle_{i}: invalid audio_clipped_samples={cl!r}")
                audio_failed = True
            else:
                clipped_total += int(cl)

    max_tp: Optional[float] = max(tp_vals) if tp_vals else None
    if max_tp is not None and max_tp > max_audio_tp_dbtp:
        reasons.append(
            f"audio_true_peak_exceeded: {max_tp:.2f} dBTP > {max_audio_tp_dbtp:.2f} dBTP"
        )
        audio_failed = True
    if clipped_total != 0:
        reasons.append(f"audio_clipping_detected: clipped_samples={clipped_total} (expected 0)")
        audio_failed = True

    if not reasons:
        verdict = "PASS"
    elif rss_failed:
        verdict = "RSS_LEAK_FAIL"
    elif audio_failed:
        verdict = "AUDIO_CLIP_OR_SILENT"
    else:
        verdict = "FAIL"

    return {
        "schema_version": SCHEMA_VERSION,
        "verdict": verdict,
        "overall_pass": verdict == "PASS",
        "battles_total": n_total,
        "warmup_battles_dropped": warmup_drop,
        "post_warmup_battles_measured": len(post),
        "ols_slope_mib_per_battle": round(ols_slope, 4) if ols_slope is not None else None,
        "ols_intercept_mib": round(ols_intercept, 4) if ols_intercept is not None else None,
        "peak_rss_mib": round(peak_rss_mib, 2) if peak_rss_mib is not None else None,
        "peak_rss_gib": round(peak_rss_mib / 1024.0, 4) if peak_rss_mib is not None else None,
        "madv_dontneed_calls": max_dn_calls,
        "madv_dontneed_delta": dn_delta,
        "madv_dontneed_bytes": max_dn_bytes,
        "skeleton_nan_total": nan_total,
        "max_audio_true_peak_dbtp": round(max_tp, 3) if max_tp is not None else None,
        "audio_clipped_samples_total": clipped_total,
        "thresholds": {
            "min_battles": min_battles,
            "warmup_drop": warmup_drop,
            "max_slope_mib_per_battle": max_slope_mib,
            "max_peak_mib": max_peak_mib,
            "max_audio_true_peak_dbtp": max_audio_tp_dbtp,
        },
        "reasons": reasons,
    }


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Audit 10-battle single-process RSS soak telemetry (Phase C M3.8).")
    ap.add_argument("--input", required=True, help="Path to JSONL battle telemetry or raw host stdout log")
    ap.add_argument("--format", choices=("auto", "jsonl", "log"), default="auto")
    ap.add_argument("--out", default="", help="Optional output path for JSON verdict")
    ap.add_argument("--min-battles", type=int, default=DEFAULT_MIN_BATTLES)
    ap.add_argument("--warmup-drop", type=int, default=DEFAULT_WARMUP_DROP)
    ap.add_argument("--max-slope-mib", type=float, default=DEFAULT_MAX_SLOPE_MIB)
    ap.add_argument("--max-peak-mib", type=float, default=DEFAULT_MAX_PEAK_MIB)
    ap.add_argument("--max-audio-tp-dbtp", type=float, default=DEFAULT_MAX_AUDIO_TP_DBTP)
    args = ap.parse_args(argv)

    inp = Path(args.input)
    if not inp.is_file():
        print(f"[audit_rss_soak] ERROR: missing input file: {inp}", file=sys.stderr)
        return 2
    try:
        records = parse_soak_records(inp.read_text(encoding="utf-8", errors="replace"), fmt=args.format)
    except ValueError as exc:
        print(f"[audit_rss_soak] PARSE ERROR: {exc}", file=sys.stderr)
        return 2
    if not records:
        print(f"[audit_rss_soak] ERROR: no battle RSS records parsed from {inp}", file=sys.stderr)
        return 2

    res = audit_rss_soak_records(
        records,
        min_battles=args.min_battles,
        warmup_drop=args.warmup_drop,
        max_slope_mib=args.max_slope_mib,
        max_peak_mib=args.max_peak_mib,
        max_audio_tp_dbtp=args.max_audio_tp_dbtp,
    )
    if args.out:
        out_p = Path(args.out)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(res, indent=2) + "\n", encoding="utf-8")

    print(
        f"[audit_rss_soak] verdict={res['verdict']} battles={res['battles_total']} "
        f"(post_warmup={res['post_warmup_battles_measured']}) "
        f"slope={res['ols_slope_mib_per_battle']} MiB/b "
        f"peak={res['peak_rss_mib']} MiB ({res['peak_rss_gib']} GiB) "
        f"dontneed={res['madv_dontneed_calls']} (delta={res['madv_dontneed_delta']}) "
        f"skel_nan={res['skeleton_nan_total']} tp={res['max_audio_true_peak_dbtp']} dBTP "
        f"clipped={res['audio_clipped_samples_total']}"
    )
    for reason in res["reasons"]:
        print(f"  [FAIL] {reason}", file=sys.stderr)
    return 0 if res["overall_pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
