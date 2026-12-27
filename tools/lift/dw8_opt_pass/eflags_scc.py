"""
tools/lift/dw8_opt_pass/eflags_scc.py

Whole-program Tarjan SCC interprocedural exact EFLAGS liveness DCE +
ucomiss/comiss/ucomisd/comisd branch peephole fusion.
"""
from __future__ import annotations

import collections
from capstone.x86 import X86_OP_IMM

F_CF = 1 << 0
F_ZF = 1 << 1
F_SF = 1 << 2
F_OF = 1 << 3
F_PF = 1 << 4
F_AF = 1 << 5
ALL_FLAGS = F_CF | F_ZF | F_SF | F_OF | F_PF | F_AF

REP_PREFIXES = frozenset(("rep", "repe", "repz", "repne", "repnz"))
STRING_OPS = frozenset((
    "movsb", "movsw", "movsd", "stosb", "stosw", "stosd",
    "scasb", "scasw", "scasd", "lodsb", "lodsw", "lodsd",
    "cmpsb", "cmpsw", "cmpsd", "insb", "insw", "insd",
    "outsb", "outsw", "outsd",
))
TERMINATORS_NO_FALLTHROUGH = frozenset((
    "ret", "retn", "retf", "iret", "iretd", "hlt", "int", "int3", "ud2",
))

# Exact IEEE-754 predicates matching sse_compare(c, a, b) semantics:
#   a > b       => ZF=0, PF=0, CF=0
#   a < b       => ZF=0, PF=0, CF=1
#   a == b      => ZF=1, PF=0, CF=0
#   unordered   => ZF=1, PF=1, CF=1
UCOMI_JCC_PREDS = {
    "a":   "(_fa > _fb)",
    "nbe": "(_fa > _fb)",
    "ae":  "(_fa >= _fb)",
    "nb":  "(_fa >= _fb)",
    "nc":  "(_fa >= _fb)",
    "b":   "!(_fa >= _fb)",
    "c":   "!(_fa >= _fb)",
    "nae": "!(_fa >= _fb)",
    "be":  "!(_fa > _fb)",
    "na":  "!(_fa > _fb)",
    "p":   "(_fa != _fa || _fb != _fb)",
    "pe":  "(_fa != _fa || _fb != _fb)",
    "np":  "(_fa == _fa && _fb == _fb)",
    "po":  "(_fa == _fa && _fb == _fb)",
    "e":   "!(_fa < _fb || _fa > _fb)",
    "z":   "!(_fa < _fb || _fa > _fb)",
    "ne":  "(_fa < _fb || _fa > _fb)",
    "nz":  "(_fa < _fb || _fa > _fb)",
}


def iterative_tarjan_scc(nodes, adj):
    """Iterative Tarjan's SCC algorithm returning SCCs in topological order
    (callees / sinks first, callers / roots last)."""
    index_counter = 0
    indices = {}
    lowlink = {}
    on_stack = set()
    stack = []
    sccs = []

    for start in nodes:
        if start in indices:
            continue
        call_stack = [(start, iter(adj.get(start, ())))]
        indices[start] = index_counter
        lowlink[start] = index_counter
        index_counter += 1
        stack.append(start)
        on_stack.add(start)

        while call_stack:
            v, it = call_stack[-1]
            try:
                w = next(it)
                if w not in indices:
                    indices[w] = index_counter
                    lowlink[w] = index_counter
                    index_counter += 1
                    stack.append(w)
                    on_stack.add(w)
                    call_stack.append((w, iter(adj.get(w, ()))))
                elif w in on_stack:
                    if indices[w] < lowlink[v]:
                        lowlink[v] = indices[w]
            except StopIteration:
                call_stack.pop()
                if call_stack:
                    parent = call_stack[-1][0]
                    if lowlink[v] < lowlink[parent]:
                        lowlink[parent] = lowlink[v]
                if lowlink[v] == indices[v]:
                    comp = []
                    while True:
                        w = stack.pop()
                        on_stack.remove(w)
                        comp.append(w)
                        if w == v:
                            break
                    sccs.append(comp)
    return sccs


def solve_interproc_eflags_scc(
    lifter, ir_map, addr_taken_set, iat_slot_vas, crt_overrides, direct_wrappers
):
    """Whole-program Tarjan SCC condensation interprocedural EFLAGS solver."""
    lifter.interproc_entry_live_in = None
    lifter.interproc_must_kill = None
    lifter.iat_slot_vas = iat_slot_vas

    fn_summaries = {}
    fwd_summaries = {}
    callers_of = collections.defaultdict(set)
    callees_of = collections.defaultdict(set)

    for fn_va, (insns, end, labels, jumptables) in ir_map.items():
        lifter.jumptables = jumptables
        n = len(insns)
        if n == 0:
            fn_summaries[fn_va] = (0, [], [], [], [], [], [], [], [], [], ())
            fwd_summaries[fn_va] = (0, [], [], [], [], [], [])
            continue

        addr_to_idx = {ins.address: i for i, ins in enumerate(insns)}
        leaders = {0}
        for i, ins in enumerate(insns):
            if ins.address in labels:
                leaders.add(i)
            m = ins.mnemonic
            if m.startswith("lock "):
                m = m[5:]
            parts = m.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                m = parts[1]
            if (
                m in TERMINATORS_NO_FALLTHROUGH
                or m == "call"
                or m == "jmp"
                or (m.startswith("j") and lifter._cond(m) is not None)
                or m in ("loop", "loope", "loopz", "loopne", "loopnz")
            ):
                if i + 1 < n:
                    leaders.add(i + 1)

        block_starts = sorted(leaders)
        num_b = len(block_starts)
        idx_to_block = {s: b for b, s in enumerate(block_starts)}

        pre_gen = [0] * num_b
        pre_kill = [0] * num_b
        full_gen = [0] * num_b
        full_kill = [0] * num_b
        succs = [[] for _ in range(num_b)]
        preds = [[] for _ in range(num_b)]
        static_exit = [0] * num_b
        is_ret = [False] * num_b
        has_plain_ext_exit = [False] * num_b
        dyn_call_tgt = [None] * num_b
        ext_tail_tgts = [[] for _ in range(num_b)]
        all_tail_callees = set()

        def add_ext_edge(b_idx, tva):
            if tva in crt_overrides:
                has_plain_ext_exit[b_idx] = True
                return
            if tva in direct_wrappers:
                static_exit[b_idx] |= ALL_FLAGS
                has_plain_ext_exit[b_idx] = True
                return
            if tva in ir_map:
                ext_tail_tgts[b_idx].append(tva)
                all_tail_callees.add(tva)
                callers_of[tva].add(fn_va)
                callees_of[fn_va].add(tva)
            else:
                static_exit[b_idx] |= ALL_FLAGS
                has_plain_ext_exit[b_idx] = True

        for b in range(num_b):
            s = block_starts[b]
            e = block_starts[b + 1] if b + 1 < num_b else n

            pg = 0
            pk = 0
            for i in range(e - 2, s - 1, -1):
                u, d = lifter._insn_flag_effects(insns[i])
                pg = (pg & ~d) | u
                pk |= d
            pre_gen[b] = pg
            pre_kill[b] = pk

            last_ins = insns[e - 1]
            u_last, d_last = lifter._insn_flag_effects(last_ins)
            fg = u_last
            fk = d_last
            for i in range(e - 2, s - 1, -1):
                u, d = lifter._insn_flag_effects(insns[i])
                fg = (fg & ~d) | u
                fk |= d
            full_gen[b] = fg
            full_kill[b] = fk

            m = last_ins.mnemonic
            if m.startswith("lock "):
                m = m[5:]
            parts = m.split()
            if parts[0] in REP_PREFIXES and len(parts) > 1 and parts[1] not in STRING_OPS:
                m = parts[1]
            ops = last_ins.operands
            nxt = last_ins.address + last_ins.size

            if m in ("ret", "retn", "retf"):
                is_ret[b] = True
            elif m in TERMINATORS_NO_FALLTHROUGH:
                static_exit[b] |= ALL_FLAGS
            elif m == "call":
                if e < n:
                    succs[b].append(idx_to_block[e])
                else:
                    add_ext_edge(b, nxt)
                if ops and ops[0].type == X86_OP_IMM:
                    tva = ops[0].imm & 0xFFFFFFFF
                    if tva != nxt and tva not in crt_overrides and tva not in direct_wrappers and tva in ir_map:
                        dyn_call_tgt[b] = tva
                        callers_of[tva].add(fn_va)
                        callees_of[fn_va].add(tva)
            elif m == "jmp":
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM:
                    tva = t.imm & 0xFFFFFFFF
                    if tva in addr_to_idx:
                        succs[b].append(idx_to_block[addr_to_idx[tva]])
                    else:
                        add_ext_edge(b, tva)
                elif last_ins.address in jumptables:
                    for tv in sorted(set(jumptables[last_ins.address])):
                        if tv in addr_to_idx:
                            succs[b].append(idx_to_block[addr_to_idx[tv]])
                    static_exit[b] |= ALL_FLAGS
                    has_plain_ext_exit[b] = True
                else:
                    static_exit[b] |= ALL_FLAGS
                    has_plain_ext_exit[b] = True
            elif (m.startswith("j") and lifter._cond(m) is not None) or m in (
                "loop", "loope", "loopz", "loopne", "loopnz"
            ):
                if e < n:
                    succs[b].append(idx_to_block[e])
                else:
                    add_ext_edge(b, nxt)
                t = ops[0] if ops else None
                if t is not None and t.type == X86_OP_IMM:
                    tva = t.imm & 0xFFFFFFFF
                    if tva in addr_to_idx:
                        succs[b].append(idx_to_block[addr_to_idx[tva]])
                    else:
                        add_ext_edge(b, tva)
                else:
                    static_exit[b] |= ALL_FLAGS
                    has_plain_ext_exit[b] = True
            else:
                if e < n:
                    succs[b].append(idx_to_block[e])
                else:
                    add_ext_edge(b, nxt)

            for sb in succs[b]:
                preds[sb].append(b)

        fn_summaries[fn_va] = (
            num_b, pre_gen, pre_kill, full_gen, full_kill, succs,
            static_exit, is_ret, dyn_call_tgt, ext_tail_tgts, tuple(all_tail_callees),
        )
        fwd_summaries[fn_va] = (
            num_b, preds, full_kill, is_ret, has_plain_ext_exit, dyn_call_tgt, ext_tail_tgts,
        )

    # Build SCC condensation DAG (callees first)
    all_nodes = sorted(ir_map.keys())
    sccs = iterative_tarjan_scc(all_nodes, callees_of)

    # Pass 1A: Bottom-up SCC greatest-fixed-point forward must_kill
    must_kill = {va: (0 if fwd_summaries[va][0] == 0 else ALL_FLAGS) for va in ir_map}

    def eval_must_kill(fn_va):
        num_b, preds, full_kill, is_ret, has_plain_ext_exit, dyn_call_tgt, ext_tail_tgts = fwd_summaries[fn_va]
        if num_b == 0:
            return False
        out_k = [ALL_FLAGS] * num_b
        reach = [False] * num_b
        reach[0] = True
        chg = True
        while chg:
            chg = False
            for b in range(num_b):
                if b == 0:
                    in_k = 0
                else:
                    in_k = ALL_FLAGS
                    any_r = False
                    for pb in preds[b]:
                        if reach[pb]:
                            any_r = True
                            in_k &= out_k[pb]
                    if not any_r:
                        continue
                    if not reach[b]:
                        reach[b] = True
                        chg = True
                ctgt = dyn_call_tgt[b]
                bk = full_kill[b] | (must_kill[ctgt] if ctgt is not None else 0)
                nk = in_k | bk
                if nk != out_k[b]:
                    out_k[b] = nk
                    chg = True
        fn_mk = ALL_FLAGS
        for b in range(num_b):
            if not reach[b]:
                continue
            if is_ret[b] or has_plain_ext_exit[b]:
                fn_mk &= out_k[b]
            for et in ext_tail_tgts[b]:
                fn_mk &= (out_k[b] | must_kill[et])
        if fn_mk != must_kill[fn_va]:
            must_kill[fn_va] = fn_mk
            return True
        return False

    for comp in sccs:
        if len(comp) == 1:
            eval_must_kill(comp[0])
        else:
            comp_set = set(comp)
            q = collections.deque(comp)
            inq = set(comp)
            while q:
                u = q.popleft()
                inq.discard(u)
                if eval_must_kill(u):
                    for caller in callers_of[u]:
                        if caller in comp_set and caller not in inq:
                            inq.add(caller)
                            q.append(caller)

    # Pass 1B: Top-down SCC-ordered backward least-fixed-point entry_live_in & ret_live_out
    entry_live_in = {va: 0 for va in ir_map}
    ret_live_out = {
        va: (ALL_FLAGS if (va in addr_taken_set or va in direct_wrappers) else 0)
        for va in ir_map
    }

    # Seed worklist in reverse-topological order (callers before callees)
    rev_nodes = [va for comp in reversed(sccs) for va in comp]
    worklist = collections.deque(rev_nodes)
    in_queue = set(rev_nodes)

    def enqueue(va):
        if va not in in_queue:
            in_queue.add(va)
            worklist.append(va)

    def eval_one(fn_va):
        (
            num_b, pre_gen, pre_kill, full_gen, full_kill, succs,
            static_exit, is_ret, dyn_call_tgt, ext_tail_tgts, tail_callees,
        ) = fn_summaries[fn_va]
        if num_b == 0:
            return False

        rlo = ret_live_out[fn_va]
        li_arr = [0] * num_b
        lo_arr = [0] * num_b
        changed_local = True
        while changed_local:
            changed_local = False
            for b in range(num_b - 1, -1, -1):
                lo = static_exit[b] | (rlo if is_ret[b] else 0)
                for sb in succs[b]:
                    lo |= li_arr[sb]
                for et in ext_tail_tgts[b]:
                    lo |= entry_live_in[et]
                ctgt = dyn_call_tgt[b]
                if ctgt is not None:
                    l_before = (lo & ~must_kill[ctgt]) | entry_live_in[ctgt]
                    li = (l_before & ~pre_kill[b]) | pre_gen[b]
                else:
                    li = (lo & ~full_kill[b]) | full_gen[b]
                if lo != lo_arr[b] or li != li_arr[b]:
                    lo_arr[b] = lo
                    li_arr[b] = li
                    changed_local = True

        mutated = False
        new_eli = li_arr[0]
        if new_eli != entry_live_in[fn_va]:
            entry_live_in[fn_va] = new_eli
            mutated = True
            for caller in callers_of[fn_va]:
                enqueue(caller)

        for b in range(num_b):
            ctgt = dyn_call_tgt[b]
            if ctgt is not None:
                need = lo_arr[b]
                if (ret_live_out[ctgt] | need) != ret_live_out[ctgt]:
                    ret_live_out[ctgt] |= need
                    mutated = True
                    enqueue(ctgt)

        if rlo:
            for tc in tail_callees:
                if (ret_live_out[tc] | rlo) != ret_live_out[tc]:
                    ret_live_out[tc] |= rlo
                    mutated = True
                    enqueue(tc)

        return mutated

    steps = 0
    while worklist:
        va = worklist.popleft()
        in_queue.discard(va)
        eval_one(va)
        steps += 1

    for va in ir_map:
        assert not eval_one(va), f"SCC EFLAGS fixed-point not converged at {va:#x}"

    lifter.interproc_entry_live_in = entry_live_in
    lifter.interproc_must_kill = must_kill

    nontrivial = [c for c in sccs if len(c) > 1]
    stats = {
        "steps": steps,
        "scc_count": len(sccs),
        "nontrivial_sccs": len(nontrivial),
        "max_scc_size": max((len(c) for c in sccs), default=0),
    }
    return entry_live_in, ret_live_out, must_kill, stats


def find_ucomiss_fusions(lifter, insns, labels, live_after):
    """Peephole fuse ucomiss/comiss/ucomisd/comisd + jcc when all EFLAGS are dead after jcc."""
    fusions = {}
    n = len(insns)
    i = 0
    while i + 1 < n:
        ins = insns[i]
        nxt = insns[i + 1]
        m = ins.mnemonic
        if m in ("ucomiss", "comiss", "ucomisd", "comisd") and nxt.address not in labels:
            jm = nxt.mnemonic
            if jm.startswith("j"):
                pred = UCOMI_JCC_PREDS.get(jm[1:])
                if pred is not None and (live_after[i + 1] & ALL_FLAGS) == 0:
                    ops = ins.operands
                    jops = nxt.operands
                    if len(ops) == 2 and jops and jops[0].type == X86_OP_IMM:
                        wide = m.endswith("sd")
                        rd_fn = lifter._sd if wide else lifter._ss
                        fa = rd_fn(ins, ops[0])
                        fb = rd_fn(ins, ops[1])
                        tva = jops[0].imm & 0xFFFFFFFF
                        if tva in labels:
                            br = f"goto L_{tva:08X};"
                        else:
                            br = f"{{ dispatch(c, 0x{tva:08X}u); return; }}"
                        line = f"{{ double _fa = (double)({fa}), _fb = (double)({fb}); if ({pred}) {br} }}"
                        fusions[i] = ([line], i + 1)
                        i += 2
                        continue
        i += 1
    return fusions
