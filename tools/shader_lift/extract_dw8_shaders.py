#!/usr/bin/env python3
"""Extract unique SM2/SM3 D3D9 vertex & pixel shaders from DW8 assets.

Supports:
  1. LINKDATA.IDX + LINKDATA0..3.BIN (streaming Koei chunked zlib & raw archives,
     including >16 MiB blocks with zero size-cap skips and a 64 KiB sliding window)
  2. 4 DW8_DLC_*.dpk archives (reusing tools/pack_dlc.py DW8DPK01 TOC parser)
  3. Loose RES/ and RES_EMP/ files (including Koei chunked zlib decompression)
  4. Runtime dump directories / standalone *.vs3/*.ps3/*.bin/*.dpk files

Deduplicates shaders by SHA-256 and writes:
  <out_dir>/vs_<sha16>.vs3
  <out_dir>/ps_<sha16>.ps3
  <out_dir>/manifest.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import resource
import struct
import sys
import zlib
from pathlib import Path
from typing import BinaryIO, Dict, List, Optional, Set, Tuple

# Reuse DW8DPK01 constants & helpers from tools/pack_dlc.py
_TOOLS_DIR = str(Path(__file__).resolve().parent.parent)
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)
import pack_dlc  # noqa: E402

VALID_VERSIONS = {
    0xFFFE0200, 0xFFFE0201,
    0xFFFE0300,
    0xFFFF0200, 0xFFFF0201,
    0xFFFF0300,
}

# Exact D3D9 D3DSIO opcodes matching tools/shader_lift/sm3_ir.h
VALID_OPCODES = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47,
    48, 49, 50, 51, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75,
    76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91,
    92, 93, 94, 95, 96, 0xFFFD, 0xFFFE, 0xFFFF,
}

# Opcodes whose parameter tokens may contain raw immediate constants (no bit 31)
_OP_DCL = 0x001F
_OP_DEFB = 0x002F
_OP_DEFI = 0x0030
_OP_DEF = 0x0051
_OP_PHASE = 0xFFFD
_OP_COMMENT = 0xFFFE
_OP_END = 0xFFFF
_NON_PARAM_BIT31_OPS = frozenset((_OP_DCL, _OP_DEFB, _OP_DEFI, _OP_DEF, _OP_PHASE))

# Exact fixed-arity checks for SM2/SM3 declarations and constant defs
_FIXED_DW_COUNT = {
    _OP_DCL: 2,
    _OP_DEFB: 2,
    _OP_DEFI: 5,
    _OP_DEF: 5,
    _OP_PHASE: 0,
}

# Fast single-pass byte prefilter matching little-endian VALID_VERSIONS
PREFILTER_RE = re.compile(rb"(?:\x00\x03|\x00\x02|\x01\x02)[\xfe\xff]\xff")

# Streaming and validation bounds
WINDOW_OVERLAP = 65536           # 64 KiB sliding window overlap
MAX_SHADER_BYTES = 65536         # 64 KiB max SM2/SM3 shader bytecode length
RAW_STREAM_CHUNK = 4 * 1024 * 1024
ZLIB_READ_CHUNK = 256 * 1024
ZLIB_OUT_CHUNK = 256 * 1024
LARGE_ENTRY_THRESHOLD = 16 * 1024 * 1024
MAX_KOEI_CHUNKS = 65536
MIN_KOEI_CHUNK_SZ = 0x1000       # 4 KiB
MAX_KOEI_CHUNK_SZ = 0x1000000    # 16 MiB

# Return code from parse_sm_stream_end when valid so far but more bytes are needed
PARSE_INVALID = -1
PARSE_NEED_MORE = -2

# Media-only prefixes in RES/ that are large ASF/WMV or BGM audio containers
_SKIP_RES_MEDIA_EXTS = (".wmv", ".asf", ".wav", ".ogg", ".mp3")


def new_stats() -> Dict[str, object]:
    return {
        "false_positives_rejected": 0,
        "truncated_rejected": 0,
        "corrupt_chunks": 0,
        "dpk_errors": [],
        "linkdata_entries_total": 0,
        "linkdata_entries_scanned": 0,
        "linkdata_large_entries_scanned": 0,
        "linkdata_skipped": 0,
        "linkdata_empty_slots": 0,
        "linkdata_per_bin_skipped": {},
        "dpk_archives_scanned": 0,
        "dpk_entries_scanned": 0,
        "dpk_koei_decompressed": 0,
        "loose_files_scanned": 0,
        "loose_koei_decompressed": 0,
    }


def _get_peak_rss_bytes() -> int:
    """Return process peak RSS in bytes (Linux ru_maxrss is in KiB)."""
    ru = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    if sys.platform == "darwin":
        return int(ru)
    return int(ru) * 1024


def parse_sm_stream_end(buf: bytes, start: int, is_eof: bool = True) -> int:
    """Validate D3D9 SM2/SM3 shader token stream starting at `start`.

    Returns:
      > start        : exclusive end byte offset of a valid complete shader
      PARSE_INVALID  : structurally invalid (false-positive magic)
      PARSE_NEED_MORE: valid prefix, truncated at end of `buf` (only when is_eof=False)
    """
    n = len(buf)
    if start + 4 > n:
        return PARSE_INVALID if is_eof else PARSE_NEED_MORE
    ver = struct.unpack_from("<I", buf, start)[0]
    if ver not in VALID_VERSIONS:
        return PARSE_INVALID
    major = (ver >> 8) & 0xFF
    if major < 2:
        return PARSE_INVALID
    if start + 12 > n:
        return PARSE_INVALID if is_eof else PARSE_NEED_MORE

    max_end = start + MAX_SHADER_BYTES
    limit = n if n < max_end else max_end
    pos = start + 4
    inst_count = 0
    dcl_count = 0
    seen_ctab = False

    while True:
        if pos + 4 > limit:
            if pos + 4 > max_end:
                return PARSE_INVALID
            return PARSE_INVALID if is_eof else PARSE_NEED_MORE

        tok = struct.unpack_from("<I", buf, pos)[0]
        if tok == 0x0000FFFF:
            if inst_count >= 1 or (seen_ctab and dcl_count >= 1):
                return pos + 4
            return PARSE_INVALID

        op = tok & 0xFFFF
        if op == _OP_COMMENT:
            dw_cnt = (tok >> 16) & 0x7FFF
            if dw_cnt == 0:
                return PARSE_INVALID
            comment_end = pos + 4 + dw_cnt * 4
            if comment_end > max_end:
                return PARSE_INVALID
            if comment_end > n:
                return PARSE_INVALID if is_eof else PARSE_NEED_MORE
            if not seen_ctab and buf[pos + 4:pos + 8] == b"CTAB":
                seen_ctab = True
            pos = comment_end
            continue

        # Upper instruction bits in SM2/SM3: bit 31 must be 0 on instruction tokens
        if (tok & 0x80000000) != 0:
            return PARSE_INVALID
        if op not in VALID_OPCODES:
            return PARSE_INVALID

        dw_cnt = (tok >> 24) & 0x0F
        expected_dw = _FIXED_DW_COUNT.get(op)
        if expected_dw is not None and dw_cnt != expected_dw:
            return PARSE_INVALID
        if dw_cnt > 12:
            return PARSE_INVALID

        inst_end = pos + 4 + dw_cnt * 4
        if inst_end > max_end:
            return PARSE_INVALID
        if inst_end > n:
            return PARSE_INVALID if is_eof else PARSE_NEED_MORE

        if op == _OP_DCL:
            dcl_count += 1
        elif op not in (_OP_DEF, _OP_DEFI, _OP_DEFB, _OP_PHASE):
            inst_count += 1

        if dw_cnt > 0 and op not in _NON_PARAM_BIT31_OPS:
            for j in range(dw_cnt):
                p = struct.unpack_from("<I", buf, pos + 4 + j * 4)[0]
                if (p & 0x80000000) == 0:
                    return PARSE_INVALID

        pos = inst_end


class SlidingShaderScanner:
    """Incremental sliding-window SM2/SM3 scanner with exact provenance tracking."""

    def __init__(
        self,
        container: str,
        entry: str,
        source_label: str,
        found: Dict[str, dict],
        stats: Dict[str, object],
        overlap: int = WINDOW_OVERLAP,
    ) -> None:
        self.container = container
        self.entry = entry
        self.source_label = source_label
        self.found = found
        self.stats = stats
        self.overlap = overlap
        self.prev_tail = b""
        self.base_off = 0          # absolute byte offset of window[0]
        self.tail_end_abs = 0      # absolute byte offset where previous chunk ended
        self.prev_valid_end_abs = 0
        self.pending_abs_starts: Set[int] = set()
        self.total_bytes = 0
        self.added = 0

    def _record_shader(self, blob: bytes, abs_off: int) -> None:
        ver = struct.unpack_from("<I", blob, 0)[0]
        is_ps = (ver >> 16) == 0xFFFF
        sha = hashlib.sha256(blob).hexdigest()
        if sha not in self.found:
            self.found[sha] = {
                "sha256": sha,
                "stage": "ps" if is_ps else "vs",
                "version": f"0x{ver:08X}",
                "size_bytes": len(blob),
                "source": f"{self.source_label}@0x{abs_off:X}",
                "container": self.container,
                "entry": self.entry,
                "offset": abs_off,
                "offset_hex": f"0x{abs_off:X}",
                "blob": blob,
            }
            self.added += 1

    def feed(self, chunk: bytes) -> int:
        if not chunk:
            return 0
        window = self.prev_tail + chunk if self.prev_tail else chunk
        win_len = len(window)
        base_off = self.base_off
        new_end_abs = base_off + win_len
        # A 4-byte magic starting at >= tail_end_abs - 3 could not have been fully seen before
        fresh_from_abs = max(base_off, self.tail_end_abs - 3)
        next_pending: Set[int] = set()

        min_next_idx = 0
        if self.prev_valid_end_abs > base_off:
            min_next_idx = self.prev_valid_end_abs - base_off

        for m in PREFILTER_RE.finditer(window):
            idx = m.start()
            if idx < min_next_idx:
                continue
            abs_off = base_off + idx
            if abs_off < fresh_from_abs and abs_off not in self.pending_abs_starts:
                continue
            end = parse_sm_stream_end(window, idx, is_eof=False)
            if end > idx:
                self._record_shader(window[idx:end], abs_off)
                self.prev_valid_end_abs = base_off + end
                min_next_idx = end
            elif end == PARSE_NEED_MORE:
                next_pending.add(abs_off)
            else:
                self.stats["false_positives_rejected"] = int(self.stats["false_positives_rejected"]) + 1

        # Also expire any pending start that fell outside the next overlap tail
        if win_len > self.overlap:
            new_base_off = base_off + (win_len - self.overlap)
            self.prev_tail = window[-self.overlap:]
        else:
            new_base_off = base_off
            self.prev_tail = window

        surviving: Set[int] = set()
        for abs_off in next_pending:
            if abs_off >= new_base_off:
                surviving.add(abs_off)
            else:
                self.stats["false_positives_rejected"] = int(self.stats["false_positives_rejected"]) + 1
                self.stats["truncated_rejected"] = int(self.stats["truncated_rejected"]) + 1

        self.pending_abs_starts = surviving
        self.base_off = new_base_off
        self.tail_end_abs = new_end_abs
        self.total_bytes += len(chunk)
        return self.added

    def finish(self) -> int:
        # Finalize any pending candidates at EOF as truncated rejections
        if self.pending_abs_starts:
            tail = self.prev_tail
            base_off = self.base_off
            for abs_off in sorted(self.pending_abs_starts):
                idx = abs_off - base_off
                if 0 <= idx < len(tail):
                    end = parse_sm_stream_end(tail, idx, is_eof=True)
                    if end > idx:
                        self._record_shader(tail[idx:end], abs_off)
                        continue
                self.stats["false_positives_rejected"] = int(self.stats["false_positives_rejected"]) + 1
                self.stats["truncated_rejected"] = int(self.stats["truncated_rejected"]) + 1
            self.pending_abs_starts.clear()
        self.prev_tail = b""
        return self.added


def scan_buffer_for_shaders(
    buf: bytes,
    source_tag: str,
    found: Dict[str, dict],
    stats: Optional[Dict[str, object]] = None,
    container: Optional[str] = None,
    entry: str = "",
) -> int:
    """Scan an in-memory buffer for valid SM2/SM3 D3D9 shader blobs."""
    local_stats = stats if stats is not None else new_stats()
    scanner = SlidingShaderScanner(
        container=container or source_tag,
        entry=entry,
        source_label=source_tag,
        found=found,
        stats=local_stats,
    )
    scanner.feed(buf)
    return scanner.finish()


def is_valid_koei_chunked_header(hdr12: bytes, max_container_size: int) -> bool:
    """Check whether `hdr12` matches a Koei chunked zlib archive header."""
    if len(hdr12) < 12 or max_container_size < 16:
        return False
    chunk_sz, num_chunks, total_dsz = struct.unpack_from("<III", hdr12, 0)
    if chunk_sz < MIN_KOEI_CHUNK_SZ or chunk_sz > MAX_KOEI_CHUNK_SZ:
        return False
    if (chunk_sz & (chunk_sz - 1)) != 0:
        return False
    if num_chunks == 0 or num_chunks > MAX_KOEI_CHUNKS:
        return False
    if total_dsz == 0:
        return False
    if not ((num_chunks - 1) * chunk_sz < total_dsz <= num_chunks * chunk_sz):
        return False
    hdr_end = (12 + num_chunks * 4 + 0x7F) & ~0x7F
    if hdr_end >= max_container_size:
        return False
    return True


def _is_zlib_header(b2: bytes) -> bool:
    if len(b2) < 2:
        return False
    cmf, flg = b2[0], b2[1]
    return (cmf & 0x0F) == 8 and (cmf >> 4) <= 7 and (((cmf << 8) | flg) % 31) == 0


def _peek_is_koei_chunked(fh: BinaryIO, start_off: int, max_size: int) -> bool:
    """Return True if the stream at `start_off` looks like a Koei chunked zlib container."""
    if max_size < 16:
        return False
    fh.seek(start_off)
    hdr12 = fh.read(12)
    if not is_valid_koei_chunked_header(hdr12, max_size):
        return False
    _, num_chunks, _ = struct.unpack_from("<III", hdr12, 0)
    cs0_bytes = fh.read(4)
    if len(cs0_bytes) < 4:
        return False
    cs0 = struct.unpack_from("<I", cs0_bytes, 0)[0]
    hdr_end = (12 + num_chunks * 4 + 0x7F) & ~0x7F
    if cs0 < 6 or hdr_end + cs0 > max_size:
        return False
    fh.seek(start_off + hdr_end)
    zmeta = fh.read(6)
    if len(zmeta) < 6:
        return False
    zlen = struct.unpack_from("<I", zmeta, 0)[0]
    if zlen == 0 or zlen + 4 > cs0:
        return False
    return True


def decompress_koei_chunked(raw: bytes, max_decomp_bytes: int = 32 * 1024 * 1024) -> bytes:
    """Decompress Koei chunked zlib bytes (backward-compatible helper)."""
    if not is_valid_koei_chunked_header(raw[:12], len(raw)):
        return b""
    chunk_sz, num_chunks, total_dsz = struct.unpack_from("<III", raw, 0)
    if total_dsz > max_decomp_bytes:
        return b""
    hdr_end = 12 + num_chunks * 4
    if hdr_end > len(raw):
        return b""
    chunk_sizes = struct.unpack_from(f"<{num_chunks}I", raw, 12)
    off = (hdr_end + 0x7F) & ~0x7F
    out = bytearray()
    for cs in chunk_sizes:
        expected_uncomp = min(chunk_sz, total_dsz - len(out)) if len(out) < total_dsz else 0
        if expected_uncomp > 0 and cs == expected_uncomp and off + cs <= len(raw):
            out.extend(raw[off:off + cs])
            off = (off + cs + 0x7F) & ~0x7F
            continue
        if cs < 4 or off + 4 > len(raw):
            break
        zlen = struct.unpack_from("<I", raw, off)[0]
        if zlen == 0 or zlen > cs or off + 4 + zlen > len(raw):
            break
        try:
            dec = zlib.decompress(raw[off + 4:off + 4 + zlen])
            out.extend(dec)
        except zlib.error:
            return b""
        off = (off + cs + 0x7F) & ~0x7F
    return bytes(out)


def stream_koei_chunked_file(
    fh: BinaryIO,
    entry_start: int,
    entry_max_size: int,
    scanner: SlidingShaderScanner,
    stats: Dict[str, object],
) -> Tuple[int, bool]:
    """Stream-decompress a Koei chunked zlib archive into `scanner` with bounded RAM.

    Returns (decompressed_bytes, ok). Corrupt zlib chunks are counted and handled
    gracefully without raising.
    """
    fh.seek(entry_start)
    hdr12 = fh.read(12)
    if not is_valid_koei_chunked_header(hdr12, entry_max_size):
        stats["corrupt_chunks"] = int(stats["corrupt_chunks"]) + 1
        return 0, False

    chunk_sz, num_chunks, total_dsz = struct.unpack_from("<III", hdr12, 0)
    tbl_bytes = fh.read(num_chunks * 4)
    if len(tbl_bytes) != num_chunks * 4:
        stats["corrupt_chunks"] = int(stats["corrupt_chunks"]) + 1
        return 0, False
    chunk_sizes = struct.unpack(f"<{num_chunks}I", tbl_bytes)

    rel_off = (12 + num_chunks * 4 + 0x7F) & ~0x7F
    total_out = 0
    ok = True

    for cs in chunk_sizes:
        expected_uncomp = min(chunk_sz, total_dsz - total_out) if total_out < total_dsz else 0
        # Koei stores a chunk uncompressed (without the 4-byte zlen prefix) when compression
        # does not shrink it (observed on trailing chunks in LINKDATA0..3).
        if expected_uncomp > 0 and cs == expected_uncomp and rel_off + cs <= entry_max_size:
            fh.seek(entry_start + rel_off)
            rem = cs
            raw_ok = True
            while rem > 0:
                piece = fh.read(min(rem, RAW_STREAM_CHUNK))
                if not piece:
                    stats["corrupt_chunks"] = int(stats["corrupt_chunks"]) + 1
                    raw_ok = False
                    break
                rem -= len(piece)
                total_out += len(piece)
                scanner.feed(piece)
            if not raw_ok:
                ok = False
                break
            rel_off = (rel_off + cs + 0x7F) & ~0x7F
            continue

        if cs < 4 or rel_off + 4 > entry_max_size:
            stats["corrupt_chunks"] = int(stats["corrupt_chunks"]) + 1
            ok = False
            break
        fh.seek(entry_start + rel_off)
        zlen_b = fh.read(4)
        if len(zlen_b) < 4:
            stats["corrupt_chunks"] = int(stats["corrupt_chunks"]) + 1
            ok = False
            break
        zlen = struct.unpack_from("<I", zlen_b, 0)[0]
        if zlen == 0 or zlen > cs or rel_off + 4 + zlen > entry_max_size:
            stats["corrupt_chunks"] = int(stats["corrupt_chunks"]) + 1
            ok = False
            break

        decomp = zlib.decompressobj()
        rem = zlen
        chunk_ok = True
        try:
            while rem > 0:
                piece = fh.read(min(rem, ZLIB_READ_CHUNK))
                if not piece:
                    stats["corrupt_chunks"] = int(stats["corrupt_chunks"]) + 1
                    chunk_ok = False
                    break
                rem -= len(piece)
                data = decomp.decompress(piece, ZLIB_OUT_CHUNK)
                if data:
                    total_out += len(data)
                    scanner.feed(data)
                while decomp.unconsumed_tail:
                    data = decomp.decompress(decomp.unconsumed_tail, ZLIB_OUT_CHUNK)
                    if not data:
                        break
                    total_out += len(data)
                    scanner.feed(data)
            if chunk_ok:
                tail = decomp.flush()
                if tail:
                    total_out += len(tail)
                    scanner.feed(tail)
        except zlib.error:
            stats["corrupt_chunks"] = int(stats["corrupt_chunks"]) + 1
            chunk_ok = False

        if not chunk_ok:
            ok = False
            break

        rel_off = (rel_off + cs + 0x7F) & ~0x7F

    scanner.finish()
    return total_out, ok


def stream_raw_file(
    fh: BinaryIO,
    entry_start: int,
    entry_size: int,
    scanner: SlidingShaderScanner,
) -> int:
    """Stream raw bytes from `fh[entry_start : entry_start + entry_size]` into `scanner`."""
    fh.seek(entry_start)
    rem = entry_size
    total = 0
    while rem > 0:
        chunk = fh.read(min(rem, RAW_STREAM_CHUNK))
        if not chunk:
            break
        rem -= len(chunk)
        total += len(chunk)
        scanner.feed(chunk)
    scanner.finish()
    return total


def scan_linkdata(
    dw8_dir: Path,
    found: Dict[str, dict],
    stats: Dict[str, object],
    max_entry_mb: int = 0,
) -> None:
    """Stream-scan all entries in LINKDATA.IDX + LINKDATA0..3.BIN.

    `max_entry_mb <= 0` means NO size cap (scan 100% including >16 MiB blocks).
    """
    idx_path = dw8_dir / "LINKDATA.IDX"
    if not idx_path.is_file():
        return
    idx_data = idx_path.read_bytes()
    rec_count = len(idx_data) // 32
    records = [struct.unpack_from("<QQQQ", idx_data, i * 32) for i in range(rec_count)]

    bins: Dict[int, BinaryIO] = {}
    bin_sizes: Dict[int, int] = {}
    per_bin_skipped: Dict[str, int] = {}
    for i in range(4):
        p = dw8_dir / f"LINKDATA{i}.BIN"
        if p.is_file():
            bins[i] = open(p, "rb")
            bin_sizes[i] = p.stat().st_size
            per_bin_skipped[str(i)] = 0

    max_bytes = max_entry_mb * 1024 * 1024 if max_entry_mb > 0 else 0
    bin_idx = 0
    prev_off = -1

    try:
        for i, (off, dsz, csz, flag) in enumerate(records):
            if i > 0 and off < prev_off:
                bin_idx += 1
            prev_off = off
            if bin_idx not in bins:
                continue
            stats["linkdata_entries_total"] = int(stats["linkdata_entries_total"]) + 1
            if dsz == 0:
                stats["linkdata_empty_slots"] = int(stats["linkdata_empty_slots"]) + 1
                continue
            if max_bytes > 0 and dsz > max_bytes:
                stats["linkdata_skipped"] = int(stats["linkdata_skipped"]) + 1
                per_bin_skipped[str(bin_idx)] = per_bin_skipped.get(str(bin_idx), 0) + 1
                continue

            f = bins[bin_idx]
            file_sz = bin_sizes[bin_idx]
            read_sz = csz if (flag == 1 and csz > 0) else dsz
            if off >= file_sz or off + read_sz > file_sz:
                stats["linkdata_skipped"] = int(stats["linkdata_skipped"]) + 1
                per_bin_skipped[str(bin_idx)] = per_bin_skipped.get(str(bin_idx), 0) + 1
                continue

            scanner = SlidingShaderScanner(
                container=f"LINKDATA{bin_idx}.BIN",
                entry=str(i),
                source_label=f"LINKDATA{bin_idx}[{i}]",
                found=found,
                stats=stats,
            )

            if flag == 1:
                stream_koei_chunked_file(f, off, read_sz, scanner, stats)
            else:
                stream_raw_file(f, off, read_sz, scanner)

            stats["linkdata_entries_scanned"] = int(stats["linkdata_entries_scanned"]) + 1
            if dsz > LARGE_ENTRY_THRESHOLD:
                stats["linkdata_large_entries_scanned"] = int(stats["linkdata_large_entries_scanned"]) + 1
    finally:
        for f in bins.values():
            f.close()
        stats["linkdata_per_bin_skipped"] = per_bin_skipped


def _parse_dpk_toc(dpk_path: Path) -> Tuple[List[Tuple[str, int, int]], Optional[str]]:
    """Validate DW8DPK01 header & TOC reusing tools/pack_dlc.py constants.

    Returns (entries[(rel_lower, offset, size)], error_message_or_none).
    """
    try:
        file_size = dpk_path.stat().st_size
    except OSError as exc:
        return [], f"{dpk_path.name}: stat failed: {exc}"

    if file_size < pack_dlc.DPK_HEADER_SIZE:
        return [], f"{dpk_path.name}: truncated (< {pack_dlc.DPK_HEADER_SIZE} bytes)"

    try:
        with dpk_path.open("rb") as f:
            hdr = f.read(pack_dlc.DPK_HEADER_SIZE)
            magic, version, count, toc_off, data_off = struct.unpack(pack_dlc.DPK_HEADER_FMT, hdr)
            if magic != pack_dlc.DPK_MAGIC:
                return [], f"{dpk_path.name}: bad magic {magic!r}"
            if version != pack_dlc.DPK_VERSION:
                return [], f"{dpk_path.name}: bad version {version}"
            if toc_off != pack_dlc.DPK_HEADER_SIZE:
                return [], f"{dpk_path.name}: unexpected toc_offset {toc_off}"
            expected_data_off = pack_dlc.align_up(toc_off + count * pack_dlc.DPK_TOC_SIZE, 64)
            if data_off != expected_data_off:
                return [], f"{dpk_path.name}: data_offset {data_off} != expected {expected_data_off}"
            if data_off > file_size:
                return [], f"{dpk_path.name}: data_offset {data_off} beyond EOF {file_size}"

            f.seek(toc_off)
            entries: List[Tuple[str, int, int]] = []
            prev_rel = b""
            prev_end = data_off
            for i in range(count):
                raw_toc = f.read(pack_dlc.DPK_TOC_SIZE)
                if len(raw_toc) != pack_dlc.DPK_TOC_SIZE:
                    return [], f"{dpk_path.name}: truncated TOC at entry {i}"
                raw_rel, off, sz = struct.unpack(pack_dlc.DPK_TOC_FMT, raw_toc)
                nul = raw_rel.find(b"\x00")
                if nul <= 0:
                    return [], f"{dpk_path.name}: TOC[{i}] missing NUL or empty path"
                rel_b = raw_rel[:nul]
                if rel_b != rel_b.lower():
                    return [], f"{dpk_path.name}: TOC[{i}] non-lowercase path"
                if i > 0 and rel_b <= prev_rel:
                    return [], f"{dpk_path.name}: TOC[{i}] out of order"
                if off < prev_end or off + sz > file_size:
                    return [], f"{dpk_path.name}: TOC[{i}] invalid bounds off={off} size={sz} eof={file_size}"
                prev_rel = rel_b
                prev_end = off + sz
                entries.append((rel_b.decode("ascii"), off, sz))
            return entries, None
    except (OSError, UnicodeDecodeError, struct.error) as exc:
        return [], f"{dpk_path.name}: parse failed: {exc}"


def scan_dpk_file(
    dpk_path: Path,
    found: Dict[str, dict],
    stats: Dict[str, object],
    covered_rels: Optional[Set[str]] = None,
) -> bool:
    """Validate and stream-scan a DW8DPK01 archive reusing tools/pack_dlc.py layout."""
    entries, err = _parse_dpk_toc(dpk_path)
    if err is not None:
        dpk_errs = stats["dpk_errors"]
        assert isinstance(dpk_errs, list)
        dpk_errs.append(err)
        print(f"[extract_dw8_shaders] REJECT corrupt DPK: {err}", file=sys.stderr)
        return False

    container = dpk_path.name
    with dpk_path.open("rb") as f:
        for rel_lower, off, sz in entries:
            if covered_rels is not None:
                covered_rels.add(rel_lower)
            if sz < 12:
                stats["dpk_entries_scanned"] = int(stats["dpk_entries_scanned"]) + 1
                continue
            scanner = SlidingShaderScanner(
                container=container,
                entry=rel_lower,
                source_label=f"{container}:{rel_lower}",
                found=found,
                stats=stats,
            )
            if _peek_is_koei_chunked(f, off, sz):
                stream_koei_chunked_file(f, off, sz, scanner, stats)
                stats["dpk_koei_decompressed"] = int(stats["dpk_koei_decompressed"]) + 1
            else:
                stream_raw_file(f, off, sz, scanner)
            stats["dpk_entries_scanned"] = int(stats["dpk_entries_scanned"]) + 1

    stats["dpk_archives_scanned"] = int(stats["dpk_archives_scanned"]) + 1
    return True


def _scan_single_loose_file(
    p: Path,
    rel_posix: str,
    found: Dict[str, dict],
    stats: Dict[str, object],
) -> None:
    try:
        sz = p.stat().st_size
        if sz < 12:
            return
        with p.open("rb") as f:
            scanner = SlidingShaderScanner(
                container=rel_posix,
                entry=rel_posix.lower(),
                source_label=rel_posix,
                found=found,
                stats=stats,
            )
            if _peek_is_koei_chunked(f, 0, sz):
                stream_koei_chunked_file(f, 0, sz, scanner, stats)
                stats["loose_koei_decompressed"] = int(stats["loose_koei_decompressed"]) + 1
            else:
                stream_raw_file(f, 0, sz, scanner)
        stats["loose_files_scanned"] = int(stats["loose_files_scanned"]) + 1
    except OSError:
        stats["corrupt_chunks"] = int(stats["corrupt_chunks"]) + 1


def scan_dpks_and_extra_dirs(
    dw8_dir: Path,
    found: Dict[str, dict],
    stats: Dict[str, object],
) -> None:
    """Scan all DW8DPK01 archives and loose RES/RES_EMP/SHADER files."""
    covered_rels: Set[str] = set()

    # 1. Scan all *.dpk archives in root (sorted for determinism)
    dpk_files = sorted(
        (p for p in dw8_dir.iterdir() if p.is_file() and p.suffix.lower() == ".dpk"),
        key=lambda p: p.name.lower(),
    )
    for dpk_p in dpk_files:
        scan_dpk_file(dpk_p, found, stats, covered_rels=covered_rels)

    # 2. Scan loose RES/, RES_EMP/, SHADER/, shaders/, and standalone root shader dumps
    for sub in ("RES", "RES_EMP", "SHADER", "shaders", "."):
        base = dw8_dir / sub
        if not base.is_dir():
            continue
        if sub == ".":
            for p in sorted(base.iterdir(), key=lambda x: x.name.lower()):
                if not p.is_file():
                    continue
                low = p.name.lower()
                if low.startswith("linkdata") or low.endswith(".dpk"):
                    continue
                if low.endswith((".vs3", ".ps3", ".vs2", ".ps2", ".dxbc")):
                    _scan_single_loose_file(p, p.name, found, stats)
            continue

        for root, dirs, files in os.walk(base):
            dirs.sort(key=str.lower)
            for fn in sorted(files, key=str.lower):
                low = fn.lower()
                if low.endswith(_SKIP_RES_MEDIA_EXTS):
                    continue
                p = Path(root) / fn
                rel_posix = p.relative_to(dw8_dir).as_posix()
                rel_lower = rel_posix.lower()
                # Skip loose DLC already scanned verbatim from a verified DW8DPK01 archive
                if rel_lower in covered_rels:
                    continue
                # Skip huge ASF/WMV movie and _L1G BGM files in RES/ unless they are DLC/chunked
                if sub == "RES" and low.endswith(".bin"):
                    first = low[0]
                    if first in ("h", "m", "j", "b") and not pack_dlc.is_dlc_filename(fn):
                        continue
                _scan_single_loose_file(p, rel_posix, found, stats)


def build_manifest(found: Dict[str, dict], stats: Dict[str, object]) -> Tuple[dict, int, int]:
    vs_cnt = 0
    ps_cnt = 0
    manifest_entries = []
    for sha, info in sorted(found.items(), key=lambda kv: (kv[1]["stage"], kv[0])):
        ext = "ps3" if info["stage"] == "ps" else "vs3"
        fname = f"{info['stage']}_{sha[:16]}.{ext}"
        if info["stage"] == "ps":
            ps_cnt += 1
        else:
            vs_cnt += 1
        manifest_entries.append({
            "file": fname,
            "sha256": sha,
            "stage": info["stage"],
            "version": info["version"],
            "size_bytes": info["size_bytes"],
            "source": info["source"],
            "container": info.get("container", ""),
            "entry": info.get("entry", ""),
            "offset": info.get("offset", 0),
            "offset_hex": info.get("offset_hex", "0x0"),
        })

    peak_rss = _get_peak_rss_bytes()
    manifest = {
        "total": len(manifest_entries),
        "vs_count": vs_cnt,
        "ps_count": ps_cnt,
        "false_positives_rejected": int(stats["false_positives_rejected"]),
        "truncated_rejected": int(stats["truncated_rejected"]),
        "corrupt_chunks": int(stats["corrupt_chunks"]),
        "dpk_errors": list(stats["dpk_errors"]),
        "linkdata_entries_total": int(stats["linkdata_entries_total"]),
        "linkdata_entries_scanned": int(stats["linkdata_entries_scanned"]),
        "linkdata_large_entries_scanned": int(stats["linkdata_large_entries_scanned"]),
        "linkdata_skipped": int(stats["linkdata_skipped"]),
        "linkdata_empty_slots": int(stats["linkdata_empty_slots"]),
        "linkdata_per_bin_skipped": dict(stats["linkdata_per_bin_skipped"]),
        "dpk_archives_scanned": int(stats["dpk_archives_scanned"]),
        "dpk_entries_scanned": int(stats["dpk_entries_scanned"]),
        "dpk_koei_decompressed": int(stats["dpk_koei_decompressed"]),
        "loose_files_scanned": int(stats["loose_files_scanned"]),
        "loose_koei_decompressed": int(stats["loose_koei_decompressed"]),
        "peak_rss_bytes": peak_rss,
        "peak_rss_mib": round(peak_rss / (1024.0 * 1024.0), 2),
        "shaders": manifest_entries,
    }
    return manifest, vs_cnt, ps_cnt


def main() -> int:
    ap = argparse.ArgumentParser(description="Extract DW8 SM2/SM3 shaders to directory.")
    ap.add_argument("pos_dw8_dir", nargs="?", help="Path to DW8_Canonical or dump directory")
    ap.add_argument("pos_out_dir", nargs="?", help="Output directory (e.g. build/extracted_shaders)")
    ap.add_argument("--dw8-dir", dest="opt_dw8_dir", help="Path to DW8_Canonical or dump directory")
    ap.add_argument("--out-dir", dest="opt_out_dir", help="Output directory (e.g. build/extracted_shaders)")
    ap.add_argument(
        "--max-entry-mb",
        type=int,
        default=0,
        help="Optional max LINKDATA entry size in MB (0 = unlimited streaming scan)",
    )
    args = ap.parse_args()
    args.dw8_dir = args.opt_dw8_dir or args.pos_dw8_dir
    args.out_dir = args.opt_out_dir or args.pos_out_dir
    if not args.dw8_dir or not args.out_dir:
        ap.error("Both dw8_dir and out_dir are required (positional or via --dw8-dir / --out-dir)")

    dw8_dir = Path(args.dw8_dir)
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    found: Dict[str, dict] = {}
    stats = new_stats()
    single_dpk_failed = False

    if dw8_dir.is_dir():
        scan_linkdata(dw8_dir, found, stats, args.max_entry_mb)
        scan_dpks_and_extra_dirs(dw8_dir, found, stats)
    elif dw8_dir.is_file():
        if dw8_dir.suffix.lower() == ".dpk":
            if not scan_dpk_file(dw8_dir, found, stats):
                single_dpk_failed = True
        else:
            _scan_single_loose_file(dw8_dir, dw8_dir.name, found, stats)
    else:
        print(f"ERROR: --dw8-dir not found: {dw8_dir}", file=sys.stderr)
        return 1

    manifest, vs_cnt, ps_cnt = build_manifest(found, stats)
    for entry in manifest["shaders"]:
        info = found[entry["sha256"]]
        (out_dir / entry["file"]).write_bytes(info["blob"])

    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    print(
        f"[extract_dw8_shaders] extracted {manifest['total']} unique shaders "
        f"(VS={vs_cnt}, PS={ps_cnt}) | "
        f"fp_rejected={manifest['false_positives_rejected']} "
        f"trunc_rejected={manifest['truncated_rejected']} "
        f"corrupt_chunks={manifest['corrupt_chunks']} "
        f"linkdata_skipped={manifest['linkdata_skipped']} "
        f"linkdata_large={manifest['linkdata_large_entries_scanned']} "
        f"dpk_entries={manifest['dpk_entries_scanned']} "
        f"loose_koei={manifest['loose_koei_decompressed']} "
        f"peak_rss={manifest['peak_rss_mib']:.1f}MiB -> {out_dir}"
    )
    if single_dpk_failed:
        return 3
    return 0 if manifest["total"] > 0 else 2


if __name__ == "__main__":
    sys.exit(main())
