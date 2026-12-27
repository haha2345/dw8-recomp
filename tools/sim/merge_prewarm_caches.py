#!/usr/bin/env python3
"""
tools/sim/merge_prewarm_caches.py

Merge and deduplicate N per-shard dw8-recomp Vulkan prewarm cache directories:
  - shaders_v1.dw8spv        (dw8_spv_cache_header_t + dw8_spv_cache_entry_t[])
  - pso_manifest_0x*.dw8vk   (always includes pso_manifest_0x8034A01F.dw8vk)

Binary layouts match runtime/vk_adreno/vk_adreno_internal.h,
tools/shader_lift/sm3_spv_emit.h, and runtime/vk_adreno/vk_adreno_core.cpp 100%.
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import struct
import sys
from typing import Dict, List, Optional, Tuple

# Exact constants from tools/shader_lift/sm3_spv_emit.h & vk_adreno_internal.h
SPV_CACHE_MAGIC = 0x56505338        # "8SPV"
SPV_CACHE_VERSION = 2
SPIRV_WORD_MAGIC = 0x07230203
ADRENO840_DRIVER_VERSION = 0x8034A01F

SPV_HDR_STRUCT = struct.Struct("<IIII")          # 16 bytes
SPV_ENT_STRUCT = struct.Struct("<Q13I4x")        # 64 bytes (4B trailing pad for uint64 align)

PSO_CACHE_MAGIC = 0x32563844        # "D8V2"
VATR_MAGIC = 0x52544156             # "VATR"
PSO_HDR_STRUCT = struct.Struct("<III")           # 12 bytes
PSO_KEY_SIZE = 64                                # static_assert(sizeof(PsoKey) == 64)
VATR_DESC_SIZE = 20                              # location, stream, offset, format, stride
MAX_VATR_COUNT = 32
U32_STRUCT = struct.Struct("<I")

# M2.4 (WP-B3): user_learned.dw8vk variable-length CRC32C-framed "D8V2" 64B PsoKey records
USER_LEARNED_FILENAME = "user_learned.dw8vk"
USER_LEARNED_REC_MAGIC = 0x4C524E31              # "1NRL" / LRN1
USER_LEARNED_PREFIX_STRUCT = struct.Struct("<II64sII")  # 80 bytes: magic_rec, total_bytes, PsoKey(64B), opt_hash32, attr_count


def _build_crc32c_table() -> Tuple[int, ...]:
    tab: List[int] = []
    for i in range(256):
        crc = i
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0x82F63B78
            else:
                crc >>= 1
        tab.append(crc)
    return tuple(tab)


_CRC32C_TAB = _build_crc32c_table()


def compute_crc32c(data: bytes) -> int:
    """Castagnoli CRC32C (reflected polynomial 0x82F63B78), matching pso_crc32c in vk_pso_prewarm.cpp."""
    crc = 0xFFFFFFFF
    tab = _CRC32C_TAB
    for b in data:
        crc = tab[(crc ^ b) & 0xFF] ^ (crc >> 8)
    return (crc ^ 0xFFFFFFFF) & 0xFFFFFFFF


def build_user_learned_record(pso_key_64b: bytes, options_hash32: int, vatr_blob: bytes = b"") -> bytes:
    """Serialize one CRC32C-protected user_learned.dw8vk record."""
    if len(pso_key_64b) != PSO_KEY_SIZE:
        raise ValueError(f"PsoKey must be {PSO_KEY_SIZE} bytes, got {len(pso_key_64b)}")
    if (len(vatr_blob) % VATR_DESC_SIZE) != 0:
        raise ValueError(f"vatr_blob length {len(vatr_blob)} is not a multiple of {VATR_DESC_SIZE}")
    acnt = len(vatr_blob) // VATR_DESC_SIZE
    if acnt > MAX_VATR_COUNT:
        raise ValueError(f"attr_count {acnt} exceeds {MAX_VATR_COUNT}")
    total_bytes = USER_LEARNED_PREFIX_STRUCT.size + len(vatr_blob) + 4
    body = USER_LEARNED_PREFIX_STRUCT.pack(
        USER_LEARNED_REC_MAGIC,
        total_bytes,
        pso_key_64b,
        options_hash32 & 0xFFFFFFFF,
        acnt,
    ) + vatr_blob
    crc = compute_crc32c(body)
    return body + U32_STRUCT.pack(crc)


def parse_user_learned(path: str) -> Tuple[Dict[bytes, bytes], int, int, int]:
    """Parse user_learned.dw8vk sequentially.

    Returns (dedup_entries, valid_record_count, valid_prefix_bytes, bad_tail_flag).
    Stops at the first truncated or CRC32C-corrupted tail record while preserving all
    valid earlier records.
    """
    with open(path, "rb") as f:
        raw = f.read()

    merged: Dict[bytes, bytes] = {}
    valid_records = 0
    pos = 0
    n = len(raw)
    bad_tail = 0

    while pos < n:
        if pos + USER_LEARNED_PREFIX_STRUCT.size + 4 > n:
            bad_tail = 1
            break
        magic_rec, total_bytes, pso_key, opt_hash32, acnt = USER_LEARNED_PREFIX_STRUCT.unpack_from(raw, pos)
        expected_total = USER_LEARNED_PREFIX_STRUCT.size + acnt * VATR_DESC_SIZE + 4
        if (
            magic_rec != USER_LEARNED_REC_MAGIC
            or acnt > MAX_VATR_COUNT
            or total_bytes != expected_total
            or pos + total_bytes > n
            or opt_hash32 == 0
        ):
            bad_tail = 1
            break
        stored_crc = U32_STRUCT.unpack_from(raw, pos + total_bytes - 4)[0]
        calc_crc = compute_crc32c(raw[pos:pos + total_bytes - 4])
        if calc_crc != stored_crc:
            bad_tail = 1
            break
        vatr_off = pos + USER_LEARNED_PREFIX_STRUCT.size
        vatr_bytes = raw[vatr_off:vatr_off + acnt * VATR_DESC_SIZE]
        prev = merged.get(pso_key)
        if prev is None or (len(prev) == 0 and len(vatr_bytes) > 0) or len(vatr_bytes) > 0:
            merged[pso_key] = vatr_bytes
        valid_records += 1
        pos += total_bytes

    return merged, valid_records, pos, bad_tail


def _atomic_write_bytes(path: str, data: bytes) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    tmp_path = f"{path}.tmp"
    with open(tmp_path, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp_path, path)


SpvDualKey = Tuple[int, int]


def parse_spv_cache(path: str) -> Tuple[int, Dict[SpvDualKey, Tuple[tuple, bytes]], int]:
    """Return (driver_version, {(bytecode_hash64, options_hash32): (entry_fields, spv_bytes)}, corrupt_count).

    Frozen .dw8spv v2 contract (RT-02 / NEW-B04):
      - 16 B header: magic == 0x56505338 ('8SPV'), version == 2
      - 64 B entry (<Q13I4x): options_hash32 MUST be non-zero; options_hash32 == 0 is flagged/rejected as corrupt.
    """
    with open(path, "rb") as f:
        raw = f.read()

    if len(raw) < SPV_HDR_STRUCT.size:
        return 0, {}, 1

    magic, version, driver_version, entry_count = SPV_HDR_STRUCT.unpack_from(raw, 0)
    if magic != SPV_CACHE_MAGIC or version != SPV_CACHE_VERSION:
        return driver_version, {}, 1

    tbl_end = SPV_HDR_STRUCT.size + entry_count * SPV_ENT_STRUCT.size
    if tbl_end > len(raw):
        return driver_version, {}, 1

    entries: Dict[SpvDualKey, Tuple[tuple, bytes]] = {}
    corrupt = 0
    for i in range(entry_count):
        off = SPV_HDR_STRUCT.size + i * SPV_ENT_STRUCT.size
        fields = SPV_ENT_STRUCT.unpack_from(raw, off)
        bhash = fields[0]
        opt_h = fields[1]
        spv_off = fields[12]
        spv_wc = fields[13]
        spv_len = spv_wc * 4

        if opt_h == 0:
            corrupt += 1
            continue
        if spv_wc < 5 or (spv_off & 3) != 0 or spv_off < tbl_end or spv_off + spv_len > len(raw):
            corrupt += 1
            continue
        spv_bytes = raw[spv_off:spv_off + spv_len]
        if U32_STRUCT.unpack_from(spv_bytes, 0)[0] != SPIRV_WORD_MAGIC:
            corrupt += 1
            continue
        entries[(bhash, opt_h)] = (fields, spv_bytes)

    return driver_version, entries, corrupt


def build_spv_cache(driver_version: int, entries: Dict[SpvDualKey, Tuple[tuple, bytes]]) -> bytes:
    """Serialize deduplicated SPIR-V entries deterministically sorted by (bytecode_hash64, options_hash32)."""
    sorted_keys: List[SpvDualKey] = []
    for raw_k, (fields, _spv_bytes) in entries.items():
        if isinstance(raw_k, tuple):
            bhash, opt_h = int(raw_k[0]), int(raw_k[1])
        else:
            bhash, opt_h = int(raw_k), int(fields[1])
        if opt_h == 0:
            raise ValueError(f"Refusing to serialize .dw8spv v2 entry with options_hash32 == 0 (hash=0x{bhash:016X})")
        sorted_keys.append((bhash, opt_h))
    sorted_keys.sort()

    # Map normalized dual keys back to entries
    norm_entries: Dict[SpvDualKey, Tuple[tuple, bytes]] = {}
    for raw_k, val in entries.items():
        k = (int(raw_k[0]), int(raw_k[1])) if isinstance(raw_k, tuple) else (int(raw_k), int(val[0][1]))
        norm_entries[k] = val

    tbl_offset = SPV_HDR_STRUCT.size + len(sorted_keys) * SPV_ENT_STRUCT.size

    hdr = SPV_HDR_STRUCT.pack(SPV_CACHE_MAGIC, SPV_CACHE_VERSION, driver_version, len(sorted_keys))
    tbl_parts: List[bytes] = []
    blob_parts: List[bytes] = []
    cur_off = tbl_offset

    for k in sorted_keys:
        fields, spv_bytes = norm_entries[k]
        spv_wc = len(spv_bytes) // 4
        # fields = (bhash, opt_h, is_ps, in_m, out_m, samp_m, cube_m, vol_m,
        #           ubo_cnt, vs_out, ps_in, flags, old_off, old_wc)
        tbl_parts.append(SPV_ENT_STRUCT.pack(
            fields[0], fields[1], fields[2], fields[3], fields[4], fields[5],
            fields[6], fields[7], fields[8], fields[9], fields[10], fields[11],
            cur_off, spv_wc,
        ))
        blob_parts.append(spv_bytes)
        cur_off += len(spv_bytes)

    return b"".join([hdr, *tbl_parts, *blob_parts])


def parse_pso_manifest(path: str) -> Tuple[int, Dict[bytes, bytes], int]:
    """Return (driver_version, {pso_key_64b: vatr_blob_bytes}, corrupt_count).

    vatr_blob_bytes is raw (acnt * 20) bytes (empty b"" if no vertex attrs).
    """
    with open(path, "rb") as f:
        raw = f.read()

    if len(raw) < PSO_HDR_STRUCT.size:
        return 0, {}, 1

    magic, driver_version, count = PSO_HDR_STRUCT.unpack_from(raw, 0)
    if magic != PSO_CACHE_MAGIC:
        return driver_version, {}, 1

    keys_end = PSO_HDR_STRUCT.size + count * PSO_KEY_SIZE
    if keys_end > len(raw):
        return driver_version, {}, 1

    keys: List[bytes] = []
    for k in range(count):
        koff = PSO_HDR_STRUCT.size + k * PSO_KEY_SIZE
        keys.append(raw[koff:koff + PSO_KEY_SIZE])

    vatrs: List[bytes] = [b""] * count
    corrupt = 0

    if keys_end + 4 <= len(raw):
        vmagic = U32_STRUCT.unpack_from(raw, keys_end)[0]
        if vmagic == VATR_MAGIC:
            off = keys_end + 4
            for k in range(count):
                if off + 4 > len(raw):
                    corrupt += 1
                    break
                acnt = U32_STRUCT.unpack_from(raw, off)[0]
                off += 4
                if acnt > MAX_VATR_COUNT:
                    corrupt += 1
                    break
                ablob_len = acnt * VATR_DESC_SIZE
                if off + ablob_len > len(raw):
                    corrupt += 1
                    break
                vatrs[k] = raw[off:off + ablob_len]
                off += ablob_len
            if off != len(raw):
                corrupt += 1
        elif keys_end != len(raw):
            corrupt += 1

    merged: Dict[bytes, bytes] = {}
    for key_bytes, vatr_bytes in zip(keys, vatrs):
        prev = merged.get(key_bytes)
        if prev is None or (len(prev) == 0 and len(vatr_bytes) > 0):
            merged[key_bytes] = vatr_bytes

    return driver_version, merged, corrupt


def build_pso_manifest(driver_version: int, entries: Dict[bytes, bytes]) -> bytes:
    """Serialize deduplicated PSO keys and VATR descriptors deterministically sorted."""
    sorted_keys = sorted(entries.keys())
    parts: List[bytes] = [
        PSO_HDR_STRUCT.pack(PSO_CACHE_MAGIC, driver_version, len(sorted_keys)),
        *sorted_keys,
        U32_STRUCT.pack(VATR_MAGIC),
    ]
    for k in sorted_keys:
        vblob = entries[k]
        acnt = len(vblob) // VATR_DESC_SIZE
        parts.append(U32_STRUCT.pack(acnt))
        if acnt > 0:
            parts.append(vblob)
    return b"".join(parts)


def verify_directory(prewarm_dir: str, strict: bool = False) -> dict:
    """Validate all shaders_v1.dw8spv, pso_manifest_0x*.dw8vk, and user_learned.dw8vk files in a directory."""
    stats = {
        "dir": prewarm_dir,
        "spv_count": 0,
        "spv_bytes": 0,
        "spv_corrupt": 0,
        "pso_manifests": {},
        "user_learned": None,
        "user_learned_bad_tails": 0,
        "total_corrupt": 0,
    }
    spv_path = os.path.join(prewarm_dir, "shaders_v1.dw8spv")
    if os.path.isfile(spv_path):
        drv, spv_entries, bad = parse_spv_cache(spv_path)
        stats["spv_driver"] = f"0x{drv:08X}"
        stats["spv_count"] = len(spv_entries)
        stats["spv_bytes"] = os.path.getsize(spv_path)
        stats["spv_corrupt"] = bad
        stats["total_corrupt"] += bad

    for pso_path in sorted(glob.glob(os.path.join(prewarm_dir, "pso_manifest_0x*.dw8vk"))):
        name = os.path.basename(pso_path)
        drv, pso_entries, bad = parse_pso_manifest(pso_path)
        non_empty_vatr = sum(1 for v in pso_entries.values() if len(v) > 0)
        stats["pso_manifests"][name] = {
            "driver_version": f"0x{drv:08X}",
            "pso_count": len(pso_entries),
            "non_empty_vatr": non_empty_vatr,
            "bytes": os.path.getsize(pso_path),
            "corrupt": bad,
        }
        stats["total_corrupt"] += bad

    ul_path = os.path.join(prewarm_dir, USER_LEARNED_FILENAME)
    if os.path.isfile(ul_path):
        ul_entries, ul_recs, ul_valid_bytes, ul_bad_tail = parse_user_learned(ul_path)
        ul_size = os.path.getsize(ul_path)
        stats["user_learned"] = {
            "valid_records": ul_recs,
            "unique_pso_count": len(ul_entries),
            "valid_prefix_bytes": ul_valid_bytes,
            "bytes": ul_size,
            "bad_tail": ul_bad_tail,
            "bad_tail_bytes": ul_size - ul_valid_bytes,
        }
        stats["user_learned_bad_tails"] += ul_bad_tail
        if strict:
            stats["total_corrupt"] += ul_bad_tail

    return stats


def merge_prewarm_dirs(
    input_dirs: List[str],
    out_dir: str,
    target_driver_version: int = ADRENO840_DRIVER_VERSION,
    merge_all_drivers: bool = True,
    strict: bool = False,
) -> dict:
    """Merge N shard prewarm directories atomically into out_dir."""
    merged_spv: Dict[SpvDualKey, Tuple[tuple, bytes]] = {}
    merged_pso_by_drv: Dict[int, Dict[bytes, bytes]] = {}
    spv_dups = 0
    pso_dups = 0
    user_learned_records_merged = 0
    user_learned_bad_tails = 0
    corrupt_total = 0
    shard_reports: List[dict] = []

    for d in input_dirs:
        if not os.path.isdir(d):
            shard_reports.append({"dir": d, "status": "missing"})
            continue

        rep = {
            "dir": d,
            "spv_loaded": 0,
            "pso_files": {},
            "user_learned_records": 0,
            "user_learned_unique": 0,
            "user_learned_bad_tail": 0,
            "corrupt": 0,
        }
        spv_path = os.path.join(d, "shaders_v1.dw8spv")
        if os.path.isfile(spv_path):
            _drv, entries, bad = parse_spv_cache(spv_path)
            rep["spv_loaded"] = len(entries)
            rep["corrupt"] += bad
            corrupt_total += bad
            for h, val in entries.items():
                if h in merged_spv:
                    spv_dups += 1
                    # Prefer valid entry with non-empty SPIR-V (larger payload only if previous was truncated)
                    prev_bytes = merged_spv[h][1]
                    if len(val[1]) > 0 and len(prev_bytes) == 0:
                        merged_spv[h] = val
                else:
                    merged_spv[h] = val

        shard_drivers: List[int] = []
        for pso_path in sorted(glob.glob(os.path.join(d, "pso_manifest_0x*.dw8vk"))):
            drv, entries, bad = parse_pso_manifest(pso_path)
            rep["pso_files"][os.path.basename(pso_path)] = len(entries)
            rep["corrupt"] += bad
            corrupt_total += bad
            if not merge_all_drivers and drv != target_driver_version:
                continue
            if drv not in shard_drivers:
                shard_drivers.append(drv)
            bucket = merged_pso_by_drv.setdefault(drv, {})
            for pk, vblob in entries.items():
                if pk in bucket:
                    pso_dups += 1
                    if len(bucket[pk]) == 0 and len(vblob) > 0:
                        bucket[pk] = vblob
                else:
                    bucket[pk] = vblob

        ul_path = os.path.join(d, USER_LEARNED_FILENAME)
        if os.path.isfile(ul_path):
            ul_entries, ul_recs, _ul_valid_bytes, ul_bad_tail = parse_user_learned(ul_path)
            rep["user_learned_records"] = ul_recs
            rep["user_learned_unique"] = len(ul_entries)
            rep["user_learned_bad_tail"] = ul_bad_tail
            user_learned_records_merged += ul_recs
            user_learned_bad_tails += ul_bad_tail
            if strict and ul_bad_tail:
                rep["corrupt"] += ul_bad_tail
                corrupt_total += ul_bad_tail

            if ul_entries:
                target_drvs = list(shard_drivers)
                if target_driver_version not in target_drvs:
                    target_drvs.append(target_driver_version)
                for drv in target_drvs:
                    if not merge_all_drivers and drv != target_driver_version:
                        continue
                    bucket = merged_pso_by_drv.setdefault(drv, {})
                    for pk, vblob in ul_entries.items():
                        if pk in bucket:
                            pso_dups += 1
                            if len(bucket[pk]) == 0 and len(vblob) > 0:
                                bucket[pk] = vblob
                        else:
                            bucket[pk] = vblob

        shard_reports.append(rep)

    os.makedirs(out_dir, exist_ok=True)
    written_files: List[str] = []

    if merged_spv:
        spv_blob = build_spv_cache(target_driver_version, merged_spv)
        dst = os.path.join(out_dir, "shaders_v1.dw8spv")
        _atomic_write_bytes(dst, spv_blob)
        written_files.append(dst)

    for drv in sorted(merged_pso_by_drv.keys()):
        entries = merged_pso_by_drv[drv]
        if not entries:
            continue
        pso_blob = build_pso_manifest(drv, entries)
        dst = os.path.join(out_dir, f"pso_manifest_0x{drv:08X}.dw8vk")
        _atomic_write_bytes(dst, pso_blob)
        written_files.append(dst)

    out_verify = verify_directory(out_dir, strict=strict)
    corrupt_total += out_verify["total_corrupt"]

    return {
        "out_dir": out_dir,
        "input_shards": len(input_dirs),
        "unique_spv": len(merged_spv),
        "spv_duplicates_dropped": spv_dups,
        "pso_duplicates_dropped": pso_dups,
        "user_learned_records_merged": user_learned_records_merged,
        "user_learned_bad_tails": user_learned_bad_tails,
        "written_files": written_files,
        "corrupt_entries": corrupt_total,
        "shard_reports": shard_reports,
        "verified": out_verify,
    }


def _parse_int_auto(s: str) -> int:
    return int(s, 0)


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Merge and deduplicate DW8 Vulkan prewarm caches.")
    ap.add_argument("--inputs", nargs="+", default=[], help="Input shard prewarm directories")
    ap.add_argument("--out-dir", default="", help="Output directory for merged cache")
    ap.add_argument("--verify-dir", default="", help="Only verify/print stats for an existing directory")
    ap.add_argument("--driver-version", type=_parse_int_auto, default=ADRENO840_DRIVER_VERSION,
                    help="Target Adreno driverVersion (default: 0x8034A01F)")
    ap.add_argument("--primary-driver-only", action="store_true",
                    help="Only write pso_manifest for --driver-version (skip secondary sim drivers)")
    ap.add_argument("--print-stats", action="store_true", help="Print detailed JSON/summary stats")
    ap.add_argument("--strict", action="store_true", help="Fail non-zero on any corrupt entry")
    args = ap.parse_args(argv)

    if args.verify_dir and not args.inputs:
        stats = verify_directory(args.verify_dir, strict=args.strict)
        if args.print_stats:
            print(json.dumps(stats, indent=2))
        else:
            print(f"[merge_prewarm] verify {args.verify_dir}: spv={stats['spv_count']} "
                  f"manifests={len(stats['pso_manifests'])} "
                  f"learned_bad_tails={stats['user_learned_bad_tails']} corrupt={stats['total_corrupt']}")
        return 1 if stats["total_corrupt"] != 0 else 0

    if not args.inputs or not args.out_dir:
        ap.error("--inputs and --out-dir are required (or use --verify-dir)")

    result = merge_prewarm_dirs(
        args.inputs,
        args.out_dir,
        target_driver_version=args.driver_version,
        merge_all_drivers=not args.primary_driver_only,
        strict=args.strict,
    )

    if args.print_stats:
        print(json.dumps(result, indent=2))
    else:
        pso_summary = ", ".join(
            f"{k}={v['pso_count']}(vatr={v['non_empty_vatr']})"
            for k, v in sorted(result["verified"]["pso_manifests"].items())
        )
        print(f"[merge_prewarm] Merged {result['input_shards']} shard(s) -> {args.out_dir}: "
              f"spv={result['unique_spv']} (dedup={result['spv_duplicates_dropped']}) "
              f"pso=[{pso_summary}] (dedup={result['pso_duplicates_dropped']}) "
              f"learned={result['user_learned_records_merged']}(bad_tails={result['user_learned_bad_tails']}) "
              f"corrupt={result['corrupt_entries']}")

    if args.strict and result["corrupt_entries"] != 0:
        return 1
    if result["corrupt_entries"] != 0:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
