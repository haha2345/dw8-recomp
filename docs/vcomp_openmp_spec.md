# `VCOMP100.DLL` (OpenMP) Complete Reverse-Engineering Specification

Target binary: `Launch.exe` (Dynasty Warriors 8: Xtreme Legends Complete Edition, x86 PE32, ImageBase `0x00400000`, MSVC 2010 / Linker 10.0).  
Reproducible extraction script: [GhidraExportVcompConfig.java](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/GhidraExportVcompConfig.java).

---

## 1. Executive Summary

`Launch.exe` statically imports **9 functions** from `VCOMP100.DLL` (`0x009d32a4`–`0x009d32c4`). Exhaustive cross-reference analysis in Ghidra 12.2 plus a full `.text` raw byte scan (`FF 15`, `FF 25`, `E8`, `E9`, and 32-bit pointer scan) confirms:

- **Total `_vcomp_fork` call sites in the entire binary: 3** (inside 2 caller functions, dispatching 3 microtasks).
- **All 9 imports and all 3 microtasks use the x86 `__cdecl` (caller-clean) calling convention** — verified directly from `ADD ESP, imm` stack-cleanup instructions at every call site (including MSVC batched stack cleanup).
- **Subsystem ownership**: All OpenMP usage in `Launch.exe` belongs exclusively to **`ktgl`'s Collision Broadphase & Narrowphase Dispatcher** (associated with `CCollisionBpPair@ktgl`, `CEffectCollisionHandler@ktgl`, and `ktgl`'s collision manager initialized by `0x0049d610` → `0x0049d700`).
- **Critical runtime invariant**: Microtask `0x009ccf80` (`schedule(dynamic, 1)`) has **no inner loop** between `*begin` and `*end` and overwrites its own stack parameter `[ebp+0x14]` in place. Consequently:
  1. `_vcomp_for_dynamic_next` **must** dispense strictly 1 iteration per call (`chunk == 1`), never coalescing the entire range into one call.
  2. In multi-threaded mode, every worker thread **must** receive a private copy of the `nargs` dwords on its own guest stack.

---

## 2. Complete `VCOMP100.DLL` IAT & Thunk Inventory (9/9)

The two public `omp_*` functions are called directly via `CALL dword ptr [IAT]`. All seven internal `_vcomp_*` functions are invoked via 6-byte `JMP dword ptr [IAT]` import stubs located at `0x009cd570`–`0x009cd594` (0 raw pointer references to these stubs exist anywhere in the binary).

| # | Export Name | IAT VA | Thunk VA | Calling Conv | Total Call Sites | Callers |
| :-: | :--- | :---: | :---: | :---: | :-: | :--- |
| 1 | `omp_set_num_threads` | `0x009d32a4` | *(direct)* | `__cdecl` | 1 | `0x004a0780` (`0x004a07cc`) |
| 2 | `omp_get_num_procs` | `0x009d32a8` | *(direct)* | `__cdecl` | 2 | `0x0049b130` (`0x0049b313`), `0x0049d700` (`0x0049d748`) |
| 3 | `_vcomp_barrier` | `0x009d32ac` | `0x009cd570` | `__cdecl` | 2 | `0x009ccf80` (`0x009ccfe7`), `0x009ccff0` (`0x009cd301`) |
| 4 | `_vcomp_for_dynamic_next` | `0x009d32b0` | `0x009cd576` | `__cdecl` | 2 | `0x009ccf80` (`0x009ccfa2`, `0x009ccfd8`) |
| 5 | `_vcomp_for_dynamic_init` | `0x009d32b4` | `0x009cd57c` | `__cdecl` | 1 | `0x009ccf80` (`0x009ccf95`) |
| 6 | `_vcomp_fork` | `0x009d32b8` | `0x009cd582` | `__cdecl` | 3 | `0x0049bf40` (`0x0049c09a`, `0x0049ce8c`), `0x004a0780` (`0x004a07e8`) |
| 7 | `_vcomp_for_static_end` | `0x009d32bc` | `0x009cd588` | `__cdecl` | 3 | `0x009ccff0` (`0x009cd2fc`), `0x009cd310` (`0x009cd467`, `0x009cd533`) |
| 8 | `_vcomp_for_static_init` | `0x009d32c0` | `0x009cd58e` | `__cdecl` | 3 | `0x009ccff0` (`0x009cd025`), `0x009cd310` (`0x009cd3c2`, `0x009cd4dd`) |
| 9 | `_vcomp_set_num_threads` | `0x009d32c4` | `0x009cd594` | `__cdecl` | 2 | `0x0049bf40` (`0x0049c078`, `0x0049ce52`) |

### Calling Convention Verification (from x86 Stack Cleanup)

| Function | Observed Cleanup | Verification |
| :--- | :--- | :--- |
| `omp_set_num_threads` | `ADD ESP, 0x20` at `0x004a07ed` | Batched with `_vcomp_fork(1, 4, ...)`: 1 dword (`0x04`) + 7 dwords (`0x1c`) = `0x20` bytes -> **`__cdecl`**. |
| `omp_get_num_procs` | 0 args | Returns `int` in `EAX`. |
| `_vcomp_set_num_threads` | `ADD ESP, 0x4` at `0x0049c07d`, `0x0049ce57` | 1 dword (`0x04`) -> **`__cdecl`**. |
| `_vcomp_fork` | `ADD ESP, 0x20` (`nargs=5`), `0x2c` (`nargs=8`), `0x20` (batched `nargs=4` + `omp_set_num_threads`) | `(3 + nargs) * 4` bytes -> **`__cdecl`**. |
| `_vcomp_for_static_init` | `ADD ESP, 0x24` at `0x009cd02a`, `0x009cd3c7`, `0x009cd4e2` | 9 dwords (`0x24`) -> **`__cdecl`**. |
| `_vcomp_for_static_end` | 0 args | No stack args -> **`__cdecl`**. |
| `_vcomp_barrier` | 0 args | No stack args -> **`__cdecl`**. |
| `_vcomp_for_dynamic_init` | `ADD ESP, 0x1c` at `0x009ccfa7` | Batched with first `_vcomp_for_dynamic_next`: 5 dwords (`0x14`) + 2 dwords (`0x08`) = `0x1c` bytes -> **`__cdecl`**. |
| `_vcomp_for_dynamic_next` | `ADD ESP, 0x0c` at `0x009ccfdd` | Batched with 1-arg callback call: 1 dword (`0x04`) + 2 dwords (`0x08`) = `0x0c` bytes -> **`__cdecl`**. |

---

## 3. Complete `_vcomp_fork` Call-Site & Microtask Matrix

### Summary Table

| # | Call Site VA | Caller VA (Size) | `ifval` | `nargs` | Microtask VA (Size) | Loop Partitioning | Barrier | Thread Count Source | Subsystem / Role |
| :-: | :---: | :---: | :-: | :-: | :---: | :--- | :---: | :--- | :--- |
| 1 | `0x0049c09a` | `0x0049bf40` (4189 B) | `1` | `5` | `0x009ccff0` (794 B) | Static (`0..1`, step 1, chunk 1) | Explicit `_vcomp_barrier` | `_vcomp_set_num_threads(*obj)` at `0x0049c078` | `ktgl` Collision Broadphase: parallel AABB bounds computation (2 halves) |
| 2 | `0x0049ce8c` | `0x0049bf40` (4189 B) | `1` | `8` | `0x009cd310` (595 B) | 2x Static (`0..31` & `0..1`, step 1, chunk 1) | Implicit fork join only | `_vcomp_set_num_threads(*obj)` at `0x0049ce52` | `ktgl` Collision Broadphase: 32-cell spatial grid build (`0x0049d140`) + 2-pass bitmask sweep (`0x0049b660`) |
| 3 | `0x004a07e8` | `0x004a0780` (129 B) | `1` | `4` | `0x009ccf80` (112 B) | Dynamic (`0..count-1`, step 1, chunk 1, `flags=0x62`) | Explicit `_vcomp_barrier` | `omp_set_num_threads(queue->num_threads)` at `0x004a07cc` | `ktgl` Collision Narrowphase / Handler Parallel Job Queue (`CCollisionBpPair@ktgl` / `CEffectCollisionHandler@ktgl`) |

### Call-Chain & Subsystem Context

- **Initialization**: `0x0049d610` allocates the collision manager (`vtable 0x00a1d628`, adjacent to `CSkinnedClothObject@ktgl` and `CKTGLEffectShader@ktgl`) and calls `0x0049d700`:
  - `0x0049d700` initializes 2 parallel job-queue descriptors (`obj+0x40` with capacity `0x40`, `obj+0x68` with capacity `0x100`), setting each queue's `num_threads` from `omp_get_num_procs()` (`0x0049d748`).
  - Registers collision handlers via `0x0049e610(0, 1, &0x00a68914)` where `0x00a68914` holds `gp::LazyConcreteFunctionoid` instances targeting `ktgl::CCollisionBpPair` and `ktgl::CEffectCollisionHandler`.
  - Allocates the broadphase object (`0x418` bytes) and runs its constructor `0x0049b130`:
    - Stores `omp_get_num_procs()` into `broadphase->num_threads` (`[esi+0x00]`) at `0x0049b313`.
    - Sets `broadphase->use_omp` (`[esi+0x408]`) to `1` if `*(uint8_t*)(g_ktgl_ctx + 0x34) != 0` (`g_ktgl_ctx` = `DAT_00aaf1d4`).
    - Note: `0x0049bf40` contains a complete single-threaded fallback path when `broadphase->use_omp == 0`!
- **Per-frame invocation**:
  - `0x0049bf40` is called by `0x0049de20` (main collision update step) and `0x0049db10` (secondary collision update, called from `0x0082ef0d`, `0x0082f351`, `0x009b3e30`, `0x009b4500`).
  - `0x004a0780` is called twice inside `0x0049de20` (`0x0049e0f8` and `0x0049e238`), draining the 2 job queues initialized in `0x0049d700`.

### Detailed Microtask Specifications

#### Microtask 1: `0x009ccff0` (Broadphase AABB Reduction)
- **Call site**: `0x0049c09a` in `0x0049bf40`, preceded by `_vcomp_set_num_threads(*(int*)broadphase)` (`0x0049c078`).
- **Prototype**: `void __cdecl microtask_009ccff0(void *active_aabb_pair, void *all_aabb_pair, void *entries, uint32_t count, void *broadphase)` (`nargs = 5`, `RET`).
- **Behavior**:
  - Splits `[0, count)` into 2 sub-ranges: `[0, count/2)` and `[count/2, count)`.
  - Calls `_vcomp_for_static_init(0, 1, 1, 1, &loops, NULL, &idx, &stride, NULL)` at `0x009cd025`.
  - For each assigned half (`idx` in `{0, 1}`), iterates entries, calls `0x0049bed0` to update each object's AABB, and writes per-half min/max AABBs into caller stack buffers `all_aabb_pair[idx]` (`[ebp-0x9c]`) and `active_aabb_pair[idx]` (`[ebp-0xdc]`).
  - Calls `_vcomp_for_static_end()` (`0x009cd2fc`) and `_vcomp_barrier()` (`0x009cd301`).
  - After `_vcomp_fork` returns, `0x0049bf40` merges slot 0 and slot 1 into the final scene AABB.
- **Stack frame**: Uses `[ebp+8]`..`[ebp+0x18]`; overwrites `[ebp+0x14]` (`param_4`) in place during `_vcomp_for_static_init` (`&stride`) and the inner loop!

#### Microtask 2: `0x009cd310` (Broadphase Spatial Grid & Pair Sweep)
- **Call site**: `0x0049ce8c` in `0x0049bf40`, preceded by `_vcomp_set_num_threads(*(int*)broadphase)` (`0x0049ce52`).
- **Prototype**: `void __cdecl microtask_009cd310(int *bounds_8dw, void *stack_a, void *stack_b, void *stack_c, void *arg5, void *arg6, int stride_cnt, void *broadphase)` (`nargs = 8`, `RET`, uses `/GS` security cookie).
- **Behavior**:
  - Copies 8 dwords from `bounds_8dw` (`[ebp-0x3c]` in caller) and initializes 32 thread-local bucket descriptors (`local_228`).
  - **Loop 1**: `_vcomp_for_static_init(0, 31, 1, 1, &loops, NULL, &idx, &stride, NULL)` at `0x009cd3c2`. Calls `0x0049d140` for each assigned bucket `idx` in `0..31`, followed by `_vcomp_for_static_end()` at `0x009cd467` (no explicit barrier; `nowait`).
  - **Loop 2**: `_vcomp_for_static_init(0, 1, 1, 1, &loops, NULL, &idx, &stride, NULL)` at `0x009cd4dd`. Calls `0x0049b660` for `idx` in `{0, 1}` (2 independent bitmask arrays: 8-group at `broadphase+0x1c` and 4-group at `broadphase+0x9c`), followed by `_vcomp_for_static_end()` at `0x009cd533`.
  - Relies on `_vcomp_fork`'s implicit join barrier on return.

#### Microtask 3: `0x009ccf80` (Generic Dynamic Parallel Job Queue)
- **Call site**: `0x004a07e8` in `0x004a0780`.
  - `0x004a0780` acquires a spinlock at `[esi+0x24]` (`InterlockedCompareExchange`), resets `[esi+4] = 0`, calls `omp_set_num_threads([esi+0x14])` (`0x004a07cc`), then calls `_vcomp_fork(1, 4, 0x009ccf80, stride, fn_array, data_base, count)`, updates `[esi+4] = count`, and releases the spinlock.
- **Prototype**: `void __cdecl microtask_009ccf80(int stride, void (**fn_array)(void*), uint8_t *data_base, int count)` (`nargs = 4`, `RET`).
- **Behavior**:
  - If `count <= 0`, returns immediately (does **not** call `_vcomp_for_dynamic_init` or `_vcomp_barrier`).
  - Otherwise calls `_vcomp_for_dynamic_init(0x62, 0, count - 1, 1, 1)` at `0x009ccf95`.
  - Loops: `while (_vcomp_for_dynamic_next(&idx, &end)) { fn_array[idx](data_base + idx * stride); }` (`0x009ccfa2`, `0x009ccfd8`), where `&idx` is `&[ebp+0x14]` (overwriting `count` on the stack!).
  - Calls `_vcomp_barrier()` at `0x009ccfe7` before returning.

---

## 4. Exact Function Signatures & ABI Contract for `runtime/vcomp/vcomp_shim.c`

All shims receive `CPU *c` (from `runtime/core/cpu.h`) via `dispatch()`. On entry to a `__cdecl` import shim:
- `[c->esp + 0x00]` = guest return address (popped by shim via `pop32(c)` or `c->esp += 4` on return, leaving caller-pushed arguments intact for the caller's `ADD ESP, N`).
- `[c->esp + 0x04]` = `arg1`, `[c->esp + 0x08]` = `arg2`, ..., `[c->esp + 4*k]` = `argk`.
- Return values (for `omp_get_num_procs` and `_vcomp_for_dynamic_next`) go in `c->eax`.
- Callee-saved x86 registers (`ebx`, `esi`, `edi`, `ebp`) must be preserved across every import call.

### Required 9 Function Contracts

1. **`void __cdecl omp_set_num_threads(int num_threads)`** (`0x009d32a4`)
   - Sets persistent default thread count for subsequent parallel regions (`num_threads >= 1`; clamp `< 1` to `1`).
2. **`int __cdecl omp_get_num_procs(void)`** (`0x009d32a8`)
   - Returns available worker count in `c->eax`.
   - **Single-thread bring-up mode**: return `1`.
   - **Multi-thread mode**: return host core count (clamped to pool size, e.g., `4`–`8` on Snapdragon 8 Gen 2 / RP6).
3. **`void __cdecl _vcomp_set_num_threads(int num_threads)`** (`0x009d32c4`)
   - One-shot override (`num_threads(N)` clause): applies **only to the very next `_vcomp_fork`** on the calling thread, then resets to unset (falling back to `omp_set_num_threads` default).
4. **`void __cdecl _vcomp_fork(int ifval, int nargs, uint32_t microtask_va, ...)`** (`0x009d32b8`)
   - Reads `ifval = rd32(esp+4)`, `nargs = rd32(esp+8)`, `microtask_va = rd32(esp+12)`, and `args[0..nargs-1]` from `esp+16 .. esp+16+4*(nargs-1)`.
   - Effective team size `T`: if `ifval == 0`, `T = 1`; else `T = next_num_threads_override ? next_num_threads_override : default_num_threads` (and clear one-shot override).
   - **Invariant**: Every thread `tid in [0, T-1]` invokes `dispatch(&worker_cpu, microtask_va)` with its own guest stack frame containing:
     ```text
     [worker_esp + 0x00] = sentinel_ret_va   (e.g. 0x00000000 or return-stop sentinel handled by dispatch)
     [worker_esp + 0x04] = args[0]
     [worker_esp + 0x08] = args[1]
     ...
     [worker_esp + 4*nargs] = args[nargs - 1]
     ```
     (For `tid == 0`, the master thread can push `args[nargs-1 .. 0]` onto `c`'s existing guest stack, call `dispatch(c, microtask_va)`, and restore `c->esp += 4 * nargs` after return!)
   - `_vcomp_fork` **must not return** until all `T` threads have returned from `microtask_va` (implicit parallel-region join barrier).
   - **Nested/serial safety**: Because `0x009ccff0` and `0x009ccf80` overwrite stack arguments in place (`[ebp+0x14]`), each thread **must** have an independent copy of `args[0..nargs-1]`.
5. **`void __cdecl _vcomp_for_static_init(int first, int last, int step, int chunk, uint32_t p_loops, uint32_t p_begin, uint32_t p_start, uint32_t p_stride, uint32_t p_last_chunk)`** (`0x009d32c0`)
   - All 3 call sites in `Launch.exe` pass `step = 1`, `chunk = 1`, `p_begin = 0`, `p_last_chunk = 0`, with `first = 0` and `last in {1, 31}`.
   - General `schedule(static, chunk)` with `step > 0` for thread `tid` of `T` threads:
     - If `first > last`: write `0` to `p_loops` and return.
     - Total iterations `total = (uint32_t)((last - first) / step) + 1`.
     - For `chunk == 1` (cyclic distribution used by all 3 call sites):
       - If `(uint32_t)tid >= total`: `loops = 0`, `start = first`, `stride = T * step`.
       - Else: `loops = (total - 1 - (uint32_t)tid) / (uint32_t)T + 1`, `start = first + tid * step`, `stride = T * step`.
       - `wr32(p_loops, loops);`
       - `if (p_start) wr32(p_start, (uint32_t)start);`
       - `if (p_stride) wr32(p_stride, (uint32_t)stride);`
       - `if (p_begin) wr32(p_begin, (uint32_t)start);`
       - `if (p_last_chunk) wr32(p_last_chunk, (uint32_t)last);`
6. **`void __cdecl _vcomp_for_static_end(void)`** (`0x009d32bc`)
   - No-op (`RET`). (MSVC emits explicit `_vcomp_barrier()` when a barrier is required.)
7. **`void __cdecl _vcomp_for_dynamic_init(uint32_t flags, int first, int last, int step, uint32_t chunk)`** (`0x009d32b4`)
   - Called by every thread in the team with identical parameters (`flags = 0x62`, `first = 0`, `last = count - 1`, `step = 1`, `chunk = 1`).
   - Initialize the team's shared dynamic loop state **once per loop generation** (keyed by a per-team dynamic-loop sequence counter or guarded so only the first arriving thread initializes shared atomic cursor `next_idx = first`, `end_val = last`, `step = step`, `chunk = chunk` — or initialize once inside the team before/upon first call with a generation tag, and reset on `_vcomp_barrier()`).
8. **`int __cdecl _vcomp_for_dynamic_next(uint32_t p_begin, uint32_t p_end)`** (`0x009d32b0`)
   - Atomically claims `chunk` iterations (`chunk == 1` in `Launch.exe`):
     - `int cur = __atomic_fetch_add(&team->dyn_cursor, (int)(chunk * step), __ATOMIC_SEQ_CST);`
     - If `cur > team->dyn_last` (for `step > 0`): return `0` in `c->eax`.
     - Else: `int end = cur + (int)((chunk - 1) * step); if (end > team->dyn_last) end = team->dyn_last;`
     - `wr32(p_begin, (uint32_t)cur); wr32(p_end, (uint32_t)end);`
     - Return `1` in `c->eax`.
9. **`void __cdecl _vcomp_barrier(void)`** (`0x009d32ac`)
   - **Single-thread mode (`T == 1`)**: no-op.
   - **Multi-thread mode (`T > 1`)**: full `T`-thread sense-reversing barrier (or `pthread_barrier_wait`) with acquire-release / `seq_cst` memory ordering.

---

## 5. Implementation Modes

### Mode A: Single-Thread Bring-Up (`DW8_VCOMP_THREADS=1`, Phase 2–3 Default)
- `omp_get_num_procs()` returns `1`.
- `_vcomp_fork` executes `microtask_va` synchronously on the calling `CPU *c` (`tid = 0`, `T = 1`) by pushing `args[nargs-1..0]` + sentinel return address onto `c`'s guest stack, invoking `dispatch(c, microtask_va)`, and popping `4 * nargs`.
- `_vcomp_for_static_init` yields `loops = last - first + 1`, `start = first`, `stride = step`.
- `_vcomp_for_dynamic_init` stores `{cursor = first, last = last, step = step, chunk = chunk}` in thread-local state; `_vcomp_for_dynamic_next` increments `cursor` by `chunk * step` (`1`) per call and returns `1` while `cur <= last`, else `0`.
- `_vcomp_barrier` and `_vcomp_for_static_end` are no-ops.
- **Zero synchronization overhead and 100% deterministic execution** for early lifting/rendering bring-up.

### Mode B: Multi-Thread ARM64 Thread-Pool Mode (Phase 4 Performance Target)
- Maintain a persistent `pthread` worker pool of `P - 1` workers (`P <= 8`, e.g., 4 big/mid cores on Snapdragon 8 Gen 2).
- Each worker owns:
  - Its own `CPU` struct (initialized with `c->fs_base` pointing to a dedicated per-worker guest TIB/SEH block so CRT/SEH stack cookies and `TlsGetValue` work safely!).
  - Its own committed guest stack region (e.g., 512 KiB–1 MiB mapped inside `g_dw8_mem_base` below `0x7FFF0000`, 16-byte aligned).
- On `_vcomp_fork(ifval, nargs, microtask_va, args...)`:
  - Master (`tid = 0`) publishes `{microtask_va, nargs, args[0..7], T, dyn_gen}` into a team struct with `__ATOMIC_RELEASE`, wakes `T - 1` workers via futex/condvar, executes `tid = 0` directly, then waits at the team join barrier (`__ATOMIC_ACQUIRE`).
  - Each worker copies `args[nargs-1..0]` onto its own guest stack, initializes its `CPU` (`esp`, `ebp`, `fs_base`, `fpu_top = 0`, `df = 0`), calls `dispatch(&worker_cpu, microtask_va)`, and hits the join barrier.
- **ARM64 memory ordering note**: `0x009ccf80`'s caller (`0x004a0780`) uses `InterlockedCompareExchange` (`atomic_cmpxchg32` with `__ATOMIC_SEQ_CST`) and `0x009ccf80` dispatches arbitrary narrowphase callbacks sharing scene memory. Ensure team fork publish, `_vcomp_for_dynamic_next`, `_vcomp_barrier`, and fork join all enforce acquire-release (or `seq_cst`) barriers (`dmb ish`).
- **Dynamic loop race note**: Because all `T` threads enter `0x009ccf80` and call `_vcomp_for_dynamic_init` before `_vcomp_for_dynamic_next`, the dynamic loop state must be initialized **before** any thread can call `_vcomp_for_dynamic_next` — either via a barrier inside `_vcomp_for_dynamic_init` (simplest and 100% race-free: thread 0 writes `{cursor, last, step, chunk}`, all `T` threads hit a team barrier, then proceed to `_vcomp_for_dynamic_next`). Since `0x009ccf80` returns early if `count <= 0` for *all* threads identically (all threads read the same immutable `count`), all `T` threads either enter `_vcomp_for_dynamic_init` together or all skip it together — no deadlock is possible.
