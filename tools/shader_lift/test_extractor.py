#!/usr/bin/env python3
"""Double-blind unit & fault-injection tests for extract_dw8_shaders.py (Phase B M2.3)."""

from __future__ import annotations

import hashlib
import json
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

_SCRIPT_DIR = Path(__file__).resolve().parent
_TOOLS_DIR = _SCRIPT_DIR.parent
for p in (str(_SCRIPT_DIR), str(_TOOLS_DIR)):
    if p not in sys.path:
        sys.path.insert(0, p)

import extract_dw8_shaders as ex  # noqa: E402
import pack_dlc  # noqa: E402


def _dcl_op(usage: int, idx: int, dst_reg: int) -> bytes:
    """Build a valid SM3 DCL input/output instruction (3 DWORDs)."""
    op_tok = (2 << 24) | 0x001F  # OP_DCL, dw_cnt=2
    usage_tok = 0x80000000 | (usage & 0xF) | ((idx & 0xF) << 16)
    dst_tok = 0x80000000 | dst_reg | (0xF << 16)
    return struct.pack("<III", op_tok, usage_tok, dst_tok)


def _mov_op(dst_type: int, dst_num: int, src_type: int, src_num: int) -> bytes:
    """Build a valid SM3 MOV dst, src instruction (3 DWORDs)."""
    op_tok = (2 << 24) | 0x0001  # OP_MOV, dw_cnt=2

    def _reg(rtype: int, rnum: int, is_dst: bool) -> int:
        hi = (rtype >> 3) & 0x3
        lo = rtype & 0x7
        tok = 0x80000000 | (lo << 28) | (hi << 11) | (rnum & 0x7FF)
        if is_dst:
            tok |= 0xF << 16
        else:
            tok |= 0xE4 << 16
        return tok

    return struct.pack("<III", op_tok, _reg(dst_type, dst_num, True), _reg(src_type, src_num, False))


def _comment_ctab(payload: bytes) -> bytes:
    """Wrap a CTAB payload in an SM3 comment token."""
    pad = (-len(payload)) % 4
    body = payload + b"\x00" * pad
    dw_cnt = len(body) // 4
    return struct.pack("<I", (dw_cnt << 16) | 0xFFFE) + body


def build_valid_sm3_shader(is_ps: bool, extra_movs: int = 1, ctab_pad_bytes: int = 0) -> bytes:
    """Construct a minimal structurally valid SM3 VS or PS bytecode blob."""
    ver = 0xFFFF0300 if is_ps else 0xFFFE0300
    parts = [struct.pack("<I", ver)]
    if ctab_pad_bytes > 0:
        parts.append(_comment_ctab(b"CTAB" + b"\x00" * ctab_pad_bytes))
    else:
        parts.append(_comment_ctab(b"CTAB\x1c\x00\x00\x00"))
    # DCL v0 (INPUT type=1)
    parts.append(_dcl_op(0, 0, (1 << 28)))
    # DCL o0 (OUTPUT type=3 for VS, COLOROUT type=8 for PS)
    if is_ps:
        for _ in range(extra_movs):
            parts.append(_mov_op(8, 0, 1, 0))  # mov oC0, v0
    else:
        parts.append(_dcl_op(0, 0, (3 << 28)))
        for _ in range(extra_movs):
            parts.append(_mov_op(3, 0, 1, 0))  # mov o0, v0
    parts.append(struct.pack("<I", 0x0000FFFF))
    return b"".join(parts)


def build_koei_chunked(payload: bytes, chunk_sz: int = 65536, corrupt_chunk_idx: int = -1) -> bytes:
    """Pack `payload` into a valid Koei chunked zlib archive, optionally corrupting one chunk."""
    chunks = [payload[i:i + chunk_sz] for i in range(0, len(payload), chunk_sz)]
    if not chunks:
        chunks = [b""]
    num_chunks = len(chunks)
    comp_blocks = []
    chunk_sizes = []
    for ci, ch in enumerate(chunks):
        zdata = zlib.compress(ch)
        if ci == corrupt_chunk_idx:
            zdata = b"\x78\x9c\xFF\xFF\x00\x00\xDE\xAD\xBE\xEF"
        rec_len = 4 + len(zdata)
        padded_len = (rec_len + 0x7F) & ~0x7F
        blk = struct.pack("<I", len(zdata)) + zdata + b"\x00" * (padded_len - rec_len)
        comp_blocks.append(blk)
        chunk_sizes.append(rec_len)
    hdr = struct.pack("<III", chunk_sz, num_chunks, len(payload))
    tbl = struct.pack(f"<{num_chunks}I", *chunk_sizes)
    hdr_block = hdr + tbl
    hdr_pad = ((len(hdr_block) + 0x7F) & ~0x7F) - len(hdr_block)
    return hdr_block + (b"\x00" * hdr_pad) + b"".join(comp_blocks)


class TestExtractorDoubleBlind(unittest.TestCase):
    # --- Fault Injection Tests ---

    def test_fault_false_positive_magic_noise_rejected(self) -> None:
        noise = (
            b"\xAA" * 32
            + struct.pack("<I", 0xFFFE0300) + b"\xDE\xAD\xBE\xEF\x12\x34\x56\x78\x9A\xBC\xDE\xF0"
            + b"\xBB" * 32
            + struct.pack("<I", 0xFFFF0300) + struct.pack("<III", 0x020000FF, 0x80000000, 0x0000FFFF)
            + b"\xCC" * 32
            + struct.pack("<I", 0xFFFF0300) + struct.pack("<II", 0x02000001, 0x00000000)  # missing bit31
            + b"\xDD" * 32
        )
        found: dict = {}
        stats = ex.new_stats()
        ex.scan_buffer_for_shaders(noise, "noise.bin", found, stats=stats)
        self.assertEqual(len(found), 0)
        self.assertGreaterEqual(int(stats["false_positives_rejected"]), 3)

    def test_fault_truncated_shader_without_end_rejected(self) -> None:
        valid_ps = build_valid_sm3_shader(is_ps=True, extra_movs=2)
        truncated = valid_ps[:-4]  # strip 0x0000FFFF END token
        found: dict = {}
        stats = ex.new_stats()
        ex.scan_buffer_for_shaders(truncated, "trunc.ps3", found, stats=stats)
        self.assertEqual(len(found), 0)
        self.assertGreaterEqual(int(stats["false_positives_rejected"]), 1)
        self.assertGreaterEqual(int(stats["truncated_rejected"]), 1)

    def test_fault_corrupt_zlib_chunk_handled_cleanly(self) -> None:
        good_vs = build_valid_sm3_shader(is_ps=False, extra_movs=2)
        good_ps = build_valid_sm3_shader(is_ps=True, extra_movs=2)
        # Chunk 0 has valid VS; chunk 1 is corrupted zlib
        payload = good_vs + (b"\x00" * 70000) + good_ps
        archive = build_koei_chunked(payload, chunk_sz=65536, corrupt_chunk_idx=1)
        with tempfile.TemporaryDirectory(prefix="dw8_ex_corrupt_z_") as tmp:
            res_dir = Path(tmp) / "RES"
            res_dir.mkdir()
            f_path = res_dir / "D90001T.bin"
            f_path.write_bytes(archive)
            found: dict = {}
            stats = ex.new_stats()
            ex.scan_dpks_and_extra_dirs(Path(tmp), found, stats)
            self.assertGreaterEqual(int(stats["corrupt_chunks"]), 1)
            self.assertEqual(int(stats["loose_koei_decompressed"]), 1)
            # Chunk 0's shader should still survive cleanly without crashing
            self.assertIn(hashlib.sha256(good_vs).hexdigest(), found)

    def test_fault_corrupt_dpk_header_rejected(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_ex_bad_dpk_") as tmp:
            bad_dpk = Path(tmp) / "DW8_DLC_00.dpk"
            # Bad magic
            bad_dpk.write_bytes(struct.pack(pack_dlc.DPK_HEADER_FMT, b"BADMAGIC", 1, 0, 32, 64) + b"\x00" * 64)
            found: dict = {}
            stats = ex.new_stats()
            ok = ex.scan_dpk_file(bad_dpk, found, stats)
            self.assertFalse(ok)
            self.assertEqual(len(stats["dpk_errors"]), 1)
            self.assertEqual(len(found), 0)

            # Valid magic, bad version
            bad_dpk2 = Path(tmp) / "DW8_DLC_01.dpk"
            bad_dpk2.write_bytes(struct.pack(pack_dlc.DPK_HEADER_FMT, pack_dlc.DPK_MAGIC, 99, 0, 32, 64) + b"\x00" * 64)
            ok2 = ex.scan_dpk_file(bad_dpk2, found, stats)
            self.assertFalse(ok2)
            self.assertEqual(len(stats["dpk_errors"]), 2)

            # Valid magic/version, out-of-bounds data_offset
            bad_dpk3 = Path(tmp) / "DW8_DLC_02.dpk"
            bad_dpk3.write_bytes(struct.pack(pack_dlc.DPK_HEADER_FMT, pack_dlc.DPK_MAGIC, 1, 1, 32, 128))
            ok3 = ex.scan_dpk_file(bad_dpk3, found, stats)
            self.assertFalse(ok3)
            self.assertEqual(len(stats["dpk_errors"]), 3)

    # --- Positive Control Tests ---

    def test_positive_streaming_shader_straddling_64k_boundary(self) -> None:
        shader = build_valid_sm3_shader(is_ps=True, extra_movs=4, ctab_pad_bytes=200)
        sha = hashlib.sha256(shader).hexdigest()
        # Place the shader so half lies before the 64 KiB chunk boundary and half after
        split_at = len(shader) // 2
        chunk0 = (b"\x11" * (65536 - split_at)) + shader[:split_at]
        chunk1 = shader[split_at:] + (b"\x22" * 4096)
        self.assertEqual(len(chunk0), 65536)

        found: dict = {}
        stats = ex.new_stats()
        scanner = ex.SlidingShaderScanner("LINKDATA2.BIN", "42", "LINKDATA2[42]", found, stats)
        scanner.feed(chunk0)
        self.assertEqual(len(found), 0)  # incomplete at boundary
        self.assertEqual(int(stats["false_positives_rejected"]), 0)  # must NOT be falsely rejected
        scanner.feed(chunk1)
        scanner.finish()

        self.assertIn(sha, found)
        self.assertEqual(found[sha]["blob"], shader)
        self.assertEqual(found[sha]["container"], "LINKDATA2.BIN")
        self.assertEqual(found[sha]["entry"], "42")
        self.assertEqual(found[sha]["offset"], 65536 - split_at)
        self.assertEqual(int(stats["false_positives_rejected"]), 0)

    def test_positive_streaming_magic_split_across_boundary(self) -> None:
        shader = build_valid_sm3_shader(is_ps=False, extra_movs=3)
        sha = hashlib.sha256(shader).hexdigest()
        # Split directly inside the 4-byte 0xFFFE0300 magic header
        chunk0 = (b"\x33" * 65534) + shader[:2]
        chunk1 = shader[2:] + (b"\x44" * 1024)

        found: dict = {}
        stats = ex.new_stats()
        scanner = ex.SlidingShaderScanner("LINKDATA3.BIN", "7", "LINKDATA3[7]", found, stats)
        scanner.feed(chunk0)
        scanner.feed(chunk1)
        scanner.finish()

        self.assertIn(sha, found)
        self.assertEqual(found[sha]["blob"], shader)
        self.assertEqual(found[sha]["offset"], 65534)
        self.assertEqual(int(stats["false_positives_rejected"]), 0)

    def test_positive_koei_chunked_res_dlc_with_provenance(self) -> None:
        vs = build_valid_sm3_shader(is_ps=False, extra_movs=2)
        ps = build_valid_sm3_shader(is_ps=True, extra_movs=3)
        vs_off = 256
        ps_off = 65536 - 40  # straddles Koei 64 KiB chunk boundary inside RES/DLC!
        payload = bytearray(70000)
        payload[vs_off:vs_off + len(vs)] = vs
        payload[ps_off:ps_off + len(ps)] = ps
        koei_blob = build_koei_chunked(bytes(payload), chunk_sz=65536)

        with tempfile.TemporaryDirectory(prefix="dw8_ex_res_") as tmp:
            res_dir = Path(tmp) / "RES"
            res_dir.mkdir()
            (res_dir / "D12345T.bin").write_bytes(koei_blob)

            found: dict = {}
            stats = ex.new_stats()
            ex.scan_dpks_and_extra_dirs(Path(tmp), found, stats)
            self.assertEqual(int(stats["loose_koei_decompressed"]), 1)
            self.assertEqual(int(stats["corrupt_chunks"]), 0)

            vs_sha = hashlib.sha256(vs).hexdigest()
            ps_sha = hashlib.sha256(ps).hexdigest()
            self.assertIn(vs_sha, found)
            self.assertIn(ps_sha, found)
            self.assertEqual(found[vs_sha]["container"], "RES/D12345T.bin")
            self.assertEqual(found[vs_sha]["offset"], vs_off)
            self.assertEqual(found[ps_sha]["container"], "RES/D12345T.bin")
            self.assertEqual(found[ps_sha]["offset"], ps_off)

    def test_positive_synthetic_dpk_archive_with_provenance(self) -> None:
        vs = build_valid_sm3_shader(is_ps=False, extra_movs=2)
        ps = build_valid_sm3_shader(is_ps=True, extra_movs=2)
        koei_ps = build_koei_chunked(b"\x00" * 512 + ps + b"\x00" * 512, chunk_sz=65536)
        raw_vs = b"\x00" * 128 + vs + b"\x00" * 128

        with tempfile.TemporaryDirectory(prefix="dw8_ex_dpk_") as tmp:
            root = Path(tmp)
            src = root / "src"
            (src / "RES").mkdir(parents=True)
            (src / "RES" / "D00001T.bin").write_bytes(raw_vs)
            (src / "RES" / "D00002T.bin").write_bytes(koei_ps)

            entries = pack_dlc.collect_dlc_entries(src)
            dpk_path = root / "DW8_DLC_00.dpk"
            pack_dlc.write_dpk_part(dpk_path, entries)
            cnt, _ = pack_dlc.verify_dpk_file(dpk_path, src_dir=src)
            self.assertEqual(cnt, 2)

            found: dict = {}
            stats = ex.new_stats()
            ok = ex.scan_dpk_file(dpk_path, found, stats)
            self.assertTrue(ok)
            self.assertEqual(int(stats["dpk_archives_scanned"]), 1)
            self.assertEqual(int(stats["dpk_entries_scanned"]), 2)
            self.assertEqual(int(stats["dpk_koei_decompressed"]), 1)
            self.assertEqual(len(stats["dpk_errors"]), 0)

            vs_sha = hashlib.sha256(vs).hexdigest()
            ps_sha = hashlib.sha256(ps).hexdigest()
            self.assertIn(vs_sha, found)
            self.assertIn(ps_sha, found)
            self.assertEqual(found[vs_sha]["container"], "DW8_DLC_00.dpk")
            self.assertEqual(found[vs_sha]["entry"], "res/d00001t.bin")
            self.assertEqual(found[vs_sha]["offset"], 128)
            self.assertEqual(found[ps_sha]["container"], "DW8_DLC_00.dpk")
            self.assertEqual(found[ps_sha]["entry"], "res/d00002t.bin")
            self.assertEqual(found[ps_sha]["offset"], 512)

            manifest, vs_cnt, ps_cnt = ex.build_manifest(found, stats)
            self.assertEqual(vs_cnt, 1)
            self.assertEqual(ps_cnt, 1)
            self.assertEqual(manifest["total"], 2)
            self.assertIn("false_positives_rejected", manifest)
            self.assertIn("peak_rss_mib", manifest)
            # Ensure JSON serializable
            json.dumps(manifest)

    def test_positive_synthetic_large_linkdata_streaming(self) -> None:
        ps = build_valid_sm3_shader(is_ps=True, extra_movs=2)
        # Create a 17 MiB (>16 MiB) Koei chunked entry with shader past the 16 MiB mark
        payload = bytearray(17 * 1024 * 1024)
        shader_off = 16 * 1024 * 1024 + 65536 - 16
        payload[shader_off:shader_off + len(ps)] = ps
        koei_blob = build_koei_chunked(bytes(payload), chunk_sz=1024 * 1024)

        with tempfile.TemporaryDirectory(prefix="dw8_ex_ld_") as tmp:
            root = Path(tmp)
            (root / "LINKDATA0.BIN").write_bytes(koei_blob)
            idx_rec = struct.pack("<QQQQ", 0, len(payload), len(koei_blob), 1)
            (root / "LINKDATA.IDX").write_bytes(idx_rec)

            found: dict = {}
            stats = ex.new_stats()
            ex.scan_linkdata(root, found, stats, max_entry_mb=0)
            self.assertEqual(int(stats["linkdata_skipped"]), 0)
            self.assertEqual(int(stats["linkdata_large_entries_scanned"]), 1)
            self.assertEqual(int(stats["corrupt_chunks"]), 0)
            ps_sha = hashlib.sha256(ps).hexdigest()
            self.assertIn(ps_sha, found)
            self.assertEqual(found[ps_sha]["offset"], shader_off)
            self.assertEqual(found[ps_sha]["container"], "LINKDATA0.BIN")
            self.assertEqual(found[ps_sha]["entry"], "0")

    def test_positive_koei_uncompressed_trailing_chunk(self) -> None:
        ps = build_valid_sm3_shader(is_ps=True, extra_movs=2)
        chunk0_raw = b"\x00" * 65536
        # Last chunk stored raw (no 4-byte zlen prefix) because cs == expected_uncomp
        chunk1_raw = b"\xAA" * 32 + ps + b"\xBB" * 32
        z0 = zlib.compress(chunk0_raw)
        rec0_len = 4 + len(z0)
        pad0 = ((rec0_len + 0x7F) & ~0x7F) - rec0_len
        blk0 = struct.pack("<I", len(z0)) + z0 + b"\x00" * pad0
        rec1_len = len(chunk1_raw)
        pad1 = ((rec1_len + 0x7F) & ~0x7F) - rec1_len
        blk1 = chunk1_raw + b"\x00" * pad1
        total_dsz = len(chunk0_raw) + len(chunk1_raw)
        hdr = struct.pack("<III", 65536, 2, total_dsz) + struct.pack("<II", rec0_len, rec1_len)
        hdr_pad = ((len(hdr) + 0x7F) & ~0x7F) - len(hdr)
        koei_blob = hdr + b"\x00" * hdr_pad + blk0 + blk1

        with tempfile.TemporaryDirectory(prefix="dw8_ex_rawtail_") as tmp:
            root = Path(tmp)
            (root / "LINKDATA0.BIN").write_bytes(koei_blob)
            (root / "LINKDATA.IDX").write_bytes(struct.pack("<QQQQ", 0, total_dsz, len(koei_blob), 1))
            found: dict = {}
            stats = ex.new_stats()
            ex.scan_linkdata(root, found, stats, max_entry_mb=0)
            self.assertEqual(int(stats["corrupt_chunks"]), 0)
            self.assertEqual(int(stats["linkdata_skipped"]), 0)
            ps_sha = hashlib.sha256(ps).hexdigest()
            self.assertIn(ps_sha, found)
            self.assertEqual(found[ps_sha]["offset"], 65536 + 32)


if __name__ == "__main__":
    unittest.main(verbosity=2)
