#!/usr/bin/env python3
"""Pre-flight hard-fail gate for D-01 Option B (full 25.37 GiB DW8XLCE dataset)."""
import json
import sys
from pathlib import Path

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


def verify_assets(game_dir: Path, out_json: Path, allow_sd_fallback: bool = False) -> int:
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

    report = {
        "game_dir": str(game_dir),
        "d01_mode": "OPTION_B_COMPLETE_47_HBIN",
        "hbin_count": len(found_hbin),
        "hbin_total_bytes": hbin_total,
        "dlc_count": dlc_count,
        "dlc_total_bytes": dlc_total,
        "ok": len(errors) == 0,
        "errors": errors,
    }
    out_json.parent.mkdir(parents=True, exist_ok=True)
    out_json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    if errors:
        print(f"[check_dw8_assets] FAIL: {errors}", file=sys.stderr)
        return 2
    print(f"[check_dw8_assets] PASS: hbin={len(found_hbin)} ({hbin_total} B), dlc={dlc_count} ({dlc_total} B) -> {out_json}")
    return 0


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print("usage: check_dw8_assets.py <game_dir> <preflight_assets.json>", file=sys.stderr)
        sys.exit(2)
    sys.exit(verify_assets(Path(sys.argv[1]), Path(sys.argv[2]), "--allow-sd-fallback" in sys.argv[3:]))
