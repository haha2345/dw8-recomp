#!/usr/bin/env python3
"""
tools/sim/extract_dw8_id_tables.py

Empirically extracts authoritative canonical ID truth tables directly from
DW8_Canonical binary assets (zero hardcoded fake/guessed IDs):
  - Officers (82 playable officers): LINKDATA0.BIN[1] XL13 sub[5] [200..281] + EX1/EX2
  - Weapons  (82 EX weapon types):   LINKDATA0.BIN[1] XL13 sub[5] [6400..6476] + [6500..6504]
  - Stages   (230 base + 92 XL):     LINKDATA0.BIN[1] XL13 sub[5] [7813..8042] + [8173..8264]
  - DLC      (21 packages):          DW8_DLC_00.dpk res/3*.bin + Launch.exe 0x00A03A40
                                     + runtime/win32/steam_dlc_table.c names/AppIDs
  - 316869E.bin overlay metadata:    DW8_DLC_00.dpk res/316869e.bin (SHA-256 + subfiles)
  - BGM      (110 B*.bin tracks):    RES/B*.bin _L1G0000/KOVS/ATSL + XL13 track titles
  - FMV      (47 H* + 47 M* + 31 J*): RES/{H,M,J}*.bin + XL13 sub[5] [12601..12648]

Writes tests/fixtures/dw8_canonical_ids.json.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Optional, Tuple

_SCRIPT_DIR = str(Path(__file__).resolve().parent)
if _SCRIPT_DIR not in sys.path:
    sys.path.insert(0, _SCRIPT_DIR)
_TOOLS_DIR = str(Path(__file__).resolve().parent.parent)
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)

import pack_dlc  # noqa: E402
import scan_dw8_full_corpus as corpus  # noqa: E402


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def _parse_pack(buf: bytes) -> List[bytes]:
    cnt = struct.unpack_from("<I", buf, 0)[0]
    out: List[bytes] = []
    for i in range(cnt):
        off, sz = struct.unpack_from("<II", buf, 4 + i * 8)
        out.append(buf[off:off + sz])
    return out


def _parse_xl13_raw(sb: bytes) -> List[bytes]:
    magic = sb[:4]
    if magic != b"XL\x13\x00":
        raise ValueError(f"unexpected XL13 magic {magic!r}")
    count = struct.unpack_from("<H", sb, 8)[0]
    hdr_sz = struct.unpack_from("<I", sb, 12)[0]
    offs = struct.unpack_from(f"<{count}I", sb, hdr_sz)
    out: List[bytes] = []
    for o in offs:
        abs_o = hdr_sz + o
        if abs_o >= len(sb):
            out.append(b"")
            continue
        end = sb.find(b"\x00", abs_o)
        if end < 0:
            end = len(sb)
        out.append(sb[abs_o:end])
    return out


def _decode_sc(raw: bytes) -> str:
    # Koei's GBK string tables encode middle dot '・' as 0xAA 0xA4 (user-defined slot).
    parts = raw.split(b"\xaa\xa4")
    return "\u30fb".join(p.decode("gbk", errors="replace") for p in parts)


def _decode_tc(raw: bytes) -> str:
    return raw.decode("cp950", errors="replace")


def _load_linkdata0_xl13(assets_dir: Path) -> Tuple[List[bytes], List[bytes]]:
    idx_data = (assets_dir / "LINKDATA.IDX").read_bytes()
    off, dsz, csz, flag = struct.unpack_from("<QQQQ", idx_data, 1 * 32)
    if flag != 0 or dsz == 0:
        raise ValueError(f"unexpected LINKDATA0[1] descriptor: off={off} dsz={dsz} csz={csz} flag={flag}")
    with (assets_dir / "LINKDATA0.BIN").open("rb") as fh:
        fh.seek(off)
        ld1 = fh.read(csz)
    langs = _parse_pack(ld1)
    if len(langs) < 2:
        raise ValueError(f"expected >= 2 language packs in LINKDATA0[1], got {len(langs)}")
    tc_sub5 = _parse_pack(langs[0])[5]
    sc_sub5 = _parse_pack(langs[1])[5]
    return _parse_xl13_raw(sc_sub5), _parse_xl13_raw(tc_sub5)


def _parse_steam_dlc_table_c(c_path: Path) -> Dict[int, dict]:
    if not c_path.is_file():
        return {}
    text = c_path.read_text(encoding="utf-8")
    pat = re.compile(r'\{\s*(\d+)u,\s*(\d+)u,\s*(\d+)u,\s*"([^"]+)"\s*\}')
    rows: Dict[int, dict] = {}
    for m in pat.finditer(text):
        appid, res_id, legacy_alias, name = int(m.group(1)), int(m.group(2)), int(m.group(3)), m.group(4)
        rows[res_id] = {
            "appid": appid,
            "res_id": res_id,
            "legacy_alias": legacy_alias,
            "name": name,
        }
    return rows


def _extract_launch_dlc_table(exe_path: Path) -> Dict[int, int]:
    """Read the 12-entry (legacy_alias -> res_id) table at Launch.exe VA 0x00A03A40 (raw 0x602240)."""
    data = exe_path.read_bytes()
    out: Dict[int, int] = {}
    base = 0x602240
    for i in range(12):
        alias, rid = struct.unpack_from("<II", data, base + i * 8)
        if alias >= 300000 and rid >= 300000:
            out[rid] = alias
    return out


def _extract_dpk_dlc_and_overlay(assets_dir: Path, repo_root: Path) -> Tuple[List[dict], dict]:
    steam_rows = _parse_steam_dlc_table_c(repo_root / "runtime" / "win32" / "steam_dlc_table.c")
    exe_aliases = _extract_launch_dlc_table(assets_dir / "Launch.exe")

    manifests: Dict[int, dict] = {}
    overlay_316869e: dict = {}

    dpk_files = sorted(
        (p for p in assets_dir.iterdir() if p.is_file() and p.suffix.lower() == ".dpk"),
        key=lambda p: p.name.lower(),
    )
    for dp in dpk_files:
        with dp.open("rb") as f:
            magic, ver, cnt, toc_off, _ = struct.unpack(pack_dlc.DPK_HEADER_FMT, f.read(pack_dlc.DPK_HEADER_SIZE))
            if magic != pack_dlc.DPK_MAGIC or ver != pack_dlc.DPK_VERSION:
                raise ValueError(f"invalid DPK header in {dp.name}")
            f.seek(toc_off)
            for _ in range(cnt):
                raw_rel, off, sz = struct.unpack(pack_dlc.DPK_TOC_FMT, f.read(pack_dlc.DPK_TOC_SIZE))
                rel_s = raw_rel.split(b"\x00", 1)[0].decode("ascii")
                if rel_s.startswith("res/3") and rel_s.endswith(".bin") and len(rel_s) == 15:
                    base = rel_s[4:]
                    rid = int(base[:6])
                    lang = base[6].upper()
                    rec = manifests.setdefault(rid, {"res_id": rid, "dpk": dp.name, "variants": {}})
                    rec["variants"][lang] = {"rel_path": rel_s, "offset": off, "size_bytes": sz}

                    if rel_s == "res/316869e.bin":
                        cur_pos = f.tell()
                        f.seek(off)
                        blob = f.read(sz)
                        f.seek(cur_pos)
                        sub_cnt = struct.unpack_from("<I", blob, 0)[0]
                        subfiles = []
                        for si in range(sub_cnt):
                            so, ss = struct.unpack_from("<II", blob, 4 + si * 8)
                            subfiles.append({"index": si, "offset": so, "size_bytes": ss})
                        overlay_316869e = {
                            "res_id": 316869,
                            "filename": "316869E.bin",
                            "dpk_part": dp.name,
                            "rel_path": rel_s,
                            "offset": off,
                            "size_bytes": sz,
                            "sha256": hashlib.sha256(blob).hexdigest().upper(),
                            "regions_present": ["E"],
                            "subfile_count": sub_cnt,
                            "subfiles": subfiles,
                            "steam_table_name": steam_rows.get(316869, {}).get("name", ""),
                            "note": (
                                "Only E variant (res/316869e.bin) exists on disk in DW8_DLC_00.dpk. "
                                "SteamDB maps 316869 to JAPANESE VOICE OPTION; Phase C M3.10/M3.11 "
                                "explicitly tracks VFS access and Simplified Chinese overlay checks."
                            ),
                        }

    dlc_list: List[dict] = []
    for rid in sorted(manifests.keys()):
        m = manifests[rid]
        sr = steam_rows.get(rid, {})
        dlc_list.append({
            "dlc_index": len(dlc_list),
            "res_id": rid,
            "steam_appid": sr.get("appid", rid),
            "legacy_alias": exe_aliases.get(rid, sr.get("legacy_alias", 0)),
            "name": sr.get("name", f"DW8XLCE DLC {rid}"),
            "dpk_part": m["dpk"],
            "manifest_variants": sorted(m["variants"].keys()),
            "manifest_files": m["variants"],
        })

    if not overlay_316869e:
        raise ValueError("res/316869e.bin not found in DPK archives")
    return dlc_list, overlay_316869e


def _extract_bgm(assets_dir: Path, sc_raw: List[bytes]) -> Tuple[List[dict], List[dict]]:
    bgm_scan = corpus.scan_bgm_files(assets_dir)
    if not bgm_scan["ok"]:
        raise ValueError(f"BGM scan failed during extraction: {bgm_scan['errors'][:5]}")

    tracks: List[dict] = []
    for t in bgm_scan["tracks"]:
        fn = t["filename"]
        bgm_id = int(fn[1:-4])
        tracks.append({
            "bgm_id": bgm_id,
            "filename": fn,
            "size_bytes": t["size_bytes"],
            "format": t["format"],
            "stream_count": t["stream_count"],
            "streams": [
                {
                    "label": s["label"],
                    "channels": s["channels"],
                    "sample_rate": s["sample_rate"],
                    "total_samples": s["total_samples"],
                    "loop_samples": s["loop_samples"],
                    "loops": s["loops"],
                    "duration_s": s["duration_s"],
                    "loop_s": s["loop_s"],
                }
                for s in t["streams"]
            ],
        })

    # Extract official soundtrack titles from XL13 sub[5]
    titles: List[dict] = []
    for idx in list(range(12053, 12134)) + list(range(12138, 12157)):
        if idx < len(sc_raw) and sc_raw[idx]:
            titles.append({
                "xl13_idx": idx,
                "title": _decode_sc(sc_raw[idx]).strip(),
            })
    return tracks, titles


def _extract_fmv(assets_dir: Path, sc_raw: List[bytes], tc_raw: List[bytes]) -> Tuple[List[dict], List[dict]]:
    res_dir = assets_dir / "RES"
    hd_list: List[dict] = []
    missing_slots: List[dict] = []
    for fmv_id in range(48):
        hf = res_dir / f"H{fmv_id:05d}.bin"
        mf = res_dir / f"M{fmv_id:05d}.bin"
        jf = res_dir / f"J{fmv_id:05d}.bin"
        xl_idx = 12601 + fmv_id
        title_sc = _decode_sc(sc_raw[xl_idx]) if xl_idx < len(sc_raw) else ""
        title_tc = _decode_tc(tc_raw[xl_idx]) if xl_idx < len(tc_raw) else ""
        if not hf.is_file():
            missing_slots.append({
                "fmv_id": fmv_id,
                "expected_h_file": hf.name,
                "xl13_idx": xl_idx,
                "title_sc": title_sc,
                "title_tc": title_tc,
            })
            continue
        hd_list.append({
            "fmv_id": fmv_id,
            "h_file": hf.name,
            "h_size_bytes": hf.stat().st_size,
            "m_file": mf.name if mf.is_file() else None,
            "m_size_bytes": mf.stat().st_size if mf.is_file() else 0,
            "j_file": jf.name if jf.is_file() else None,
            "j_size_bytes": jf.stat().st_size if jf.is_file() else 0,
            "xl13_idx": xl_idx,
            "title_sc": title_sc,
            "title_tc": title_tc,
        })
    return hd_list, missing_slots


def extract_all(assets_dir: Path, repo_root: Path) -> dict:
    sc_raw, tc_raw = _load_linkdata0_xl13(assets_dir)

    officers: List[dict] = []
    for off_id in range(82):
        xl_idx = 200 + off_id
        name_sc = _decode_sc(sc_raw[xl_idx])
        name_tc = _decode_tc(tc_raw[xl_idx])
        if not name_sc:
            raise ValueError(f"empty officer name at xl13_idx={xl_idx}")
        officers.append({
            "officer_id": off_id,
            "xl13_idx": xl_idx,
            "name_sc": name_sc,
            "name_tc": name_tc,
            "ex1_desc_sc": _decode_sc(sc_raw[11263 + off_id]),
            "ex2_desc_sc": _decode_sc(sc_raw[11363 + off_id]),
        })

    weapons: List[dict] = []
    wep_indices = [(i, False) for i in range(6400, 6477)] + [(i, True) for i in range(6500, 6505)]
    for wep_id, (xl_idx, is_xl) in enumerate(wep_indices):
        name_sc = _decode_sc(sc_raw[xl_idx])
        name_tc = _decode_tc(tc_raw[xl_idx])
        if not name_sc:
            raise ValueError(f"empty weapon name at xl13_idx={xl_idx}")
        weapons.append({
            "weapon_id": wep_id,
            "xl13_idx": xl_idx,
            "is_xl": is_xl,
            "name_sc": name_sc,
            "name_tc": name_tc,
        })

    stages: List[dict] = []
    for idx in range(7813, 8043):
        if not sc_raw[idx]:
            raise ValueError(f"unexpected empty base stage at xl13_idx={idx}")
        stages.append({
            "stage_id": len(stages),
            "group": "base",
            "xl13_idx": idx,
            "name_sc": _decode_sc(sc_raw[idx]),
            "name_tc": _decode_tc(tc_raw[idx]),
        })
    for idx in range(8173, 8265):
        if not sc_raw[idx]:
            raise ValueError(f"unexpected empty XL stage at xl13_idx={idx}")
        grp = "challenge" if idx >= 8260 else "xl"
        stages.append({
            "stage_id": len(stages),
            "group": grp,
            "xl13_idx": idx,
            "name_sc": _decode_sc(sc_raw[idx]),
            "name_tc": _decode_tc(tc_raw[idx]),
        })

    dlc_list, overlay_316869e = _extract_dpk_dlc_and_overlay(assets_dir, repo_root)
    bgm_tracks, bgm_titles = _extract_bgm(assets_dir, sc_raw)
    fmv_list, fmv_missing = _extract_fmv(assets_dir, sc_raw, tc_raw)

    return {
        "schema_version": "dw8-canonical-ids/v1",
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "sources": {
            "assets_dir": str(assets_dir),
            "launch_exe_sha256": _sha256_file(assets_dir / "Launch.exe"),
            "linkdata_idx_sha256": _sha256_file(assets_dir / "LINKDATA.IDX"),
            "officers": "LINKDATA0.BIN[1] -> lang[0=cp950,1=gbk] -> sub[5] XL13 indices [200..281] (EX1=[11263..11344], EX2=[11363..11444])",
            "weapons": "LINKDATA0.BIN[1] -> lang[0,1] -> sub[5] XL13 indices [6400..6476] (77 base) + [6500..6504] (5 XL)",
            "stages": "LINKDATA0.BIN[1] -> lang[0,1] -> sub[5] XL13 indices [7813..8042] (230 base) + [8173..8259] (87 XL) + [8260..8264] (5 challenge)",
            "dlc": "DW8_DLC_00.dpk res/3*.bin manifests + Launch.exe VA 0x00A03A40 (raw 0x602240) + runtime/win32/steam_dlc_table.c",
            "overlay_316869e": "DW8_DLC_00.dpk:res/316869e.bin",
            "bgm": "RES/B*.bin (_L1G0000/KOVS/ATSL) + XL13 sub[5] titles [12053..12133, 12138..12156]",
            "fmv": "RES/{H,M,J}*.bin + XL13 sub[5] indices [12601..12648] (slot 35 GAME PREVIEWS absent on disk)",
        },
        "counts": {
            "officers": len(officers),
            "weapons": len(weapons),
            "stages_total": len(stages),
            "stages_base": sum(1 for s in stages if s["group"] == "base"),
            "stages_xl": sum(1 for s in stages if s["group"] == "xl"),
            "stages_challenge": sum(1 for s in stages if s["group"] == "challenge"),
            "dlc": len(dlc_list),
            "bgm_files": len(bgm_tracks),
            "bgm_kovs_streams": sum(t["stream_count"] for t in bgm_tracks),
            "bgm_titles_xl13": len(bgm_titles),
            "fmv_hd": len(fmv_list),
            "fmv_sd": sum(1 for f in fmv_list if f["m_file"]),
            "fmv_jp_voice": sum(1 for f in fmv_list if f["j_file"]),
        },
        "officers": officers,
        "weapons": weapons,
        "stages": stages,
        "dlc": dlc_list,
        "overlay_316869e": overlay_316869e,
        "bgm": bgm_tracks,
        "bgm_titles_xl13": bgm_titles,
        "fmv": fmv_list,
        "fmv_missing_slots": fmv_missing,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Extract authoritative DW8XLCE canonical ID tables")
    parser.add_argument(
        "--assets-dir",
        type=Path,
        default=Path.home() / "workspace" / "DW8_Canonical",
        help="Path to DW8_Canonical directory (read-only)",
    )
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=Path(__file__).resolve().parent.parent.parent,
        help="Path to dw8-recomp repository root",
    )
    parser.add_argument(
        "--out-json",
        type=Path,
        default=Path(__file__).resolve().parent.parent.parent / "tests" / "fixtures" / "dw8_canonical_ids.json",
        help="Destination JSON path",
    )
    args = parser.parse_args(argv)

    payload = extract_all(args.assets_dir, args.repo_root)
    args.out_json.parent.mkdir(parents=True, exist_ok=True)
    args.out_json.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    c = payload["counts"]
    print(
        f"[extract_dw8_id_tables] PASS -> {args.out_json} | "
        f"officers={c['officers']} weapons={c['weapons']} stages={c['stages_total']} "
        f"dlc={c['dlc']} bgm={c['bgm_files']}({c['bgm_kovs_streams']} streams) "
        f"fmv={c['fmv_hd']}H/{c['fmv_sd']}M/{c['fmv_jp_voice']}J"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
