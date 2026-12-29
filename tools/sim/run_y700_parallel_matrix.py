#!/usr/bin/env python3
"""
tools/sim/run_y700_parallel_matrix.py

Parallel Y700 Gen 5 (SM8850P / Adreno 840 Vulkan 1.4.295) simulation matrix
orchestrator for dw8-recomp.

Architecture:
  - Single shared Xvfb :99 (3040x1904x24, no concurrent xvfb-run -a races)
  - Native ext4 workspace /tmp/dw8_parallel (zero DrvFS I/O contention)
  - /proc/meminfo MemAvailable >= 2200000 kB admission guard
  - Up to DW8_SIM_WORKERS=6 concurrent heavy dw8_host_y700 shards (LP_NUM_THREADS=2)
  - 13 Categories / 41 Sub-Scenarios (S0-S12) across 7 heavy shards (S1..S6 + S3b) + fast-track workers
  - Wave 1 (Cold Harvest + Fast-Track) -> merge_prewarm_caches.py ->
    Wave 2 (Warm Zero-Miss Verification, pso_misses == 0) ->
    PPM->PNG -> audit_sim_quality.py -> matrix_summary.json + matrix_report.md
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import signal
import struct
import subprocess
import sys
import threading
import time
import zlib
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.abspath(os.path.join(SCRIPT_DIR, "..", ".."))
sys.path.insert(0, SCRIPT_DIR)

import audit_sim_quality  # noqa: E402
import merge_prewarm_caches  # noqa: E402

MEM_AVAIL_GUARD_KB = 2_200_000
DEFAULT_WORK_DIR = os.path.expanduser("~/workspace/dw8_y700_calibrated_run")
DEFAULT_DISPLAY = ":99"
SIM_KIT_ROOT = os.environ.get("Y700_SIM_KIT_DIR", os.path.expanduser("~/workspace/y700-sim-kit"))
SIM_KIT_PRELOAD_SO = os.path.join(SIM_KIT_ROOT, "build", "liby700_preload.so")
SIM_KIT_ALLOWLIST = os.path.join(SIM_KIT_ROOT, "device_profile", "y700_vk_allowlist.txt")
SIM_KIT_PERF_MODEL = os.path.join(SIM_KIT_ROOT, "device_profile", "y700_calibrated_perf_model.json")
DZN_CANDIDATE_DIRS = [
    os.path.expanduser("~/.local/y700_sim_dzn"),
    os.path.expanduser("~/.local/dw8_dzn_rtx4090"),
]
DZN_DEFAULT_DIR = next((d for d in DZN_CANDIDATE_DIRS if os.path.isfile(os.path.join(d, "dzn_icd.json"))), DZN_CANDIDATE_DIRS[0])
DZN_DEFAULT_ICD = os.path.join(DZN_DEFAULT_DIR, "dzn_icd.json")
DZN_DEFAULT_LIB = os.path.join(DZN_DEFAULT_DIR, "lib")
MATRIX_MIRROR_DIR = os.path.join(REPO_ROOT, "build", "host_pc", "y700_matrix_out")

# Canonical VVL scenario mapping (ERR-B25 / NEW-B17):
#   sim-kit profile (profiles/dw8_y700_matrix.json) <-> matrix fast-track ID
VVL_SIM_KIT_PROFILE_ID = "S7_LavapipeVVL_StrictAudit"
VVL_MATRIX_SCENARIO_ID = "S9_LavapipeVVL_StrictAudit"
VVL_SCENARIO_MAPPING: Dict[str, str] = {
    "sim_kit_profile_id": VVL_SIM_KIT_PROFILE_ID,
    "matrix_scenario_id": VVL_MATRIX_SCENARIO_ID,
}


# ---------------------------------------------------------------------------
# 13 Categories / 41 Sub-Scenarios (S0-S12) Matrix Catalog
# ---------------------------------------------------------------------------

SCENARIO_CATALOG: Dict[str, List[str]] = {
    "S0_ARM64_Core": [
        "ARM64 lifted difftest 200 funcs (--compare-orig)",
        "FP/x87 ULP tolerance & ABI parity",
    ],
    "S1_Boot_FMV_Save": [
        "Launch.exe cold boot under Oryon 2+6",
        "Real FFmpeg M*.bin FMV decode & texture upload",
        "Initial audio playback WAV capture",
        "Fresh atomic save (.tmp/.bak/rename)",
    ],
    "S2_Story_Factions": [
        "Story Mode Wei/Wu/Shu/Jin/Lu Bu faction select",
        "Campaign briefing B*.bin load",
        "Officer select screen UI & lighting",
        "Real-time 3D cutscene entry",
    ],
    "S3_XL_Combat_VCOMP": [
        "DW8_VCOMP_THREADS=4 parallel AI/physics",
        "DW8_DT_NORMALIZE=1 fixed-timestep stability",
        "Switch Attack / Storm Rush / Switch Counter inputs",
        "Musou & Awakening combat peak draws",
        "FAudio limiter WAV capture (0 clipped samples)",
        "Pure CPU+VkEnc throughput benchmark (DW8_VK_BENCH_CPU_ONLY=1)",
    ],
    "S4_FreeMode_Weather": [
        "Free Mode stage menu navigation",
        "Stage entry & terrain/skybox shaders",
        "Bodyguard & weather particle shader harvest",
    ],
    "S5_Ambition_Hub": [
        "Ambition Mode base camp hub entry",
        "Facility menu & navigation",
        "Expedition loop entry",
    ],
    "S6_Challenge_5": [
        "Challenge Mode menu & ruleset 1-5 shader coverage",
        "HUD timer/score rendering",
    ],
    "S7_Tempering_Weapons": [
        "Weapon blacksmith / tempering UI shaders",
        "Icon atlas & alpha-blended overlays",
    ],
    "S8_Cutscene_LipSync": [
        "3D event camera & depth-of-field (HexDOF)",
        "Cutscene dialogue overlay & voice sync",
    ],
    "S9_Rendering_Adreno": [
        "3040x1904 native RT & zero VUID errors",
        "Zero sim_violations against Y700 allowlist",
        "Warm PSO cache zero-miss verification (pso_misses == 0)",
    ],
    "S10_DLC_Gallery": [
        "DLC .dpk archive mount & asset read",
        "Gallery / Encyclopedia menu navigation",
        "High-res portrait texture upload",
    ],
    "S11_Input_Audio": [
        "Touch/Gamepad SDL2 input script injection",
        "FAudio XAudio2 voice/submix limiter & 0 drops",
    ],
    "S12_Y700_Twin_Contract": [
        "Hot swapchain recovery 20x (<20 ms)",
        "Thermal DRS levels 0..4 transitions",
        "DEVICE_LOST recreation & shadow restore",
        "Extension allowlist & io_uring/addr_2gb denial",
        "Oryon 2+6 heterogeneous topology pinning",
    ],
}


@dataclass
class HeavyShardSpec:
    shard_id: str
    categories: List[str]
    max_frames: int
    input_script: str
    dump_frames: List[Tuple[int, str]]
    extra_env: Dict[str, str] = field(default_factory=dict)
    capture_wav: bool = False
    timeout_s: int = 900
    state_script: str = ""
    vcomp_mode: str = ""


def build_heavy_shards() -> List[HeavyShardSpec]:
    # Post-load timing verified on DW8_Canonical (47 H*.bin HD FMVs; see phase_a_perf_baseline.json).
    skip_fmv_intro = "70:SPACE:8,160:SPACE:8,260:SPACE:8,340:SPACE:8"
    combat_script = (
        f"{skip_fmv_intro},500:RETURN:8,700:RETURN:8,800:RETURN:8,"
        "900:RETURN:8,1020:RETURN:8,1140:RETURN:8,1680:SPACE:10,"
        "1940:RETURN:10,2080:RETURN:10,2400:SPACE:10,2425:W:100,"
        "2440:J:10,2455:K:10,2470:L:12,2490:I:15,2510:O:15,2530:R:15"
    )
    return [
        HeavyShardSpec(
            shard_id="S1_FMV_BootSave",
            categories=["S1_Boot_FMV_Save"],
            max_frames=860,
            input_script="180:SPACE:8,280:SPACE:8,380:SPACE:8,480:SPACE:8,620:RETURN:8,740:RETURN:8",
            dump_frames=[(120, "fmv_decode"), (820, "boot_menu")],
            extra_env={"DW8_SKIP_MOVIES": "0", "DW8_VCOMP_THREADS": "4"},
            capture_wav=True,
            timeout_s=600,
            state_script=(
                "WHEN BOOT_FMV STABLE_FRAMES>=30 COOLDOWN>=90 MAX_FIRES 4 FRAME>=160 -> KEY:SPACE:8; "
                "WHEN MENU_2D STABLE_FRAMES>=8 COOLDOWN>=60 MAX_FIRES 2 -> KEY:RETURN:8"
            ),
        ),
        HeavyShardSpec(
            shard_id="S2_StoryFactions_Camp",
            categories=["S2_Story_Factions", "S8_Cutscene_LipSync"],
            max_frames=2600,
            input_script=(
                f"{skip_fmv_intro},500:RETURN:8,700:RETURN:8,800:RETURN:8,"
                "900:RETURN:8,1020:RETURN:8,1140:RETURN:8,1680:SPACE:10,"
                "1940:RETURN:10,2080:RETURN:10"
            ),
            dump_frames=[(660, "main_menu"), (1860, "officer_select"), (2520, "3d_cutscene")],
            extra_env={
                "DW8_SKIP_MOVIES": "1",
                "DW8_VCOMP_THREADS": "4",
                "DW8_NAV_GOAL": "story_battle",
                "DW8_NAV_TIMEOUT_FRAMES": "2550",
            },
            capture_wav=False,
            timeout_s=900,
            state_script=(
                "WHEN BOOT_FMV STABLE_FRAMES>=6 COOLDOWN>=60 MAX_FIRES 4 -> KEY:SPACE:8; "
                "WHEN WORLD_3D_ACTIVE STABLE_FRAMES>=5 COOLDOWN>=90 MAX_FIRES 1 -> KEY:W:30"
            ),
        ),
        HeavyShardSpec(
            shard_id="S3_XLCombat_VCOMP4",
            categories=["S3_XL_Combat_VCOMP", "S9_Rendering_Adreno"],
            max_frames=2700,
            input_script=combat_script,
            dump_frames=[(2390, "cutscene_pre"), (2520, "xl_combat_peak")],
            extra_env={
                "DW8_SKIP_MOVIES": "1",
                "DW8_VCOMP_THREADS": "4",
                "DW8_DT_NORMALIZE": "1",
                "DW8_KTGL_FORCE_OMP": "0",
            },
            capture_wav=True,
            timeout_s=1080,
            state_script=(
                "WHEN COMBAT_PEAK STABLE_FRAMES>=3 COOLDOWN>=60 MAX_FIRES 2 -> KEY:J:10; "
                "WHEN COMBAT_PEAK STABLE_FRAMES>=3 COOLDOWN>=90 MAX_FIRES 1 FRAME>=2420 -> KEY:W:60"
            ),
            vcomp_mode="RETAIL_ST_COLLISION",
        ),
        HeavyShardSpec(
            shard_id="S3b_XLCombat_ForceOMP1",
            categories=["S3_XL_Combat_VCOMP", "S9_Rendering_Adreno"],
            max_frames=2700,
            input_script=combat_script,
            dump_frames=[(2390, "cutscene_pre"), (2520, "xl_combat_peak_omp1")],
            extra_env={
                "DW8_SKIP_MOVIES": "1",
                "DW8_VCOMP_THREADS": "4",
                "DW8_DT_NORMALIZE": "1",
                "DW8_KTGL_FORCE_OMP": "1",
            },
            capture_wav=False,
            timeout_s=1080,
            state_script=(
                "WHEN COMBAT_PEAK STABLE_FRAMES>=3 COOLDOWN>=60 MAX_FIRES 2 -> KEY:J:10; "
                "WHEN COMBAT_PEAK STABLE_FRAMES>=3 COOLDOWN>=90 MAX_FIRES 1 FRAME>=2420 -> KEY:W:60"
            ),
            vcomp_mode="FORCE_OMP1_EXPERIMENT",
        ),
        HeavyShardSpec(
            shard_id="S4_FreeMode_WeatherStages",
            categories=["S4_FreeMode_Weather"],
            max_frames=2500,
            input_script=(
                f"{skip_fmv_intro},500:DOWN:8,560:RETURN:8,720:RETURN:8,"
                "860:DOWN:8,940:RETURN:8,1100:RETURN:8,1320:RETURN:8,"
                "1680:SPACE:10,1940:RETURN:10,2080:RETURN:10,2220:SPACE:10"
            ),
            dump_frames=[(700, "freemode_menu"), (2420, "freemode_stage")],
            extra_env={
                "DW8_SKIP_MOVIES": "1",
                "DW8_VCOMP_THREADS": "4",
                "DW8_NAV_GOAL": "free_battle",
                "DW8_NAV_STAGE_ID": "9",
                "DW8_NAV_OFFICER_ID": "10",
                "DW8_NAV_WEAPON_0": "10",
                "DW8_NAV_WEAPON_1": "4",
                "DW8_NAV_TIMEOUT_FRAMES": "2450",
            },
            capture_wav=False,
            timeout_s=900,
            state_script=(
                "WHEN BOOT_FMV STABLE_FRAMES>=6 COOLDOWN>=60 MAX_FIRES 4 -> KEY:SPACE:8; "
                "WHEN WORLD_3D_ACTIVE STABLE_FRAMES>=5 COOLDOWN>=90 MAX_FIRES 1 -> KEY:J:10"
            ),
        ),
        HeavyShardSpec(
            shard_id="S5_Ambition_S7_Tempering",
            categories=["S5_Ambition_Hub", "S7_Tempering_Weapons"],
            max_frames=2350,
            input_script=(
                f"{skip_fmv_intro},500:DOWN:8,550:DOWN:8,620:RETURN:8,"
                "780:RETURN:8,920:RETURN:8,1080:RETURN:8,1280:RIGHT:8,"
                "1380:RETURN:8,1620:RETURN:10,1880:RETURN:10,2120:SPACE:10"
            ),
            dump_frames=[(760, "ambition_menu"), (2300, "ambition_hub")],
            extra_env={"DW8_SKIP_MOVIES": "1", "DW8_VCOMP_THREADS": "4"},
            capture_wav=False,
            timeout_s=900,
            state_script=(
                "WHEN BOOT_FMV STABLE_FRAMES>=6 COOLDOWN>=60 MAX_FIRES 4 -> KEY:SPACE:8; "
                "WHEN WORLD_3D_ACTIVE STABLE_FRAMES>=6 COOLDOWN>=90 MAX_FIRES 1 -> KEY:SPACE:10"
            ),
        ),
        HeavyShardSpec(
            shard_id="S6_Challenge5_S10_DLC_Gallery",
            categories=["S6_Challenge_5", "S10_DLC_Gallery"],
            max_frames=1650,
            input_script=(
                f"{skip_fmv_intro},500:DOWN:8,550:DOWN:8,600:DOWN:8,660:RETURN:8,"
                "820:RETURN:8,980:ESCAPE:8,1080:DOWN:8,1140:RETURN:8,1320:RETURN:8"
            ),
            dump_frames=[(760, "challenge_menu"), (1560, "dlc_gallery")],
            extra_env={
                "DW8_SKIP_MOVIES": "1",
                "DW8_VCOMP_THREADS": "4",
                "DW8_NAV_GOAL": "s6_tour",
                "DW8_NAV_TIMEOUT_FRAMES": "1600",
            },
            capture_wav=False,
            timeout_s=900,
            state_script=(
                "WHEN BOOT_FMV STABLE_FRAMES>=6 COOLDOWN>=60 MAX_FIRES 4 -> KEY:SPACE:8; "
                "WHEN MENU_2D STABLE_FRAMES>=12 COOLDOWN>=120 MAX_FIRES 1 FRAME>=1400 -> NOOP"
            ),
        ),
    ]


# ---------------------------------------------------------------------------
# Helpers: Game dir, Lavapipe ICD, MemAvailable, Xvfb, PPM->PNG
# ---------------------------------------------------------------------------

def resolve_game_dir(explicit: str = "") -> str:
    candidates = [
        explicit,
        os.environ.get("DW8_GAME_DIR", ""),
        os.path.expanduser("~/workspace/DW8_Canonical"),
        "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_Canonical",
        "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_RP6_Test/DW8",
        "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8",
    ]
    for c in candidates:
        if c and os.path.isdir(c) and os.path.isfile(os.path.join(c, "Launch.exe")):
            return c
    return explicit or os.path.expanduser("~/workspace/DW8_Canonical")


def find_lvp_icd() -> str:
    for p in (
        "/usr/share/vulkan/icd.d/lvp_icd.x86_64.json",
        "/usr/share/vulkan/icd.d/lvp_icd.json",
    ):
        if os.path.isfile(p):
            return p
    return "/usr/share/vulkan/icd.d/lvp_icd.x86_64.json"


def find_gpu_or_lvp_icd(force_lavapipe: bool = False) -> Tuple[str, bool, str]:
    """Return (icd_json, is_hw_gpu, extra_ld_library_path)."""
    if not force_lavapipe:
        env_icd = os.environ.get("DW8_HW_VK_ICD", "")
        if env_icd and os.path.isfile(env_icd):
            env_lib = os.environ.get("DW8_HW_VK_LIB", f"{DZN_DEFAULT_LIB}:/usr/lib/wsl/lib")
            return env_icd, True, env_lib
        if os.path.isfile(DZN_DEFAULT_ICD) and os.path.isfile(os.path.join(DZN_DEFAULT_LIB, "libvulkan_dzn.so")):
            return DZN_DEFAULT_ICD, True, f"{DZN_DEFAULT_LIB}:/usr/lib/wsl/lib"
    return find_lvp_icd(), False, ""


def seed_save_dir(game_dir: str, writable_dir: str) -> None:
    """Copy existing <game_dir>/dw8_save into <writable_dir>/dw8_save when non-empty."""
    src_save = os.path.join(game_dir, "dw8_save")
    dst_save = os.path.join(writable_dir, "dw8_save")
    if not os.path.isdir(src_save):
        return
    has_files = any(bool(files) for _r, _d, files in os.walk(src_save))
    if not has_files:
        return
    os.makedirs(dst_save, exist_ok=True)
    shutil.copytree(src_save, dst_save, dirs_exist_ok=True)


def read_mem_available_kb() -> int:
    try:
        with open("/proc/meminfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("MemAvailable:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return 0


def wait_for_mem_available(min_kb: int = MEM_AVAIL_GUARD_KB, max_wait_s: int = 180) -> bool:
    deadline = time.monotonic() + max_wait_s
    while True:
        avail = read_mem_available_kb()
        if avail >= min_kb or avail == 0:
            return True
        if time.monotonic() >= deadline:
            return False
        time.sleep(2.0)


class SharedXvfb:
    """Manage a single shared Xvfb :99 (3040x1904x24) with clean PID teardown."""

    def __init__(self, display: str = DEFAULT_DISPLAY, screen: str = "3040x1904x24"):
        self.display = display
        self.screen = screen
        self.proc: Optional[subprocess.Popen] = None
        self.owned = False

    def _socket_path(self) -> str:
        num = self.display.lstrip(":").split(".")[0]
        return f"/tmp/.X11-unix/X{num}"

    def _socket_ready(self) -> bool:
        sock = self._socket_path()
        if os.path.exists(sock):
            return True
        # Under WSLg /tmp/.X11-unix is read-only, so Xvfb listens on abstract socket @/tmp/.X11-unix/X<num>
        try:
            with open("/proc/net/unix", "r", encoding="utf-8", errors="ignore") as f:
                data = f.read()
            if f"@{sock}" in data:
                return True
        except OSError:
            pass
        return False

    def start(self) -> None:
        if os.path.exists("/tmp/.X11-unix/X0") and self.display == ":0":
            print("[matrix] Using WSLg GPU-accelerated Xwayland display :0 (/tmp/.X11-unix/X0)")
            return
        sock = self._socket_path()
        if self._socket_ready():
            # Reuse existing active display cleanly
            print(f"[matrix] Reusing existing X11 display {self.display} ({sock})")
            return
        # Fall back to local TCP Xvfb when WSLg :0 is absent (avoids ro /tmp/.X11-unix socket issue)
        disp_num = self.display.split(":")[-1].split(".")[0]
        xvfb_disp = f":{disp_num}"
        cmd = [
            "Xvfb", xvfb_disp,
            "-screen", "0", self.screen,
            "-ac", "-listen", "tcp", "-noreset",
        ]
        print(f"[matrix] Starting shared Xvfb: {' '.join(cmd)} (DISPLAY={self.display})")
        self.proc = subprocess.Popen(
            cmd,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
        self.owned = True
        for _ in range(50):
            if self._socket_ready():
                return
            if self.proc.poll() is not None:
                raise RuntimeError(f"Xvfb exited early with code {self.proc.returncode}")
            time.sleep(0.1)
        # Allow TCP fallback even if unix socket couldn't bind
        if self.proc.poll() is None:
            print(f"[matrix] Xvfb PID={self.proc.pid} running (TCP listener ready)")
            return
        raise RuntimeError(f"Timed out waiting for Xvfb socket {sock} (or abstract @{sock})")

    def stop(self) -> None:
        if self.owned and self.proc is not None and self.proc.poll() is None:
            print(f"[matrix] Stopping shared Xvfb PID={self.proc.pid}")
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        self.proc = None
        self.owned = False


def ppm_to_png(src_ppm: str, dst_png: str) -> Optional[dict]:
    """Convert binary P6 PPM to fast filter-0 RGB PNG (pure stdlib, no PIL)."""
    if not os.path.isfile(src_ppm):
        return None
    with open(src_ppm, "rb") as f:
        magic = f.readline().strip()
        if magic != b"P6":
            raise ValueError(f"Unexpected PPM magic {magic!r} in {src_ppm}")
        line = f.readline()
        while line.startswith(b"#"):
            line = f.readline()
        w, h = map(int, line.split())
        int(f.readline().strip())
        data = f.read(w * h * 3)

    stride = w * 3
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        raw.extend(data[y * stride:(y + 1) * stride])

    def chunk(tag: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 3)) + chunk(b"IEND", b"")
    os.makedirs(os.path.dirname(os.path.abspath(dst_png)), exist_ok=True)
    with open(dst_png, "wb") as f:
        f.write(png)
    return {"ppm": src_ppm, "png": dst_png, "width": w, "height": h, "bytes": len(png)}


# ---------------------------------------------------------------------------
# Heavy Shard & Fast-Track Runners
# ---------------------------------------------------------------------------

def run_heavy_shard(
    spec: HeavyShardSpec,
    wave: str,
    host_bin: str,
    game_dir: str,
    work_dir: str,
    vk_icd: str,
    is_hw_gpu: bool,
    extra_ld_path: str,
    display: str,
    prewarm_load_dir: str,
    save_prewarm: bool,
    mem_guard_kb: int,
    mem_lock: threading.Lock,
    worker_slot: int = 0,
    total_workers: int = 1,
) -> dict:
    shard_root = os.path.join(work_dir, wave, spec.shard_id)
    writable_dir = os.path.join(shard_root, "writable")
    prewarm_save_dir = os.path.join(shard_root, "prewarm")
    shots_dir = os.path.join(shard_root, "shots")
    log_path = os.path.join(shard_root, f"{spec.shard_id}.log")
    for d in (writable_dir, shots_dir):
        os.makedirs(d, exist_ok=True)
    # Clear stale prewarm artifacts before cold Wave 1 harvest so reused --work-dir never leaks legacy .dw8vk
    if wave == "wave1" and save_prewarm and os.path.isdir(prewarm_save_dir):
        shutil.rmtree(prewarm_save_dir, ignore_errors=True)
    os.makedirs(prewarm_save_dir, exist_ok=True)
    seed_save_dir(game_dir, writable_dir)

    # Serialize admission check slightly so concurrent workers don't stampede past guard
    with mem_lock:
        mem_ok = wait_for_mem_available(mem_guard_kb, max_wait_s=180)
        avail_kb = read_mem_available_kb()
        if not mem_ok:
            return {
                "id": spec.shard_id,
                "wave": wave,
                "status": "SKIP",
                "reason": f"MemAvailable {avail_kb} kB < guard {mem_guard_kb} kB after wait",
                "log_path": log_path,
                "pngs": [],
                "wavs": [],
            }
        # Stagger launches slightly so RSS ramps cleanly before next admission check
        time.sleep(1.0)

    env = os.environ.copy()
    if extra_ld_path:
        cur_ld = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = f"{extra_ld_path}:{cur_ld}" if cur_ld else extra_ld_path
    if os.path.isfile(SIM_KIT_PRELOAD_SO) and os.environ.get("Y700_PRELOAD_DISABLE", "0") != "1":
        cur_p = env.get("LD_PRELOAD", "")
        if SIM_KIT_PRELOAD_SO not in cur_p:
            env["LD_PRELOAD"] = f"{SIM_KIT_PRELOAD_SO}:{cur_p}" if cur_p else SIM_KIT_PRELOAD_SO
    allowlist_p = SIM_KIT_ALLOWLIST if os.path.isfile(SIM_KIT_ALLOWLIST) else os.path.join(SCRIPT_DIR, "y700_vk_allowlist.txt")
    env.update({
        "DISPLAY": display,
        "VK_ICD_FILENAMES": vk_icd,
        "VK_INSTANCE_LAYERS": "" if is_hw_gpu else "VK_LAYER_KHRONOS_validation",
        "MESA_VK_IGNORE_CONFORMANCE_WARNING": "1" if is_hw_gpu else "0",
        "LP_NUM_THREADS": os.environ.get("LP_NUM_THREADS", "2"),
        "Y700_SIM": "1",
        "Y700_SIM_TOPO": "oryon_2p6",
        "Y700_SIM_TIER": "throughput",
        "Y700_SIM_WORKER_SLOT": str(worker_slot),
        "Y700_SIM_TOTAL_WORKERS": str(total_workers),
        "DW8_HEADLESS_OFFSCREEN": "1",
        "Y700_SIM_FAULT_INJECT": "io_uring,addr_2gb",
        "Y700_SIM_ALLOWLIST": allowlist_p,
        "Y700_PERF_MODEL_JSON": SIM_KIT_PERF_MODEL if os.path.isfile(SIM_KIT_PERF_MODEL) else "",
        "DW8_Y700_SIM": "1",
        "DW8_Y700_SIM_TOPO": "oryon_2p6",
        "DW8_Y700_SIM_FAULT_INJECT": "io_uring,addr_2gb",
        "DW8_Y700_SIM_ALLOWLIST": allowlist_p,
        "DW8_VK_PREWARM_DIR": prewarm_load_dir,
        "DW8_VK_SAVE_PREWARM_DIR": prewarm_save_dir if save_prewarm else "",
        "DW8_WRITABLE_DIR": writable_dir,
        "DW8_DOCS_DIR": os.path.join(writable_dir, "dw8_save"),
        "DW8_CONFIG_INI": os.path.join(writable_dir, "dw8_config.ini"),
        "DW8_FORCE_WINDOWED": "1",
        "SDL_AUDIODRIVER": "dummy",
        "SDL_VIDEODRIVER": "x11",
    })
    env.update(spec.extra_env)
    if env.get("DW8_NAV_GOAL"):
        env.setdefault("DW8_NAV_STATUS_JSON", os.path.join(shard_root, "nav_status.json"))
        env.setdefault("DW8_GUEST_SYMBOLS", os.path.join(REPO_ROOT, "tests", "fixtures", "dw8_guest_symbols.json"))

    wav_path = ""
    if spec.capture_wav:
        wav_path = os.path.join(shots_dir, f"{spec.shard_id}.wav")
        env["DW8_AUDIO_DUMP_WAV"] = wav_path

    cmd = [
        host_bin,
        "--writable-dir", writable_dir,
        "--max-frames", str(spec.max_frames),
        "--input-script", spec.input_script,
    ]
    if spec.state_script:
        cmd.extend(["--state-script", spec.state_script])
        env["DW8_STATE_SCRIPT"] = spec.state_script
    ppm_paths: List[Tuple[str, str]] = []
    for frame_no, label in spec.dump_frames:
        ppm_p = os.path.join(shots_dir, f"{spec.shard_id}_{label}_3040x1904.ppm")
        png_p = os.path.join(shots_dir, f"{spec.shard_id}_{label}_3040x1904.png")
        cmd.extend(["--dump-frame", str(frame_no), ppm_p])
        ppm_paths.append((ppm_p, png_p))
    cmd.append(game_dir)

    t0 = time.monotonic()
    print(f"[matrix][{wave}] START {spec.shard_id} (MemAvail={avail_kb // 1024} MiB, frames={spec.max_frames})")
    timed_out = False
    rc = -1
    with open(log_path, "w", encoding="utf-8", errors="replace") as lf:
        lf.write(f"# CMD: {' '.join(cmd)}\n")
        lf.flush()
        try:
            proc = subprocess.run(cmd, env=env, stdout=lf, stderr=subprocess.STDOUT, timeout=spec.timeout_s)
            rc = proc.returncode
        except subprocess.TimeoutExpired:
            timed_out = True
            rc = 124
            lf.write(f"\n[matrix][TIMEOUT] Exceeded {spec.timeout_s}s\n")

    elapsed_s = time.monotonic() - t0

    converted_pngs: List[str] = []
    for ppm_p, png_p in ppm_paths:
        if os.path.isfile(ppm_p):
            try:
                ppm_to_png(ppm_p, png_p)
                converted_pngs.append(png_p)
            except Exception as exc:
                print(f"[matrix][WARN] PNG convert failed for {ppm_p}: {exc}")

    parsed = audit_sim_quality.parse_sim_log(log_path) if os.path.isfile(log_path) else {}
    status = "PASS"
    reason = ""
    if timed_out:
        status = "FAIL"
        reason = f"timeout after {spec.timeout_s}s"
    elif rc != 0:
        status = "FAIL"
        reason = f"exit code {rc}"
    elif parsed.get("premature_exit"):
        status = "FAIL"
        reason = "premature ExitProcess before --max-frames"
    elif not parsed.get("vk_frames"):
        status = "FAIL"
        reason = "missing [vk_adreno] telemetry"
    elif parsed.get("max_vuid", 0) != 0:
        status = "FAIL"
        reason = f"vuid={parsed['max_vuid']}"
    elif parsed.get("max_sim_viol", 0) != 0:
        status = "FAIL"
        reason = f"sim_viol={parsed['max_sim_viol']}"
    elif wave == "wave2" and parsed.get("max_pso_misses", 0) != 0:
        status = "FAIL"
        reason = f"warm pso_misses={parsed['max_pso_misses']}"
    elif not parsed.get("d3d9_stats_seen"):
        status = "FAIL"
        reason = "missing [d3d9] Stats: line"
    elif spec.shard_id == "S3b_XLCombat_ForceOMP1":
        vc = parsed.get("vcomp_stats") or {}
        if int(vc.get("vcomp_fork", 0)) <= 0 or int(vc.get("mt", 0)) <= 0 or int(vc.get("unique_tasks", 0)) < 1:
            status = "FAIL"
            reason = (
                f"S3b OpenMP inactive (_vcomp_fork={vc.get('vcomp_fork', 0)} "
                f"mt={vc.get('mt', 0)} unique_tasks={vc.get('unique_tasks', 0)})"
            )

    if status == "PASS":
        skey = audit_sim_quality._match_shard_key(spec.shard_id)
        if skey is not None:
            min_draws, _target_draws = audit_sim_quality.SHARD_MIN_PEAK_DRAWS[skey]
            pk = int(parsed.get("peak_draws", 0))
            if pk < min_draws:
                status = "FAIL"
                reason = f"peak_draws={pk} < min_peak_draws={min_draws}"

    wavs = [wav_path] if wav_path and os.path.isfile(wav_path) else []
    print(f"[matrix][{wave}] END   {spec.shard_id}: {status} ({elapsed_s:.1f}s) "
          f"misses={parsed.get('max_pso_misses', '?')} vuid={parsed.get('max_vuid', '?')} {reason}")
    out_obj = {
        "id": spec.shard_id,
        "wave": wave,
        "categories": spec.categories,
        "status": status,
        "reason": reason,
        "rc": rc,
        "elapsed_s": round(elapsed_s, 2),
        "log_path": log_path,
        "prewarm_dir": prewarm_save_dir,
        "pngs": converted_pngs,
        "wavs": wavs,
        "parsed": parsed,
    }
    if spec.vcomp_mode:
        out_obj["vcomp_mode"] = spec.vcomp_mode
    return out_obj


def _run_subprocess_task(task_id: str, cmd: List[str], env: dict, log_path: str, timeout_s: int = 300) -> dict:
    os.makedirs(os.path.dirname(os.path.abspath(log_path)), exist_ok=True)
    t0 = time.monotonic()
    try:
        with open(log_path, "w", encoding="utf-8", errors="replace") as lf:
            lf.write(f"# CMD: {' '.join(cmd)}\n")
            lf.flush()
            proc = subprocess.run(cmd, env=env, stdout=lf, stderr=subprocess.STDOUT, timeout=timeout_s)
        rc = proc.returncode
        status = "PASS" if rc == 0 else "FAIL"
        reason = "" if rc == 0 else f"exit code {rc}"
    except subprocess.TimeoutExpired:
        rc = 124
        status = "FAIL"
        reason = f"timeout after {timeout_s}s"
    except FileNotFoundError as exc:
        rc = -1
        status = "SKIP"
        reason = f"missing executable: {exc}"
    return {
        "id": task_id,
        "wave": "fast",
        "status": status,
        "reason": reason,
        "rc": rc,
        "elapsed_s": round(time.monotonic() - t0, 2),
        "log_path": log_path,
    }


S9_VVL_OUT_W = 960
S9_VVL_OUT_H = 600
S9_VVL_MAX_ELAPSED_S = 180.0
S9_VVL_MIN_PEAK_DRAWS = 1000
S9_VVL_MIN_UNIQUE_VS = 25
S9_VVL_MIN_UNIQUE_PS = 35


def run_s9_lavapipe_vvl_strict_audit(
    vvl_dir: str,
    game_dir: str,
    host_bin: str,
    lvp_icd: str,
    display: str,
    report_id: str = VVL_MATRIX_SCENARIO_ID,
) -> dict:
    """Run M3.9 upgraded 960x600 3D Lavapipe + Khronos VVL fast-replay (<180s).

    Exercises:
      - 100% unlocked save.dat staged into isolated writable dir
      - Real FFmpeg HD FMV decode & upload (DW8_SKIP_MOVIES=0) + closed-loop skip
      - Main Menu + Free Mode Preparation UI + direct prep-slot injection (Stage 12 Tong Gate)
      - 3D opening cutscene + 1000+ draw 3D heavy combat (Combat Bot + cheats)
      - Dynamic Resolution Scaling sweep (DRS 0 -> 1 -> 2 -> 3 -> 4 -> 0, covering 0->2->0)
      - 2P horizontal split-screen VkClearRect[2] vkCmdClearAttachments validation
      - Strict audit_sim_quality.py --expect-width 960 --expect-height 600 check
    """
    if not os.path.isfile(host_bin) or not os.access(host_bin, os.X_OK):
        return {
            "id": report_id,
            "matrix_id": VVL_MATRIX_SCENARIO_ID,
            "sim_kit_profile_id": VVL_SIM_KIT_PROFILE_ID,
            "wave": "fast",
            "tier": "vvl",
            "status": "SKIP",
            "rc": -1,
            "reason": "dw8_host_y700 not built",
            "elapsed_s": 0.0,
        }

    os.makedirs(vvl_dir, exist_ok=True)
    vvl_wdir = os.path.join(vvl_dir, "vvl_audit_writable")
    vvl_spv_prewarm = os.path.join(vvl_dir, "vvl_spv_prewarm")
    shutil.rmtree(vvl_wdir, ignore_errors=True)
    shutil.rmtree(vvl_spv_prewarm, ignore_errors=True)
    os.makedirs(vvl_wdir, exist_ok=True)
    os.makedirs(vvl_spv_prewarm, exist_ok=True)

    # Stage read-only shaders_v1.dw8spv into isolated VVL dir (never mutates build/android_arm64/prewarm
    # and skips unnecessary 400+ unused PSO prewarm on CPU software Lavapipe).
    repo_spv = os.path.join(REPO_ROOT, "build", "android_arm64", "prewarm", "shaders_v1.dw8spv")
    if os.path.isfile(repo_spv):
        shutil.copy2(repo_spv, os.path.join(vvl_spv_prewarm, "shaders_v1.dw8spv"))

    vvl_log = os.path.join(vvl_dir, "S9_LavapipeVVL_StrictAudit.log")
    vvl_ppm = os.path.join(vvl_dir, "vvl_3d_combat_960x600.ppm")
    vvl_png = os.path.join(vvl_dir, "vvl_3d_combat_960x600.png")
    vvl_nav_json = os.path.join(vvl_dir, "S9_nav_status.json")
    vvl_audit_json = os.path.join(vvl_dir, "S9_vvl_audit_960x600.json")
    vvl_audit_md = os.path.join(vvl_dir, "S9_vvl_audit_960x600.md")
    for stale_f in (vvl_ppm, vvl_png, vvl_nav_json, vvl_audit_json, vvl_audit_md):
        if os.path.isfile(stale_f):
            try:
                os.remove(stale_f)
            except OSError:
                pass

    save_fixture = os.path.join(REPO_ROOT, "tests", "fixtures", "unlocked_100pct_save.dat")
    guest_symbols = os.path.join(REPO_ROOT, "tests", "fixtures", "dw8_guest_symbols.json")

    vvl_env = os.environ.copy()
    if os.path.isfile(SIM_KIT_PRELOAD_SO) and os.environ.get("Y700_PRELOAD_DISABLE", "0") != "1":
        cur_p = vvl_env.get("LD_PRELOAD", "")
        if SIM_KIT_PRELOAD_SO not in cur_p:
            vvl_env["LD_PRELOAD"] = f"{SIM_KIT_PRELOAD_SO}:{cur_p}" if cur_p else SIM_KIT_PRELOAD_SO
    allowlist_p = SIM_KIT_ALLOWLIST if os.path.isfile(SIM_KIT_ALLOWLIST) else os.path.join(SCRIPT_DIR, "y700_vk_allowlist.txt")
    vvl_env.update({
        "DISPLAY": display,
        "VK_ICD_FILENAMES": lvp_icd,
        "VK_INSTANCE_LAYERS": "VK_LAYER_KHRONOS_validation",
        "VK_ADD_LAYER_PATH": os.path.expanduser("~/.local/y700_sim_vvl") if os.path.isdir(os.path.expanduser("~/.local/y700_sim_vvl")) else "",
        "LP_NUM_THREADS": "8",
        "Y700_SIM": "1",
        "Y700_SIM_TOPO": "oryon_2p6",
        "Y700_SIM_FAULT_INJECT": "io_uring,addr_2gb",
        "Y700_SIM_ALLOWLIST": allowlist_p,
        "Y700_PERF_MODEL_JSON": SIM_KIT_PERF_MODEL if os.path.isfile(SIM_KIT_PERF_MODEL) else "",
        "DW8_Y700_SIM": "1",
        "DW8_Y700_SIM_TOPO": "oryon_2p6",
        "DW8_Y700_SIM_FAULT_INJECT": "io_uring,addr_2gb",
        "DW8_Y700_SIM_ALLOWLIST": allowlist_p,
        "DW8_VK_VALIDATION": "1",
        "DW8_VK_OUT_W": str(S9_VVL_OUT_W),
        "DW8_VK_OUT_H": str(S9_VVL_OUT_H),
        "DW8_VK_VVL_SPLIT_CLEAR_RECTS": "1",
        "DW8_HEADLESS_OFFSCREEN": "1",
        "DW8_FORCE_WINDOWED": "1",
        "DW8_SKIP_MOVIES": "0",
        "DW8_VCOMP_THREADS": "4",
        "DW8_DT_NORMALIZE": "1",
        "DW8_DETERMINISTIC": "1",
        "DW8_RNG_SEED": "0xC0DEC0DE",
        "DW8_DRS_SWEEP": "1",
        "DW8_DRS_SWEEP_INTERVAL": "190",
        "DW8_VK_PREWARM_DIR": vvl_spv_prewarm,
        "DW8_VK_SAVE_PREWARM_DIR": "",
        "DW8_WRITABLE_DIR": vvl_wdir,
        "DW8_DOCS_DIR": os.path.join(vvl_wdir, "dw8_save"),
        "DW8_CONFIG_INI": os.path.join(vvl_wdir, "dw8_config.ini"),
        "SDL_AUDIODRIVER": "dummy",
        "SDL_VIDEODRIVER": "x11",
    })
    vvl_env.pop("DW8_DXVK_ORACLE_1200P", None)
    vvl_env.pop("DW8_VK_PERF_SAMPLING", None)

    cmd = [
        host_bin,
        "--deterministic",
        "--rng-seed", "0xC0DEC0DE",
    ]
    if os.path.isfile(save_fixture):
        cmd.extend(["--save-fixture", save_fixture])
    else:
        seed_save_dir(game_dir, vvl_wdir)
    cmd.extend([
        "--writable-dir", vvl_wdir,
        "--guest-symbols", guest_symbols,
        "--nav-goal", "free_battle",
        "--nav-stage", "12",
        "--nav-officer", "4",
        "--nav-weapons", "4,22",
        "--nav-timeout", "1060",
        "--nav-status-json", vvl_nav_json,
        "--bot-cheats", "invincible,inf_musou,inf_rage",
        "--input-script", "980:W:90,990:J:12,1010:I:15,1030:O:15,1050:L:15",
        "--drs-sweep",
        "--max-frames", "1120",
        "--dump-frame", "1080", vvl_ppm,
        game_dir,
    ])

    r = _run_subprocess_task(
        report_id,
        cmd,
        vvl_env,
        vvl_log,
        timeout_s=int(S9_VVL_MAX_ELAPSED_S),
    )
    r["matrix_id"] = VVL_MATRIX_SCENARIO_ID
    r["sim_kit_profile_id"] = VVL_SIM_KIT_PROFILE_ID
    r["tier"] = "vvl"
    r["resolution"] = f"{S9_VVL_OUT_W}x{S9_VVL_OUT_H}"
    r["audit_json_path"] = vvl_audit_json

    if os.path.isfile(vvl_ppm):
        try:
            ppm_to_png(vvl_ppm, vvl_png)
            r["png_path"] = vvl_png
        except Exception as exc:
            print(f"[matrix][WARN] PNG convert failed for {vvl_ppm}: {exc}")

    parsed = audit_sim_quality.parse_sim_log(vvl_log) if os.path.isfile(vvl_log) else {}
    r["parsed"] = parsed
    r["peak_draws"] = int(parsed.get("peak_draws", 0))
    r["unique_vs"] = int(parsed.get("unique_vs", 0))
    r["unique_ps"] = int(parsed.get("unique_ps", 0))
    r["max_frames"] = int(parsed.get("frames", 0))
    r["vuid"] = int(parsed.get("max_vuid", 0))
    r["sim_viol"] = int(parsed.get("max_sim_viol", 0))
    r["drs_levels_seen"] = list(parsed.get("drs_levels_seen", []))
    r["multi_rect_2p_clears"] = int(parsed.get("multi_rect_2p_clears", 0))

    # Run official audit_sim_quality.py --vvl-audit --expect-width 960 --expect-height 600
    audit_args = [
        "--vvl-audit",
        "--log", vvl_log,
        "--expect-width", str(S9_VVL_OUT_W),
        "--expect-height", str(S9_VVL_OUT_H),
        "--json-out", vvl_audit_json,
        "--md-out", vvl_audit_md,
    ]
    if os.path.isfile(vvl_png):
        audit_args.extend(["--png", vvl_png])
    audit_rc = audit_sim_quality.main(audit_args) if os.path.isfile(vvl_log) else 1
    r["audit_rc"] = audit_rc

    fail_reasons: List[str] = []
    if r["status"] != "PASS":
        fail_reasons.append(r.get("reason") or f"rc={r.get('rc')}")
    if os.path.isfile(vvl_nav_json):
        try:
            with open(vvl_nav_json, "r", encoding="utf-8") as nf:
                nav_doc = json.load(nf)
            nav_verdict = str(nav_doc.get("verdict", ""))
            r["nav_verdict"] = nav_verdict
            if nav_verdict != "PASS":
                fail_reasons.append(f"nav_bot verdict={nav_verdict!r} != 'PASS'")
        except Exception as exc:
            fail_reasons.append(f"corrupt S9_nav_status.json: {exc}")
    else:
        fail_reasons.append("missing S9_nav_status.json")
    if float(r.get("elapsed_s", 999.0)) >= S9_VVL_MAX_ELAPSED_S:
        fail_reasons.append(f"elapsed_s={r.get('elapsed_s')} >= {S9_VVL_MAX_ELAPSED_S}s budget")
    if not parsed.get("vk_frames"):
        fail_reasons.append("missing [vk_adreno] telemetry")
    if parsed.get("premature_exit"):
        fail_reasons.append("premature_exit=True")
    if int(parsed.get("max_vuid", 0)) != 0:
        fail_reasons.append(f"vuid={parsed.get('max_vuid')}")
    if int(parsed.get("max_sim_viol", 0)) != 0:
        fail_reasons.append(f"sim_viol={parsed.get('max_sim_viol')}")
    if int(parsed.get("peak_draws", 0)) < S9_VVL_MIN_PEAK_DRAWS:
        fail_reasons.append(f"peak_draws={parsed.get('peak_draws', 0)} < {S9_VVL_MIN_PEAK_DRAWS}")
    if int(parsed.get("unique_vs", 0)) < S9_VVL_MIN_UNIQUE_VS:
        fail_reasons.append(f"unique_vs={parsed.get('unique_vs', 0)} < {S9_VVL_MIN_UNIQUE_VS}")
    if int(parsed.get("unique_ps", 0)) < S9_VVL_MIN_UNIQUE_PS:
        fail_reasons.append(f"unique_ps={parsed.get('unique_ps', 0)} < {S9_VVL_MIN_UNIQUE_PS}")
    drs_seen = parsed.get("drs_levels_seen") or []
    if 2 not in drs_seen or not drs_seen or drs_seen[-1] != 0:
        fail_reasons.append(f"DRS 0->2->0 transition incomplete (seen={drs_seen})")
    if int(parsed.get("multi_rect_2p_clears", 0)) <= 0:
        fail_reasons.append("multi_rect_2p_clears == 0 (2P VkClearRect[] not exercised)")
    if not os.path.isfile(vvl_png):
        fail_reasons.append("missing 960x600 VVL 3D PNG screenshot")
    if audit_rc != 0:
        fail_reasons.append(f"audit_sim_quality.py --expect-width 960 --expect-height 600 failed (rc={audit_rc})")

    if fail_reasons:
        r["status"] = "FAIL"
        if r.get("rc", 0) == 0:
            r["rc"] = 1
        r["reason"] = "; ".join(dict.fromkeys(fail_reasons))
    else:
        r["status"] = "PASS"
        r["reason"] = ""
    return r


def run_fast_track_workers(work_dir: str, game_dir: str, host_bin: str, lvp_icd: str, display: str) -> List[dict]:
    fast_dir = os.path.join(work_dir, "fast")
    os.makedirs(fast_dir, exist_ok=True)
    results: List[dict] = []

    def task_difftest() -> dict:
        py = "/opt/dw8-venv/bin/python"
        script = os.path.join(REPO_ROOT, "tools", "lift", "difftest.py")
        if not os.path.isfile(py) or not os.path.isfile(script):
            return {"id": "S0_Arm64QemuDifftest200", "wave": "fast", "status": "SKIP",
                    "reason": "missing /opt/dw8-venv/bin/python or difftest.py", "elapsed_s": 0.0}
        env = os.environ.copy()
        env["PYTHONPATH"] = "/home/xx/.local/dw8-pylibs"
        return _run_subprocess_task(
            "S0_Arm64QemuDifftest200",
            [py, script, "--count", "200", "--seed", "1337", "--compare-orig",
             "--pe", os.path.join(game_dir, "Launch.exe")],
            env, os.path.join(fast_dir, "S0_Arm64QemuDifftest200.log"), timeout_s=600,
        )

    def task_vfs_atomic() -> dict:
        log_path = os.path.join(fast_dir, "S1_ArchiveVFS_AtomicCrash.log")
        vfs_dir = os.path.join(fast_dir, "vfs_atomic")
        os.makedirs(vfs_dir, exist_ok=True)
        t0 = time.monotonic()
        # 1. Self-verify atomic .tmp -> .bak -> rename save pattern
        target = os.path.join(vfs_dir, "SAVEDATA.DAT")
        bak = f"{target}.bak"
        tmp = f"{target}.tmp"
        v1 = b"DW8_SAVE_V1_" + os.urandom(256)
        v2 = b"DW8_SAVE_V2_" + os.urandom(256)
        with open(tmp, "wb") as f:
            f.write(v1)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, target)
        shutil.copy2(target, bak)
        # Simulated torn write left in .tmp must not corrupt live save
        with open(tmp, "wb") as f:
            f.write(v2[:64])
        with open(target, "rb") as f:
            assert f.read() == v1, "Live save corrupted by incomplete .tmp!"
        # Complete second atomic commit
        with open(tmp, "wb") as f:
            f.write(v2)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, target)
        with open(target, "rb") as f:
            assert f.read() == v2, "Atomic commit v2 failed!"

        smoke_bin = os.path.join(REPO_ROOT, "build", "host_pc", "smoke_test")
        exe_path = os.path.join(game_dir, "Launch.exe")
        if os.path.isfile(smoke_bin) and os.access(smoke_bin, os.X_OK) and os.path.isfile(exe_path):
            r = _run_subprocess_task(
                "S1_ArchiveVFS_AtomicCrash",
                [smoke_bin, exe_path],
                os.environ.copy(), log_path, timeout_s=180,
            )
            r["elapsed_s"] = round(time.monotonic() - t0, 2)
            return r
        with open(log_path, "w", encoding="utf-8") as lf:
            lf.write("[PASS] Atomic .tmp/.bak/rename crash-recovery probe passed (smoke_test skipped)\n")
        return {
            "id": "S1_ArchiveVFS_AtomicCrash", "wave": "fast", "status": "PASS",
            "reason": "atomic probe passed (smoke_test missing)",
            "elapsed_s": round(time.monotonic() - t0, 2), "log_path": log_path,
        }

    def task_cpu_only_bench() -> dict:
        if not os.path.isfile(host_bin) or not os.access(host_bin, os.X_OK):
            return {"id": "S3_PureCpu60FpsThroughput", "wave": "fast", "status": "SKIP",
                    "reason": "dw8_host_y700 not built", "elapsed_s": 0.0}
        wdir = os.path.join(fast_dir, "cpu_bench_writable")
        os.makedirs(wdir, exist_ok=True)
        env = os.environ.copy()
        env.update({
            "DISPLAY": display,
            "VK_ICD_FILENAMES": lvp_icd,
            "DW8_Y700_SIM": "1",
            "DW8_Y700_SIM_TOPO": "oryon_2p6",
            "DW8_VK_BENCH_CPU_ONLY": "1",
            "DW8_SKIP_MOVIES": "1",
            "DW8_VCOMP_THREADS": "4",
            "DW8_DT_NORMALIZE": "1",
            "DW8_WRITABLE_DIR": wdir,
            "DW8_FORCE_WINDOWED": "1",
            "SDL_AUDIODRIVER": "dummy",
            "SDL_VIDEODRIVER": "x11",
        })
        script = "70:SPACE:8,160:SPACE:8,260:SPACE:8,340:SPACE:8,500:RETURN:8,700:RETURN:8"
        return _run_subprocess_task(
            "S3_PureCpu60FpsThroughput",
            [host_bin, "--writable-dir", wdir, "--max-frames", "900", "--input-script", script, game_dir],
            env, os.path.join(fast_dir, "S3_PureCpu60FpsThroughput.log"), timeout_s=300,
        )

    def task_y700_twin_contract() -> dict:
        twin_bin = os.path.join(REPO_ROOT, "build", "host_pc", "y700_twin_selftest")
        acc_bin = os.path.join(REPO_ROOT, "build", "acceptance", "test_y700_contracts")
        if not os.path.isfile(twin_bin) or not os.access(twin_bin, os.X_OK):
            return {"id": "S12_Y700TwinContract", "wave": "fast", "status": "SKIP",
                    "reason": "y700_twin_selftest not built", "elapsed_s": 0.0}
        env = os.environ.copy()
        env.update({
            "VK_ICD_FILENAMES": lvp_icd,
            "VK_INSTANCE_LAYERS": "VK_LAYER_KHRONOS_validation",
            "VK_ADD_LAYER_PATH": os.path.expanduser("~/.local/y700_sim_vvl") if os.path.isdir(os.path.expanduser("~/.local/y700_sim_vvl")) else "",
            "DW8_Y700_SIM": "1",
            "DW8_Y700_SIM_TOPO": "oryon_2p6",
            "DW8_Y700_SIM_FAULT_INJECT": "io_uring,addr_2gb",
            "DW8_Y700_SIM_ALLOWLIST": os.path.join(SCRIPT_DIR, "y700_vk_allowlist.txt"),
            "DW8_Y700_SIM_DUMP_FRAME": os.path.join(fast_dir, "twin_3040x1904.ppm"),
        })
        r1 = _run_subprocess_task(
            "S12_Y700TwinContract",
            [twin_bin],
            env, os.path.join(fast_dir, "S12_Y700TwinContract.log"), timeout_s=180,
        )
        if r1["status"] == "PASS" and os.path.isfile(acc_bin) and os.access(acc_bin, os.X_OK):
            r2 = _run_subprocess_task(
                "S12_Y700Contracts_Gate1",
                [acc_bin, "--gate1"],
                env, os.path.join(fast_dir, "S12_Y700Contracts_Gate1.log"), timeout_s=120,
            )
            r1["sub_check"] = r2
            if r2["status"] != "PASS":
                r1["status"] = "FAIL"
                r1["reason"] = f"test_y700_contracts failed: {r2['reason']}"
        return r1

    def task_audio_input_selftest() -> dict:
        bin_p = os.path.join(REPO_ROOT, "build", "host_pc", "faudio_sdl_selftest")
        if not os.path.isfile(bin_p) or not os.access(bin_p, os.X_OK):
            return {"id": "S11_TouchGamepad_AudioLimiter", "wave": "fast", "status": "SKIP",
                    "reason": "faudio_sdl_selftest not built", "elapsed_s": 0.0}
        env = os.environ.copy()
        env.update({"SDL_AUDIODRIVER": "dummy", "SDL_VIDEODRIVER": "dummy"})
        return _run_subprocess_task(
            "S11_TouchGamepad_AudioLimiter",
            [bin_p],
            env, os.path.join(fast_dir, "S11_TouchGamepad_AudioLimiter.log"), timeout_s=120,
        )

    def task_lavapipe_vvl_audit() -> dict:
        return run_s9_lavapipe_vvl_strict_audit(
            vvl_dir=fast_dir,
            game_dir=game_dir,
            host_bin=host_bin,
            lvp_icd=lvp_icd,
            display=display,
            report_id=VVL_MATRIX_SCENARIO_ID,
        )

    # Run lightweight/fast tests concurrently; run heavy CPU Lavapipe+VVL standalone so it never starves
    tasks = [
        task_difftest,
        task_vfs_atomic,
        task_cpu_only_bench,
        task_y700_twin_contract,
        task_audio_input_selftest,
    ]
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(tasks)) as pool:
        futs = [pool.submit(fn) for fn in tasks]
        for fut in concurrent.futures.as_completed(futs):
            res = fut.result()
            results.append(res)
            print(f"[matrix][fast] {res['id']}: {res['status']} ({res.get('elapsed_s', 0):.1f}s) {res.get('reason', '')}")
    return sorted(results, key=lambda r: r["id"])


# ---------------------------------------------------------------------------
# Report Generation
# ---------------------------------------------------------------------------

def write_matrix_reports(work_dir: str, summary: dict) -> None:
    json_path = os.path.join(work_dir, "matrix_summary.json")
    md_path = os.path.join(work_dir, "matrix_report.md")
    verdict = summary.get("verdict") or {
        "overall_pass": bool(summary.get("overall_pass", False)),
        "blocking_reasons": [],
        "nav_warnings": [],
        "power_warnings": [],
    }
    verdict.setdefault("power_warnings", [])
    verdict_str = "PASS" if verdict["overall_pass"] else "FAIL"
    summary["schema_version"] = "dw8-y700-matrix/v2"
    summary["verdict"] = verdict
    summary["overall_pass"] = verdict["overall_pass"]
    with open(json_path, "w", encoding="utf-8") as f:
        json.dump(summary, f, indent=2)

    lines = [
        "# DW8 Y700 Gen 5 Parallel Simulation Matrix Report",
        "",
        f"- **Schema Version**: `{summary['schema_version']}`",
        f"- **Authoritative Verdict**: `{verdict_str}`",
        f"- **Overall Status**: `{verdict_str}`",
        f"- **Game Dir**: `{summary['game_dir']}`",
        f"- **Work Dir**: `{summary['work_dir']}`",
        f"- **Workers**: `{summary['workers']}` (`LP_NUM_THREADS={summary['lp_num_threads']}`)",
        f"- **Coverage**: `{len(SCENARIO_CATALOG)}` categories / `{sum(len(v) for v in SCENARIO_CATALOG.values())}` sub-scenarios",
        f"- **Total Wall Time**: `{summary['total_elapsed_s']:.1f}s`",
    ]
    if verdict["blocking_reasons"]:
        lines.append("- **Blocking Reasons**: " + "; ".join(f"`{r}`" for r in verdict["blocking_reasons"]))
    if verdict["power_warnings"]:
        lines.append("- **Power Warnings (Phase A native 3040x1904 advisory)**: " + "; ".join(f"`{w}`" for w in verdict["power_warnings"]))
    if verdict["nav_warnings"]:
        lines.append("- **Navigation Warnings (non-blocking in Phase A)**: " + "; ".join(f"`{w}`" for w in verdict["nav_warnings"]))
    lines += [
        "",
        "## Fast-Track Workers",
        "",
        "| Worker | Status | Time | Reason |",
        "|---|---|---|---|",
    ]
    for r in summary["fast_track"]:
        lines.append(f"| `{r['id']}` | **{r['status']}** | `{r.get('elapsed_s', 0):.1f}s` | {r.get('reason', '')} |")

    for wave_key, title in (("wave1", "Wave 1 — Parallel Cold Harvest"), ("wave2", "Wave 2 — Parallel Warm Zero-Miss Verification")):
        wres = summary.get(wave_key, [])
        if not wres:
            continue
        lines += [
            "",
            f"## {title}",
            "",
            "| Shard | Status | Time | Peak Draws | PSO Misses | VUID | Sim Viol | Reason |",
            "|---|---|---|---|---|---|---|---|",
        ]
        for r in wres:
            p = r.get("parsed", {})
            lines.append(
                f"| `{r['id']}` | **{r['status']}** | `{r.get('elapsed_s', 0):.1f}s` | "
                f"`{p.get('peak_draws', '-')}` | `{p.get('max_pso_misses', '-')}` | "
                f"`{p.get('max_vuid', '-')}` | `{p.get('max_sim_viol', '-')}` | {r.get('reason', '')} |"
            )

    mc = summary.get("merged_cache")
    if mc:
        lines += [
            "",
            "## Merged Prewarm Cache",
            "",
            f"- Unique SPIR-V modules: `{mc['unique_spv']}` (dedup dropped `{mc['spv_duplicates_dropped']}`)",
            f"- Corrupt entries: `{mc['corrupt_entries']}`",
            f"- Output dir: `{mc['out_dir']}`",
        ]

    aud = summary.get("audit")
    if aud:
        lines += ["", audit_sim_quality.format_markdown_report(aud)]

    lines += [
        "",
        "---",
        f"- **Footer Authoritative Verdict**: `{verdict_str}`",
        f"- **Blocking Reasons ({len(verdict['blocking_reasons'])})**: " + ("; ".join(verdict["blocking_reasons"]) if verdict["blocking_reasons"] else "none"),
        f"- **Power Warnings ({len(verdict['power_warnings'])})**: " + ("; ".join(verdict["power_warnings"]) if verdict["power_warnings"] else "none"),
        f"- **Navigation Warnings ({len(verdict['nav_warnings'])})**: " + ("; ".join(verdict["nav_warnings"]) if verdict["nav_warnings"] else "none"),
    ]

    with open(md_path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print(f"[matrix] Wrote {json_path} and {md_path}")


# ---------------------------------------------------------------------------
# Main Orchestration
# ---------------------------------------------------------------------------

def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Run parallel Y700 Gen 5 simulation matrix.")
    ap.add_argument("--game-dir", default="", help="Path to DW8 game directory")
    ap.add_argument("--work-dir", default=os.environ.get("DW8_PARALLEL_DIR", DEFAULT_WORK_DIR))
    ap.add_argument("--workers", type=int, default=int(os.environ.get("DW8_SIM_WORKERS", "6")))
    ap.add_argument("--display", default=os.environ.get("DW8_SIM_DISPLAY", DEFAULT_DISPLAY))
    ap.add_argument("--mem-guard-kb", type=int, default=MEM_AVAIL_GUARD_KB)
    ap.add_argument("--seed-prewarm", action="store_true",
                    help="Include build/android_arm64/prewarm in the merge input pool")
    ap.add_argument("--force-lavapipe", action="store_true",
                    help="Force CPU Lavapipe even if RTX 4090 DZN ICD is available")
    ap.add_argument("--vvl-only", action="store_true",
                    help="Run strictly the 960x600 3D Lavapipe+VVL fast-replay audit (<180s) and write sim_run_summary.json")
    ap.add_argument("--scenes", default="",
                    help="Optional comma-separated scene/profile IDs (maps S7_LavapipeVVL_StrictAudit <-> S9_LavapipeVVL_StrictAudit)")
    ap.add_argument("--skip-wave2", action="store_true", help="Skip Wave 2 warm verification")
    ap.add_argument("--skip-fast", action="store_true", help="Skip fast-track workers")
    ap.add_argument("--phase-a-baseline", default="", help="Path to phase_a_perf_baseline.json (auto-loaded unless --strict-7w)")
    ap.add_argument("--strict-7w", action="store_true", help="Enforce strict <7.0W budget even at native 3040x1904 in Phase A")
    ap.add_argument("--reaudit-only", action="store_true", help="Re-audit existing wave1/wave2/fast logs & media in --work-dir without re-running game frames")
    ap.add_argument("--dry-run", action="store_true", help="Print plan and exit 0")
    args = ap.parse_args(argv)

    default_baseline = os.path.join(REPO_ROOT, "tests", "fixtures", "phase_a_perf_baseline.json")
    if args.strict_7w:
        phase_a_baseline = ""
    elif args.phase_a_baseline:
        phase_a_baseline = args.phase_a_baseline
    elif os.path.isfile(default_baseline):
        phase_a_baseline = default_baseline
    else:
        phase_a_baseline = ""

    game_dir = resolve_game_dir(args.game_dir)
    host_bin = os.path.join(REPO_ROOT, "build", "host_pc", "dw8_host_y700")
    lvp_icd = find_lvp_icd()
    vk_icd, is_hw_gpu, extra_ld_path = find_gpu_or_lvp_icd(force_lavapipe=args.force_lavapipe)
    shards = build_heavy_shards()
    lp_threads = os.environ.get("LP_NUM_THREADS", "2")
    total_subscenarios = sum(len(v) for v in SCENARIO_CATALOG.values())

    if args.dry_run:
        plan = {
            "schema_version": "dw8-y700-matrix/v2",
            "game_dir": game_dir,
            "host_bin": host_bin,
            "work_dir": args.work_dir,
            "display": args.display,
            "workers": args.workers,
            "lp_num_threads": lp_threads,
            "mem_guard_kb": args.mem_guard_kb,
            "vk_backend": "RTX4090_DZN" if is_hw_gpu else "LAVAPIPE_CPU",
            "vk_icd": vk_icd,
            "lvp_icd": lvp_icd,
            "categories": len(SCENARIO_CATALOG),
            "sub_scenarios": total_subscenarios,
            "heavy_shards": [
                {"id": s.shard_id, "max_frames": s.max_frames, "categories": s.categories,
                 "dumps": [d[1] for d in s.dump_frames], "capture_wav": s.capture_wav}
                for s in shards
            ],
            "fast_track": [
                "S0_Arm64QemuDifftest200",
                "S1_ArchiveVFS_AtomicCrash",
                "S3_PureCpu60FpsThroughput",
                VVL_MATRIX_SCENARIO_ID,
                "S12_Y700TwinContract",
                "S11_TouchGamepad_AudioLimiter",
            ],
            "vvl_scenario_mapping": VVL_SCENARIO_MAPPING,
        }
        print(json.dumps(plan, indent=2))
        return 0

    os.makedirs(args.work_dir, exist_ok=True)
    merged_dir = os.path.join(args.work_dir, "merged_prewarm")
    t_start = time.monotonic()

    xvfb = SharedXvfb(display=args.display, screen="3040x1904x24")
    mem_lock = threading.Lock()

    def _sig_handler(signum, _frame):
        print(f"\n[matrix] Caught signal {signum}, shutting down Xvfb...")
        xvfb.stop()
        sys.exit(128 + signum)

    signal.signal(signal.SIGINT, _sig_handler)
    signal.signal(signal.SIGTERM, _sig_handler)

    req_scenes = [s.strip() for s in args.scenes.split(",") if s.strip()]
    if args.vvl_only or (
        req_scenes and all(s in (VVL_SIM_KIT_PROFILE_ID, VVL_MATRIX_SCENARIO_ID) for s in req_scenes)
    ):
        report_id = req_scenes[0] if req_scenes else VVL_SIM_KIT_PROFILE_ID
        try:
            xvfb.start()
            asset_checker = os.path.join(SCRIPT_DIR, "check_dw8_assets.py")
            if os.path.isfile(asset_checker):
                preflight_json = os.path.join(args.work_dir, "preflight_assets.json")
                p_rc = subprocess.call([sys.executable, asset_checker, game_dir, preflight_json])
                if p_rc != 0:
                    print(f"[matrix][ERR] D-01 Option B preflight failed (rc={p_rc}) for {game_dir}", file=sys.stderr)
                    return p_rc
            print(
                f"=== VVL 3D FAST-REPLAY AUDIT: {VVL_MATRIX_SCENARIO_ID} <-> {VVL_SIM_KIT_PROFILE_ID} "
                f"({S9_VVL_OUT_W}x{S9_VVL_OUT_H}, LP_NUM_THREADS=8, <{int(S9_VVL_MAX_ELAPSED_S)}s) ==="
            )
            vvl_res = run_s9_lavapipe_vvl_strict_audit(
                vvl_dir=args.work_dir,
                game_dir=game_dir,
                host_bin=host_bin,
                lvp_icd=lvp_icd,
                display=args.display,
                report_id=report_id,
            )
        finally:
            xvfb.stop()

        vvl_pass = vvl_res.get("status") == "PASS"
        s9_entry = dict(vvl_res)
        s9_entry["id"] = VVL_MATRIX_SCENARIO_ID
        vvl_summary = {
            "project": "dw8-recomp",
            "schema_version": "dw8-y700-vvl-fast-replay/v1",
            "overall_pass": vvl_pass,
            "vk_backend": "LAVAPIPE_CPU_VVL",
            "tier": "vvl",
            "display_xvfb": f"{args.display} (3040x1904x24)",
            "vvl_render_resolution": f"{S9_VVL_OUT_W}x{S9_VVL_OUT_H}",
            "vvl_scenario_mapping": VVL_SCENARIO_MAPPING,
            "total_elapsed_s": round(time.monotonic() - t_start, 2),
            "waves": [
                {
                    "tier": "vvl",
                    "workers": 1,
                    "shards": [report_id],
                }
            ],
            "results": [
                {
                    "id": report_id,
                    "matrix_id": VVL_MATRIX_SCENARIO_ID,
                    "tier": "vvl",
                    "worker_slot": 0,
                    "status": vvl_res.get("status"),
                    "rc": int(vvl_res.get("rc", 1)),
                    "elapsed_s": vvl_res.get("elapsed_s", 0.0),
                    "resolution": f"{S9_VVL_OUT_W}x{S9_VVL_OUT_H}",
                    "log_path": vvl_res.get("log_path", ""),
                    "png_path": vvl_res.get("png_path", ""),
                    "audit_json_path": vvl_res.get("audit_json_path", ""),
                    "peak_draws": int(vvl_res.get("peak_draws", 0)),
                    "unique_vs": int(vvl_res.get("unique_vs", 0)),
                    "unique_ps": int(vvl_res.get("unique_ps", 0)),
                    "max_frames": int(vvl_res.get("max_frames", 0)),
                    "vuid": int(vvl_res.get("vuid", 0)),
                    "sim_viol": int(vvl_res.get("sim_viol", 0)),
                    "drs_levels_seen": vvl_res.get("drs_levels_seen", []),
                    "multi_rect_2p_clears": int(vvl_res.get("multi_rect_2p_clears", 0)),
                    "local_read_on": False,
                    "avg_fps": 0.0,
                    "avg_pres_wait_ms": 0.0,
                    "reason": vvl_res.get("reason", ""),
                }
            ],
            "fast_track": [s9_entry],
        }
        sum_out = os.path.join(args.work_dir, "sim_run_summary.json")
        with open(sum_out, "w", encoding="utf-8") as sf:
            json.dump(vvl_summary, sf, indent=2)
        try:
            os.makedirs(MATRIX_MIRROR_DIR, exist_ok=True)
            shutil.copy2(sum_out, os.path.join(MATRIX_MIRROR_DIR, "vvl_sim_run_summary.json"))
            vvl_mirror_fast = os.path.join(MATRIX_MIRROR_DIR, "fast")
            os.makedirs(vvl_mirror_fast, exist_ok=True)
            for kp in ("log_path", "png_path", "audit_json_path"):
                fp = vvl_res.get(kp, "")
                if fp and os.path.isfile(fp):
                    shutil.copy2(fp, os.path.join(vvl_mirror_fast, os.path.basename(fp)))
        except OSError as exc:
            print(f"[matrix][WARN] VVL mirror copy failed: {exc}")
        print(
            f"[matrix][vvl] {VVL_MATRIX_SCENARIO_ID} ({report_id}): {vvl_res['status']} "
            f"elapsed={vvl_res.get('elapsed_s', 0):.2f}s res={S9_VVL_OUT_W}x{S9_VVL_OUT_H} "
            f"peak_draws={vvl_res.get('peak_draws')} vs={vvl_res.get('unique_vs')} ps={vvl_res.get('unique_ps')} "
            f"vuid={vvl_res.get('vuid')} sim_viol={vvl_res.get('sim_viol')} {vvl_res.get('reason', '')}"
        )
        return 0 if vvl_pass else 1

    wave1_results: List[dict] = []
    wave2_results: List[dict] = []
    fast_results: List[dict] = []
    merge_res: Optional[dict] = None
    audit_report: Optional[dict] = None

    if args.reaudit_only:
        existing_summary_path = os.path.join(args.work_dir, "matrix_summary.json")
        if os.path.isfile(existing_summary_path):
            with open(existing_summary_path, "r", encoding="utf-8") as ef:
                existing = json.load(ef)
            fast_results = existing.get("fast_track", [])
            wave1_results = existing.get("wave1", [])
            wave2_results = existing.get("wave2", [])
            merge_res = existing.get("merged_cache")
            t_elapsed_prev = float(existing.get("total_elapsed_s", 0.0))
        else:
            raise FileNotFoundError(f"--reaudit-only requires existing {existing_summary_path}")

        seen_pngs = set()
        png_files: List[str] = []
        for r in (wave1_results + wave2_results):
            for p in r.get("pngs", []):
                if os.path.isfile(p) and p not in seen_pngs:
                    seen_pngs.add(p)
                    png_files.append(p)
        wav_files = [w for r in (wave1_results + wave2_results) for w in r.get("wavs", []) if os.path.isfile(w)]
        cold_logs = [audit_sim_quality.parse_sim_log(r["log_path"]) for r in wave1_results if os.path.isfile(r.get("log_path", ""))]
        warm_logs = [audit_sim_quality.parse_sim_log(r["log_path"]) for r in wave2_results if os.path.isfile(r.get("log_path", ""))]
        for fr in fast_results:
            if fr["id"] == "S9_LavapipeVVL_StrictAudit" and os.path.isfile(fr.get("log_path", "")):
                cold_logs.append(audit_sim_quality.parse_sim_log(fr["log_path"]))
        png_reps = [audit_sim_quality.audit_png(p) for p in png_files]
        wav_reps = [audit_sim_quality.audit_wav(w) for w in wav_files]
        budget = audit_sim_quality.compute_y700_budget_model(
            cold_logs, warm_logs=warm_logs, check_warm_misses=bool(warm_logs),
            perf_model_path=SIM_KIT_PERF_MODEL if os.path.isfile(SIM_KIT_PERF_MODEL) else "",
            phase_a_baseline_path=phase_a_baseline,
        )
        aud_blocking = []
        for p in png_reps:
            if not p["pass"]:
                aud_blocking.append(f"png:{os.path.basename(p['file'])}: " + "; ".join(p.get("reasons", ["failed"])))
        for w in wav_reps:
            if not w["pass"]:
                aud_blocking.append(f"wav:{os.path.basename(w['file'])}: " + "; ".join(w.get("reasons", ["failed"])))
        aud_blocking.extend(budget.get("verdict", {}).get("blocking_reasons", []))
        aud_nav_warnings = list(budget.get("verdict", {}).get("nav_warnings", []))
        aud_power_warnings = list(budget.get("verdict", {}).get("power_warnings", []))
        audit_report = {
            "overall_pass": len(aud_blocking) == 0,
            "verdict": {
                "overall_pass": len(aud_blocking) == 0,
                "blocking_reasons": aud_blocking,
                "nav_warnings": aud_nav_warnings,
                "power_warnings": aud_power_warnings,
            },
            "pngs": png_reps,
            "wavs": wav_reps,
            "budget": budget,
        }
        blocking_reasons = []
        nav_warnings = []
        power_warnings = []
        for r in fast_results:
            if r["status"] == "FAIL":
                blocking_reasons.append(f"fast:{r['id']}: {r.get('reason', 'FAIL')}")
        for r in wave1_results:
            if r["status"] != "PASS":
                blocking_reasons.append(f"wave1:{r['id']}: {r.get('reason', r['status'])}")
        if merge_res is None or merge_res.get("corrupt_entries", 1) != 0:
            blocking_reasons.append("merged_cache: corrupt_entries != 0 or merge missing")
        for r in wave2_results:
            if r["status"] != "PASS":
                blocking_reasons.append(f"wave2:{r['id']}: {r.get('reason', r['status'])}")
        for bmsg in aud_blocking:
            if bmsg not in blocking_reasons:
                blocking_reasons.append(bmsg)
        for nw in aud_nav_warnings:
            if nw not in nav_warnings:
                nav_warnings.append(nw)
        for pw in aud_power_warnings:
            if pw not in power_warnings:
                power_warnings.append(pw)
        verdict = {
            "overall_pass": len(blocking_reasons) == 0,
            "blocking_reasons": blocking_reasons,
            "nav_warnings": nav_warnings,
            "power_warnings": power_warnings,
        }
        summary = {
            "schema_version": "dw8-y700-matrix/v2",
            "overall_pass": verdict["overall_pass"],
            "verdict": verdict,
            "categories": len(SCENARIO_CATALOG),
            "sub_scenarios": total_subscenarios,
            "game_dir": existing.get("game_dir", game_dir),
            "work_dir": args.work_dir,
            "vk_backend": existing.get("vk_backend", "RTX4090_DZN" if is_hw_gpu else "LAVAPIPE_CPU"),
            "workers": existing.get("workers", args.workers),
            "lp_num_threads": existing.get("lp_num_threads", lp_threads),
            "total_elapsed_s": t_elapsed_prev,
            "phase_a_baseline": phase_a_baseline or None,
            "vvl_scenario_mapping": VVL_SCENARIO_MAPPING,
            "fast_track": fast_results,
            "wave1": wave1_results,
            "merged_cache": merge_res,
            "wave2": wave2_results,
            "audit": audit_report,
        }
        write_matrix_reports(args.work_dir, summary)
        try:
            os.makedirs(MATRIX_MIRROR_DIR, exist_ok=True)
            for fn in ("matrix_summary.json", "matrix_report.md", "preflight_assets.json"):
                src_f = os.path.join(args.work_dir, fn)
                if os.path.isfile(src_f):
                    shutil.copy2(src_f, os.path.join(MATRIX_MIRROR_DIR, fn))
        except OSError as exc:
            print(f"[matrix][WARN] Mirror copy failed: {exc}")
        print(audit_sim_quality.format_markdown_report(audit_report))
        return 0 if verdict["overall_pass"] else 1

    try:
        xvfb.start()

        # Run D-01 Option B asset preflight gate if check_dw8_assets.py is present
        asset_checker = os.path.join(SCRIPT_DIR, "check_dw8_assets.py")
        if os.path.isfile(asset_checker):
            preflight_json = os.path.join(args.work_dir, "preflight_assets.json")
            p_rc = subprocess.call([sys.executable, asset_checker, game_dir, preflight_json])
            if p_rc != 0:
                print(f"[matrix][ERR] D-01 Option B preflight failed (rc={p_rc}) for {game_dir}", file=sys.stderr)
                return p_rc

        # Wave 1: Parallel Cold Harvest + Concurrent Fast-Track Workers
        backend_label = "RTX 4090 DZN HW-GPU" if is_hw_gpu else "Lavapipe CPU+VVL"
        print(f"=== WAVE 1: {len(shards)} Heavy 3040x1904 Shards [{backend_label}] (workers={args.workers}) + Fast-Track ===")
        empty_prewarm = os.path.join(args.work_dir, "empty_prewarm")
        os.makedirs(empty_prewarm, exist_ok=True)

        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.workers)) as hpool:
            futs = [
                hpool.submit(
                    run_heavy_shard, spec, "wave1", host_bin, game_dir, args.work_dir,
                    vk_icd, is_hw_gpu, extra_ld_path, args.display, empty_prewarm, True, args.mem_guard_kb, mem_lock, idx % max(1, args.workers), max(1, args.workers),
                )
                for idx, spec in enumerate(shards)
            ]
            for fut in concurrent.futures.as_completed(futs):
                wave1_results.append(fut.result())

        # Isolated CPU wave (no GPU worker contention)
        if not args.skip_fast:
            print("=== CPU WAVE: Fast-Track (incl. S0_Arm64QemuDifftest200) ===")
            fast_results = run_fast_track_workers(args.work_dir, game_dir, host_bin, lvp_icd, args.display)

        # Run S9 Lavapipe+VVL 960x600 3D fast-replay uncontended with LP_NUM_THREADS=8 (<180s)
        if not args.skip_fast and os.path.isfile(host_bin) and os.access(host_bin, os.X_OK):
            print(
                f"=== VVL AUDIT: {VVL_MATRIX_SCENARIO_ID} "
                f"({S9_VVL_OUT_W}x{S9_VVL_OUT_H} 3D fast-replay, uncontended, LP_NUM_THREADS=8) ==="
            )
            vvl_dir = os.path.join(args.work_dir, "fast")
            vvl_res = run_s9_lavapipe_vvl_strict_audit(
                vvl_dir=vvl_dir,
                game_dir=game_dir,
                host_bin=host_bin,
                lvp_icd=lvp_icd,
                display=args.display,
                report_id=VVL_MATRIX_SCENARIO_ID,
            )
            fast_results.append(vvl_res)
            fast_results.sort(key=lambda r: r["id"])
            print(
                f"[matrix][fast] {vvl_res['id']}: {vvl_res['status']} ({vvl_res.get('elapsed_s', 0):.1f}s) "
                f"peak_draws={vvl_res.get('peak_draws')} vs={vvl_res.get('unique_vs')} ps={vvl_res.get('unique_ps')} "
                f"vuid={vvl_res.get('vuid')} {vvl_res.get('reason', '')}"
            )

        wave1_results.sort(key=lambda r: r["id"])

        # Cache Merge
        print("=== MERGE: Deduplicating Prewarm Caches ===")
        merge_inputs = [
            r["prewarm_dir"] for r in wave1_results
            if r.get("prewarm_dir") and os.path.isdir(r["prewarm_dir"])
        ]
        if args.seed_prewarm:
            seed_dir = os.path.join(REPO_ROOT, "build", "android_arm64", "prewarm")
            if os.path.isdir(seed_dir):
                merge_inputs.append(seed_dir)
        merge_res = merge_prewarm_caches.merge_prewarm_dirs(merge_inputs, merged_dir)
        print(f"[matrix] Merged prewarm: unique_spv={merge_res['unique_spv']} "
              f"corrupt={merge_res['corrupt_entries']} -> {merged_dir}")

        # Wave 2: Parallel Warm Zero-Miss Verification
        if not args.skip_wave2 and merge_res["corrupt_entries"] == 0:
            print(f"=== WAVE 2: Warm Zero-Miss Verification [{backend_label}] (workers={args.workers}) ===")
            with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.workers)) as hpool:
                futs = [
                    hpool.submit(
                        run_heavy_shard, spec, "wave2", host_bin, game_dir, args.work_dir,
                        vk_icd, is_hw_gpu, extra_ld_path, args.display, merged_dir, False, args.mem_guard_kb, mem_lock, idx % max(1, args.workers), max(1, args.workers),
                    )
                    for idx, spec in enumerate(shards)
                ]
                for fut in concurrent.futures.as_completed(futs):
                    wave2_results.append(fut.result())
            wave2_results.sort(key=lambda r: r["id"])
            # Guard against Wave 2 timing drift (e.g. S3 peak draws collapsing 2890 -> 82)
            w1_by_id = {r["id"]: r for r in wave1_results}
            for r2 in wave2_results:
                r1 = w1_by_id.get(r2["id"])
                if r1 and r2["status"] == "PASS":
                    p1 = r1.get("parsed", {}).get("peak_draws", 0)
                    p2 = r2.get("parsed", {}).get("peak_draws", 0)
                    if p1 >= 500 and p2 < int(0.70 * p1):
                        r2["status"] = "FAIL"
                        r2["reason"] = f"wave2 peak_draws drift ({p2} < 70% of wave1 {p1})"
        # S3b peak_draws parity against S3 (+/-10%) across both waves
        for wlist in (wave1_results, wave2_results):
            by_id = {r["id"]: r for r in wlist}
            rs3 = by_id.get("S3_XLCombat_VCOMP4")
            rs3b = by_id.get("S3b_XLCombat_ForceOMP1")
            if rs3 and rs3b and rs3b["status"] == "PASS":
                s3p = rs3.get("parsed", {}).get("peak_draws", 0)
                s3bp = rs3b.get("parsed", {}).get("peak_draws", 0)
                if s3p > 0 and abs(s3bp - s3p) > 0.10 * float(s3p):
                    rs3b["status"] = "FAIL"
                    rs3b["reason"] = f"S3b peak_draws={s3bp} outside +/-10% of S3={s3p}"

        # Audit PNGs (BOTH Wave 1 and Wave 2!), WAVs, and Logs
        print("=== AUDIT: Visual PNG, Audio WAV & Calibrated Y700 Power/FPS Budget ===")
        seen_pngs = set()
        png_files: List[str] = []
        for r in (wave1_results + wave2_results):
            for p in r.get("pngs", []):
                if os.path.isfile(p) and p not in seen_pngs:
                    seen_pngs.add(p)
                    png_files.append(p)
        wav_files = [w for r in (wave1_results + wave2_results) for w in r.get("wavs", []) if os.path.isfile(w)]
        cold_logs = [audit_sim_quality.parse_sim_log(r["log_path"]) for r in wave1_results if os.path.isfile(r.get("log_path", ""))]
        warm_logs = [audit_sim_quality.parse_sim_log(r["log_path"]) for r in wave2_results if os.path.isfile(r.get("log_path", ""))]
        # Include strict Lavapipe VVL audit log for VUID accounting when heavy shards run on RTX 4090 without VVL
        for fr in fast_results:
            if fr["id"] == "S9_LavapipeVVL_StrictAudit" and os.path.isfile(fr.get("log_path", "")):
                cold_logs.append(audit_sim_quality.parse_sim_log(fr["log_path"]))

        png_reps = [audit_sim_quality.audit_png(p) for p in png_files]
        wav_reps = [audit_sim_quality.audit_wav(w) for w in wav_files]
        budget = audit_sim_quality.compute_y700_budget_model(
            cold_logs, warm_logs=warm_logs, check_warm_misses=bool(warm_logs),
            perf_model_path=SIM_KIT_PERF_MODEL if os.path.isfile(SIM_KIT_PERF_MODEL) else "",
            phase_a_baseline_path=phase_a_baseline,
        )
        aud_blocking: List[str] = []
        for p in png_reps:
            if not p["pass"]:
                aud_blocking.append(f"png:{os.path.basename(p['file'])}: " + "; ".join(p.get("reasons", ["failed"])))
        for w in wav_reps:
            if not w["pass"]:
                aud_blocking.append(f"wav:{os.path.basename(w['file'])}: " + "; ".join(w.get("reasons", ["failed"])))
        aud_blocking.extend(budget.get("verdict", {}).get("blocking_reasons", []))
        aud_nav_warnings = list(budget.get("verdict", {}).get("nav_warnings", []))
        aud_power_warnings = list(budget.get("verdict", {}).get("power_warnings", []))
        audit_report = {
            "overall_pass": len(aud_blocking) == 0,
            "verdict": {
                "overall_pass": len(aud_blocking) == 0,
                "blocking_reasons": aud_blocking,
                "nav_warnings": aud_nav_warnings,
                "power_warnings": aud_power_warnings,
            },
            "pngs": png_reps,
            "wavs": wav_reps,
            "budget": budget,
        }
        print(audit_sim_quality.format_markdown_report(audit_report))

    finally:
        xvfb.stop()

    blocking_reasons: List[str] = []
    nav_warnings: List[str] = []
    power_warnings: List[str] = []
    for r in fast_results:
        if r["status"] == "FAIL":
            blocking_reasons.append(f"fast:{r['id']}: {r.get('reason', 'FAIL')}")
    for r in wave1_results:
        if r["status"] != "PASS":
            blocking_reasons.append(f"wave1:{r['id']}: {r.get('reason', r['status'])}")
    if merge_res is None or merge_res["corrupt_entries"] != 0:
        blocking_reasons.append("merged_cache: corrupt_entries != 0 or merge missing")
    for r in wave2_results:
        if r["status"] != "PASS":
            blocking_reasons.append(f"wave2:{r['id']}: {r.get('reason', r['status'])}")
    if audit_report is None:
        blocking_reasons.append("audit_report missing")
    else:
        for bmsg in audit_report.get("verdict", {}).get("blocking_reasons", []):
            if bmsg not in blocking_reasons:
                blocking_reasons.append(bmsg)
        for nw in audit_report.get("verdict", {}).get("nav_warnings", []):
            if nw not in nav_warnings:
                nav_warnings.append(nw)
        for pw in audit_report.get("verdict", {}).get("power_warnings", []):
            if pw not in power_warnings:
                power_warnings.append(pw)

    verdict = {
        "overall_pass": len(blocking_reasons) == 0,
        "blocking_reasons": blocking_reasons,
        "nav_warnings": nav_warnings,
        "power_warnings": power_warnings,
    }
    overall_pass = verdict["overall_pass"]

    summary = {
        "schema_version": "dw8-y700-matrix/v2",
        "overall_pass": overall_pass,
        "verdict": verdict,
        "categories": len(SCENARIO_CATALOG),
        "sub_scenarios": total_subscenarios,
        "game_dir": game_dir,
        "work_dir": args.work_dir,
        "vk_backend": "RTX4090_DZN" if is_hw_gpu else "LAVAPIPE_CPU",
        "workers": args.workers,
        "lp_num_threads": lp_threads,
        "total_elapsed_s": round(time.monotonic() - t_start, 2),
        "phase_a_baseline": phase_a_baseline or None,
        "vvl_scenario_mapping": VVL_SCENARIO_MAPPING,
        "fast_track": fast_results,
        "wave1": wave1_results,
        "merged_cache": merge_res,
        "wave2": wave2_results,
        "audit": audit_report,
    }
    write_matrix_reports(args.work_dir, summary)

    # Mirror reports and captured 3040x1904 PNGs into isolated wave1_cold/ & wave2_warm/ dirs
    try:
        os.makedirs(MATRIX_MIRROR_DIR, exist_ok=True)
        for fn in ("matrix_summary.json", "matrix_report.md", "preflight_assets.json"):
            src_f = os.path.join(args.work_dir, fn)
            if os.path.isfile(src_f):
                shutil.copy2(src_f, os.path.join(MATRIX_MIRROR_DIR, fn))
        for wkey, wdst_name in (("wave1", "wave1_cold"), ("wave2", "wave2_warm")):
            for r in (wave1_results if wkey == "wave1" else wave2_results):
                sdst = os.path.join(MATRIX_MIRROR_DIR, wdst_name, r["id"])
                os.makedirs(os.path.join(sdst, "shots"), exist_ok=True)
                if r.get("log_path") and os.path.isfile(r["log_path"]):
                    shutil.copy2(r["log_path"], os.path.join(sdst, os.path.basename(r["log_path"])))
                for png_p in r.get("pngs", []):
                    if os.path.isfile(png_p):
                        shutil.copy2(png_p, os.path.join(sdst, "shots", os.path.basename(png_p)))
        # Also mirror VVL audit screenshot/log
        vvl_dst = os.path.join(MATRIX_MIRROR_DIR, "fast")
        os.makedirs(vvl_dst, exist_ok=True)
        for fr in fast_results:
            if fr.get("log_path") and os.path.isfile(fr["log_path"]):
                shutil.copy2(fr["log_path"], os.path.join(vvl_dst, os.path.basename(fr["log_path"])))
            if fr.get("png_path") and os.path.isfile(fr["png_path"]):
                shutil.copy2(fr["png_path"], os.path.join(vvl_dst, os.path.basename(fr["png_path"])))
        print(f"[matrix] Mirrored reports & isolated wave1_cold/wave2_warm/fast outputs to {MATRIX_MIRROR_DIR}")
    except OSError as exc:
        print(f"[matrix][WARN] Mirror copy failed: {exc}")

    return 0 if overall_pass else 1


if __name__ == "__main__":
    sys.exit(main())
