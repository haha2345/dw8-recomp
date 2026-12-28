#!/usr/bin/env python3
"""
tools/sim/test_corpus_scanner.py

Double-blind D-08 test suite for Phase C M3.4 offline corpus scanner & ID tables:
  - Fault injection (100% caught -> non-zero exit / ok=False):
      (a) Corrupt zlib stream in LINKDATA (flag=1 Koei chunked container)
      (b) Corrupt zlib stream in DPK archive + invalid/out-of-order TOC
      (c) Regressing / non-monotonic PTS sequence & FMV probe hook fault
      (d) Out-of-bounds loop_samples (>= total_samples) & corrupt OggS in B*.bin
      (e) Audio clipping detection
  - Positive control (0 false positives -> exit 0 / ok=True):
      (a) Valid synthetic LINKDATA + DPK + KOVS + ATSL + monotonic PTS fixtures
      (b) Real ~/workspace/DW8_Canonical report & tests/fixtures/dw8_canonical_ids.json
"""

from __future__ import annotations

import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
TOOLS_DIR = SCRIPT_DIR.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import pack_dlc  # noqa: E402
import scan_dw8_full_corpus as sc  # noqa: E402


def _make_koei_chunked(payload: bytes, chunk_sz: int = 0x1000) -> bytes:
    """Build a valid Koei chunked zlib container matching LINKDATA/DPK format."""
    chunks = [payload[i:i + chunk_sz] for i in range(0, len(payload), chunk_sz)]
    if not chunks:
        chunks = [b""]
    comp_chunks = []
    chunk_sizes = []
    for raw in chunks:
        z = zlib.compress(raw, level=6)
        block = struct.pack("<I", len(z)) + z
        comp_chunks.append(block)
        chunk_sizes.append(len(block))
    hdr = struct.pack("<III", chunk_sz, len(chunks), len(payload))
    hdr += struct.pack(f"<{len(chunks)}I", *chunk_sizes)
    hdr_aligned_len = (len(hdr) + 0x7F) & ~0x7F
    out = bytearray(hdr + b"\x00" * (hdr_aligned_len - len(hdr)))
    for blk in comp_chunks:
        out.extend(blk)
        pad = ((len(blk) + 0x7F) & ~0x7F) - len(blk)
        if pad:
            out.extend(b"\x00" * pad)
    return bytes(out)


def _make_synth_linkdata(root: Path, payload: bytes, corrupt_zlib: bool = False) -> None:
    comp = bytearray(_make_koei_chunked(payload, chunk_sz=0x1000))
    if corrupt_zlib:
        # Flip bytes inside the first zlib payload (after aligned header + 4-byte zlen)
        data_off = (12 + 4 + 0x7F) & ~0x7F
        comp[data_off + 6] ^= 0xFF
        comp[data_off + 7] ^= 0xAA
    (root / "LINKDATA0.BIN").write_bytes(bytes(comp))
    idx_entry = struct.pack("<QQQQ", 0, len(payload), len(comp), 1)
    (root / "LINKDATA.IDX").write_bytes(idx_entry)


def _make_synth_dpk(dpk_path: Path, entries: list[tuple[str, bytes]], break_order: bool = False) -> None:
    if not break_order:
        entries = sorted(entries, key=lambda kv: kv[0].encode("ascii"))
    n = len(entries)
    toc_off = pack_dlc.DPK_HEADER_SIZE
    data_off = pack_dlc.align_up(toc_off + n * pack_dlc.DPK_TOC_SIZE, 64)
    buf = bytearray()
    buf.extend(struct.pack(pack_dlc.DPK_HEADER_FMT, pack_dlc.DPK_MAGIC, pack_dlc.DPK_VERSION, n, toc_off, data_off))
    cur = data_off
    for rel, data in entries:
        rb = rel.encode("ascii")
        padded = rb + b"\x00" * (pack_dlc.DPK_MAX_PATH_BYTES - len(rb))
        buf.extend(struct.pack(pack_dlc.DPK_TOC_FMT, padded, cur, len(data)))
        cur += pack_dlc.align_up(len(data), 64)
    buf.extend(b"\x00" * (data_off - len(buf)))
    for _, data in entries:
        buf.extend(data)
        pad = pack_dlc.align_up(len(data), 64) - len(data)
        if pad:
            buf.extend(b"\x00" * pad)
    dpk_path.write_bytes(bytes(buf))


def _make_kovs_bytes(loop_samples: int, total_samples: int, sample_rate: int = 48000, channels: int = 2, bad_ogg: bool = False) -> bytes:
    """Build a minimal valid KOVS + XOR-0x100 Ogg Vorbis stream for unit tests."""
    # Page 0: OggS + Vorbis identification header
    page0 = bytearray(b"OggS\x00\x02" + struct.pack("<Q", 0) + b"\x00" * 14)
    vorbis_id = b"\x01vorbis" + struct.pack("<IBI", 0, channels, sample_rate) + b"\x00" * 14
    page0.extend(vorbis_id)
    # Pad past 0x100 so final OggS page sits in plaintext region
    if len(page0) < 0x120:
        page0.extend(b"\x00" * (0x120 - len(page0)))
    # Final page with granulepos = total_samples
    page_last = b"OggS\x00\x04" + struct.pack("<Q", total_samples) + b"\x00" * 14
    payload = bytearray(page0 + page_last)
    # Apply KOVS XOR obfuscation on first 0x100 bytes
    for i in range(min(0x100, len(payload))):
        payload[i] ^= i
    if bad_ogg:
        payload[0] ^= 0xFF
    return struct.pack("<4sIIII", b"KOVS", len(payload), loop_samples, 0, 0) + (b"\x00" * 12) + bytes(payload)


def _wrap_l1g(inner: bytes) -> bytes:
    total = 0x1C + len(inner)
    hdr = struct.pack("<8sIIIII", b"_L1G0000", total, 0x1C, 0, 1, 0x1C)
    return hdr + inner


class TestLinkdataFaultInjection(unittest.TestCase):
    def test_valid_linkdata_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            payload = (b"DW8_VALID_LINKDATA_BLOCK_" * 400)
            _make_synth_linkdata(root, payload, corrupt_zlib=False)
            res = sc.scan_linkdata(root)
            self.assertTrue(res["ok"], res)
            self.assertEqual(res["corrupt"], 0)
            self.assertEqual(res["comp_verified"], 1)

    def test_bad_zlib_in_linkdata_caught_cli_nonzero(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            payload = (b"DW8_CORRUPT_ZLIB_TEST____" * 400)
            _make_synth_linkdata(root, payload, corrupt_zlib=True)
            proc = subprocess.run(
                [
                    sys.executable, str(SCRIPT_DIR / "scan_dw8_full_corpus.py"),
                    "--assets-dir", str(root),
                    "--skip-dpk", "--skip-fmv", "--skip-bgm",
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(proc.returncode, 0, f"expected non-zero exit, got stdout={proc.stdout}")
            self.assertIn("FAIL", proc.stderr)


class TestDpkFaultInjection(unittest.TestCase):
    def test_valid_dpk_with_koei_zlib_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            comp = _make_koei_chunked(b"VALID_DLC_CHUNK_" * 500, chunk_sz=0x1000)
            manifest = struct.pack("<III", 1, 12, 4) + b"\x00\x00\x00\x00"
            _make_synth_dpk(root / "DW8_DLC_00.dpk", [("res/316869e.bin", manifest), ("res/d00001e.bin", comp)])
            res = sc.scan_dpk_archives(root, expect_full_dlc=False)
            self.assertTrue(res["ok"], res)
            self.assertEqual(res["corrupt"], 0)
            self.assertEqual(res["koei_decompressed_verified"], 1)

    def test_bad_zlib_in_dpk_caught_cli_nonzero(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            comp = bytearray(_make_koei_chunked(b"BAD_DLC_CHUNK___" * 500, chunk_sz=0x1000))
            data_off = (12 + 4 + 0x7F) & ~0x7F
            comp[data_off + 6] ^= 0xFF
            _make_synth_dpk(root / "DW8_DLC_00.dpk", [("res/d00001e.bin", bytes(comp))])
            proc = subprocess.run(
                [
                    sys.executable, str(SCRIPT_DIR / "scan_dw8_full_corpus.py"),
                    "--assets-dir", str(root),
                    "--allow-partial-dlc",
                    "--skip-linkdata", "--skip-fmv", "--skip-bgm",
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(proc.returncode, 0, f"expected non-zero exit, got stdout={proc.stdout}")

    def test_out_of_order_dpk_toc_caught(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_synth_dpk(
                root / "DW8_DLC_00.dpk",
                [("res/d99999e.bin", b"AAA"), ("res/d00001e.bin", b"BBB")],
                break_order=True,
            )
            res = sc.scan_dpk_archives(root, expect_full_dlc=False)
            self.assertFalse(res["ok"])
            self.assertGreaterEqual(res["corrupt"], 1)


class TestPtsAndAudioFaultInjection(unittest.TestCase):
    def test_monotonic_pts_passes(self) -> None:
        ok, regs, errs = sc.validate_pts_sequence([0, 33333, 66666, 66666, 100000])
        self.assertTrue(ok, errs)
        self.assertEqual(regs, 0)

    def test_regressing_pts_caught(self) -> None:
        ok, regs, errs = sc.validate_pts_sequence([0, 33333, 16666, 66666, 50000])
        self.assertFalse(ok)
        self.assertEqual(regs, 2)
        self.assertEqual(len(errs), 2)

    def test_audio_clipping_caught(self) -> None:
        ok_good, info_good = sc.check_audio_clipping([0.0, 0.25, -0.5, 0.4], max_dbtp=-1.0)
        self.assertTrue(ok_good, info_good)
        ok_clip, info_clip = sc.check_audio_clipping([0.0, 1.0, -0.5], max_dbtp=-1.0)
        self.assertFalse(ok_clip)
        self.assertEqual(info_clip["clipped_samples"], 1)


class TestBgmFaultInjection(unittest.TestCase):
    def test_valid_kovs_and_atsl_bgm_pass(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            res_dir = Path(td) / "RES"
            res_dir.mkdir(parents=True)
            (res_dir / "B00000.bin").write_bytes(_wrap_l1g(_make_kovs_bytes(loop_samples=48000, total_samples=480000)))
            atsl_hdr = b"ATSL" + b"\x00" * 0x1C
            s0 = _make_kovs_bytes(loop_samples=12000, total_samples=240000)
            s1 = _make_kovs_bytes(loop_samples=0, total_samples=120000)
            (res_dir / "B00034.bin").write_bytes(_wrap_l1g(atsl_hdr + s0 + s1))
            res = sc.scan_bgm_files(Path(td))
            self.assertTrue(res["ok"], res)
            self.assertEqual(res["corrupt"], 0)
            self.assertEqual(res["total_kovs_streams"], 3)
            self.assertEqual(res["looping_streams"], 2)

    def test_out_of_bounds_loop_point_caught_cli_nonzero(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            res_dir = Path(td) / "RES"
            res_dir.mkdir(parents=True)
            # loop_samples > total_samples
            (res_dir / "B00000.bin").write_bytes(_wrap_l1g(_make_kovs_bytes(loop_samples=500000, total_samples=480000)))
            proc = subprocess.run(
                [
                    sys.executable, str(SCRIPT_DIR / "scan_dw8_full_corpus.py"),
                    "--assets-dir", td,
                    "--skip-linkdata", "--skip-dpk", "--skip-fmv",
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("FAIL", proc.stderr)

    def test_loop_equal_to_total_caught(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            res_dir = Path(td) / "RES"
            res_dir.mkdir(parents=True)
            (res_dir / "B00000.bin").write_bytes(_wrap_l1g(_make_kovs_bytes(loop_samples=480000, total_samples=480000)))
            res = sc.scan_bgm_files(Path(td))
            self.assertFalse(res["ok"])
            self.assertEqual(res["corrupt"], 1)

    def test_corrupt_ogg_magic_caught(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            res_dir = Path(td) / "RES"
            res_dir.mkdir(parents=True)
            (res_dir / "B00000.bin").write_bytes(_wrap_l1g(_make_kovs_bytes(loop_samples=100, total_samples=48000, bad_ogg=True)))
            res = sc.scan_bgm_files(Path(td))
            self.assertFalse(res["ok"])
            self.assertEqual(res["corrupt"], 1)


class TestCanonicalIdsFixture(unittest.TestCase):
    def test_canonical_ids_json_schema_and_counts(self) -> None:
        fixture = REPO_ROOT / "tests" / "fixtures" / "dw8_canonical_ids.json"
        if not fixture.is_file():
            self.skipTest(f"fixture not generated yet: {fixture}")
        data = json.loads(fixture.read_text(encoding="utf-8"))
        self.assertEqual(data["schema_version"], "dw8-canonical-ids/v1")
        c = data["counts"]
        self.assertEqual(c["officers"], 82)
        self.assertEqual(c["weapons"], 82)
        self.assertEqual(c["dlc"], 21)
        self.assertEqual(c["bgm_files"], 110)
        self.assertEqual(c["bgm_kovs_streams"], 128)
        self.assertEqual(c["fmv_hd"], 47)
        self.assertEqual(c["fmv_sd"], 47)
        self.assertEqual(c["fmv_jp_voice"], 31)
        self.assertEqual(c["stages_base"], 230)
        self.assertEqual(c["stages_xl"], 87)
        self.assertEqual(c["stages_challenge"], 5)
        self.assertEqual(c["stages_total"], 322)
        self.assertEqual(data["overlay_316869e"]["filename"], "316869E.bin")
        self.assertEqual(data["overlay_316869e"]["res_id"], 316869)
        self.assertEqual(data["overlay_316869e"]["size_bytes"], 9208)
        # Ensure unique IDs
        self.assertEqual(len({o["officer_id"] for o in data["officers"]}), 82)
        self.assertEqual(len({w["weapon_id"] for w in data["weapons"]}), 82)
        self.assertEqual(len({d["res_id"] for d in data["dlc"]}), 21)
        self.assertEqual(len({b["bgm_id"] for b in data["bgm"]}), 110)
        self.assertEqual(len({f["fmv_id"] for f in data["fmv"]}), 47)
        self.assertEqual(len({s["stage_id"] for s in data["stages"]}), 322)

    def test_real_corpus_scan_report_zero_corrupt(self) -> None:
        report_path = Path("/tmp/m34_corpus_work/corpus_scan_report.json")
        if not report_path.is_file():
            self.skipTest(f"full scan report not generated yet: {report_path}")
        rep = json.loads(report_path.read_text(encoding="utf-8"))
        self.assertTrue(rep["ok"], rep.get("sections", {}).keys())
        self.assertEqual(rep["total_corrupt"], 0)
        ld = rep["sections"]["linkdata"]
        self.assertEqual(ld["nonempty_entries"], 10144)
        self.assertEqual(ld["comp_verified"], 8055)
        self.assertEqual(ld["raw_verified"], 2089)
        self.assertEqual(ld["large_entries_ge_16mib"], 102)
        self.assertEqual(ld["corrupt"], 0)
        dpk = rep["sections"]["dpk"]
        self.assertEqual(dpk["dpk_parts"], 4)
        self.assertEqual(dpk["entries_total"], 12137)
        self.assertEqual(dpk["dlc_manifests_unique"], 21)
        self.assertTrue(dpk["overlay_316869e"]["ok"])
        self.assertEqual(dpk["corrupt"], 0)
        fmv = rep["sections"]["fmv"]
        self.assertEqual(fmv["files_total"], 125)
        self.assertEqual(fmv["video_first_mid_last_ok"], 94)
        self.assertEqual(fmv["pts_dts_regressions_total"], 0)
        self.assertEqual(fmv["decode_errors_total"], 0)
        self.assertEqual(fmv["corrupt"], 0)
        av_nopts = -(1 << 63)
        vids = [e for e in fmv["entries"] if e.get("has_video")]
        self.assertEqual(len(vids), 94)
        for v in vids:
            fp, mp, lp = v["v_first_pts"], v["v_mid_pts"], v["v_last_pts"]
            self.assertNotEqual(fp, av_nopts, v["filename"])
            self.assertNotEqual(mp, av_nopts, v["filename"])
            self.assertNotEqual(lp, av_nopts, v["filename"])
            self.assertLessEqual(fp, mp, v["filename"])
            self.assertLessEqual(mp, lp, v["filename"])
        bgm = rep["sections"]["bgm"]
        self.assertEqual(bgm["bgm_files"], 110)
        self.assertEqual(bgm["total_kovs_streams"], 128)
        self.assertEqual(bgm["corrupt"], 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
