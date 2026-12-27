"""
tools/lift/dw8_opt_pass/cg_cluster.py

Deterministic Pass-1 IR instruction-estimate call-graph clustering & bin-packing
across C translation units (Phase B M2.1 / D-18 / RT-04):
  1. Estimates per-function emitted C byte footprint strictly from Pass-1 IR
     (`(insns, end, labels, jumptables)` + `hot_abi` leaf frame structure),
     completely decoupled from Pass-2 C text and `DIRECT_CALL_WRAPPERS`.
  2. Splits oversized call-graph connected components (e.g. the 200+ MB core
     component) at function boundaries via deterministic heavy-edge BFS so every
     TU stays `<= max_tu_bytes` (default 3,000,000 B = 3.0 MB).
  3. Packs small connected components and singletons in ascending guest VA order
     into balanced `1.5–3.0 MB` TUs (`~70–150` TUs total), eliminating massive
     per-TU `dw8_lifted_decls.h` re-parsing overhead while preserving 100%
     chunk-boundary determinism across `M2.5` wrapper hooks.
"""
from __future__ import annotations

import collections
from typing import Dict, Iterable, List, Optional, Sequence, Set, Tuple
from capstone.x86 import X86_OP_IMM

from .hot_abi import _analyze_stack_frame

DEFAULT_MAX_TU_BYTES = 3_000_000
DEFAULT_MIN_TU_BYTES = 1_500_000
CHUNK_HEADER_EST_BYTES = 185


def estimate_ir_function_bytes(
    va: int,
    ir_entry: Optional[tuple],
    crt_overrides: Iterable[int] = (),
    enable_hot_abi: bool = True,
) -> int:
    """Estimate emitted C byte size for `va` strictly from Pass-1 IR.

    Invariant (RT-04): depends ONLY on disassembled Pass-1 IR `(insns, end, labels, jumptables)`
    and `crt_overrides` / `enable_hot_abi`, NEVER on `DIRECT_CALL_WRAPPERS` or C text length.
    """
    if va in crt_overrides or ir_entry is None or not ir_entry[0]:
        return 1100
    insns, _end, labels, jumptables = ir_entry
    n_insns = len(insns)
    n_labels = len(labels)
    n_jt_cases = sum(len(targets) for targets in jumptables.values())

    est = 210 + 124 * n_insns + 14 * n_labels + 96 * n_jt_cases
    if enable_hot_abi:
        is_hot_leaf, _, _, _ = _analyze_stack_frame(insns, labels)
        if is_hot_leaf:
            # Dual-entry hot ABI emits L_*_orig + L_*_native + L_* trampoline
            est += 360 + 112 * n_insns + 12 * n_labels
    return est


def _order_component_heavy_bfs(
    comp: Sequence[int],
    adj: Dict[int, collections.Counter],
    seed_key,
) -> List[int]:
    if len(comp) <= 1:
        return list(comp)
    unassigned: Set[int] = set(comp)
    ordered: List[int] = []
    for seed in sorted(comp, key=seed_key):
        if seed not in unassigned:
            continue
        frontier = collections.Counter({seed: 1})
        while frontier:
            best_va = max(frontier.keys(), key=lambda u: (frontier[u], -u))
            del frontier[best_va]
            if best_va not in unassigned:
                continue
            unassigned.remove(best_va)
            ordered.append(best_va)
            for nb, w in adj[best_va].items():
                if nb in unassigned:
                    frontier[nb] += w
    return ordered


def cluster_call_graph(
    vas: Sequence[int],
    ir_map: dict,
    chunk_size: int = 500,
    crt_overrides: Iterable[int] = (),
    pgo_weights: Optional[Dict[int, int]] = None,
    max_tu_bytes: int = DEFAULT_MAX_TU_BYTES,
    min_tu_bytes: int = DEFAULT_MIN_TU_BYTES,
    enable_hot_abi: bool = True,
) -> List[List[int]]:
    """Partition `vas` into deterministic `<= max_tu_bytes` TU batches using Pass-1 IR estimates."""
    del chunk_size  # Replaced by Pass-1 IR byte budget (D-18 / ERR-B06); kept for call-site compatibility
    sorted_vas = sorted(set(vas))
    if not sorted_vas:
        return []

    crt_set = set(crt_overrides or ())
    va_set = set(sorted_vas)
    max_budget = max(65536, int(max_tu_bytes))
    min_budget = max(32768, min(int(min_tu_bytes), max_budget // 2))

    est_map: Dict[int, int] = {
        va: estimate_ir_function_bytes(va, ir_map.get(va), crt_set, enable_hot_abi=enable_hot_abi)
        for va in sorted_vas
    }

    adj: Dict[int, collections.Counter] = collections.defaultdict(collections.Counter)
    in_deg: collections.Counter = collections.Counter()

    for va in sorted_vas:
        if va in crt_set or va not in ir_map:
            continue
        insns, _end, _labels, _jt = ir_map[va]
        for ins in insns:
            m = ins.mnemonic
            if m in ("call", "jmp") and ins.operands and ins.operands[0].type == X86_OP_IMM:
                tgt = ins.operands[0].imm & 0xFFFFFFFF
                if tgt != va and tgt in va_set and tgt not in crt_set:
                    w = 2 if m == "call" else 1
                    if pgo_weights and tgt in pgo_weights:
                        w += min(16, pgo_weights[tgt] // 100)
                    adj[va][tgt] += w
                    adj[tgt][va] += w
                    in_deg[tgt] += 1

    def seed_key(v: int) -> Tuple[int, int, int, int]:
        pw = pgo_weights.get(v, 0) if pgo_weights else 0
        return (-pw, -len(adj[v]), -in_deg[v], v)

    # 1. Extract deterministic undirected call-graph connected components
    visited: Set[int] = set()
    components: List[List[int]] = []
    for va in sorted_vas:
        if va in visited:
            continue
        comp: List[int] = []
        q = collections.deque([va])
        visited.add(va)
        while q:
            u = q.popleft()
            comp.append(u)
            for nb in sorted(adj[u].keys()):
                if nb not in visited:
                    visited.add(nb)
                    q.append(nb)
        comp.sort()
        components.append(comp)

    # 2. Split oversized components (> max_budget) at function boundaries via heavy-edge BFS;
    #    collect small components & trailing sub-slices for ascending-VA bin packing.
    large_chunks: List[List[int]] = []
    small_units: List[Tuple[int, List[int], int]] = []  # (min_va, ordered_vas, unit_est_bytes)

    for comp in components:
        comp_est = sum(est_map[v] for v in comp)
        if CHUNK_HEADER_EST_BYTES + comp_est <= max_budget:
            ordered = _order_component_heavy_bfs(comp, adj, seed_key)
            small_units.append((comp[0], ordered, comp_est))
            continue

        unassigned: Set[int] = set(comp)
        seeds = sorted(comp, key=seed_key)
        seed_idx = 0
        frontier: collections.Counter = collections.Counter()
        cur_batch: List[int] = []
        cur_est = CHUNK_HEADER_EST_BYTES

        while unassigned:
            if not frontier:
                while seed_idx < len(seeds) and seeds[seed_idx] not in unassigned:
                    seed_idx += 1
                frontier[seeds[seed_idx]] = 1
            best_va = max(frontier.keys(), key=lambda u: (frontier[u], -u))
            del frontier[best_va]
            if best_va not in unassigned:
                continue

            fn_est = est_map[best_va]
            if cur_batch and (cur_est + fn_est > max_budget):
                if cur_est >= min_budget:
                    large_chunks.append(cur_batch)
                else:
                    small_units.append((min(cur_batch), cur_batch, cur_est - CHUNK_HEADER_EST_BYTES))
                cur_batch = []
                cur_est = CHUNK_HEADER_EST_BYTES

            unassigned.remove(best_va)
            cur_batch.append(best_va)
            cur_est += fn_est
            for nb, w in adj[best_va].items():
                if nb in unassigned:
                    frontier[nb] += w

        if cur_batch:
            if cur_est >= min_budget:
                large_chunks.append(cur_batch)
            else:
                small_units.append((min(cur_batch), cur_batch, cur_est - CHUNK_HEADER_EST_BYTES))

    # 3. Pack small components & singletons in ascending guest VA order into 1.5–3.0 MB TUs
    small_units.sort(key=lambda item: item[0])
    packed_chunks: List[List[int]] = []
    cur_batch = []
    cur_est = CHUNK_HEADER_EST_BYTES

    for _min_va, unit_vas, unit_est in small_units:
        if cur_batch and (cur_est + unit_est > max_budget):
            packed_chunks.append(cur_batch)
            cur_batch = []
            cur_est = CHUNK_HEADER_EST_BYTES
        cur_batch.extend(unit_vas)
        cur_est += unit_est

    if cur_batch:
        if packed_chunks:
            prev_est = CHUNK_HEADER_EST_BYTES + sum(est_map[v] for v in packed_chunks[-1])
            if prev_est + (cur_est - CHUNK_HEADER_EST_BYTES) <= max_budget:
                packed_chunks[-1].extend(cur_batch)
            else:
                packed_chunks.append(cur_batch)
        else:
            packed_chunks.append(cur_batch)

    chunks = large_chunks + packed_chunks
    return chunks
