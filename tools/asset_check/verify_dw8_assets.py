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
import struct
from pathlib import Path

EXPECTED_LAUNCH_SHA256 = "236FF7B708A6CAB55ABA4A3EC4617E44BBD8B85AF7C81F7215A5ACA3F56AA182"
DPK_MAGIC = b"DW8DPK01"
DPK_HEADER_FMT = "<8sIIQQ"
DPK_HEADER_SIZE = struct.calcsize(DPK_HEADER_FMT)
DPK_TOC_FMT = "<48sQQ"
DPK_TOC_SIZE = struct.calcsize(DPK_TOC_FMT)
DPK_MAX_PARTS = 16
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


def scan_dpk_packs(gdir: Path):
    part_count = 0
    corrupt_dpk_parts = 0
    dpk_collision_count = 0
    dpk_total_bytes = 0
    entry_count = 0
    d_res_cnt = 0
    d_emp_cnt = 0
    c3_res_cnt = 0
    c3_emp_cnt = 0
    payload_bytes = 0
    seen_rel_lower = set()

    for idx in range(DPK_MAX_PARTS):
        p = gdir / f"DW8_DLC_{idx:02d}.dpk"
        if not p.is_file():
            continue
        sz = p.stat().st_size
        if sz < DPK_HEADER_SIZE:
            corrupt_dpk_parts += 1
            continue
        with p.open("rb") as f:
            magic, version, count, toc_off, data_off = struct.unpack(DPK_HEADER_FMT, f.read(DPK_HEADER_SIZE))
            expected_data_off = (toc_off + count * DPK_TOC_SIZE + 63) & ~63
            if (
                magic != DPK_MAGIC
                or version != 1
                or toc_off != DPK_HEADER_SIZE
                or data_off != expected_data_off
                or data_off > sz
            ):
                corrupt_dpk_parts += 1
                continue
            part_count += 1
            dpk_total_bytes += sz
            entry_count += count
            f.seek(toc_off)
            for _ in range(count):
                raw_rel, _, esz = struct.unpack(DPK_TOC_FMT, f.read(DPK_TOC_SIZE))
                nul = raw_rel.find(b"\x00")
                rel_s = (raw_rel[:nul] if nul >= 0 else raw_rel).decode("ascii", errors="replace").lower()
                if rel_s in seen_rel_lower:
                    dpk_collision_count += 1
                else:
                    seen_rel_lower.add(rel_s)
                payload_bytes += esz
                if rel_s.startswith("res/d"):
                    d_res_cnt += 1
                elif rel_s.startswith("res_emp/d"):
                    d_emp_cnt += 1
                elif rel_s.startswith("res/3"):
                    c3_res_cnt += 1
                elif rel_s.startswith("res_emp/3"):
                    c3_emp_cnt += 1

    return {
        "part_count": part_count,
        "corrupt_dpk_parts": corrupt_dpk_parts,
        "dpk_collision_count": dpk_collision_count,
        "dpk_bytes": dpk_total_bytes,
        "entry_count": entry_count,
        "payload_bytes": payload_bytes,
        "d_res_cnt": d_res_cnt,
        "d_emp_cnt": d_emp_cnt,
        "c3_res_cnt": c3_res_cnt,
        "c3_emp_cnt": c3_emp_cnt,
    }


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
    emp_cnt, emp_sz, emp_prefixes = scan_dir(gdir / "RES_EMP")
    dpk = scan_dpk_packs(gdir)

    d_res_cnt, d_res_sz = res_prefixes.get("D", (0, 0))
    d_emp_cnt, d_emp_sz = emp_prefixes.get("D", (0, 0))
    d_total_cnt = d_res_cnt + d_emp_cnt
    c3_cnt = res_prefixes.get("3", (0, 0))[0]
    b_cnt = res_prefixes.get("B", (0, 0))[0]
    h_cnt, hd_movie_sz = res_prefixes.get("H", (0, 0))
    m_cnt, m_sz = res_prefixes.get("M", (0, 0))
    j_cnt, j_sz = res_prefixes.get("J", (0, 0))
    sd_movie_sz = m_sz + j_sz

    has_loose_dlc = (
        (gdir / "RES" / "D00000E.bin").is_file()
        or (gdir / "RES" / "D00000T.bin").is_file()
        or (gdir / "RES" / "D00000J.bin").is_file()
        or (gdir / "RES_EMP" / "D14690T.bin").is_file()
        or d_total_cnt > 0
    )
    has_dpk_dlc = dpk["part_count"] > 0 and dpk["entry_count"] > 0
    has_dlc_payload = has_loose_dlc or has_dpk_dlc
    if has_loose_dlc and has_dpk_dlc:
        dlc_source = "both"
    elif has_dpk_dlc:
        dlc_source = "dpk"
    elif has_loose_dlc:
        dlc_source = "loose"
    else:
        dlc_source = "none"

    has_hd_movies = h_cnt > 0
    has_sd_movies = m_cnt > 0
    has_movies = (h_cnt + m_cnt + j_cnt) > 0
    if has_hd_movies and has_sd_movies:
        movie_tier = "hd+sd"
    elif has_sd_movies:
        movie_tier = "sd_only"
    elif has_hd_movies:
        movie_tier = "hd_only"
    elif j_cnt > 0:
        movie_tier = "audio_only"
    else:
        movie_tier = "none"

    if missing:
        profile = "incomplete_missing_core"
    elif has_dlc_payload and has_movies:
        profile = "full_with_dlc"
    elif has_dlc_payload:
        profile = "trimmed_with_dlc"
    elif not has_movies:
        profile = "slim_rp6_no_dlc_no_wmv"
    else:
        profile = "custom_no_dlc"

    total_sz = core_size + res_sz + emp_sz + dpk["dpk_bytes"]
    no_hd_sz = total_sz - hd_movie_sz
    no_movie_sz = total_sz - hd_movie_sz - sd_movie_sz

    report = {
        "game_dir": str(gdir),
        "profile": profile,
        "has_dlc_payload": has_dlc_payload,
        "dlc_source": dlc_source,
        "has_movies": has_movies,
        "movie_tier": movie_tier,
        "missing_core_files": missing,
        "launch_sha256": launch_sha,
        "launch_matches_baseline": (launch_sha == EXPECTED_LAUNCH_SHA256),
        "sizes_mib": {
            "core_linkdata_and_exe": round(core_size / (1024 * 1024), 2),
            "res_total": round(res_sz / (1024 * 1024), 2),
            "res_emp_total": round(emp_sz / (1024 * 1024), 2),
            "dlc_payload_D": round((d_res_sz + d_emp_sz) / (1024 * 1024), 2),
            "dlc_dpk_archives": round(dpk["dpk_bytes"] / (1024 * 1024), 2),
            "hd_movies_H": round(hd_movie_sz / (1024 * 1024), 2),
            "sd_movies_M_only": round(m_sz / (1024 * 1024), 2),
            "sd_movies_M_J": round(sd_movie_sz / (1024 * 1024), 2),
            "grand_total_full": round(total_sz / (1024 * 1024), 2),
            "trimmed_without_hd_movies": round(no_hd_sz / (1024 * 1024), 2),
            "trimmed_without_any_movies": round(no_movie_sz / (1024 * 1024), 2),
        },
        "file_counts": {
            "res_files": res_cnt,
            "res_emp_files": emp_cnt,
            "D_bin_res": d_res_cnt,
            "D_bin_res_emp": d_emp_cnt,
            "D_bin_total": d_total_cnt,
            "3_bin": c3_cnt,
            "B_bin": b_cnt,
            "H_bin": h_cnt,
            "M_bin": m_cnt,
            "J_bin": j_cnt,
            "dpk_parts": dpk["part_count"],
            "corrupt_dpk_parts": dpk["corrupt_dpk_parts"],
            "dpk_collision_count": dpk["dpk_collision_count"],
            "dpk_entries": dpk["entry_count"],
            "dpk_D_bin_res": dpk["d_res_cnt"],
            "dpk_D_bin_res_emp": dpk["d_emp_cnt"],
            "dpk_3_bin_res": dpk["c3_res_cnt"],
            "dpk_3_bin_res_emp": dpk["c3_emp_cnt"],
        },
    }

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(f"=== DW8 Asset Check: {gdir} ===")
        print(f"Profile            : {profile} (dlc={dlc_source}, movie_tier={movie_tier})")
        print(f"Missing core files : {missing or 'None'}")
        print(f"Launch.exe SHA-256 : {launch_sha}")
        print(f"Baseline match     : {report['launch_matches_baseline']}")
        print(f"Loose counts       : D*.bin={d_total_cnt} (RES={d_res_cnt}, RES_EMP={d_emp_cnt}), 3*.bin={c3_cnt}, B*.bin={b_cnt}")
        print(f"Movies             : H*.bin={h_cnt} ({report['sizes_mib']['hd_movies_H']} MiB), M*.bin={m_cnt} ({report['sizes_mib']['sd_movies_M_only']} MiB), J*.bin={j_cnt}")
        if dpk["part_count"] > 0 or dpk["corrupt_dpk_parts"] > 0 or dpk["dpk_collision_count"] > 0:
            print(
                f"Virtual DLC (.dpk) : {dpk['part_count']} parts, {dpk['entry_count']} entries "
                f"({report['sizes_mib']['dlc_dpk_archives']} MiB), "
                f"corrupt_parts={dpk['corrupt_dpk_parts']}, collisions={dpk['dpk_collision_count']}"
            )
        print(f"Total size (full)  : {report['sizes_mib']['grand_total_full']} MiB ({res_cnt + emp_cnt} loose RES files)")
        print(f"Without HD movies  : {report['sizes_mib']['trimmed_without_hd_movies']} MiB")
        print(f"Without all movies : {report['sizes_mib']['trimmed_without_any_movies']} MiB")


if __name__ == "__main__":
    main()
