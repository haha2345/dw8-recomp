#!/usr/bin/env python3
"""
tools/debug/symbolize_crash.py

Zero-dependency pure-Python crash/hang/tombstone & persistent ring-log analyzer:
  - Parses text crash_<ts>.txt / hang_<ts>.txt dumps from dw8_crash_handler.c
  - Parses API 31+ Android Protobuf binary Tombstone (.pb) via pure-Python wire-format decoder
  - Parses 8 MiB dw8_ring.log (64 B header + 20 B packed record header + CRC32C)
    with resilient [truncated_record seq=<seq> len=<len> flag=<flag>] skipping & 4 B resync
  - Resolves build-id under build/symbols/<build-id>/libdw8recomp.so.bolt.unstripped
  - Runs llvm-symbolizer --inlines --demangle, strips *.cold.* suffix -> L_00XXXXXX,
    and searches generated/chunks/dw8_chunk_*.c upward from the resolved line for the
    nearest guest x86 VA comment (/* 0x00XXXXXX */ or /* 00XXXXXX: ... */).
"""

from __future__ import annotations

import argparse
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, Iterator, List, Optional, Tuple

# ---------- Constants matching runtime/debug/dw8_ring_log.h ----------
RING_MAGIC = 0x31474C52  # "RLG1"
RING_HEADER_BYTES = 64
RING_REC_HDR_BYTES = 20
RING_REC_RESERVED = 0
RING_REC_COMMITTED = 1
RING_REC_MAX_BYTES = 4096

DEFAULT_SYMBOLIZER_CANDIDATES = [
    str(Path.home() / "Library/Android/sdk/ndk/28.2.13676358/toolchains/llvm/prebuilt/darwin-x86_64/bin/llvm-symbolizer"),
    "/opt/android-ndk/current/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-symbolizer",
    "/opt/homebrew/opt/llvm/bin/llvm-symbolizer",
    "llvm-symbolizer",
]

# ---------- CRC32C (Castagnoli 0x82F63B78) ----------
def _build_crc32c_table() -> List[int]:
    tbl: List[int] = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = ((c >> 1) ^ 0x82F63B78) if (c & 1) else (c >> 1)
        tbl.append(c & 0xFFFFFFFF)
    return tbl


_CRC32C_TABLE = _build_crc32c_table()


def crc32c(data: bytes) -> int:
    crc = 0xFFFFFFFF
    tbl = _CRC32C_TABLE
    for b in data:
        crc = tbl[(crc ^ b) & 0xFF] ^ (crc >> 8)
    return (crc ^ 0xFFFFFFFF) & 0xFFFFFFFF


# ---------- Pure-Python Protobuf wire-format decoder ----------
def read_varint(buf: bytes, pos: int, end: int) -> Tuple[int, int]:
    val = 0
    shift = 0
    while pos < end:
        b = buf[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        if not (b & 0x80):
            return val, pos
        shift += 7
        if shift > 70:
            raise ValueError("varint too long")
    raise ValueError("truncated varint")


def iter_pb_fields(buf: bytes, start: int = 0, end: Optional[int] = None) -> Iterator[Tuple[int, int, object]]:
    if end is None:
        end = len(buf)
    pos = start
    while pos < end:
        tag, pos = read_varint(buf, pos, end)
        field_no = tag >> 3
        wire_type = tag & 0x7
        if wire_type == 0:  # varint
            val, pos = read_varint(buf, pos, end)
            yield field_no, wire_type, val
        elif wire_type == 1:  # 64-bit
            if pos + 8 > end:
                raise ValueError("truncated 64-bit field")
            val = struct.unpack_from("<Q", buf, pos)[0]
            pos += 8
            yield field_no, wire_type, val
        elif wire_type == 2:  # length-delimited
            ln, pos = read_varint(buf, pos, end)
            if pos + ln > end:
                raise ValueError("truncated length-delimited field")
            val = buf[pos : pos + ln]
            pos += ln
            yield field_no, wire_type, val
        elif wire_type == 5:  # 32-bit
            if pos + 4 > end:
                raise ValueError("truncated 32-bit field")
            val = struct.unpack_from("<I", buf, pos)[0]
            pos += 4
            yield field_no, wire_type, val
        else:
            raise ValueError(f"unsupported wire_type={wire_type}")


def encode_varint(val: int) -> bytes:
    out = bytearray()
    v = val & 0xFFFFFFFFFFFFFFFF
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            break
    return bytes(out)


def pb_field_varint(field_no: int, val: int) -> bytes:
    return encode_varint((field_no << 3) | 0) + encode_varint(val)


def pb_field_bytes(field_no: int, payload: bytes) -> bytes:
    return encode_varint((field_no << 3) | 2) + encode_varint(len(payload)) + payload


def pb_field_str(field_no: int, text: str) -> bytes:
    return pb_field_bytes(field_no, text.encode("utf-8"))


# ---------- Parsed Dump Representation ----------
@dataclass
class FrameInfo:
    index: int
    pc: int
    rel_pc: Optional[int] = None
    function_name: str = ""
    file_name: str = ""
    build_id: str = ""


@dataclass
class ParsedDump:
    kind: str = "unknown"
    build_id: str = ""
    signal: Optional[int] = None
    si_code: Optional[int] = None
    fault_address: Optional[int] = None
    tid: Optional[int] = None
    thread_name: str = ""
    x28_is_guest_base: Optional[int] = None
    telemetry_source: str = ""
    registers: Dict[str, int] = field(default_factory=dict)
    frames: List[FrameInfo] = field(default_factory=list)


# ---------- Text Dump Parser ----------
_RE_HEX = re.compile(r"0x([0-9a-fA-F]+)")
_RE_FRAME = re.compile(r"^\s*#(\d+)\s+(?:pc\s+)?(0x[0-9a-fA-F]+)")
_RE_KV_HEX = re.compile(r"\b(x\d+|sp|pc|pstate|rip|rsp|rbp|rax|rbx|rcx|rdx|rsi|rdi)=(0x[0-9a-fA-F]+)")


def parse_text_dump(text: str) -> ParsedDump:
    d = ParsedDump()
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line.startswith("dw8_dump_kind="):
            d.kind = line.split("=", 1)[1].strip()
        elif line.startswith("build_id="):
            d.build_id = line.split("=", 1)[1].strip()
        elif line.startswith("sig="):
            m_sig = re.search(r"sig=(-?\d+)", line)
            if m_sig:
                d.signal = int(m_sig.group(1))
            m_code = re.search(r"si_code=(-?\d+)", line)
            if m_code:
                d.si_code = int(m_code.group(1))
            m_addr = re.search(r"si_addr=(0x[0-9a-fA-F]+)", line)
            if m_addr:
                d.fault_address = int(m_addr.group(1), 16)
        elif line.startswith("tid="):
            m_tid = re.search(r"tid=(\d+)", line)
            if m_tid:
                d.tid = int(m_tid.group(1))
            m_tn = re.search(r"thread_name=(\S+)", line)
            if m_tn:
                d.thread_name = m_tn.group(1)
        elif line.startswith("x28_is_guest_base="):
            try:
                d.x28_is_guest_base = int(line.split("=", 1)[1].strip())
            except ValueError:
                pass
        elif line.startswith("telemetry_source="):
            d.telemetry_source = line.split("=", 1)[1].strip()
        else:
            mf = _RE_FRAME.match(line)
            if mf:
                d.frames.append(FrameInfo(index=int(mf.group(1)), pc=int(mf.group(2), 16)))
                continue
            for mr in _RE_KV_HEX.finditer(line):
                d.registers[mr.group(1)] = int(mr.group(2), 16)
    return d


# ---------- Android Tombstone Protobuf (.pb) Parser ----------
def _parse_pb_signal(data: bytes) -> Tuple[Optional[int], Optional[int], Optional[int]]:
    sig_num = None
    sig_code = None
    fault_addr = None
    for fno, wt, val in iter_pb_fields(data):
        if fno == 1 and wt == 0:
            sig_num = int(val)
        elif fno == 3 and wt == 0:
            sig_code = int(val)
        elif fno == 6 and wt == 0:
            fault_addr = int(val)
    return sig_num, sig_code, fault_addr


def _parse_pb_register(data: bytes) -> Tuple[str, int]:
    name = ""
    u64 = 0
    for fno, wt, val in iter_pb_fields(data):
        if fno == 1 and wt == 2:
            name = bytes(val).decode("utf-8", errors="replace")
        elif fno == 2 and wt == 0:
            u64 = int(val)
    return name, u64


def _parse_pb_frame(data: bytes, index: int) -> FrameInfo:
    fi = FrameInfo(index=index, pc=0)
    for fno, wt, val in iter_pb_fields(data):
        if fno == 1 and wt == 0:
            fi.rel_pc = int(val)
        elif fno == 2 and wt == 0:
            fi.pc = int(val)
        elif fno == 4 and wt == 2:
            fi.function_name = bytes(val).decode("utf-8", errors="replace")
        elif fno == 6 and wt == 2:
            fi.file_name = bytes(val).decode("utf-8", errors="replace")
        elif fno == 8 and wt == 2:
            fi.build_id = bytes(val).decode("utf-8", errors="replace")
    return fi


def _parse_pb_thread(data: bytes) -> Tuple[Optional[int], str, Dict[str, int], List[FrameInfo]]:
    tid = None
    tname = ""
    regs: Dict[str, int] = {}
    frames: List[FrameInfo] = []
    for fno, wt, val in iter_pb_fields(data):
        if fno == 1 and wt == 0:
            tid = int(val)
        elif fno == 2 and wt == 2:
            tname = bytes(val).decode("utf-8", errors="replace")
        elif fno == 3 and wt == 2:
            rn, rv = _parse_pb_register(bytes(val))
            if rn:
                regs[rn] = rv
        elif fno == 4 and wt == 2:
            frames.append(_parse_pb_frame(bytes(val), len(frames)))
    return tid, tname, regs, frames


def parse_tombstone_pb(data: bytes) -> ParsedDump:
    """
    Parse Android Tombstone protobuf wire format (Tombstone proto):
      field 1: build_fingerprint (string)
      field 7: tid (varint)
      field 10: signal_info (Signal message: 1=number, 3=code, 6=fault_address)
      field 15: threads map entry {1=tid, 2=Thread} OR direct Thread message
      field 16: direct build_id convenience extension (if present)
    """
    d = ParsedDump(kind="tombstone_pb")
    for fno, wt, val in iter_pb_fields(data):
        if fno == 7 and wt == 0:
            d.tid = int(val)
        elif fno == 10 and wt == 2:
            d.signal, d.si_code, d.fault_address = _parse_pb_signal(bytes(val))
        elif fno == 16 and wt == 2 and not d.build_id:
            d.build_id = bytes(val).decode("utf-8", errors="replace")
        elif fno == 15 and wt == 2:
            raw_entry = bytes(val)
            # Detect protobuf map<uint32, Thread> entry (field 2 is embedded Thread message)
            is_map_entry = False
            thread_bytes = raw_entry
            entry_tid = None
            for efno, ewt, eval_ in iter_pb_fields(raw_entry):
                if efno == 1 and ewt == 0:
                    entry_tid = int(eval_)
                elif efno == 2 and ewt == 2:
                    # Peek: in Thread message field 2 is string name; in map entry field 2 is Thread
                    sub = bytes(eval_)
                    try:
                        sub_fields = list(iter_pb_fields(sub))
                        if any(sf == 3 or sf == 4 for sf, _, _ in sub_fields):
                            is_map_entry = True
                            thread_bytes = sub
                    except ValueError:
                        pass
            tid, tname, regs, frames = _parse_pb_thread(thread_bytes)
            if is_map_entry and tid is None:
                tid = entry_tid
            if not d.frames or (d.tid is not None and tid == d.tid):
                if tid is not None and d.tid is None:
                    d.tid = tid
                d.thread_name = tname
                d.registers = regs
                d.frames = frames
                for fi in frames:
                    if fi.build_id and not d.build_id:
                        d.build_id = fi.build_id
                        break
    return d


# ---------- Ring Log Parser ----------
@dataclass
class RingParseResult:
    valid: bool
    magic: int = 0
    version: int = 0
    capacity: int = 0
    write_off: int = 0
    wrap_gen: int = 0
    records: List[str] = field(default_factory=list)
    truncated_count: int = 0
    corrupt_resync_bytes: int = 0


def parse_ring_log(data: bytes) -> RingParseResult:
    if len(data) < RING_HEADER_BYTES:
        return RingParseResult(valid=False)
    magic, version, capacity, _reserved, write_off, wrap_gen = struct.unpack_from("<IIIIQI", data, 0)
    if magic != RING_MAGIC:
        return RingParseResult(valid=False, magic=magic)

    res = RingParseResult(
        valid=True,
        magic=magic,
        version=version,
        capacity=capacity,
        write_off=write_off,
        wrap_gen=wrap_gen,
    )
    payload_end = min(len(data), RING_HEADER_BYTES + capacity)
    # Only scan written range if no wrap yet
    if wrap_gen == 0 and write_off < capacity:
        payload_end = min(payload_end, RING_HEADER_BYTES + write_off)

    pos = RING_HEADER_BYTES
    while pos + RING_REC_HDR_BYTES <= payload_end:
        rec_len, state_flag, seq_no, _ts_ns, stored_crc = struct.unpack_from("<HHIQI", data, pos)
        if rec_len == 0 and state_flag == 0 and seq_no == 0 and stored_crc == 0:
            # Unused or wrap-padded zero slot: advance 4 B
            pos += 4
            continue

        sane_len = (
            rec_len >= RING_REC_HDR_BYTES
            and rec_len <= RING_REC_MAX_BYTES
            and (rec_len % 4) == 0
            and (pos + rec_len) <= payload_end
        )
        if not sane_len:
            res.truncated_count += 1
            res.corrupt_resync_bytes += 4
            res.records.append(f"[truncated_record seq={seq_no} len={rec_len} flag={state_flag}]")
            pos += 4
            continue

        body = data[pos + RING_REC_HDR_BYTES : pos + rec_len]
        calc_crc = crc32c(body)
        if state_flag != RING_REC_COMMITTED or calc_crc != stored_crc:
            res.truncated_count += 1
            res.records.append(f"[truncated_record seq={seq_no} len={rec_len} flag={state_flag}]")
            pos += rec_len
            continue

        text = body.rstrip(b"\x00").decode("utf-8", errors="replace")
        res.records.append(text)
        pos += rec_len

    return res


# ---------- Symbolization & Guest VA Lookup ----------
_RE_COLD_SUFFIX = re.compile(r"\.cold(?:\.\d+)?$")
_RE_GUEST_FUNC = re.compile(r"\b(L_[0-9A-Fa-f]{8})\b")
_RE_GUEST_VA_COMMENT = re.compile(r"/\*\s*(?:0x)?([0-9A-Fa-f]{8})(?:\s*[:*]|\s|\*/)")


def strip_cold_suffix(func_name: str) -> str:
    return _RE_COLD_SUFFIX.sub("", func_name.strip())


def extract_guest_func(func_name: str) -> Optional[str]:
    clean = strip_cold_suffix(func_name)
    m = _RE_GUEST_FUNC.search(clean)
    return m.group(1).upper().replace("L_", "L_") if m else None


def find_nearest_guest_va(chunk_path: Path, line_no: int, max_lookback: int = 80) -> Optional[str]:
    if not chunk_path.is_file() or line_no <= 0:
        return None
    try:
        lines = chunk_path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return None
    idx = min(line_no - 1, len(lines) - 1)
    lo = max(0, idx - max_lookback)
    for i in range(idx, lo - 1, -1):
        m = _RE_GUEST_VA_COMMENT.search(lines[i])
        if m:
            return f"0x{m.group(1).upper()}"
    return None


def find_symbolizer_bin(explicit: Optional[str] = None) -> Optional[str]:
    if explicit:
        return explicit if Path(explicit).exists() else None
    for cand in DEFAULT_SYMBOLIZER_CANDIDATES:
        if os.path.sep in cand:
            if Path(cand).exists():
                return cand
        else:
            from shutil import which
            w = which(cand)
            if w:
                return w
    return None


def resolve_unstripped_so(symbols_root: Path, build_id: str) -> Optional[Path]:
    if not build_id:
        return None
    cand = symbols_root / build_id / "libdw8recomp.so.bolt.unstripped"
    if cand.is_file():
        return cand
    return None


_RE_CHUNK_FILE = re.compile(r"dw8_chunk_\d+\.c$")


def _parse_symbolizer_loc(loc: str) -> Tuple[str, int]:
    m = re.match(r"^(.*):(\d+):(\d+)$", loc)
    if m:
        return m.group(1), int(m.group(2))
    m2 = re.match(r"^(.*):(\d+)$", loc)
    if m2:
        return m2.group(1), int(m2.group(2))
    return loc, 0


def parse_symbolizer_block(blk: str) -> List[Tuple[str, str, int]]:
    lines = [ln.strip() for ln in blk.splitlines() if ln.strip()]
    inline_frames: List[Tuple[str, str, int]] = []
    i = 0
    while i < len(lines):
        fn = lines[i]
        if i + 1 < len(lines):
            f_name, ln_no = _parse_symbolizer_loc(lines[i + 1])
            inline_frames.append((fn, f_name, ln_no))
            i += 2
        else:
            inline_frames.append((fn, "", 0))
            i += 1
    return inline_frames


def pick_preferred_inline_frame(inline_frames: List[Tuple[str, str, int]]) -> Tuple[Tuple[str, str, int], Optional[Tuple[str, str, int]]]:
    """
    Prefer the first inline frame matching a lifted guest function (L_00XXXXXX,
    with *.cold.* stripped) or a generated dw8_chunk_*.c file, so innermost
    runtime header inlines (e.g. flags_logic_zf in cpu.h) do not hide the guest PC.
    Returns (chosen_frame, innermost_frame_if_different).
    """
    if not inline_frames:
        return ("", "", 0), None
    for idx, frame in enumerate(inline_frames):
        fn, fname, ln_no = frame
        if fn and fn != "??" and extract_guest_func(fn):
            return frame, (inline_frames[0] if idx > 0 else None)
        if fname and fname != "??" and ln_no > 0 and _RE_CHUNK_FILE.search(Path(fname).name):
            return frame, (inline_frames[0] if idx > 0 else None)
    return inline_frames[0], None


def run_llvm_symbolizer(symbolizer_bin: str, so_path: Path, addrs: List[int]) -> List[List[Tuple[str, str, int]]]:
    if not addrs:
        return []
    cmd = [symbolizer_bin, "--inlines", "--demangle", "-e", str(so_path)]
    stdin_text = "\n".join(f"0x{a:x}" for a in addrs) + "\n"
    proc = subprocess.run(cmd, input=stdin_text, text=True, capture_output=True, check=False)
    blocks = proc.stdout.strip().split("\n\n") if proc.stdout.strip() else []
    return [parse_symbolizer_block(blk) for blk in blocks]


def symbolize_dump(
    dump: ParsedDump,
    symbols_root: Path,
    chunks_dir: Path,
    symbolizer_bin: Optional[str] = None,
    so_override: Optional[Path] = None,
) -> Dict[str, object]:
    so_path = so_override or resolve_unstripped_so(symbols_root, dump.build_id)
    sym_bin = find_symbolizer_bin(symbolizer_bin)

    resolved_frames: List[Dict[str, object]] = []
    sym_results: List[List[Tuple[str, str, int]]] = []
    if so_path and sym_bin and dump.frames:
        addrs = [f.rel_pc if f.rel_pc is not None else f.pc for f in dump.frames]
        sym_results = run_llvm_symbolizer(sym_bin, so_path, addrs)

    for i, f in enumerate(dump.frames):
        raw_fn = f.function_name
        file_name = f.file_name
        line_no = 0
        inlined_from: Optional[Dict[str, object]] = None
        if i < len(sym_results) and sym_results[i]:
            (sfn, sfile, sline), innermost = pick_preferred_inline_frame(sym_results[i])
            if sfn and sfn != "??":
                raw_fn = sfn
            if sfile and sfile != "??":
                file_name = sfile
            line_no = sline
            if innermost is not None:
                inlined_from = {
                    "function": innermost[0],
                    "file": innermost[1],
                    "line": innermost[2],
                }

        clean_fn = strip_cold_suffix(raw_fn) if raw_fn else ""
        guest_fn = extract_guest_func(raw_fn) if raw_fn else None
        guest_va = None

        if file_name and line_no > 0:
            p = Path(file_name)
            if not p.is_file():
                p = chunks_dir / p.name
            guest_va = find_nearest_guest_va(p, line_no)

        entry: Dict[str, object] = {
            "index": f.index,
            "pc": f"0x{f.pc:x}",
            "rel_pc": f"0x{f.rel_pc:x}" if f.rel_pc is not None else None,
            "raw_function": raw_fn,
            "function": clean_fn,
            "guest_func": guest_fn,
            "file": file_name,
            "line": line_no,
            "guest_va": guest_va,
        }
        if inlined_from is not None:
            entry["inlined_from"] = inlined_from
        resolved_frames.append(entry)

    return {
        "kind": dump.kind,
        "build_id": dump.build_id,
        "signal": dump.signal,
        "si_code": dump.si_code,
        "fault_address": f"0x{dump.fault_address:x}" if dump.fault_address is not None else None,
        "tid": dump.tid,
        "thread_name": dump.thread_name,
        "x28_is_guest_base": dump.x28_is_guest_base,
        "telemetry_source": dump.telemetry_source,
        "so_path": str(so_path) if so_path else None,
        "frames": resolved_frames,
    }


# ---------- Built-in Self-Test ----------
def run_self_test() -> int:
    # 1. Text dump parsing
    sample_txt = (
        "dw8_dump_kind=crash\n"
        "build_id=deadbeefcafebabe0123456789abcdef01234567\n"
        "ts_mono_ns=123456789\n"
        "sig=11 si_code=1 si_addr=0x00000000dead0010 si_in_guest=0\n"
        "tid=4242 thread_name=DW8_Main\n"
        "x28_is_guest_base=0\n"
        "telemetry_source=DEGRADED\n"
        "regs_arm64:\n"
        "  x28=0xdeadbeef00000000 pc=0x0000000000123456\n"
        "backtrace:\n"
        "  #0 pc 0x0000000000123456\n"
        "  #1 pc 0x0000000000123789\n"
    )
    td = parse_text_dump(sample_txt)
    assert td.kind == "crash"
    assert td.signal == 11
    assert td.fault_address == 0xDEAD0010
    assert td.x28_is_guest_base == 0
    assert td.telemetry_source == "DEGRADED"
    assert len(td.frames) == 2

    # 2. Synthetic API 31+ Protobuf Tombstone (.pb) with .cold.* function & guest VA lookup
    with tempfile.TemporaryDirectory() as tmp:
        chunk_file = Path(tmp) / "dw8_chunk_000.c"
        chunk_file.write_text(
            "void L_00746530(CPU *c) {\n"
            "    c->esp -= 4; /* 00746530: sub esp, 4 */\n"
            "    c->eax = 1;  /* 0x00746536 */\n"
            "    /* line without va */\n"
            "}\n",
            encoding="utf-8",
        )
        sig_msg = pb_field_varint(1, 11) + pb_field_varint(3, 1) + pb_field_varint(6, 0x10203040)
        frame0 = (
            pb_field_varint(1, 0x4560)
            + pb_field_varint(2, 0x7000004560)
            + pb_field_str(4, "L_00746530.cold.1")
            + pb_field_str(6, str(chunk_file))
            + pb_field_str(8, "0123456789abcdef0123456789abcdef01234567")
        )
        reg0 = pb_field_str(1, "x28") + pb_field_varint(2, 0xDEADBEEF00000000)
        thread_msg = pb_field_varint(1, 777) + pb_field_str(2, "DW8_Main") + pb_field_bytes(3, reg0) + pb_field_bytes(4, frame0)
        map_entry = pb_field_varint(1, 777) + pb_field_bytes(2, thread_msg)
        tomb_pb = pb_field_varint(7, 777) + pb_field_bytes(10, sig_msg) + pb_field_bytes(15, map_entry)

        pb_dump = parse_tombstone_pb(tomb_pb)
        assert pb_dump.signal == 11
        assert pb_dump.fault_address == 0x10203040
        assert pb_dump.tid == 777
        assert pb_dump.thread_name == "DW8_Main"
        assert pb_dump.registers.get("x28") == 0xDEADBEEF00000000
        assert strip_cold_suffix(pb_dump.frames[0].function_name) == "L_00746530"
        assert extract_guest_func(pb_dump.frames[0].function_name) == "L_00746530"
        assert find_nearest_guest_va(chunk_file, 4) == "0x00746536"
        assert find_nearest_guest_va(chunk_file, 2) == "0x00746530"

    # 3. Ring log parser: valid + state_flag=0 + bad CRC32C + corrupt rec_len resync
    def make_rec(seq: int, flag: int, body: bytes, corrupt_crc: bool = False) -> bytes:
        pad = (-len(body)) % 4
        padded = body + (b"\x00" * pad)
        rec_len = RING_REC_HDR_BYTES + len(padded)
        crc = crc32c(padded)
        if corrupt_crc:
            crc ^= 0x12345678
        return struct.pack("<HHIQI", rec_len, flag, seq, 1000 + seq, crc) + padded

    r1 = make_rec(1, RING_REC_COMMITTED, b"BOOT:OK")
    r2 = make_rec(2, RING_REC_RESERVED, b"HALF:WRITE")
    r3 = make_rec(3, RING_REC_COMMITTED, b"BAD:CRC", corrupt_crc=True)
    corrupt_hdr = struct.pack("<HHIQI", 5, RING_REC_COMMITTED, 4, 1004, 0)[:4]  # misaligned len=5 -> resync 4 B
    r5 = make_rec(5, RING_REC_COMMITTED, b"SURVIVED:YES")
    payload = r1 + r2 + r3 + corrupt_hdr + r5
    header = struct.pack("<IIIIQI", RING_MAGIC, 1, 4096, 0, len(payload), 0) + b"\x00" * 36
    assert len(header) == RING_HEADER_BYTES
    ring_res = parse_ring_log(header + payload)
    assert ring_res.valid
    assert "BOOT:OK" in ring_res.records
    assert "SURVIVED:YES" in ring_res.records
    assert any("[truncated_record seq=2 " in r for r in ring_res.records)
    assert any("[truncated_record seq=3 " in r for r in ring_res.records)
    assert ring_res.truncated_count == 3
    assert ring_res.corrupt_resync_bytes == 4

    # 4. Regression test: multi-frame --inlines block where innermost frame is cpu.h header
    #    and outer frame is L_0058D410.cold.0 in dw8_chunk_220.c
    inline_blk = (
        "flags_logic_zf\n"
        "/home/xx/workspace/dw8-recomp/runtime/core/cpu.h:329:5\n"
        "L_0058D410.cold.0\n"
        "/home/xx/workspace/dw8-recomp/generated/chunks/dw8_chunk_220.c:3488:5\n"
    )
    parsed_inlines = parse_symbolizer_block(inline_blk)
    assert len(parsed_inlines) == 2
    chosen, innermost = pick_preferred_inline_frame(parsed_inlines)
    assert chosen[0] == "L_0058D410.cold.0"
    assert strip_cold_suffix(chosen[0]) == "L_0058D410"
    assert extract_guest_func(chosen[0]) == "L_0058D410"
    assert chosen[1].endswith("dw8_chunk_220.c") and chosen[2] == 3488
    assert innermost is not None and innermost[0] == "flags_logic_zf"

    print("symbolize_crash.py self-test: PASS (text dump + synthetic .pb + .cold strip + inline unwind + VA lookup + ring log truncation)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Symbolize DW8 crash/hang/tombstone dumps & parse dw8_ring.log")
    ap.add_argument("dump", nargs="?", help="Path to crash_<ts>.txt, hang_<ts>.txt, or exit_<ts>.pb")
    ap.add_argument("--ring-log", help="Optional path to dw8_ring.log")
    ap.add_argument("--symbols-root", default="build/symbols", help="Symbols root dir containing <build-id>/")
    ap.add_argument("--chunks-dir", default="generated/chunks", help="Generated chunk C dir")
    ap.add_argument("--symbolizer", default=None, help="Explicit path to llvm-symbolizer")
    ap.add_argument("--so", default=None, help="Explicit path to unstripped .so override")
    ap.add_argument("--json", action="store_true", help="Emit JSON output")
    ap.add_argument("--self-test", action="store_true", help="Run built-in self-tests")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    out: Dict[str, object] = {}
    if args.dump:
        p = Path(args.dump)
        if not p.is_file():
            print(f"ERROR: dump not found: {p}", file=sys.stderr)
            return 2
        if p.suffix.lower() == ".pb":
            dump = parse_tombstone_pb(p.read_bytes())
        else:
            dump = parse_text_dump(p.read_text(encoding="utf-8", errors="replace"))
        out["dump"] = symbolize_dump(
            dump,
            Path(args.symbols_root),
            Path(args.chunks_dir),
            symbolizer_bin=args.symbolizer,
            so_override=Path(args.so) if args.so else None,
        )

    if args.ring_log:
        rp = Path(args.ring_log)
        if not rp.is_file():
            print(f"ERROR: ring log not found: {rp}", file=sys.stderr)
            return 2
        rres = parse_ring_log(rp.read_bytes())
        out["ring_log"] = {
            "valid": rres.valid,
            "version": rres.version,
            "capacity": rres.capacity,
            "write_off": rres.write_off,
            "wrap_gen": rres.wrap_gen,
            "truncated_count": rres.truncated_count,
            "corrupt_resync_bytes": rres.corrupt_resync_bytes,
            "records": rres.records,
        }

    if not out:
        ap.print_help()
        return 1

    if args.json:
        print(json.dumps(out, indent=2))
    else:
        if "dump" in out:
            d = out["dump"]
            print(f"kind={d['kind']} build_id={d['build_id']} sig={d['signal']} fault={d['fault_address']} tid={d['tid']} ({d['thread_name']}) x28_is_guest_base={d['x28_is_guest_base']} tel={d['telemetry_source']}")
            for fr in d["frames"]:
                va = f" guest_va={fr['guest_va']}" if fr["guest_va"] else ""
                gfn = f" guest_fn={fr['guest_func']}" if fr["guest_func"] else ""
                loc = f" {fr['file']}:{fr['line']}" if fr["file"] else ""
                print(f"  #{fr['index']} {fr['pc']} {fr['function']}{gfn}{loc}{va}")
        if "ring_log" in out:
            rl = out["ring_log"]
            print(f"ring_log valid={rl['valid']} truncated={rl['truncated_count']} resync_bytes={rl['corrupt_resync_bytes']} records={len(rl['records'])}")
            for rec in rl["records"]:
                print(f"  {rec}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
