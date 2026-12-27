"""
tools/lift/dw8_opt_pass/inline_cache.py

Rewrites indirect dispatch(c, _ct) / dispatch_jmp(c, target) sites to
LRCPC3-backed lock-free bimorphic inline caches (dw8_ic2_call / dw8_ic_bimorphic_t).
"""
from __future__ import annotations

import re

_IND_CALL_RE = re.compile(
    r"\{\s*uint32_t\s+_ct\s*=\s*([^;]+);\s*push32\(c,\s*(0x[0-9A-Fa-f]+u)\);\s*dispatch\(c,\s*_ct\);\s*\}"
)
_IND_JMP_RE = re.compile(
    r"/\*\s*indirect jmp\s*\*/\s*dispatch_jmp\(c,\s*([^)]+)\);\s*return;"
)
_JT_DEFAULT_RE = re.compile(r"\bdefault:\s*dispatch_jmp\(c,\s*_jt\);\s*return;")


def rewrite_indirect_inline_caches(text: str, stats=None) -> str:
    """Rewrite indirect calls/jumps in chunk C text to dw8_ic2_call slots."""
    counter = [0]

    def _next_id():
        counter[0] += 1
        return counter[0]

    def _repl_call(m):
        idx = _next_id()
        if stats is not None:
            stats["ic_call_sites"] += 1
        return (
            f"{{ uint32_t _ct = {m.group(1)}; push32(c, {m.group(2)}); "
            f"static dw8_ic_bimorphic_t _ic_c{idx} = {{{{0u, 0u, NULL}}, {{0u, 0u, NULL}}}}; "
            f"dw8_ic2_call(c, &_ic_c{idx}, _ct); }}"
        )

    def _repl_jmp(m):
        idx = _next_id()
        if stats is not None:
            stats["ic_jmp_sites"] += 1
        return (
            f"{{ uint32_t _jt_ic = {m.group(1)}; "
            f"static dw8_ic_bimorphic_t _ic_j{idx} = {{{{0u, 0u, NULL}}, {{0u, 0u, NULL}}}}; "
            f"dw8_ic2_call(c, &_ic_j{idx}, _jt_ic); return; }}"
        )

    def _repl_jt(m):
        idx = _next_id()
        if stats is not None:
            stats["ic_jt_sites"] += 1
        return (
            f"default: {{ static dw8_ic_bimorphic_t _ic_sw{idx} = {{{{0u, 0u, NULL}}, {{0u, 0u, NULL}}}}; "
            f"dw8_ic2_call(c, &_ic_sw{idx}, _jt); return; }}"
        )

    text = _IND_CALL_RE.sub(_repl_call, text)
    text = _IND_JMP_RE.sub(_repl_jmp, text)
    text = _JT_DEFAULT_RE.sub(_repl_jt, text)
    return text
