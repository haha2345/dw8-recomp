# Y700 Gen 5（TB323FU）《真·三国无双 7：猛将传》Phase C 免手动确定性机器人与全内容闭环执行清单（v1.0 红队定版）

> [!IMPORTANT]
> **基线与铁律（v1.0 Final — 已合入红队 `RT-C01..11`）**
> - **状态**：✅ **已完成全绿签核（`M3.0`–`M3.12` `13 / 13 PASS`，三阶段 verdict 全绿，`build_id=71666523`，放行 `Gate-HW0`）**；细则见 **[附录 08](specs/08_phase_c_technical_appendix.md)**。
> - **基线**：`y700-phase-b` **`HEAD = fdba8747a46cb3761b5d59f5374cfa0af43ee293`**；Phase A `32/32`+B **`48/48` PASS**（`build_id=f1819a62`，`80` TU；`S3` `46.75ms`/`gpu=12.95ms`/`8.59W`、`DRS2=6.725W`、`W2 pso_misses=0`，`.dw8spv v2` `1,044` 条 `0x35B791AB`，`"D8V2"` `225` PSO）。
> - **分支与仿真（`D-08`）**：`M3.0` 从含 `fdba8747` 与定稿的最新 `HEAD` 切 `y700-phase-c`（`y700-phase-c-base`）；100% WSL2（`ext4`+`Xvfb :99` `3040x1904x24`+`DW8_Canonical`+`VVL`+`dzn`+`DXVK`+`qemu-aarch64`）闭环；门禁必过**故障注入（100% 拦）+ 正向对照（0 误杀）**。
> - **路由**：[总控索引](Y700_商业上线差距审计与超越级全内容闭环实施方案.md) ｜ [Phase A](Y700_Phase_A_止血与可信观测详细实施方案与里程碑.md) ｜ [Phase B](Y700_Phase_B_核心体验正确性与编译提速详细实施方案与里程碑.md) ｜ [02a](specs/02a_gaps_p0_p1.md) ｜ [05](specs/05_sim_matrix_and_auto_bot_pipeline.md) ｜ [07](specs/07_phase_b_technical_appendix.md) ｜ **[附录 08](specs/08_phase_c_technical_appendix.md)**

## 1. 继承硬约束与 Phase C 红线（10 条）

1. **唯一宏与 Android 物理隔离（`RT-C08`）**：全仓唯一测试宏 **`DW8_TEST_AUTOMATION`**；`host_pc/dw8_*.c` **100% 物理隔离于全部 Android 构建（含 `release` 与 `debug-repro`）**；[build_apk.sh](../tools/android/build_apk.sh) `release` 硬拒 `DW8_TEST_AUTOMATION!=0` 并验 `.so` `0` `dw8_det_*`/`dw8_mem_scan_*`/`dw8_nav_*`/`dw8_cheat_*`/`dw8_combat_*` 符号。
2. **三方源表锁死**：`runtime/` 生产源同步 [CMakeLists.txt](../CMakeLists.txt) ↔ [build_host.sh](../host_pc/build_host.sh)（`modules.d/m1..m4.sh`）↔ `build_apk.sh:331-365` `PGO_*`（及 [run_kotlin_jvm_tests.sh](../tools/android/run_kotlin_jvm_tests.sh) `SRC_FILES`），对称差 `0`。
3. **信号、`x28` 与 `libsigchain`（`RT-C02`）**：`dw8_crash_handler.c` 禁 `-ffixed-x28`/`DW8_PTR()`；**仅 `g_tls_seh_top != NULL` + 四重谓词**才经 `ucontext` 跳 `longjmp` 恢复桩；**无活跃 `dw8_seh_frame_t` 或未受保护崩溃 100% 留 `dw8_fatal_sig_handler` 原样落盘走 `libsigchain`**，过 [check_x28_abi.py](../tools/android/check_x28_abi.py)。
4. **生成物与 `.dw8spv v2` 格式冻结（`RT-C10`）**：禁手改 `generated/chunks/*.c`（改 [lift32_cpu.py](../third_party/pcrecomp/tools/lift/lift32_cpu.py) 必重跑 [dw8_lift.py](../tools/lift/dw8_lift.py)+等价门禁+刷 `m164b`）；冻结 `.dw8spv v2` **格式**（`0x56505338`，允许 `M3.5`/`M3.12` 工具链重生成内容并过 `spirv-val`）与 `64B` `"D8V2"` `PsoKey`。
5. **闭环导航与准备态直设（`ERR-C01`/`RT-C09`）**：零现成文字钩子；`dw8_mem_scan`+`0x00400000` 偏移导航进准备页，测试态直设 `selected_stage_id`/`officer_id`/`weapon_id[2]` 后触发真实进战链，访存经 `dw8_probe_safe_rd*`。
6. **`NAV_FAIL` 隔离**：超时未达态记 `NAV_FAIL`（禁伪装 `PASS` 或混入产品 bug）；单次重跑过标 `FLAKY`。
7. **双后端铁序与 1:1 对拍（`RT-C03`）**：改 shader/PSO 先过 VVL（`VUID==0`）再上 `dzn`；DXVK 对拍锁 `1920×1200` 无拉伸 1:1 协议，`3040×1904` 常规路径独立验跑分与局部坏块。
8. **v2 模型、`:99` 与 sim-kit 零侵入（`RT-C01/06`）**：锁 `Xvfb :99`（`3040x1904x24`）与 v2 模型（缺 `[vk_adreno]` 返 `null`）；零改 `y700-sim-kit`（护 [y700_sim_kit_phase_a.patch](../tools/sim/patches/y700_sim_kit_phase_a.patch) `-R --dry-run`）。
9. **资产与存档保护**：全解锁 `save.dat` 仅经 [atomic_file.h](../runtime/win32/atomic_file.h) 写 `--writable-dir/dw8_save/`，禁碰 `DW8_Canonical`、`DW8` 或个人档。
10. **ISA 与签名**：全库 `SVE=0 MOPS=0 CSSC=0`（[check_arm64_isa.sh](../tools/android/check_arm64_isa.sh)），锁 `~/.dw8_y700_personal.jks` 指纹。

## 2. 范围分层裁决表

| 分层 | 涵盖 GAP / 纠偏与新缺陷 | 裁决依据（附录 08 §1–§3、§8） |
| :--- | :--- | :--- |
| **Core** | `P0-06b`（§8.1–8.8+`nightly_report.html`）、`P1-17/18/27`、`P1-19`（10 连战 RSS）、`P1-21`（`316869E.bin`+21 DLC）、`P2-11`（`110` `B*`）+ **`NEW-C01`**（吕布过场黑三角/眼嘴块） | 100% WSL2 闭环；`NEW-C01` 于 `M3.5` 入库夹具并首杀 |
| **Rescoped** | §8.3 文字钩子 → **`ui_screen_id`+`menu_cursor`+准备态槽位闭环**（`D-20`/`RT-C09`）；`P1-27` `S3b`（[vcomp_shim.c:424](../runtime/vcomp/vcomp_shim.c#L424) 已通）→ **双轨固化 + 仓内 `DW8_VK_OUT_W/H=960/600` `S9` VVL `<180s` 3D 快放**（`RT-C06`） | 去未实证文字钩子前提，零改 sim-kit 攻克 3D VVL |
| **Stretch** | `210` 函数 `760` 处 `FS:[0]` 自动 `setjmp` 插桩（`RT-C02`，触发再白名单接 `DIRECT_CALL_WRAPPERS`）；字库 VA 探针；免准备页直跳 | 受保护帧与 `RaiseException` 已在 `M3.2` 闭环 |
| **Phase D** | §8.9 `tools/android/run_y700_l3_auto.py` 真机 `TB323FU` ADB L3 压测 | 守 `D-08` 红线，于 `Gate-HW0` 执行 |

## 3. 四泳道并发边界与热文件/产物串行锁（`RT-C07`, `RT-C10`）

- **泳道**（`2–4` 无冲突集）：**单写者** `M3.0`/`M3.12`；**L1** `M3.1→M3.2`；**L2** `M3.3→M3.5→M3.9`；**L3** `M3.4`+`M3.6→M3.7→M3.8`；**L4** `M3.10→M3.11`。
- **串行锁**：`runtime/core/{`[cpu.h](../runtime/core/cpu.h)`,`[cpu_fpu_ext.h](../runtime/core/cpu_fpu_ext.h)`,`[dw8_abi.h](../runtime/core/dw8_abi.h)`}`、[dw8_crash_handler.c](../runtime/debug/dw8_crash_handler.c)、`runtime/win32/{`[seh_unwinder.c](../runtime/win32/seh_unwinder.c)`,`[kernel32_shim.c](../runtime/win32/kernel32_shim.c)`,`[misc_win32_shim.c](../runtime/win32/misc_win32_shim.c)`}`、`vcomp_shim.c`、[dw8_telemetry.c](../runtime/sched/dw8_telemetry.c)、[jni_bridge.cpp](../android/app/src/main/cpp/jni_bridge.cpp)、[main.c](../host_pc/main.c)、[d3d9_shim.c](../runtime/d3d9_bridge/d3d9_shim.c)、[dinput8_shim.c](../runtime/input/dinput8_shim.c)、[dshow_shim.c](../runtime/video/dshow_shim.c)、[faudio_backend.c](../runtime/audio/faudio_backend.c)、`vk_adreno/{`[ops.cpp](../runtime/vk_adreno/vk_adreno_ops.cpp)`,`[core.cpp](../runtime/vk_adreno/vk_adreno_core.cpp)`}`、`generated/chunks/*.c`、`build/lifted/libdw8_lifted.a`、`build_host.sh`、`build_apk.sh`、三方表、`tools/sim/{`[run_y700_calibrated_sim.sh](../tools/sim/run_y700_calibrated_sim.sh)`,`[run_y700_parallel_matrix.py](../tools/sim/run_y700_parallel_matrix.py)`,`[audit_sim_quality.py](../tools/sim/audit_sim_quality.py)`}`。
- **纪律**：`M3.1` 先固化 `libdw8_lifted.a` 后跑 L2/L3；`M3.2↔M3.3` 串行写公共入口；`M3.3↔M3.6` 串行写 `dshow_shim.c`。合入序 `M3.0→M3.1→M3.4→M3.2→M3.3→M3.5→M3.6→M3.7→M3.8→M3.9→M3.10→M3.11→M3.12`；单写者即时勾 `[x]`，每父里程碑本地 `git commit`（**禁 `git push`**）。

## 4. Phase C 里程碑清单（13 项父里程碑）

- [x] **`M3.0`：分支冻结、门禁基座与 `DW8_TEST_AUTOMATION` 零污染守卫（`WP-C0` | `D-23`, `RT-C01/08`）** *(✅ `b63dd02`, 13/13)*
  - **边界**：新 `tools/sim/{run_phase_c_all_gates,test_phase_c_gates}.py`；改 `run_y700_calibrated_sim.sh`、`build_apk.sh`、`build_host.sh`、`CMakeLists.txt`（唯一宏 `DW8_TEST_AUTOMATION` 仅 Host 默认 `1`，Android 全变体物理隔离 `host_pc/dw8_*.c`；零改 sim-kit）。
  - **DoD**：切 `y700-phase-c`（`y700-phase-c-base`）；验 Phase A `32/32`+B `48/48`、三方表对称差 `0`、`y700_sim_kit_phase_a.patch` `-R --dry-run` `PASS`；**双盲**：注入 5 类测试符号或 `release` 传 `DW8_TEST_AUTOMATION=1` 100% 拦，干净 `.so` 0 误杀。

- [x] **`M3.1`：`CPU::mxcsr_xor`、`x87` 影子栈与双层扩量 `difftest`（`WP-C1a` | `P1-17`, `RT-C04/07`）** *(✅ `2140/2140`, T1 `96.79%`, `18/18`, `m164b` 3/3)*
  - **边界**：新 `tools/lift/extract_pgo_difftest_corpus.py`、`tests/host_mxcsr_fpu_test.c`；改 `cpu.h:113`、`dw8_abi.h:70`（`_Static_assert` 锁 `dw8_cpu_view_t` 前缀）、`cpu_fpu_ext.h:209-247`、`lift32_cpu.py:842-845`、`tools/lift/verify_chunk_equivalence.py`、[difftest.py:51-60](../tools/lift/difftest.py#L51-L60)；重跑 `dw8_lift.py` 固化 `libdw8_lifted.a` 并刷 `m164b`。
  - **DoD**：`CPU` 尾增 `mxcsr_xor`（`0`=`0x1F80u`）；重 lift 豁免精确 **`18`** 函数（`14` `stmxcsr` ∪ `4` `ldmxcsr`），余 **`25,883`** 全等、`79→79` 零漂移；`fnsave`/`frstor` 同步 `g_dw8_x87_ext[8]` 与 `FTW`；`difftest` 双层：**① `1,123` PGO 热函数的纯 `.text` 闭包集（`~350–500` 个，附排除账本）`>=95%`；② 补 `18` `mxcsr`+x87/SSE/`rep`/原子/`<=4096B` 种子使总实测 `>=2,000` 个 `0 FAIL`**；**双盲**：篡改 `stmxcsr`/`rep` 100% `FAIL`。

- [x] **`M3.2`：护 `libsigchain` 合规 SEH 恢复桩、全线程 `active_cpu` 与 `0x2CC` 展开（`WP-C1b` | `P1-18`, `RT-C02`）** *(✅ x64/ASan/ARM64 `5/5`, `m164b` 3/3)*
  - **边界**：新 `tests/host_seh_trampoline_test.c`；`main.c:588`、`kernel32_shim.c`（`guest_thread_trampoline`）、`vcomp_shim.c`、`jni_bridge.cpp` 补 `dw8_crash_set_active_cpu(&cpu)`；改 `dw8_crash_handler.{h,c}`、`seh_unwinder.c:110-325`、`runtime/core/dispatch.c`。
  - **DoD**：**仅 `g_tls_seh_top != NULL`+四重谓词**经 `ucontext` 跳 `longjmp` 桩，**无活跃帧或未受保护崩溃 100% 留 `dw8_fatal_sig_handler` 原样落盘走 `libsigchain`**；补 `0x2CC` `CONTEXT`（XMM/x87/MXCSR）与 `RaiseException`/受保护 `CONTINUE_EXECUTION` 改 `ctx.Eip` 派发；`check_x28_abi.py`、ASan+`qemu-aarch64` 及 `--inject-crash=segv|abrt|hang|x28_poison` 全绿；**双盲**：无帧崩溃/非 SafeSEH/递归 SEGV 原样落盘（0 栈篡改）。

- [x] **`M3.3`：`DW8_DETERMINISTIC=1` 全源时钟、音视频/遥测收口与分叉器（`WP-C2` | `P0-06b` §8.2, `RT-C05`）** *(✅ `S3` 2700 帧 `0` 分叉, `f500` 双盲, 117/117)*
  - **边界**：新 `host_pc/dw8_det_runtime.{h,c}`、`tests/host_determinism_test.c`；`#ifdef DW8_TEST_AUTOMATION` 改 `main.c:326-389`、`misc_win32_shim.c:446-452`、`kernel32_shim.c:3325-3372`、`vcomp_shim.c`、`d3d9_shim.c:5380`、`faudio_backend.c`、`dshow_shim.c:253`、`dw8_telemetry.c`。
  - **DoD**：5 Win32 时钟+`dshow_now_ns()` 走 `+16.6667ms` 与微步进；`faudio_backend.c` 于 `Present` 按 `800` 样本/帧同步排空 `OnBufferEnd`/`OnStreamEnd`；冻结 `dw8_telemetry.c` `250ms` 调档；播种 `0x00AAF1B4`/`0x00A21654`/`0x00A217D8` 与 `[ptd+0x14]`（驱动 `__thiscall` `L_00586B60` 实例一致）；`S3` 双跑 `fnv1a64` **`0` 分叉**；**双盲**：第 `500` 帧扰动报 `first_divergent_frame==500`。

- [x] **`M3.4`：离线全量语料 100% 扫描与权威 ID 真值表抽取（`WP-C3` | `P0-06b` §8.1, `P2-11`）** *(✅ `fe1ea9c`, `corrupt=0`, 14/14)*
  - **边界**：新 `tools/sim/{scan_dw8_full_corpus,extract_dw8_id_tables,test_corpus_scanner}.py`、`tests/fixtures/dw8_canonical_ids.json`。
  - **DoD**：验 `10,144` `LINKDATA` 非空项与 `12,137` `.dpk`（含 `316869E.bin`）`corrupt==0`；FFmpeg 解 `47 H*+47 M*+31 J*` 首/中/尾帧（PTS 单调、无削顶）；验 `110` `B*.bin` 循环点；产 `Stages/Officers(82)/Weapons(82)/DLC(21)/BGM(110)/FMV(47)` ID 表；**双盲**：坏 zlib/PTS 倒退/越界循环点 100% 拦。

- [x] **`M3.5`：DXVK `1920×1200` 1:1 预言机与 `NEW-C01` 吕布过场伪影首杀（`WP-C4` | `D-06/22`, `NEW-C01`, `RT-C03/11`）** *(✅ 吕布 `SSIM=0.9977`/`50.6dB`, 0 坏块, VVL 0)*
  - **边界**：新 `tools/sim/compare_dxvk_oracle.py`、夹具 `tests/fixtures/new_c01_lubu_bad_patches.npz`；改 `build_host.sh:235-259`（补 `-funsigned-char`）、`run_y700_calibrated_sim.sh:94`、[dxvk_backend.cpp](../runtime/d3d9_bridge/dxvk_backend.cpp)、`d3d9_shim.c`（调 `dw8_ktgl_begin_frame`），修 `vk_adreno_ops.cpp`/`sm3_ir.cpp`（`DW8_VK_TWOSIDED_STENCIL`/`DW8_VK_DEPTH_BIAS_SCALE`）。
  - **DoD**：锁 **`1920×1200` 1:1 协议**（`DW8_DXVK_KEEP_GUEST_SIZE=1` vs `DW8_VK_OUT_W=1920 DW8_VK_OUT_H=1200 DW8_VK_ENABLE_DRS=0 DW8_VK_GAMMA_LUT=0`）；首杀吕布眼嘴块伪影与左肩甲黑三角，VVL `VUID==0`、1:1 **`SSIM>=0.985` / `PSNR>=35.0 dB`**，`3040×1904` 常规路径（含 `DRS 0→4→0`）局部坏块 `0`；**双盲**：坏帧夹具过 `16×16` 滑窗 100% 报 `VISUAL_ARTIFACT_FAIL`。

- [x] **`M3.6`：`dw8_mem_scan`、准备态槽位锚点与闭环菜单导航（`WP-C5` | `P0-06b` §8.3, `D-20`, `RT-C09`）** *(✅ 32 符号, `S2/S4/S6` 0 告警/`NAV_FAIL=0`, 4/4 双盲)*
  - **边界**：新 `host_pc/{dw8_mem_scan,dw8_nav_bot}.{h,c}`、`tests/fixtures/dw8_guest_symbols.json`、`tests/host_nav_bot_test.c`；改 `dshow_shim.c`（`dw8_dshow_is_playing()`）、`dinput8_shim.c:1847`。
  - **DoD**：经 `dw8_probe_safe_rd*` 锁 `ui_screen_id`/`menu_cursor`/`dialog_active`/`game_mode`、准备态 `selected_stage_id`/`selected_officer_id`/`selected_weapon_id[2]` 及局内 `hp`/`musou`/`rage`/`ko_count`；进准备页直设 ID 点开战走真实加载链，清零 `S2`/`S4` `nav_warnings`（`peak_draws>=500`、`S6` 0 退游、`NAV_FAIL==0`）；**双盲**：光标偏移/弹窗自动纠偏或判 `NAV_FAIL`。

- [x] **`M3.7`：100% 全解锁 `save.dat` 夹具与测试钩子（`WP-C6` | `P0-06b` §8.4, `D-19`, `RT-C08/09`）** *(✅ 82 武将/903 关/82 武器/47 FMV/21 DLC, `force_victory`, 11/11 篡改拦)*
  - **边界**：新 `tools/sim/gen_unlocked_save_fixture.py`、`tests/fixtures/unlocked_100pct_save.dat`、`host_pc/dw8_test_bot.{h,c}`、`tests/host_save_fixture_test.c`。
  - **DoD**：产全解锁 `save.dat`（82 武将/全关/IF/82 武器/47 FMV/21 DLC）；`#ifdef DW8_TEST_AUTOMATION` 钩子（准备态直写+`invincible`/`inf_musou_rage`/`one_hit_ko`/`force_victory`）稳进结算；仅写 `--writable-dir/dw8_save/`；**双盲**：坏 1B 校验和被拦，Android 全变体零测试符号。

- [x] **`M3.8`：自主战斗机器人（Combat Bot）与 10 连战 RSS 压测（`WP-C7` | `P0-06b` §8.5, `P1-19`, `RT-C09`）** *(✅ 10 战斜率 `0.251 MiB/场`, 峰 `1.17 GiB`, 0 NaN, `-2.87 dBTP`, VVL 0)*
  - **边界**：新 `host_pc/dw8_combat_bot.{h,c}`、`tools/sim/audit_rss_soak.py`、`tests/host_combat_bot_test.c`。
  - **DoD**：驱动 `N1..N6`、`C1..C6+EX1/2`、易武、暴风连击、3 无双、真觉醒与 360° 扫镜（巡检 `15–20s`/`900–1200` 帧，基准/连战 `60–90s`）后 `force_victory()`；骨骼 `NaN/Inf==0`、音频 `true-peak<=-1.0 dBTP`（`clipped==0`）；单进程 **10 连战**热身后 **RSS 斜率 `<=0.5 MiB/场`**、峰值 **`<=3.20 GiB`**、`MADV_DONTNEED>0`；**双盲**：`+0.65 MiB/场` 100% `FAIL`。

- [x] **`M3.9`：`S9` VVL 仓内 `960×600` 3D 快放（`<180 s`）与 `S3`/`S3b` 双轨固化（`WP-C8` | `P1-27`, `RT-C06`）** *(✅ `S9` 94.3s/Draws 2500/VS 410/PS 638/VUID 0; `S3↔S3b` SSIM 1.000)*
  - **边界**：零改 sim-kit；改 `vk_adreno_core.cpp:2848`（`960×600` 仅限 `DW8_Y700_SIM=1 && DW8_VK_VALIDATION=1` 快放，禁入性能采样）、`run_y700_parallel_matrix.py:1290-1350`、`audit_sim_quality.py`、`run_y700_calibrated_sim.sh`。
  - **DoD**：锁 `Xvfb :99` `3040x1904x24`；`S9_LavapipeVVL_StrictAudit` 设 `DW8_VK_OUT_W=960 DW8_VK_OUT_H=600` 跑 3D 快放（FMV+UI+过场+千人战+DRS+2P Clear）并传 `--expect-width 960 --expect-height 600`（保 `S7↔S9` 与 Phase B `48/48`），**`<180 s`**、`peak_draws>=1000`、`VS>=25`、`PS>=35`、**`VUID==0`、`sim_viol==0`**；`S3`/`S3b` 1:1 `SSIM>=0.985`；**双盲**：注入 VUID 或性能态开 `960×600` 100% 拦。

- [x] **`M3.10`：`~280` 场景分层 DSL、DXVK 分层对拍与 `<6 h` 调度器（`WP-C9` | `P0-06b` §8.6–8.7, `D-21`, `RT-C09/11`）** *(✅ `quick 24/24` 0 跳绘/24 独立帧 `SSIM 0.9954..0.9998`, VVL 0, 活体 `NAV_FAIL`)*
  - **边界**：新 `tools/sim/{bot_dsl_schema,run_y700_bot_matrix}.py`、`tests/bot_scenes/*.json`（`82` 武将+`20` 易武+`~130` 关×天气+`18` 故事/IF/47 FMV+`12` 将星+`18` 挑战/鉴赏/21 DLC/`316869E.bin`/2P/`S3b` = `~280` 场景）。
  - **DoD**：DSL 强验 `dw8_canonical_ids.json`（非法 `exit(2)`）；`quick`（`24` 场景 `<15 min` 全对拍 DXVK）与 `nightly`（`~280` 场景分层帧长+`~40–60` 代表集 DXVK 1:1 对拍，6 并发 **`<6 h`**）；严分 `NAV_FAIL`、7 类产品 `FAIL` 与 `FLAKY`；`quick` 24 全绿；**双盲**：不可达态 100% 归 `NAV_FAIL`。

- [x] **`M3.11`：覆盖率账本 `coverage_ledger.json` 与 `nightly_report.html`（`WP-C10` | `P0-06b` §8.8–8.9, `RT-C11`）** *(✅ `eba2bf8`, 11/11)*
  - **边界**：新 `tools/sim/{compute_coverage_ledger,gen_nightly_report,test_coverage_and_report}.py`。
  - **DoD**：产 `coverage_ledger.json`（离线 `100%`；运行期 `Stages 100%`、`Officers 82/82`、`Weapons 82/82`、`316869E.bin` 简中+`DLC 21/21` 可见、`资产族>=95%`+未绑 shader 归因）；产零外链 `nightly_report.html`（退化表、`SSIM<0.985`/坏块画廊、`FLAKY` 与 `.zip` 直链）；**双盲**：删 1 武将或 1 DLC 100% 拦。

- [x] **`M3.12`：全矩阵 `~280` 场景 W1→W2 零 Miss 收口、双 APK 与总签核（总收口）** *(✅ W1 280/280+50 DXVK `0.9983`, `1037` `spirv-val=0`/`861` PSO, W2 67/67 `0` miss, 双 APK `71666523`/`912ff7e6`, A32/B48/C26 全绿)*
  - **边界**：更新 `build/android_arm64/prewarm/*`、`phase_{a,b,c}_gate_verdict.json`、`coverage_ledger.json`、`nightly_report.html`、`build/symbols/<build-id>/*`、`m164b/*`。
  - **DoD**：6 并发（`<6 h`）跑 `~280` 场景 W1→重生成 `.dw8spv v2`（过 `spirv-val`）+`"D8V2"` `.dw8vk`→W2 热验：**`NAV_FAIL==0`、产品 `FAIL==0`、W2 `pso_misses==0`、`VUID==0`、`sim_viol==0`**，`quick 24`+`nightly ~40–60` 代表集（含 `NEW-C01`/赤壁/樊城/虎牢/2P）1:1 对 DXVK **`SSIM>=0.985` / `PSNR>=35.0 dB`** 且 `3040×1904` 坏块 `0`；`DW8_REGEN_PGO=1` 出双 APK 刷 [run_arm64_qemu_test.sh](../tools/android/run_arm64_qemu_test.sh) `m164b`，过 `check_x28_abi.py`、[check_jni_exports.py](../tools/android/check_jni_exports.py)、`check_arm64_isa.sh`、零测试符号、签名与 [check_docs_links.py](../tools/docs/check_docs_links.py) `0` 断链；三份 verdict 全 `overall_pass: true`，放行 **`Gate-HW0`**。

## 5. 退出 DoD 与 `Gate-HW0`（Phase D）交接

- **退出门槛**：Phase A(`32/32`)+B(`48/48`)+C verdict 全 `overall_pass: true`；双跑 `0` 分叉；`difftest` 热纯 `.text` 闭包 `>=95%` 且总语料 `>=2,000` 个 `0 FAIL`；护 `libsigchain` SEH 全绿；`NEW-C01` 根除且 `1920×1200` 1:1 代表集 `SSIM>=0.985`/`PSNR>=35dB`；`~280` 场景（`<6 h`）`NAV_FAIL==0`、W2 `pso_misses==0`；10 连战 RSS `<=0.5 MiB/场`（`<=3.20 GiB`）；`S9` VVL `<180s` `VUID==0`；`Stages/Officers(82)/Weapons(82)/DLC(21)+316869E.bin` 100%；双 APK 物理隔离测试源且 ABI/ISA/签名全绿。
- **交接 `Gate-HW0`**：首接 `TB323FU` 先走 SAF 导档防丢档规程，再跑 `run_y700_l3_auto.py` 签核 `<7.0 W`、`<36°C/<40°C`、首启 `<3.0 s`、100 次切后台 `<20 ms` 与 30m 浸泡。

## 6. 已批准锁定决策（`D-19`–`D-23`，`2026-12-28` 用户确认）

1. **`D-19` 全解锁测试档**：**脚本自动生成**干净 100% 全解锁档，仅写临时目录，绝不碰个人档。
2. **`D-20` 选关导航**：**内存光标直读 + 准备页槽位直设** —— 进准备页直填关卡/武将/武器再点开战，走真实加载链且免翻页卡死。
3. **`D-21` `~280` 场景跑法**：**日常快检 + 夜间 `<6 h` 分层全扫** —— 日常 `24` 场景全对拍 DXVK（`<15m`）；夜间 6 路扫 `~280` 场景并对 `~40–60` 代表场景 1:1 比对，单晚 `<6 h` 闭环。
4. **`D-22` 吕布过场瑕疵（`NEW-C01`）**：于 **`M3.5` 接通 DXVK 1:1 后立刻首杀**并入库坏帧夹具。
5. **`D-23` 分支策略**：从 `y700-phase-b` 合入本定稿后的最新 `HEAD` 切 `y700-phase-c`（`y700-phase-c-base`）。
