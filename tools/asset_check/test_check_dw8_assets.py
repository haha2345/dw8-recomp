#!/usr/bin/env python3
"""Unit, fault-injection, and positive-control tests for M1b.2 asset case/collision scanning."""
import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import List, Optional, Sequence, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
TOOLS_DIR = SCRIPT_DIR.parent
sys.path.insert(0, str(SCRIPT_DIR))
sys.path.insert(0, str(TOOLS_DIR))

import check_dw8_assets  # noqa: E402
import pack_dlc  # noqa: E402
import verify_dw8_assets  # noqa: E402

DPK_MAGIC = check_dw8_assets.DPK_MAGIC
DPK_HEADER_FMT = check_dw8_assets.DPK_HEADER_FMT
DPK_HEADER_SIZE = check_dw8_assets.DPK_HEADER_SIZE
DPK_TOC_FMT = check_dw8_assets.DPK_TOC_FMT
DPK_TOC_SIZE = check_dw8_assets.DPK_TOC_SIZE


def align_up(value: int, align: int = 64) -> int:
    return (value + align - 1) & ~(align - 1)


def pad_rel(raw: bytes) -> bytes:
    if len(raw) > 48:
        raise ValueError(f"raw rel exceeds 48 bytes: {raw!r}")
    return raw + b"\x00" * (48 - len(raw))


def write_custom_dpk(
    path: Path,
    entries: Sequence[Tuple[bytes, Optional[int], Optional[int], bytes]],
    magic: bytes = DPK_MAGIC,
    version: int = 1,
    toc_offset: int = DPK_HEADER_SIZE,
    data_offset: Optional[int] = None,
    raw_override: Optional[bytes] = None,
) -> Path:
    if raw_override is not None:
        path.write_bytes(raw_override)
        return path

    count = len(entries)
    if data_offset is None:
        data_offset = align_up(DPK_HEADER_SIZE + count * DPK_TOC_SIZE, 64)

    toc_records: List[Tuple[bytes, int, int]] = []
    payload_chunks: List[Tuple[int, bytes]] = []
    cur_off = data_offset

    for raw_rel, opt_off, opt_sz, payload in entries:
        off = cur_off if opt_off is None else opt_off
        sz = len(payload) if opt_sz is None else opt_sz
        toc_records.append((pad_rel(raw_rel), off, sz))
        if opt_off is None and payload:
            payload_chunks.append((off, payload))
            cur_off += align_up(len(payload), 64)
        elif payload and opt_off is not None and opt_off >= data_offset:
            payload_chunks.append((opt_off, payload))

    buf_end = max([data_offset, cur_off] + [off + len(p) for off, p in payload_chunks])
    buf = bytearray(buf_end)
    struct.pack_into(DPK_HEADER_FMT, buf, 0, magic, version, count, toc_offset, data_offset)
    for i, (rel48, off, sz) in enumerate(toc_records):
        struct.pack_into(DPK_TOC_FMT, buf, DPK_HEADER_SIZE + i * DPK_TOC_SIZE, rel48, off, sz)
    for off, p in payload_chunks:
        if off + len(p) <= len(buf):
            buf[off : off + len(p)] = p

    path.write_bytes(buf)
    return path


def is_case_sensitive_fs(root: Path) -> bool:
    a = root / "_CaseProbe_A"
    b = root / "_caseprobe_a"
    a.write_text("1", encoding="utf-8")
    if b.exists():
        a.unlink()
        return False
    a.unlink()
    return True


class TestAssetCaseAndCollisions(unittest.TestCase):
    def test_positive_control_clean_tree_and_multipart_dpk(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_clean_") as tmp:
            root = Path(tmp)
            (root / "RES").mkdir()
            (root / "RES_EMP").mkdir()
            (root / "Launch.exe").write_bytes(b"exe")
            (root / "RES" / "H00000.bin").write_bytes(b"hd")
            (root / "RES" / "B00000.bin").write_bytes(b"bgm")
            (root / "RES_EMP" / "M00001.bin").write_bytes(b"sd")
            (root / "dw8_host_full_d3d9.log").write_text("scratch", encoding="utf-8")

            # Transient top-level dirs MUST be skipped even if they hold colliding names.
            for skip_dir in ("build", "dw8_save", "{PREWARM_SAVE_DIR}", ".git"):
                d = root / skip_dir
                d.mkdir()
                (d / "Item").write_bytes(b"1")
                if is_case_sensitive_fs(root):
                    (d / "item").write_bytes(b"2")

            write_custom_dpk(
                root / "DW8_DLC_00.dpk",
                [
                    (b"res/300001e.bin", None, None, b"A" * 100),
                    (b"res/d00000e.bin", None, None, b"B" * 64),
                ],
            )
            write_custom_dpk(
                root / "DW8_DLC_01.dpk",
                [
                    (b"res_emp/300002e.bin", None, None, b"C" * 50),
                    (b"res_emp/d14690t.bin", None, None, b"D" * 129),
                ],
            )

            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
            self.assertEqual(errors, [])
            self.assertEqual(case_scan["loose_dirs_scanned"], 2)
            # 4 regular files + 1 root .log + 2 root .dpk archives (excluded from shadow map, still scanned)
            self.assertEqual(case_scan["loose_files_scanned"], 7)
            self.assertEqual(case_scan["dpk_parts_scanned"], 2)
            self.assertEqual(case_scan["dpk_entries_scanned"], 4)
            self.assertEqual(case_scan["loose_dpk_identical_mirrors"], 0)
            for key in check_dw8_assets.ERROR_CLASSES:
                self.assertEqual(case_scan[key], 0, f"Expected 0 for {key}")

    def test_fault_loose_case_collision_and_dpk_filename(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_loose_col_") as tmp:
            root = Path(tmp)
            if not is_case_sensitive_fs(root):
                self.skipTest("Filesystem is case-insensitive")

            (root / "RES").mkdir()
            (root / "res").mkdir()
            (root / "RES" / "d99999.bin").write_bytes(b"1")
            (root / "RES" / "D99999.bin").write_bytes(b"2")
            (root / "Launch.exe").write_bytes(b"1")
            (root / "launch.exe").write_bytes(b"2")
            write_custom_dpk(root / "DW8_DLC_00.dpk", [(b"res/d00001e.bin", None, None, b"x" * 16)])
            write_custom_dpk(root / "dw8_dlc_00.dpk", [(b"res/d00002e.bin", None, None, b"y" * 16)])

            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
            self.assertGreaterEqual(case_scan["loose_case_collisions"], 4)
            self.assertEqual(case_scan["dpk_filename_noncanonical"], 1)
            self.assertTrue(any("LOOSE_CASE_COLLISION" in e for e in errors))
            self.assertTrue(any("DPK_FILENAME_NONCANONICAL" in e for e in errors))

    def test_fault_loose_bad_path_char(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_badchar_") as tmp:
            root = Path(tmp)
            if sys.platform == "win32":
                self.skipTest("POSIX filename test")
            (root / "RES").mkdir()
            (root / "RES" / "caf\u00e9.bin").write_bytes(b"1")
            (root / "RES" / "bad\\name.bin").write_bytes(b"2")
            (root / "RES" / "ctrl\x01.bin").write_bytes(b"3")

            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
            self.assertEqual(case_scan["loose_bad_path_chars"], 3)
            self.assertTrue(any("LOOSE_BAD_PATH_CHAR" in e for e in errors))

    def test_fault_dpk_toc_noncanonical(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_toc_nc_") as tmp:
            root = Path(tmp)
            missing_nul = b"res/d00003e.bin" + b"a" * (48 - len(b"res/d00003e.bin"))
            trailing_garbage = b"res/d00004e.bin\x00X" + b"\x00" * (48 - 17)
            write_custom_dpk(
                root / "DW8_DLC_00.dpk",
                [
                    (b"res//d00002e.bin", None, None, b"2" * 16),
                    (b"res/D00000E.bin", None, None, b"0" * 16),
                    (missing_nul, None, None, b"3" * 16),
                    (trailing_garbage, None, None, b"4" * 16),
                    (b"res\\d00001e.bin", None, None, b"1" * 16),
                ],
            )
            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
            self.assertEqual(case_scan["dpk_toc_noncanonical"], 5)
            nc_errors = [e for e in errors if e.startswith("DPK_TOC_NONCANONICAL")]
            self.assertTrue(any("double_slash" in e for e in nc_errors))
            self.assertTrue(any("uppercase_ascii" in e for e in nc_errors))
            self.assertTrue(any("missing_nul" in e for e in nc_errors))
            self.assertTrue(any("nonzero_after_nul" in e for e in nc_errors))
            self.assertTrue(any("backslash" in e for e in nc_errors))

    def test_fault_dpk_toc_unsorted(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_unsorted_") as tmp:
            root = Path(tmp)
            write_custom_dpk(
                root / "DW8_DLC_00.dpk",
                [
                    (b"res/d00002e.bin", None, None, b"2" * 16),
                    (b"res/d00001e.bin", None, None, b"1" * 16),
                ],
            )
            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
            self.assertEqual(case_scan["dpk_toc_unsorted"], 1)
            self.assertTrue(any("DPK_TOC_UNSORTED" in e for e in errors))

    def test_fault_dpk_intra_collision(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_intra_") as tmp:
            root = Path(tmp)
            write_custom_dpk(
                root / "DW8_DLC_00.dpk",
                [
                    (b"res/D00002E.bin", None, None, b"a" * 16),
                    (b"res/d00001e.bin", None, None, b"b" * 16),
                    (b"res/d00001e.bin", None, None, b"c" * 16),
                    (b"res/d00002e.bin", None, None, b"d" * 16),
                ],
            )
            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
            self.assertEqual(case_scan["dpk_intra_collisions"], 2)
            self.assertTrue(any("DPK_INTRA_COLLISION" in e for e in errors))

    def test_fault_dpk_cross_collision(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_cross_") as tmp:
            root = Path(tmp)
            write_custom_dpk(
                root / "DW8_DLC_00.dpk",
                [
                    (b"res/d00001e.bin", None, None, b"a" * 16),
                    (b"res/d00002e.bin", None, None, b"b" * 16),
                ],
            )
            write_custom_dpk(
                root / "DW8_DLC_01.dpk",
                [
                    (b"res/D00002E.bin", None, None, b"c" * 16),
                    (b"res/d00001e.bin", None, None, b"d" * 16),
                ],
            )
            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
            self.assertEqual(case_scan["dpk_cross_collisions"], 2)
            self.assertTrue(any("DPK_CROSS_COLLISION" in e for e in errors))

    def test_fault_loose_dpk_shadow_collision(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_shadow_") as tmp:
            root = Path(tmp)
            (root / "RES").mkdir()
            (root / "RES" / "D00000E.bin").write_bytes(b"loose")
            write_custom_dpk(
                root / "DW8_DLC_00.dpk",
                [(b"res/d00000e.bin", None, None, b"packed")],
            )
            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
            self.assertEqual(case_scan["loose_dpk_shadow_collisions"], 1)
            self.assertEqual(case_scan["loose_dpk_identical_mirrors"], 0)
            self.assertTrue(any("LOOSE_DPK_SHADOW_MISMATCH" in e for e in errors))

    def test_loose_dpk_identical_canonical_mirror_allowed_by_default(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_mirror_ok_") as tmp:
            root = Path(tmp)
            (root / "RES").mkdir()
            payload = b"DW8_CANONICAL_DLC_MIRROR" * 8
            (root / "RES" / "D00000E.bin").write_bytes(payload)
            write_custom_dpk(
                root / "DW8_DLC_00.dpk",
                [(b"res/d00000e.bin", None, None, payload)],
            )
            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
            self.assertEqual(errors, [])
            self.assertEqual(case_scan["loose_dpk_identical_mirrors"], 1)
            self.assertEqual(case_scan["loose_dpk_shadow_collisions"], 0)

    def test_loose_dpk_identical_canonical_mirror_fails_when_forbidden(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_mirror_forbid_") as tmp:
            root = Path(tmp)
            (root / "RES").mkdir()
            payload = b"DW8_CANONICAL_DLC_MIRROR" * 8
            (root / "RES" / "D00000E.bin").write_bytes(payload)
            write_custom_dpk(
                root / "DW8_DLC_00.dpk",
                [(b"res/d00000e.bin", None, None, payload)],
            )
            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(
                root, forbid_loose_dpk_mirrors=True
            )
            self.assertEqual(case_scan["loose_dpk_identical_mirrors"], 0)
            self.assertEqual(case_scan["loose_dpk_shadow_collisions"], 1)
            self.assertTrue(any("LOOSE_DPK_SHADOW_COLLISION" in e for e in errors))

            out_json = root / "preflight_forbid.json"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_DIR / "check_dw8_assets.py"),
                    str(root),
                    str(out_json),
                    "--forbid-loose-dpk-mirrors",
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 2)
            report = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(report["case_scan"]["loose_dpk_shadow_collisions"], 1)
            self.assertEqual(report["case_scan"]["loose_dpk_identical_mirrors"], 0)

    def test_loose_dpk_canonical_mirror_tamper_small_large_and_size_mismatch(self) -> None:
        small_payload = bytearray(b"S" * 1024)
        small_tampered = bytearray(small_payload)
        small_tampered[512] ^= 0x01

        large_size = 65536
        large_payload = bytes((i * 31 + 7) & 0xFF for i in range(large_size))
        large_mid_tampered = bytearray(large_payload)
        large_mid_tampered[large_size // 2] ^= 0x01
        large_tail_tampered = bytearray(large_payload)
        large_tail_tampered[large_size - 10] ^= 0x01

        cases = [
            ("small_1byte_tamper", bytes(small_payload), bytes(small_tampered)),
            ("large_mid_1byte_tamper", large_payload, bytes(large_mid_tampered)),
            ("large_tail_1byte_tamper", large_payload, bytes(large_tail_tampered)),
            ("size_mismatch", bytes(small_payload), bytes(small_payload) + b"\x00"),
        ]
        for label, dpk_bytes, loose_bytes in cases:
            with self.subTest(case=label):
                with tempfile.TemporaryDirectory(prefix="dw8_m1b2_tamper_") as tmp:
                    root = Path(tmp)
                    (root / "RES").mkdir()
                    (root / "RES" / "D00000E.bin").write_bytes(loose_bytes)
                    write_custom_dpk(
                        root / "DW8_DLC_00.dpk",
                        [(b"res/d00000e.bin", None, None, dpk_bytes)],
                    )
                    case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
                    self.assertEqual(case_scan["loose_dpk_identical_mirrors"], 0)
                    self.assertEqual(case_scan["loose_dpk_shadow_collisions"], 1)
                    self.assertTrue(any("LOOSE_DPK_SHADOW_MISMATCH" in e for e in errors))

    def test_loose_dpk_non_dlc_identical_bytes_fails(self) -> None:
        for rel_upper, rel_lower in (
            ("RES/H00000.bin", b"res/h00000.bin"),
            ("RES/A00001.bin", b"res/a00001.bin"),
        ):
            with self.subTest(rel=rel_upper):
                with tempfile.TemporaryDirectory(prefix="dw8_m1b2_nondlc_") as tmp:
                    root = Path(tmp)
                    (root / "RES").mkdir()
                    payload = b"NON_DLC_IDENTICAL_BYTES" * 10
                    (root / rel_upper).write_bytes(payload)
                    write_custom_dpk(
                        root / "DW8_DLC_00.dpk",
                        [(rel_lower, None, None, payload)],
                    )
                    case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
                    self.assertEqual(case_scan["loose_dpk_identical_mirrors"], 0)
                    self.assertEqual(case_scan["loose_dpk_shadow_collisions"], 1)
                    self.assertTrue(any("LOOSE_DPK_SHADOW_COLLISION" in e for e in errors))

    def test_fault_dpk_bounds_overlap_and_corrupt_header(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_bounds_") as tmp:
            root = Path(tmp)
            write_custom_dpk(
                root / "DW8_DLC_00.dpk",
                [(b"res/d00001e.bin", None, None, b"a" * 16)],
                magic=b"BADMAGIC",
            )
            write_custom_dpk(
                root / "DW8_DLC_01.dpk",
                [],
                raw_override=b"SHORT",
            )
            data_off = align_up(DPK_HEADER_SIZE + 4 * DPK_TOC_SIZE, 64)
            write_custom_dpk(
                root / "DW8_DLC_02.dpk",
                [
                    (b"res/d00001e.bin", data_off, 128, b"1" * 128),
                    (b"res/d00002e.bin", data_off + 64, 128, b"2" * 128),
                    (b"res/d00003e.bin", data_off + 1, 16, b"3" * 16),
                    (b"res/d00004e.bin", data_off + 99999, 64, b""),
                ],
            )
            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
            self.assertEqual(case_scan["dpk_corrupt_headers"], 2)
            self.assertGreaterEqual(case_scan["dpk_payload_bounds_errors"], 3)
            self.assertTrue(any("DPK_CORRUPT_HEADER" in e for e in errors))
            self.assertTrue(any("DPK_PAYLOAD_BOUNDS" in e and "overlaps" in e for e in errors))

    def test_pack_dlc_collect_raises_on_case_collision(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_pack_") as tmp:
            root = Path(tmp)
            if not is_case_sensitive_fs(root):
                self.skipTest("Filesystem is case-insensitive")
            res = root / "RES"
            res.mkdir()
            (res / "D00000E.bin").write_bytes(b"upper")
            (res / "d00000e.bin").write_bytes(b"lower")
            with self.assertRaises(ValueError) as ctx:
                pack_dlc.collect_dlc_entries(root)
            self.assertIn("collision", str(ctx.exception).lower())

    def test_verify_dw8_assets_counts_corrupt_and_collisions(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_verify_") as tmp:
            root = Path(tmp)
            write_custom_dpk(
                root / "DW8_DLC_00.dpk",
                [(b"res/d00001e.bin", None, None, b"a" * 16)],
                magic=b"BADMAGIC",
            )
            write_custom_dpk(root / "DW8_DLC_01.dpk", [], raw_override=b"TINY")
            write_custom_dpk(
                root / "DW8_DLC_02.dpk",
                [
                    (b"res/d00001e.bin", None, None, b"b" * 16),
                    (b"res/d00001e.bin", None, None, b"c" * 16),
                ],
            )
            write_custom_dpk(
                root / "DW8_DLC_03.dpk",
                [(b"res/d00001e.bin", None, None, b"d" * 16)],
            )
            info = verify_dw8_assets.scan_dpk_packs(root)
            self.assertEqual(info["corrupt_dpk_parts"], 2)
            self.assertEqual(info["dpk_collision_count"], 2)
            self.assertEqual(info["part_count"], 2)

    def test_broken_symlink_handled_safely(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_symlink_") as tmp:
            root = Path(tmp)
            if sys.platform == "win32":
                self.skipTest("Symlink privilege not guaranteed on Windows")
            res = root / "RES"
            res.mkdir()
            (res / "dangling.bin").symlink_to("/nonexistent_dw8_target_xyz")
            case_scan, errors = check_dw8_assets.scan_asset_case_and_collisions(root)
            self.assertEqual(errors, [])
            self.assertEqual(case_scan["loose_files_scanned"], 0)

    def test_cli_json_schema_and_exit_code(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dw8_m1b2_cli_") as tmp:
            root = Path(tmp)
            out_json = root / "preflight_assets.json"
            proc = subprocess.run(
                [sys.executable, str(SCRIPT_DIR / "check_dw8_assets.py"), str(root), str(out_json)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 2)
            report = json.loads(out_json.read_text(encoding="utf-8"))
            for key in (
                "game_dir",
                "d01_mode",
                "hbin_count",
                "hbin_total_bytes",
                "dlc_count",
                "dlc_total_bytes",
                "ok",
                "errors",
                "case_scan",
            ):
                self.assertIn(key, report)
            self.assertFalse(report["ok"])
            cs = report["case_scan"]
            for key in (
                "loose_files_scanned",
                "loose_dirs_scanned",
                "dpk_parts_scanned",
                "dpk_entries_scanned",
                "loose_dpk_identical_mirrors",
                *check_dw8_assets.ERROR_CLASSES,
            ):
                self.assertIn(key, cs)


if __name__ == "__main__":
    unittest.main(verbosity=2)
