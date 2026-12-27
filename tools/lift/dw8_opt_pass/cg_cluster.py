"""
tools/lift/dw8_opt_pass/cg_cluster.py

Call-graph clustering across C chunks (--cluster-cg): groups tightly coupled
callers and callees into the same translation unit to maximize Clang inlining
and cross-function optimization without LTO overhead.
"""
from __future__ import annotations

import collections
from capstone.x86 import X86_OP_IMM


def cluster_call_graph(vas, ir_map, chunk_size: int, crt_overrides, pgo_weights=None):
    """Partition `vas` into chunk batches of up to `chunk_size` functions by call-graph affinity."""
    va_set = set(vas)
    adj = collections.defaultdict(lambda: collections.Counter())
    in_deg = collections.Counter()

    for va in vas:
        if va in crt_overrides or va not in ir_map:
            continue
        insns, _end, _labels, _jt = ir_map[va]
        for ins in insns:
            m = ins.mnemonic
            if m in ("call", "jmp") and ins.operands and ins.operands[0].type == X86_OP_IMM:
                tgt = ins.operands[0].imm & 0xFFFFFFFF
                if tgt != va and tgt in va_set and tgt not in crt_overrides:
                    w = 2 if m == "call" else 1
                    if pgo_weights and tgt in pgo_weights:
                        w += min(16, pgo_weights[tgt] // 100)
                    adj[va][tgt] += w
                    adj[tgt][va] += w
                    in_deg[tgt] += 1

    # Seed priority queue by highest call-degree + PGO weight + VA order
    def seed_key(v):
        pw = pgo_weights.get(v, 0) if pgo_weights else 0
        return (-pw, -len(adj[v]), -in_deg[v], v)

    unassigned = set(vas)
    ordered_seeds = sorted(vas, key=seed_key)
    chunks = []

    for seed in ordered_seeds:
        if seed not in unassigned:
            continue
        batch = []
        # Greedy heavy-edge BFS expansion up to chunk_size
        frontier = collections.Counter({seed: 1})
        while frontier and len(batch) < chunk_size:
            best_va = max(frontier.keys(), key=lambda u: (frontier[u], -u))
            del frontier[best_va]
            if best_va not in unassigned:
                continue
            unassigned.remove(best_va)
            batch.append(best_va)
            for nb, w in adj[best_va].items():
                if nb in unassigned:
                    frontier[nb] += w
        if batch:
            chunks.append(batch)

    return chunks
