#!/usr/bin/env python3
"""
tools/sim/gen_unlocked_save_fixture.py

Phase C M3.7 (WP-C6 / D-19 / R-C03):
Deterministic generator, two-layer codec verifier, and 1-byte tamper rejection
self-test for `tests/fixtures/unlocked_100pct_save.dat`.

Empirically verified Launch.exe (PE32 i386, ImageBase=0x00400000) PC `save.dat`
format (`0xB7F49` = 753,481 bytes when `[0x00AAEFB8 + 0x44] == 0`):
  1. Plaintext stream (`0xB7F44` = 753,476 B):
     - Offset `0x000000` (`4 B`): LE magic `0x190227F0` (`L_008144A0`).
     - Offset `0x000004..0x0B7F43`: 17 sequential sub-blocks (`L_008144A0`):
       * Block  1 (`0x000004`, `0x000E0` B): Profile & Options (`0x00AAEF68`)
       * Block  2 (`0x0000E4`, `0x0000D` B): System state (`0x00AAEF64`)
       * Block  3 (`0x0000F1`, `0x07ED8` B): Gallery / Encyclopedia (`0x00AAEF5C`)
         - `+0x118` (`192 B`, 1536 bits): Officer voice lines (`L_007F73E0`)
         - `+0x1D8` (`16 B`,  100 bits):  Wallpapers (`L_007F7340`)
         - `+0x218` (`12 B`,  90 bits):   Animals / Guardians (`L_007FE6A0`)
         - `+0x224` (`252 B`, 2000 bits): All 2000 Weapons in Gallery (`L_007FE620`)
         - `+0x320` (`12 B`,  80 bits):   Officer Bios (`L_007FE5A0`)
         - `+0x32C` (`76 B`, 600 bits):   Story Stage Tree Unlock Bitmap (`L_00662DD0` / `L_00810410`)
         - `+0x7F0` (`128 B`, 1000 bits): Events / Cutscenes (`L_007FE1D0`)
         - `+0x870` (`128 B`, 1000 bits): All 110 BGM tracks (`L_007F6EB0`)
         - `+0x8F0` (`12 B`,  82 bits):   All 47 HD FMVs + Endings (`L_007FE150`)
       * Block  4 (`0x007FC9`, `100 * 0x48` = `0x1C20` B): Officers (`0x00AAEF44`)
       * Block  5 (`0x009BE9`, `903 * 0x0C` = `0x2A54` B): Stages (`0x00AAEF48`)
       * Block  6 (`0x00C63D`, `0x00870` B): Battle history (`0x00AAEF8C`)
       * Block  7 (`0x00CEAD`, `0x00E94` B): Auxiliary table A (`0x00AAEF90`)
       * Block  8 (`0x00DD41`, `0x009D4` B): Auxiliary table B (`0x00AAEF94`)
       * Block  9 (`0x00E715`, `2605 * 0x18` = `0xF438` B): Weapon Inventory (`0x00AAEFB0`)
       * Block 10 (`0x01DB4D`, `0x001D6` B): Guardians / Animals (`0x00AAEF98`)
       * Block 11 (`0x01DD23`, `0x0007C` B): Skills (`0x00AAEF9C`)
       * Block 12 (`0x01DD9F`, `0x00028` B): Consumables (`0x00AAEFA0`)
       * Block 13 (`0x01DDC7`, `0x02DE9` B): Ambition / Tongquetai (`0x00AAEF74`)
       * Block 14 (`0x020BB0`, `0x0012C` B): Challenge Mode rankings (`0x00AAEFA4`)
       * Block 15 (`0x01F62D`, `0x00900` B): Global Progress & Stage Unlock Bitmap (`0x00AAEF78`)
         - `+0x000` (`u32`): Story & Ambition mode clear flags (`|= 0x03000100`)
         - `+0x0F4` (`u32`): All 16 Story faction clear flags (`|= 0x0000FFFF`, `L_00803CA0`)
         - `+0x5B9..+0x603` (`75 B`, 600 bits): Master Stage Unlock Bitmap (`L_007F4A30` / `L_00800760`)
       * Block 16 (`0x01FF2D`, `0x00968` B): XL Extended Progress (`0x00AAEF58`, `L_00813780`)
       * Block 17 (`0x020895`, `0x976AF` B): PC Custom Image Blob (`0x00AAEF90`, `L_00806CE0`)
  2. Inner Layer (`L_00801CD0` encrypt / `L_00801C00` decrypt, `0xB7F45` B):
     - `inner_csum8 = sum(plain[0..0xB7F43]) & 0xFF` appended at `inner[0xB7F44]`.
     - Fixed LCG seed `state = 0x13100200`: each byte `state = (state * 0x41C64E6D + 0x3039) & 0xFFFFFFFF`,
       `inner[i] = plain[i] ^ ((state >> 16) & 0xFF)`.
  3. Outer Layer (`L_009BD760` encrypt / `L_009BD680` decrypt + `L_009B7450`, `0xB7F49` B):
     - `outer_csum16 = sum(u16_le(inner[2*i]) for i in range(len(inner)//2)) & 0xFFFF`.
     - `4 B` header: `<HH` (`outer_csum16`, `outer_key16`).
     - Body dwords: `k32 = outer_key16`, advance `k32 = (k32 * 0x5B1A7851 + 0xCE4E) & 0xFFFFFFFF` twice per `u32`, `dword ^= k32`.
     - Remainder `< 4` bytes: `k8 = outer_key16 & 0xFF`, advance `k8 = (k8 * 0x51 + 0x4E) & 0xFF` twice per byte, `byte ^= k8`.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import lzma
import struct
import sys
from pathlib import Path
from typing import Any, Dict, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
DEFAULT_FIXTURE_PATH = REPO_ROOT / "tests" / "fixtures" / "unlocked_100pct_save.dat"

SAVE_MAGIC = 0x190227F0
PC_PLAIN_SIZE = 0xB7F44       # 753,476 B
PC_INNER_SIZE = 0xB7F45       # 753,477 B (PC_PLAIN_SIZE + 1B inner_csum8)
PC_SAVE_SIZE = 0xB7F49        # 753,481 B (4B outer header + PC_INNER_SIZE)
COMPACT_PLAIN_SIZE = 0xA28A7  # 665,767 B ([0x00AAEFB8 + 0x44] == 1 variant)
COMPACT_SAVE_SIZE = 0xA28AB   # 665,771 B (4B outer header + COMPACT_PLAIN_SIZE)
DEFAULT_OUTER_KEY16 = 0x5A3C

# Sub-block offsets inside plaintext stream (verified against L_008144A0 & real Launch.exe save.dat)
OFF_MAGIC = 0x000000
OFF_BLOCK3_GALLERY = 0x0000F1
OFF_BLOCK4_OFFICERS = 0x007FC9
OFF_BLOCK5_STAGES = 0x009BE9
OFF_BLOCK9_WEAPONS = 0x00E715
OFF_BLOCK15_PROGRESS = 0x01F62D

BASELINE_PLAIN_SHA256 = "9c17e1f638ef96f8729d2176078c95c86c855df937c179dccfcf9ea46901e57b"

# Clean baseline plaintext initialized by real Launch.exe on first save (LZMA-compressed, 2,828 B)
BASELINE_PLAIN_LZMA_B64 = (
    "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"
)


def compute_outer_csum16(payload: bytes) -> int:
    """Exact L_009B7450 u16 word-sum checksum over floor(len/2) LE 16-bit words."""
    n_words = len(payload) // 2
    words = struct.unpack_from(f"<{n_words}H", payload, 0)
    return sum(words) & 0xFFFF


def inner_cipher_xor(buf: bytes) -> bytes:
    """Exact L_00801CD0 / L_00801C00 inner stream cipher (fixed seed 0x13100200)."""
    out = bytearray(len(buf))
    state = 0x13100200
    for i, b in enumerate(buf):
        state = (state * 0x41C64E6D + 0x3039) & 0xFFFFFFFF
        out[i] = b ^ ((state >> 16) & 0xFF)
    return bytes(out)


def encrypt_inner_layer(plain: bytes) -> bytes:
    """L_00801CD0: encrypt 0xB7F44 plaintext bytes + append 8-bit sum checksum."""
    if len(plain) != PC_PLAIN_SIZE:
        raise ValueError(f"Expected {PC_PLAIN_SIZE:#x} plaintext bytes, got {len(plain):#x}")
    csum8 = sum(plain) & 0xFF
    return inner_cipher_xor(plain) + bytes([csum8])


def decrypt_inner_layer(inner: bytes) -> bytes:
    """L_00801C00: decrypt 0xB7F45 inner bytes and verify trailing 8-bit checksum."""
    if len(inner) != PC_INNER_SIZE:
        raise ValueError(f"Expected {PC_INNER_SIZE:#x} inner bytes, got {len(inner):#x}")
    expected_csum8 = inner[-1]
    plain = inner_cipher_xor(inner[:-1])
    actual_csum8 = sum(plain) & 0xFF
    if actual_csum8 != expected_csum8:
        raise ValueError(
            f"Inner L_00801C00 checksum mismatch: actual=0x{actual_csum8:02X} != expected=0x{expected_csum8:02X}"
        )
    return plain


def outer_body_xor(payload: bytes, key16: int) -> bytes:
    """Exact L_009BD760 / L_009BD680 XOR LCG over u32 dwords + trailing <4 bytes (k8 = key16 & 0xFF)."""
    key16 &= 0xFFFF
    out = bytearray(payload)
    n_dwords = len(out) // 4
    k32 = key16
    for i in range(n_dwords):
        k32 = (k32 * 0x5B1A7851 + 0xCE4E) & 0xFFFFFFFF
        k32 = (k32 * 0x5B1A7851 + 0xCE4E) & 0xFFFFFFFF
        off = i * 4
        val, = struct.unpack_from("<I", out, off)
        struct.pack_into("<I", out, off, val ^ k32)

    rem_off = n_dwords * 4
    k8 = key16 & 0xFF
    for off in range(rem_off, len(out)):
        k8 = (k8 * 0x51 + 0x4E) & 0xFF
        k8 = (k8 * 0x51 + 0x4E) & 0xFF
        out[off] ^= k8
    return bytes(out)


def encrypt_outer_layer(inner_payload: bytes, key16: int = DEFAULT_OUTER_KEY16) -> bytes:
    """L_009BD760: compute L_009B7450 checksum over inner_payload, prepend 4B header, XOR encrypt."""
    key16 &= 0xFFFF
    csum16 = compute_outer_csum16(inner_payload)
    hdr = struct.pack("<HH", csum16, key16)
    return hdr + outer_body_xor(inner_payload, key16)


def decrypt_outer_layer(raw_save: bytes) -> Tuple[bytes, int, int]:
    """L_009BD680: decrypt outer payload and verify L_009B7450 16-bit word-sum checksum."""
    if len(raw_save) < 8:
        raise ValueError(f"Save blob too short ({len(raw_save)} B)")
    expected_csum16, key16 = struct.unpack_from("<HH", raw_save, 0)
    inner_payload = outer_body_xor(raw_save[4:], key16)
    actual_csum16 = compute_outer_csum16(inner_payload)
    if actual_csum16 != expected_csum16:
        raise ValueError(
            f"Outer L_009BD680 checksum mismatch: actual=0x{actual_csum16:04X} != expected=0x{expected_csum16:04X}"
        )
    return inner_payload, expected_csum16, key16


def decrypt_save_blob(raw_save: bytes) -> Tuple[bytes, Dict[str, Any]]:
    """Decrypt and validate either a full PC two-layer save (0xB7F49) or compact save (0xA28AB)."""
    if len(raw_save) not in (PC_SAVE_SIZE, COMPACT_SAVE_SIZE):
        raise ValueError(
            f"Unexpected save.dat length {len(raw_save)} ({len(raw_save):#x}); "
            f"expected {PC_SAVE_SIZE:#x} (PC) or {COMPACT_SAVE_SIZE:#x} (compact)"
        )
    inner_payload, outer_csum16, outer_key16 = decrypt_outer_layer(raw_save)
    if len(raw_save) == PC_SAVE_SIZE:
        plain = decrypt_inner_layer(inner_payload)
        inner_csum8 = inner_payload[-1]
        mode = "pc_two_layer_0xB7F49"
    else:
        plain = inner_payload
        inner_csum8 = None
        mode = "compact_single_layer_0xA28AB"

    magic, = struct.unpack_from("<I", plain, OFF_MAGIC)
    if magic != SAVE_MAGIC:
        raise ValueError(f"Plaintext magic mismatch: got 0x{magic:08X}, expected 0x{SAVE_MAGIC:08X}")

    meta = {
        "mode": mode,
        "raw_size": len(raw_save),
        "plain_size": len(plain),
        "outer_csum16": f"0x{outer_csum16:04X}",
        "outer_key16": f"0x{outer_key16:04X}",
        "inner_csum8": f"0x{inner_csum8:02X}" if inner_csum8 is not None else None,
        "magic": f"0x{magic:08X}",
    }
    return plain, meta


def _set_bit_range_u32_bitmap(buf: bytearray, base_off: int, bit_count: int) -> None:
    """Set bits [0 .. bit_count-1] inside a packed little-endian u32 bitmap (matching L_007F6E70/L_007FE620)."""
    full_words = bit_count // 32
    rem_bits = bit_count % 32
    for w in range(full_words):
        struct.pack_into("<I", buf, base_off + w * 4, 0xFFFFFFFF)
    if rem_bits:
        cur, = struct.unpack_from("<I", buf, base_off + full_words * 4)
        mask = (1 << rem_bits) - 1
        struct.pack_into("<I", buf, base_off + full_words * 4, cur | mask)


def _count_bits_u32_bitmap(buf: bytes, base_off: int, bit_count: int) -> int:
    cnt = 0
    for bit in range(bit_count):
        word_off = base_off + (bit // 32) * 4
        word, = struct.unpack_from("<I", buf, word_off)
        if (word >> (bit & 31)) & 1:
            cnt += 1
    return cnt


def load_clean_baseline_plaintext() -> bytearray:
    raw_lzma = base64.b64decode(BASELINE_PLAIN_LZMA_B64)
    plain = lzma.decompress(raw_lzma)
    if len(plain) != PC_PLAIN_SIZE:
        raise RuntimeError(f"Decompressed baseline size mismatch: {len(plain)} != {PC_PLAIN_SIZE}")
    digest = hashlib.sha256(plain).hexdigest()
    if digest != BASELINE_PLAIN_SHA256:
        raise RuntimeError(f"Baseline SHA-256 mismatch: {digest} != {BASELINE_PLAIN_SHA256}")
    return bytearray(plain)


def build_unlocked_100pct_plaintext() -> bytes:
    """Apply deterministic 100% unlock patches onto the clean Launch.exe baseline plaintext."""
    buf = load_clean_baseline_plaintext()

    # 1. Verify magic 0x190227F0
    magic, = struct.unpack_from("<I", buf, OFF_MAGIC)
    if magic != SAVE_MAGIC:
        raise RuntimeError(f"Invalid baseline magic 0x{magic:08X}")

    # 2. Block 3 (0x0000F1, Gallery / Collection / Encyclopedia [0x00AAEF5C]):
    g = OFF_BLOCK3_GALLERY
    _set_bit_range_u32_bitmap(buf, g + 0x118, 1536)  # All 1536 Officer Voice Lines (L_007F73E0)
    _set_bit_range_u32_bitmap(buf, g + 0x1D8, 100)   # All 100 Wallpapers (L_007F7340)
    _set_bit_range_u32_bitmap(buf, g + 0x218, 90)    # All 90 Animals / Guardians (L_007FE6A0)
    _set_bit_range_u32_bitmap(buf, g + 0x224, 2000)  # All 2000 Weapons in Weapon Gallery (L_007FE620)
    _set_bit_range_u32_bitmap(buf, g + 0x320, 80)    # Officer Encyclopedia Bios (L_007FE5A0)
    _set_bit_range_u32_bitmap(buf, g + 0x32C, 600)   # Story Stage Tree 600-bit unlock bitmap (L_00662DD0 / L_00810410)
    _set_bit_range_u32_bitmap(buf, g + 0x7F0, 1000)  # All Gallery Events / Cutscenes (L_007FE1D0)
    _set_bit_range_u32_bitmap(buf, g + 0x870, 1000)  # All 110 BGM Tracks (L_007F6EB0)
    _set_bit_range_u32_bitmap(buf, g + 0x8F0, 82)    # All 47 HD FMVs + Story/IF/XL Endings (L_007FE150)

    # 3. Block 4 (0x007FC9, 100 Officers * 0x48 [0x00AAEF44]):
    #    Unlock all 82 playable officers (0..81, incl. Lu Bu 27, Zuo Ci 46, XL 77..81);
    #    preserve authentic equipped EX weapon slots (0..228 step 3 for 0..76; 1000..1012 step 3 for 77..81)
    #    and leave NPC slots 82..99 locked (0x0000).
    for off_id in range(82):
        rec_off = OFF_BLOCK4_OFFICERS + off_id * 0x48
        flags16, = struct.unpack_from("<H", buf, rec_off + 0x00)
        struct.pack_into("<H", buf, rec_off + 0x00, flags16 | 0x0001)
        expected_wpn0 = (off_id * 3) if off_id < 77 else (1000 + (off_id - 77) * 3)
        wpn0, = struct.unpack_from("<H", buf, rec_off + 0x30)
        if wpn0 != expected_wpn0:
            struct.pack_into("<H", buf, rec_off + 0x30, expected_wpn0)

    # 4. Block 5 (0x009BE9, 903 Stages * 0x0C [0x00AAEF48]):
    #    Preserve per-stage default BGM (+0x01..+0x02) and mark cleared on both sides (+0x08=1, +0x09=1).
    for stg_id in range(903):
        rec_off = OFF_BLOCK5_STAGES + stg_id * 0x0C
        if buf[rec_off + 0x08] == 0:
            buf[rec_off + 0x08] = 1
        if buf[rec_off + 0x09] == 0:
            buf[rec_off + 0x09] = 1

    # 5. Block 9 (0x00E715, 2605 Weapon Inventory Slots * 0x18 [0x00AAEFB0]):
    #    Ensure all 246 canonical EX weapon slots (82 weapon categories * 3 affinities:
    #    slots 0..230 for base 0..76 and slots 1000..1014 for XL 77..81) are owned (byte[0] |= 1).
    for w_cat in range(82):
        base_slot = (w_cat * 3) if w_cat < 77 else (1000 + (w_cat - 77) * 3)
        for aff in range(3):
            slot_off = OFF_BLOCK9_WEAPONS + (base_slot + aff) * 0x18
            buf[slot_off] |= 0x01

    # 6. Block 15 (0x020CDC, 0x900 B Global Progress & Stage Unlock Bitmap [0x00AAEF78]):
    p = OFF_BLOCK15_PROGRESS
    # Story & Ambition global clear flags (L_0078F0D0 / L_0078F170 / L_007FC350)
    gflags, = struct.unpack_from("<I", buf, p + 0x000)
    struct.pack_into("<I", buf, p + 0x000, gflags | 0x03000100)
    # All 16 Story faction clear flags (L_00803CA0 / L_00803FD0)
    fflags, = struct.unpack_from("<I", buf, p + 0x0F4)
    struct.pack_into("<I", buf, p + 0x0F4, fflags | 0x0000FFFF)
    # Story / Ambition completion progress counters (L_007FC390, max 0x31 = 49)
    for sub_off in (0x0F8, 0x0FA, 0x0FB, 0x0FC):
        buf[p + sub_off] = 0x31
    # Master 600-bit (75-byte) Stage Unlock Bitmap (+0x5B9..+0x603, L_007F49E0 / L_007F4A30 / L_00800760):
    # Setting all 75 bytes to 0xFF unlocks 100% of all 903 stages (Story, IF hypothetical branches,
    # Free Mode, XL, Ambition, and all 21 DLC stages).
    for i in range(0x5B9, 0x604):
        buf[p + i] = 0xFF

    return bytes(buf)


def audit_plaintext_unlocks(plain: bytes) -> Dict[str, Any]:
    """Audit unlock counts inside a decrypted save.dat plaintext payload."""
    unlocked_officers = 0
    npc_unlocked = 0
    for off_id in range(100):
        flags16, = struct.unpack_from("<H", plain, OFF_BLOCK4_OFFICERS + off_id * 0x48)
        if flags16 & 1:
            if off_id < 82:
                unlocked_officers += 1
            else:
                npc_unlocked += 1

    cleared_stages = 0
    for stg_id in range(903):
        rec_off = OFF_BLOCK5_STAGES + stg_id * 0x0C
        if plain[rec_off + 0x08] > 0 and plain[rec_off + 0x09] > 0:
            cleared_stages += 1

    owned_weapon_slots = 0
    for slot in range(2605):
        if plain[OFF_BLOCK9_WEAPONS + slot * 0x18] & 1:
            owned_weapon_slots += 1

    owned_ex_categories = 0
    for w_cat in range(82):
        base_slot = (w_cat * 3) if w_cat < 77 else (1000 + (w_cat - 77) * 3)
        if plain[OFF_BLOCK9_WEAPONS + base_slot * 0x18] & 1:
            owned_ex_categories += 1

    stage_bitmap = plain[OFF_BLOCK15_PROGRESS + 0x5B9 : OFF_BLOCK15_PROGRESS + 0x604]
    stage_bits_600 = sum(bin(b).count("1") for b in stage_bitmap)
    factions_mask, = struct.unpack_from("<I", plain, OFF_BLOCK15_PROGRESS + 0x0F4)

    g = OFF_BLOCK3_GALLERY
    fmv_bits_82 = _count_bits_u32_bitmap(plain, g + 0x8F0, 82)
    hd_fmv_bits_47 = _count_bits_u32_bitmap(plain, g + 0x8F0, 47)
    bgm_bits_110 = _count_bits_u32_bitmap(plain, g + 0x870, 110)
    weapon_gallery_2000 = _count_bits_u32_bitmap(plain, g + 0x224, 2000)
    story_stage_tree_600 = _count_bits_u32_bitmap(plain, g + 0x32C, 600)
    events_1000 = _count_bits_u32_bitmap(plain, g + 0x7F0, 1000)

    return {
        "unlocked_playable_officers": unlocked_officers,
        "unlocked_npc_slots": npc_unlocked,
        "stage_unlock_bitmap_bits": stage_bits_600,
        "story_stage_tree_bits": story_stage_tree_600,
        "cleared_stages_both_sides": cleared_stages,
        "story_factions_mask": f"0x{factions_mask & 0xFFFF:04X}",
        "owned_ex_weapon_categories": owned_ex_categories,
        "owned_weapon_inventory_slots": owned_weapon_slots,
        "weapon_gallery_bits": weapon_gallery_2000,
        "gallery_hd_fmvs_47": hd_fmv_bits_47,
        "gallery_all_movies_82": fmv_bits_82,
        "gallery_bgm_110": bgm_bits_110,
        "gallery_events_1000": events_1000,
    }


def generate_save_fixture(out_path: Path, key16: int = DEFAULT_OUTER_KEY16) -> Dict[str, Any]:
    plain = build_unlocked_100pct_plaintext()
    inner = encrypt_inner_layer(plain)
    raw_save = encrypt_outer_layer(inner, key16=key16)
    if len(raw_save) != PC_SAVE_SIZE:
        raise RuntimeError(f"Generated save size {len(raw_save)} != {PC_SAVE_SIZE}")

    # Roundtrip verify before touching disk
    rt_plain, meta = decrypt_save_blob(raw_save)
    if rt_plain != plain:
        raise RuntimeError("Roundtrip decrypt mismatch!")
    unlocks = audit_plaintext_unlocks(rt_plain)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_suffix(out_path.suffix + ".tmp")
    tmp_path.write_bytes(raw_save)
    tmp_path.replace(out_path)

    return {
        "path": str(out_path),
        "sha256": hashlib.sha256(raw_save).hexdigest(),
        "codec": meta,
        "unlocks": unlocks,
    }


def verify_save_fixture(path: Path) -> Dict[str, Any]:
    raw_save = path.read_bytes()
    plain, meta = decrypt_save_blob(raw_save)
    unlocks = audit_plaintext_unlocks(plain)
    checks = {
        "officers_82": unlocks["unlocked_playable_officers"] == 82,
        "npc_0": unlocks["unlocked_npc_slots"] == 0,
        "stage_bits_600": unlocks["stage_unlock_bitmap_bits"] == 600,
        "story_stage_tree_600": unlocks["story_stage_tree_bits"] == 600,
        "cleared_stages_903": unlocks["cleared_stages_both_sides"] == 903,
        "story_factions_16": unlocks["story_factions_mask"] == "0xFFFF",
        "ex_weapons_82": unlocks["owned_ex_weapon_categories"] == 82,
        "weapon_gallery_2000": unlocks["weapon_gallery_bits"] == 2000,
        "hd_fmvs_47": unlocks["gallery_hd_fmvs_47"] == 47,
        "bgm_110": unlocks["gallery_bgm_110"] == 110,
    }
    if not all(checks.values()):
        failed = [k for k, ok in checks.items() if not ok]
        raise ValueError(f"100% unlock verification failed on {failed}: {unlocks}")
    return {
        "status": "PASS",
        "path": str(path),
        "sha256": hashlib.sha256(raw_save).hexdigest(),
        "codec": meta,
        "unlocks": unlocks,
    }


def run_tamper_test(path: Path) -> Dict[str, Any]:
    """Double-blind fault injection: flip 1 byte across header, body, and trailing odd byte."""
    raw_save = path.read_bytes()
    # First confirm unmodified fixture passes
    _ = verify_save_fixture(path)

    probe_offsets = [
        0,                      # outer_csum16 low byte
        1,                      # outer_csum16 high byte
        2,                      # outer_key16 low byte
        3,                      # outer_key16 high byte
        4,                      # first encrypted dword (magic)
        0x100,                  # Gallery block
        0x8000,                 # Officer block
        0xE800,                 # Weapon inventory block
        0x1FBE6,                # Master stage unlock bitmap (0x01F62D + 0x5B9)
        len(raw_save) - 2,      # Last byte covered by outer u16 word sum
        len(raw_save) - 1,      # Trailing odd byte (inner_csum8 XOR k8)
    ]
    caught = 0
    for off in probe_offsets:
        tampered = bytearray(raw_save)
        tampered[off] ^= 0x01
        rejected = False
        try:
            decrypt_save_blob(bytes(tampered))
        except ValueError:
            rejected = True
        if not rejected:
            raise AssertionError(f"FAULT INJECTION ESCAPE: 1-byte flip at offset {off:#x} was NOT rejected!")
        caught += 1

    return {
        "status": "PASS",
        "probes_tested": len(probe_offsets),
        "probes_rejected": caught,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate and verify DW8XLCE 100% unlocked save.dat fixture.")
    ap.add_argument("--generate", action="store_true", help="Generate deterministic 100%% unlocked save.dat")
    ap.add_argument("--verify", action="store_true", help="Decrypt and verify 100%% unlocked save.dat")
    ap.add_argument("--tamper-test", action="store_true", help="Run 1-byte fault-injection tamper test")
    ap.add_argument("--path", "--out", dest="path", type=Path, default=DEFAULT_FIXTURE_PATH,
                    help=f"Target save.dat fixture path (default: {DEFAULT_FIXTURE_PATH})")
    ap.add_argument("--key", type=lambda s: int(s, 0), default=DEFAULT_OUTER_KEY16,
                    help=f"Deterministic 16-bit outer LCG key (default: 0x{DEFAULT_OUTER_KEY16:04X})")
    ap.add_argument("--json", action="store_true", help="Print structured JSON result")
    args = ap.parse_args()

    if not (args.generate or args.verify or args.tamper_test):
        args.verify = True

    result: Dict[str, Any] = {}
    if args.generate:
        result["generate"] = generate_save_fixture(args.path, key16=args.key)
    if args.verify:
        result["verify"] = verify_save_fixture(args.path)
    if args.tamper_test:
        result["tamper_test"] = run_tamper_test(args.path)

    if args.json:
        print(json.dumps(result, indent=2, sort_keys=True))
    else:
        for step_name, payload in result.items():
            print(f"[gen_unlocked_save_fixture] {step_name}: {json.dumps(payload, sort_keys=True)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
