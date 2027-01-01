#!/usr/bin/env python3
"""Stage 1b M1b.3 verification ammo pack helper & double-blind validator.

Pure Python 3 stdlib (zero third-party dependencies).

Subcommands:
  --verify [--repo-root PATH] [--manifest PATH] [--pack-dir PATH]
      Strictly validates single_session_loop + 10..15 heterogeneous scenes:
        * SHA-256 match for save.dat, golden PNG, replay, stub_hits.json
        * Exact two-layer DW8 save.dat codec (L_009BD680 + L_009B7450 + L_00801C00)
          and magic 0x190227F0
        * Pure-Python PNG parser + zlib IDAT decode verifying 3040x1904 8-bit
          RGB/RGBA, non-black pixel ratio, spatial block variance, and pairwise
          uniqueness across all scenes
        * Replay file syntax & monotonic frame ordering against dinput8_shim.c
          virtual gamepad / key token allowlist
        * Coverage of all 5 mandatory Stage 2b benchmark categories:
          dark_room, outdoor, water, cutscene, hud
        * high_risk_hits == 0 in every scene and single-session stub report

  --self-test
      Runs double-blind fault-injection tests (header/body/odd-tail save tamper,
      wrong-res PNG, solid-black PNG, bad/non-monotonic replay token, missing
      Stage 2b group, <10 scenes, duplicate golden PNG, high_risk_hits > 0)
      plus a clean positive-control verification pass.

  --ppm-to-png SRC.ppm DST.png
      Losslessly converts a binary P6 PPM dump into an 8-bit RGB PNG.

  --compare-ppm A.ppm B.ppm
      Prints JSON with RGB (min, mean, max), non-black ratio, spatial std-dev,
      MAE, and PSNR (dB) between two identically sized P6 PPM frames.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import shutil
import struct
import sys
import tempfile
import zlib
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

SAVE_MAGIC = 0x190227F0
SAVE_PC_SIZE = 753481
SAVE_PC_INNER_SIZE = SAVE_PC_SIZE - 4
SAVE_PC_PLAIN_SIZE = SAVE_PC_INNER_SIZE - 1
SAVE_COMPACT_SIZE = 665771
SAVE_COMPACT_PLAIN_SIZE = SAVE_COMPACT_SIZE - 4

TARGET_W = 3040
TARGET_H = 1904
REQUIRED_STAGE2B_GROUPS = frozenset({"dark_room", "outdoor", "water", "cutscene", "hud"})

ALLOWED_STATIC_TOKENS = frozenset({
    "PAD_A", "GP_A", "PAD_B", "GP_B", "PAD_X", "GP_X", "PAD_Y", "GP_Y",
    "PAD_LB", "GP_LB", "PAD_RB", "GP_RB",
    "PAD_BACK", "GP_BACK", "PAD_SELECT", "GP_SELECT",
    "PAD_START", "GP_START", "PAD_L3", "GP_L3", "PAD_R3", "GP_R3",
    "PAD_LT", "GP_LT", "PAD_RT", "GP_RT",
    "POV_UP", "DPAD_UP", "POV_NE", "DPAD_UP_RIGHT", "POV_UP_RIGHT",
    "POV_RIGHT", "DPAD_RIGHT", "POV_SE", "DPAD_DOWN_RIGHT", "POV_DOWN_RIGHT",
    "POV_DOWN", "DPAD_DOWN", "POV_SW", "DPAD_DOWN_LEFT", "POV_DOWN_LEFT",
    "POV_LEFT", "DPAD_LEFT", "POV_NW", "DPAD_UP_LEFT", "POV_UP_LEFT",
    "LX_LEFT", "LX_RIGHT", "LY_UP", "LY_DOWN",
    "RX_LEFT", "RX_RIGHT", "RY_UP", "RY_DOWN",
    "LT", "RT",
})
ALLOWED_AXIS_NAMES = frozenset({"LX", "LY", "RX", "RY", "LT", "RT", "AXIS0", "AXIS1", "AXIS2", "AXIS3", "AXIS4", "AXIS5"})
ALLOWED_KEYS = frozenset({
    "ESC", "ESCAPE", "MINUS", "EQUALS", "BACKSPACE", "TAB",
    "RETURN", "ENTER", "LCTRL", "CTRL", "LSHIFT", "SHIFT", "RSHIFT",
    "LALT", "ALT", "SPACE", "NUMPADENTER", "UP", "DOWN", "LEFT", "RIGHT",
    *[str(i) for i in range(10)],
    *[chr(c) for c in range(ord("A"), ord("Z") + 1)],
    *[f"F{i}" for i in range(1, 13)],
})


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


# ---------------------------------------------------------------------------
# DW8 save.dat two-layer codec (exact mirror of host_pc/dw8_test_bot.c)
# ---------------------------------------------------------------------------

def _outer_xor_l_009bd680(buf: bytearray, key16: int) -> None:
    length = len(buf)
    n_dwords = length // 4
    k32 = key16 & 0xFFFFFFFF
    mv = memoryview(buf)
    for i in range(n_dwords):
        k32 = (k32 * 0x5B1A7851 + 0xCE4E) & 0xFFFFFFFF
        k32 = (k32 * 0x5B1A7851 + 0xCE4E) & 0xFFFFFFFF
        off = i * 4
        v = struct.unpack_from("<I", mv, off)[0] ^ k32
        struct.pack_into("<I", mv, off, v)

    k8 = key16 & 0xFF
    for off in range(n_dwords * 4, length):
        k8 = ((k8 * 0x51) + 0x4E) & 0xFF
        k8 = ((k8 * 0x51) + 0x4E) & 0xFF
        buf[off] ^= k8


def _csum16_l_009b7450(buf: bytes | bytearray) -> int:
    n_words = len(buf) // 2
    mv = memoryview(buf)[: n_words * 2]
    total = 0
    for (w,) in struct.iter_unpack("<H", mv):
        total += w
    return total & 0xFFFF


def _inner_decrypt_l_00801c00(buf: bytearray) -> bool:
    if len(buf) != SAVE_PC_INNER_SIZE:
        return False
    expected_csum8 = buf[-1]
    body_len = len(buf) - 1
    state = 0x13100200
    sum8 = 0
    for i in range(body_len):
        state = (state * 0x41C64E6D + 0x3039) & 0xFFFFFFFF
        p = buf[i] ^ ((state >> 16) & 0xFF)
        buf[i] = p
        sum8 += p
    return (sum8 & 0xFF) == expected_csum8


def verify_save_bytes(enc: bytes) -> Tuple[bool, str, int]:
    """Return (ok, error_or_ok_msg, magic)."""
    if len(enc) not in (SAVE_PC_SIZE, SAVE_COMPACT_SIZE):
        return False, f"invalid save.dat size {len(enc)} (expected {SAVE_PC_SIZE} or {SAVE_COMPACT_SIZE})", 0
    expected_csum16, outer_key16 = struct.unpack_from("<HH", enc, 0)
    work = bytearray(enc[4:])
    _outer_xor_l_009bd680(work, outer_key16)
    actual_csum16 = _csum16_l_009b7450(work)
    if actual_csum16 != expected_csum16:
        return False, f"outer L_009B7450 csum16 mismatch (got 0x{actual_csum16:04X}, expected 0x{expected_csum16:04X})", 0
    if len(enc) == SAVE_PC_SIZE:
        if not _inner_decrypt_l_00801c00(work):
            return False, "inner L_00801C00 trailing csum8 mismatch", 0
    magic = struct.unpack_from("<I", work, 0)[0]
    if magic != SAVE_MAGIC:
        return False, f"bad plaintext magic 0x{magic:08X} (expected 0x{SAVE_MAGIC:08X})", magic
    return True, "ok", magic


def _encode_synthetic_save_for_selftest(plain_magic: int = SAVE_MAGIC, key16: int = 0x1234) -> bytes:
    plain = bytearray(SAVE_PC_PLAIN_SIZE)
    struct.pack_into("<I", plain, 0, plain_magic)
    for i in range(4, 256):
        plain[i] = (i * 37) & 0xFF
    csum8 = sum(plain) & 0xFF
    inner = bytearray(SAVE_PC_INNER_SIZE)
    state = 0x13100200
    for i in range(SAVE_PC_PLAIN_SIZE):
        state = (state * 0x41C64E6D + 0x3039) & 0xFFFFFFFF
        inner[i] = plain[i] ^ ((state >> 16) & 0xFF)
    inner[-1] = csum8
    csum16 = _csum16_l_009b7450(inner)
    outer = bytearray(inner)
    _outer_xor_l_009bd680(outer, key16)
    return struct.pack("<HH", csum16, key16) + bytes(outer)


# ---------------------------------------------------------------------------
# Pure-Python PPM & PNG helpers
# ---------------------------------------------------------------------------

def read_ppm(path: Path) -> Tuple[int, int, bytes]:
    with path.open("rb") as f:
        magic = f.readline().strip()
        if magic != b"P6":
            raise ValueError(f"{path}: expected P6 PPM, got {magic!r}")
        tokens: List[bytes] = []
        while len(tokens) < 3:
            line = f.readline()
            if not line:
                raise ValueError(f"{path}: truncated PPM header")
            line = line.split(b"#", 1)[0].strip()
            if line:
                tokens.extend(line.split())
        w, h, maxv = int(tokens[0]), int(tokens[1]), int(tokens[2])
        if maxv != 255 or w <= 0 or h <= 0:
            raise ValueError(f"{path}: unsupported PPM header w={w} h={h} maxv={maxv}")
        raw = f.read(w * h * 3)
        if len(raw) != w * h * 3:
            raise ValueError(f"{path}: truncated PPM pixels ({len(raw)} != {w * h * 3})")
    return w, h, raw


def _png_chunk(tag: bytes, body: bytes) -> bytes:
    return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)


def write_png_rgb(path: Path, w: int, h: int, rgb: bytes, compress_level: int = 4) -> None:
    if len(rgb) != w * h * 3:
        raise ValueError(f"RGB length mismatch: {len(rgb)} != {w * h * 3}")
    stride = w * 3
    mv = memoryview(rgb)
    # Build filtered scanlines using filter=0 (None)
    comp = zlib.compressobj(compress_level)
    idat_parts: List[bytes] = []
    zero = b"\x00"
    for y in range(h):
        idat_parts.append(comp.compress(zero))
        idat_parts.append(comp.compress(mv[y * stride : (y + 1) * stride]))
    idat_parts.append(comp.flush())
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(_png_chunk(b"IHDR", ihdr))
        f.write(_png_chunk(b"IDAT", b"".join(idat_parts)))
        f.write(_png_chunk(b"IEND", b""))


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def parse_and_check_png(
    path: Path,
    expected_w: int = TARGET_W,
    expected_h: int = TARGET_H,
    sample_stride: int = 8,
) -> Tuple[bool, str, Dict[str, object]]:
    data = path.read_bytes()
    if len(data) < 33 or data[:8] != b"\x89PNG\r\n\x1a\n":
        return False, f"{path}: not a PNG", {}
    pos = 8
    w = h = bit_depth = color_type = 0
    idat_chunks: List[bytes] = []
    saw_ihdr = False
    saw_iend = False
    while pos + 8 <= len(data):
        clen = struct.unpack_from(">I", data, pos)[0]
        ctype = data[pos + 4 : pos + 8]
        cstart = pos + 8
        cend = cstart + clen
        if cend + 4 > len(data):
            return False, f"{path}: truncated PNG chunk {ctype!r}", {}
        cbody = data[cstart:cend]
        crc_got = struct.unpack_from(">I", data, cend)[0]
        crc_exp = zlib.crc32(ctype + cbody) & 0xFFFFFFFF
        if crc_got != crc_exp:
            return False, f"{path}: CRC mismatch in chunk {ctype!r}", {}
        pos = cend + 4
        if ctype == b"IHDR":
            if clen != 13:
                return False, f"{path}: invalid IHDR length {clen}", {}
            w, h, bit_depth, color_type, comp_m, filt_m, interlace = struct.unpack(">IIBBBBB", cbody)
            if comp_m != 0 or filt_m != 0 or interlace != 0:
                return False, f"{path}: unsupported PNG compression/filter/interlace", {}
            saw_ihdr = True
        elif ctype == b"IDAT":
            idat_chunks.append(cbody)
        elif ctype == b"IEND":
            saw_iend = True
            break
    if not saw_ihdr or not saw_iend or not idat_chunks:
        return False, f"{path}: missing IHDR/IDAT/IEND", {}
    if w != expected_w or h != expected_h:
        return False, f"{path}: resolution {w}x{h} != expected {expected_w}x{expected_h}", {}
    if bit_depth != 8 or color_type not in (2, 6):
        return False, f"{path}: unsupported bit_depth={bit_depth} color_type={color_type} (need 8-bit RGB/RGBA)", {}
    bpp = 3 if color_type == 2 else 4
    row_bytes = w * bpp
    expected_raw = h * (1 + row_bytes)
    try:
        raw = zlib.decompress(b"".join(idat_chunks))
    except zlib.error as exc:
        return False, f"{path}: IDAT zlib error: {exc}", {}
    if len(raw) != expected_raw:
        return False, f"{path}: decoded IDAT length {len(raw)} != {expected_raw}", {}

    prev = bytearray(row_bytes)
    cur = bytearray(row_bytes)
    step_y = max(1, sample_stride)
    step_x = max(1, sample_stride)
    mins = [255, 255, 255]
    maxs = [0, 0, 0]
    sums = [0, 0, 0]
    luma_sum = 0.0
    luma_sq = 0.0
    non_black = 0
    total_samples = 0

    for y in range(h):
        row_off = y * (1 + row_bytes)
        ftype = raw[row_off]
        src = raw[row_off + 1 : row_off + 1 + row_bytes]
        if ftype == 0:
            cur[:] = src
        elif ftype == 1:
            for i in range(row_bytes):
                a = cur[i - bpp] if i >= bpp else 0
                cur[i] = (src[i] + a) & 0xFF
        elif ftype == 2:
            for i in range(row_bytes):
                cur[i] = (src[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(row_bytes):
                a = cur[i - bpp] if i >= bpp else 0
                b = prev[i]
                cur[i] = (src[i] + ((a + b) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(row_bytes):
                a = cur[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                cur[i] = (src[i] + _paeth(a, b, c)) & 0xFF
        else:
            return False, f"{path}: invalid PNG row filter {ftype} at row {y}", {}

        if y % step_y == 0:
            for x in range(0, w, step_x):
                off = x * bpp
                r, g, b = cur[off], cur[off + 1], cur[off + 2]
                if r < mins[0]: mins[0] = r
                if g < mins[1]: mins[1] = g
                if b < mins[2]: mins[2] = b
                if r > maxs[0]: maxs[0] = r
                if g > maxs[1]: maxs[1] = g
                if b > maxs[2]: maxs[2] = b
                sums[0] += r
                sums[1] += g
                sums[2] += b
                luma = 0.299 * r + 0.587 * g + 0.114 * b
                luma_sum += luma
                luma_sq += luma * luma
                if r > 8 or g > 8 or b > 8:
                    non_black += 1
                total_samples += 1
        prev, cur = cur, prev

    mean_rgb = [round(sums[c] / total_samples, 3) for c in range(3)]
    mean_luma = luma_sum / total_samples
    var_luma = max(0.0, luma_sq / total_samples - mean_luma * mean_luma)
    std_luma = math.sqrt(var_luma)
    non_black_ratio = non_black / total_samples
    stats: Dict[str, object] = {
        "width": w,
        "height": h,
        "color_type": color_type,
        "rgb_min": mins,
        "rgb_mean": mean_rgb,
        "rgb_max": maxs,
        "luma_std": round(std_luma, 3),
        "non_black_ratio": round(non_black_ratio, 5),
        "sampled_pixels": total_samples,
    }
    if non_black_ratio < 0.05:
        return False, f"{path}: image appears blank/black (non_black_ratio={non_black_ratio:.4f})", stats
    if std_luma < 5.0:
        return False, f"{path}: image lacks spatial variation (luma_std={std_luma:.2f})", stats
    return True, "ok", stats


def compare_rgb_buffers(w: int, h: int, a: bytes, b: bytes, sample_step: int = 1) -> Dict[str, object]:
    if len(a) != len(b) or len(a) != w * h * 3:
        raise ValueError("buffer size mismatch")
    step = max(1, sample_step)
    stride = w * 3
    abs_err = 0
    sq_err = 0
    n = 0
    mins = [255, 255, 255]
    maxs = [0, 0, 0]
    sums = [0, 0, 0]
    luma_sum = 0.0
    luma_sq = 0.0
    non_black = 0
    exact_diff_pixels = 0
    for y in range(0, h, step):
        row = y * stride
        for x in range(0, w, step):
            off = row + x * 3
            r0, g0, b0 = a[off], a[off + 1], a[off + 2]
            r1, g1, b1 = b[off], b[off + 1], b[off + 2]
            if r0 < mins[0]: mins[0] = r0
            if g0 < mins[1]: mins[1] = g0
            if b0 < mins[2]: mins[2] = b0
            if r0 > maxs[0]: maxs[0] = r0
            if g0 > maxs[1]: maxs[1] = g0
            if b0 > maxs[2]: maxs[2] = b0
            sums[0] += r0; sums[1] += g0; sums[2] += b0
            luma = 0.299 * r0 + 0.587 * g0 + 0.114 * b0
            luma_sum += luma; luma_sq += luma * luma
            if r0 > 8 or g0 > 8 or b0 > 8:
                non_black += 1
            dr = r0 - r1; dg = g0 - g1; db = b0 - b1
            if dr or dg or db:
                exact_diff_pixels += 1
            abs_err += abs(dr) + abs(dg) + abs(db)
            sq_err += dr * dr + dg * dg + db * db
            n += 1
    mae = abs_err / (n * 3.0)
    mse = sq_err / (n * 3.0)
    psnr = 999.0 if mse == 0.0 else 10.0 * math.log10((255.0 * 255.0) / mse)
    mean_luma = luma_sum / n
    std_luma = math.sqrt(max(0.0, luma_sq / n - mean_luma * mean_luma))
    return {
        "width": w,
        "height": h,
        "sample_step": step,
        "sampled_pixels": n,
        "rgb_min": mins,
        "rgb_mean": [round(sums[c] / n, 3) for c in range(3)],
        "rgb_max": maxs,
        "luma_std": round(std_luma, 3),
        "non_black_ratio": round(non_black / n, 5),
        "diff_pixel_ratio": round(exact_diff_pixels / n, 6),
        "mae": round(mae, 4),
        "psnr_db": round(psnr, 3),
    }


# ---------------------------------------------------------------------------
# Replay syntax validator (exact mirror of runtime/input/dinput8_shim.c)
# ---------------------------------------------------------------------------

def _is_valid_replay_token(raw: str) -> bool:
    s = raw.strip()
    if not s:
        return False
    su = s.upper()
    if su.startswith("DIK_"):
        su = su[4:]
    if su in ALLOWED_STATIC_TOKENS or su in ALLOWED_KEYS:
        return True
    if re.fullmatch(r"BTN(\d+)", su):
        idx = int(su[3:])
        return 0 <= idx < 32
    if "=" in su:
        name, val = su.split("=", 1)
        if name not in ALLOWED_AXIS_NAMES or not val:
            return False
        if "." in val:
            try:
                f = float(val)
                return -1.0 <= f <= 1.0
            except ValueError:
                return False
        try:
            iv = int(val, 0)
            return -32768 <= iv <= 32767
        except ValueError:
            return False
    if re.fullmatch(r"0X[0-9A-F]+", su):
        v = int(su, 16)
        return 0 < v < 256
    return False


def verify_replay_file(path: Path, max_frames: Optional[int] = None) -> Tuple[bool, str, int]:
    text = path.read_text(encoding="utf-8")
    events: List[Tuple[int, str, int]] = []
    prev_frame = -1
    for lineno, line in enumerate(text.splitlines(), 1):
        stripped = line.split("#", 1)[0].split("//", 1)[0].strip()
        if not stripped:
            continue
        for part in re.split(r"[,;]+", stripped):
            tok = part.strip()
            if not tok:
                continue
            pieces = tok.split(":")
            if len(pieces) != 3:
                return False, f"{path}:{lineno}: malformed replay entry {tok!r} (expected <frame>:<TOKEN>:<dur>)", 0
            try:
                frame = int(pieces[0], 10)
                dur = int(pieces[2], 10)
            except ValueError:
                return False, f"{path}:{lineno}: non-integer frame/dur in {tok!r}", 0
            if frame < 0 or dur <= 0 or dur > 6000:
                return False, f"{path}:{lineno}: out-of-range frame={frame} dur={dur} in {tok!r}", 0
            if frame < prev_frame:
                return False, f"{path}:{lineno}: non-monotonic frame {frame} < previous {prev_frame}", 0
            if not _is_valid_replay_token(pieces[1]):
                return False, f"{path}:{lineno}: unknown replay token {pieces[1]!r}", 0
            if max_frames is not None and frame > max_frames:
                return False, f"{path}:{lineno}: event frame {frame} exceeds max_frames {max_frames}", 0
            prev_frame = frame
            events.append((frame, pieces[1], dur))
    if not events:
        return False, f"{path}: replay file contains 0 input events", 0
    return True, "ok", len(events)


def verify_stub_report(path: Path) -> Tuple[bool, str]:
    try:
        doc = json.loads(path.read_text(encoding="utf-8"))
    except Exception as exc:
        return False, f"{path}: failed to parse JSON: {exc}"
    if "high_risk_hits" not in doc:
        return False, f"{path}: missing high_risk_hits field"
    hr = int(doc["high_risk_hits"])
    if hr != 0:
        return False, f"{path}: stub gate failed (high_risk_hits={hr} != 0)"
    return True, "ok"


# ---------------------------------------------------------------------------
# Full manifest & pack verifier
# ---------------------------------------------------------------------------

def verify_ammo_pack(repo_root: Path, manifest_path: Path, pack_dir: Path) -> List[str]:
    errors: List[str] = []
    if not manifest_path.is_file():
        return [f"missing manifest: {manifest_path}"]
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except Exception as exc:
        return [f"invalid manifest JSON: {exc}"]

    if not manifest.get("zero_cheat_enforced", False):
        errors.append("manifest.zero_cheat_enforced must be true")
    res = manifest.get("target_resolution")
    if res != [TARGET_W, TARGET_H]:
        errors.append(f"manifest.target_resolution {res} != [{TARGET_W}, {TARGET_H}]")

    # 1) Single-session zero-cheat closed loop
    loop = manifest.get("single_session_loop")
    if not isinstance(loop, dict):
        errors.append("missing manifest.single_session_loop")
    else:
        for rk in ("loop_replay", "reload_replay"):
            rp = loop.get(rk)
            if not isinstance(rp, dict):
                errors.append(f"single_session_loop.{rk} missing")
                continue
            fpath = repo_root / rp["path"]
            if not fpath.is_file():
                errors.append(f"missing {fpath}")
            else:
                got_sha = sha256_file(fpath)
                if got_sha != rp.get("sha256"):
                    errors.append(f"{fpath}: sha256 mismatch")
                ok, msg, _ = verify_replay_file(fpath, rp.get("max_frames"))
                if not ok:
                    errors.append(msg)
        sp = loop.get("save_after_stage2")
        if not isinstance(sp, dict):
            errors.append("single_session_loop.save_after_stage2 missing")
        else:
            sf = pack_dir / sp["pack_relpath"]
            if not sf.is_file():
                errors.append(f"missing {sf}")
            else:
                if sha256_file(sf) != sp.get("sha256"):
                    errors.append(f"{sf}: sha256 mismatch")
                ok, msg, _ = verify_save_bytes(sf.read_bytes())
                if not ok:
                    errors.append(f"{sf}: {msg}")
        for st_key in ("stub_report_loop", "stub_report_reload"):
            sr = loop.get(st_key)
            if not isinstance(sr, dict):
                errors.append(f"single_session_loop.{st_key} missing")
                continue
            sf = pack_dir / sr["pack_relpath"]
            if not sf.is_file():
                errors.append(f"missing {sf}")
            else:
                if sha256_file(sf) != sr.get("sha256"):
                    errors.append(f"{sf}: sha256 mismatch")
                ok, msg = verify_stub_report(sf)
                if not ok:
                    errors.append(msg)
        for img_entry in loop.get("milestone_pngs", []):
            pf = pack_dir / img_entry["pack_relpath"]
            if not pf.is_file():
                errors.append(f"missing {pf}")
                continue
            if sha256_file(pf) != img_entry.get("sha256"):
                errors.append(f"{pf}: sha256 mismatch")
            ok, msg, _ = parse_and_check_png(pf, TARGET_W, TARGET_H, sample_stride=16)
            if not ok:
                errors.append(msg)

    # 2) Heterogeneous scenes (10..15)
    scenes = manifest.get("scenes")
    if not isinstance(scenes, list):
        errors.append("manifest.scenes must be a list")
        return errors
    if not (10 <= len(scenes) <= 15):
        errors.append(f"scene count {len(scenes)} out of required range [10, 15]")

    seen_ids = set()
    seen_groups = set()
    seen_png_hashes: Dict[str, str] = {}

    for sc in scenes:
        sid = sc.get("scene_id", "<unknown>")
        if sid in seen_ids:
            errors.append(f"duplicate scene_id: {sid}")
        seen_ids.add(sid)

        grp = sc.get("stage2b_group", "")
        if grp not in REQUIRED_STAGE2B_GROUPS:
            errors.append(f"{sid}: invalid stage2b_group {grp!r}")
        else:
            seen_groups.add(grp)

        cap_f = int(sc.get("capture_frame", 0))
        max_f = int(sc.get("max_frames", 0))
        if not (0 < cap_f <= max_f):
            errors.append(f"{sid}: invalid capture_frame={cap_f} / max_frames={max_f}")

        if int(sc.get("high_risk_hits", -1)) != 0:
            errors.append(f"{sid}: manifest high_risk_hits != 0")

        # save.dat
        save_info = sc.get("save_dat") or {}
        save_file = pack_dir / save_info.get("pack_relpath", "")
        if not save_file.is_file():
            errors.append(f"{sid}: missing save.dat {save_file}")
        else:
            if sha256_file(save_file) != save_info.get("sha256"):
                errors.append(f"{sid}: save.dat sha256 mismatch")
            ok, msg, magic = verify_save_bytes(save_file.read_bytes())
            if not ok:
                errors.append(f"{sid}: save.dat invalid: {msg}")
            elif save_info.get("magic") and int(str(save_info["magic"]), 0) != magic:
                errors.append(f"{sid}: save.dat magic mismatch")

        # replay
        rep_info = sc.get("replay") or {}
        rep_file = repo_root / rep_info.get("path", "")
        if not rep_file.is_file():
            errors.append(f"{sid}: missing replay {rep_file}")
        else:
            if sha256_file(rep_file) != rep_info.get("sha256"):
                errors.append(f"{sid}: replay sha256 mismatch")
            ok, msg, _ = verify_replay_file(rep_file, max_f)
            if not ok:
                errors.append(f"{sid}: {msg}")

        # golden PNG
        png_info = sc.get("golden_png") or {}
        png_file = pack_dir / png_info.get("pack_relpath", "")
        if not png_file.is_file():
            errors.append(f"{sid}: missing golden PNG {png_file}")
        else:
            got_sha = sha256_file(png_file)
            if got_sha != png_info.get("sha256"):
                errors.append(f"{sid}: golden PNG sha256 mismatch")
            if got_sha in seen_png_hashes:
                errors.append(f"{sid}: duplicate golden PNG identical to {seen_png_hashes[got_sha]}")
            seen_png_hashes[got_sha] = sid
            ok, msg, _ = parse_and_check_png(png_file, TARGET_W, TARGET_H, sample_stride=16)
            if not ok:
                errors.append(f"{sid}: {msg}")

        # stub report
        stub_info = sc.get("stub_report") or {}
        stub_file = pack_dir / stub_info.get("pack_relpath", "")
        if not stub_file.is_file():
            errors.append(f"{sid}: missing stub report {stub_file}")
        else:
            if sha256_file(stub_file) != stub_info.get("sha256"):
                errors.append(f"{sid}: stub report sha256 mismatch")
            ok, msg = verify_stub_report(stub_file)
            if not ok:
                errors.append(f"{sid}: {msg}")

    missing_groups = sorted(REQUIRED_STAGE2B_GROUPS - seen_groups)
    if missing_groups:
        errors.append(f"missing required Stage 2b groups: {missing_groups}")

    return errors


# ---------------------------------------------------------------------------
# Double-blind self-test (fault injection + positive control)
# ---------------------------------------------------------------------------

def _make_varied_rgb(w: int, h: int, seed: int) -> bytes:
    buf = bytearray(w * h * 3)
    for y in range(h):
        row = y * w * 3
        for x in range(w):
            off = row + x * 3
            buf[off] = (x * 7 + y * 3 + seed * 19) & 0xFF
            buf[off + 1] = (x * 3 + y * 11 + seed * 41) & 0xFF
            buf[off + 2] = (x * 5 + y * 13 + seed * 73) & 0xFF
    return bytes(buf)


def run_self_test() -> int:
    # 1. Valid synthetic save.dat positive control
    good_save = _encode_synthetic_save_for_selftest()
    ok, msg, magic = verify_save_bytes(good_save)
    assert ok and magic == SAVE_MAGIC, f"positive save failed: {msg}"

    # 2. Fault injection: 1-byte tamper in header, body, and trailing odd byte (753480)
    for label, idx in (("outer_csum", 0), ("outer_key", 2), ("body_mid", 1024), ("odd_tail_byte", SAVE_PC_SIZE - 1)):
        tampered = bytearray(good_save)
        tampered[idx] ^= 0x01
        t_ok, t_msg, _ = verify_save_bytes(bytes(tampered))
        assert not t_ok, f"fault injection failed: {label} was not rejected!"
        print(f"[self-test] PASS reject tampered save ({label}): {t_msg}")

    # 3. Fault injection: wrong plaintext magic with valid checksums
    bad_magic_save = _encode_synthetic_save_for_selftest(plain_magic=0xDEADBEEF)
    ok_bm, msg_bm, _ = verify_save_bytes(bad_magic_save)
    assert not ok_bm, "bad magic save was not rejected!"
    print(f"[self-test] PASS reject bad magic save: {msg_bm}")

    with tempfile.TemporaryDirectory(prefix="dw8_ammo_selftest_") as td:
        root = Path(td)
        # 4. PNG fault injections (wrong res, solid black) + positive control
        small_png = root / "small.png"
        write_png_rgb(small_png, 32, 32, _make_varied_rgb(32, 32, 1))
        ok_s, msg_s, _ = parse_and_check_png(small_png, TARGET_W, TARGET_H, sample_stride=2)
        assert not ok_s, "wrong-resolution PNG was not rejected!"
        print(f"[self-test] PASS reject wrong-res PNG: {msg_s}")

        black_png = root / "black.png"
        write_png_rgb(black_png, 64, 64, bytes(64 * 64 * 3))
        ok_b, msg_b, _ = parse_and_check_png(black_png, 64, 64, sample_stride=2)
        assert not ok_b, "solid-black PNG was not rejected!"
        print(f"[self-test] PASS reject solid-black PNG: {msg_b}")

        good_png = root / "good.png"
        write_png_rgb(good_png, 64, 64, _make_varied_rgb(64, 64, 7))
        ok_g, msg_g, st_g = parse_and_check_png(good_png, 64, 64, sample_stride=2)
        assert ok_g, f"good PNG rejected: {msg_g}"
        print(f"[self-test] PASS accept varied PNG: {st_g['luma_std']}")

        # 5. Replay fault injections (unknown token, non-monotonic frame, empty)
        bad_tok = root / "bad_tok.replay"
        bad_tok.write_text("10:PAD_FAKEBTN:5\n", encoding="utf-8")
        assert not verify_replay_file(bad_tok)[0], "unknown token not rejected!"
        bad_ord = root / "bad_ord.replay"
        bad_ord.write_text("100:PAD_B:5\n50:PAD_A:5\n", encoding="utf-8")
        assert not verify_replay_file(bad_ord)[0], "non-monotonic replay not rejected!"
        empty_rep = root / "empty.replay"
        empty_rep.write_text("# comment only\n", encoding="utf-8")
        assert not verify_replay_file(empty_rep)[0], "empty replay not rejected!"
        good_rep = root / "good.replay"
        good_rep.write_text("# valid\n10:PAD_START:8\n50:POV_DOWN:5\n120:LY_UP:30\n160:LX=0.5:10\n", encoding="utf-8")
        assert verify_replay_file(good_rep, 200)[0], "valid replay rejected!"
        print("[self-test] PASS replay syntax/monotonicity fault injections & positive control")

        # 6. Stub report fault injection
        bad_stub = root / "bad_stub.json"
        bad_stub.write_text(json.dumps({"high_risk_hits": 1}), encoding="utf-8")
        assert not verify_stub_report(bad_stub)[0], "high_risk_hits=1 not rejected!"
        good_stub = root / "good_stub.json"
        good_stub.write_text(json.dumps({"high_risk_hits": 0, "low_risk_hits": 1}), encoding="utf-8")
        assert verify_stub_report(good_stub)[0], "high_risk_hits=0 rejected!"
        print("[self-test] PASS stub_hits fault injection & positive control")

        # 7. Manifest-level fault injections (<10 scenes, missing Stage 2b group, duplicate PNG)
        pack_dir = root / "pack"
        (pack_dir / "loop").mkdir(parents=True)
        (pack_dir / "scenes").mkdir(parents=True)
        save_p = pack_dir / "loop" / "save.dat"
        save_p.write_bytes(good_save)
        save_sha = sha256_file(save_p)
        rep_p = root / "r.replay"
        rep_p.write_text("10:PAD_START:8\n", encoding="utf-8")
        rep_sha = sha256_file(rep_p)
        stub_p = pack_dir / "loop" / "stub.json"
        stub_p.write_text(json.dumps({"high_risk_hits": 0}), encoding="utf-8")
        stub_sha = sha256_file(stub_p)

        def make_manifest(n_scenes: int, groups: Sequence[str], dup_png: bool = False) -> Dict[str, object]:
            scenes = []
            for i in range(n_scenes):
                p = pack_dir / "scenes" / f"s{i}.png"
                # Use small PNG here just to test structural manifest checks (expected size mismatch ignored only below)
                write_png_rgb(p, 64, 64, _make_varied_rgb(64, 64, 1 if dup_png else (i + 2)))
                psha = sha256_file(p)
                scenes.append({
                    "scene_id": f"S{i:02d}",
                    "stage2b_group": groups[i % len(groups)],
                    "capture_frame": 100,
                    "max_frames": 120,
                    "high_risk_hits": 0,
                    "save_dat": {"pack_relpath": "loop/save.dat", "sha256": save_sha, "magic": f"0x{SAVE_MAGIC:08X}"},
                    "replay": {"path": "r.replay", "sha256": rep_sha},
                    "golden_png": {"pack_relpath": f"scenes/s{i}.png", "sha256": psha},
                    "stub_report": {"pack_relpath": "loop/stub.json", "sha256": stub_sha},
                })
            return {
                "zero_cheat_enforced": True,
                "target_resolution": [TARGET_W, TARGET_H],
                "single_session_loop": {
                    "loop_replay": {"path": "r.replay", "sha256": rep_sha, "max_frames": 120},
                    "reload_replay": {"path": "r.replay", "sha256": rep_sha, "max_frames": 120},
                    "save_after_stage2": {"pack_relpath": "loop/save.dat", "sha256": save_sha},
                    "stub_report_loop": {"pack_relpath": "loop/stub.json", "sha256": stub_sha},
                    "stub_report_reload": {"pack_relpath": "loop/stub.json", "sha256": stub_sha},
                    "milestone_pngs": [],
                },
                "scenes": scenes,
            }

        m_few = root / "m_few.json"
        m_few.write_text(json.dumps(make_manifest(5, ["dark_room", "outdoor", "water", "cutscene", "hud"])), encoding="utf-8")
        errs_few = verify_ammo_pack(root, m_few, pack_dir)
        assert any("out of required range" in e for e in errs_few), f"expected <10 scene error, got {errs_few}"

        m_grp = root / "m_grp.json"
        m_grp.write_text(json.dumps(make_manifest(10, ["dark_room", "outdoor", "water", "hud"])), encoding="utf-8")
        errs_grp = verify_ammo_pack(root, m_grp, pack_dir)
        assert any("missing required Stage 2b groups" in e for e in errs_grp), f"expected missing group error, got {errs_grp}"

        m_dup = root / "m_dup.json"
        m_dup.write_text(json.dumps(make_manifest(10, ["dark_room", "outdoor", "water", "cutscene", "hud"], dup_png=True)), encoding="utf-8")
        errs_dup = verify_ammo_pack(root, m_dup, pack_dir)
        assert any("duplicate golden PNG" in e for e in errs_dup), f"expected duplicate PNG error, got {errs_dup}"

        print("[self-test] PASS manifest fault injections (<10 scenes, missing Stage 2b group, duplicate PNG)")

    print("[self-test] ALL PASS")
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="DW8 Stage 1b ammo pack verifier & converter")
    parser.add_argument("--self-test", action="store_true", help="Run double-blind fault-injection self-tests")
    parser.add_argument("--verify", action="store_true", help="Verify manifest & ammo pack artifacts")
    parser.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--manifest", type=Path, default=None)
    parser.add_argument("--pack-dir", type=Path, default=None)
    parser.add_argument("--ppm-to-png", nargs=2, metavar=("SRC_PPM", "DST_PNG"))
    parser.add_argument("--compare-ppm", nargs=2, metavar=("A_PPM", "B_PPM"))
    parser.add_argument("--sample-step", type=int, default=4)
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()

    if args.ppm_to_png:
        w, h, rgb = read_ppm(Path(args.ppm_to_png[0]))
        write_png_rgb(Path(args.ppm_to_png[1]), w, h, rgb, compress_level=4)
        print(f"[ppm-to-png] {args.ppm_to_png[0]} ({w}x{h}) -> {args.ppm_to_png[1]}")
        return 0

    if args.compare_ppm:
        w0, h0, rgb0 = read_ppm(Path(args.compare_ppm[0]))
        w1, h1, rgb1 = read_ppm(Path(args.compare_ppm[1]))
        if (w0, h0) != (w1, h1):
            print(json.dumps({"error": f"size mismatch {w0}x{h0} vs {w1}x{h1}"}))
            return 2
        res = compare_rgb_buffers(w0, h0, rgb0, rgb1, sample_step=args.sample_step)
        print(json.dumps(res, indent=2))
        return 0

    if args.verify:
        repo_root = args.repo_root.resolve()
        manifest_path = (args.manifest or (repo_root / "tests" / "ammo_pack" / "manifest.json")).resolve()
        pack_dir = (args.pack_dir or (repo_root / "build" / "ammo_pack_v1")).resolve()
        errors = verify_ammo_pack(repo_root, manifest_path, pack_dir)
        if errors:
            for e in errors:
                print(f"[ammo_verify] FAIL: {e}", file=sys.stderr)
            print(f"[ammo_verify] FAILED with {len(errors)} error(s)", file=sys.stderr)
            return 1
        print(f"[ammo_verify] PASS: {manifest_path} & {pack_dir} verified cleanly")
        return 0

    parser.print_help()
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
