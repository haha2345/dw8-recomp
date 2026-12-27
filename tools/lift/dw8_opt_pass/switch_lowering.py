"""
tools/lift/dw8_opt_pass/switch_lowering.py

O(1) C switch lowering for computed jump-table branches (913+ Launch.exe switch tables).
"""
from __future__ import annotations


def emit_switch_lowering(addr_expr: str, targets, labels):
    """Emit O(1) C `switch (_jt)` statement for a jump table."""
    uniq_tgts = sorted(set(targets))
    out = [f"{{ uint32_t _jt = rd32({addr_expr}); switch (_jt) {{"]
    for tv in uniq_tgts:
        if tv in labels:
            out.append(f"  case 0x{tv:08X}u: goto L_{tv:08X};")
        else:
            out.append(f"  case 0x{tv:08X}u: dispatch(c, 0x{tv:08X}u); return;")
    out.append("  default: dispatch_jmp(c, _jt); return; } }")
    return out
