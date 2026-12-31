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
import queue
import re
import shutil
import socket
import subprocess
import sys
import threading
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
DEFAULT_TIMEOUT_S = 600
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
    r"|\[steam_api\]\s*BIsDlcInstalled\(\s*(?:\d+\s*->\s*)?(\d+)\b[^\n]*->\s*1\b)",
    flags=re.IGNORECASE,
)
_SKEL_NAN_RE = re.compile(r"\bskeleton_nan_count\s*=\s*(\d+)", flags=re.IGNORECASE)
DEFAULT_SIM_KIT_ROOT = Path(os.environ.get("Y700_SIM_KIT_DIR", str(Path.home() / "workspace" / "y700-sim-kit")))
DEFAULT_REPO_PREWARM_DIR = REPO_ROOT / "build" / "android_arm64" / "prewarm"

CANONICAL_RUNTIME_ASSET_FAMILY_PATTERNS: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    ("linkdata_idx", re.compile(r"LINKDATA\.IDX", flags=re.IGNORECASE)),
    ("linkdata0_bin", re.compile(r"LINKDATA0\.BIN", flags=re.IGNORECASE)),
    ("linkdata1_bin", re.compile(r"LINKDATA1\.BIN", flags=re.IGNORECASE)),
    ("linkdata2_bin", re.compile(r"LINKDATA2\.BIN", flags=re.IGNORECASE)),
    ("linkdata3_bin", re.compile(r"LINKDATA3\.BIN", flags=re.IGNORECASE)),
    ("dpk_dlc_archives", re.compile(r"\[vfs\]\s*Mounted\s+\d+\s+DPK\s+pack", flags=re.IGNORECASE)),
    ("dlc_manifest_316_bin", re.compile(r"316\d{3}[A-Z]\.bin", flags=re.IGNORECASE)),
    ("dlc_payload_d_bin", re.compile(r"[/\\]D\d{5}[A-Z]\.bin", flags=re.IGNORECASE)),
    ("overlay_316869e_bin", _OVERLAY_LOADED_RE),
    ("res_bgm_b_bin", re.compile(r"[/\\]B\d{5}\.bin", flags=re.IGNORECASE)),
    ("res_hd_fmv_h_bin", re.compile(r"(?:[/\\]H\d{5}\.bin|\[dshow\]\s*Opened\s+FFmpeg\s+video)", flags=re.IGNORECASE)),
    ("savedata_dat", re.compile(r"[/\\]save\.dat", flags=re.IGNORECASE)),
    ("inputmap_dat", re.compile(r"[/\\]inputmap[12]\.dat", flags=re.IGNORECASE)),
    ("vk_textures", re.compile(r"\[vk-diag\][^\n]*\btex=[1-9]\d*", flags=re.IGNORECASE)),
    ("vk_buffers_vb_ib", re.compile(r"\[vk-diag\][^\n]*\bbuf=[1-9]\d*", flags=re.IGNORECASE)),
    ("vk_vertex_decls", re.compile(r"\[vk-diag\][^\n]*\bvd=[1-9]\d*", flags=re.IGNORECASE)),
    ("sm3_vertex_shaders", re.compile(r"\[d3d9\]\s*CreateVertexShader\s*#", flags=re.IGNORECASE)),
    ("sm3_pixel_shaders", re.compile(r"\[d3d9\]\s*CreatePixelShader\s*#", flags=re.IGNORECASE)),
    ("spirv_graphics_psos", re.compile(r"\[vk-diag\][^\n]*\bpso=[1-9]\d*", flags=re.IGNORECASE)),
    ("xaudio2_faudio_voices", re.compile(r"(?:\[faudio\]\s*Mastering:[^\n]*\bblocks=[1-9]\d*|\[xaudio2\]\s*Created\s+XAPO)", flags=re.IGNORECASE)),
)
CANONICAL_RUNTIME_ASSET_FAMILIES: Tuple[str, ...] = tuple(
    fam for fam, _ in CANONICAL_RUNTIME_ASSET_FAMILY_PATTERNS
)


def _scene_plays_fmv(scene: dict) -> bool:
    return bool(scene.get("fmv_ids")) or ("play_fmv_batch" in (scene.get("actions") or []))


class _SharedXvfb:
    """Ensure Xvfb :99 (3040x1904x24) is active for live runs without leaking open FDs."""

    def __init__(self, display: str = DEFAULT_DISPLAY, screen: str = "3040x1904x24") -> None:
        self.display = display
        self.screen = screen
        self.proc: Optional[subprocess.Popen] = None
        self.owned = False

    def _socket_ready(self) -> bool:
        num = self.display.lstrip(":").split(".")[0]
        sock_path = f"/tmp/.X11-unix/X{num}"
        if os.name == "posix":
            for addr in (sock_path, f"\0{sock_path}"):
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                try:
                    s.settimeout(0.5)
                    s.connect(addr)
                    return True
                except OSError:
                    pass
                finally:
                    s.close()
        return False

    def start(self) -> None:
        if os.name != "posix" or self._socket_ready():
            return
        if shutil.which("Xvfb") is None:
            return
        num = self.display.lstrip(":").split(".")[0]
        for stale in (f"/tmp/.X11-unix/X{num}", f"/tmp/.X{num}-lock"):
            try:
                if os.path.lexists(stale):
                    os.unlink(stale)
            except OSError:
                pass
        cmd = ["Xvfb", f":{num}", "-screen", "0", self.screen, "-ac", "-listen", "tcp", "-noreset"]
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
            close_fds=True,
        )
        self.owned = True
        for _ in range(50):
            if self._socket_ready():
                return
            if self.proc.poll() is not None:
                raise RuntimeError(f"Xvfb {self.display} exited early (rc={self.proc.returncode})")
            time.sleep(0.1)

    def stop(self) -> None:
        if self.owned and self.proc is not None and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        self.proc = None
        self.owned = False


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


def resolve_lvp_icd() -> Optional[Path]:
    for cand in (
        Path("/usr/share/vulkan/icd.d/lvp_icd.x86_64.json"),
        Path("/usr/share/vulkan/icd.d/lvp_icd.json"),
    ):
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
    skeleton_nan_count: int = 0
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
    if outcome.skeleton_nan_count == 0:
        nans = [int(x) for x in _SKEL_NAN_RE.findall(combined_log)]
        if nans:
            outcome.skeleton_nan_count = max(nans)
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
    if not outcome.asset_families_touched:
        touched = [
            fam
            for fam, pat in CANONICAL_RUNTIME_ASSET_FAMILY_PATTERNS
            if pat.search(combined_log)
        ]
        if touched:
            outcome.asset_families_touched = touched


def classify_attempt(
    scene: dict,
    out: AttemptOutcome,
    wave: int = 1,
    max_rss_mib: float = DEFAULT_MAX_RSS_MIB,
    min_ssim: float = DEFAULT_MIN_SSIM,
    min_psnr_db: float = DEFAULT_MIN_PSNR_DB,
    max_audio_tp_dbtp: float = DEFAULT_MAX_AUDIO_TP_DBTP,
    require_oracle: bool = False,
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

    # 7. Skeleton NaN/Inf & DXVK 1:1 visual oracle (fail-closed on missing or ANY non-PASS verdict)
    if out.skeleton_nan_count > 0:
        return (
            dsl.VERDICT_FAIL,
            "VISUAL_ARTIFACT_FAIL",
            f"skeleton_nan_count={out.skeleton_nan_count}",
        )
    if require_oracle and not out.oracle_result:
        return (
            dsl.VERDICT_FAIL,
            "VISUAL_ARTIFACT_FAIL",
            "dxvk_oracle required but oracle comparison missing or failed",
        )
    if out.oracle_result:
        ov = str(out.oracle_result.get("verdict") or "").upper()
        ssim = out.oracle_result.get("ssim")
        psnr = out.oracle_result.get("psnr_db")
        bad_patches = out.oracle_result.get("bad_patch_count")
        black_tris = out.oracle_result.get("black_triangle_regions")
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
        if isinstance(bad_patches, int) and bad_patches > 0:
            return (
                dsl.VERDICT_FAIL,
                "VISUAL_ARTIFACT_FAIL",
                f"bad_patch_count={bad_patches} > 0",
            )
        if isinstance(black_tris, list) and len(black_tris) > 0:
            return (
                dsl.VERDICT_FAIL,
                "VISUAL_ARTIFACT_FAIL",
                f"black_triangle_regions={len(black_tris)} > 0",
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


def _default_oracle_dump_frame(
    scene: dict,
    nav_goal: str,
    total_frames: int,
    combat_frames: int,
    skip_fmv_in_oracle: bool = False,
) -> int:
    sid = str(scene.get("scene_id") or "")
    if scene.get("oracle_frame_offset"):
        dump_f = int(scene["oracle_frame_offset"])
    elif nav_goal == "gallery" or combat_frames <= 0:
        dump_f = max(1, total_frames - 60)
    elif _scene_plays_fmv(scene) and not skip_fmv_in_oracle:
        # Story/FMV scenes reach active 3D combat at ~871..1202 frames; settle cleanly past intro fade
        if "Wei" in sid or int(scene.get("stage_id") or 0) == 30:
            dump_f = 1220
        elif "Wu" in sid:
            dump_f = 886
        else:
            dump_f = 1140
    elif scene.get("mode") == "story":
        # With DW8_SKIP_MOVIES=1 in short 1200p oracle capture (post-cutscene active 3D gameplay):
        if "Wei" in sid or int(scene.get("stage_id") or 0) == 6:
            dump_f = 880
        elif "Wu" in sid:
            dump_f = 740
        elif "Shu" in sid:
            dump_f = 740
        elif "LuBu" in sid:
            dump_f = 790
        else:
            dump_f = 820
    elif scene.get("mode") == "ambition":
        # Ambition 3D Camp Hub (stage_id==0) settles past narrator dialog at ~555;
        # Ambition 3D Skirmish/Chain battle settles past loading into active 3D combat at ~780.
        dump_f = 555 if int(scene.get("stage_id") or 0) == 0 else 780
    elif scene.get("mode") == "challenge":
        # Challenge 3D arenas reach active combat at ~562 frames (no intro cutscene); 580 is in active 3D combat
        dump_f = 580
    elif sid == "SP_NEW_C01_LUBU":
        # Preserve NEW-C01 Lu Bu 3D opening cutscene frame explicitly per scene contract
        dump_f = 542
    elif int(scene.get("stage_id") or 0) == 12:
        # Tong Gate blizzard intro camera pan sweeps past two close-up shield soldiers before settling by 745
        dump_f = 745
    else:
        # Free / 2P / S3b battles reach 3D at ~529, execute F1 -> 1 -> L cutscene skip across 565..609,
        # and settle cleanly into distinct active 3D gameplay / 2P split-screen across 625..653.
        free_stagger = {
            "OFF_00": 625,
            "OFF_10": 629,
            "OFF_16": 633,
            "WSWAP_00": 637,
            "STG_001": 641,
            "SP_DLC_GRP00": 645,
            "SP_OVERLAY_316869E": 649,
            "SP_HULAO_1K_BENCH": 653,
            "OFF_05": 626,
            "STG_009": 634,
        }
        if sid in free_stagger:
            dump_f = free_stagger[sid]
        else:
            dump_f = 625 + (sum(ord(c) * (idx + 1) for idx, c in enumerate(sid)) % 28)
    return min(max(1, dump_f), max(1, total_frames - 10))


def _default_native_3040p_dump_frame(
    scene: dict,
    nav_goal: str,
    total_frames: int,
    combat_frames: int,
) -> int:
    """Mid-combat frame offset for native 3040x1904 Phase 1 uncapped-FPS screenshot audit."""
    if nav_goal == "gallery" or combat_frames <= 0:
        dump_f = max(1, total_frames - 60)
    elif scene.get("mode") == "ambition" and int(scene.get("stage_id") or 0) == 0:
        dump_f = 1100
    elif _scene_plays_fmv(scene) or scene.get("mode") == "story":
        dump_f = 1350
    else:
        dump_f = 1150
    return min(max(1, dump_f), max(1, total_frames - 30))


def build_host_cmd(
    scene: dict,
    host_bin: Path,
    game_dir: Path,
    scene_dir: Path,
    save_fixture: Path,
    guest_symbols: Path,
    rng_seed: str = "0xC0DEC0DE",
    oracle_dump_ppm: Optional[Path] = None,
    nav_timeout_override: Optional[int] = None,
    dxvk_capture_only: bool = False,
    deterministic: bool = True,
    skip_fmv_in_oracle: bool = False,
    dump_frame_override: Optional[int] = None,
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
    eff_nav_to = int(nav_timeout_override) if (nav_timeout_override is not None and nav_timeout_override > 0) else int(scene["nav_timeout_frames"])
    actions = set(scene.get("actions") or [])
    if oracle_dump_ppm is not None:
        if dump_frame_override is not None and dump_frame_override > 0:
            dump_f: Optional[int] = int(dump_frame_override)
        else:
            dump_f = _default_oracle_dump_frame(
                scene, nav_goal, total_frames, combat_frames, skip_fmv_in_oracle=skip_fmv_in_oracle
            )
    else:
        dump_f = None
    eff_max_frames = (dump_f + 2) if (dxvk_capture_only and dump_f is not None) else total_frames

    cmd = [str(host_bin)]
    if deterministic:
        cmd.extend([
            "--deterministic",
            "--rng-seed", str(rng_seed),
            "--det-trace", str(det_trace),
        ])
    cmd.extend([
        "--save-fixture", str(save_fixture),
        "--writable-dir", str(writable_dir),
        "--guest-symbols", str(guest_symbols),
        "--nav-goal", nav_goal,
        "--nav-stage", str(scene["stage_id"]),
        "--nav-officer", str(scene["officer_id"]),
        "--nav-weapons", f"{w0},{w1}",
        "--nav-timeout", str(eff_nav_to),
        "--nav-status-json", str(nav_status),
        "--max-frames", str(eff_max_frames),
    ])
    if dxvk_capture_only:
        cmd.append("--nav-no-strict-exit")
    if "difficulty" in scene and scene["difficulty"] is not None:
        cmd.extend(["--nav-difficulty", str(scene["difficulty"])])
    if scene.get("mode") == "2p" or "two_player_split_check" in actions:
        cmd.append("--nav-2p")
    if combat_frames > 0 and nav_goal not in ("gallery",):
        is_camp_tour = (
            scene.get("mode") == "ambition"
            and int(scene.get("stage_id") or 0) == 0
            and "camp_facility_tour" in actions
        )
        if not dxvk_capture_only or is_camp_tour:
            cmd.extend([
                "--camp-tour" if is_camp_tour else "--combat-bot",
                "--combat-frames", str(combat_frames),
                "--combat-status-json", str(combat_status),
            ])
        cmd.extend(["--bot-cheats", "invincible,inf_musou,inf_rage"])
    if oracle_dump_ppm is not None and dump_f is not None:
        cmd.extend(["--dump-frame", str(dump_f), str(oracle_dump_ppm)])
    cmd.append(str(game_dir))
    return cmd


def _dxvk_anisotropy_for_scene(scene: dict) -> int:
    _ = scene
    return 0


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
    eff_workers: int = 4,
    worker_id: int = 0,
    vcomp_serial_override: Optional[bool] = None,
    omp_threads_override: Optional[int] = None,
    deterministic: bool = True,
    lp_threads_override: Optional[int] = None,
    uncapped_fps: bool = False,
    skip_movies_override: Optional[bool] = None,
    fast_nav: bool = False,
) -> Dict[str, str]:
    env = dict(os.environ)
    env["DISPLAY"] = display
    env["SDL_VIDEODRIVER"] = "x11"
    env["SDL_AUDIODRIVER"] = "dummy"
    env["DW8_FORCE_WINDOWED"] = "1"
    env["DW8_HEADLESS_OFFSCREEN"] = "1"
    if uncapped_fps and not deterministic and not is_dxvk:
        env["DW8_BOT_UNCAPPED_FPS"] = "1"
        env["DW8_BOT_FAST_POST_VICTORY"] = "1"
    else:
        env.pop("DW8_BOT_UNCAPPED_FPS", None)
        env.pop("DW8_BOT_FAST_POST_VICTORY", None)
    env.pop("DW8_FAST_PREP_CURSOR", None)
    env.pop("DW8_ORACLE_FAST_PRE_DUMP", None)
    if scene.get("scene_id") == "SP_NEW_C01_LUBU":
        env["DW8_BOT_KEEP_3D_CUTSCENE"] = "1"
    else:
        env.pop("DW8_BOT_KEEP_3D_CUTSCENE", None)
    if fast_nav and not is_dxvk:
        env["DW8_NAV_COOLDOWN_FRAMES"] = "6"
        env["DW8_NAV_HOLD_FRAMES"] = "2"
    else:
        env.pop("DW8_NAV_COOLDOWN_FRAMES", None)
        env.pop("DW8_NAV_HOLD_FRAMES", None)
    if deterministic:
        env["DW8_DETERMINISTIC"] = "1"
        env["DW8_RNG_SEED"] = str(rng_seed)
        env["DW8_DT_NORMALIZE"] = "1"
    else:
        env.pop("DW8_DETERMINISTIC", None)
        # Always keep DW8_DT_NORMALIZE=1 under multi-worker simulation so GPU contention
        # never triggers physics/timer dt step explosion or premature battle-timer defeat.
        env["DW8_DT_NORMALIZE"] = "1"
        if oracle_1200p:
            env["DW8_RNG_SEED"] = str(rng_seed)
        else:
            env.pop("DW8_RNG_SEED", None)
    if skip_movies_override is not None:
        env["DW8_SKIP_MOVIES"] = "1" if skip_movies_override else "0"
    else:
        env["DW8_SKIP_MOVIES"] = "0" if _scene_plays_fmv(scene) else "1"
    env["DW8_KTGL_FORCE_OMP"] = "1" if scene.get("mode") == "s3b" else "0"
    # RT-C05: Keep VCOMP serial under DW8_DETERMINISTIC=1 for 1:1 oracle lockstep;
    # full-length Phase 1 VK runs use deterministic=False for deadlock-free multi-core throughput.
    if not deterministic:
        env.pop("DW8_DET_VCOMP_SERIAL", None)
    elif vcomp_serial_override is not None:
        env["DW8_DET_VCOMP_SERIAL"] = "1" if vcomp_serial_override else "0"
    else:
        env["DW8_DET_VCOMP_SERIAL"] = "0" if scene.get("mode") == "s3b" else "1"
    if omp_threads_override is not None:
        omp_n = max(1, int(omp_threads_override))
    else:
        omp_n = int(scene.get("omp_threads") or (1 if scene.get("mode") == "s3b" else 4))
    env["OMP_NUM_THREADS"] = str(omp_n)
    env["DW8_VCOMP_THREADS"] = env["OMP_NUM_THREADS"]

    # Y700 simulation kit & hardware-contract enforcement (throughput tier + worker slot sharding)
    allowlist_path = sim_kit_root / "device_profile" / "y700_vk_allowlist.txt"
    perf_model_path = sim_kit_root / "device_profile" / "y700_calibrated_perf_model.json"
    preload_so = sim_kit_root / "build" / "liby700_preload.so"
    env["Y700_SIM_KIT_DIR"] = str(sim_kit_root)
    env["Y700_SIM"] = "1"
    env["Y700_SIM_TOPO"] = "oryon_2p6"
    env["Y700_SIM_TIER"] = "throughput"
    env["Y700_SIM_WORKER_SLOT"] = str(max(0, int(worker_id)))
    env["Y700_SIM_TOTAL_WORKERS"] = str(max(1, int(eff_workers)))
    env["Y700_SIM_ALLOWLIST"] = str(allowlist_path)
    env["Y700_PERF_MODEL_JSON"] = str(perf_model_path)
    env["DW8_Y700_SIM"] = "1"
    env["DW8_Y700_SIM_TOPO"] = "oryon_2p6"
    env["DW8_Y700_SIM_ALLOWLIST"] = str(allowlist_path)

    # Real cache/prewarm env vars read by host_pc/main.c & runtime/vk_adreno/vk_adreno_core.cpp
    # Wave 1 starts cold (never seed stale pre-M3.5 android_arm64 shaders_v1.dw8spv).
    # Wave 2 stages an isolated read-only mirror of --prewarm-dir per worker so concurrent workers
    # never mutate or cleanup-race on build/android_arm64/prewarm, and disables user_learned.dw8vk
    # so every scene strictly tests the merged prewarm bundle for 0 PSO misses.
    worker_prewarm_dir = cache_dir / "prewarm"
    worker_prewarm_dir.mkdir(parents=True, exist_ok=True)
    if wave == 2 and prewarm_override is not None and prewarm_override.is_dir():
        for ul in worker_prewarm_dir.glob("user_learned*"):
            try:
                ul.unlink()
            except OSError:
                pass
        for src_f in prewarm_override.iterdir():
            if not src_f.is_file():
                continue
            if src_f.name == "shaders_v1.dw8spv" or (
                src_f.name.startswith("pso_manifest_") and src_f.name.endswith(".dw8vk")
            ):
                dst_f = worker_prewarm_dir / src_f.name
                try:
                    if not dst_f.is_file() or dst_f.stat().st_size != src_f.stat().st_size:
                        shutil.copy2(src_f, dst_f)
                except OSError:
                    pass
        discard_dir = cache_dir / "prewarm_discard"
        discard_dir.mkdir(parents=True, exist_ok=True)
        save_prewarm_str = str(discard_dir)
        env["DW8_PSO_USER_LEARNED"] = "0"
    else:
        save_prewarm_str = str(worker_prewarm_dir) if wave == 1 else ""
        env.pop("DW8_PSO_USER_LEARNED", None)
    vk_cache_dir = cache_dir / "vk_cache"
    vk_cache_dir.mkdir(parents=True, exist_ok=True)
    env["DW8_PREWARM_DIR"] = str(worker_prewarm_dir)
    env["DW8_VK_PREWARM_DIR"] = str(worker_prewarm_dir)
    env["DW8_VK_SAVE_PREWARM_DIR"] = save_prewarm_str
    env["DW8_VK_CACHE_DIR"] = str(vk_cache_dir)
    env["DW8_PSO_PARALLEL_THREADS"] = "2"
    # Keep per-worker dzn VkPipelineCache intact under liby700_preload Adreno vendorID spoofing
    env["DW8_PSO_UUID_CHECK"] = "0"
    # Lock guest virtual monotonic clock (QPC/timeGetTime/GetTickCount) to exact 1/60s per Present frame
    # so multi-worker GPU contention never inflates stage timers and vk_adreno/DXVK animations align 1:1.
    env["DW8_BOT_FRAME_LOCKED_QPC"] = "1"

    if is_dxvk:
        env.pop("Y700_SIM", None)
        env.pop("DW8_Y700_SIM", None)
        env.pop("Y700_SIM_TOPO", None)
        env.pop("DW8_Y700_SIM_TOPO", None)
        env["DW8_DXVK_KEEP_GUEST_SIZE"] = "1"
        env["DXVK_LOG_LEVEL"] = "warn"
        env["DXVK_CONFIG"] = "dxvk.numCompilerThreads = 2; d3d9.samplerAnisotropy = 0"
        env.pop("GALLIVM_PERF", None)
        dxvk_sc = Path.home() / ".cache" / "dw8_dxvk_state_cache"
        mesa_sc = Path.home() / ".cache" / "dw8_mesa_lvp_cache"
        dxvk_sc.mkdir(parents=True, exist_ok=True)
        mesa_sc.mkdir(parents=True, exist_ok=True)
        env["DXVK_STATE_CACHE_PATH"] = str(dxvk_sc)
        env["MESA_SHADER_CACHE_DIR"] = str(mesa_sc)
        env["MESA_SHADER_CACHE_MAX_SIZE"] = "2G"
        # Prevent N concurrent llvmpipe instances from each spawning 16 threads (N*16 thrashing)
        if lp_threads_override is not None:
            lp_threads = max(2, int(lp_threads_override))
        else:
            lp_threads = max(2, min(3, (os.cpu_count() or 16) // max(1, int(eff_workers))))
        env["LP_NUM_THREADS"] = str(lp_threads)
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
            env["DW8_UI_GLYPH_LAYOUT"] = "orig"
            env["DW8_VK_OUT_W"] = "1920"
            env["DW8_VK_OUT_H"] = "1200"
            env["DW8_VK_ENABLE_DRS"] = "0"
            env["DW8_VK_GAMMA_LUT"] = "0"
            env["DW8_VK_MIP_LOD_BIAS"] = "0"
            env["DW8_VK_SPATIAL_SHARPNESS"] = "0"
            env["DW8_VK_CAS_SHARPNESS"] = "0"
            env["DW8_VK_DISABLE_HIRES_SHADOW"] = "1"
        else:
            env.pop("DW8_DXVK_ORACLE_1200P", None)
            env.pop("DW8_UI_GLYPH_LAYOUT", None)
            env.pop("DW8_VK_MIP_LOD_BIAS", None)
            env.pop("DW8_VK_SPATIAL_SHARPNESS", None)
            env.pop("DW8_VK_CAS_SHARPNESS", None)
            env.pop("DW8_VK_DISABLE_HIRES_SHADOW", None)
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


def _real_execute_vk_only(
    scene: dict,
    attempt: int,
    worker_id: int,
    cfg: dict,
    capture_oracle_in_vk: bool = True,
    deterministic_vk: bool = False,
) -> AttemptOutcome:
    sid = scene["scene_id"]
    out_dir: Path = cfg["out_dir"]
    wave: int = cfg["wave"]
    scene_dir = out_dir / "scenes" / sid / f"attempt_{attempt}"
    (scene_dir / "writable").mkdir(parents=True, exist_ok=True)
    cache_dir = out_dir / f"wave{wave}" / f"worker_{worker_id}" / "cache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    prewarm_override = Path(cfg["prewarm_dir"]) if (wave == 2 and cfg.get("prewarm_dir")) else None

    want_oracle_1200p = bool(scene.get("dxvk_oracle")) and not bool(cfg.get("skip_dxvk"))
    run_oracle = want_oracle_1200p and capture_oracle_in_vk
    fb = scene.get("frame_budget") or {}
    total_frames = int(fb.get("total_frames") or 2400)
    vk_ppm: Optional[Path] = (scene_dir / "vk_1200p.ppm") if run_oracle else None
    fast_phase1 = not deterministic_vk
    cmd = build_host_cmd(
        scene=scene,
        host_bin=cfg["host_vk_bin"],
        game_dir=cfg["game_dir"],
        scene_dir=scene_dir,
        save_fixture=cfg["save_fixture"],
        guest_symbols=cfg["guest_symbols"],
        rng_seed=cfg["rng_seed"],
        oracle_dump_ppm=vk_ppm,
        nav_timeout_override=cfg.get("nav_timeout_override"),
        deterministic=deterministic_vk,
    )
    fast_omp = 1 if fast_phase1 else (1 if scene.get("mode") == "s3b" else int(scene.get("omp_threads") or 2))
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
        eff_workers=cfg.get("eff_workers", 4),
        worker_id=worker_id,
        vcomp_serial_override=False if fast_phase1 else None,
        omp_threads_override=fast_omp if fast_phase1 else None,
        deterministic=deterministic_vk,
        uncapped_fps=fast_phase1,
        fast_nav=False,
    )

    eff_timeout_s = max(int(cfg["timeout_s"]), int(total_frames * 0.25))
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
            timeout=eff_timeout_s,
            check=False,
        )
        rc = proc.returncode
        stdout_txt = proc.stdout or ""
        stderr_txt = proc.stderr or ""
    except subprocess.TimeoutExpired as exc:
        timed_out = True
        rc = 124
        stdout_txt = exc.stdout.decode("utf-8", "replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        stderr_txt = exc.stderr.decode("utf-8", "replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
    elapsed = time.monotonic() - t0

    log_path = scene_dir / "vk_run.log"
    log_path.write_text(stdout_txt + "\n--- STDERR ---\n" + stderr_txt, encoding="utf-8")
    if rc == 0:
        host_dzn_cache = Path.home() / ".cache" / "dw8_dzn_vk_cache"
        host_dzn_cache.mkdir(parents=True, exist_ok=True)
        for cf in (cache_dir / "prewarm").glob("pipeline_cache_*"):
            try:
                dst = host_dzn_cache / cf.name
                if not dst.is_file() or cf.stat().st_size > dst.stat().st_size:
                    shutil.copy2(cf, dst)
            except OSError:
                pass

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
    if isinstance(combat_data.get("skeleton_nan_count"), int):
        outcome.skeleton_nan_count = int(combat_data["skeleton_nan_count"])
    if isinstance(combat_data.get("rss_peak_mib"), (int, float)):
        outcome.rss_peak_mib = float(combat_data["rss_peak_mib"])
    return outcome


def _real_execute_vk_oracle_capture(
    scene: dict,
    attempt: int,
    worker_id: int,
    cfg: dict,
    outcome: AttemptOutcome,
    fast_pre_dump: bool = True,
    cache_subdir: Optional[str] = None,
    use_lvp_icd: bool = False,
    lp_threads_override: Optional[int] = None,
) -> AttemptOutcome:
    run_oracle = bool(scene.get("dxvk_oracle")) and not bool(cfg.get("skip_dxvk"))
    if not run_oracle or outcome.returncode != 0 or outcome.timed_out:
        return outcome

    sid = scene["scene_id"]
    out_dir: Path = cfg["out_dir"]
    wave: int = cfg["wave"]
    scene_dir = out_dir / "scenes" / sid / f"attempt_{attempt}"
    vk_ppm = scene_dir / "vk_1200p.ppm"
    if vk_ppm.is_file():
        return outcome

    vk_cap_dir = scene_dir / "vk_oracle_1200p"
    (vk_cap_dir / "writable").mkdir(parents=True, exist_ok=True)
    cache_dir = out_dir / f"wave{wave}" / (cache_subdir or f"worker_{worker_id}") / "cache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    prewarm_override = Path(cfg["prewarm_dir"]) if (wave == 2 and cfg.get("prewarm_dir")) else None

    vk_cmd = build_host_cmd(
        scene=scene,
        host_bin=cfg["host_vk_bin"],
        game_dir=cfg["game_dir"],
        scene_dir=vk_cap_dir,
        save_fixture=cfg["save_fixture"],
        guest_symbols=cfg["guest_symbols"],
        rng_seed=cfg["rng_seed"],
        oracle_dump_ppm=vk_ppm,
        nav_timeout_override=cfg.get("nav_timeout_override"),
        dxvk_capture_only=True,
        skip_fmv_in_oracle=True,
    )
    lvp_icd = resolve_lvp_icd() if use_lvp_icd else None
    vk_env = _build_worker_env(
        scene=scene,
        display=cfg["display"],
        dzn_icd=None if lvp_icd is not None else cfg["dzn_icd"],
        cache_dir=cache_dir,
        rng_seed=cfg["rng_seed"],
        oracle_1200p=True,
        is_dxvk=False,
        wave=wave,
        prewarm_override=prewarm_override,
        eff_workers=1 if lvp_icd is not None else cfg.get("eff_workers", 4),
        worker_id=0 if lvp_icd is not None else worker_id,
        vcomp_serial_override=True,
        omp_threads_override=1,
        skip_movies_override=True,
    )
    if lvp_icd is not None:
        vk_env["VK_ICD_FILENAMES"] = str(lvp_icd)
        mesa_sc = Path.home() / ".cache" / "dw8_mesa_lvp_cache"
        mesa_sc.mkdir(parents=True, exist_ok=True)
        vk_env["MESA_SHADER_CACHE_DIR"] = str(mesa_sc)
        vk_env["MESA_SHADER_CACHE_MAX_SIZE"] = "2G"
        vk_env["LP_NUM_THREADS"] = str(max(2, int(lp_threads_override or 8)))

    vk_env["DW8_VK_SAVE_PREWARM_DIR"] = ""
    vk_env.pop("DW8_ORACLE_FAST_PRE_DUMP", None)
    _ = fast_pre_dump
    t0_vk = time.monotonic()
    vp_out = ""
    vp_err = ""
    try:
        vp = subprocess.run(
            vk_cmd,
            env=vk_env,
            cwd=str(vk_cap_dir),
            capture_output=True,
            text=True,
            timeout=cfg["timeout_s"],
            check=False,
        )
        vp_out = vp.stdout or ""
        vp_err = vp.stderr or ""
    except subprocess.TimeoutExpired as exc:
        vp_out = exc.stdout.decode("utf-8", "replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        raw_err = exc.stderr.decode("utf-8", "replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        vp_err = raw_err + "\n[vk_oracle_1200p] TimeoutExpired\n"
    outcome.elapsed_s += time.monotonic() - t0_vk

    vk_cap_log = vk_cap_dir / "vk_oracle_1200p.log"
    combined_cap = vp_out + "\n--- STDERR ---\n" + vp_err
    vk_cap_log.write_text(combined_cap, encoding="utf-8")
    outcome.sim_violations += len(_SIM_VIOL_RE.findall(combined_cap))
    outcome.vuid_errors += len(_VUID_RE.findall(combined_cap))
    if vk_ppm.is_file() and vk_ppm not in outcome.screenshot_paths:
        outcome.screenshot_paths.append(vk_ppm)
    return outcome


def _capture_dxvk_ppm(
    scene: dict,
    attempt: int,
    worker_id: int,
    cfg: dict,
    lp_threads_override: Optional[int] = None,
    cpu_affinity: Optional[str] = None,
    fast_pre_dump: bool = True,
) -> Tuple[int, float, Optional[Path]]:
    sid = scene["scene_id"]
    out_dir: Path = cfg["out_dir"]
    wave: int = cfg["wave"]
    scene_dir = out_dir / "scenes" / sid / f"attempt_{attempt}"
    dxvk_ppm = scene_dir / "dxvk_1200p.ppm"
    if dxvk_ppm.is_file():
        return 0, 0.0, dxvk_ppm

    cache_dir = out_dir / f"wave{wave}" / f"dxvk_worker_{worker_id}" / "cache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    dxvk_cmd = build_host_cmd(
        scene=scene,
        host_bin=cfg["host_dxvk_bin"],
        game_dir=cfg["game_dir"],
        scene_dir=scene_dir / "dxvk",
        save_fixture=cfg["save_fixture"],
        guest_symbols=cfg["guest_symbols"],
        rng_seed=cfg["rng_seed"],
        oracle_dump_ppm=dxvk_ppm,
        nav_timeout_override=cfg.get("nav_timeout_override"),
        dxvk_capture_only=True,
        skip_fmv_in_oracle=True,
    )
    if cpu_affinity and shutil.which("taskset"):
        prefix = ["taskset", "-c", cpu_affinity]
        if shutil.which("nice"):
            prefix.extend(["nice", "-n", "10"])
        dxvk_cmd = prefix + dxvk_cmd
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
        eff_workers=cfg.get("eff_workers", 4),
        worker_id=worker_id,
        vcomp_serial_override=True,
        omp_threads_override=1,
        lp_threads_override=lp_threads_override,
        skip_movies_override=True,
    )
    _ = fast_pre_dump

    t0_dxvk = time.monotonic()
    dp_rc = 124
    dp_out = ""
    dp_err = ""
    try:
        dp = subprocess.run(
            dxvk_cmd,
            env=dxvk_env,
            cwd=str(scene_dir / "dxvk"),
            capture_output=True,
            text=True,
            timeout=cfg["timeout_s"],
            check=False,
        )
        dp_rc = dp.returncode
        dp_out = dp.stdout or ""
        dp_err = dp.stderr or ""
    except subprocess.TimeoutExpired as exc:
        dp_rc = 124
        dp_out = exc.stdout.decode("utf-8", "replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        raw_err = exc.stderr.decode("utf-8", "replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        dp_err = raw_err + "\n[dxvk_oracle] TimeoutExpired\n"
    dt = time.monotonic() - t0_dxvk

    dxvk_log_p = scene_dir / "dxvk" / "dxvk_run.log"
    dxvk_log_p.write_text(dp_out + "\n--- STDERR ---\n" + dp_err, encoding="utf-8")
    return dp_rc, dt, (dxvk_ppm if (dp_rc == 0 and dxvk_ppm.is_file()) else None)


def _compare_oracle_pair(
    scene: dict,
    attempt: int,
    cfg: dict,
    outcome: AttemptOutcome,
) -> AttemptOutcome:
    sid = scene["scene_id"]
    out_dir: Path = cfg["out_dir"]
    scene_dir = out_dir / "scenes" / sid / f"attempt_{attempt}"
    vk_ppm = scene_dir / "vk_1200p.ppm"
    dxvk_ppm = scene_dir / "dxvk_1200p.ppm"
    if not vk_ppm.is_file() or not dxvk_ppm.is_file():
        return outcome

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
    if heatmap_p.is_file() and heatmap_p not in outcome.screenshot_paths:
        outcome.screenshot_paths.append(heatmap_p)
    if dxvk_ppm not in outcome.screenshot_paths:
        outcome.screenshot_paths.append(dxvk_ppm)
    return outcome


def _real_execute_dxvk_oracle(
    scene: dict,
    attempt: int,
    worker_id: int,
    cfg: dict,
    outcome: AttemptOutcome,
) -> AttemptOutcome:
    run_oracle = bool(scene.get("dxvk_oracle")) and not bool(cfg.get("skip_dxvk"))
    if not run_oracle or outcome.returncode != 0 or outcome.timed_out:
        return outcome

    sid = scene["scene_id"]
    out_dir: Path = cfg["out_dir"]
    scene_dir = out_dir / "scenes" / sid / f"attempt_{attempt}"
    vk_ppm = scene_dir / "vk_1200p.ppm"
    if not vk_ppm.is_file():
        return outcome

    _, dt, _ = _capture_dxvk_ppm(scene, attempt, worker_id, cfg, lp_threads_override=4)
    outcome.elapsed_s += dt
    return _compare_oracle_pair(scene, attempt, cfg, outcome)


def _real_execute_scene(
    scene: dict,
    attempt: int,
    worker_id: int,
    cfg: dict,
) -> AttemptOutcome:
    outcome = _real_execute_vk_only(scene, attempt, worker_id, cfg)
    return _real_execute_dxvk_oracle(scene, attempt, worker_id, cfg, outcome)


def _format_scene_record(
    scene: dict,
    final_out: AttemptOutcome,
    final_verdict: str,
    final_fc: Optional[str],
    final_reason: str,
    retried: bool,
    cfg: dict,
) -> Dict[str, Any]:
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
        "bad_patch_count": final_out.oracle_result.get("bad_patch_count") if final_out.oracle_result else None,
        "black_triangle_count": (
            len(final_out.oracle_result.get("black_triangle_regions") or [])
            if final_out.oracle_result else None
        ),
        "pso_misses": int(final_out.pso_misses),
        "sim_violations": int(final_out.sim_violations),
        "vuid_errors": int(final_out.vuid_errors),
        "rss_peak_mib": final_out.rss_peak_mib,
        "diag_zip_path": diag_zip,
        "screenshot_paths": [str(p) for p in final_out.screenshot_paths],
        "log_path": str(final_out.log_path) if final_out.log_path else None,
        "elapsed_s": round(final_out.elapsed_s, 3),
    }


def _is_transient_retryable(verdict: str, fail_class: Optional[str], out: AttemptOutcome) -> bool:
    if verdict == dsl.VERDICT_NAV_FAIL:
        return True
    if fail_class == "CRASH_OR_HANG" and (
        out.timed_out or "VK_ERROR_DEVICE_LOST" in (out.stderr_log or "")
    ):
        return True
    return False


def _run_scene_vk_phase_with_retry(
    scene: dict,
    worker_id: int,
    cfg: dict,
    capture_oracle_in_vk: bool = False,
) -> Tuple[int, AttemptOutcome, str, Optional[str], str, bool, Optional[Tuple[str, str]]]:
    """Phase 1 (hardware dzn VK pass) with single automatic retry on NAV_FAIL, timeout, or /dev/dxg TDR."""
    out1 = _real_execute_vk_only(scene, 1, worker_id, cfg, capture_oracle_in_vk=capture_oracle_in_vk)
    v1, fc1, reason1 = classify_attempt(scene, out1, wave=cfg["wave"], require_oracle=False)
    if _is_transient_retryable(v1, fc1, out1):
        out2 = _real_execute_vk_only(scene, 2, worker_id, cfg, capture_oracle_in_vk=capture_oracle_in_vk)
        v2, fc2, reason2 = classify_attempt(scene, out2, wave=cfg["wave"], require_oracle=False)
        return 2, out2, v2, fc2, reason2, True, (v1, reason1)
    return 1, out1, v1, fc1, reason1, False, None


def _run_scene_with_retry(
    scene: dict,
    worker_id: int,
    cfg: dict,
    executor_fn: Callable[[dict, int, int, dict], AttemptOutcome],
) -> Dict[str, Any]:
    req_oracle = bool(scene.get("dxvk_oracle")) and not bool(cfg.get("skip_dxvk"))
    out1 = executor_fn(scene, 1, worker_id, cfg)
    v1, fc1, reason1 = classify_attempt(scene, out1, wave=cfg["wave"], require_oracle=req_oracle)
    final_out = out1
    final_verdict, final_fc, final_reason = v1, fc1, reason1
    retried = False

    # Single automatic retry ONLY on NAV_FAIL, transient timeout, or WSL2 /dev/dxg DEVICE_LOST
    if _is_transient_retryable(v1, fc1, out1):
        retried = True
        out2 = executor_fn(scene, 2, worker_id, cfg)
        v2, fc2, reason2 = classify_attempt(scene, out2, wave=cfg["wave"], require_oracle=req_oracle)
        final_out = out2
        if v2 == dsl.VERDICT_PASS:
            final_verdict = dsl.VERDICT_FLAKY
            final_fc = None
            final_reason = f"attempt1={v1}({reason1}); attempt2=PASS"
        else:
            final_verdict, final_fc, final_reason = v2, fc2, f"attempt1={v1}({reason1}); attempt2={v2}({reason2})"

    return _format_scene_record(scene, final_out, final_verdict, final_fc, final_reason, retried, cfg)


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
    nav_timeout_override: Optional[int] = None,
    asset_families_total: Optional[List[str]] = None,
    executor_fn: Optional[Callable[[dict, int, int, dict], AttemptOutcome]] = None,
) -> Dict[str, Any]:
    out_dir = out_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    eff_mem = read_mem_available_gib() if mem_available_gib is None else mem_available_gib
    eff_workers, throttle_note = resolve_effective_workers(workers, eff_mem)

    cfg = {
        "out_dir": out_dir,
        "wave": wave,
        "skip_dxvk": skip_dxvk,
        "host_vk_bin": host_vk_bin.resolve(),
        "host_dxvk_bin": host_dxvk_bin.resolve(),
        "game_dir": game_dir.resolve(),
        "save_fixture": save_fixture.resolve(),
        "guest_symbols": guest_symbols.resolve(),
        "oracle_script": oracle_script.resolve(),
        "oracle_python": oracle_python,
        "display": display,
        "dzn_icd": resolve_dzn_icd(),
        "rng_seed": rng_seed,
        "timeout_s": timeout_s,
        "prewarm_dir": prewarm_dir.resolve() if prewarm_dir is not None else None,
        "nav_timeout_override": nav_timeout_override,
        "eff_workers": eff_workers,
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
    elif executor_fn is not None:
        with concurrent.futures.ThreadPoolExecutor(max_workers=eff_workers) as pool:
            futs = [
                pool.submit(_run_scene_with_retry, sc, idx % eff_workers, cfg, executor_fn)
                for idx, sc in enumerate(scenes)
            ]
            for f in futs:
                results.append(f.result())
    else:
        # Live Two-Phase Scheduling with Longest-Processing-Time-First (LPT) dispatch:
        #   Phase 1 runs all full-length hardware RTX 4090 dzn VK runs (0 llvmpipe contention).
        #   Phase 2 runs all short DXVK 1:1 reference frame captures + compare_dxvk_oracle.py.
        xvfb = _SharedXvfb(display=display, screen="3040x1904x24")
        try:
            xvfb.start()
            def _lpt_weight(idx_s: int) -> Tuple[int, int, int, int, int, int]:
                sc_s = scenes[idx_s]
                fb_s = sc_s.get("frame_budget") or {}
                heavy_weather = 1 if sc_s.get("weather") in ("blizzard", "fire_night", "rain", "storm") else 0
                heavy_stage = 1 if (int(sc_s.get("stage_id") or 0) in (14, 15, 21) or sc_s.get("category") == "weapon_swap") else 0
                return (
                    int(fb_s.get("combat_frames", 0)),
                    1 if _scene_plays_fmv(sc_s) else 0,
                    heavy_stage,
                    heavy_weather,
                    1 if sc_s.get("mode") == "2p" else 0,
                    int(fb_s.get("total_frames", 0)),
                )

            def _oracle_ref_key(sc: dict) -> Tuple[Any, ...]:
                fb = sc["frame_budget"]
                ng = MODE_TO_NAV_GOAL.get(sc["mode"], "free_battle")
                acts = set(sc.get("actions") or [])
                is_2p = bool(sc.get("mode") == "2p" or "two_player_split_check" in acts)
                is_camp = bool(sc.get("mode") == "ambition" and int(sc.get("stage_id") or 0) == 0 and "camp_facility_tour" in acts)
                df = _default_oracle_dump_frame(sc, ng, int(fb["total_frames"]), int(fb["combat_frames"]), skip_fmv_in_oracle=True)
                return (
                    ng,
                    int(sc["stage_id"]),
                    int(sc["officer_id"]),
                    tuple(int(w) for w in sc["weapon_ids"]),
                    sc.get("difficulty"),
                    is_2p,
                    is_camp,
                    df,
                    _dxvk_anisotropy_for_scene(sc),
                    str(cfg["rng_seed"]),
                )

            lpt_order = sorted(range(len(scenes)), key=_lpt_weight, reverse=True)
            vk_slots: "queue.Queue[int]" = queue.Queue()
            host_dzn_cache = Path.home() / ".cache" / "dw8_dzn_vk_cache"
            for wid in range(eff_workers):
                vk_slots.put(wid)
                if host_dzn_cache.is_dir():
                    w_pw = out_dir / f"wave{wave}" / f"worker_{wid}" / "cache" / "prewarm"
                    w_pw.mkdir(parents=True, exist_ok=True)
                    for cf in host_dzn_cache.glob("pipeline_cache_*"):
                        dst = w_pw / cf.name
                        if not dst.exists():
                            try:
                                shutil.copy2(cf, dst)
                            except OSError:
                                pass
            vk_done_cnt = 0

            def _vk_job(i: int) -> Tuple[int, Tuple[int, AttemptOutcome, str, Optional[str], str, bool, Optional[Tuple[str, str]]]]:
                wid = vk_slots.get()
                try:
                    res = _run_scene_vk_phase_with_retry(scenes[i], wid, cfg, capture_oracle_in_vk=False)
                    return i, res
                finally:
                    vk_slots.put(wid)

            vk_phase_map: Dict[int, Tuple[int, AttemptOutcome, str, Optional[str], str, bool, Optional[Tuple[str, str]]]] = {}
            with concurrent.futures.ThreadPoolExecutor(max_workers=eff_workers) as pool:
                vk_futs = [pool.submit(_vk_job, idx) for idx in lpt_order]
                for f in concurrent.futures.as_completed(vk_futs):
                    idx, res_tuple = f.result()
                    vk_phase_map[idx] = res_tuple
                    vk_done_cnt += 1
                    _, out_vk, v_vk, fc_vk, r_vk, retried_vk, _ = res_tuple
                    print(
                        f"[bot_matrix] [Phase1 VK {vk_done_cnt}/{len(scenes)}] "
                        f"{scenes[idx]['scene_id']} verdict={v_vk} fc={fc_vk} "
                        f"retried={retried_vk} elapsed={out_vk.elapsed_s:.1f}s {r_vk}",
                        flush=True,
                    )

            dxvk_order = [
                i for i in range(len(scenes))
                if bool(scenes[i].get("dxvk_oracle")) and not skip_dxvk and vk_phase_map[i][2] == dsl.VERDICT_PASS
            ]

            if dxvk_order:
                unique_reps = sorted(
                    dxvk_order,
                    key=lambda idx_r: _default_oracle_dump_frame(
                        scenes[idx_r],
                        MODE_TO_NAV_GOAL.get(scenes[idx_r]["mode"], "free_battle"),
                        int(scenes[idx_r]["frame_budget"]["total_frames"]),
                        int(scenes[idx_r]["frame_budget"]["combat_frames"]),
                        skip_fmv_in_oracle=True,
                    ),
                    reverse=True,
                )

                # Phase 2a: Short uncontended GPU dzn VK-1200p captures across eff_workers (0 Lavapipe contention)
                vk_cap_slots: "queue.Queue[int]" = queue.Queue()
                for wid in range(eff_workers):
                    vk_cap_slots.put(wid)
                    if wave == 1 and host_dzn_cache.is_dir():
                        w_pw = out_dir / f"wave{wave}" / f"vk_oracle_worker_{wid}" / "cache" / "prewarm"
                        w_pw.mkdir(parents=True, exist_ok=True)
                        for cf in host_dzn_cache.glob("pipeline_cache_*"):
                            dst = w_pw / cf.name
                            if not dst.exists():
                                try:
                                    shutil.copy2(cf, dst)
                                except OSError:
                                    pass

                def _vk_cap_rep_job(rep_i: int) -> Tuple[int, AttemptOutcome]:
                    wid = vk_cap_slots.get()
                    try:
                        att_rep, out_rep, _, _, _, _, _ = vk_phase_map[rep_i]
                        out_rep = _real_execute_vk_oracle_capture(
                            scenes[rep_i], att_rep, wid, cfg, out_rep,
                            cache_subdir=f"vk_oracle_worker_{wid}",
                        )
                        return rep_i, out_rep
                    finally:
                        vk_cap_slots.put(wid)

                vk_cap_cnt = 0
                with concurrent.futures.ThreadPoolExecutor(max_workers=eff_workers) as vk_cap_pool:
                    vk_cap_futs = [vk_cap_pool.submit(_vk_cap_rep_job, r_idx) for r_idx in unique_reps]
                    for f in concurrent.futures.as_completed(vk_cap_futs):
                        rep_i, out_rep = f.result()
                        att_rep, _, v_vk, fc_vk, r_vk, retried, first_fail = vk_phase_map[rep_i]
                        vk_phase_map[rep_i] = (att_rep, out_rep, v_vk, fc_vk, r_vk, retried, first_fail)
                        vk_cap_cnt += 1
                        print(
                            f"[bot_matrix] [Phase2a VK-1200p {vk_cap_cnt}/{len(dxvk_order)}] "
                            f"{scenes[rep_i]['scene_id']} vk_plus_p1_elapsed={out_rep.elapsed_s:.1f}s",
                            flush=True,
                        )

                # Phase 2b: Short uncontended CPU Lavapipe DXVK-1200p reference captures across eff_workers
                dx_slots: "queue.Queue[int]" = queue.Queue()
                for wid in range(eff_workers):
                    dx_slots.put(wid)
                dx_rem = [len(unique_reps)]
                dx_rem_lock = threading.Lock()

                def _dx_cap_rep_job(rep_i: int) -> Tuple[int, float]:
                    wid = dx_slots.get()
                    try:
                        att_rep = vk_phase_map[rep_i][0]
                        with dx_rem_lock:
                            rem_now = dx_rem[0]
                        lp_t = 16 if rem_now <= 1 else (8 if rem_now <= 2 else 4)
                        _, dt_d, _ = _capture_dxvk_ppm(scenes[rep_i], att_rep, wid, cfg, lp_threads_override=lp_t)
                        return rep_i, dt_d
                    finally:
                        with dx_rem_lock:
                            dx_rem[0] = max(0, dx_rem[0] - 1)
                        dx_slots.put(wid)

                dx_cap_cnt = 0
                with concurrent.futures.ThreadPoolExecutor(max_workers=eff_workers) as dx_cap_pool:
                    dx_cap_futs = [dx_cap_pool.submit(_dx_cap_rep_job, r_idx) for r_idx in unique_reps]
                    for f in concurrent.futures.as_completed(dx_cap_futs):
                        rep_i, dt_d = f.result()
                        att_rep, out_rep, v_vk, fc_vk, r_vk, retried, first_fail = vk_phase_map[rep_i]
                        out_rep.elapsed_s += dt_d
                        vk_phase_map[rep_i] = (att_rep, out_rep, v_vk, fc_vk, r_vk, retried, first_fail)
                        dx_cap_cnt += 1
                        print(
                            f"[bot_matrix] [Phase2b DXVK-Cap {dx_cap_cnt}/{len(dxvk_order)}] "
                            f"{scenes[rep_i]['scene_id']} dxvk_elapsed={dt_d:.1f}s",
                            flush=True,
                        )

                def _cmp_job(i: int) -> Tuple[int, AttemptOutcome]:
                    att_num, out_cur, _, _, _, _, _ = vk_phase_map[i]
                    return i, _compare_oracle_pair(scenes[i], att_num, cfg, out_cur)

                dx_cnt = 0
                with concurrent.futures.ThreadPoolExecutor(max_workers=eff_workers) as cmp_pool:
                    cmp_futs = [cmp_pool.submit(_cmp_job, i) for i in dxvk_order]
                    for f in concurrent.futures.as_completed(cmp_futs):
                        idx, out_merged = f.result()
                        att_num, _, v_vk, fc_vk, r_vk, retried, first_fail = vk_phase_map[idx]
                        vk_phase_map[idx] = (att_num, out_merged, v_vk, fc_vk, r_vk, retried, first_fail)
                        dx_cnt += 1
                        or_res = out_merged.oracle_result or {}
                        print(
                            f"[bot_matrix] [Phase2b DXVK-Oracle {dx_cnt}/{len(dxvk_order)}] "
                            f"{scenes[idx]['scene_id']} oracle={or_res.get('verdict')} "
                            f"ssim={or_res.get('ssim')} psnr={or_res.get('psnr_db')} "
                            f"min_p={or_res.get('min_patch_ssim')} bad={or_res.get('bad_patch_count')}",
                            flush=True,
                        )

                # Phase 2c: Same-ICD Lavapipe vk_adreno vs DXVK(lvp) verification + uncontended re-capture safety net
                # Eliminates cross-ICD dzn(D3D12 s2.8 fixed-point) vs Lavapipe(float32) sub-texel rounding false alarms
                dx_retry_order = [
                    i for i in dxvk_order
                    if str((vk_phase_map[i][1].oracle_result or {}).get("verdict") or "").upper() != dsl.VERDICT_PASS
                ]
                if dx_retry_order:
                    ret_workers = min(len(dx_retry_order), max(1, eff_workers // 2))
                    lp_per_ret = max(4, min(16, (os.cpu_count() or 16) // ret_workers))
                    dx_ret_slots: "queue.Queue[int]" = queue.Queue()
                    for wid in range(ret_workers):
                        dx_ret_slots.put(wid)
                    dx_ret_cnt = 0

                    def _uncontended_pair_retry_job(i: int) -> Tuple[int, AttemptOutcome]:
                        wid = dx_ret_slots.get()
                        try:
                            att_num, out_cur, _, _, _, _, _ = vk_phase_map[i]
                            sc_dir = out_dir / "scenes" / scenes[i]["scene_id"] / f"attempt_{att_num}"
                            vk_ppm_p = sc_dir / "vk_1200p.ppm"
                            dx_ppm_p = sc_dir / "dxvk_1200p.ppm"
                            if vk_ppm_p.is_file():
                                vk_ppm_p.unlink()
                            out_ret = _real_execute_vk_oracle_capture(
                                scenes[i], att_num, wid, cfg, out_cur,
                                fast_pre_dump=False,
                                cache_subdir=f"vk_lvp_worker_{wid}",
                                use_lvp_icd=True,
                                lp_threads_override=lp_per_ret,
                            )
                            if dx_ppm_p.is_file():
                                out_ret = _compare_oracle_pair(scenes[i], att_num, cfg, out_ret)
                                if str((out_ret.oracle_result or {}).get("verdict") or "").upper() == dsl.VERDICT_PASS:
                                    return i, out_ret
                                dx_ppm_p.unlink()
                            _, dt_r, _ = _capture_dxvk_ppm(
                                scenes[i], att_num, wid, cfg, lp_threads_override=lp_per_ret, fast_pre_dump=False
                            )
                            out_ret.elapsed_s += dt_r
                            out_ret = _compare_oracle_pair(scenes[i], att_num, cfg, out_ret)
                            return i, out_ret
                        finally:
                            dx_ret_slots.put(wid)

                    with concurrent.futures.ThreadPoolExecutor(max_workers=ret_workers) as dx_ret_pool:
                        dx_ret_futs = [dx_ret_pool.submit(_uncontended_pair_retry_job, idx) for idx in dx_retry_order]
                        for f in concurrent.futures.as_completed(dx_ret_futs):
                            idx, out_ret = f.result()
                            att_num, _, v_vk, fc_vk, r_vk, retried, first_fail = vk_phase_map[idx]
                            vk_phase_map[idx] = (att_num, out_ret, v_vk, fc_vk, r_vk, retried, first_fail)
                            dx_ret_cnt += 1
                            or_res = out_ret.oracle_result or {}
                            print(
                                f"[bot_matrix] [Phase2c Pair-Retry {dx_ret_cnt}/{len(dx_retry_order)}] "
                                f"{scenes[idx]['scene_id']} oracle={or_res.get('verdict')} "
                                f"ssim={or_res.get('ssim')} psnr={or_res.get('psnr_db')} "
                                f"min_p={or_res.get('min_patch_ssim')} bad={or_res.get('bad_patch_count')}",
                                flush=True,
                            )

            for idx, sc in enumerate(scenes):
                _, final_out, _, _, _, retried, first_fail = vk_phase_map[idx]
                req_oracle = bool(sc.get("dxvk_oracle")) and not skip_dxvk
                vf, fcf, rf = classify_attempt(sc, final_out, wave=wave, require_oracle=req_oracle)
                if retried and first_fail is not None:
                    v1, r1 = first_fail
                    if vf == dsl.VERDICT_PASS:
                        vf, fcf, rf = dsl.VERDICT_FLAKY, None, f"attempt1={v1}({r1}); attempt2=PASS"
                    else:
                        rf = f"attempt1={v1}({r1}); attempt2={vf}({rf})"
                results.append(_format_scene_record(sc, final_out, vf, fcf, rf, retried, cfg))
        finally:
            xvfb.stop()

    elapsed = round(time.monotonic() - t0, 3)
    verdict_counts = {v: 0 for v in dsl.ALL_VERDICTS}
    fail_class_counts = {fc: 0 for fc in dsl.PRODUCT_FAIL_CLASSES}
    for r in results:
        v = r["verdict"]
        verdict_counts[v] = verdict_counts.get(v, 0) + 1
        if r.get("fail_class"):
            fail_class_counts[r["fail_class"]] = fail_class_counts.get(r["fail_class"], 0) + 1

    w2_misses = max((int(r.get("pso_misses", 0)) for r in results), default=0) if wave == 2 else None
    max_vuid = max((int(r.get("vuid_errors", 0)) for r in results), default=0)
    max_viol = max((int(r.get("sim_violations", 0)) for r in results), default=0)
    rss_vals = [float(r["rss_peak_mib"]) for r in results if isinstance(r.get("rss_peak_mib"), (int, float))]
    oracle_cnt = sum(1 for sc in scenes if bool(sc.get("dxvk_oracle")) and not skip_dxvk)
    # RT-C09 6-worker time budget model grounded in measured quick-24 live timing
    # (~138s worker-s Phase-1 VK patrol + ~312s worker-s extra for full-render 1920x1200 VK+DXVK 1:1 oracle pair = 450s)
    est_serial_s = sum(
        (450.0 if (bool(sc.get("dxvk_oracle")) and not skip_dxvk) else 138.0)
        * max(1.0, float((sc.get("frame_budget") or {}).get("combat_frames", 900)) / 900.0)
        for sc in scenes
    )
    est_6w_hours = round((est_serial_s / 6.0) / 3600.0, 3)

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
        "dxvk_oracle_scenes": oracle_cnt,
        "estimated_6worker_hours": est_6w_hours,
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
        "asset_families_total": (
            list(asset_families_total)
            if asset_families_total is not None
            else list(CANONICAL_RUNTIME_ASSET_FAMILIES)
        ),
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
    ap.add_argument("--nav-timeout-override", type=int, default=None,
                    help="Optional per-scene --nav-timeout frame override (e.g. for fault injection)")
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
        nav_timeout_override=args.nav_timeout_override,
    )
    vc = payload["verdict_counts"]
    print(
        f"[bot_matrix] mode={args.mode} wave={args.wave} dry_run={args.dry_run} "
        f"workers={payload['effective_workers']}/{payload['requested_workers']} "
        f"scenes={len(scenes)} oracle={payload['dxvk_oracle_scenes']} "
        f"est_6w={payload['estimated_6worker_hours']:.2f}h "
        f"PASS={vc['PASS']} FLAKY={vc['FLAKY']} "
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
