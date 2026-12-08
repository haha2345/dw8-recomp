#!/usr/bin/env python3
"""
BYOG Asset & Baseline Verifier for dw8-recomp.
Validates a user-supplied PC installation of Dynasty Warriors 8: Xtreme Legends Complete Edition
and estimates Android storage footprint under full vs trimmed profiles.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path

EXPECTED_LAUNCH_SHA256 = "236FF7B708A6CAB55ABA4A3EC4617E44BBD8B85AF7C81F7215A5ACA3F56AA182"
REQUIRED_CORE_FILES = [
    "Launch.exe",
    "LINKDATA.IDX",
    "LINKDATA0.BIN",
    "LINKDATA1.BIN",
    "LINKDATA2.BIN",
    "LINKDATA3.BIN",
]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def scan_dir(path: Path):
    if not path.exists():
        return 0, 0, {}
    count = 0
    total = 0
    by_prefix = {}
    for entry in os.scandir(path):
        if entry.is_file():
            sz = entry.stat().st_size
            count += 1
            total += sz
            p = entry.name[0].upper()
            c, s = by_prefix.get(p, (0, 0))
            by_prefix[p] = (c + 1, s + sz)
    return count, total, by_prefix


def main():
    parser = argparse.ArgumentParser(description="Verify DW8XLCE PC game directory for dw8-recomp")
    parser.add_argument("game_dir", type=Path, help="Path to DW8 PC installation folder")
    parser.add_argument("--json", action="store_true", help="Emit JSON output")
    args = parser.parse_args()

    gdir = args.game_dir
    missing = [f for f in REQUIRED_CORE_FILES if not (gdir / f).is_file()]

    launch_path = gdir / "Launch.exe"
    launch_sha = sha256_file(launch_path) if launch_path.is_file() else None
    core_size = sum((gdir / f).stat().st_size for f in REQUIRED_CORE_FILES if (gdir / f).is_file())

    res_cnt, res_sz, res_prefixes = scan_dir(gdir / "RES")
    emp_cnt, emp_sz, _ = scan_dir(gdir / "RES_EMP")

    hd_movie_sz = res_prefixes.get("H", (0, 0))[1]
    sd_movie_sz = res_prefixes.get("M", (0, 0))[1] + res_prefixes.get("J", (0, 0))[1]
    total_sz = core_size + res_sz + emp_sz
    no_hd_sz = total_sz - hd_movie_sz
    no_movie_sz = total_sz - hd_movie_sz - sd_movie_sz

    report = {
        "game_dir": str(gdir),
        "missing_core_files": missing,
        "launch_sha256": launch_sha,
        "launch_matches_baseline": (launch_sha == EXPECTED_LAUNCH_SHA256),
        "sizes_mib": {
            "core_linkdata_and_exe": round(core_size / (1024 * 1024), 2),
            "res_total": round(res_sz / (1024 * 1024), 2),
            "res_emp_total": round(emp_sz / (1024 * 1024), 2),
            "hd_movies_H": round(hd_movie_sz / (1024 * 1024), 2),
            "sd_movies_M_J": round(sd_movie_sz / (1024 * 1024), 2),
            "grand_total_full": round(total_sz / (1024 * 1024), 2),
            "trimmed_without_hd_movies": round(no_hd_sz / (1024 * 1024), 2),
            "trimmed_without_any_movies": round(no_movie_sz / (1024 * 1024), 2),
        },
        "file_counts": {
            "res_files": res_cnt,
            "res_emp_files": emp_cnt,
        },
    }

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(f"=== DW8 Asset Check: {gdir} ===")
        print(f"Missing core files : {missing or 'None'}")
        print(f"Launch.exe SHA-256 : {launch_sha}")
        print(f"Baseline match     : {report['launch_matches_baseline']}")
        print(f"Total size (full)  : {report['sizes_mib']['grand_total_full']} MiB ({res_cnt + emp_cnt} loose RES files)")
        print(f"Without HD movies  : {report['sizes_mib']['trimmed_without_hd_movies']} MiB")
        print(f"Without all movies : {report['sizes_mib']['trimmed_without_any_movies']} MiB")


if __name__ == "__main__":
    main()
