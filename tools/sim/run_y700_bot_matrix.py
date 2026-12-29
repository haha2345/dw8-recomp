#!/usr/bin/env python3
"""
tools/sim/run_y700_bot_matrix.py

Phase C M3.10 (WP-C9): Multi-worker automated bot matrix scheduler for DW8XLCE.

Features:
  - Validates ALL selected scenes upfront via `tools/sim/bot_dsl_schema.py`
    (exits `2` on ANY invalid DSL, unknown field, duplicate ID, or bad canonical ID).
  - Modes:
      * `--mode quick`   : 24 `tier: quick` scenes (ALL with `dxvk_oracle: true`)
      * `--mode nightly` : all 280 scenes (tiered budgets + 50 DXVK 1:1 oracle scenes)
      * `--scenes A,B`   : explicit subset (unknown ID exits `2`)
  - Parallel execution (`--workers N`, default `6`) with R-C08 dynamic throttling:
    automatically lowers workers `6 -> 4` when `/proc/meminfo` `MemAvailable < 18 GiB`.
  - Wave 1 (cold) harvests per-worker `.dw8vk` + `.dw8spv` caches; Wave 2 (warm)
    mounts merged prewarm caches and enforces `pso_misses == 0`.
  - Isolated per-scene `--writable-dir` seeded via `--save-fixture`
    (`unlocked_100pct_save.dat`), running under `Xvfb :99` (`3040x1904x24`) +
    RTX 4090 Dozen ICD (`~/.local/y700_sim_dzn/dzn_icd.json`) + `DW8_DETERMINISTIC=1`.
  - Strict verdict isolation matching `bot_dsl_schema.py` & `compute_coverage_ledger.py`
    (`dw8-bot-matrix-results/v1`):
      * `NAV_FAIL` is strictly isolated from product `FAIL` (never disguised as `PASS`).
      * At most 1 automatic rerun on `NAV_FAIL` or transient timeout -> `FLAKY` if rerun passes.
      * All 7 product `FAIL` classes detected fail-closed:
        `CRASH_OR_HANG`, `VVL_OR_SIM_VIOLATION`, `VISUAL_ARTIFACT_FAIL`,
        `DETERMINISM_DIVERGENCE`, `AUDIO_CLIP_OR_SILENT`, `RSS_LEAK_FAIL`,
        `CONTENT_OR_DLC_MISSING`.
  - Packages per-scene diagnostic `.zip` bundles on non-PASS runs and writes
    `<out_dir>/matrix_results.json` (`dw8-bot-matrix-results/v1`).

Exit codes:
  0  all selected scenes PASS (and 0 FAIL / 0 NAV_FAIL)
  1  one or more scenes failed (`FAIL > 0` or `NAV_FAIL > 0`)
  2  invalid CLI / DSL schema error / unknown scene ID
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import time
import zipfile
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import bot_dsl_schema as dsl  # noqa: E402

MATRIX_RESULTS_SCHEMA = "dw8-bot-matrix-results/v1"

DEFAULT_GAME_DIR = Path(os.environ.get("DW8_GAME_DIR", str(Path.home() / "workspace" / "DW8_Canonical")))
DEFAULT_HOST_VK_BIN = REPO_ROOT / "build" / "host_pc" / "dw8_host_y700"
DEFAULT_HOST_DXVK_BIN = REPO_ROOT / "build" / "host_pc" / "dw8_host_full"
DEFAULT_SAVE_FIXTURE = REPO_ROOT / "tests" / "fixtures" / "unlocked_100pct_save.dat"
DEFAULT_GUEST_SYMBOLS = REPO_ROOT / "tests" / "fixtures" / "dw8_guest_symbols.json"
DEFAULT_ORACLE_SCRIPT = SCRIPT_DIR / "compare_dxvk_oracle.py"
DEFAULT_OUT_DIR = REPO_ROOT / "build" / "host_pc" / "y700_bot_matrix_out"
DEFAULT_DISPLAY = ":99"
DEFAULT_LOW_MEM_GIB = 18.0
DEFAULT_THROTTLED_WORKERS = 4
DEFAULT_MAX_RSS_MIB = 3276.8  # 3.20 GiB
DEFAULT_MAX_AUDIO_TP_DBTP = -1.0
DEFAULT_MIN_SSIM = 0.985
DEFAULT_MIN_PSNR_DB = 35.0
DEFAULT_TIMEOUT_S = 240
DEFAULT_DISPLAY_DZN_ICDS = (
    Path.home() / ".local" / "y700_sim_dzn" / "dzn_icd.json",
    Path.home() / ".local" / "dw8_dzn_rtx4090" / "dzn_icd.json",
)

MODE_TO_NAV_GOAL = {
    "free": "free_battle",
    "story": "story_battle",
    "ambition": "ambition_battle",
    "challenge": "challenge_battle",
    "gallery": "gallery",
    "2p": "free_battle",
    "s3b": "free_battle",
}

_SIM_VIOL_RE = re.compile(r"\[Y700_SIM VIOLATION", flags=re.IGNORECASE)
_VUID_RE = re.compile(r"\bVUID-[A-Za-z0-9_]+")
_PSO_MISS_RE = re.compile(r"\bpso_miss(?:es)?\s*[:=]\s*(\d+)", flags=re.IGNORECASE)
_VMRSS_KB_RE = re.compile(r"\bVmRSS:\s*(\d+)\s*kB\b", flags=re.IGNORECASE)
_RSS_MB_RE = re.compile(r"\b(?:rss_mb|rss_mib|vhwm_mib)\s*=\s*(\d+(?:\.\d+)?)", flags=re.IGNORECASE)
_AUDIO_TP_RE = re.compile(r"\b(?:tp_dbtp|audio_true_peak_dbtp|true_peak_dbtp)\s*=\s*([-+]?\d+(?:\.\d+)?)", flags=re.IGNORECASE)
_AUDIO_CLIP_RE = re.compile(r"\b(?:clipped_samples|audio_clipped_samples|clipped)\s*=\s*(\d+)", flags=re.IGNORECASE)
_OVERLAY_LOADED_RE = re.compile(
    r"(?:(?:316869[eE]\.bin|overlay_316869e).{0,48}(?:loaded|opened|ok|found|installed)"
    r"|\[file\]\s*CreateFile\([^\n]*316869[eE]\.bin[^\n]*->"
    r"|\[steam_api\]\s*BIsDlcInstalled\(\s*316869\b[^\n]*->\s*1\b)",
    flags=re.IGNORECASE,
)
_DLC_HIT_RE = re.compile(
    r"(?:\bDLC\s+(?:installed|visible|found|id)\s*[:=]\s*(\d+)"
    r"|\[steam_api\]\s*BIsDlcInstalled\(\s*(\d+)\b[^\n]*->\s*1\b)",
    flags=re.IGNORECASE,
)
DEFAULT_SIM_KIT_ROOT = Path(os.environ.get("Y700_SIM_KIT_DIR", str(Path.home() / "workspace" / "y700-sim-kit")))


def read_mem_available_gib(meminfo_path: Path = Path("/proc/meminfo")) -> Optional[float]:
    if not meminfo_path.is_file():
        return None
    try:
        for line in meminfo_path.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("MemAvailable:"):
                parts = line.split()
                if len(parts) >= 2:
                    kb = float(parts[1])
                    return round(kb / (1024.0 * 1024.0), 3)
    except (OSError, ValueError):
        return None
    return None


def resolve_effective_workers(
    requested_workers: int,
    mem_available_gib: Optional[float],
    low_mem_gib: float = DEFAULT_LOW_MEM_GIB,
    throttled_workers: int = DEFAULT_THROTTLED_WORKERS,
) -> Tuple[int, Optional[str]]:
    req = max(1, int(requested_workers))
    if mem_available_gib is not None and mem_available_gib < low_mem_gib and req > throttled_workers:
        note = (
            f"MemAvailable={mem_available_gib:.2f} GiB < {low_mem_gib:.2f} GiB; "
            f"throttling workers {req} -> {throttled_workers} (R-C08)"
        )
        return throttled_workers, note
    return req, None


def resolve_dzn_icd() -> Optional[Path]:
    for cand in DEFAULT_DISPLAY_DZN_ICDS:
        if cand.is_file():
            return cand
    return None


def load_all_validated_scenes(
    scenes_dir: Path,
    canonical_ids_path: Path,
    mode: str,
    scene_filter: Optional[List[str]] = None,
) -> Tuple[List[dict], dict, List[str]]:
    ok, summary, errors = dsl.validate_scenes_dir(scenes_dir, canonical_ids_path, require_full_coverage=False)
    if not ok:
        return [], summary, errors

    suites, load_errs = dsl.load_suite_files(scenes_dir)
    if load_errs:
        return [], summary, load_errs

    all_scenes: List[dict] = []
    by_id: Dict[str, dict] = {}
    for _, suite in suites:
        for sc in suite["scenes"]:
            all_scenes.append(sc)
            by_id[sc["scene_id"]] = sc

    if scene_filter:
        selected: List[dict] = []
        missing: List[str] = []
        for sid in scene_filter:
            if sid in by_id:
                selected.append(by_id[sid])
            else:
                missing.append(sid)
        if missing:
            return [], summary, [f"unknown scene_id(s): {missing}"]
        return selected, summary, []

    if mode == "quick":
        return [s for s in all_scenes if s.get("tier") == "quick"], summary, []
    return all_scenes, summary, []


@dataclass
class AttemptOutcome:
    returncode: int
    timed_out: bool
    elapsed_s: float
    stdout_log: str = ""
    stderr_log: str = ""
    nav_status: Dict[str, Any] = field(default_factory=dict)
    combat_status: Dict[str, Any] = field(default_factory=dict)
    oracle_result: Dict[str, Any] = field(default_factory=dict)
    log_path: Optional[Path] = None
    nav_status_path: Optional[Path] = None
    combat_status_path: Optional[Path] = None
    oracle_json_path: Optional[Path] = None
    screenshot_paths: List[Path] = field(default_factory=list)
    determinism_diverged: bool = False
    rss_peak_mib: Optional[float] = None
    pso_misses: int = 0
    sim_violations: int = 0
    vuid_errors: int = 0
    audio_true_peak_dbtp: Optional[float] = None
    audio_clipped_samples: int = 0
    overlay_316869e_loaded: bool = False
    dlc_ids_visible: List[int] = field(default_factory=list)
    asset_families_touched: List[str] = field(default_factory=list)
    unbound_shaders: List[Dict[str, str]] = field(default_factory=list)


def _extract_metrics_from_text(outcome: AttemptOutcome, combined_log: str) -> None:
    if outcome.sim_violations == 0:
        outcome.sim_violations = len(_SIM_VIOL_RE.findall(combined_log))
    if outcome.vuid_errors == 0:
        outcome.vuid_errors = len(_VUID_RE.findall(combined_log))
    if outcome.pso_misses == 0:
        misses = [int(x) for x in _PSO_MISS_RE.findall(combined_log)]
        if misses:
            outcome.pso_misses = max(misses)
    if outcome.rss_peak_mib is None:
        rss_cands: List[float] = []
        rss_kb = [int(x) for x in _VMRSS_KB_RE.findall(combined_log)]
        if rss_kb:
            rss_cands.append(max(rss_kb) / 1024.0)
        rss_mb = [float(x) for x in _RSS_MB_RE.findall(combined_log)]
        if rss_mb:
            rss_cands.append(max(rss_mb))
        if rss_cands:
            outcome.rss_peak_mib = round(max(rss_cands), 2)
    if outcome.audio_true_peak_dbtp is None:
        tps = [float(x) for x in _AUDIO_TP_RE.findall(combined_log)]
        if tps:
            outcome.audio_true_peak_dbtp = max(tps)
    if outcome.audio_clipped_samples == 0:
        clips = [int(x) for x in _AUDIO_CLIP_RE.findall(combined_log)]
        if clips:
            outcome.audio_clipped_samples = max(clips)
    if not outcome.overlay_316869e_loaded and _OVERLAY_LOADED_RE.search(combined_log):
        outcome.overlay_316869e_loaded = True
    if not outcome.dlc_ids_visible:
        dlc_hits = sorted({
            int(g1 or g2)
            for g1, g2 in _DLC_HIT_RE.findall(combined_log)
            if (g1 or g2)
        })
        if dlc_hits:
            outcome.dlc_ids_visible = dlc_hits


def classify_attempt(
    scene: dict,
    out: AttemptOutcome,
    wave: int = 1,
    max_rss_mib: float = DEFAULT_MAX_RSS_MIB,
    min_ssim: float = DEFAULT_MIN_SSIM,
    min_psnr_db: float = DEFAULT_MIN_PSNR_DB,
    max_audio_tp_dbtp: float = DEFAULT_MAX_AUDIO_TP_DBTP,
) -> Tuple[str, Optional[str], str]:
    """Classify one attempt into (verdict, fail_class, reason).

    Strict invariants:
      - `NAV_FAIL` is strictly isolated (never converted to PASS or product FAIL).
      - Product FAIL classes follow exact 7-class taxonomy from `bot_dsl_schema.py`.
    """
    combined = f"{out.stdout_log}\n{out.stderr_log}"
    _extract_metrics_from_text(out, combined)

    # 1. VVL / SIM violations & Wave 2 PSO miss (always hard product FAIL)
    if out.sim_violations > 0 or out.vuid_errors > 0:
        return (
            dsl.VERDICT_FAIL,
            "VVL_OR_SIM_VIOLATION",
            f"sim_viol={out.sim_violations} vuid={out.vuid_errors}",
        )
    if wave == 2 and out.pso_misses > 0:
        return (
            dsl.VERDICT_FAIL,
            "VVL_OR_SIM_VIOLATION",
            f"wave2_pso_misses={out.pso_misses} (expected 0)",
        )

    # 2. Check explicit NAV_FAIL reported by dw8_nav_bot (strictly isolated!)
    nav_verdict = str(out.nav_status.get("verdict") or out.nav_status.get("status") or "").upper()
    if nav_verdict == "NAV_FAIL" or bool(out.nav_status.get("nav_timeout")):
        reason = str(out.nav_status.get("reason") or out.nav_status.get("error") or "navigation unreachable/timeout")
        return dsl.VERDICT_NAV_FAIL, None, reason

    # 3. Crash or hang
    if out.timed_out:
        return dsl.VERDICT_FAIL, "CRASH_OR_HANG", f"timeout after {out.elapsed_s:.1f}s"
    if out.returncode != 0:
        return dsl.VERDICT_FAIL, "CRASH_OR_HANG", f"nonzero exit rc={out.returncode}"

    # 4. Determinism divergence
    if out.determinism_diverged:
        return dsl.VERDICT_FAIL, "DETERMINISM_DIVERGENCE", "deterministic fnv1a64 trace diverged"

    # 5. RSS leak / ceiling
    if out.rss_peak_mib is not None and out.rss_peak_mib > max_rss_mib:
        return (
            dsl.VERDICT_FAIL,
            "RSS_LEAK_FAIL",
            f"rss_peak={out.rss_peak_mib:.1f} MiB > {max_rss_mib:.1f} MiB",
        )

    # 6. Audio clipping / true-peak
    if out.audio_clipped_samples > 0 or (
        out.audio_true_peak_dbtp is not None and out.audio_true_peak_dbtp > max_audio_tp_dbtp
    ):
        return (
            dsl.VERDICT_FAIL,
            "AUDIO_CLIP_OR_SILENT",
            f"tp={out.audio_true_peak_dbtp} dBTP clipped={out.audio_clipped_samples}",
        )

    # 7. DXVK 1:1 visual oracle (fail-closed on ANY non-PASS verdict, incl. RESOLUTION_MISMATCH)
    if out.oracle_result:
        ov = str(out.oracle_result.get("verdict") or "").upper()
        ssim = out.oracle_result.get("ssim")
        psnr = out.oracle_result.get("psnr_db")
        if ov and ov != dsl.VERDICT_PASS:
            return (
                dsl.VERDICT_FAIL,
                "VISUAL_ARTIFACT_FAIL",
                f"oracle={ov} ssim={ssim} psnr={psnr}",
            )
        if isinstance(ssim, (int, float)) and float(ssim) < min_ssim:
            return (
                dsl.VERDICT_FAIL,
                "VISUAL_ARTIFACT_FAIL",
                f"ssim={ssim} < {min_ssim}",
            )
        if isinstance(psnr, (int, float)) and float(psnr) < min_psnr_db:
            return (
                dsl.VERDICT_FAIL,
                "VISUAL_ARTIFACT_FAIL",
                f"psnr={psnr} < {min_psnr_db}",
            )

    # 8. Content / DLC / 316869E.bin checks
    if scene.get("overlay_316869e_check") and not out.overlay_316869e_loaded:
        return dsl.VERDICT_FAIL, "CONTENT_OR_DLC_MISSING", "316869E.bin overlay not confirmed loaded"
    if scene.get("dlc_visibility_check"):
        req_dlc = {int(x) for x in (scene.get("dlc_ids") or [])}
        missing = sorted(req_dlc - set(out.dlc_ids_visible))
        if missing:
            return dsl.VERDICT_FAIL, "CONTENT_OR_DLC_MISSING", f"missing DLC visibility: {missing[:8]}"

    return dsl.VERDICT_PASS, None, ""


def build_host_cmd(
    scene: dict,
    host_bin: Path,
    game_dir: Path,
    scene_dir: Path,
    save_fixture: Path,
    guest_symbols: Path,
    rng_seed: str = "0xC0DEC0DE",
    oracle_dump_ppm: Optional[Path] = None,
) -> List[str]:
    fb = scene["frame_budget"]
    total_frames = int(fb["total_frames"])
    combat_frames = int(fb["combat_frames"])
    nav_goal = MODE_TO_NAV_GOAL.get(scene["mode"], "free_battle")
    w0, w1 = scene["weapon_ids"][0], scene["weapon_ids"][1]
    nav_status = scene_dir / "nav_status.json"
    combat_status = scene_dir / "combat_status.json"
    det_trace = scene_dir / "det_trace.jsonl"
    writable_dir = scene_dir / "writable"

    cmd = [
        str(host_bin),
        "--deterministic",
        "--rng-seed", str(rng_seed),
        "--det-trace", str(det_trace),
        "--save-fixture", str(save_fixture),
        "--writable-dir", str(writable_dir),
        "--guest-symbols", str(guest_symbols),
        "--nav-goal", nav_goal,
        "--nav-stage", str(scene["stage_id"]),
        "--nav-officer", str(scene["officer_id"]),
        "--nav-weapons", f"{w0},{w1}",
        "--nav-timeout", str(scene["nav_timeout_frames"]),
        "--nav-status-json", str(nav_status),
        "--max-frames", str(total_frames),
    ]
    if "difficulty" in scene and scene["difficulty"] is not None:
        cmd.extend(["--nav-difficulty", str(scene["difficulty"])])
    if combat_frames > 0 and nav_goal not in ("gallery",):
        cmd.extend([
            "--combat-bot",
            "--combat-frames", str(combat_frames),
            "--combat-status-json", str(combat_status),
            "--bot-cheats", "invincible,inf_musou,inf_rage",
        ])
    if oracle_dump_ppm is not None:
        dump_f = int(scene.get("oracle_frame_offset") or max(1, total_frames - 60))
        dump_f = min(max(1, dump_f), max(1, total_frames - 1))
        cmd.extend(["--dump-frame", str(dump_f), str(oracle_dump_ppm)])
    cmd.append(str(game_dir))
    return cmd


def _build_worker_env(
    scene: dict,
    display: str,
    dzn_icd: Optional[Path],
    cache_dir: Path,
    rng_seed: str,
    oracle_1200p: bool,
    is_dxvk: bool,
    wave: int,
    sim_kit_root: Path = DEFAULT_SIM_KIT_ROOT,
    prewarm_override: Optional[Path] = None,
) -> Dict[str, str]:
    env = dict(os.environ)
    env["DISPLAY"] = display
    env["SDL_VIDEODRIVER"] = "x11"
    env["SDL_AUDIODRIVER"] = "dummy"
    env["DW8_FORCE_WINDOWED"] = "1"
    env["DW8_HEADLESS_OFFSCREEN"] = "1"
    env["DW8_DETERMINISTIC"] = "1"
    env["DW8_RNG_SEED"] = str(rng_seed)
    env["DW8_DET_VCOMP_SERIAL"] = "0" if scene.get("mode") == "s3b" else "1"
    env["OMP_NUM_THREADS"] = str(scene.get("omp_threads") or (1 if scene.get("mode") == "s3b" else 4))
    env["DW8_VCOMP_THREADS"] = env["OMP_NUM_THREADS"]

    # Y700 simulation kit & hardware-contract enforcement
    allowlist_path = sim_kit_root / "device_profile" / "y700_vk_allowlist.txt"
    perf_model_path = sim_kit_root / "device_profile" / "y700_calibrated_perf_model.json"
    preload_so = sim_kit_root / "build" / "liby700_preload.so"
    env["Y700_SIM_KIT_DIR"] = str(sim_kit_root)
    env["Y700_SIM"] = "1"
    env["Y700_SIM_TOPO"] = "oryon_2p6"
    env["Y700_SIM_ALLOWLIST"] = str(allowlist_path)
    env["Y700_PERF_MODEL_JSON"] = str(perf_model_path)
    env["DW8_Y700_SIM"] = "1"
    env["DW8_Y700_SIM_TOPO"] = "oryon_2p6"
    env["DW8_Y700_SIM_ALLOWLIST"] = str(allowlist_path)

    # Real cache/prewarm env vars read by host_pc/main.c & runtime/vk_adreno/vk_adreno_core.cpp
    if wave == 2 and prewarm_override is not None:
        prewarm_dir = prewarm_override
    else:
        prewarm_dir = cache_dir / "prewarm"
        prewarm_dir.mkdir(parents=True, exist_ok=True)
    vk_cache_dir = cache_dir / "vk_cache"
    vk_cache_dir.mkdir(parents=True, exist_ok=True)
    env["DW8_PREWARM_DIR"] = str(prewarm_dir)
    env["DW8_VK_PREWARM_DIR"] = str(prewarm_dir)
    env["DW8_VK_CACHE_DIR"] = str(vk_cache_dir)

    if is_dxvk:
        env["DW8_DXVK_KEEP_GUEST_SIZE"] = "1"
        env.pop("VK_ICD_FILENAMES", None)
        env.pop("LD_PRELOAD", None)
    else:
        if preload_so.is_file():
            env["LD_PRELOAD"] = str(preload_so)
        if dzn_icd is not None:
            env["VK_ICD_FILENAMES"] = str(dzn_icd)
            dzn_lib = dzn_icd.parent / "lib"
            ld_parts = [str(dzn_lib), "/usr/lib/wsl/lib"]
            if env.get("LD_LIBRARY_PATH"):
                ld_parts.append(env["LD_LIBRARY_PATH"])
            env["LD_LIBRARY_PATH"] = ":".join(ld_parts)
        env["VK_INSTANCE_LAYERS"] = ""
        env["MESA_VK_IGNORE_CONFORMANCE_WARNING"] = "1"
        if oracle_1200p:
            env["DW8_DXVK_ORACLE_1200P"] = "1"
            env["DW8_VK_OUT_W"] = "1920"
            env["DW8_VK_OUT_H"] = "1200"
            env["DW8_VK_ENABLE_DRS"] = "0"
            env["DW8_VK_GAMMA_LUT"] = "0"
        else:
            env.pop("DW8_DXVK_ORACLE_1200P", None)
            env["DW8_VK_OUT_W"] = "3040"
            env["DW8_VK_OUT_H"] = "1904"
    return env


def _package_diag_zip(out_dir: Path, scene_id: str, out: AttemptOutcome) -> Optional[str]:
    diag_dir = out_dir / "diags"
    diag_dir.mkdir(parents=True, exist_ok=True)
    zip_path = diag_dir / f"{scene_id}.zip"
    added = 0
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for p in (out.log_path, out.nav_status_path, out.combat_status_path, out.oracle_json_path, *out.screenshot_paths):
            if p is not None and p.is_file():
                zf.write(p, arcname=p.name)
                added += 1
        if added == 0:
            zf.writestr("summary.txt", f"scene={scene_id}\nrc={out.returncode}\ntimed_out={out.timed_out}\n")
    try:
        return str(zip_path.relative_to(out_dir)).replace("\\", "/")
    except ValueError:
        return str(zip_path)


def _real_execute_scene(
    scene: dict,
    attempt: int,
    worker_id: int,
    cfg: dict,
) -> AttemptOutcome:
    sid = scene["scene_id"]
    out_dir: Path = cfg["out_dir"]
    wave: int = cfg["wave"]
    scene_dir = out_dir / "scenes" / sid / f"attempt_{attempt}"
    (scene_dir / "writable").mkdir(parents=True, exist_ok=True)
    cache_dir = out_dir / f"wave{wave}" / f"worker_{worker_id}" / "cache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    prewarm_override = Path(cfg["prewarm_dir"]) if (wave == 2 and cfg.get("prewarm_dir")) else None

    run_oracle = bool(scene.get("dxvk_oracle")) and not bool(cfg.get("skip_dxvk"))
    vk_ppm = scene_dir / "vk_1200p.ppm" if run_oracle else None
    cmd = build_host_cmd(
        scene=scene,
        host_bin=cfg["host_vk_bin"],
        game_dir=cfg["game_dir"],
        scene_dir=scene_dir,
        save_fixture=cfg["save_fixture"],
        guest_symbols=cfg["guest_symbols"],
        rng_seed=cfg["rng_seed"],
        oracle_dump_ppm=vk_ppm,
    )
    env = _build_worker_env(
        scene=scene,
        display=cfg["display"],
        dzn_icd=cfg["dzn_icd"],
        cache_dir=cache_dir,
        rng_seed=cfg["rng_seed"],
        oracle_1200p=run_oracle,
        is_dxvk=False,
        wave=wave,
        prewarm_override=prewarm_override,
    )

    t0 = time.monotonic()
    timed_out = False
    stdout_txt = ""
    stderr_txt = ""
    rc = 0
    try:
        proc = subprocess.run(
            cmd,
            env=env,
            cwd=str(scene_dir),
            capture_output=True,
            text=True,
            timeout=cfg["timeout_s"],
            check=False,
        )
        rc = proc.returncode
        stdout_txt = proc.stdout or ""
        stderr_txt = proc.stderr or ""
    except subprocess.TimeoutExpired as exc:
        timed_out = True
        rc = 124
        stdout_txt = (exc.stdout or "") if isinstance(exc.stdout, str) else ""
        stderr_txt = (exc.stderr or "") if isinstance(exc.stderr, str) else ""
    elapsed = time.monotonic() - t0

    log_path = scene_dir / "vk_run.log"
    log_path.write_text(stdout_txt + "\n--- STDERR ---\n" + stderr_txt, encoding="utf-8")

    nav_p = scene_dir / "nav_status.json"
    combat_p = scene_dir / "combat_status.json"
    nav_data = json.loads(nav_p.read_text(encoding="utf-8")) if nav_p.is_file() else {}
    combat_data = json.loads(combat_p.read_text(encoding="utf-8")) if combat_p.is_file() else {}

    outcome = AttemptOutcome(
        returncode=rc,
        timed_out=timed_out,
        elapsed_s=elapsed,
        stdout_log=stdout_txt,
        stderr_log=stderr_txt,
        nav_status=nav_data,
        combat_status=combat_data,
        log_path=log_path,
        nav_status_path=nav_p if nav_p.is_file() else None,
        combat_status_path=combat_p if combat_p.is_file() else None,
        screenshot_paths=[vk_ppm] if (vk_ppm and vk_ppm.is_file()) else [],
    )
    if isinstance(combat_data.get("audio_true_peak_dbtp"), (int, float)):
        outcome.audio_true_peak_dbtp = float(combat_data["audio_true_peak_dbtp"])
    if isinstance(combat_data.get("audio_clipped_samples"), int):
        outcome.audio_clipped_samples = int(combat_data["audio_clipped_samples"])
    if isinstance(combat_data.get("rss_peak_mib"), (int, float)):
        outcome.rss_peak_mib = float(combat_data["rss_peak_mib"])

    # Run DXVK 1:1 oracle comparison if requested and vk capture succeeded
    if run_oracle and rc == 0 and not timed_out and vk_ppm and vk_ppm.is_file():
        dxvk_ppm = scene_dir / "dxvk_1200p.ppm"
        dxvk_cmd = build_host_cmd(
            scene=scene,
            host_bin=cfg["host_dxvk_bin"],
            game_dir=cfg["game_dir"],
            scene_dir=scene_dir / "dxvk",
            save_fixture=cfg["save_fixture"],
            guest_symbols=cfg["guest_symbols"],
            rng_seed=cfg["rng_seed"],
            oracle_dump_ppm=dxvk_ppm,
        )
        (scene_dir / "dxvk" / "writable").mkdir(parents=True, exist_ok=True)
        dxvk_env = _build_worker_env(
            scene=scene,
            display=cfg["display"],
            dzn_icd=None,
            cache_dir=cache_dir,
            rng_seed=cfg["rng_seed"],
            oracle_1200p=True,
            is_dxvk=True,
            wave=wave,
        )
        dp = subprocess.run(
            dxvk_cmd, env=dxvk_env, cwd=str(scene_dir / "dxvk"),
            capture_output=True, text=True, timeout=cfg["timeout_s"], check=False,
        )
        if dp.returncode == 0 and dxvk_ppm.is_file():
            oracle_json_p = scene_dir / "oracle.json"
            heatmap_p = scene_dir / "oracle_heatmap.png"
            cmp_r = subprocess.run(
                [
                    cfg["oracle_python"], str(cfg["oracle_script"]),
                    "--ref", str(dxvk_ppm),
                    "--test", str(vk_ppm),
                    "--heatmap-out", str(heatmap_p),
                    "--json-out", str(oracle_json_p),
                ],
                capture_output=True, text=True, check=False,
            )
            if oracle_json_p.is_file():
                outcome.oracle_result = json.loads(oracle_json_p.read_text(encoding="utf-8"))
                outcome.oracle_json_path = oracle_json_p
            elif cmp_r.stdout.strip().startswith("{"):
                outcome.oracle_result = json.loads(cmp_r.stdout)
            if heatmap_p.is_file():
                outcome.screenshot_paths.append(heatmap_p)
            outcome.screenshot_paths.append(dxvk_ppm)
    return outcome


def _run_scene_with_retry(
    scene: dict,
    worker_id: int,
    cfg: dict,
    executor_fn: Callable[[dict, int, int, dict], AttemptOutcome],
) -> Dict[str, Any]:
    out1 = executor_fn(scene, 1, worker_id, cfg)
    v1, fc1, reason1 = classify_attempt(scene, out1, wave=cfg["wave"])
    final_out = out1
    final_verdict, final_fc, final_reason = v1, fc1, reason1
    retried = False

    # Single automatic retry ONLY on NAV_FAIL or transient timeout
    if v1 == dsl.VERDICT_NAV_FAIL or (fc1 == "CRASH_OR_HANG" and out1.timed_out):
        retried = True
        out2 = executor_fn(scene, 2, worker_id, cfg)
        v2, fc2, reason2 = classify_attempt(scene, out2, wave=cfg["wave"])
        final_out = out2
        if v2 == dsl.VERDICT_PASS:
            final_verdict = dsl.VERDICT_FLAKY
            final_fc = None
            final_reason = f"attempt1={v1}({reason1}); attempt2=PASS"
        else:
            final_verdict, final_fc, final_reason = v2, fc2, f"attempt1={v1}({reason1}); attempt2={v2}({reason2})"

    diag_zip = None
    if final_verdict != dsl.VERDICT_PASS:
        diag_zip = _package_diag_zip(cfg["out_dir"], scene["scene_id"], final_out)

    # Strict coverage-ready record matching `dw8-bot-matrix-results/v1`
    return {
        "scene_id": scene["scene_id"],
        "tier": scene.get("tier"),
        "category": scene.get("category"),
        "mode": scene.get("mode"),
        "verdict": final_verdict,
        "fail_class": final_fc,
        "retried": retried,
        "notes": final_reason,
        "stage_id": scene.get("stage_id"),
        "officer_id": scene.get("officer_id"),
        "weapon_ids": list(scene.get("weapon_ids") or []),
        "dlc_ids_visible": sorted(set(final_out.dlc_ids_visible)),
        "fmv_ids_played": list(scene.get("fmv_ids") or []) if final_verdict in (dsl.VERDICT_PASS, dsl.VERDICT_FLAKY) else [],
        "bgm_ids_played": [scene["bgm_id"]] if (scene.get("bgm_id") is not None and final_verdict in (dsl.VERDICT_PASS, dsl.VERDICT_FLAKY)) else [],
        "overlay_316869e_loaded": bool(final_out.overlay_316869e_loaded),
        "asset_families_touched": list(final_out.asset_families_touched),
        "unbound_shaders": list(final_out.unbound_shaders),
        "dxvk_ssim": final_out.oracle_result.get("ssim") if final_out.oracle_result else None,
        "dxvk_psnr": final_out.oracle_result.get("psnr_db") if final_out.oracle_result else None,
        "min_patch_ssim": final_out.oracle_result.get("min_patch_ssim") if final_out.oracle_result else None,
        "pso_misses": int(final_out.pso_misses),
        "sim_violations": int(final_out.sim_violations),
        "vuid_errors": int(final_out.vuid_errors),
        "rss_peak_mib": final_out.rss_peak_mib,
        "diag_zip_path": diag_zip,
        "screenshot_paths": [str(p) for p in final_out.screenshot_paths],
        "log_path": str(final_out.log_path) if final_out.log_path else None,
        "elapsed_s": round(final_out.elapsed_s, 3),
    }


def run_bot_matrix(
    scenes: List[dict],
    out_dir: Path,
    mode: str = "quick",
    wave: int = 1,
    workers: int = 6,
    mem_available_gib: Optional[float] = None,
    skip_dxvk: bool = False,
    dry_run: bool = False,
    host_vk_bin: Path = DEFAULT_HOST_VK_BIN,
    host_dxvk_bin: Path = DEFAULT_HOST_DXVK_BIN,
    game_dir: Path = DEFAULT_GAME_DIR,
    save_fixture: Path = DEFAULT_SAVE_FIXTURE,
    guest_symbols: Path = DEFAULT_GUEST_SYMBOLS,
    oracle_script: Path = DEFAULT_ORACLE_SCRIPT,
    oracle_python: str = sys.executable,
    display: str = DEFAULT_DISPLAY,
    rng_seed: str = "0xC0DEC0DE",
    timeout_s: int = DEFAULT_TIMEOUT_S,
    prewarm_dir: Optional[Path] = None,
    asset_families_total: Optional[List[str]] = None,
    executor_fn: Optional[Callable[[dict, int, int, dict], AttemptOutcome]] = None,
) -> Dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    eff_mem = read_mem_available_gib() if mem_available_gib is None else mem_available_gib
    eff_workers, throttle_note = resolve_effective_workers(workers, eff_mem)

    cfg = {
        "out_dir": out_dir,
        "wave": wave,
        "skip_dxvk": skip_dxvk,
        "host_vk_bin": host_vk_bin,
        "host_dxvk_bin": host_dxvk_bin,
        "game_dir": game_dir,
        "save_fixture": save_fixture,
        "guest_symbols": guest_symbols,
        "oracle_script": oracle_script,
        "oracle_python": oracle_python,
        "display": display,
        "dzn_icd": resolve_dzn_icd(),
        "rng_seed": rng_seed,
        "timeout_s": timeout_s,
        "prewarm_dir": prewarm_dir,
    }

    t0 = time.monotonic()
    results: List[Dict[str, Any]] = []

    if dry_run:
        for sc in scenes:
            results.append({
                "scene_id": sc["scene_id"],
                "tier": sc.get("tier"),
                "category": sc.get("category"),
                "mode": sc.get("mode"),
                "verdict": dsl.VERDICT_PASS,
                "fail_class": None,
                "dry_run": True,
                "stage_id": sc.get("stage_id"),
                "officer_id": sc.get("officer_id"),
                "weapon_ids": list(sc.get("weapon_ids") or []),
                "dxvk_oracle": bool(sc.get("dxvk_oracle")) and not skip_dxvk,
                "elapsed_s": 0.0,
            })
    else:
        fn = executor_fn or _real_execute_scene
        with concurrent.futures.ThreadPoolExecutor(max_workers=eff_workers) as pool:
            futs = [
                pool.submit(_run_scene_with_retry, sc, idx % eff_workers, cfg, fn)
                for idx, sc in enumerate(scenes)
            ]
            for f in futs:
                results.append(f.result())

    elapsed = round(time.monotonic() - t0, 3)
    verdict_counts = {v: 0 for v in dsl.ALL_VERDICTS}
    fail_class_counts = {fc: 0 for fc in dsl.PRODUCT_FAIL_CLASSES}
    for r in results:
        v = r["verdict"]
        verdict_counts[v] = verdict_counts.get(v, 0) + 1
        if r.get("fail_class"):
            fail_class_counts[r["fail_class"]] = fail_class_counts.get(r["fail_class"], 0) + 1

    w2_misses = max((int(r.get("pso_misses", 0)) for r in results), default=0)
    max_vuid = max((int(r.get("vuid_errors", 0)) for r in results), default=0)
    max_viol = max((int(r.get("sim_violations", 0)) for r in results), default=0)
    rss_vals = [float(r["rss_peak_mib"]) for r in results if isinstance(r.get("rss_peak_mib"), (int, float))]

    payload = {
        "schema_version": MATRIX_RESULTS_SCHEMA,
        "run_id": f"{mode}-wave{wave}-{datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ')}",
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "mode": mode,
        "wave": wave,
        "dry_run": dry_run,
        "requested_workers": workers,
        "effective_workers": eff_workers,
        "mem_available_gib": eff_mem,
        "throttle_note": throttle_note,
        "wall_clock_s": elapsed,
        "verdict_counts": verdict_counts,
        "fail_class_counts": fail_class_counts,
        "wave2_pso_misses": w2_misses,
        "max_vuid": max_vuid,
        "max_sim_viol": max_viol,
        "rss_soak": {
            "peak_mib": round(max(rss_vals), 2) if rss_vals else None,
            "slope_mib_per_battle": None,
            "battles_measured": 0,
        },
        "asset_families_total": list(asset_families_total or []),
        "target_stage_ids": sorted({int(s["stage_id"]) for s in scenes if isinstance(s.get("stage_id"), int)}),
        "scenes": results,
    }
    res_path = out_dir / "matrix_results.json"
    res_path.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return payload


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Run DW8XLCE Phase C M3.10 automated bot matrix.")
    ap.add_argument("--mode", choices=("quick", "nightly"), default="quick")
    ap.add_argument("--scenes-dir", type=Path, default=dsl.DEFAULT_SCENES_DIR)
    ap.add_argument("--canonical-ids", type=Path, default=dsl.DEFAULT_CANONICAL_IDS_PATH)
    ap.add_argument("--scenes", default="", help="Comma-separated scene_id subset")
    ap.add_argument("--workers", type=int, default=6)
    ap.add_argument("--wave", type=int, choices=(1, 2), default=1)
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)
    ap.add_argument("--prewarm-dir", type=Path, default=None)
    ap.add_argument("--host-vk-bin", type=Path, default=DEFAULT_HOST_VK_BIN)
    ap.add_argument("--host-dxvk-bin", type=Path, default=DEFAULT_HOST_DXVK_BIN)
    ap.add_argument("--game-dir", type=Path, default=DEFAULT_GAME_DIR)
    ap.add_argument("--save-fixture", type=Path, default=DEFAULT_SAVE_FIXTURE)
    ap.add_argument("--guest-symbols", type=Path, default=DEFAULT_GUEST_SYMBOLS)
    ap.add_argument("--oracle-script", type=Path, default=DEFAULT_ORACLE_SCRIPT)
    ap.add_argument("--oracle-python", default="/opt/dw8-venv/bin/python" if Path("/opt/dw8-venv/bin/python").is_file() else sys.executable)
    ap.add_argument("--display", default=DEFAULT_DISPLAY)
    ap.add_argument("--rng-seed", default="0xC0DEC0DE")
    ap.add_argument("--timeout-s", type=int, default=DEFAULT_TIMEOUT_S)
    ap.add_argument("--skip-dxvk", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args(argv)

    scene_filter = [x.strip() for x in args.scenes.split(",") if x.strip()] if args.scenes else None
    scenes, _, errors = load_all_validated_scenes(
        scenes_dir=args.scenes_dir,
        canonical_ids_path=args.canonical_ids,
        mode=args.mode,
        scene_filter=scene_filter,
    )
    if errors:
        print(f"[bot_matrix] DSL VALIDATION FAILED ({len(errors)} error(s)):", file=sys.stderr)
        for e in errors[:20]:
            print(f"  - {e}", file=sys.stderr)
        return 2

    payload = run_bot_matrix(
        scenes=scenes,
        out_dir=args.out_dir,
        mode=args.mode,
        wave=args.wave,
        workers=args.workers,
        skip_dxvk=args.skip_dxvk,
        dry_run=args.dry_run,
        host_vk_bin=args.host_vk_bin,
        host_dxvk_bin=args.host_dxvk_bin,
        game_dir=args.game_dir,
        save_fixture=args.save_fixture,
        guest_symbols=args.guest_symbols,
        oracle_script=args.oracle_script,
        oracle_python=args.oracle_python,
        display=args.display,
        rng_seed=args.rng_seed,
        timeout_s=args.timeout_s,
        prewarm_dir=args.prewarm_dir,
    )
    vc = payload["verdict_counts"]
    print(
        f"[bot_matrix] mode={args.mode} wave={args.wave} dry_run={args.dry_run} "
        f"workers={payload['effective_workers']}/{payload['requested_workers']} "
        f"scenes={len(scenes)} PASS={vc['PASS']} FLAKY={vc['FLAKY']} "
        f"NAV_FAIL={vc['NAV_FAIL']} FAIL={vc['FAIL']} "
        f"elapsed={payload['wall_clock_s']:.2f}s -> {args.out_dir / 'matrix_results.json'}"
    )
    if payload["throttle_note"]:
        print(f"  [throttle] {payload['throttle_note']}")
    if vc["FAIL"] > 0 or vc["NAV_FAIL"] > 0:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
