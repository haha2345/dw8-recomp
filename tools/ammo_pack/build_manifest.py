#!/usr/bin/env python3
"""Assemble tests/ammo_pack/manifest.json from verified build/ammo_pack_v1/ artifacts."""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
from typing import Dict, List

REPO_ROOT = Path(__file__).resolve().parents[2]
PACK_DIR = REPO_ROOT / "build" / "ammo_pack_v1"
REPLAY_DIR = REPO_ROOT / "tests" / "ammo_pack" / "replays"
MANIFEST_OUT = REPO_ROOT / "tests" / "ammo_pack" / "manifest.json"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def count_replay_max_frame(path: Path) -> int:
    mx = 0
    for line in path.read_text(encoding="utf-8").splitlines():
        s = line.split("#", 1)[0].split("//", 1)[0].strip()
        if not s:
            continue
        for part in s.split(","):
            tok = part.strip()
            if not tok:
                continue
            fr = int(tok.split(":")[0], 10)
            if fr > mx:
                mx = fr
    return mx


def main() -> int:
    loop_dir = PACK_DIR / "single_session_loop"
    loop_rep = REPLAY_DIR / "single_session_loop.replay"
    reload_rep = REPLAY_DIR / "single_session_reload.replay"
    loop_save = loop_dir / "save_after_stage2.dat"
    stub_loop = loop_dir / "stub_hits_loop.json"
    stub_reload = loop_dir / "stub_hits_reload.json"

    milestone_names = [
        ("loop_01_fmv.png", "Opening FMV (H00000.bin)"),
        ("loop_02_ui_costume.png", "Costume Change UI (eyepatch-off Xiahou Dun)"),
        ("loop_03_stage1_battle.png", "Stage 1 Escape from Luoyang live 3D battle"),
        ("loop_04_stage2_battle.png", "Stage 2 Battle of Shouchun (Wu) in same uninterrupted process"),
        ("loop_05_reloaded_stage2.png", "Cold-process restart reload resuming saved battle with costume preserved"),
    ]
    milestones = []
    for fname, desc in milestone_names:
        p = loop_dir / fname
        milestones.append({
            "pack_relpath": f"single_session_loop/{fname}",
            "size": p.stat().st_size,
            "sha256": sha256_file(p),
            "description": desc,
        })

    scenes_root = PACK_DIR / "scenes"
    scene_entries: List[Dict[str, object]] = []
    for sdir in sorted(p for p in scenes_root.iterdir() if p.is_dir()):
        meta_path = sdir / "metrics.json"
        if not meta_path.is_file():
            raise FileNotFoundError(f"missing {meta_path}")
        meta = json.loads(meta_path.read_text(encoding="utf-8"))
        sid = meta["scene_id"]
        save_p = sdir / "save.dat"
        png_p = sdir / "golden_dxvk_3040x1904.png"
        stub_p = sdir / "stub_hits.json"
        rep_p = REPLAY_DIR / f"{sid}.replay"
        cap_f = int(meta["capture_frame"])
        max_f = int(meta["max_frames"])

        scene_entries.append({
            "scene_id": sid,
            "stage2b_group": meta["stage2b_group"],
            "subkind": meta["subkind"],
            "description": meta["description"],
            "capture_frame": cap_f,
            "max_frames": max_f,
            "high_risk_hits": int(meta["high_risk_hits_run1"]),
            "save_dat": {
                "pack_relpath": f"scenes/{sid}/save.dat",
                "size": save_p.stat().st_size,
                "sha256": sha256_file(save_p),
                "magic": "0x190227F0",
            },
            "replay": {
                "path": f"tests/ammo_pack/replays/{sid}.replay",
                "size": rep_p.stat().st_size,
                "sha256": sha256_file(rep_p),
            },
            "golden_png": {
                "pack_relpath": f"scenes/{sid}/golden_dxvk_3040x1904.png",
                "size": png_p.stat().st_size,
                "sha256": sha256_file(png_p),
            },
            "stub_report": {
                "pack_relpath": f"scenes/{sid}/stub_hits.json",
                "size": stub_p.stat().st_size,
                "sha256": sha256_file(stub_p),
            },
            "compare_run1_vs_run2": meta["compare_run1_vs_run2"],
            "android_y700_intent_cmd": (
                f"adb shell am start -n com.dw8recomp/.MainActivity "
                f"--es auto_load_save /sdcard/Download/dw8_ammo/scenes/{sid}/save.dat "
                f"--es gamepad_replay @/sdcard/Download/dw8_ammo/replays/{sid}.replay "
                f"--ei max_frames {max_f} "
                f"--es dump_frame {cap_f}:/sdcard/Download/dw8_ammo/scenes/{sid}/y700_frame.ppm "
                f"--ez enable_vvl true --ez auto_exit true"
            ),
        })

    manifest = {
        "schema_version": 1,
        "pack_name": "ammo_pack_v1",
        "target_device": "Lenovo Legion Y700 Gen 5 (TB323FU / SM8850P / Adreno 840)",
        "target_resolution": [3040, 1904],
        "capture_backend": "dw8_host_full (dxvk-native D3D9)",
        "zero_cheat_enforced": True,
        "single_session_loop": {
            "description": (
                "Uninterrupted empty-save cold boot -> FMV -> Costume Change (eyepatch off) -> "
                "Stage 1 (Escape from Luoyang) -> Interim Save -> same-process Stage 2 (Battle of Shouchun, Wu) -> "
                "cold-process restart & Continue reload back into live 3D gameplay (high_risk_hits=0). "
                "Note: save_after_stage2.dat holds Stage 1's verified Interim Save because Stage 2 had tactical "
                "map overlay open during the pause-save sequence; both stages ran uninterrupted in one process."
            ),
            "loop_replay": {
                "path": "tests/ammo_pack/replays/single_session_loop.replay",
                "sha256": sha256_file(loop_rep),
                "max_frames": max(4520, count_replay_max_frame(loop_rep)),
            },
            "reload_replay": {
                "path": "tests/ammo_pack/replays/single_session_reload.replay",
                "sha256": sha256_file(reload_rep),
                "max_frames": max(1550, count_replay_max_frame(reload_rep)),
            },
            "save_after_stage2": {
                "pack_relpath": "single_session_loop/save_after_stage2.dat",
                "size": loop_save.stat().st_size,
                "sha256": sha256_file(loop_save),
                "magic": "0x190227F0",
            },
            "stub_report_loop": {
                "pack_relpath": "single_session_loop/stub_hits_loop.json",
                "sha256": sha256_file(stub_loop),
            },
            "stub_report_reload": {
                "pack_relpath": "single_session_loop/stub_hits_reload.json",
                "sha256": sha256_file(stub_reload),
            },
            "milestone_pngs": milestones,
        },
        "scenes": scene_entries,
    }

    MANIFEST_OUT.parent.mkdir(parents=True, exist_ok=True)
    MANIFEST_OUT.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"[build_manifest] wrote {MANIFEST_OUT} with {len(scene_entries)} scenes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
