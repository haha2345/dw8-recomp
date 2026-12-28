# 专项细则 08：Phase C 免手动确定性机器人与全内容闭环专题技术附录（源码勘误、视觉缺陷专案、架构细则、物理隔离与红队台账）

> 返回总控索引：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md) ｜ Phase C v1.0 执行清单：[Y700_Phase_C_免手动确定性机器人与全内容闭环详细实施方案与里程碑.md](../Y700_Phase_C_免手动确定性机器人与全内容闭环详细实施方案与里程碑.md) ｜ 玩家总进度看板：[PROGRESS_ROADMAP.md](../PROGRESS_ROADMAP.md)
> 关联既有细则（本文严格去重，不重复抄录资产容量表与通用背景）：[02a_gaps_p0_p1.md](02a_gaps_p0_p1.md) ｜ [04_local_observability_and_save_safety.md](04_local_observability_and_save_safety.md) ｜ [05_sim_matrix_and_auto_bot_pipeline.md](05_sim_matrix_and_auto_bot_pipeline.md) ｜ [07_phase_b_technical_appendix.md](07_phase_b_technical_appendix.md)

---

## 1. 源码级全量实测勘误总表（`ERR-C01`..`ERR-C07`，基线 `HEAD = fdba8747`）

> [!IMPORTANT]
> Phase B 已于分支 `y700-phase-b`（`HEAD = fdba8747a46cb3761b5d59f5374cfa0af43ee293`）完成 `48/48 PASS` 终态签核（`build_id=f1819a62`，重编译产物由 `10,768` 块重装箱为 `79` 个 `dw8_chunk_*.c` + `dw8_lifted_table.c` 共 `80` TU）。凡 [细则 02a](02a_gaps_p0_p1.md) 或 [细则 05](05_sim_matrix_and_auto_bot_pipeline.md) 中旧行号、旧分块锚点或未实证假设与本表冲突处，**一律以本表与 Phase C v1.0 主清单为准**。

| 编号 | 关联项 | 旧文档前提假设 | `HEAD = fdba8747` 源码与产物实证真相 | Phase C v1.0 权威工程裁决 |
| :---: | :---: | :--- | :--- | :--- |
| **`ERR-C01`** | `P0-06b` §8.3 | 假定存在现成 KTGL 文字渲染或 Win32 GDI 文本绘制入口可直接挂钩做 `find_text("自由模式")` 菜单导航 | [user32_gdi32_shim.c:4,895,938](../../runtime/win32/user32_gdi32_shim.c#L895) 证实 `Launch.exe` 仅导入 `GDI32!GetStockObject`（零 `DrawText`/`TextOut`）；[y700_glyphs.c](../../runtime/d3d9_bridge/y700_glyphs.c) 仅为手柄按键图元替换；[ktgl_hook.cpp](../../runtime/ktgl_hook/ktgl_hook.cpp) 零字体/文本钩子（仅 `0x009C1380` 为键位设置行格式化特例） | **严禁假定现成文字钩子**！主路线走 **`dw8_mem_scan` 差分扫描 + `0x00400000` 固定无 ASLR 静态偏移**，闭环导航至战前准备界面后在 `#ifdef DW8_TEST_AUTOMATION` 下直设 `selected_stage_id` / `selected_officer_id` / `selected_weapon_id[2]` 再按“开始战斗”（`D-20`/`RT-C09`）；`LINKDATA` 字库 VA 探针列为 Stretch |
| **`ERR-C02`** | `P0-06b` §8.2 | 引旧分块行号，未定位 `422` 处主 LCG 全局地址，误把 `L_00586B60` 当全局 RNG，且遗漏音视频与遥测非确定性源 | `80` TU 锚点：`_getptd` `L_005B9067` → `dw8_chunk_028.c:34286`；CRT `rand` `L_005B227A` → `dw8_chunk_035.c:12844-12867`；`srand` `L_005B2268` → `dw8_chunk_052.c:36073-36089`；`L_00586B60` → `dw8_chunk_065.c:5822-5830`（**实为 `__thiscall` 读写对象成员 `*(uint32_t*)c->ecx`，无独立全局静态槽**）；`0x41C64E6D` LCG（`422` 处）主状态为 **`0x00AAF1B4`**（次要 `0x00A21654`、`0x00A217D8`）；`rdtsc`=`0`。除 5 项 Win32 时钟（[misc_win32_shim.c:446](../../runtime/win32/misc_win32_shim.c#L446)、[kernel32_shim.c:3325-3372](../../runtime/win32/kernel32_shim.c#L3325-L3372)）外，还存在 [faudio_backend.c](../../runtime/audio/faudio_backend.c) 异步音频回调线程、[dshow_shim.c:253](../../runtime/video/dshow_shim.c#L253) `dshow_now_ns()` 与 [dw8_telemetry.c](../../runtime/sched/dw8_telemetry.c) `250 ms` 动态调档三类非确定性源（`RT-C05`） | `#ifdef DW8_TEST_AUTOMATION` 下虚拟化 5 Win32 时钟 + `dshow_now_ns()`，在 `Present` 按 `800` 样本/帧同步排空 FAudio `OnBufferEnd`/`OnStreamEnd` 回调，冻结 `dw8_telemetry.c` 动态调档，确定性播种 `0x00AAF1B4`/`0x00A21654`/`0x00A217D8` 与每线程 `[ptd+0x14]`（由此确定性初始化 `L_00586B60` 实例槽）并默认串行化 VCOMP |
| **`ERR-C03`** | `P0-06b` §8.3 | 仍要求移除 `dinput8_shim.c:1180` 早退并新增 CLI 基础参数 | Phase A/B 已修 [dinput8_shim.c:1849](../../runtime/input/dinput8_shim.c#L1849)；`dev_Present` 调点位于 [d3d9_shim.c:5380](../../runtime/d3d9_bridge/d3d9_shim.c#L5380)；[main.c:326-389](../../host_pc/main.c#L326-L389) 已有 `--state-script`/`--writable-dir`/`--max-frames`/`--dump-frame`，仅缺 `--deterministic`/`--rng-seed` 与 `dw8_dshow_is_playing()` | 直接复用已修入口；在 `main.c` 补 `--deterministic`/`--rng-seed`、在 `dshow_shim.c` 导出 `dw8_dshow_is_playing()` 并通过弱符号接入闭环导航器 |
| **`ERR-C04`** | `D-06` / DXVK | 假定 `dw8_host_full` 直接对拍 `3040×1904` 即可达 `SSIM>=0.985` | [dxvk_backend.cpp:292-304,1161-1175](../../runtime/d3d9_bridge/dxvk_backend.cpp#L1161-L1175) 证实客体在 `1920×1200` 渲染后用 `StretchRect(..., D3DTEXF_LINEAR)` 双线性拉伸为 `3040×1904` PPM（与 `vk_adreno` 原生 `3040×1904` 光栅图对比物理不可达 `SSIM>=0.985`）；且 [build_host.sh:235-240](../../host_pc/build_host.sh#L235-L240) `dw8_host_full` 漏 `-funsigned-char`、未在公共 `d3d9_shim.c` 调 `dw8_ktgl_begin_frame`，`run_y700_calibrated_sim.sh:94` 硬传 `DW8_SKIP_DXVK_FULL=1`（`RT-C03`） | `M3.5` 修齐 `dw8_host_full` 三处分叉，建立**同分辨率 `1920×1200` 1:1 像素对齐协议**（`DW8_DXVK_KEEP_GUEST_SIZE=1` 对拍 `DW8_VK_OUT_W=1920 DW8_VK_OUT_H=1200 DW8_VK_ENABLE_DRS=0 DW8_VK_GAMMA_LUT=0`）；`3040×1904` 原生路径独立验跑分与 `NEW-C01` 局部块检测 |
| **`ERR-C05`** | `P1-27` | 将 `47 H*`、`_vcomp_fork=0` 与 `S9` VVL 超时并列为未完成项 | ① `47 H*` 已过 `check_dw8_assets.py`；② `S3b` 已在 [vcomp_shim.c:424](../../runtime/vcomp/vcomp_shim.c#L424) 打通（`_vcomp_fork=5694, mt=5694`）；③ `S9_LavapipeVVL_StrictAudit` 仅在 `3040×1904` 跑 `680` 帧菜单（`VS=1, PS=6`），而 [vk_adreno_core.cpp:2848](../../runtime/vk_adreno/vk_adreno_core.cpp#L2848) 已有 `DW8_VK_OUT_W/H`（`RT-C06`） | `M3.9` 锁死 `Xvfb :99` `3040x1904x24` 且不动 `y700-sim-kit`；在仓内 [run_y700_parallel_matrix.py:1290-1350](../../tools/sim/run_y700_parallel_matrix.py#L1290-L1350) 为 `S9` 设 `DW8_VK_OUT_W=960 DW8_VK_OUT_H=600` + 3D 快放脚本并对审计传 `--expect-width 960 --expect-height 600`（`<180 s`, `VUID==0`） |
| **`ERR-C06`** | `P1-17` | 称 `difftest` 仍失败、拟裸加 `mxcsr=0x1F80`，且假定 PGO 热函数可闭包数 `>=2,000` | ① `S0` 已 `200 PASS / 0 FAIL`；全仓 `CPU` 均 `memset(0)`；`cpu_fpu_ext.h:209-247` 未同步 `g_dw8_x87_ext[8]`；② 全仓含 `mxcsr` 指令的函数精确为 **`18` 个**（`14` `stmxcsr` ∪ `4` `ldmxcsr`）；③ `llvm-profdata` 实测 `dw8_y700_sim.profdata` 热 `L_00XXXXXX` 共 **`1,123` 个**（纯 `.text` 可独立闭包 **`~361` 个**）（`RT-C04/07`） | `CPU` 尾增 `mxcsr_xor`（`0` 即 `0x1F80u`），`dw8_abi.h` 补 `_Static_assert`；重 lift 精确豁免 `18` 函数（余 `25,883` 全等）；`difftest` 采用双层口径：**① 可闭包 PGO 热纯 `.text` 函数集（`~350–500` 个）覆盖 `>=95%`；② 补分层非热纯 `.text` 种子使总实测 `>=2,000` 个 `0 FAIL`** |
| **`ERR-C07`** | `P1-18` | 笼统要求“信号先跳 SEH，未处理再转储”，且漏查 `dw8_crash_set_active_cpu` 注册 | ① `dw8_crash_set_active_cpu(&cpu)` 全仓 `0` 调用，致 `g_tls_active_cpu` 恒 `NULL`；② 若对无保护帧崩溃先改 `ucontext` 跳正常栈再 `tgkill`，会伪造崩溃栈并破坏 Android ART `libsigchain`；③ `210` 函数 `760` 处直写 `FS:[0]` 无 host `setjmp` 边界（`RT-C02`） | 4 处线程入口补齐 `dw8_crash_set_active_cpu(&cpu)`；信号处理器**仅当 `g_tls_seh_top != NULL` 且四重谓词成立**才跳 `longjmp` 恢复桩，**无活跃 `dw8_seh_frame_t` 或未受保护硬件崩溃 100% 留 `dw8_fatal_sig_handler` 原样落盘并走 `libsigchain`**；`760` 处 `FS:[0]` 自动 `setjmp` 插桩列为 Stretch |

---

## 2. 新增视觉与工程缺陷台账（`NEW-C01`..`NEW-C04`, `NEW-C06`）

*(注：原初稿 `NEW-C05` 涉及的 `y700_preload.c` 判空与 `y700_parallel_runner.py` 资产预检经 `RT-C01` 核实早已在 [y700_sim_kit_phase_a.patch](../../tools/sim/patches/y700_sim_kit_phase_a.patch) 完成，已彻底剔除以保护 Phase A `-R --dry-run` 门禁。)*

| 编号 | 级别 | 实证锚点 / 复现产物 | 缺陷症状与根因定位方向 | 收口里程碑 |
| :---: | :---: | :--- | :--- | :---: |
| **`NEW-C01`** | **P0/P1（必查）** | Phase B 终态截图 `S3_XLCombat_VCOMP4_xl_combat_peak_3040x1904.png` 与 `S3b_..._omp1_3040x1904.png`（吕布 3D 过场特写） | ① **面部眼部/嘴角局部块状伪影**；② **左肩甲前缘纯黑硬边三角形遮挡**。全局均值审计漏检局部坏块；根因域锁定 BC1–5/ATI2 解码、活动 RT 惰性快照屏障、3D 特写 Depth Bias / 双面模板（`depth_stencil_key[6..22]`）或 SM3 特例指令 | **`M3.5` 入库夹具 + 首杀修复** |
| **`NEW-C02`** | P1 | [run_y700_calibrated_sim.sh:94](../../tools/sim/run_y700_calibrated_sim.sh#L94) & [build_host.sh:235](../../host_pc/build_host.sh#L235) | 硬编码 `DW8_SKIP_DXVK_FULL=1`，且 `dw8_host_full` 缺 `-funsigned-char`、未调 `dw8_ktgl_begin_frame`、默认拉伸 `3040×1904` | `M3.5` |
| **`NEW-C03`** | P1 | `fast/S9_LavapipeVVL_StrictAudit.log` | `3040×1904` 软光栅耗时 `104.5 s` 仅跑 `680` 帧 2D 菜单（`VS=1, PS=6`），未覆盖 Phase B/C 核心 3D Pass/PSO | `M3.9` |
| **`NEW-C04`** | P1 | [tools/android/build_apk.sh](../../tools/android/build_apk.sh) | 缺唯一宏 `DW8_TEST_AUTOMATION` 禁入 `--variant release` 的显式硬锁及 `.so` 测试符号反作弊审计 | `M3.0` / `M3.12` |
| **`NEW-C06`** | P2 | [cpu_fpu_ext.h:216-240](../../runtime/core/cpu_fpu_ext.h#L216-L240) | `_dw8_op_fnsave` 将 `FTW` 硬写 `0u` 且 `_dw8_op_frstor` 未刷新/失效 `g_dw8_x87_shadow_bits[8]`，严格模式下易复活过期影子值 | `M3.1` |

---

## 3. 核心工作包（`WP-C0`..`WP-C10`）架构细则与双盲门禁规格

### 3.1 `WP-C1a`（`M3.1`）：`mxcsr_xor` 零初始化不变式、精确 `18` 函数重 lift 与双层 `difftest`

1. **`CPU::mxcsr_xor` 布局与 `_Static_assert` 锁死**：
   - 在 [cpu.h:113](../../runtime/core/cpu.h#L113) `uint16_t fpu_cw_xor;` 之后追加 `uint32_t mxcsr_xor;`，并在 [dw8_abi.h](../../runtime/core/dw8_abi.h) 发布 `DW8_OFF_MXCSR_XOR` 及 `_Static_assert` 编译期断言：严格锁定 `eax..fs_base` 前缀与 [dw8_crash_handler.c:53-61](../../runtime/debug/dw8_crash_handler.c#L53-L61) `dw8_cpu_view_t` 偏移 `100%` 零漂移，`CPU::xmm` 仍 `16 B` 对齐。
   - `cpu_get_mxcsr(c) = (c->mxcsr_xor ^ 0x1F80u) & 0xFFFFu`；`cpu_set_mxcsr(c, val)` 屏蔽保留位后写 `(clean_val ^ 0x1F80u)`。`memset(&cpu, 0, sizeof(cpu))` 天然得 `0x1F80u`。`op_ldmxcsr` 在 `RC` 或 `FTZ/DAZ` 变化时同步宿主线程 `fesetround` / FPCR。
2. **重 lift 串行优先与精确 `18` 函数等价门禁（`RT-C07`）**：
   - 修改 [lift32_cpu.py:842-845](../../third_party/pcrecomp/tools/lift/lift32_cpu.py#L842-L845) 后**在 `M3.1` 优先运行 `dw8_lift.py` 固化 `generated/chunks/*.c` 与 `build/lifted/libdw8_lifted.a`**，再放行 L2/L3 对拍。
   - `verify_chunk_equivalence.py --allow-mxcsr-funcs` 仅豁免全仓含 `mxcsr` 指令的精确 **`18` 个函数**（`14` 个 `stmxcsr` 函数 ∪ `4` 个 `ldmxcsr` 函数，共 `15`+`5`=`20` 处指令），硬断言其余 **`25,883`** 个函数归一化 SHA-256 与 `llvm-nm` 符号集 `100%` 全等、`79` 块边界 `0` 漂移，并重跑 `run_arm64_qemu_test.sh` 刷新 `m164b`。
3. **`x87` `fnsave`/`frstor` 影子栈一致性**：
   - `_dw8_op_fnsave` 按 `ST(0)..ST(7)` 物理槽计算真实 `16-bit FTW`；`dw8_x87_is_strict()` 下调 `_dw8_wrf80_ext` 写出 `128-bit` 扩展精度并清空 `g_dw8_x87_shadow_bits`；`_dw8_op_frstor` 双模式均经 `dw8_x87_set_ext` 同步 `c->st[phys]` 与 `g_dw8_x87_shadow_bits[phys]`。
4. **双层扩量 `difftest` 诚实数学口径（`RT-C04`）**：
   - `llvm-profdata` 实测 `dw8_y700_sim.profdata` 命中的热 `L_00XXXXXX` 共 **`1,123` 个**，剔除含 Win32 IAT/COM 桩（`>= 0x0E000000`）或运行期虚表间接调用的函数后，纯 `.text` 可独立闭包全集为 **`~361` 个**（处于 `350–500` 区间）。
   - `extract_pgo_difftest_corpus.py` 输出 `pgo_difftest_manifest.json` 双层语料并由 [difftest.py](../../tools/lift/difftest.py)（增 `--funcs-file`/`--allow-mxcsr`/`--allow-rep-string`/`--max-size 4096`）硬验：**① 可闭包 PGO 热纯 `.text` 函数集覆盖率 `>= 95%`（附完整排除原因账本）；② 补充全仓分层非热纯 `.text` 种子（含全部 `18` 个 `mxcsr` 函数、x87/SSE/`rep`/原子及 `<= 4096 B` 大函数），使总实测函数 `>= 2,000` 个且 `0 FAIL`**。

### 3.2 `WP-C1b`（`M3.2`）：护 `libsigchain` 合规 SEH 恢复桩与全线程 `active_cpu`（`RT-C02`）

```mermaid
sequenceDiagram
    participant Guest as "dw8_runtime / Lifted C (-ffixed-x28)"
    participant Sig as "dw8_fatal_sig_handler (NO -ffixed-x28, sigaltstack)"
    participant Stub as "seh_unwinder.c Recovery Stub (normal stack, active dw8_seh_frame_t)"
    participant Chain as "write_dump_common + libsigchain / previous handler"

    Guest->>Sig: 触发硬件异常 (SIGSEGV / SIGBUS / SIGFPE)
    alt g_tls_seh_top == NULL 或 active_cpu==NULL 或 fs_base∉TIB 或 x28!=ubase 或 si_in_guest==0 或 重入==1
        Sig->>Chain: 100% 留在 dw8_fatal_sig_handler 原样落盘 crash_*.txt 并直通 libsigchain / SIG_DFL (0 栈篡改)
    else g_tls_seh_top != NULL 且满足四重准入谓词 + SafeSEH 预检通过
        Sig->>Sig: 写纯整数 TLS 交接槽 (sig/fault_va/orig_pc/orig_sp) + 置 g_tls_seh_tramp_active=1
        Sig->>Stub: 改写 ucontext PC/RIP -> g_seh_recovery_stub_pc 并正常返回退 sigaltstack
        Stub->>Stub: 填 0x2CC 全 CONTEXT (GPR+x87+XMM+MXCSR) 并派发受保护帧 SEH 链
        alt EXECUTE_HANDLER / RtlUnwind
            Stub->>Guest: 执行局部展开 + 清重入位 + longjmp 回活跃 dw8_seh_frame_t (setjmp 边界)
        else CONTINUE_EXECUTION (含修改 ctx.Eip / XMM)
            Stub->>Guest: 写回 GPR/XMM/x87/MXCSR + 清重入位 + 在派发循环/setjmp 边界跳新 ctx.Eip
        end
    end
```

1. **全线程 `dw8_crash_set_active_cpu(&cpu)` 补齐**：
   - 在全部 4 类客体执行线程入口注册活跃 `CPU*`（退出前清 `NULL`）：① [main.c:588](../../host_pc/main.c#L588) 主线程；② [kernel32_shim.c](../../runtime/win32/kernel32_shim.c) `guest_thread_trampoline`（`CreateThread`）；③ [vcomp_shim.c](../../runtime/vcomp/vcomp_shim.c) OpenMP worker；④ [jni_bridge.cpp](../../android/app/src/main/cpp/jni_bridge.cpp) Android 游戏主线程。
2. **严护 `libsigchain` 与原始崩溃现场（绝不“先跳正常栈再转储”）**：
   - 信号处理器前置硬判 **`g_tls_seh_top != NULL`**（当前线程存在由受保护调用边界 `dw8_seh_push_frame` 登记的活跃 `dw8_seh_frame_t`）且满足四重谓词（`active_cpu != NULL`、`fs_base ∈ [0x00010000, 0x00100000)`、`si_in_guest == 1` 或客体 `SIGFPE`、ARM64 `uc_mcontext.regs[28] == ubase`、`tramp_active == 0`）。
   - **凡 `g_tls_seh_top == NULL`（含所有常规未受保护 Lifted C 硬件崩溃、JNI/Vulkan/ART 异常及 Phase A `--inject-crash`）100% 留在 `dw8_fatal_sig_handler` 内原样写转储并链式移交 `libsigchain` / 旧 handler**，零 `ucontext` 改写！
   - 对 `210` 个函数 `760` 处客体 `FS:[0]` 内联帧：软件主动触发的 `RaiseException` 直接在正常栈走 [seh_unwinder.c](../../runtime/win32/seh_unwinder.c) 完整 `0x2CC` `CONTEXT`（`ContextFlags = 0x0001002Fu`，含 `FLOATING_SAVE_AREA` `+0x1C..+0x8B` 与 `FXSAVE` `+0xCC..+0x2CB` MXCSR/`XMM0..7`）及顶层派发循环 `ctx.Eip` 改跳；全量 `760` 处编译期自动 `setjmp` 插桩列为 Stretch（仅在 `~280` 场景实测命中硬件异常捕获需求时按白名单接入 `DIRECT_CALL_WRAPPERS`）。
   - 双架构恢复桩：ARM64 直写 `uc_mcontext.pc = g_seh_recovery_stub_pc`；x86_64 在 `(REG_RSP - 128ULL) & ~15ULL`（避开 Red Zone）压 `8 B` 哑返回地址满足 `RSP % 16 == 8` 后写 `REG_RIP`。

### 3.3 `WP-C2`（`M3.3`）：`DW8_DETERMINISTIC=1` 全源确定性封堵协议（`RT-C05`）

1. **6 处时钟统一虚拟化（5 Win32 时钟 + `dshow_now_ns`）**：
   - `g_det_frame_idx` 仅在主线程 `dev_Present`（[d3d9_shim.c:5380](../../runtime/d3d9_bridge/d3d9_shim.c#L5380)）递增 `1`，基准纳秒 $T_{\text{frame}} = \lfloor \text{frame\_idx} \times \frac{10^9}{60} \rfloor$。
   - 5 项 Win32 时钟与 [dshow_shim.c:253](../../runtime/video/dshow_shim.c#L253) `dshow_now_ns()` 全部接入线程局部有界微步进（`_Thread_local tls_subtick`，同帧重复查询 `+100 ns`、上限 `1.5 ms`），既防同帧轮询死锁又切断后台解码线程对主线程时钟的抢占污染；墙钟锚定 `2026-01-01T12:00:00.000Z` + $T_{\text{frame}}$。
2. **音频异步回调、遥测动态调档与 VCOMP 确定性收口**：
   - **[faudio_backend.c](../../runtime/audio/faudio_backend.c) 同步节拍排空**：`DW8_DETERMINISTIC=1` 下停用 SDL/后台异步音频线程触发客体回调，改在主线程每次 `dev_Present` 固定推进 `800` 样本/帧（`48 kHz / 60 fps`）并同步排空到期的 `OnBufferEnd` / `OnStreamEnd` 队列，根除流式配音/BGM 状态机回调帧号漂移。
   - **[dw8_telemetry.c](../../runtime/sched/dw8_telemetry.c) 调档冻结**：`DW8_DETERMINISTIC=1` 下冻结 `250 ms` 后台宿主帧耗时采样触发的动态帧步进/功耗调档，固定锁定初始测试档位。
   - **RNG 与 VCOMP**：启动及 `RESET_RNG` 时用 `SplitMix32(rng_seed)` 播种 `0x00AAF1B4`、`0x00A21654`、`0x00A217D8` 与每线程逻辑槽 `[ptd+0x14]`（客体 `__thiscall` `L_00586B60` 实例对象由虚拟时钟与主 LCG 确定性构造，无需伪造全局槽）；默认置 `DW8_DET_VCOMP_SERIAL=1` 消除 OpenMP 动态任务抢占乱序。
3. **逐帧 `fnv1a64` 轨迹**：每帧 `Present` 记录 `{frame_idx, rd32(0x00AAF1B4), world_state, last_frame_draws, active_ib_count, vs_ps_seq_hash64}` 至 `det_trace.jsonl`，双跑 `O(N)` 精确定位首分叉帧。

### 3.4 `WP-C4`（`M3.5`）：DXVK `1920×1200` 1:1 像素对齐协议与 `NEW-C01` 首杀矩阵（`RT-C03`, `RT-C11`）

1. **修齐 `dw8_host_full` 三处分叉 + `1920×1200` 1:1 对齐协议**：
   - 修复 [build_host.sh:235-240](../../host_pc/build_host.sh#L235-L240) 为 `FULL_C_FLAGS`/`FULL_CXX_FLAGS` 补齐 `-funsigned-char`（与 `dw8_host_y700` / Android ARM64 严格一致）；将 `dw8_ktgl_begin_frame` 提至公共 `d3d9_shim.c` 帧边界确保 `16:10 Vert+` 状态在双后端一致复位；解除 `run_y700_calibrated_sim.sh:94` 硬跳过。
   - **双轨分辨率分工**：
     - **1:1 渲染正确性对拍轨（`1920×1200`）**：`dw8_host_full` 设 `DW8_DXVK_KEEP_GUEST_SIZE=1`（绕过 [dxvk_backend.cpp:1161-1175](../../runtime/d3d9_bridge/dxvk_backend.cpp#L1161-L1175) `D3DTEXF_LINEAR` 拉伸，直出原生 `1920×1200` PPM），`dw8_host_y700` 设 `DW8_VK_OUT_W=1920 DW8_VK_OUT_H=1200 DW8_VK_ENABLE_DRS=0 DW8_VK_GAMMA_LUT=0`，实现逐像素 1:1 几何与采样对齐，硬控整图 **`SSIM >= 0.985` / `PSNR >= 35.0 dB`**；
     - **Y700 原生分辨率轨（`3040×1904`）**：`dw8_host_y700` 保持默认 `3040×1904` 独立验证 v2 性能功耗模型、`DRS 0→4→0` 超分恢复与无参考/下采样对齐局部块异常检测。
2. **`NEW-C01` 五路二分定位与入库坏帧回归夹具**：
   - 将 Phase B 终态吕布特写坏帧的眼嘴与左肩甲 ROI 裁剪块及特征基准固化入库为 `tests/fixtures/new_c01_lubu_bad_patches.npz`（不依赖易失 `build/` 目录），供 `test_phase_c_gates.py` 永久做故障注入回归。
   - 锁定同种子同帧号按五路开关二分：**Exp-1** `DW8_VK_NATIVE_BC=0`（排查 BC1–5/ATI2 块解码）；**Exp-2** `DW8_VK_RT_SNAPSHOT=0`（排查活动颜色 RT 惰性快照屏障/区域）；**Exp-3** `DW8_VK_TWOSIDED_STENCIL=0`（排查 `depth_stencil_key[6..22]` 双面模板）；**Exp-4** `DW8_VK_DEPTH_BIAS_SCALE=0`（排查特写近裁剪面深度偏移）；**Exp-5** `DW8_KTGL_VERT_PLUS=0`（排查 `Vert+` 屏幕空间遮罩坐标）。若定位至 SM3 翻译缺陷，同步重生成 `.dw8spv v2` 内容并全跑 `spirv-val`。
   - `compare_dxvk_oracle.py` 增 **`16×16` 滑窗最差局部块 `min_patch_ssim` 与纯黑硬边三角连通域检测**，坏块 `< 0.3%` 亦 100% 触发 `VISUAL_ARTIFACT_FAIL` 并输出红框热力图。

### 3.5 `WP-C5`–`WP-C7`（`M3.6`–`M3.8`）：准备态槽位直设导航、全解锁存档与分层帧长压测（`RT-C09`）

- **`dw8_mem_scan` + 准备态槽位直设闭环导航**：
  - 仅扫已提交 `.data`/`.bss`（`[0x00A4A000, 0x00D2D000)`）及已提交堆页（经 `dw8_mem_is_committed` + `dw8_probe_safe_rd*`），固化至 `tests/fixtures/dw8_guest_symbols.json`。
  - **两段式零翻页死锁进战**：① 菜单导航器按 `{ui_screen_id, menu_cursor, dialog_active, dshow_playing}` 驱动主菜单进入自由/故事/将星模式的**战前准备界面**（带 `>= 6` 帧按键冷却，严禁在“退出游戏”槽发确认键）；② 在 `#ifdef DW8_TEST_AUTOMATION` 下直接向准备态内存槽写入目标 `selected_stage_id`、`selected_officer_id`、`selected_weapon_id[0..1]` 与难度，再注入“开始战斗”确认键——**100% 走客体真实关卡/模型/语音/着色器加载链路，同时彻底根除 82 武将/百余关卡多页网格盲翻页引发的 `NAV_FAIL`**！
- **100% 全解锁 `save.dat` 夹具**：静态定位 `Launch.exe` 存档校验和与解锁位图函数，由 `gen_unlocked_save_fixture.py` 生成 82 武将/全关/IF/82 武器/47 HD FMV/21 DLC 全开合法档，仅经 `atomic_file.h` 拷入 `--writable-dir/dw8_save/`。
- **分层战斗帧长与 10 连战 RSS 斜率审计**：
  - Combat Bot 以 `900–1200` 帧（`15–20 s`）跑完 1 轮完整武艺周期（`N1..N6`、`C1..C6+EX1/2`、易武、暴风连击、3 无双、真觉醒、360° 扫镜）：广度巡检场景跑满 `15–20 s` 即 `force_victory()` 进结算；重载基准关与 10 连战浸泡保持单场满负载（10 连战丢前 `2` 场热身，第 `3..10` 场切关后 `VmRSS` 最小二乘斜率 **`<= 0.50 MiB/场`**、峰值 **`<= 3.20 GiB`**）。

### 3.6 `WP-C8`–`WP-C10`（`M3.9`–`M3.11`）：仓内 `S9` VVL `960×600` 快放与 `< 6 h` 过夜时间账本（`RT-C06`, `RT-C09`, `RT-C11`）

- **零侵入 `y700-sim-kit` 的 `S9` VVL `< 180 s` 3D 快放（`RT-C06`）**：
  - 严守 `AGENTS.md` §4 红线 2，锁死 `Xvfb :99` 为 `3040x1904x24`，**绝不触碰 `y700-sim-kit/profiles/dw8_y700_matrix.json` Phase A 补丁区**（保留 `S7↔S9` 映射使 Phase B `48/48` 原样常绿）。
  - 直接复用 [vk_adreno_core.cpp:2848](../../runtime/vk_adreno/vk_adreno_core.cpp#L2848) 既有 `DW8_VK_OUT_W=960`、`DW8_VK_OUT_H=600`（`0.576 MPix`，降 `10×` Lavapipe 软光栅负载，100% 保留全部 Vulkan API/描述符/屏障/着色器路径），并在代码中加硬门卫：**非 `3040×1904` 的 `DW8_VK_OUT_W/H` 仅允许在 `DW8_Y700_SIM=1 && DW8_VK_VALIDATION=1`（VVL 快放）或显式 `DW8_DXVK_ORACLE_1200P=1`（`1920×1200` 对拍）下生效，严禁混入 v2 性能功耗模型采样！**
  - 在仓内 [run_y700_parallel_matrix.py:1290-1350](../../tools/sim/run_y700_parallel_matrix.py#L1290-L1350) 为 `S9_LavapipeVVL_StrictAudit` 注入全解锁存档 + 准备态直进 3D 战场快放脚本（`~1,200` 帧串跑 FMV→UI→3D 过场→千人战场→`DRS 0→2→0`→2P `VkClearRect[]`），并对该项显式调用 [audit_sim_quality.py](../../tools/sim/audit_sim_quality.py) `--expect-width 960 --expect-height 600`，硬控墙钟 **`< 180 s`**、`VUID == 0`、`sim_viol == 0`、`peak_draws >= 1000`、`unique_vs >= 25`、`unique_ps >= 35`。
- **`~280` 场景 6 并发 `< 6 h` 过夜时间账本（`RT-C09`）**：
  - 巡检执行（`~280` 场景 × 平均 `~1,800` 帧含加载与 `15–20 s` 招式周期 ≈ 单场景 `45–55 s`；6 路并发总耗时 **`~3.5–4.3 h`**）+ DXVK `1920×1200` 1:1 分层对拍（覆盖 `quick 24` 全量 + `nightly` 天气/势力/水火/分屏/DLC 代表集共 `~50` 场景，6 路并发 **`~0.8–1.1 h`**）+ Wave 2 抽样热验与报告汇总（**`~0.4 h`**）= **总墙钟 `~4.7–5.8 h < 6.0 h`**，单晚稳妥闭环！
- **`316869E.bin` 与 `21/21` DLC 显式覆盖断言（`RT-C11`）**：
  - `M3.10` 包含专职简中与 DLC 巡检场景，`M3.11` `compute_coverage_ledger.py` 硬验 VFS 实开 `316869E.bin` 简中文本叠加包且 `21/21` DLC 追加关卡、服装与武器在客体准备态列表 100% 可见可进战。

---

## 4. 测试专用模块 100% Android 物理隔离架构与三方源码表对照表（`RT-C08`）

> [!CAUTION]
> **唯一宏与 100% Android 物理隔离铁律（`RT-C08`）**：全仓仅使用唯一开关与编译宏名 **`DW8_TEST_AUTOMATION`**（彻底废止 `DW8_HOST_TEST_AUTOMATION` / `DW8_ENABLE_TEST_AUTOMATION` 等多宏混用）。Phase C 新增的 5 个 `host_pc/dw8_*.c` 模块**严禁写入三方运行时源码表**（`cmake/m1..m4`、`host_pc/modules.d/m1..m4.sh`、`build_apk.sh` `PGO_*_SRCS`），且在 Phase C **100% 物理隔离于所有 Android 构建（同时包含 `--variant release` 与 `--variant debug-repro`）**，从根源杜绝三方表守卫失配与符号泄漏！

| 模块 / 文件路径 | 里程碑 | 归属层级 | 进三方源表 (`cmake`/`m*.sh`/`PGO_*`) | Host 构建 (`dw8_host_y700` / `full`) | Android `--variant release` | Android `--variant debug-repro` |
| :--- | :---: | :--- | :---: | :---: | :---: | :---: |
| `host_pc/dw8_det_runtime.{h,c}` | `M3.3` | Host 测试专有 | **否（禁入）** | 默认链入 (`-DDW8_TEST_AUTOMATION=1`) | **100% 物理隔离不编译** | **100% 物理隔离不编译** |
| `host_pc/dw8_mem_scan.{h,c}` | `M3.6` | Host 测试专有 | **否（禁入）** | 默认链入 (`-DDW8_TEST_AUTOMATION=1`) | **100% 物理隔离不编译** | **100% 物理隔离不编译** |
| `host_pc/dw8_nav_bot.{h,c}` | `M3.6` | Host 测试专有 | **否（禁入）** | 默认链入 (`-DDW8_TEST_AUTOMATION=1`) | **100% 物理隔离不编译** | **100% 物理隔离不编译** |
| `host_pc/dw8_test_bot.{h,c}` | `M3.7` | Host 测试专有 | **否（禁入）** | 默认链入 (`-DDW8_TEST_AUTOMATION=1`) | **100% 物理隔离不编译** | **100% 物理隔离不编译** |
| `host_pc/dw8_combat_bot.{h,c}` | `M3.8` | Host 测试专有 | **否（禁入）** | 默认链入 (`-DDW8_TEST_AUTOMATION=1`) | **100% 物理隔离不编译** | **100% 物理隔离不编译** |
| `runtime/` 既有生产文件修改 | `M3.1–3.9` | 生产运行时 | **已在表内**（对称差 `0`） | 正常编译 | 正常编译（无宏测试桩完全裁除） | 正常编译（无宏测试桩完全裁除） |

*(注：Phase D `Gate-HW0` 真机 L3 压测统一走外部 `tools/android/run_y700_l3_auto.py` 经 `adb` 注入按键/生命周期指令与预置 `unlocked_100pct_save.dat` 夹具，无需将 `host_pc/` 内存作弊代码塞进 APK。)*

---

## 5. Phase C 运行期与构建期熔断开关总表

| 开关 / 环境变量名 | 默认值（生产 / Host 测试） | 作用域与熔断回退语义 | 关联里程碑 |
| :--- | :---: | :--- | :---: |
| `DW8_TEST_AUTOMATION` | Android 硬锁 `0` / Host `1` | **全仓唯一测试构建开关**：Host 设 `0` 可本地验证零测试桩生产等价构建；`build_apk.sh` 检测到非 `0` 直接硬报错退出 | `M3.0` |
| `DW8_SEH_TRAMPOLINE` | `1` | 设 `0` 关闭受保护帧硬件信号跳 `longjmp` 恢复桩，仅保留软件 `RaiseException` 展开 | `M3.2` |
| `DW8_MXCSR_SYNC_HOST` | `1` | 设 `0` 仅持久化客体 `CPU::mxcsr_xor` 内存读回，不同步改写宿主线程舍入/FPCR | `M3.1` |
| `DW8_DETERMINISTIC` | `0`（仅 `#ifdef DW8_TEST_AUTOMATION`） | `1` 激活 6 时钟虚拟化、FAudio `Present` 同步排空、冻结 telemetry 调档、RNG 播种与 `fnv1a64` 轨迹 | `M3.3` |
| `DW8_RNG_SEED` | `0xC0DEC0DE` | `DW8_DETERMINISTIC=1` 下的全局与每线程确定性初始种子（同 `--rng-seed`） | `M3.3` |
| `DW8_DET_VCOMP_SERIAL` | 确定性态 `1` / 常规 `0` | 确定性对拍时串行化 OpenMP 团队执行顺序消除抢占抖动；`S3b` 并发压测显式置 `0` | `M3.3` / `M3.9` |
| `DW8_DXVK_KEEP_GUEST_SIZE` | `0` / 1:1 对拍态 `1` | 既有开关：`1` 令 `dw8_host_full` 直出原生未拉伸 `1920×1200` PPM，配合 `DW8_VK_OUT_W=1920 DW8_VK_OUT_H=1200` 做 1:1 对拍 | `M3.5` |
| `DW8_VK_OUT_W` / `DW8_VK_OUT_H` | `3040` / `1904` | 既有开关：仅允许在 `1920×1200` DXVK 对拍或 `960×600`（限 `DW8_Y700_SIM=1 && DW8_VK_VALIDATION=1`）VVL 快放下改写，禁入性能模型采样 | `M3.5` / `M3.9` |
| `DW8_VK_TWOSIDED_STENCIL` | `1` | 设 `0` 强制关闭双面模板扩展位（退回单面模板），用于 `NEW-C01` 二分定位与熔断 | `M3.5` |
| `DW8_VK_DEPTH_BIAS_SCALE` | `1.0` | 浮点倍率（设 `0` 关深度偏移），用于 `NEW-C01` 特写阴影/贴花黑三角二分排障 | `M3.5` |
| `DW8_BOT_CHEATS` | 空（关闭） | 仅 `#ifdef DW8_TEST_AUTOMATION` 下解析 `invincible,inf_musou,one_hit_ko` 位组合 | `M3.7` / `M3.8` |

---

## 6. 现实工期估算表（诚实拆解 vs 总方案 `~3–4 周` 口径对照）

| 里程碑 | 核心预估（人日） | 关键工作量构成与风险缓冲说明 |
| :--- | :---: | :--- |
| `M3.0` (`WP-C0`) | `1.5–2.0` | 分支冻结、`run_phase_c_all_gates.py`、唯一宏 `DW8_TEST_AUTOMATION` 与零测试符号双盲门禁、Phase A sim-kit `-R` 守卫 |
| `M3.1` (`WP-C1a`) | `4.0–5.5` | `mxcsr_xor` + `_Static_assert`、优先重 lift 精确 `18` 函数等价校验 + `m164b`、`x87` 影子栈、双层 `>=2,000` 函数 `difftest` |
| `M3.2` (`WP-C1b`) | `4.0–5.5` | 4 线程入口 `active_cpu`、护 `libsigchain` `g_tls_seh_top != NULL` 恢复桩、`0x2CC` `CONTEXT`、`ctx.Eip` 派发、`qemu-aarch64` 验证 |
| `M3.3` (`WP-C2`) | `4.5–6.0` | 6 时钟虚拟化、FAudio `800` 样本同步排空、telemetry 冻结、`0x00AAF1B4`/PTD/VCOMP 播种、双跑 `fnv1a64` 分叉器 |
| `M3.4` (`WP-C3`) | `2.5–3.5` | `10,144` `LINKDATA` + `12,137` `DPK`（含 `316869E.bin`）+ `125` ASF FFmpeg + `110` `B*` 循环点 + 权威 ID 抽取 |
| `M3.5` (`WP-C4`) | `5.0–7.0` | `dw8_host_full` 三处分叉修复 + `1920×1200` 1:1 协议、入库坏帧滑窗检测、**`NEW-C01` 吕布过场伪影首杀与 VVL 回归** |
| `M3.6` (`WP-C5`) | `4.0–5.5` | `dw8_mem_scan`、界面光标 + 战前准备态槽位锁定、两段式闭环导航、清零 `S2/S4` 告警 |
| `M3.7` (`WP-C6`) | `3.5–4.5` | `save.dat` 校验和与全解锁位图生成、准备态直写 + `invincible`/`force_victory` 测试钩子 |
| `M3.8` (`WP-C7`) | `3.5–4.5` | 分层帧长 Combat Bot、360° 扫镜、骨骼 NaN/音频真峰值监控、单进程 10 连战 RSS 斜率压测 |
| `M3.9` (`WP-C8`) | `2.0–3.0` | 仓内复用 `DW8_VK_OUT_W/H=960/600` `S9` VVL `<180 s` 3D 快放（零改 sim-kit）、`S3`/`S3b` 双轨 1:1 固化 |
| `M3.10` (`WP-C9`) | `4.5–5.5` | `~280` 场景分层 DSL + `dw8_canonical_ids.json` 强验、`quick(24)`/`nightly(280, <6h)` 6 并发与 `NAV_FAIL`/`FLAKY` 隔离 |
| `M3.11` (`WP-C10`) | `2.5–3.5` | `coverage_ledger.json`（含 `316869E.bin` + `21/21` DLC）差集归因、自包含 `nightly_report.html` 差异画廊 |
| `M3.12`（总签核） | `3.5–4.5` | `~280` 全矩阵 Wave 1→2 预热重生成、DXVK 分层代表集签核、`DW8_REGEN_PGO=1` 双 APK 与 `m164b` 刷新 |
| **Core+Rescoped 合计** | **`45.0–60.5` 人日** | **含 ~12% 联调缓冲约 `50–68` 人日**：单人串行约 **`~8–10.5 周`**；**4 泳道多智能体并行约 `~3.5–4.5 周`** |

---

## 7. 风险登记册（`R-C01`..`R-C10`）与向 `Gate-HW0`（Phase D）交接清单

### 7.1 高风险事项与硬性 `Re-plan` 触发阈值

| ID | 高风险事项 | 影响 | 缓解策略 | 触发 `Re-plan` 硬条件 |
| :-: | :--- | :-: | :--- | :--- |
| **`R-C01`** | 音频/视频解码/遥测线程对主线程产生非确定性干扰致双跑分叉 | 高 | `M3.3` 统一虚拟化 `dshow_now_ns`、FAudio `Present` `800` 样本同步排空、冻结 `dw8_telemetry.c`、默认 `DW8_DET_VCOMP_SERIAL=1` | 双跑在 `>3` 次修复后仍随机分叉 → 将残余异步工作线程在确定性态全切帧尾同步钩子 |
| **`R-C02`** | `NEW-C01` 吕布过场伪影源自 SM3 特殊指令翻译而非单纯渲染状态 | 高 | `M3.5` 五路二分开关先行隔离状态 vs 着色器；用 RenderDoc / SPIR-V 逐指令对照 `1920×1200` DXVK 输出 | 检出通用 SM3 语义缺陷 → 在 `M3.5` 经工具链重生成 `.dw8spv v2` 内容并全跑 `spirv-val` |
| **`R-C03`** | `save.dat` 含多重交叉校验致纯离线合成存档被客体判损坏 | 中 | 静态重编译代码全在 `generated/chunks/*.c` 明文可读，可直接定位校验函数或在测试态调原生保存函数落盘 | 逆向合成超 `2` 人日未果 → 以干净初始档在测试态置位解锁表后调客体原生保存函数产出黄金夹具 |
| **`R-C04`** | 个别子模式准备界面槽位位于动态堆对象而非静态全局变量 | 中 | 锚定 `0x00400000` 全局根管理器静态指针 + 固定偏移链（经 `dw8_probe_safe_rd32` 多级安全解引用） | 某冷门子界面无稳定槽位指针 → 对该少量场景回退闭环 `menu_cursor` 步进导航 |
| **`R-C05`** | SEH 信号恢复桩误拦常规崩溃或破坏 Android ART `libsigchain` | 高 | 严锁 `g_tls_seh_top != NULL` + 四重谓词；无活跃受保护帧 100% 留 `dw8_fatal_sig_handler` 直通 `libsigchain` | Phase A `M1.6.4` 任一子项退化或重入异常 → 立即 `DW8_SEH_TRAMPOLINE=0` 熔断 |
| **`R-C06`** | `~280` 场景 Wave 1 采集的动态 `"D8V2"` PSO 过多拖慢真机首启 `<3.0 s` | 中 | `M3.12` `merge_prewarm_caches.py` 按场景频次分层，剔除仅单次极端组合 | 合并后唯一 PSO 超 `1,200` 条 → 拆分核心首启预热包与后台异步懒预热包 |
| **`R-C07`** | `dw8_host_full` 与 `dw8_host_y700` 因分辨率缩放差异导致 SSIM 失真 | 高 | `M3.5` 强制 `1920×1200` 1:1 无拉伸无 DRS 无 Gamma 对齐协议（`RT-C03`），配合 `16×16` 滑窗区分边缘舍入与坏块 | `1920×1200` 1:1 下仍 `<0.985` → 视为真实渲染差异逐项排查，严禁放宽 `0.985` 底线 |
| **`R-C08`** | 6 路并发跑 `~280` 场景超内存或单晚跑不完 | 中 | 分层巡检帧长（`15–20 s`）+ 分层 DXVK 对拍将 6 并发总耗时压至 `< 6 h`；内置 `MemAvailable` 动态 `6→4` 降档 | 可用内存 `< 18 GiB` 自动降 `4` workers，单晚仍 `< 7.5 h` |
| **`R-C09`** | PGO 热函数（`1,123` 个）中纯 `.text` 可闭包基数约 `361` 个 | 低 | `M3.1` 双层口径：可闭包 PGO 热集硬控 `>=95%`，另补全仓 `mxcsr`/x87/SSE/`rep`/大函数分层种子保总实测 `>=2,000` | 排除账本出现无 IAT/虚表依据的漏测函数 → 门禁直接判 `FAIL` |
| **`R-C10`** | 测试代码混入 Android 构建破坏三方表守卫或污染 Release `.so` | 高 | 唯一宏 `DW8_TEST_AUTOMATION` + `host_pc/dw8_*.c` 100% 物理隔离全部 Android 变体 + `llvm-nm` 五类前缀零符号审计 | 检出哪怕 `1` 个 `dw8_det_*`/`dw8_mem_scan_*`/`dw8_nav_*`/`dw8_cheat_*`/`dw8_combat_*` 符号立即阻断出包 |

### 7.2 Phase C 签核后向 `Gate-HW0` & Phase D 交接清单

1. **防丢档首接规程**：首次连接物理 `TB323FU` 时，若装有历史包，必先经 SAF 导出旧存档并核验 SHA-256，再覆盖/重装永久个人证书（`~/.dw8_y700_personal.jks`）签名的 `M3.12` 终态 `release` APK。
2. **真机硬件标定与 `run_y700_l3_auto.py` 无人值守套件**：复用 `quick 24` 代表场景与 `unlocked_100pct_save.dat`，实测签核放电 **`< 7.0 W`**、电池 **`< 36.0 °C`** / 机身 **`< 40.0 °C`**、呈现 **`P99 < 17.5 ms`**、首启 8 核 PSO 预热 **`< 3.0 s`**、100 次切后台 **`0` 崩溃且热恢复 `< 20 ms`**、存档 `kill -9` 10 槽自愈与 30m 浸泡。

---

## 8. 冷启动红队审阅（`Gemini Neon (High)`）逐条处置台账（`RT-C01`–`RT-C11`）

全新空白上下文 `Gemini Neon (High)` 对 v0.1 初稿执行冷启动红队审阅，检出 **11 条** 100% 源码实证成立的问题（`4 BLOCKER + 4 HIGH + 2 MEDIUM + 1 LOW`），v1.0 定稿已 **100% 全量采纳闭环**：

| ID | 级别 | 红队源码实证问题摘要 | v1.0 定稿处置方案与精确落点 |
| :-: | :-: | :--- | :--- |
| **`RT-C01`** | **BLOCKER** | `y700_preload.c` 判空与 `y700_parallel_runner.py` 资产预检已在 `tools/sim/patches/y700_sim_kit_phase_a.patch` 完成；再打 `y700_sim_kit_phase_c.patch` 会击穿 Phase A `-R --dry-run` 门禁 | 删除 `NEW-C05` 与 `tests/fixtures/y700_sim_kit_phase_c.patch`；Phase C 零改 `y700-sim-kit`，`M3.0` 严护 `y700_sim_kit_phase_a.patch` `-R --dry-run`（清单 §1/`M3.0`、附录 §2/§6） |
| **`RT-C02`** | **BLOCKER** | `dw8_crash_set_active_cpu` 全仓 `0` 调用；无保护崩溃先跳正常栈再 `tgkill` 会伪造崩溃栈并破坏 Android ART `libsigchain`；`210` 函数 `760` 处 `FS:[0]` 缺 host `setjmp` 边界 | 4 处线程入口补齐 `dw8_crash_set_active_cpu(&cpu)`；信号处理器**仅当 `g_tls_seh_top != NULL` 且四重谓词成立**才跳 `longjmp` 恢复桩，无活跃帧/未受保护崩溃 100% 留 `dw8_fatal_sig_handler` 直通 `libsigchain`；补齐 `0x2CC` `CONTEXT` 与 `ctx.Eip` 派发，`760` 处自动插桩标为 Stretch（清单 §1/§2/`M3.2`、附录 §1/§3.2/§7） |
| **`RT-C03`** | **BLOCKER** | `dxvk_backend.cpp:1161-1175` 用 `D3DTEXF_LINEAR` 将 `1920×1200` 拉伸为 `3040×1904`，对比原生 `3040×1904` 物理不可达 `SSIM>=0.985`；且 `dw8_host_full` 漏 `-funsigned-char` 与 `dw8_ktgl_begin_frame` | `M3.5` 建立 **`1920×1200` 1:1 像素对齐协议**（`DW8_DXVK_KEEP_GUEST_SIZE=1` vs `DW8_VK_OUT_W=1920 DW8_VK_OUT_H=1200 DW8_VK_ENABLE_DRS=0 DW8_VK_GAMMA_LUT=0`），`3040×1904` 常规路径独立验跑分与局部坏块；补 `-funsigned-char` 与公共 `dw8_ktgl_begin_frame`（清单 §1/`M3.5`、附录 §1/§3.4/§5/§7） |
| **`RT-C04`** | **BLOCKER** | `dw8_y700_sim.profdata` 热 `L_00XXXXXX` 实测仅 `1,123` 个（纯 `.text` 可闭包 `~361` 个），原写“热可闭包 `>=95%` 且 `>=2,000` 个”存在数学自相矛盾 | 统一双层口径：**① 可闭包 PGO 热纯 `.text` 函数集（`~350–500` 个）覆盖 `>=95%`（附排除账本）；② 补全仓 `18` `mxcsr`+x87/SSE/`rep`/原子/`<=4096B` 分层非热种子使总实测 `>=2,000` 个 `0 FAIL`**（清单 `M3.1`/§5、附录 §1/§3.1/§7） |
| **`RT-C05`** | **HIGH** | `DW8_DETERMINISTIC=1` 漏封堵 `faudio_backend.c` 异步回调、`dshow_shim.c:253` `dshow_now_ns()`、`dw8_telemetry.c` `250ms` 调档；且 `L_00586B60` 实为 `__thiscall` 写 `*(uint32_t*)c->ecx` | `M3.3` 补齐 FAudio `Present` `800` 样本同步排空、`dshow_now_ns()` 接虚拟时钟、冻结 `dw8_telemetry.c` 调档，修正 `L_00586B60` `__thiscall` 描述并将 3 文件纳入 `M3.3` 边界与热文件锁（清单 §3/`M3.3`、附录 §1/§3.3/§7） |
| **`RT-C06`** | **HIGH** | `vk_adreno_core.cpp:2848` 已有 `DW8_VK_OUT_W/H`（无需另造 `DW8_VVL_AUDIT_RES`），且改 `y700-sim-kit` 的 `dw8_y700_matrix.json` 会撞 Phase A 补丁区 | 锁死 `Xvfb :99` `3040x1904x24` 且零改 `y700-sim-kit`；复用 `DW8_VK_OUT_W=960 DW8_VK_OUT_H=600`（硬限 VVL 快放禁入性能采样），在仓内 `run_y700_parallel_matrix.py:1290-1350` 配 `S9` 3D 快放并传 `--expect-width 960 --expect-height 600`（清单 §2/`M3.9`、附录 §1/§3.6/§5） |
| **`RT-C07`** | **HIGH** | `M3.1` 重 lift 产物未入串行锁易与 L2/L3 编译撞车；全仓 `mxcsr` 函数精确为 `18` 个（`14` `stmxcsr` ∪ `4` `ldmxcsr`） | `generated/chunks/*.c` 与 `build/lifted/libdw8_lifted.a` 入 §3 串行锁，`M3.1` 提至 `M3.0` 后优先固化；等价门禁精确锁 `18` 函数豁免（余 `25,883` 全等），`dw8_abi.h` 补 `_Static_assert`（清单 §3/`M3.1`、附录 §3.1） |
| **`RT-C08`** | **HIGH** | `DW8_TEST_AUTOMATION` / `DW8_HOST_TEST_AUTOMATION` / `DW8_ENABLE_TEST_AUTOMATION` 三宏混用，且附录 §4 允许 `debug-repro` 选编 `host_pc/dw8_*.c` 会打破三方源表守卫 | 全仓统一唯一宏 **`DW8_TEST_AUTOMATION`**；`host_pc/dw8_*.c` 在 Phase C **100% 物理隔离于所有 Android 构建（含 `release` 与 `debug-repro`）**；`release` 硬检 5 类测试符号前缀为 `0`（清单 §1/`M3.0`/`M3.7`、附录 §4/§5/§7） |
| **`RT-C09`** | **MEDIUM** | 82 武将/全关多页网格纯按键盲翻极易 `NAV_FAIL`；若 `280` 场景全跑 `60–90s` + 全量 DXVK 对拍将超 `10 h` 无法单晚跑完 | `M3.6`/`M3.7` 导航进准备页后测试态直设 `selected_stage_id`/`officer_id`/`weapon_id[2]` 再点开战；广度巡检跑 `15–20s`（1 轮招式周期）+ 基准/10 连战保长帧，DXVK 1:1 聚焦 `quick 24` + `nightly ~40–60` 代表集，6 并发单晚 **`< 6 h`**（清单 §1/`M3.6..10`/`D-20..21`、附录 §3.5/§3.6/§7） |
| **`RT-C10`** | **MEDIUM** | §3 热文件锁漏列 `vcomp_shim.c`、`dshow_shim.c`、`faudio_backend.c`、`jni_bridge.cpp` 及仿真脚本；§1 “冻结 `.dw8spv v2`”易被误读为禁重生成内容 | §3 补齐全部热文件、重编译产物与仿真入口脚本，明确 `M3.2↔M3.3` 与 `M3.3↔M3.6` 串行序；§1 澄清冻结 `.dw8spv v2` **二进制格式**（允许 `M3.5`/`M3.12` 工具链重生成内容并过 `spirv-val`）（清单 §1/§3） |
| **`RT-C11`** | **LOW** | `M3.10`/`M3.11` 未显式点名 `316869E.bin` 简中加载断言；`M3.5` `NEW-C01` 旧坏帧若只靠 `build/` 易在 clean 后丢失；主清单需留足打勾字节余量 | `M3.4`/`M3.10`/`M3.11` 显式点名 `316869E.bin` 简中加载与 `21/21` DLC 可见性断言；`M3.5` 将 `NEW-C01` 坏帧 ROI 固化入库 `tests/fixtures/new_c01_lubu_bad_patches.npz`；主清单压实至 `< 19,500 B`（清单 `M3.4/3.5/3.10/3.11`、附录 §3.4/§3.6/§8） |
