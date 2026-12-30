#!/usr/bin/env python3
"""
tools/sim/compute_coverage_ledger.py

Phase C M3.11 (WP-C10): Compute authoritative `coverage_ledger.json`
(`dw8-coverage-ledger/v1`) from:
  1. `tests/fixtures/dw8_canonical_ids.json` (`dw8-canonical-ids/v1`)
  2. Offline corpus scan report JSON (from `scan_dw8_full_corpus.py`)
  3. Bot matrix results JSON (`dw8-bot-matrix-results/v1`, from M3.10 runner)

Hard fail-closed coverage gates (RT-C11):
  - Offline corpus: ok == True and total_corrupt == 0 (all LINKDATA/DPK/FMV/BGM)
  - Runtime Stages: 100% of target playable stage set
  - Runtime Officers: 82 / 82 (100%)
  - Runtime Weapons: 82 / 82 (100%)
  - Runtime DLC: 21 / 21 (100% visible & loadable)
  - Runtime 316869E.bin overlay: explicitly loaded == True
  - Runtime Asset families: >= 95.0%
  - Unbound shader attribution: every unbound shader must carry a non-empty reason

Input schema `dw8-bot-matrix-results/v1`:
  {
    "schema_version": "dw8-bot-matrix-results/v1",
    "run_id": "...",
    "timestamp_utc": "...",
    "wall_clock_s": 0.0,
    "wave2_pso_misses": 0,
    "max_vuid": 0,
    "max_sim_viol": 0,
    "rss_soak": {"slope_mib_per_battle": 0.0, "peak_mib": 0.0, "battles_measured": 8},
    "asset_families_total": ["..."],
    "target_stage_ids": [0, 1, ...],   # optional; defaults to all canonical stages
    "scenes": [
      {
        "scene_id": "...",
        "verdict": "PASS" | "FLAKY" | "NAV_FAIL" | "FAIL",
        "fail_class": null | "CRASH_OR_HANG" | ...,
        "stage_id": 0,
        "officer_id": 0,
        "weapon_ids": [0, 1],
        "dlc_ids_visible": [316440, ...],
        "fmv_ids_played": [0, ...],
        "bgm_ids_played": [0, ...],
        "overlay_316869e_loaded": true,
        "asset_families_touched": ["..."],
        "unbound_shaders": [{"shader_hash": "0x...", "reason": "..."}],
        "dxvk_ssim": 0.992,
        "dxvk_psnr": 39.5,
        "min_patch_ssim": 0.971,
        "rss_peak_mib": 2048.0,
        "diag_zip_path": "...",
        "screenshot_paths": ["..."],
        "log_path": "...",
        "elapsed_s": 42.0
      }
    ]
  }

Exit codes:
  0  all hard coverage gates PASS (`overall_pass: true`)
  1  one or more coverage gates FAILED (`overall_pass: false`)
  2  invalid input file or schema error
"""

from __future__ import annotations

import argparse
import json
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Set, Tuple

CANONICAL_IDS_SCHEMA = "dw8-canonical-ids/v1"
MATRIX_RESULTS_SCHEMA = "dw8-bot-matrix-results/v1"
COVERAGE_LEDGER_SCHEMA = "dw8-coverage-ledger/v1"

VALID_VERDICTS = ("PASS", "FLAKY", "NAV_FAIL", "FAIL")
CREDITED_VERDICTS = ("PASS", "FLAKY")  # NAV_FAIL / FAIL never count as verified coverage
PRODUCT_FAIL_CLASSES = (
    "CRASH_OR_HANG",
    "VVL_OR_SIM_VIOLATION",
    "VISUAL_ARTIFACT_FAIL",
    "DETERMINISM_DIVERGENCE",
    "AUDIO_CLIP_OR_SILENT",
    "RSS_LEAK_FAIL",
    "CONTENT_OR_DLC_MISSING",
)

MIN_ASSET_FAMILY_COVERAGE_PCT = 95.0
EXPECTED_OFFICERS = 82
EXPECTED_WEAPONS = 82
EXPECTED_DLC = 21


class SchemaError(ValueError):
    """Raised when an input JSON fails structural schema validation."""


def _load_json(path: Path, label: str) -> Dict[str, Any]:
    if not path.is_file():
        raise SchemaError(f"missing {label}: {path}")
    try:
        obj = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise SchemaError(f"invalid JSON in {label} ({path}): {exc}") from exc
    if not isinstance(obj, dict):
        raise SchemaError(f"{label} must be a JSON object: {path}")
    return obj


def _pct(covered: int, total: int) -> float:
    if total <= 0:
        return 0.0
    return round((100.0 * covered) / float(total), 2)


def _check_offline_corpus(corpus: Dict[str, Any]) -> Tuple[Dict[str, Any], List[str]]:
    reasons: List[str] = []
    ok = bool(corpus.get("ok") is True)
    total_corrupt = corpus.get("total_corrupt")
    if not isinstance(total_corrupt, int) or total_corrupt != 0:
        reasons.append(f"offline_corpus: total_corrupt={total_corrupt!r} (expected 0)")
    if not ok:
        reasons.append(f"offline_corpus: ok={corpus.get('ok')!r} (expected True)")

    sections = corpus.get("sections")
    if not isinstance(sections, dict):
        reasons.append("offline_corpus: missing 'sections' object")
        return {
            "ok": False,
            "total_corrupt": total_corrupt,
            "sections": {},
            "coverage_pct": 0.0,
        }, reasons

    sec_summary: Dict[str, Dict[str, Any]] = {}
    for sec_name in ("linkdata", "dpk", "fmv", "bgm"):
        sec = sections.get(sec_name)
        if not isinstance(sec, dict):
            reasons.append(f"offline_corpus: missing section '{sec_name}'")
            sec_summary[sec_name] = {"ok": False, "corrupt": None}
            continue
        sec_ok = bool(sec.get("ok") is True)
        sec_corrupt = sec.get("corrupt")
        if not sec_ok or sec_corrupt != 0:
            reasons.append(f"offline_corpus.{sec_name}: ok={sec_ok} corrupt={sec_corrupt!r}")
        entry: Dict[str, Any] = {"ok": sec_ok, "corrupt": sec_corrupt}
        if sec_name == "linkdata":
            entry["nonempty_entries"] = sec.get("nonempty_entries")
        elif sec_name == "dpk":
            entry["entries_total"] = sec.get("entries_total")
            entry["dlc_manifests_unique"] = sec.get("dlc_manifests_unique")
            ov = sec.get("overlay_316869e")
            entry["overlay_316869e_ok"] = bool(isinstance(ov, dict) and ov.get("ok") is True)
            if not entry["overlay_316869e_ok"]:
                reasons.append("offline_corpus.dpk: overlay_316869e verification failed")
        elif sec_name == "fmv":
            entry["files_total"] = sec.get("files_total")
            entry["video_first_mid_last_ok"] = sec.get("video_first_mid_last_ok")
            entry["video_files"] = sec.get("video_files")
            entry["pts_dts_regressions_total"] = sec.get("pts_dts_regressions_total")
            if entry["pts_dts_regressions_total"] not in (0, None):
                reasons.append(f"offline_corpus.fmv: pts_dts_regressions_total={entry['pts_dts_regressions_total']}")
        elif sec_name == "bgm":
            entry["files_total"] = sec.get("bgm_files", sec.get("files_total"))
            entry["streams_total"] = sec.get("total_kovs_streams", sec.get("streams_total"))
        sec_summary[sec_name] = entry

    all_ok = len(reasons) == 0
    return {
        "ok": all_ok,
        "total_corrupt": total_corrupt,
        "sections": sec_summary,
        "coverage_pct": 100.0 if all_ok else 0.0,
    }, reasons


def compute_coverage_ledger(
    canonical_ids: Dict[str, Any],
    offline_corpus: Dict[str, Any],
    matrix_results: Dict[str, Any],
    min_asset_family_pct: float = MIN_ASSET_FAMILY_COVERAGE_PCT,
    target_stage_ids_override: Optional[Set[int]] = None,
    stage_target_mode: str = "all",
    require_fmv_bgm_100: bool = False,
) -> Dict[str, Any]:
    """Validate inputs and compute `dw8-coverage-ledger/v1`."""
    if canonical_ids.get("schema_version") != CANONICAL_IDS_SCHEMA:
        raise SchemaError(
            f"canonical_ids schema_version={canonical_ids.get('schema_version')!r} != {CANONICAL_IDS_SCHEMA!r}"
        )
    if matrix_results.get("schema_version") != MATRIX_RESULTS_SCHEMA:
        raise SchemaError(
            f"matrix_results schema_version={matrix_results.get('schema_version')!r} != {MATRIX_RESULTS_SCHEMA!r}"
        )
    scenes = matrix_results.get("scenes")
    if not isinstance(scenes, list):
        raise SchemaError("matrix_results.scenes must be a list")

    # Build canonical lookup maps
    officers_map: Dict[int, str] = {
        int(o["officer_id"]): str(o.get("name_sc") or o.get("name_tc") or o["officer_id"])
        for o in canonical_ids.get("officers", [])
        if isinstance(o, dict) and "officer_id" in o
    }
    weapons_map: Dict[int, str] = {
        int(w["weapon_id"]): str(w.get("name_sc") or w.get("name_tc") or w["weapon_id"])
        for w in canonical_ids.get("weapons", [])
        if isinstance(w, dict) and "weapon_id" in w
    }
    stages_map: Dict[int, str] = {
        int(s["stage_id"]): str(s.get("name_sc") or s.get("name_tc") or s["stage_id"])
        for s in canonical_ids.get("stages", [])
        if isinstance(s, dict) and "stage_id" in s
    }
    dlc_by_res_id: Dict[int, str] = {}
    dlc_index_to_res: Dict[int, int] = {}
    for d in canonical_ids.get("dlc", []):
        if isinstance(d, dict) and "res_id" in d:
            rid = int(d["res_id"])
            dlc_by_res_id[rid] = str(d.get("name") or rid)
            if "dlc_index" in d:
                dlc_index_to_res[int(d["dlc_index"])] = rid
    fmv_ids_all: Set[int] = {
        int(f["fmv_id"])
        for f in canonical_ids.get("fmv", [])
        if isinstance(f, dict) and "fmv_id" in f
    }
    bgm_ids_all: Set[int] = {
        int(b["bgm_id"])
        for b in canonical_ids.get("bgm", [])
        if isinstance(b, dict) and "bgm_id" in b
    }

    # Target stage set: explicit override, canonical bot catalog (135 playable stages), or full XL13 catalog (322)
    raw_target_stages = matrix_results.get("target_stage_ids")
    if target_stage_ids_override is not None:
        target_stages: Set[int] = set(target_stage_ids_override)
    elif isinstance(raw_target_stages, list) and len(raw_target_stages) > 0:
        target_stages = {int(sid) for sid in raw_target_stages}
    else:
        target_stages = set(stages_map.keys())

    # Asset family universe
    raw_families_total = matrix_results.get("asset_families_total")
    asset_families_total: Set[str] = set()
    if isinstance(raw_families_total, list):
        asset_families_total = {str(x).strip() for x in raw_families_total if str(x).strip()}

    # Tally runtime coverage strictly from credited scenes (PASS or FLAKY)
    covered_stages: Set[int] = set()
    covered_officers: Set[int] = set()
    covered_weapons: Set[int] = set()
    covered_dlc: Set[int] = set()
    covered_fmv: Set[int] = set()
    covered_bgm: Set[int] = set()
    covered_asset_families: Set[str] = set()
    overlay_scenes: List[str] = []
    excluded_uncredited: List[Dict[str, str]] = []
    unbound_map: Dict[str, Dict[str, Any]] = {}
    unattributed_unbound: List[str] = []

    verdict_counts: Dict[str, int] = {v: 0 for v in VALID_VERDICTS}
    for sc in scenes:
        if not isinstance(sc, dict):
            raise SchemaError("each item in matrix_results.scenes must be an object")
        sid = str(sc.get("scene_id") or "<unknown>")
        verdict = str(sc.get("verdict") or "")
        if verdict not in VALID_VERDICTS:
            raise SchemaError(f"scene {sid}: invalid verdict={verdict!r} (expected one of {VALID_VERDICTS})")
        verdict_counts[verdict] += 1

        # Collect unbound shader attributions from ALL scenes (even failing ones help triage)
        for u in sc.get("unbound_shaders") or []:
            if isinstance(u, dict):
                sh = str(u.get("shader_hash") or "").strip()
                reason = str(u.get("reason") or "").strip()
            else:
                sh = str(u).strip()
                reason = ""
            if not sh:
                continue
            rec = unbound_map.setdefault(sh, {"shader_hash": sh, "reason": reason, "scene_ids": []})
            if not rec["reason"] and reason:
                rec["reason"] = reason
            if sid not in rec["scene_ids"]:
                rec["scene_ids"].append(sid)

        if verdict not in CREDITED_VERDICTS:
            excluded_uncredited.append({
                "scene_id": sid,
                "verdict": verdict,
                "fail_class": str(sc.get("fail_class") or ""),
            })
            continue

        if sc.get("stage_id") is not None:
            st_id = int(sc["stage_id"])
            if st_id in target_stages:
                covered_stages.add(st_id)
        if sc.get("officer_id") is not None:
            oid = int(sc["officer_id"])
            if oid in officers_map:
                covered_officers.add(oid)
        for w in sc.get("weapon_ids") or []:
            wid = int(w)
            if wid in weapons_map:
                covered_weapons.add(wid)
        for d in sc.get("dlc_ids_visible") or []:
            di = int(d)
            if di in dlc_by_res_id:
                covered_dlc.add(di)
            elif di in dlc_index_to_res:
                covered_dlc.add(dlc_index_to_res[di])
        for f in sc.get("fmv_ids_played") or []:
            fid = int(f)
            if fid in fmv_ids_all:
                covered_fmv.add(fid)
        for b in sc.get("bgm_ids_played") or []:
            bid = int(b)
            if bid in bgm_ids_all:
                covered_bgm.add(bid)
        if sc.get("overlay_316869e_loaded") is True:
            overlay_scenes.append(sid)
        for fam in sc.get("asset_families_touched") or []:
            fn = str(fam).strip()
            if fn:
                covered_asset_families.add(fn)

    # Check unbound shader attribution completeness
    unbound_entries = [unbound_map[k] for k in sorted(unbound_map.keys())]
    for ue in unbound_entries:
        if not ue["reason"]:
            unattributed_unbound.append(ue["shader_hash"])

    # Compute missing diffs
    missing_stages = sorted(target_stages - covered_stages)
    missing_officers = sorted(set(officers_map.keys()) - covered_officers)
    missing_weapons = sorted(set(weapons_map.keys()) - covered_weapons)
    missing_dlc = sorted(set(dlc_by_res_id.keys()) - covered_dlc)
    missing_fmv = sorted(fmv_ids_all - covered_fmv)
    missing_bgm = sorted(bgm_ids_all - covered_bgm)
    if asset_families_total:
        fam_covered_in_universe = covered_asset_families & asset_families_total
        missing_families = sorted(asset_families_total - covered_asset_families)
        fam_cov_pct = _pct(len(fam_covered_in_universe), len(asset_families_total))
        fam_cov_n = len(fam_covered_in_universe)
        fam_tot_n = len(asset_families_total)
    else:
        missing_families = []
        fam_cov_pct = 0.0
        fam_cov_n = len(covered_asset_families)
        fam_tot_n = 0

    offline_info, blocking_reasons = _check_offline_corpus(offline_corpus)

    # Hard runtime coverage assertions (RT-C11)
    if len(officers_map) != EXPECTED_OFFICERS:
        blocking_reasons.append(f"canonical_ids: expected {EXPECTED_OFFICERS} officers, got {len(officers_map)}")
    if len(weapons_map) != EXPECTED_WEAPONS:
        blocking_reasons.append(f"canonical_ids: expected {EXPECTED_WEAPONS} weapons, got {len(weapons_map)}")
    if len(dlc_by_res_id) != EXPECTED_DLC:
        blocking_reasons.append(f"canonical_ids: expected {EXPECTED_DLC} DLCs, got {len(dlc_by_res_id)}")

    if missing_stages:
        sample = [f"{s}:{stages_map.get(s, s)}" for s in missing_stages[:5]]
        blocking_reasons.append(f"runtime.stages: {len(covered_stages)}/{len(target_stages)} missing={len(missing_stages)} ({sample})")
    if missing_officers:
        sample = [f"{o}:{officers_map[o]}" for o in missing_officers[:5]]
        blocking_reasons.append(f"runtime.officers: {len(covered_officers)}/{len(officers_map)} missing={len(missing_officers)} ({sample})")
    if missing_weapons:
        sample = [f"{w}:{weapons_map[w]}" for w in missing_weapons[:5]]
        blocking_reasons.append(f"runtime.weapons: {len(covered_weapons)}/{len(weapons_map)} missing={len(missing_weapons)} ({sample})")
    if missing_dlc:
        sample = [f"{d}:{dlc_by_res_id[d]}" for d in missing_dlc[:5]]
        blocking_reasons.append(f"runtime.dlc: {len(covered_dlc)}/{len(dlc_by_res_id)} missing={len(missing_dlc)} ({sample})")
    if require_fmv_bgm_100:
        if missing_fmv:
            blocking_reasons.append(f"runtime.fmv: {len(covered_fmv)}/{len(fmv_ids_all)} missing={len(missing_fmv)} ({missing_fmv[:5]})")
        if missing_bgm:
            blocking_reasons.append(f"runtime.bgm: {len(covered_bgm)}/{len(bgm_ids_all)} missing={len(missing_bgm)} ({missing_bgm[:5]})")
    overlay_loaded = len(overlay_scenes) > 0
    if not overlay_loaded:
        blocking_reasons.append("runtime.overlay_316869e: NOT loaded/verified in any credited scene")
    if fam_tot_n == 0:
        blocking_reasons.append("runtime.asset_families: asset_families_total is empty")
    elif fam_cov_pct < min_asset_family_pct:
        blocking_reasons.append(
            f"runtime.asset_families: {fam_cov_n}/{fam_tot_n} ({fam_cov_pct:.2f}%) < {min_asset_family_pct:.2f}% "
            f"missing={missing_families[:8]}"
        )
    if unattributed_unbound:
        blocking_reasons.append(
            f"runtime.unbound_shaders: {len(unattributed_unbound)} shader(s) missing attribution reason ({unattributed_unbound[:5]})"
        )

    overall_pass = len(blocking_reasons) == 0
    return {
        "schema_version": COVERAGE_LEDGER_SCHEMA,
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "run_id": matrix_results.get("run_id", ""),
        "overall_pass": overall_pass,
        "blocking_reasons": blocking_reasons,
        "verdict_counts": verdict_counts,
        "excluded_uncredited_scenes": excluded_uncredited,
        "offline": offline_info,
        "runtime": {
            "stages": {
                "covered": len(covered_stages),
                "total": len(target_stages),
                "canonical_xl13_total": len(stages_map),
                "target_mode": stage_target_mode,
                "coverage_pct": _pct(len(covered_stages), len(target_stages)),
                "missing_ids": missing_stages,
                "missing_names": [stages_map.get(s, str(s)) for s in missing_stages],
                "ok": len(missing_stages) == 0 and len(target_stages) > 0,
            },
            "officers": {
                "covered": len(covered_officers),
                "total": len(officers_map),
                "coverage_pct": _pct(len(covered_officers), len(officers_map)),
                "missing_ids": missing_officers,
                "missing_names": [officers_map[o] for o in missing_officers],
                "ok": len(missing_officers) == 0 and len(officers_map) == EXPECTED_OFFICERS,
            },
            "weapons": {
                "covered": len(covered_weapons),
                "total": len(weapons_map),
                "coverage_pct": _pct(len(covered_weapons), len(weapons_map)),
                "missing_ids": missing_weapons,
                "missing_names": [weapons_map[w] for w in missing_weapons],
                "ok": len(missing_weapons) == 0 and len(weapons_map) == EXPECTED_WEAPONS,
            },
            "dlc": {
                "covered": len(covered_dlc),
                "total": len(dlc_by_res_id),
                "coverage_pct": _pct(len(covered_dlc), len(dlc_by_res_id)),
                "missing_ids": missing_dlc,
                "missing_names": [dlc_by_res_id[d] for d in missing_dlc],
                "ok": len(missing_dlc) == 0 and len(dlc_by_res_id) == EXPECTED_DLC,
            },
            "overlay_316869e": {
                "loaded": overlay_loaded,
                "scenes_loaded": sorted(set(overlay_scenes)),
                "ok": overlay_loaded,
            },
            "fmv": {
                "covered": len(covered_fmv),
                "total": len(fmv_ids_all),
                "coverage_pct": _pct(len(covered_fmv), len(fmv_ids_all)),
                "missing_ids": missing_fmv,
            },
            "bgm": {
                "covered": len(covered_bgm),
                "total": len(bgm_ids_all),
                "coverage_pct": _pct(len(covered_bgm), len(bgm_ids_all)),
                "missing_ids": missing_bgm,
            },
            "asset_families": {
                "covered": fam_cov_n,
                "total": fam_tot_n,
                "coverage_pct": fam_cov_pct,
                "threshold_pct": min_asset_family_pct,
                "missing_families": missing_families,
                "ok": fam_tot_n > 0 and fam_cov_pct >= min_asset_family_pct,
            },
            "unbound_shaders": {
                "count": len(unbound_entries),
                "unattributed_count": len(unattributed_unbound),
                "entries": unbound_entries,
                "ok": len(unattributed_unbound) == 0,
            },
        },
    }


def _load_catalog_stage_ids(scenes_dir: Path) -> Set[int]:
    if not scenes_dir.is_dir():
        raise SchemaError(f"missing --scenes-dir: {scenes_dir}")
    stage_ids: Set[int] = set()
    for p in sorted(scenes_dir.glob("*.json")):
        if p.name == "catalog_index.json":
            continue
        obj = _load_json(p, f"scene suite {p.name}")
        for sc in obj.get("scenes") or []:
            if isinstance(sc, dict) and isinstance(sc.get("stage_id"), int) and not isinstance(sc.get("stage_id"), bool):
                stage_ids.add(int(sc["stage_id"]))
    if not stage_ids:
        raise SchemaError(f"no playable stage_ids found in {scenes_dir}")
    return stage_ids


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Compute Phase C M3.11 coverage_ledger.json.")
    ap.add_argument("--canonical-ids", required=True, help="Path to tests/fixtures/dw8_canonical_ids.json")
    ap.add_argument("--offline-report", "--corpus-scan", dest="offline_report", required=True, help="Path to corpus_scan_report.json")
    ap.add_argument("--matrix-results", required=True, help="Path to bot matrix results JSON (dw8-bot-matrix-results/v1)")
    ap.add_argument("--scenes-dir", default="", help="Optional tests/bot_scenes directory for --stage-target-mode catalog")
    ap.add_argument("--stage-target-mode", choices=("all", "catalog"), default="all", help="Stage denominator: all (322 XL13) or catalog (135 playable scenes)")
    ap.add_argument("--out", required=True, help="Output path for coverage_ledger.json")
    ap.add_argument("--min-asset-family-pct", type=float, default=MIN_ASSET_FAMILY_COVERAGE_PCT)
    args = ap.parse_args(argv)

    try:
        canonical = _load_json(Path(args.canonical_ids), "canonical_ids")
        offline = _load_json(Path(args.offline_report), "offline_report")
        matrix = _load_json(Path(args.matrix_results), "matrix_results")
        stage_override: Optional[Set[int]] = None
        require_fmv_bgm = False
        if args.stage_target_mode == "catalog":
            if not args.scenes_dir:
                raise SchemaError("--stage-target-mode catalog requires --scenes-dir")
            stage_override = _load_catalog_stage_ids(Path(args.scenes_dir))
            require_fmv_bgm = True
        ledger = compute_coverage_ledger(
            canonical_ids=canonical,
            offline_corpus=offline,
            matrix_results=matrix,
            min_asset_family_pct=args.min_asset_family_pct,
            target_stage_ids_override=stage_override,
            stage_target_mode=args.stage_target_mode,
            require_fmv_bgm_100=require_fmv_bgm,
        )
    except SchemaError as exc:
        print(f"[coverage_ledger] SCHEMA ERROR: {exc}", file=sys.stderr)
        return 2

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(ledger, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    rt = ledger["runtime"]
    print(
        f"[coverage_ledger] overall_pass={ledger['overall_pass']} "
        f"offline={ledger['offline']['coverage_pct']:.1f}% "
        f"stages={rt['stages']['covered']}/{rt['stages']['total']} "
        f"officers={rt['officers']['covered']}/{rt['officers']['total']} "
        f"weapons={rt['weapons']['covered']}/{rt['weapons']['total']} "
        f"dlc={rt['dlc']['covered']}/{rt['dlc']['total']} "
        f"316869e={rt['overlay_316869e']['loaded']} "
        f"asset_fam={rt['asset_families']['coverage_pct']:.1f}% "
        f"unbound={rt['unbound_shaders']['count']} -> {out_path}"
    )
    if ledger["blocking_reasons"]:
        for r in ledger["blocking_reasons"]:
            print(f"  [FAIL] {r}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
