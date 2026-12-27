#!/usr/bin/env python3
"""Extract unique SM1/2/3 D3D9 vertex & pixel shaders from DW8 assets.

Supports:
  1. LINKDATA.IDX + LINKDATA0..3.BIN (Koei chunked zlib & raw archives)
  2. Unpacked RES/ or DW8_DLC_*.dpk files
  3. Runtime dump directories (--dump-shaders / raw *.vs3/*.ps3/*.bin)

Deduplicates shaders by SHA-256 and writes:
  <out_dir>/vs_<sha16>.vs3
  <out_dir>/ps_<sha16>.ps3
  <out_dir>/manifest.json
"""

import argparse
import hashlib
import json
import os
import struct
import sys
import zlib
from pathlib import Path

VALID_VERSIONS = {
    0xFFFE0101,
    0xFFFE0200, 0xFFFE0201,
    0xFFFE0300,
    0xFFFF0101, 0xFFFF0102, 0xFFFF0103, 0xFFFF0104,
    0xFFFF0200, 0xFFFF0201,
    0xFFFF0300,
}

# Known SM1/2/3 opcodes (d3d9types.h)
VALID_OPCODES = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47,
    48, 49, 50, 51, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75,
    76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91,
    92, 93, 94, 95, 96, 0xFFFD, 0xFFFE, 0xFFFF,
}

NEEDLES = [struct.pack("<I", v) for v in VALID_VERSIONS]


def parse_sm_stream_end(buf: bytes, start: int) -> int:
    """Validate D3D9 shader token stream starting at `start`. Returns end byte offset or -1."""
    n = len(buf)
    if start + 12 > n:
        return -1
    ver = struct.unpack_from("<I", buf, start)[0]
    if ver not in VALID_VERSIONS:
        return -1
    major = (ver >> 8) & 0xFF
    pos = start + 4
    limit = min(n, start + 65536)
    inst_count = 0
    dcl_count = 0
    seen_ctab = False

    while pos + 4 <= limit:
        tok = struct.unpack_from("<I", buf, pos)[0]
        if tok == 0x0000FFFF:
            if inst_count >= 1 or (seen_ctab and dcl_count >= 1):
                return pos + 4
            return -1
        op = tok & 0xFFFF
        if op == 0xFFFE:  # Comment
            dw_cnt = (tok >> 16) & 0x7FFF
            if dw_cnt == 0 or pos + 4 + dw_cnt * 4 > limit:
                return -1
            if not seen_ctab and dw_cnt >= 1 and pos + 8 <= limit:
                if buf[pos + 4:pos + 8] == b"CTAB":
                    seen_ctab = True
            pos += 4 + dw_cnt * 4
            continue
        if op not in VALID_OPCODES:
            return -1
        if major >= 2:
            dw_cnt = (tok >> 24) & 0x0F
            # Validate instruction token count fits bounds
            if dw_cnt > 8:
                return -1
            if pos + 4 + dw_cnt * 4 > limit:
                return -1
            if op == 0x001F:  # DCL
                if dw_cnt != 2:
                    return -1
                dcl_count += 1
            elif op == 0x0051:  # DEF
                if dw_cnt != 5:
                    return -1
            elif op in (0x0052, 0x0053):  # DEFI / DEFB
                pass
            else:
                inst_count += 1
            # Quick sanity check on parameter tokens (bit 31 must be set on src/dst params in SM2/3, except special ops)
            if dw_cnt > 0 and op not in (0x001F, 0x0051, 0x0052, 0x0053, 0xFFFD):
                for j in range(dw_cnt):
                    p = struct.unpack_from("<I", buf, pos + 4 + j * 4)[0]
                    # In SM2/3, parameter tokens have bit 31 set unless they are immediate float/int
                    # or relative address token (bit 31 set too). Only DEF/DEFI/DEFB/LABEL/TEXKILL(1) have params.
                    if (p & 0x80000000) == 0 and op not in (0x0026,):
                        return -1
            pos += 4 + dw_cnt * 4
        else:
            # SM1: fixed length by opcode class is uncommon in DW8, allow conservative scan
            return -1
    return -1


def scan_buffer_for_shaders(buf: bytes, source_tag: str, found: dict) -> int:
    """Scan arbitrary bytes (unaligned-safe) for valid SM2/SM3 D3D9 shader blobs."""
    added = 0
    for needle in NEEDLES:
        idx = 0
        while True:
            idx = buf.find(needle, idx)
            if idx < 0:
                break
            end = parse_sm_stream_end(buf, idx)
            if end > idx:
                blob = buf[idx:end]
                ver = struct.unpack_from("<I", blob, 0)[0]
                is_ps = (ver >> 16) == 0xFFFF
                sha = hashlib.sha256(blob).hexdigest()
                if sha not in found:
                    found[sha] = {
                        "sha256": sha,
                        "stage": "ps" if is_ps else "vs",
                        "version": f"0x{ver:08X}",
                        "size_bytes": len(blob),
                        "source": f"{source_tag}@0x{idx:X}",
                        "blob": blob,
                    }
                    added += 1
                idx = end
            else:
                idx += 4
    return added


def decompress_koei_chunked(raw: bytes, max_decomp_bytes: int = 32 * 1024 * 1024) -> bytes:
    """Decompress Koei chunked zlib format found in LINKDATA*.BIN."""
    if len(raw) < 12:
        return b""
    chunk_sz, num_chunks, total_dsz = struct.unpack_from("<III", raw, 0)
    if num_chunks == 0 or num_chunks > 8192 or total_dsz == 0 or total_dsz > max_decomp_bytes:
        return b""
    hdr_end = 12 + num_chunks * 4
    if hdr_end > len(raw):
        return b""
    chunk_sizes = struct.unpack_from(f"<{num_chunks}I", raw, 12)
    off = (hdr_end + 0x7F) & ~0x7F
    out = bytearray()
    for cs in chunk_sizes:
        if off + 4 > len(raw):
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


def scan_linkdata(dw8_dir: Path, found: dict, max_entry_mb: int) -> None:
    idx_path = dw8_dir / "LINKDATA.IDX"
    if not idx_path.is_file():
        return
    idx_data = idx_path.read_bytes()
    rec_count = len(idx_data) // 32
    records = [struct.unpack_from("<QQQQ", idx_data, i * 32) for i in range(rec_count)]

    # Split archive indices wherever offset resets to 0
    bin_idx = 0
    bins = {}
    for i in range(4):
        p = dw8_dir / f"LINKDATA{i}.BIN"
        if p.is_file():
            bins[i] = open(p, "rb")

    try:
        prev_off = -1
        max_bytes = max_entry_mb * 1024 * 1024
        for i, (off, dsz, csz, flag) in enumerate(records):
            if i > 0 and off < prev_off:
                bin_idx += 1
            prev_off = off
            if bin_idx not in bins:
                continue
            if dsz == 0 or dsz > max_bytes:
                continue
            read_sz = csz if (flag == 1 and csz > 0) else dsz
            if read_sz > max_bytes:
                continue
            f = bins[bin_idx]
            f.seek(off)
            raw = f.read(read_sz)
            if flag == 1:
                buf = decompress_koei_chunked(raw, max_bytes)
                if not buf:
                    continue
            else:
                buf = raw
            # Fast prefilter before full scan
            if b"\x00\x03\xfe\xff" in buf or b"\x00\x03\xff\xff" in buf or \
               b"\x00\x02\xfe\xff" in buf or b"\x00\x02\xff\xff" in buf or \
               b"\x01\x02\xfe\xff" in buf or b"\x01\x02\xff\xff" in buf:
                scan_buffer_for_shaders(buf, f"LINKDATA{bin_idx}[{i}]", found)
    finally:
        for f in bins.values():
            f.close()


def scan_extra_dirs(dw8_dir: Path, found: dict) -> None:
    # Scan RES/ and any standalone shader dump files
    for sub in ("RES", "SHADER", "shaders", "."):
        base = dw8_dir / sub
        if not base.is_dir():
            continue
        for root, _, files in os.walk(base):
            for fn in files:
                low = fn.lower()
                if sub == "." and not (low.endswith(".dpk") or low.endswith(".vs3") or low.endswith(".ps3") or low.endswith(".dxbc") or low.endswith(".bin")):
                    continue
                if low.startswith("linkdata"):
                    continue
                p = Path(root) / fn
                try:
                    sz = p.stat().st_size
                    if sz < 12 or sz > 64 * 1024 * 1024:
                        continue
                    data = p.read_bytes()
                    scan_buffer_for_shaders(data, str(p.relative_to(dw8_dir)), found)
                except OSError:
                    pass


def main() -> int:
    ap = argparse.ArgumentParser(description="Extract DW8 SM2/SM3 shaders to directory.")
    ap.add_argument("pos_dw8_dir", nargs="?", help="Path to DW8_RP6_Test/DW8 or dump directory")
    ap.add_argument("pos_out_dir", nargs="?", help="Output directory (e.g. build/extracted_shaders)")
    ap.add_argument("--dw8-dir", dest="opt_dw8_dir", help="Path to DW8_RP6_Test/DW8 or dump directory")
    ap.add_argument("--out-dir", dest="opt_out_dir", help="Output directory (e.g. build/extracted_shaders)")
    ap.add_argument("--max-entry-mb", type=int, default=16, help="Max LINKDATA entry size in MB to scan")
    args = ap.parse_args()
    args.dw8_dir = args.opt_dw8_dir or args.pos_dw8_dir
    args.out_dir = args.opt_out_dir or args.pos_out_dir
    if not args.dw8_dir or not args.out_dir:
        ap.error("Both dw8_dir and out_dir are required (positional or via --dw8-dir / --out-dir)")

    dw8_dir = Path(args.dw8_dir)
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    found = {}
    if dw8_dir.is_dir():
        scan_linkdata(dw8_dir, found, args.max_entry_mb)
        scan_extra_dirs(dw8_dir, found)
    elif dw8_dir.is_file():
        scan_buffer_for_shaders(dw8_dir.read_bytes(), dw8_dir.name, found)
    else:
        print(f"ERROR: --dw8-dir not found: {dw8_dir}", file=sys.stderr)
        return 1

    vs_cnt = 0
    ps_cnt = 0
    manifest_entries = []
    for sha, info in sorted(found.items(), key=lambda kv: (kv[1]["stage"], kv[0])):
        ext = "ps3" if info["stage"] == "ps" else "vs3"
        fname = f"{info['stage']}_{sha[:16]}.{ext}"
        (out_dir / fname).write_bytes(info["blob"])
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
        })

    manifest = {
        "total": len(manifest_entries),
        "vs_count": vs_cnt,
        "ps_count": ps_cnt,
        "shaders": manifest_entries,
    }
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    print(f"[extract_dw8_shaders] extracted {len(manifest_entries)} unique shaders "
          f"(VS={vs_cnt}, PS={ps_cnt}) -> {out_dir}")
    return 0 if len(manifest_entries) > 0 else 2


if __name__ == "__main__":
    sys.exit(main())
