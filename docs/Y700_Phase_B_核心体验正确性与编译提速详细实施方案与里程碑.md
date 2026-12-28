# Y700 Gen 5（TB323FU）《真·三国无双 7 with 猛将传》Phase B 核心体验正确性与编译提速执行清单（v1.0 红队定版）

> [!IMPORTANT]
> **基线指纹与铁律（v1.0 Final — 已合入红队 `RT-01..12`）**
> - **状态**：✅ **全量签核通过（`M2.0`–`M2.11` `13/13` ✅，Phase A `32/32` + Phase B `48/48` 双 PASS，放行 Phase C）**；原稿归档 [v0.1](archive/Y700_Phase_B_核心体验正确性与编译提速详细实施方案与里程碑_v0.1_归档.md)；台账见 **[附录 07](specs/07_phase_b_technical_appendix.md)**。
> - **基线**：`y700-phase-a` **`HEAD = 45ddf60`**；Phase A 签核 **`d5328b9`**（[phase_a_gate_verdict.json](../build/host_pc/y700_matrix_out/phase_a_gate_verdict.json) `32/32 PASS`，`S3`：`prod+enc=57.750ms`、`gpu=12.96ms`、`watts=8.60W`、`peak=2340`、`p99=14.96ms`）。
> - **切分支**：`M2.0` 必从含 `45ddf60` 与本定稿的最新 `HEAD` 切 `y700-phase-b`（打 `y700-phase-b-base`），**禁退回 `d5328b9`**。
> - **仿真与双盲（`D-08`）**：100% WSL2（`Xvfb :99` `3040x1904x24`）闭环；新改门禁必过**故障注入（100% 拦）+ 正向对照（0 误杀）**。
> - **路由**：[总控索引](Y700_商业上线差距审计与超越级全内容闭环实施方案.md) ｜ [Phase A](Y700_Phase_A_止血与可信观测详细实施方案与里程碑.md) ｜ [02a](specs/02a_gaps_p0_p1.md) ｜ [02b](specs/02b_gaps_p2.md) ｜ [03](specs/03_recomp_memory_vfs_rendering_av_input.md) ｜ [06](specs/06_beyond_pc_enhancements.md) ｜ **[附录 07](specs/07_phase_b_technical_appendix.md)**

## 1. 继承硬约束与同步红线（10 条）

1. **32B COM 头禁增字段**：`g_subres_parent` 走侧表，`test_d3d9_com_header_no_glyph_collision` 常绿。
2. **DRS `sx/sy` 全覆盖**：`VkClearRect[]`、scissor、viewport、RT 快照区统一乘 DRS 缩放比。
3. **零 FP16 与 `SGSR2` 封存**：禁 `OpTypeFloat 16`；`10`/`11` 号 `SGSR2` 封存至 Phase E。
4. **Gamma 置超分后**：`256×3` LUT 置 `SPATIAL_CR_CAS` 后，恒等旁路。
5. **冻结 `.dw8spv v2` 与 `"D8V2"`**：守 `AGENTS.md` §3 冻结 `shaders_v1.dw8spv` v2（`0x56505338` `"8SPV"`，`16B`+`64B`）与 `64B` `"D8V2"` `PsoKey`（双面模板复用 `depth_stencil_key[6..22]`）；重采收口于 `M2.11`。
6. **ISA 与 `x28` 隔离**：`SVE=0 MOPS=0 CSSC=0`；`-ffixed-x28` 限 `dw8_runtime`，过 [check_x28_abi.py](../tools/android/check_x28_abi.py)。
7. **原子落盘**：配置、`user_learned.dw8vk` 与 `.cache.meta` 走 [atomic_file.h](../runtime/win32/atomic_file.h)。
8. **熔断白名单**：新开关以 `DW8_`/`Y700_` 开头，直通 `dw8_env_overrides.ini` / Intent（附录 07 §5）。
9. **看门狗豁免**：`>2s` 阻塞（预热、回收 `bit 7`、VFS `join`）挂 [dw8_crash_handler.h](../runtime/debug/dw8_crash_handler.h) 豁免位。
10. **三方源码表守卫**：`cmake/m1..m4_sources.cmake ↔ host_pc/modules.d/m1..m4.sh ↔` [build_apk.sh:331-365](../tools/android/build_apk.sh#L331-L365) `PGO_*_SRCS` 一致，纯 `.kt` 同步 [run_kotlin_jvm_tests.sh:39-45](../tools/android/run_kotlin_jvm_tests.sh#L39-L45) `SRC_FILES`（附录 07 §4）。

## 2. 范围分层裁决表

| 分层 | 涵盖 GAP / 新缺陷 | 裁决依据（实证详见附录 07 §1–§2、§8） |
| :--- | :--- | :--- |
| **Core** | `P1-05..12/14/19..21`、`P1-23..26` 核心项、`P2-04/12/13` + `NEW-B01..09/11..17` | 根因确凿、100% 本地仿真量化验收，为 `M2.11` 硬门禁 |
| **Rescoped** | `P1-13`（→`dw8_frame_step_gov`+TLS `dt` 钳制，`D-17` 默认关+`NEW-B10`）；`P1-22`（→`DW8_AUDIO_QUANTUM`+动态表+BS.1770 `4×`，`D-16`） | 引擎为 `0x00AB9A90` `1\|2` 整数步；`SDL_AUDIO_SAMPLES` 被 `480` 屏蔽，`SDL_aaudio.c` `LOGI` 已 `#if 0` |
| **Stretch** | `gen_pso_recipes.py` 笛卡尔配方；`110` 个 `B*.bin` KOVS 循环点校验（`GAP-P2-11`）；`0x00ABBA78` 语义逆向（`GAP-P1-25`）；`1.5ms` 限幅；morphing HUD/轮盘；7 类 `Composition`；FMV 黑边；`0x00AAFA60` 互换；`16:9` 黑边；BOLT `bb-addr-map` | 防无效 PSO 拖慢 `<3.0s` 首启，逆向/交互工时大且非阻断，显式归档不卡 Phase C |
| **Dropped** | NEON Freeverb（`0` 混响且干声直通）；XAPO 静态缓存（损客体堆）；GPU YCbCr（延 Phase E） | 砍除无收益或破坏客体堆契约项 |

## 3. 四泳道并发边界与热文件串行红线

- **四泳道**（并发 `2–4` 无冲突文件集）：**L1** `M2.1→M2.2→M2.3→M2.4`；**L2** `M2.6a→M2.6b→M2.5`（待 `M2.1` 校验器）；**L3** `M2.7`、`M2.8`；**L4** `M2.9`、`M2.10`；**单写者** `M2.0`、`M2.11`。
- **热文件串行收口（禁跨泳道并发写）**：
  - 热源码：[vk_adreno_ops.cpp](../runtime/vk_adreno/vk_adreno_ops.cpp)、[vk_adreno_core.cpp](../runtime/vk_adreno/vk_adreno_core.cpp)、[d3d9_shim.c](../runtime/d3d9_bridge/d3d9_shim.c)、[dinput8_shim.c](../runtime/input/dinput8_shim.c)、[MainActivity.kt](../android/app/src/main/java/com/dw8recomp/MainActivity.kt)、[jni_bridge.cpp](../android/app/src/main/cpp/jni_bridge.cpp)、[faudio_backend.c](../runtime/audio/faudio_backend.c)。
  - 注册表：**`cmake/m1..m4_sources.cmake ↔ host_pc/modules.d/m1..m4.sh ↔` [build_apk.sh:331-365](../tools/android/build_apk.sh#L331-L365)（`PGO_*_SRCS`）** 及 **[run_kotlin_jvm_tests.sh:39-45](../tools/android/run_kotlin_jvm_tests.sh#L39-L45)（`SRC_FILES`）**。
- **提交纪律**：合入序 `M2.0 → M2.1 → M2.2 → M2.6a → M2.6b → M2.3 → M2.7 → M2.8 → M2.9 → M2.10 → M2.5 → M2.4 → M2.11`；单写者实测即时勾 `[x]`，每父里程碑本地 `git commit`（**禁 `git push`**）。

## 4. Phase B 里程碑清单（13 个高价值父里程碑）

- [x] **`M2.0`：门禁基座、三方源码表守卫与 `DW8_Canonical` 默认化（`WP-B0` | `NEW-B13/16/17`）**
  - **改动**：新 `tools/sim/{gate_common,run_phase_b_all_gates,test_phase_b_gates}.py`、`tests/fixtures/phase_b_{perf,build_time}_baseline.json`；改 `run_phase_a_all_gates.py`、[run_acceptance.sh:42](../tests/acceptance/run_acceptance.sh#L42)、`run_y700_{calibrated_sim.sh,parallel_matrix.py}`（零 `LD_PRELOAD` 伪造 `VK_GOOGLE_display_timing`；Phase A sim-kit 补丁 `-R --dry-run` PASS）。
  - **实测 PASS**：`y700-phase-b`/`y700-phase-b-base` 切自 `a269d22`；`--phase-a` `32/32 PASS`；[phase_b_gate_verdict.json](../build/host_pc/y700_matrix_out/phase_b_gate_verdict.json) `7/7 PASS`（`synced=32`、`src_files=4`、`test_phase_b_gates.py` `18/18`+`4/4` 独立故障注入）；`--mode vvl` `S7↔S9` `VUID=0`/`sim_viol=0`；`DW8_Canonical` 实开 `47/47` `H*.bin`；构建基线 `10769` TU（`compile=257.7s`、`link=12.6s`）。

- [x] **`M2.1`：IR 估算装箱、BOLT `cdsort`、`m164b` 刷新与 MOPS 锁死（`WP-B1` | `P1-14`, `D-18`, `NEW-B12/14`）**
  - **改动**：新 `tools/lift/verify_chunk_equivalence.py`；改 `cg_cluster.py`、`dw8_lift.py`、`build_lifted.sh`、`build_android_arm64.sh`、`build_apk.sh`（Gate 7）、`run_arm64_qemu_test.sh`、`run_phase_{a,b}_all_gates.py`、`check_arm64_isa.sh`、`check_y700_arm64_isa.sh`；重产 `generated/chunks/*` 并刷 `m164b`。
  - **实测 PASS**：`80` TU（`79` 块，最大 `2.76 MiB`），`25,901/25,901` SHA-256/`llvm-nm` 全等；编译 `82.06s` vs `270.23s`（**`3.293×`**）；BOLT `functions`/`cdsort` `74.21M<=74.45M`、`m164b` 7/7 齐 `e2a0e1ef`；MOPS `8/8×2` 双盲 PASS、`SVE=0 MOPS=0 CSSC=0`；`--phase-a` `32/32`、`M2.0–2.1` `11/11` PASS。

- [x] **`M2.2`：冻结 `.dw8spv v2` 双键、`m3.sh` mtime 与 FP16 污点完备（`WP-B2a` | `P1-06/08`, `NEW-B04`）**
  - **改动**：改 `tools/shader_lift/{sm3_spv_emit.{h,cpp},sm3_ir.{h,cpp},dw8_shader_lift_cli.cpp}`、[m3.sh:17-20](../host_pc/modules.d/m3.sh#L17-L20)、`vk_adreno_{internal.h,core.cpp,ops.cpp}`、`merge_prewarm_caches.py`、`build_apk.sh`、`run_phase_b_all_gates.py`、`test_phase_b_gates.py`。
  - **实测 PASS**：冻结 v2 `16B+64B`（`0x56505338`，`opt_hash=0x35B791AB`）；5 类污点自测全绿，`950/950` `spirv-val` 100%、`OpTypeFloat 16=0`、`options_hash32==0` 为 `0`、`68/68` cube PS `0` `RelaxedPrecision`；篡改回退 JIT 与 `--mode vvl` 均 `VUID=0`；`--phase-a` `32/32`、`M2.0–2.2` `15/15`、`test_phase_b_gates.py` `26/26` PASS。

- [x] **`M2.3`：`LINKDATA` 大块流式与 `RES/DLC` / `DPK` 全量着色器提取（`WP-B2b` | `P1-06`）**
  - **改动**：新 `tools/shader_lift/test_extractor.py`；改 `extract_dw8_shaders.py`（复用 `tools/pack_dlc.py` `DW8DPK01` TOC）、`run_phase_b_all_gates.py`、`test_phase_b_gates.py`。
  - **实测 PASS**：`LINKDATA0..3` `102` 块 `>16 MiB` 流式 `zlib`+`64 KiB` 窗口 **`skipped=0`**、`corrupt_chunks=0`；4 `.dpk` 全扫 **`12,137`** DLC；提取 **`1,037`** 唯一着色器（`+87` 新增，`1.09×`）；M2.2 `spirv-val` **`1037/1037`**（`OpTypeFloat 16=0`、`cube_ps=68 relaxed=0`）；峰值 RSS **`40.83 MiB`**；`test_extractor` `10/10`、`M2.0..2.3` `24/24`、`--phase-a` `32/32` PASS。

- [x] **`M2.4`：驱动 `.cache` 六维指纹、锁外多线程预编与 `user_learned`（`WP-B3` | `P1-07`）**
  - **改动**：新 `runtime/vk_adreno/vk_pso_prewarm.{h,cpp}`、`tests/host_pso_prewarm_test.cpp`；改 `vk_adreno_{internal.h,core.cpp,ops.cpp}`、`merge_prewarm_caches.py`、`run_phase_b_all_gates.py`、`test_phase_b_gates.py`；同步 `m3` 三方（`synced=38`）。
  - **实测 PASS**：六维 `.cache.meta`（`atomic_file.h`）UUID 翻转自愈 PASS（保留 `"D8V2"` `.dw8vk`）；锁外私有 `VkPipelineCache`+`vkMergePipelineCaches`（挂 `PSO_PREWARM` 豁免，6 线程 **`4.46–5.25× >= 3.0×`**、`VUID=0`）；`"D8V2"` CRC32C 坏尾截断恢复+`8.73M→6.5KB` 原子压缩+W2 `pso_misses=0`；`--mode vvl` `104.15s` `VUID=0`；`M2.0..2.4` `45/45`、`test_phase_b` `56/56` PASS。

- [x] **`M2.5`：`16:10 Vert+` 相机探针与确定性重 lift 挂接（`WP-B4` | `P1-05`, `D-14`）**
  - **改动**：新 `tests/fixtures/phase_b_cam_probe.json`；改 `dw8_lift.py`、`verify_chunk_equivalence.py`、`ktgl_hook.{h,cpp}`、`smoke_test.c`、`run_phase_b_all_gates.py`、`test_phase_b_gates.py`；重跑 `dw8_lift.py`。
  - **实测 PASS**：探针实采 `20,004` 次 `L_00515A60`；`DIRECT_CALL_WRAPPERS` 挂 `dw8_ktgl_cam_persp_wrapper`（零着色器/64B PC 改动，清 `hor_plus`）；重 lift 过 `--allow-wrapper 0x00515A60`（**`25,900/25,901`** 全等、`79→79` 零边界漂移）；`smoke_test` **`1.192e-7 < 1e-5`**；`dzn` `3040×1710` **`SSIM=0.991892`**、`MENU_2D |ΔY|=0.000237/255`；`--mode vvl` `103.78s` `VUID=0`；`M2.0..2.5` `42/42`、`test_phase_b` `53/53` PASS。

- [x] **`M2.6a`：D3D9 格式表、子资源偏移与原生 BC1–5 完备（`WP-B5a` | `P1-09`, `NEW-B05/15`）**
  - **改动**：新 `d3d9_fmt_table.{h,c}`、`tests/host_d3d9_bc_test.cpp`；改 `d3d9_shim.c`、`vk_adreno_{internal.h,core.cpp,ops.cpp}`、`run_phase_b_all_gates.py`、`test_phase_b_gates.py`；同步 `m2` 三方注册表（`synced=33`）。
  - **实测 PASS**：57 格式统一（`G16R16F=4B`/`R16F=2B`/`RG32F=8B`），32B COM 头冻结（`smoke_test` PASS）+`g_subres_parent` 偏移/Volume `level>0`；原生 BC1–5（`ATI2 {G,R,1,1}`）vs 软解 `52.52–61.95 dB`（`DEVICE_LOST` `99.00 dB`）、显存/阴影 **`-81.25%`**；顺修 `VUID-00922`；`--mode vvl` `VUID=0`/`sim_viol=0`，`--phase-a` `32/32`、`M2.0..2.6a` `18/18`、`test_phase_b_gates` `29/29` PASS。

- [x] **`M2.6b`：StateBlock/Gamma/Reset、2P Clear、`"D8V2"` 双面模板与收口（`WP-B5b` | `P1-10/11`, `P2-04`, `NEW-B06/07`）**
  - **改动**：新 `tests/host_d3d9_state_test.cpp`；改 `d3d9_shim.c`、`d3d9_ctab.c`、`vk_adreno_{backend.h,internal.h,core.cpp,ops.cpp}`、`ktgl_hook.{h,cpp}`、`run_phase_b_all_gates.py`、`test_phase_b_gates.py`。
  - **实测 PASS**：StateBlock 21 采样器/16 流 300 轮 `0` 失配，补 `GetViewport`/`GetScissorRect`/`IBUFFER` 与 6 处 `1920×1200` 收口，`dev_Reset` 清 `g_vk_live`+KTGL；2P DRS `VkClearRect[]`、冻结 `64B` `"D8V2"` `depth_stencil_key[6..22]` 双面模板、超分后 `256×3` Gamma（`fp16=0`）、惰性 RT 快照、`D16/D24/D32F` 偏移、`ctab_SetIntArray` ASan 全绿；离线合成 **`58.06 dB`** + `dxvk_ref` **`50.32 dB`**；`--mode vvl` `103.18s` `VUID=0`/`sim_viol=0`；`--phase-a` `32/32`、`M2.0..2.6b` `21/21`、`test_phase_b` `32/32` PASS。

- [x] **`M2.7`：电源治理、FDM 解耦、纯 C 虚拟 `120Hz` 节奏与帧步器（`WP-B6` | `P1-12/13`, `D-13/17`, `NEW-B01/02/03/10`）**
  - **改动**：新 `dw8_{present_pacer,frame_step_gov}.{h,c}`、`{DisplayMode,Power}Policy.kt`、`tests/host_pacer_power_test.c`、`DisplayModePolicyJvmTests.kt`；改 `dw8_telemetry.{h,c}`、`vk_adreno_{backend.h,internal.h,core.cpp,ops.cpp}`、`misc_win32_shim.c`、`jni_bridge.cpp`、`MainActivity.kt`、`run_phase_b_all_gates.py`、`test_phase_b_gates.py`；同步 `m4` 三方（`synced=35`）与 `SRC_FILES=6`。
  - **实测 PASS**：清 `250ms` `pe=1` 覆写与 3 处 FDM 强开（`NORMAL want_fdm=0`）；Eco=`60Hz`/Balanced&Turbo=`120Hz`/`165Hz=0`；`D-13` 电池 `DRS 2` **`6.735 W < 7.0 W`**；纯 C 虚拟 `120Hz` 节奏 `max_err=0ns`（零伪造扩展）；`AThermal dlsym`、`D-17` 默认关+护过场、TLS `dt` 钳制 ASan 7/7 + JVM 3/3 + JNI 34/34 + `--mode vvl` `105.2s` `VUID=0` + `M2.0..2.7` `28/28` PASS。

- [x] **`M2.8`：关切内存回收、COM Slab、VFS 退出与 Steam 21-DLC（`WP-B7` | `P1-19/20/21`, `NEW-B08/09`）**
  - **改动**：新 `dw8_level_watch.{h,c}`、`steam_dlc_table.{h,c}`、`TrimPolicy.kt`、`tests/host_mem_vfs_dlc_test.c`、`TrimPolicyJvmTests.kt`；改 `mem.{h,c}`、`dinput8_shim.c`、`dw8_crash_handler.{h,c}`（`[8]`）、`archive_vfs.{h,c}`、`kernel32_shim.c`、`steam_api_shim.c`、`jni_bridge.cpp`、`MainActivity.kt`、`run_arm64_qemu_test.sh`、`run_phase_b_all_gates.py`、`test_phase_b_gates.py`；同步 `m1` 三方（`synced=37`）与 `SRC_FILES=7`。
  - **实测 PASS**：`dw8_level_watch`+`bit 7` `5s` 豁免+`nativeOnTrimMemory`（3 次切换 `dontneed=12`、斜率 **`0.0098 MiB/次`**）；COM slab+`dinput8` 锁+堆回退；VFS 退出 `fds=0`/`threads=0`+惰性 `32,768` 缓存（命中 **`99.01%`**，BSS `3,044 B`）；`21/21` DLC+零 `pipe()`；ASan+TSan 0 竞态、JVM 4/4、APK 9/9（JNI 35/35，`SVE=0 MOPS=0 CSSC=0`）、`m164b` 齐 `dc64615a`、`M2.0..2.8` `32/32` PASS。

- [x] **`M2.9`：双端 `libFAudio.a` 重编、BS.1770 `4×` 审计与 HD FMV 色域（`WP-B8` | `P1-22/23`, `P2-11/12`, `D-15/16`, `NEW-B13`）**
  - **改动**：新 `tests/host_{fmv_colorspace,dshow_setrate}_test.c`、`tools/sim/eval_delta_e2000.py`；改 `FAudio_platform_sdl2.c`、`build_host.sh`、`build_apk.sh`、`faudio_backend.{h,c}`、`dshow_shim.c`、`audit_sim_quality.py`、`run_phase_b_all_gates.py`、`test_phase_b_gates.py`。
  - **实测 PASS**：双端 `-nt` 重编 `libFAudio.a`（`strings` 均含 `DW8_AUDIO_QUANTUM` 默认 `480`，arm64 `SVE=0 MOPS=0 CSSC=0`）；动态设备表 `dev_id=1024` PASS；48-tap BS.1770 `4×` 削顶注入拦+`libSDL2.so` `0` `"SDL AAudio play"`；`mseek_SetRate` 拒 NaN+重置时钟锚点；`sws_setColorspaceDetails` 彩条 **`ΔE2000=0.32–0.35 < 2.0`**（错矩阵 `3.50–4.15` 拦）+实解 `H00000.bin` `1280×720`；`M2.0..2.9` `35/35`、`test_phase_b` `46/46` PASS。

- [x] **`M2.10`：触控单死区、圆角避让、5 图元表、双马达与同句柄 Resize（`WP-B9` | `P1-24/25/26`, `P2-13`, `NEW-B11`）**
  - **改动**：新 `{TouchLayoutMath,RumbleRouter}.kt`、`tests/host_input_rumble_test.c`、`TouchAndRumbleJvmTests.kt`；改 `sdl_input_backend.{h,c}`、`dinput8_shim.c`、`dispatch.c`、`ui_glyphs.h`、`y700_glyphs.c`、`d3d9_shim.c`、`dw8_sched.{h,c}`、`jni_bridge.cpp`、`MainActivity.kt`、`TouchOverlayView.kt`、`smoke_test.c`、`host_surface_lease_test.cpp`、`build_apk.sh`、`run_phase_b_all_gates.py`、`test_phase_b_gates.py`；同步 `SRC_FILES=9`。
  - **实测 PASS**：触控 `pre_shaped` 单死区 `>0.04` 线性 `<=±1%`+四角 `RoundedCorner` 内缩；5 图元表+`256` 缓存；`dw8_sched` 透传 `pad_idx`/`preset_id`+`CombinedVibration.startParallel`；`trig_z` `last-wins`；同句柄 `nativeSurfaceResized` 原地改尺寸；ASan+TSan `0` 竞态、JVM 5/5、JNI `36/36`、`SVE=0 MOPS=0 CSSC=0`、`m164b` 齐 `489fb1d8`、`M2.0..2.10` `39/39`、`test_phase_b` `50/50` PASS。

- [x] **`M2.11`：权威 Prewarm 重采、`m164b` 终态刷新与双 APK 总签核（总收口）**
  - **改动**：更新 `build/android_arm64/prewarm/*`、`phase_{a,b}_gate_verdict.json`、`build/symbols/f1819a62.../*`、`build/android_arm64/qemu_test/m164b/*`；改 `run_arm64_qemu_test.sh`、`run_phase_b_all_gates.py`、`test_phase_b_gates.py`。
  - **实测 PASS**：`.dw8spv v2`（`1,044` 条 `0x35B791AB`、`OpTypeFloat 16=0`、`cube_ps=68 relaxed=0`）+`"D8V2"` `225` PSO（`corrupt=0`）；6 并发双波矩阵全绿（Fast `6/6`+W1 `7/7`+W2 `7/7`，`VUID=0`/`sim_viol=0`/`premature_exit=false`/W2 `pso_misses=0`/`min_w2_w1=1.000`/WAV `-12.34..-4.31 dBTP`）；`S3` vs `M1.8` `prod+enc=46.75ms(-19.05%)`、`gpu=12.95ms(-0.08%)`、`watts=8.59W(-0.12%)`、电池 `DRS 2=6.725W<7.0W`；`DW8_REGEN_PGO=1` 出 `release`（`38M`, `f1819a62`, BOLT `74.39M<=74.63M`）+`debug-repro`（`105M`）双 APK 与 `m164b` 齐；`x28`/JNI `36/36`/`SVE=0 MOPS=0 CSSC=0`/证书指纹/`check_docs_links` `0` 断链全绿；`--phase-a` **`32/32`** + `--phase-b` **`48/48` (`13/13`)** 双 `overall_pass: true`，放行 Phase C。

## 5. 退出 DoD 汇总与跨阶段交接

- **退出硬门槛**：Phase A (`32/32`) 与 `phase_b_gate_verdict.json` 双 `overall_pass: true`；新门禁 100% 双盲 PASS；编译提速 `>=2.0×`、W2 `pso_misses==0`、全分片 `VUID==0`/`sim_viol==0`、电池 `DRS 2` `<7.0 W`（`~6.73 W`）、WAV `<=-1.0 dBTP`、FMV `ΔE2000<2.0`、`DW8_REGEN_PGO=1` 双 APK（含 `m164b` 刷新）ABI/ISA 全绿。
- **阶段交接**（附录 07 §7.2）：`S2/S4` 文字钩子导航、10 连战 RSS 斜率与在线 DXVK `SSIM>=0.985` 交 **Phase C**；`192 vs 480` 量子、放电燃料计与 `<3.0s` 首启预热交 **`Gate-HW0`（Phase D）**。

## 6. 已批准锁定决策（`D-13`–`D-18`，`2026-12-27` 用户确认）

1. **`D-13` 不插电默认画质**：不插电默认 **`DRS 2`**（3D `2280×1428` + UI 锁 `3040×1904` 锐利，降至 `~6.73 W < 7.0 W`），旁路供电回满分辨率。
2. **`D-14` `16:10` 满屏扩视野（`Vert+`）**：采用**相机源头挂接**（左右不裁、上下多看 `11.35%`，光影 UI 自动对齐，免改着色器）。
3. **`D-15` 高清过场色彩**：默认 **`auto`**（优先读流标记，否则按 PC 原版回退 BT.601；后续补 1 张 PC 开场截图即可锁死）。
4. **`D-16` & `D-17` 保守默认**：**音频 `192` 缓冲**与**掉帧跳步器**均做开关但**默认稳态（`480` 帧 / 关跳步）**，Phase D 真机实测后再评估默认开启。
5. **`D-18` 编译提速打包**：按 IR 指令估算 **`<=3 MB/文件`** 均衡打包（`~70–150` 个），提速 `>=2×`。
6. **补充批准**：允许查公开 SteamDB 补齐缺失的 **9 个 DLC Steam 编号**；**`16:9` 手动黑边开关**归 Stretch 不阻断 Phase B。
