"""
tools/lift/dw8_opt_pass/__init__.py

Modular IR & ABI optimization passes for dw8-recomp.
"""
from .eflags_scc import solve_interproc_eflags_scc, find_ucomiss_fusions
from .switch_lowering import emit_switch_lowering
from .tbaa_domains import apply_tbaa_domains
from .ssa_reg_promo import promote_local_ssa
from .inline_cache import rewrite_indirect_inline_caches
from .cg_cluster import cluster_call_graph
from .hot_abi import apply_hot_abi_opt

__all__ = [
    "solve_interproc_eflags_scc",
    "find_ucomiss_fusions",
    "emit_switch_lowering",
    "apply_tbaa_domains",
    "promote_local_ssa",
    "rewrite_indirect_inline_caches",
    "cluster_call_graph",
    "apply_hot_abi_opt",
]
