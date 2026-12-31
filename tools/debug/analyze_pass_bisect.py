#!/usr/bin/env python3
"""
tools/debug/analyze_pass_bisect.py

Stage 2a host verifier & analyzer for `PASS[00..K]` RT bisect dumps produced by
`runtime/vk_adreno/vk_pass_bisector.cpp`.

Validates:
  - `bisect_report.json` schema & pass integrity
  - Every referenced `.ppm`, `.pgm`, `.sm3.txt`, `.spvasm`, and `.spv` exists & is non-empty
  - Every `.spv` has SPIR-V magic `0x07230203`, `0` OpTypeFloat 16, and `0` RelaxedPrecision
    (unless `--allow-relaxed` is explicitly passed)
  - Independently recomputes anomaly detection (NaN/Inf, blackout collapse, whiteout blowout)

Includes `--self-test` with positive control and fault injection.
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
import tempfile
from pathlib import Path
from typing import Dict, List, Optional, Tuple


def inspect_spv_file(spv_path: Path) -> Tuple[int, int, int]:
    """Return (word_count, op_type_float16_count, relaxed_precision_count)."""
    raw = spv_path.read_bytes()
    if len(raw) < 20 or len(raw) % 4 != 0:
        raise ValueError(f"Invalid SPIR-V size: {len(raw)} B ({spv_path})")
    words = struct.unpack(f"<{len(raw) // 4}I", raw)
    if words[0] != 0x07230203:
        raise ValueError(f"Bad SPIR-V magic 0x{words[0]:08x} ({spv_path})")
    i = 5
    f16_cnt = 0
    rel_cnt = 0
    while i < len(words):
        wc = (words[i] >> 16) & 0xFFFF
        op = words[i] & 0xFFFF
        if wc == 0 or i + wc > len(words):
            raise ValueError(f"Truncated SPIR-V instruction at word {i} ({spv_path})")
        if op == 22 and wc >= 3 and words[i + 2] == 16:
            f16_cnt += 1
        if (op == 71 and wc >= 3 and words[i + 2] == 0) or (op == 72 and wc >= 4 and words[i + 3] == 0):
            rel_cnt += 1
        i += wc
    return len(words), f16_cnt, rel_cnt


def recompute_anomalies(passes: List[dict]) -> Tuple[Optional[int], Optional[str], Optional[int]]:
    prev_by_rt: Dict[int, dict] = {}
    first_idx: Optional[int] = None
    first_reason: Optional[str] = None
    max_delta_idx: Optional[int] = None
    max_delta_val = -1.0

    for p in passes:
        cs = p.get("color_stats", {})
        ds = p.get("depth_stats", {})
        if not cs.get("valid", False):
            continue
        rt0 = int(p.get("rt0_id", 0))
        prev = prev_by_rt.get(rt0)
        prev_luma = float(prev.get("luma_mean", 0.0)) if prev else 0.0
        prev_wc = float(prev.get("white_clip_ratio", 0.0)) if prev else 0.0
        cur_luma = float(cs.get("luma_mean", 0.0))
        dluma = abs(cur_luma - prev_luma)
        if dluma > max_delta_val:
            max_delta_val = dluma
            max_delta_idx = int(p["pass_idx"])

        reason = None
        if int(cs.get("nan_inf_count", 0)) > 0 or int(ds.get("nan_inf_count", 0)) > 0:
            reason = "NAN_OR_INF"
        elif prev is not None and prev_luma >= 0.02 and cur_luma < 0.002 and not p.get("explicit_color_clear", False):
            reason = "BLACKOUT_COLLAPSE"
        elif (any(float(v) > 64.0 for v in cs.get("rgb_max", [0, 0, 0]))
              or (prev is not None and (float(cs.get("white_clip_ratio", 0.0)) - prev_wc) > 0.50)):
            reason = "WHITEOUT_BLOWOUT"

        if first_idx is None and reason is not None:
            first_idx = int(p["pass_idx"])
            first_reason = reason
        prev_by_rt[rt0] = cs

    return first_idx, first_reason, max_delta_idx


def analyze_dir(bisect_dir: Path, allow_relaxed: bool = False, quiet: bool = False) -> dict:
    report_path = bisect_dir / "bisect_report.json"
    if not report_path.is_file():
        raise FileNotFoundError(f"Missing bisect_report.json in {bisect_dir}")
    data = json.loads(report_path.read_text(encoding="utf-8"))
    if data.get("schema") != 1:
        raise ValueError(f"Unsupported schema: {data.get('schema')}")

    passes = data.get("passes", [])
    shaders = data.get("shaders", [])
    errors: List[str] = []

    final_file = (data.get("final_present") or {}).get("file") or ""
    if final_file:
        fp = bisect_dir / final_file
        if not fp.is_file() or fp.stat().st_size == 0:
            errors.append(f"Missing/empty final_present file: {fp}")

    for p in passes:
        for key in ("color_file", "depth_file"):
            rel = p.get(key) or ""
            if rel:
                fp = bisect_dir / rel
                if not fp.is_file() or fp.stat().st_size == 0:
                    errors.append(f"PASS[{p['pass_idx']:02d}] missing/empty {key}: {rel}")

    f16_total = 0
    relaxed_total = 0
    for s in shaders:
        for key in ("sm3", "spv", "spvasm"):
            rel = s.get(key) or ""
            if not rel:
                continue
            fp = bisect_dir / rel
            if not fp.is_file() or fp.stat().st_size == 0:
                errors.append(f"Shader {s.get('stage')}_{s.get('hash64')} missing/empty {key}: {rel}")
            elif key == "spv":
                _, f16_c, rel_c = inspect_spv_file(fp)
                f16_total += f16_c
                relaxed_total += rel_c
                if f16_c != 0:
                    errors.append(f"Shader {rel} contains {f16_c} OpTypeFloat 16 instruction(s)!")
                if not allow_relaxed and rel_c != 0:
                    errors.append(f"Shader {rel} contains {rel_c} RelaxedPrecision decoration(s)!")

    first_idx, first_reason, max_delta_idx = recompute_anomalies(passes)

    if not quiet:
        print(f"[BISECT] frame={data.get('frame')} passes={len(passes)} shaders={len(shaders)} "
              f"vuid_errors={data.get('vuid_errors')} f16_types={f16_total} relaxed={relaxed_total}")
        print(f"[BISECT] first_anomaly={first_idx} ({first_reason}) | max_delta_luma_pass={max_delta_idx}")
        for p in passes[:24]:
            cs = p.get("color_stats", {})
            ds = p.get("depth_stats", {})
            rgb_m = cs.get("rgb_mean", [0, 0, 0])
            print(f"  PASS[{p['pass_idx']:02d}] rt={p['rt0_id']} {p['size'][0]}x{p['size'][1]} "
                  f"draws={p['draws']:3d} luma={cs.get('luma_mean', 0.0):.4f} "
                  f"rgb_mean=({rgb_m[0]:.3f},{rgb_m[1]:.3f},{rgb_m[2]:.3f}) "
                  f"d_mean={ds.get('mean', 0.0):.4f} anom={p.get('anomaly_reason')}")
        if len(passes) > 24:
            print(f"  ... ({len(passes) - 24} more passes)")

    if errors:
        raise RuntimeError("Bisect validation errors:\n  - " + "\n  - ".join(errors))

    return {
        "frame": data.get("frame"),
        "pass_count": len(passes),
        "shader_count": len(shaders),
        "vuid_errors": data.get("vuid_errors"),
        "first_anomaly_pass": first_idx,
        "first_anomaly_reason": first_reason,
        "max_delta_luma_pass": max_delta_idx,
        "f16_types": f16_total,
        "relaxed_precision": relaxed_total,
    }


def _make_minimal_spv(with_f16: bool = False) -> bytes:
    # Minimal valid SPIR-V header + optional OpTypeFloat 16
    words = [0x07230203, 0x00010500, 0, 10, 0]
    if with_f16:
        words.extend([(3 << 16) | 22, 1, 16])  # OpTypeFloat %1 16
    else:
        words.extend([(3 << 16) | 22, 1, 32])  # OpTypeFloat %1 32
    return struct.pack(f"<{len(words)}I", *words)


def _write_synthetic_bisect(root: Path, passes: List[dict], bad_f16: bool = False) -> None:
    (root / "shaders").mkdir(parents=True, exist_ok=True)
    for p in passes:
        if p.get("color_file"):
            (root / p["color_file"]).write_bytes(b"P6\n1 1\n255\n\x00\x00\x00")
    (root / "shaders" / "ps_000000000000cafe.sm3.txt").write_text("ps_3_0\nmov oC0, v0\n", encoding="utf-8")
    (root / "shaders" / "ps_000000000000cafe.spvasm").write_text("; SPIR-V\nOpTypeFloat %1 width=32\n", encoding="utf-8")
    (root / "shaders" / "ps_000000000000cafe.spv").write_bytes(_make_minimal_spv(with_f16=bad_f16))
    report = {
        "schema": 1,
        "frame": 100,
        "pass_count": len(passes),
        "vuid_errors": 0,
        "final_present": {},
        "passes": passes,
        "shaders": [{
            "stage": "ps",
            "hash64": "000000000000cafe",
            "sm3": "shaders/ps_000000000000cafe.sm3.txt",
            "spv": "shaders/ps_000000000000cafe.spv",
            "spvasm": "shaders/ps_000000000000cafe.spvasm",
        }],
    }
    (root / "bisect_report.json").write_text(json.dumps(report, indent=2), encoding="utf-8")


def run_self_test() -> int:
    print("[SELF-TEST] analyze_pass_bisect.py positive & fault-injection controls...")
    with tempfile.TemporaryDirectory(prefix="dw8_bisect_test_") as td:
        d_ok = Path(td) / "ok"
        ok_passes = [
            {"pass_idx": 0, "rt0_id": 0, "size": [4, 4], "draws": 1, "explicit_color_clear": True,
             "color_file": "pass_00_color.ppm",
             "color_stats": {"valid": True, "rgb_mean": [0.1, 0.1, 0.1], "rgb_max": [0.2, 0.2, 0.2],
                             "luma_mean": 0.1, "nan_inf_count": 0, "white_clip_ratio": 0.0},
             "depth_stats": {"valid": False, "nan_inf_count": 0}},
            {"pass_idx": 1, "rt0_id": 0, "size": [4, 4], "draws": 5, "explicit_color_clear": False,
             "color_file": "pass_01_color.ppm",
             "color_stats": {"valid": True, "rgb_mean": [0.3, 0.35, 0.4], "rgb_max": [0.8, 0.8, 0.8],
                             "luma_mean": 0.35, "nan_inf_count": 0, "white_clip_ratio": 0.01},
             "depth_stats": {"valid": False, "nan_inf_count": 0}},
        ]
        _write_synthetic_bisect(d_ok, ok_passes, bad_f16=False)
        res_ok = analyze_dir(d_ok, quiet=True)
        assert res_ok["first_anomaly_pass"] is None and res_ok["f16_types"] == 0 and res_ok["max_delta_luma_pass"] == 1
        print("  [PASS] Positive control (healthy PASS[00..01], FP32 clean): 0 anomalies")

        d_anom = Path(td) / "anom"
        anom_passes = list(ok_passes) + [
            {"pass_idx": 2, "rt0_id": 0, "size": [4, 4], "draws": 3, "explicit_color_clear": False,
             "color_file": "pass_02_color.ppm",
             "color_stats": {"valid": True, "rgb_mean": [0.0, 0.0, 0.0], "rgb_max": [0.0, 0.0, 0.0],
                             "luma_mean": 0.0, "nan_inf_count": 0, "white_clip_ratio": 0.0},
             "depth_stats": {"valid": False, "nan_inf_count": 0}},
        ]
        _write_synthetic_bisect(d_anom, anom_passes, bad_f16=False)
        res_anom = analyze_dir(d_anom, quiet=True)
        assert res_anom["first_anomaly_pass"] == 2 and res_anom["first_anomaly_reason"] == "BLACKOUT_COLLAPSE"
        print("  [PASS] Fault injection 1 (blackout collapse at PASS[02]): pinpointed")

        d_f16 = Path(td) / "f16"
        _write_synthetic_bisect(d_f16, ok_passes, bad_f16=True)
        caught = False
        try:
            analyze_dir(d_f16, quiet=True)
        except RuntimeError:
            caught = True
        assert caught, "OpTypeFloat 16 fault injection was NOT caught!"
        print("  [PASS] Fault injection 2 (OpTypeFloat 16 in .spv): caught")

    print("[SELF-TEST] ALL PASSED")
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Analyze & validate DW8 per-pass RT bisect dumps.")
    parser.add_argument("bisect_dir", nargs="?", help="Directory containing bisect_report.json")
    parser.add_argument("--allow-relaxed", action="store_true", help="Allow RelaxedPrecision in SPIR-V")
    parser.add_argument("--self-test", action="store_true", help="Run built-in unit self-test")
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()
    if not args.bisect_dir:
        parser.error("bisect_dir is required (or pass --self-test)")
    analyze_dir(Path(args.bisect_dir), allow_relaxed=args.allow_relaxed)
    return 0


if __name__ == "__main__":
    sys.exit(main())
