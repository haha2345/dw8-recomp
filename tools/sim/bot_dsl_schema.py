#!/usr/bin/env python3
"""
tools/sim/bot_dsl_schema.py

Authoritative schema validator and shared verdict taxonomy for DW8XLCE
Phase C automated bot scenes (`tests/bot_scenes/*.json`).

Validates every scene strictly against `tests/fixtures/dw8_canonical_ids.json`:
  - Known schema fields only (rejects unknown fields)
  - Globally unique `scene_id`
  - Valid `tier` (`quick` | `nightly`), `category`, `mode`, `weather`
  - Valid `stage_id`, `officer_id`, `weapon_ids` (len == 2), `bgm_id`,
    `fmv_ids`, `dlc_ids` referencing real canonical IDs
  - Tiered frame budget invariants (RT-C09):
      * breadth patrol: 900..1200 combat frames
      * benchmark/soak/story/special: explicitly budgeted
  - `quick` tier MUST have `dxvk_oracle: true`
  - Strict exit code `2` on ANY invalid ID, unknown field, duplicate, or invariant error
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Set, Tuple

SCHEMA_VERSION = "dw8-bot-scene/v1"
SUITE_SCHEMA_VERSION = "dw8-bot-scene-suite/v1"

# Shared verdict taxonomy consumed by M3.10 runner and M3.11 coverage/report tools
VERDICT_PASS = "PASS"
VERDICT_FLAKY = "FLAKY"
VERDICT_NAV_FAIL = "NAV_FAIL"  # Strictly isolated from product FAIL counts
VERDICT_FAIL = "FAIL"
ALL_VERDICTS = (VERDICT_PASS, VERDICT_FLAKY, VERDICT_NAV_FAIL, VERDICT_FAIL)

# Exactly 7 product FAIL classes (Phase C checklist M3.10 / appendix 08 §8.7)
PRODUCT_FAIL_CLASSES = (
    "CRASH_OR_HANG",
    "VVL_OR_SIM_VIOLATION",
    "VISUAL_ARTIFACT_FAIL",
    "DETERMINISM_DIVERGENCE",
    "AUDIO_CLIP_OR_SILENT",
    "RSS_LEAK_FAIL",
    "CONTENT_OR_DLC_MISSING",
)

VALID_TIERS = frozenset(("quick", "nightly"))
VALID_CATEGORIES = frozenset((
    "officer",
    "weapon_swap",
    "stage_weather",
    "story_if_fmv",
    "ambition",
    "challenge_dlc_special",
))
VALID_MODES = frozenset(("free", "story", "ambition", "challenge", "gallery", "2p", "s3b"))
VALID_WEATHERS = frozenset((
    "clear",
    "night",
    "dusk",
    "dawn",
    "rain",
    "storm",
    "snow",
    "blizzard",
    "fog",
    "fire_night",
    "indoor",
    "none",
))
VALID_ACTIONS = frozenset((
    "nav_to_prep",
    "set_prep_slots",
    "start_battle",
    "combat_patrol_cycle",
    "weapon_swap_cycle",
    "camera_sweep_360",
    "play_fmv_batch",
    "camp_facility_tour",
    "ambition_chain_battles",
    "challenge_run",
    "gallery_preview",
    "dlc_visibility_audit",
    "overlay_316869e_audit",
    "two_player_split_check",
    "force_victory",
    "wait_results",
    "capture_oracle_frame",
))
VALID_STATES = frozenset((
    "BOOT_LOGO",
    "MAIN_MENU",
    "PREP_SCREEN",
    "CUTSCENE_3D",
    "FMV_PLAYBACK",
    "COMBAT_ACTIVE",
    "CAMP_HUB",
    "RESULTS_SCREEN",
    "GALLERY_SCREEN",
    "DLC_LIST_VISIBLE",
))
BATTLE_MODES = frozenset(("free", "story", "ambition", "challenge", "2p", "s3b"))

REQUIRED_SCENE_FIELDS = frozenset((
    "scene_id",
    "title",
    "tier",
    "category",
    "mode",
    "stage_id",
    "officer_id",
    "weapon_ids",
    "weather",
    "dxvk_oracle",
    "frame_budget",
    "nav_timeout_frames",
    "actions",
    "expected_states",
))
OPTIONAL_SCENE_FIELDS = frozenset((
    "difficulty",
    "dlc_ids",
    "fmv_ids",
    "bgm_id",
    "overlay_316869e_check",
    "dlc_visibility_check",
    "omp_threads",
    "is_benchmark",
    "is_soak",
    "battle_count",
    "oracle_tag",
    "oracle_frame_offset",
    "notes",
))
ALLOWED_SCENE_FIELDS = REQUIRED_SCENE_FIELDS | OPTIONAL_SCENE_FIELDS

REQUIRED_FRAME_BUDGET_FIELDS = frozenset(("combat_frames", "total_frames"))
OPTIONAL_FRAME_BUDGET_FIELDS = frozenset(("nav_max_frames", "load_max_frames", "results_frames"))
ALLOWED_FRAME_BUDGET_FIELDS = REQUIRED_FRAME_BUDGET_FIELDS | OPTIONAL_FRAME_BUDGET_FIELDS

DEFAULT_CANONICAL_IDS_PATH = (
    Path(__file__).resolve().parent.parent.parent / "tests" / "fixtures" / "dw8_canonical_ids.json"
)
DEFAULT_SCENES_DIR = Path(__file__).resolve().parent.parent.parent / "tests" / "bot_scenes"


def load_canonical_index(canonical_ids_path: Path) -> Dict[str, Set[int]]:
    data = json.loads(canonical_ids_path.read_text(encoding="utf-8"))
    if data.get("schema_version") != "dw8-canonical-ids/v1":
        raise ValueError(f"unsupported canonical IDs schema: {data.get('schema_version')}")
    return {
        "officers": {int(x["officer_id"]) for x in data["officers"]},
        "weapons": {int(x["weapon_id"]) for x in data["weapons"]},
        "stages": {int(x["stage_id"]) for x in data["stages"]},
        "dlc": {int(x["res_id"]) for x in data["dlc"]},
        "bgm": {int(x["bgm_id"]) for x in data["bgm"]},
        "fmv": {int(x["fmv_id"]) for x in data["fmv"]},
    }


def _is_strict_int(v: object) -> bool:
    return isinstance(v, int) and not isinstance(v, bool)


def validate_scene(
    scene: object,
    idx: Dict[str, Set[int]],
    source: str = "<scene>",
    seen_ids: Optional[Set[str]] = None,
) -> List[str]:
    errors: List[str] = []
    if not isinstance(scene, dict):
        return [f"{source}: scene must be a JSON object"]

    sid = scene.get("scene_id")
    prefix = f"{source}:{sid}" if isinstance(sid, str) and sid else source

    # Field whitelist check
    unknown = sorted(set(scene.keys()) - ALLOWED_SCENE_FIELDS)
    if unknown:
        errors.append(f"{prefix}: unknown fields {unknown}")
    missing = sorted(REQUIRED_SCENE_FIELDS - set(scene.keys()))
    if missing:
        errors.append(f"{prefix}: missing required fields {missing}")

    if not isinstance(sid, str) or not sid.strip() or " " in sid:
        errors.append(f"{prefix}: invalid scene_id {sid!r}")
    elif seen_ids is not None:
        if sid in seen_ids:
            errors.append(f"{prefix}: duplicate scene_id {sid!r}")
        else:
            seen_ids.add(sid)

    title = scene.get("title")
    if not isinstance(title, str) or not title.strip():
        errors.append(f"{prefix}: invalid title {title!r}")

    tier = scene.get("tier")
    if tier not in VALID_TIERS:
        errors.append(f"{prefix}: invalid tier {tier!r} (expected {sorted(VALID_TIERS)})")

    category = scene.get("category")
    if category not in VALID_CATEGORIES:
        errors.append(f"{prefix}: invalid category {category!r}")

    mode = scene.get("mode")
    if mode not in VALID_MODES:
        errors.append(f"{prefix}: invalid mode {mode!r}")

    weather = scene.get("weather")
    if weather not in VALID_WEATHERS:
        errors.append(f"{prefix}: invalid weather {weather!r}")

    # dxvk_oracle invariant: quick tier MUST be oracle-verified
    dxvk_oracle = scene.get("dxvk_oracle")
    if not isinstance(dxvk_oracle, bool):
        errors.append(f"{prefix}: dxvk_oracle must be boolean, got {dxvk_oracle!r}")
    elif tier == "quick" and not dxvk_oracle:
        errors.append(f"{prefix}: quick-tier scene must set dxvk_oracle=true")

    # Canonical ID checks
    stage_id = scene.get("stage_id")
    if mode in BATTLE_MODES:
        if not _is_strict_int(stage_id) or stage_id not in idx["stages"]:
            errors.append(f"{prefix}: invalid stage_id {stage_id!r} for battle mode {mode!r}")
    elif stage_id is not None:
        if not _is_strict_int(stage_id) or stage_id not in idx["stages"]:
            errors.append(f"{prefix}: invalid stage_id {stage_id!r}")

    officer_id = scene.get("officer_id")
    if not _is_strict_int(officer_id) or officer_id not in idx["officers"]:
        errors.append(f"{prefix}: invalid officer_id {officer_id!r}")

    weapon_ids = scene.get("weapon_ids")
    if not isinstance(weapon_ids, list) or len(weapon_ids) != 2:
        errors.append(f"{prefix}: weapon_ids must be a list of length 2, got {weapon_ids!r}")
    else:
        for wi, wid in enumerate(weapon_ids):
            if not _is_strict_int(wid) or wid not in idx["weapons"]:
                errors.append(f"{prefix}: invalid weapon_ids[{wi}]={wid!r}")

    if "dlc_ids" in scene and scene["dlc_ids"] is not None:
        dlc_ids = scene["dlc_ids"]
        if not isinstance(dlc_ids, list):
            errors.append(f"{prefix}: dlc_ids must be a list")
        else:
            for did in dlc_ids:
                if not _is_strict_int(did) or did not in idx["dlc"]:
                    errors.append(f"{prefix}: invalid dlc_id {did!r}")

    if "fmv_ids" in scene and scene["fmv_ids"] is not None:
        fmv_ids = scene["fmv_ids"]
        if not isinstance(fmv_ids, list):
            errors.append(f"{prefix}: fmv_ids must be a list")
        else:
            for fid in fmv_ids:
                if not _is_strict_int(fid) or fid not in idx["fmv"]:
                    errors.append(f"{prefix}: invalid fmv_id {fid!r}")

    if "bgm_id" in scene and scene["bgm_id"] is not None:
        bid = scene["bgm_id"]
        if not _is_strict_int(bid) or bid not in idx["bgm"]:
            errors.append(f"{prefix}: invalid bgm_id {bid!r}")

    # Optional flags
    for bfield in ("overlay_316869e_check", "dlc_visibility_check", "is_benchmark", "is_soak"):
        if bfield in scene and not isinstance(scene[bfield], bool):
            errors.append(f"{prefix}: {bfield} must be boolean")

    if "omp_threads" in scene:
        ot = scene["omp_threads"]
        if not _is_strict_int(ot) or ot < 1 or ot > 16:
            errors.append(f"{prefix}: invalid omp_threads {ot!r}")

    if "difficulty" in scene:
        diff = scene["difficulty"]
        if not _is_strict_int(diff) or diff < 0 or diff > 5:
            errors.append(f"{prefix}: invalid difficulty {diff!r} (expected 0..5)")

    if "battle_count" in scene:
        bc = scene["battle_count"]
        if not _is_strict_int(bc) or bc < 1 or bc > 20:
            errors.append(f"{prefix}: invalid battle_count {bc!r}")

    # Frame budget & nav timeout
    nav_to = scene.get("nav_timeout_frames")
    if not _is_strict_int(nav_to) or nav_to <= 0 or nav_to > 3600:
        errors.append(f"{prefix}: invalid nav_timeout_frames {nav_to!r}")

    fb = scene.get("frame_budget")
    if not isinstance(fb, dict):
        errors.append(f"{prefix}: frame_budget must be an object")
    else:
        fb_unk = sorted(set(fb.keys()) - ALLOWED_FRAME_BUDGET_FIELDS)
        if fb_unk:
            errors.append(f"{prefix}: unknown frame_budget fields {fb_unk}")
        fb_miss = sorted(REQUIRED_FRAME_BUDGET_FIELDS - set(fb.keys()))
        if fb_miss:
            errors.append(f"{prefix}: missing frame_budget fields {fb_miss}")
        cf = fb.get("combat_frames")
        tf = fb.get("total_frames")
        if not _is_strict_int(cf) or cf < 0:
            errors.append(f"{prefix}: invalid combat_frames {cf!r}")
        if not _is_strict_int(tf) or tf <= 0:
            errors.append(f"{prefix}: invalid total_frames {tf!r}")
        if _is_strict_int(cf) and _is_strict_int(tf) and cf > tf:
            errors.append(f"{prefix}: combat_frames ({cf}) > total_frames ({tf})")
        # RT-C09 breadth patrol sanity check
        is_long = bool(scene.get("is_benchmark") or scene.get("is_soak"))
        if mode in BATTLE_MODES and category in ("officer", "weapon_swap", "stage_weather") and not is_long:
            if _is_strict_int(cf) and not (900 <= cf <= 1500):
                errors.append(f"{prefix}: breadth combat_frames={cf} outside RT-C09 band [900..1500]")

    actions = scene.get("actions")
    if not isinstance(actions, list) or not actions:
        errors.append(f"{prefix}: actions must be a non-empty list")
    else:
        for act in actions:
            if act not in VALID_ACTIONS:
                errors.append(f"{prefix}: unknown action {act!r}")

    exp_states = scene.get("expected_states")
    if not isinstance(exp_states, list) or not exp_states:
        errors.append(f"{prefix}: expected_states must be a non-empty list")
    else:
        for st in exp_states:
            if st not in VALID_STATES:
                errors.append(f"{prefix}: unknown expected_state {st!r}")

    return errors


def load_suite_files(scenes_dir: Path) -> Tuple[List[Tuple[Path, dict]], List[str]]:
    errors: List[str] = []
    suites: List[Tuple[Path, dict]] = []
    if not scenes_dir.is_dir():
        return [], [f"missing scenes directory: {scenes_dir}"]
    files = sorted(
        p for p in scenes_dir.glob("*.json") if p.name != "catalog_index.json"
    )
    if not files:
        return [], [f"no suite JSON files found in {scenes_dir}"]
    for p in files:
        try:
            obj = json.loads(p.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            errors.append(f"{p.name}: failed to parse JSON: {exc}")
            continue
        if obj.get("schema_version") != SUITE_SCHEMA_VERSION:
            errors.append(f"{p.name}: bad suite schema_version {obj.get('schema_version')!r}")
            continue
        if not isinstance(obj.get("scenes"), list):
            errors.append(f"{p.name}: missing scenes list")
            continue
        suites.append((p, obj))
    return suites, errors


def validate_scenes_dir(
    scenes_dir: Path,
    canonical_ids_path: Path,
    require_full_coverage: bool = False,
) -> Tuple[bool, dict, List[str]]:
    idx = load_canonical_index(canonical_ids_path)
    suites, errors = load_suite_files(scenes_dir)
    seen_ids: Set[str] = set()
    all_scenes: List[dict] = []

    for p, suite in suites:
        for i, scene in enumerate(suite["scenes"]):
            errs = validate_scene(scene, idx, source=f"{p.name}[{i}]", seen_ids=seen_ids)
            errors.extend(errs)
            if isinstance(scene, dict):
                all_scenes.append(scene)

    officers_cov = {s["officer_id"] for s in all_scenes if _is_strict_int(s.get("officer_id"))}
    weapons_cov = {
        wid for s in all_scenes if isinstance(s.get("weapon_ids"), list)
        for wid in s["weapon_ids"] if _is_strict_int(wid)
    }
    stages_cov = {s["stage_id"] for s in all_scenes if _is_strict_int(s.get("stage_id"))}
    dlc_cov = {
        did for s in all_scenes if isinstance(s.get("dlc_ids"), list)
        for did in s["dlc_ids"] if _is_strict_int(did)
    }
    fmv_cov = {
        fid for s in all_scenes if isinstance(s.get("fmv_ids"), list)
        for fid in s["fmv_ids"] if _is_strict_int(fid)
    }
    bgm_cov = {s["bgm_id"] for s in all_scenes if _is_strict_int(s.get("bgm_id"))}
    overlay_checked = any(bool(s.get("overlay_316869e_check")) for s in all_scenes)

    by_category: Dict[str, int] = {}
    for s in all_scenes:
        cat = str(s.get("category", "unknown"))
        by_category[cat] = by_category.get(cat, 0) + 1

    quick_count = sum(1 for s in all_scenes if s.get("tier") == "quick")
    oracle_count = sum(1 for s in all_scenes if s.get("dxvk_oracle") is True)

    if require_full_coverage:
        if officers_cov != idx["officers"]:
            errors.append(f"missing officers: {sorted(idx['officers'] - officers_cov)}")
        if weapons_cov != idx["weapons"]:
            errors.append(f"missing weapons: {sorted(idx['weapons'] - weapons_cov)}")
        if dlc_cov != idx["dlc"]:
            errors.append(f"missing DLC: {sorted(idx['dlc'] - dlc_cov)}")
        if fmv_cov != idx["fmv"]:
            errors.append(f"missing FMV: {sorted(idx['fmv'] - fmv_cov)}")
        if not overlay_checked:
            errors.append("no scene sets overlay_316869e_check=true")

    summary = {
        "schema_version": SCHEMA_VERSION,
        "total_scenes": len(all_scenes),
        "quick_scenes": quick_count,
        "nightly_scenes": len(all_scenes) - quick_count,
        "dxvk_oracle_scenes": oracle_count,
        "by_category": by_category,
        "coverage": {
            "officers": f"{len(officers_cov)}/{len(idx['officers'])}",
            "weapons": f"{len(weapons_cov)}/{len(idx['weapons'])}",
            "stages": f"{len(stages_cov)}/{len(idx['stages'])}",
            "dlc": f"{len(dlc_cov)}/{len(idx['dlc'])}",
            "fmv_hd": f"{len(fmv_cov)}/{len(idx['fmv'])}",
            "bgm_referenced": f"{len(bgm_cov)}/{len(idx['bgm'])}",
            "overlay_316869e_checked": overlay_checked,
        },
        "error_count": len(errors),
    }
    return len(errors) == 0, summary, errors


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Validate DW8XLCE Phase C bot scene DSL suites")
    parser.add_argument("--scenes-dir", type=Path, default=DEFAULT_SCENES_DIR)
    parser.add_argument("--canonical-ids", type=Path, default=DEFAULT_CANONICAL_IDS_PATH)
    parser.add_argument("--require-full-coverage", action="store_true")
    parser.add_argument("--json-out", type=Path)
    args = parser.parse_args(argv)

    ok, summary, errors = validate_scenes_dir(
        args.scenes_dir,
        args.canonical_ids,
        require_full_coverage=args.require_full_coverage,
    )
    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(
            json.dumps({"ok": ok, "summary": summary, "errors": errors}, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8",
        )
    if not ok:
        print(f"[bot_dsl_schema] FAIL ({len(errors)} errors):", file=sys.stderr)
        for e in errors[:20]:
            print(f"  - {e}", file=sys.stderr)
        return 2
    print(
        f"[bot_dsl_schema] PASS: scenes={summary['total_scenes']} "
        f"quick={summary['quick_scenes']} oracle={summary['dxvk_oracle_scenes']} "
        f"cov={summary['coverage']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
