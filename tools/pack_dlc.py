#!/usr/bin/env python3
"""
Virtual DLC archive packer (Contract E) for dw8-recomp.

Packs loose RES/3*.bin, RES/D*.bin, RES_EMP/3*.bin, and RES_EMP/D*.bin files
into split <4 GiB DW8_DLC_00.dpk .. DW8_DLC_15.dpk archives with a sorted,
64-byte-aligned TOC for O(log N) binary search in kernel32_shim.c without
Android FUSE/MTP 10,000-small-file latency.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import struct
import sys
import tempfile
from pathlib import Path
from typing import List, NamedTuple, Optional, Tuple

DPK_MAGIC = b"DW8DPK01"
DPK_VERSION = 1
DPK_HEADER_FMT = "<8sIIQQ"  # magic(8), version(4), entry_count(4), toc_offset(8), data_offset(8)
DPK_HEADER_SIZE = struct.calcsize(DPK_HEADER_FMT)  # 32
DPK_TOC_FMT = "<48sQQ"  # rel_path_lower[48], offset(8), size(8)
DPK_TOC_SIZE = struct.calcsize(DPK_TOC_FMT)  # 64
DPK_MAX_PATH_BYTES = 48
DPK_MAX_PARTS = 16
DEFAULT_MAX_PART_BYTES = 3_800_000_000


class DlcSourceEntry(NamedTuple):
    rel_path_lower: str
    rel_bytes: bytes
    src_path: Path
    size: int


def align_up(value: int, align: int = 64) -> int:
    return (value + align - 1) & ~(align - 1)


def is_dlc_filename(name: str) -> bool:
    low = name.lower()
    return low.endswith(".bin") and (low.startswith("d") or low.startswith("3"))


def collect_dlc_entries(src_dir: Path) -> List[DlcSourceEntry]:
    if not src_dir.is_dir():
        raise FileNotFoundError(f"Source directory does not exist: {src_dir}")

    entries_by_rel: dict[str, DlcSourceEntry] = {}
    with os.scandir(src_dir) as top_it:
        top_entries = sorted(top_it, key=lambda e: e.name.lower())
    for top_entry in top_entries:
        if not top_entry.is_dir():
            continue
        top_low = top_entry.name.lower()
        if top_low not in ("res", "res_emp"):
            continue
        with os.scandir(top_entry.path) as f_it:
            for f_entry in f_it:
                if not f_entry.is_file():
                    continue
                if not is_dlc_filename(f_entry.name):
                    continue
                rel_lower = f"{top_low}/{f_entry.name.lower()}"
                if rel_lower in entries_by_rel:
                    prev = entries_by_rel[rel_lower]
                    raise ValueError(
                        f"Case-insensitive DLC entry collision for {rel_lower!r}: "
                        f"{prev.src_path} vs {f_entry.path}"
                    )
                rel_bytes = rel_lower.encode("ascii")
                if len(rel_bytes) >= DPK_MAX_PATH_BYTES:
                    raise ValueError(
                        f"Relative path exceeds {DPK_MAX_PATH_BYTES - 1} bytes: {rel_lower}"
                    )
                sz = f_entry.stat().st_size
                entries_by_rel[rel_lower] = DlcSourceEntry(
                    rel_path_lower=rel_lower,
                    rel_bytes=rel_bytes,
                    src_path=Path(f_entry.path),
                    size=sz,
                )

    # Sort ascending by unsigned byte lexicographical order of rel_path_lower
    return [entries_by_rel[k] for k in sorted(entries_by_rel.keys(), key=lambda s: s.encode("ascii"))]


def partition_entries(
    entries: List[DlcSourceEntry], max_part_bytes: int
) -> List[List[DlcSourceEntry]]:
    if max_part_bytes < DPK_HEADER_SIZE + DPK_TOC_SIZE + 64:
        raise ValueError(f"max_part_bytes too small: {max_part_bytes}")

    parts: List[List[DlcSourceEntry]] = []
    cur: List[DlcSourceEntry] = []
    cur_data_bytes = 0

    for item in entries:
        aligned_item_sz = align_up(item.size, 64)
        next_count = len(cur) + 1
        next_data_off = align_up(DPK_HEADER_SIZE + next_count * DPK_TOC_SIZE, 64)
        projected_total = next_data_off + cur_data_bytes + aligned_item_sz

        if cur and projected_total > max_part_bytes:
            parts.append(cur)
            cur = []
            cur_data_bytes = 0
            next_data_off = align_up(DPK_HEADER_SIZE + DPK_TOC_SIZE, 64)
            projected_total = next_data_off + aligned_item_sz

        if projected_total > max_part_bytes:
            raise ValueError(
                f"Single entry {item.rel_path_lower} ({item.size} bytes) exceeds max_part_bytes={max_part_bytes}"
            )
        cur.append(item)
        cur_data_bytes += aligned_item_sz

    if cur:
        parts.append(cur)

    if len(parts) > DPK_MAX_PARTS:
        raise ValueError(
            f"Archive requires {len(parts)} parts, exceeding Contract E limit of {DPK_MAX_PARTS}"
        )
    return parts


def write_dpk_part(part_path: Path, entries: List[DlcSourceEntry]) -> int:
    # Ensure strict unsigned byte order inside every part TOC
    sorted_entries = sorted(entries, key=lambda e: e.rel_bytes)
    n = len(sorted_entries)
    toc_offset = DPK_HEADER_SIZE
    data_offset = align_up(toc_offset + n * DPK_TOC_SIZE, 64)

    toc_records: List[Tuple[bytes, int, int]] = []
    cur_off = data_offset
    for item in sorted_entries:
        toc_records.append((item.rel_bytes, cur_off, item.size))
        cur_off += align_up(item.size, 64)

    part_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = part_path.with_suffix(".dpk.tmp")
    with tmp_path.open("wb") as out_f:
        header = struct.pack(DPK_HEADER_FMT, DPK_MAGIC, DPK_VERSION, n, toc_offset, data_offset)
        out_f.write(header)

        for rel_b, off, sz in toc_records:
            padded_rel = rel_b + b"\x00" * (DPK_MAX_PATH_BYTES - len(rel_b))
            out_f.write(struct.pack(DPK_TOC_FMT, padded_rel, off, sz))

        cur_pos = toc_offset + n * DPK_TOC_SIZE
        if data_offset > cur_pos:
            out_f.write(b"\x00" * (data_offset - cur_pos))

        buf_sz = 1024 * 1024
        for idx, item in enumerate(sorted_entries):
            expected_off = toc_records[idx][1]
            assert out_f.tell() == expected_off
            written = 0
            with item.src_path.open("rb") as in_f:
                while True:
                    chunk = in_f.read(buf_sz)
                    if not chunk:
                        break
                    out_f.write(chunk)
                    written += len(chunk)
            if written != item.size:
                raise IOError(
                    f"Size changed while reading {item.src_path}: expected {item.size}, got {written}"
                )
            pad = align_up(item.size, 64) - item.size
            if pad:
                out_f.write(b"\x00" * pad)

        total_size = out_f.tell()

    os.replace(tmp_path, part_path)
    return total_size


def verify_dpk_file(part_path: Path, src_dir: Optional[Path] = None, max_part_bytes: int = DEFAULT_MAX_PART_BYTES) -> Tuple[int, int]:
    file_size = part_path.stat().st_size
    if file_size > max_part_bytes:
        raise ValueError(f"{part_path.name} size {file_size} exceeds max_part_bytes {max_part_bytes}")
    if file_size < DPK_HEADER_SIZE:
        raise ValueError(f"{part_path.name} truncated (< {DPK_HEADER_SIZE} bytes)")

    with part_path.open("rb") as f:
        magic, version, count, toc_off, data_off = struct.unpack(DPK_HEADER_FMT, f.read(DPK_HEADER_SIZE))
        if magic != DPK_MAGIC:
            raise ValueError(f"{part_path.name} bad magic {magic!r}")
        if version != DPK_VERSION:
            raise ValueError(f"{part_path.name} bad version {version}")
        if toc_off != DPK_HEADER_SIZE:
            raise ValueError(f"{part_path.name} unexpected toc_offset {toc_off}")
        expected_data_off = align_up(toc_off + count * DPK_TOC_SIZE, 64)
        if data_off != expected_data_off:
            raise ValueError(f"{part_path.name} data_offset {data_off} != expected {expected_data_off}")
        if data_off > file_size:
            raise ValueError(f"{part_path.name} data_offset {data_off} beyond EOF {file_size}")

        f.seek(toc_off)
        prev_rel = b""
        prev_end = data_off
        total_payload = 0
        for i in range(count):
            raw_rel, off, sz = struct.unpack(DPK_TOC_FMT, f.read(DPK_TOC_SIZE))
            nul = raw_rel.find(b"\x00")
            if nul <= 0:
                raise ValueError(f"{part_path.name} TOC[{i}] missing NUL or empty path: {raw_rel!r}")
            rel_b = raw_rel[:nul]
            if rel_b != rel_b.lower():
                raise ValueError(f"{part_path.name} TOC[{i}] non-lowercase path: {rel_b!r}")
            if i > 0 and rel_b <= prev_rel:
                raise ValueError(f"{part_path.name} TOC[{i}] out of order: {prev_rel!r} >= {rel_b!r}")
            if off < prev_end or off + sz > file_size:
                raise ValueError(
                    f"{part_path.name} TOC[{i}] invalid bounds off={off} size={sz} prev_end={prev_end} eof={file_size}"
                )
            prev_rel = rel_b
            prev_end = off + sz
            total_payload += sz

            if src_dir is not None:
                rel_str = rel_b.decode("ascii")
                src_file = None
                parts = rel_str.split("/")
                if len(parts) == 2:
                    top_dir = "RES" if parts[0] == "res" else "RES_EMP"
                    cand_dir = src_dir / top_dir
                    if cand_dir.is_dir():
                        with os.scandir(cand_dir) as cand_it:
                            for cand in cand_it:
                                if cand.is_file() and cand.name.lower() == parts[1]:
                                    src_file = Path(cand.path)
                                    break
                if src_file is None:
                    raise FileNotFoundError(f"Source file missing for {rel_str}")
                if src_file.stat().st_size != sz:
                    raise ValueError(f"Size mismatch for {rel_str}: dpk={sz} vs src={src_file.stat().st_size}")

    return count, total_payload


def run_selftest() -> int:
    with tempfile.TemporaryDirectory(prefix="dw8_dpk_selftest_") as tmp:
        root = Path(tmp)
        src = root / "src_game"
        out = root / "out_dpk"
        (src / "RES").mkdir(parents=True)
        (src / "RES_EMP").mkdir(parents=True)

        # Create sample DLC + non-DLC files
        expected_hashes: dict[str, Tuple[bytes, str]] = {}
        samples = [
            ("RES/D00000T.bin", b"DLC_STAGE_0_" * 91),
            ("RES/316446T.bin", b"DLC_BGM_001_" * 133),
            ("RES_EMP/D14690T.bin", b"EMP_DLC_01__" * 77),
            ("RES_EMP/300001E.bin", b"EMP_BGM_02__" * 111),
            ("RES/d99999j.bin", b"LOWER_CASE__" * 64),
        ]
        for rel, payload in samples:
            p = src / rel
            p.write_bytes(payload)
            expected_hashes[rel.lower()] = (payload, hashlib.sha256(payload).hexdigest())

        # Non-DLC files that MUST NOT be packed
        (src / "RES" / "B00000.bin").write_bytes(b"NORMAL_BGM")
        (src / "RES" / "M00001.bin").write_bytes(b"SD_MOVIE")
        (src / "RES_EMP" / "README.txt").write_text("ignore")

        entries = collect_dlc_entries(src)
        assert [e.rel_path_lower for e in entries] == sorted(expected_hashes.keys()), (
            f"Unexpected packed entries: {entries}"
        )

        # Force multi-part split using a small max_part_bytes (~2200 bytes)
        parts = partition_entries(entries, max_part_bytes=2200)
        assert len(parts) >= 2, f"Expected multi-part split, got {len(parts)} part(s)"

        seen_paths: dict[str, bytes] = {}
        for idx, p_entries in enumerate(parts):
            dpk = out / f"DW8_DLC_{idx:02d}.dpk"
            sz = write_dpk_part(dpk, p_entries)
            assert sz <= 2200, f"Part exceeded max_part_bytes: {sz}"
            cnt, _ = verify_dpk_file(dpk, src_dir=src, max_part_bytes=2200)
            assert cnt == len(p_entries)

            # Read payloads back directly using TOC offsets
            with dpk.open("rb") as f:
                _, _, n, toc_off, _ = struct.unpack(DPK_HEADER_FMT, f.read(DPK_HEADER_SIZE))
                for i in range(n):
                    f.seek(toc_off + i * DPK_TOC_SIZE)
                    raw_rel, off, esz = struct.unpack(DPK_TOC_FMT, f.read(DPK_TOC_SIZE))
                    rel_s = raw_rel[: raw_rel.find(b"\x00")].decode("ascii")
                    f.seek(off)
                    seen_paths[rel_s] = f.read(esz)

        assert set(seen_paths.keys()) == set(expected_hashes.keys())
        for rel_s, data in seen_paths.items():
            exp_data, exp_sha = expected_hashes[rel_s]
            assert data == exp_data and hashlib.sha256(data).hexdigest() == exp_sha

        print(
            f"[PASS] pack_dlc selftest: {len(entries)} DLC files packed across "
            f"{len(parts)} parts, verified TOC sort, bounds, exclusion, and SHA-256 readback."
        )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Pack DW8 loose DLC files (RES/3*, RES/D*, RES_EMP/3*, RES_EMP/D*) into split DW8_DLC_NN.dpk archives"
    )
    parser.add_argument("--src", type=Path, help="Source DW8 game directory containing RES/ and RES_EMP/")
    parser.add_argument("--out", type=Path, help="Output directory for DW8_DLC_NN.dpk (defaults to --src)")
    parser.add_argument(
        "--max-part-bytes",
        type=int,
        default=DEFAULT_MAX_PART_BYTES,
        help=f"Maximum bytes per .dpk part (default: {DEFAULT_MAX_PART_BYTES})",
    )
    parser.add_argument("--verify", action="store_true", help="Verify existing DW8_DLC_NN.dpk archives in --out")
    parser.add_argument("--selftest", action="store_true", help="Run built-in pack/verify selftest in a temp directory")
    args = parser.parse_args()

    if args.selftest:
        return run_selftest()

    if args.verify:
        out_dir = args.out or args.src
        if not out_dir or not out_dir.is_dir():
            parser.error("--verify requires --out or --src pointing to an existing directory")
        total_entries = 0
        total_bytes = 0
        found_parts = 0
        for i in range(DPK_MAX_PARTS):
            p = out_dir / f"DW8_DLC_{i:02d}.dpk"
            if not p.is_file():
                continue
            found_parts += 1
            cnt, payload_sz = verify_dpk_file(p, src_dir=args.src, max_part_bytes=args.max_part_bytes)
            total_entries += cnt
            total_bytes += p.stat().st_size
            print(f"[OK] {p.name}: {cnt} entries, payload={payload_sz} bytes, file={p.stat().st_size} bytes")
        if found_parts == 0:
            print(f"[ERR] No DW8_DLC_NN.dpk files found in {out_dir}", file=sys.stderr)
            return 1
        print(f"[PASS] Verified {found_parts} .dpk parts ({total_entries} entries, {total_bytes / (1024 * 1024):.2f} MiB)")
        return 0

    if not args.src:
        parser.error("--src is required unless --selftest or --verify is passed")

    out_dir = args.out or args.src
    entries = collect_dlc_entries(args.src)
    if not entries:
        print(f"[ERR] No RES/3*.bin, RES/D*.bin, RES_EMP/3*.bin, or RES_EMP/D*.bin files found in {args.src}", file=sys.stderr)
        return 1

    parts = partition_entries(entries, args.max_part_bytes)
    # Remove stale higher-numbered DW8_DLC_NN.dpk files if re-packing into fewer parts
    for stale_idx in range(len(parts), DPK_MAX_PARTS):
        stale = out_dir / f"DW8_DLC_{stale_idx:02d}.dpk"
        if stale.is_file():
            stale.unlink()

    total_written = 0
    for idx, p_entries in enumerate(parts):
        dpk_path = out_dir / f"DW8_DLC_{idx:02d}.dpk"
        sz = write_dpk_part(dpk_path, p_entries)
        cnt, _ = verify_dpk_file(dpk_path, src_dir=args.src, max_part_bytes=args.max_part_bytes)
        total_written += sz
        print(f"[pack] {dpk_path.name}: {cnt} entries, {sz / (1024 * 1024):.2f} MiB")

    print(
        f"[OK] Packed {len(entries)} DLC files into {len(parts)} part(s) "
        f"({total_written / (1024 * 1024):.2f} MiB total)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
