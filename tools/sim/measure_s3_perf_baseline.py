#!/usr/bin/env python3
"""
tools/sim/measure_s3_perf_baseline.py

Reusable uncontended S3 heavy-combat steady-state performance baseline harness
for dw8-recomp Phase A (M1.0.3 & M1.8.1 regression gate, AUDIT #16).

Runs dw8_host_y700 uncontended (--workers 1, RTX 4090 dzn, Xvfb :99) against
DW8_Canonical with liby700_preload.so, tails [d3d9] Present() frame markers,
and samples exact Linux per-thread CPU ticks from /proc/<pid>/task/<tid>/stat
for DW8_Main, DW8_Render, and DW8_VkEnc across the steady-state heavy-combat
window (fdraws >= min_draws).

Computes:
  prod_cpu_ms = (dw8_main_ms + 0.5 * dw8_render_ms) / delta_frames
  enc_cpu_ms  = (dw8_vkenc_ms + 0.5 * dw8_render_ms) / delta_frames
  pred_y700_gpu_ms / pred_y700_watts via y700_calibrated_perf_model_v2.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
DEFAULT_MODEL = SCRIPT_DIR / "models" / "y700_calibrated_perf_model_v2.json"
DEFAULT_OUT = REPO_ROOT / "tests" / "fixtures" / "phase_a_perf_baseline.json"
DEFAULT_GAME_DIR = Path.home() / "workspace" / "DW8_Canonical"
DEFAULT_HOST_BIN = REPO_ROOT / "build" / "host_pc" / "dw8_host_y700"
DEFAULT_SIM_KIT = Path.home() / "workspace" / "y700-sim-kit"

# Base S3 movie-skip combat script from dw8_y700_matrix.json
DEFAULT_INPUT_SCRIPT = (
    "70:SPACE:8,160:SPACE:8,260:SPACE:8,340:SPACE:8,"
    "500:RETURN:8,700:RETURN:8,800:RETURN:8,900:RETURN:8,"
    "1020:RETURN:8,1140:RETURN:8,1520:SPACE:10,1780:RETURN:10,"
    "1920:RETURN:10,2240:SPACE:10,2265:W:100,2280:J:10,"
    "2295:K:10,2310:L:12,2330:I:15,2350:O:15,2370:R:15"
)

RE_PRESENT = re.compile(
    r"\[d3d9\]\s+(?:IDirect3DDevice9::)?Present\(\)\s+frame\s+#(\d+)\s+"
    r"\(fdraws=(\d+)\s+total_draws=(\d+)\s+tex=(\d+)\s+vb=(\d+)\s+ib=(\d+)"
)
RE_STATS = re.compile(
    r"\[d3d9\]\s+Stats:\s+frames=(\d+)\s+draws=(\d+)\s+"
    r"\(last_frame=(\d+)\s+peak=(\d+)@f(\d+)\)"
    r"(?:\s+textures=(\d+)\s+VBs=(\d+)\s+IBs=(\d+))?"
)
RE_VK_TEL = re.compile(
    r"\[vk_adreno\]\s+Frame\s+#(\d+)\s+telemetry:\s+rt=(\d+)x(\d+)\s+"
    r"pso_hits=(\d+)\s+pso_misses=(\d+)\s+prewarm_pso=(\d+)\s+rs194=(\d+)\s+"
    r"(?:depth_dc=(\d+)\s+dram_saved_mb=([\d.]+)\s+fdm=(-?\d+)\s+cpu_only=(-?\d+)\s+)?"
    r"vuid=(\d+)\s+sim_viol=(\d+)"
)
RE_HOST_METRICS = re.compile(
    r"\[y700_host_metrics\]\s+frames=(\d+)\s+rss_mb=([\d.]+)\s+avg_ms=([\d.]+)\s+p99_ms=([\d.]+)"
    r"(?:\s+sim_viol=(\d+)\s+vuid=(\d+)\s+depth_fmt=(\d+)\s+swap_imgs=(\d+)\s+ftz=(-?\d+))?"
    r"(?:\s+cal_gpu_ms=([\d.]+)\s+cal_watts=([\d.]+))?"
)

CLK_TCK = os.sysconf("SC_CLK_TCK") if hasattr(os, "sysconf") else 100


def detect_dzn_icd() -> Tuple[str, str]:
    for cand in (
        Path.home() / ".local" / "y700_sim_dzn",
        Path.home() / ".local" / "dw8_dzn_rtx4090",
    ):
        icd = cand / "dzn_icd.json"
        so = cand / "lib" / "libvulkan_dzn.so"
        if icd.is_file() and so.is_file():
            return str(icd), f"{cand / 'lib'}:/usr/lib/wsl/lib"
    raise FileNotFoundError("RTX 4090 dzn ICD not found under ~/.local/{y700_sim_dzn,dw8_dzn_rtx4090}")


def ensure_xvfb(display: str) -> Optional[subprocess.Popen]:
    disp_num = display.split(":")[-1].split(".")[0]
    if disp_num == "0":
        raise ValueError("Refusing WSLg :0; always use Xvfb (e.g. :99)")
    sock = f"/tmp/.X11-unix/X{disp_num}"
    if os.path.exists(sock):
        return None
    proc = subprocess.Popen(
        ["Xvfb", f":{disp_num}", "-screen", "0", "3040x1904x24", "-ac", "-listen", "tcp", "-noreset"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )
    for _ in range(50):
        if os.path.exists(sock):
            return proc
        if proc.poll() is not None:
            raise RuntimeError(f"Xvfb exited early with rc={proc.returncode}")
        time.sleep(0.1)
    return proc


def read_thread_cpu_ms(pid: int) -> Dict[str, float]:
    """Read cumulative CPU time (utime + stime) in ms grouped by role."""
    totals = {"DW8_Main": 0.0, "DW8_Render": 0.0, "DW8_VkEnc": 0.0}
    task_dir = f"/proc/{pid}/task"
    try:
        tids = os.listdir(task_dir)
    except OSError:
        return totals
    for tid_s in tids:
        try:
            with open(f"{task_dir}/{tid_s}/stat", "r", encoding="utf-8", errors="replace") as f:
                stat = f.read()
        except OSError:
            continue
        lpar = stat.find("(")
        rpar = stat.rfind(")")
        if lpar < 0 or rpar < 0:
            continue
        comm = stat[lpar + 1 : rpar]
        fields = stat[rpar + 2 :].split()
        if len(fields) < 13:
            continue
        # fields[11]=utime, fields[12]=stime (relative to state at index 0)
        cpu_ms = ((int(fields[11]) + int(fields[12])) * 1000.0) / float(CLK_TCK)
        if comm.startswith("DW8_Render"):
            totals["DW8_Render"] += cpu_ms
        elif comm.startswith("DW8_VkEnc"):
            totals["DW8_VkEnc"] += cpu_ms
        elif comm.startswith("DW8_Main") or int(tid_s) == pid:
            totals["DW8_Main"] += cpu_ms
    return totals


def predict_y700_v2(model_path: Path, mpix_3d: float, fdraws: float, active_ib: float) -> Tuple[float, float, dict]:
    data = json.loads(model_path.read_text(encoding="utf-8"))
    gw = data["formula"]["gpu_ms_weights"]
    ww = data["formula"]["watts_weights"]
    fdraws_k = fdraws / 1000.0
    ib_k = active_ib / 1000.0
    pred_gpu_ms = max(0.0, gw[0] + gw[1] * mpix_3d + gw[2] * fdraws_k + gw[3] * ib_k)
    pred_watts = max(0.0, ww[0] + ww[1] * mpix_3d + ww[2] * fdraws_k + ww[3] * pred_gpu_ms)
    return pred_gpu_ms, pred_watts, data


def git_rev(repo: Path) -> str:
    try:
        return subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()
    except Exception:
        return "unknown"


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Measure uncontended S3 heavy-combat perf baseline (Phase A M1.0.3).")
    ap.add_argument("--host-bin", default=str(DEFAULT_HOST_BIN))
    ap.add_argument("--game-dir", default=str(DEFAULT_GAME_DIR))
    ap.add_argument("--work-dir", default="/tmp/dw8_s3_perf_baseline")
    ap.add_argument("--out", default=str(DEFAULT_OUT))
    ap.add_argument("--model", default=str(DEFAULT_MODEL))
    ap.add_argument("--sim-kit", default=str(DEFAULT_SIM_KIT))
    ap.add_argument("--display", default=":99")
    ap.add_argument("--max-frames", type=int, default=2560)
    ap.add_argument("--min-combat-draws", type=int, default=1500)
    ap.add_argument("--input-script", default=DEFAULT_INPUT_SCRIPT)
    ap.add_argument("--timeout-s", type=int, default=900)
    ap.add_argument("--prewarm-dir", default="")
    args = ap.parse_args(argv)

    host_bin = Path(args.host_bin)
    game_dir = Path(args.game_dir)
    work_dir = Path(args.work_dir)
    out_path = Path(args.out)
    model_path = Path(args.model)
    sim_kit = Path(args.sim_kit)
    preload_so = sim_kit / "build" / "liby700_preload.so"
    allowlist = sim_kit / "device_profile" / "y700_vk_allowlist.txt"

    if not host_bin.is_file():
        print(f"[ERR] host_bin not found: {host_bin}", file=sys.stderr)
        return 1
    if not game_dir.is_dir():
        print(f"[ERR] game_dir not found: {game_dir}", file=sys.stderr)
        return 1
    if not model_path.is_file():
        print(f"[ERR] model JSON not found: {model_path}", file=sys.stderr)
        return 1

    # Asset preflight check
    checker = SCRIPT_DIR / "check_dw8_assets.py"
    if checker.is_file():
        work_dir.mkdir(parents=True, exist_ok=True)
        pf_rc = subprocess.call([sys.executable, str(checker), str(game_dir), str(work_dir / "preflight_assets.json")])
        if pf_rc != 0:
            print(f"[ERR] check_dw8_assets.py failed (rc={pf_rc})", file=sys.stderr)
            return pf_rc

    if work_dir.exists():
        shutil.rmtree(work_dir / "writable", ignore_errors=True)
    wdir = work_dir / "writable"
    shots_dir = work_dir / "shots"
    wdir.mkdir(parents=True, exist_ok=True)
    shots_dir.mkdir(parents=True, exist_ok=True)
    log_path = work_dir / "s3_perf_baseline.log"

    # Seed dw8_save if present
    src_save = game_dir / "dw8_save"
    if src_save.is_dir():
        shutil.copytree(src_save, wdir / "dw8_save", dirs_exist_ok=True)

    vk_icd, extra_ld = detect_dzn_icd()
    xvfb = ensure_xvfb(args.display)

    env = os.environ.copy()
    cur_ld = env.get("LD_LIBRARY_PATH", "")
    env["LD_LIBRARY_PATH"] = f"{extra_ld}:{cur_ld}" if cur_ld else extra_ld
    if preload_so.is_file():
        cur_p = env.get("LD_PRELOAD", "")
        if str(preload_so) not in cur_p:
            env["LD_PRELOAD"] = f"{preload_so}:{cur_p}" if cur_p else str(preload_so)
    env.update({
        "DISPLAY": args.display,
        "VK_ICD_FILENAMES": vk_icd,
        "VK_INSTANCE_LAYERS": "",
        "MESA_VK_IGNORE_CONFORMANCE_WARNING": "1",
        "Y700_SIM": "1",
        "Y700_SIM_TOPO": "oryon_2p6",
        "Y700_SIM_TIER": "throughput",
        "Y700_SIM_WORKER_SLOT": "0",
        "Y700_SIM_TOTAL_WORKERS": "1",
        "Y700_SIM_FAULT_INJECT": "io_uring,addr_2gb",
        "Y700_SIM_ALLOWLIST": str(allowlist),
        "Y700_PERF_MODEL_JSON": str(model_path),
        "DW8_Y700_SIM": "1",
        "DW8_Y700_SIM_TOPO": "oryon_2p6",
        "DW8_Y700_SIM_FAULT_INJECT": "io_uring,addr_2gb",
        "DW8_Y700_SIM_ALLOWLIST": str(allowlist),
        "DW8_VCOMP_THREADS": "4",
        "DW8_SKIP_MOVIES": "1",
        "DW8_DT_NORMALIZE": "1",
        "DW8_FORCE_WINDOWED": "1",
        "DW8_HEADLESS_OFFSCREEN": "1",
        "DW8_WRITABLE_DIR": str(wdir),
        "DW8_DOCS_DIR": str(wdir / "dw8_save"),
        "DW8_CONFIG_INI": str(wdir / "dw8_config.ini"),
        "SDL_AUDIODRIVER": "dummy",
        "SDL_VIDEODRIVER": "x11",
        "ALSOFT_DRIVERS": "null",
    })
    if args.prewarm_dir:
        env["DW8_VK_PREWARM_DIR"] = args.prewarm_dir

    cmd = [
        str(host_bin),
        "--writable-dir", str(wdir),
        "--max-frames", str(args.max_frames),
        "--input-script", args.input_script,
        "--dump-frame", "2390", str(shots_dir / "s3_f2390.ppm"),
        "--dump-frame", str(min(args.max_frames - 10, 2520)), str(shots_dir / "s3_steady.ppm"),
        str(game_dir),
    ]

    print(f"[perf-base] Launching uncontended S3 (--workers 1, dzn, {args.display}): {' '.join(cmd)}")
    t_start = time.monotonic()
    samples: List[dict] = []
    vk_tel: List[dict] = []
    stats_last: Optional[dict] = None
    host_metrics: Optional[dict] = None
    vuid_errors = 0
    sim_violations = 0
    rc = -1

    try:
        with open(log_path, "w", encoding="utf-8", errors="replace") as lf_w:
            lf_w.write(f"# CMD: {' '.join(cmd)}\n")
            lf_w.write(f"# DISPLAY={args.display} VK_ICD={vk_icd} WORKERS=1\n")
            lf_w.flush()
            proc = subprocess.Popen(cmd, env=env, stdout=lf_w, stderr=subprocess.STDOUT)

            read_pos = 0
            last_cpu = read_thread_cpu_ms(proc.pid)
            deadline = t_start + args.timeout_s
            while True:
                now = time.monotonic()
                cur_cpu = read_thread_cpu_ms(proc.pid)
                # Keep monotonically non-decreasing snapshot (avoid losing exited thread)
                for k in ("DW8_Main", "DW8_Render", "DW8_VkEnc"):
                    if cur_cpu[k] >= last_cpu[k]:
                        last_cpu[k] = cur_cpu[k]

                with open(log_path, "r", encoding="utf-8", errors="replace") as lf_r:
                    lf_r.seek(read_pos)
                    chunk = lf_r.read()
                    read_pos = lf_r.tell()

                if chunk:
                    for line in chunk.splitlines():
                        if "VK VALIDATION ERROR" in line or "VUID-" in line:
                            vuid_errors += 1
                        if "Y700_SIM VIOLATION" in line:
                            sim_violations += 1
                        m = RE_PRESENT.search(line)
                        if m:
                            samples.append({
                                "frame": int(m.group(1)),
                                "fdraws": int(m.group(2)),
                                "total_draws": int(m.group(3)),
                                "tex": int(m.group(4)),
                                "vb": int(m.group(5)),
                                "ib": int(m.group(6)),
                                "wall_s": round(now - t_start, 3),
                                "cpu_ms": dict(last_cpu),
                            })
                        m = RE_VK_TEL.search(line)
                        if m:
                            vk_tel.append({
                                "frame": int(m.group(1)),
                                "rt_w": int(m.group(2)),
                                "rt_h": int(m.group(3)),
                                "pso_hits": int(m.group(4)),
                                "pso_misses": int(m.group(5)),
                                "prewarm_pso": int(m.group(6)),
                                "vuid": int(m.group(12)),
                                "sim_viol": int(m.group(13)),
                            })
                            vuid_errors = max(vuid_errors, int(m.group(12)))
                            sim_violations = max(sim_violations, int(m.group(13)))
                        m = RE_STATS.search(line)
                        if m:
                            stats_last = {
                                "frames": int(m.group(1)),
                                "draws": int(m.group(2)),
                                "last_frame": int(m.group(3)),
                                "peak_draws": int(m.group(4)),
                                "peak_frame": int(m.group(5)),
                                "ib": int(m.group(8)) if m.group(8) else 0,
                            }
                        m = RE_HOST_METRICS.search(line)
                        if m:
                            host_metrics = {
                                "frames": int(m.group(1)),
                                "rss_mb": float(m.group(2)),
                                "avg_ms": float(m.group(3)),
                                "p99_ms": float(m.group(4)),
                                "cal_gpu_ms": float(m.group(10)) if m.group(10) else None,
                                "cal_watts": float(m.group(11)) if m.group(11) else None,
                            }

                ret = proc.poll()
                if ret is not None:
                    rc = ret
                    break
                if now >= deadline:
                    proc.kill()
                    proc.wait(timeout=5)
                    rc = 124
                    break
                time.sleep(0.05)

            # Final drain of remaining log lines
            with open(log_path, "r", encoding="utf-8", errors="replace") as lf_r:
                lf_r.seek(read_pos)
                tail = lf_r.read()
            for line in tail.splitlines():
                m = RE_PRESENT.search(line)
                if m:
                    samples.append({
                        "frame": int(m.group(1)),
                        "fdraws": int(m.group(2)),
                        "total_draws": int(m.group(3)),
                        "tex": int(m.group(4)),
                        "vb": int(m.group(5)),
                        "ib": int(m.group(6)),
                        "wall_s": round(time.monotonic() - t_start, 3),
                        "cpu_ms": dict(last_cpu),
                    })
                m = RE_VK_TEL.search(line)
                if m:
                    vk_tel.append({
                        "frame": int(m.group(1)),
                        "rt_w": int(m.group(2)),
                        "rt_h": int(m.group(3)),
                        "pso_hits": int(m.group(4)),
                        "pso_misses": int(m.group(5)),
                        "prewarm_pso": int(m.group(6)),
                        "vuid": int(m.group(12)),
                        "sim_viol": int(m.group(13)),
                    })
                    vuid_errors = max(vuid_errors, int(m.group(12)))
                    sim_violations = max(sim_violations, int(m.group(13)))
                m = RE_STATS.search(line)
                if m:
                    stats_last = {
                        "frames": int(m.group(1)),
                        "draws": int(m.group(2)),
                        "last_frame": int(m.group(3)),
                        "peak_draws": int(m.group(4)),
                        "peak_frame": int(m.group(5)),
                        "ib": int(m.group(8)) if m.group(8) else 0,
                    }
                m = RE_HOST_METRICS.search(line)
                if m:
                    host_metrics = {
                        "frames": int(m.group(1)),
                        "rss_mb": float(m.group(2)),
                        "avg_ms": float(m.group(3)),
                        "p99_ms": float(m.group(4)),
                        "cal_gpu_ms": float(m.group(10)) if m.group(10) else None,
                        "cal_watts": float(m.group(11)) if m.group(11) else None,
                    }
    finally:
        if xvfb is not None and xvfb.poll() is None:
            xvfb.terminate()
            try:
                xvfb.wait(timeout=5)
            except subprocess.TimeoutExpired:
                xvfb.kill()

    elapsed_s = round(time.monotonic() - t_start, 2)
    if rc != 0:
        print(f"[ERR] dw8_host_y700 exited rc={rc} after {elapsed_s}s; see {log_path}", file=sys.stderr)
        return rc or 1

    # Hard gate: run MUST have reached heavy 3D combat (peak_draws >= min_combat_draws)
    peak_draws = stats_last["peak_draws"] if stats_last else max((s["fdraws"] for s in samples), default=0)
    if peak_draws < args.min_combat_draws:
        print(
            f"[ERR] Run did not reach heavy combat: peak_draws={peak_draws} < min_combat_draws={args.min_combat_draws}. "
            f"See {log_path}",
            file=sys.stderr,
        )
        return 2

    # Prefer >=2 samples with fdraws >= min_combat_draws; otherwise use the loaded 3D battle
    # window (first Present() with fdraws >= 300 and tex >= 4000 through final sample).
    heavy_samples = [s for s in samples if s["fdraws"] >= args.min_combat_draws]
    if len(heavy_samples) >= 2:
        combat_samples = heavy_samples
        window_mode = f"heavy_draws_ge_{args.min_combat_draws}"
    else:
        battle_start_idx = next(
            (i for i, s in enumerate(samples) if s["fdraws"] >= 300 and s["tex"] >= 4000),
            None,
        )
        combat_samples = samples[battle_start_idx:] if battle_start_idx is not None else []
        window_mode = "loaded_3d_battle_fdraws_ge_300"

    if len(combat_samples) < 2:
        print(
            f"[ERR] Insufficient combat window samples ({len(combat_samples)}) with peak_draws={peak_draws}. See {log_path}",
            file=sys.stderr,
        )
        return 2

    s0, s1 = combat_samples[0], combat_samples[-1]
    d_frames = s1["frame"] - s0["frame"]
    if d_frames <= 0:
        print(f"[ERR] Non-positive combat delta_frames={d_frames}", file=sys.stderr)
        return 2

    d_main = s1["cpu_ms"]["DW8_Main"] - s0["cpu_ms"]["DW8_Main"]
    d_render = s1["cpu_ms"]["DW8_Render"] - s0["cpu_ms"]["DW8_Render"]
    d_enc = s1["cpu_ms"]["DW8_VkEnc"] - s0["cpu_ms"]["DW8_VkEnc"]

    # Formula per Phase A spec:
    #   prod_cpu_ms = DW8_Main + 0.5 * DW8_Render
    #   enc_cpu_ms  = DW8_VkEnc + 0.5 * DW8_Render
    prod_cpu_ms = (d_main + 0.5 * d_render) / float(d_frames)
    enc_cpu_ms = (d_enc + 0.5 * d_render) / float(d_frames)
    total_cpu_ms = prod_cpu_ms + enc_cpu_ms

    mean_fdraws = sum(s["fdraws"] for s in combat_samples) / float(len(combat_samples))
    active_draws = max(peak_draws, int(round(mean_fdraws)))
    active_ib = max(
        (stats_last["ib"] if stats_last else 0),
        max(s["ib"] for s in combat_samples),
    )

    rt_w = vk_tel[-1]["rt_w"] if vk_tel else 3040
    rt_h = vk_tel[-1]["rt_h"] if vk_tel else 1904
    mpix_3d = round((rt_w * rt_h) / 1_000_000.0, 6)

    pred_gpu_ms, pred_watts, model_data = predict_y700_v2(model_path, mpix_3d, float(active_draws), float(active_ib))
    pred_gpu_ms_mean, pred_watts_mean, _ = predict_y700_v2(model_path, mpix_3d, mean_fdraws, float(active_ib))

    result = {
        "schema": "dw8-phase-a-perf-baseline/v1",
        "baseline_tag": "y700-phase-a-base",
        "git_commit": git_rev(REPO_ROOT),
        "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "elapsed_s": elapsed_s,
        "environment": {
            "workers": 1,
            "uncontended": True,
            "vk_backend": "RTX4090_DZN",
            "display": args.display,
            "host_bin": str(host_bin),
            "game_dir": "<DW8_Canonical>",
            "preload_so": str(preload_so) if preload_so.is_file() else "",
        },
        "cli": {
            "max_frames": args.max_frames,
            "min_combat_draws": args.min_combat_draws,
            "input_script": args.input_script,
            "prewarm_dir": args.prewarm_dir,
            "cmd_args": cmd[1:-1] + ["<DW8_Canonical>"],
        },
        "steady_combat_window": {
            "window_mode": window_mode,
            "start_frame": s0["frame"],
            "end_frame": s1["frame"],
            "delta_frames": d_frames,
            "sample_count": len(combat_samples),
            "dw8_main_ms_per_frame": round(d_main / float(d_frames), 3),
            "dw8_render_ms_per_frame": round(d_render / float(d_frames), 3),
            "dw8_vkenc_ms_per_frame": round(d_enc / float(d_frames), 3),
            "mean_fdraws": round(mean_fdraws, 1),
            "mean_total_draws_per_frame": round((s1["total_draws"] - s0["total_draws"]) / float(d_frames), 1),
            "wall_ms_per_frame": round(((s1["wall_s"] - s0["wall_s"]) * 1000.0) / float(d_frames), 3),
        },
        "metrics": {
            "prod_cpu_ms": round(prod_cpu_ms, 3),
            "enc_cpu_ms": round(enc_cpu_ms, 3),
            "prod_plus_enc_cpu_ms": round(total_cpu_ms, 3),
            "active_draws": active_draws,
            "peak_draws": peak_draws,
            "active_ib": active_ib,
            "rt_w": rt_w,
            "rt_h": rt_h,
            "mpix_3d": mpix_3d,
            "pred_y700_gpu_ms": round(pred_gpu_ms, 2),
            "pred_y700_watts": round(pred_watts, 2),
            "pred_y700_gpu_ms_mean_draws": round(pred_gpu_ms_mean, 2),
            "pred_y700_watts_mean_draws": round(pred_watts_mean, 2),
        },
        "model": {
            "path": "tools/sim/models/y700_calibrated_perf_model_v2.json",
            "model_version": model_data.get("model_version"),
            "sha256": hashlib.sha256(model_path.read_bytes()).hexdigest(),
            "gpu_mape_pct": model_data.get("accuracy_summary", {}).get("calibrated_gpu_mape_pct"),
            "watts_mape_pct": model_data.get("accuracy_summary", {}).get("calibrated_watts_mape_pct"),
            "power_budget_note": "3040x1904 sanity 12.09ms / 7.60W > 7.0W budget; Phase B/E Eco 60Hz/DRS/Tile/FDM mitigation required",
        },
        "contracts": {
            "vuid_errors": vuid_errors,
            "sim_violations": sim_violations,
            "rc": rc,
        },
        "host_metrics_tail": host_metrics,
        "regression_limits": {
            "prod_plus_enc_cpu_max_pct": 3.0,
            "pred_y700_gpu_ms_max_pct": 2.0,
            "pred_y700_watts_max_pct": 2.0,
        },
        "combat_samples": combat_samples,
    }

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"[perf-base] Wrote {out_path}")
    print(json.dumps(result["metrics"], indent=2))
    print(json.dumps(result["steady_combat_window"], indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
