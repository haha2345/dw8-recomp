# Y700 Gen 5（TB323FU）《真·三国无双 7 with 猛将传》Phase B 核心体验正确性与编译提速执行清单（v1.0 红队定版）

> [!IMPORTANT]
> **基线指纹与铁律（v1.0 Final — 已合入红队 `RT-01..12`）**
> - **状态**：执行中（`M2.0` ✅，`1/13`）；原稿归档 [v0.1](archive/Y700_Phase_B_核心体验正确性与编译提速详细实施方案与里程碑_v0.1_归档.md)；勘误/细节/红队台账见 **[附录 07](specs/07_phase_b_technical_appendix.md)**。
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

- [ ] **`M2.1`：IR 估算装箱、BOLT `cdsort`、`m164b` 刷新与 MOPS 锁死（`WP-B1` | `P1-14`, `D-18`, `NEW-B12/14`）**
  - **改动**：新 `tools/lift/verify_chunk_equivalence.py`；改 `cg_cluster.py`、`build_lifted.sh`、`build_android_arm64.sh:4`、`build_apk.sh:686-688`（Gate 7）、`run_phase_a_all_gates.py:482-511`、`check_arm64_isa.sh:57`、`y700-sim-kit/tools/check_y700_arm64_isa.sh`；重产 `generated/chunks/*` 并跑 [run_arm64_qemu_test.sh](../tools/android/run_arm64_qemu_test.sh)。
  - **DoD**：按 **Pass-1 IR 指令估算字节** `<=3 MB/TU` 装箱（`~70–150` TU，单块 `<=3.5 MB`，`25,901/25,901` 哈希与 `llvm-nm` 全等，编译 **`>=2.0×`**）；`DW8_BOLT_MODE=functions` 用 `--reorder-functions=cdsort`（指令 `<=prebolt`），`meta.json` 写 `bolt_mode`（`functions` 验 2 热 `L_00XXXXXX`→`dw8_chunk_*.c:line`，`.cold` 留 `full`/自测），刷 `m164b`；MOPS 锁 `^[[:space:]]*(cpyf?|setg?)[pme][a-z0-9]*([[:space:]]|$)`，双盲测 `setp`/`setpn`/`cpyfpn` 与 `setf8` 0 误杀，`SVE=0 MOPS=0 CSSC=0`。

- [ ] **`M2.2`：冻结 `.dw8spv v2` 双键、`m3.sh` mtime 与 FP16 污点完备（`WP-B2a` | `P1-06/08`, `NEW-B04`）**
  - **改动**：改 `tools/shader_lift/{sm3_spv_emit.{h,cpp},sm3_ir.cpp,dw8_shader_lift_cli.cpp}`、[m3.sh:17-20](../host_pc/modules.d/m3.sh#L17-L20)、`vk_adreno_{internal.h,core.cpp,ops.cpp}`、`merge_prewarm_caches.py`、`build_apk.sh`。
  - **DoD**：`m3.sh:17-20` 补 `sm3_ir.cpp`/`sm3_spv_emit.h` mtime；冻结 `.dw8spv` v2 `16B`（`0x56505338` `"8SPV"`）+`64B` 布局（禁升 v3 或写 `uuid`），复用 `options_hash32` 写非零 `fnv1a32(canonical_opts||DW8_SM3_EMITTER_SCHEMA_VER)` 升 `(hash64,options_hash32)` 双键查表/合并（篡改拒收并 JIT `VUID==0`）；`dw8_vk_default_prewarm_opts()` 统一 CLI/JIT，补 `TAINT_PRECISE` 反向传播、循环不动点、`CALL`/相对寻址保守降级与 `water_2d_samp_mask`（5 类自测、`spirv-val` 100%、`OpTypeFloat 16==0`、`options_hash32==0` 为 `0`、68 cube PS `0` `RelaxedPrecision`）。

- [ ] **`M2.3`：`LINKDATA` 大块流式与 `RES/DLC` / `DPK` 全量着色器提取（`WP-B2b` | `P1-06`）**
  - **改动**：新 `tools/shader_lift/test_extractor.py`；改 `extract_dw8_shaders.py`（复用 `tools/pack_dlc.py` `DW8DPK01` TOC）。
  - **DoD**：`>16 MiB` `LINKDATA` 流式 `zlib`+`64 KiB` 滑动窗口，补松散 `RES/DLC` 与 4 `.dpk` 解压溯源；`test_extractor.py` 双盲 PASS、`LINKDATA0..3 skipped==0`、`12,137` DLC 全扫、提取 `>=950`、`spirv-val` 100%、RSS **`<=2.0 GiB`**。

- [ ] **`M2.4`：驱动 `.cache` 六维指纹、锁外多线程预编与 `user_learned`（`WP-B3` | `P1-07`）**
  - **改动**：新 `runtime/vk_adreno/vk_pso_prewarm.{h,cpp}`；改 `vk_adreno_{internal.h,core.cpp,ops.cpp}`、`merge_prewarm_caches.py`；同步 `m3` 三方注册表（`gen_pso_recipes.py` 归 Stretch）。
  - **DoD**：六维指纹（`vendorID/deviceID/driverVersion/pipelineCacheUUID[16]`）严限 `.cache`/`.cache.meta`（UUID 翻转自愈 PASS）；锁外私有 `VkPipelineCache`+`vkMergePipelineCaches`（挂 `PSO_PREWARM` 豁免，`VUID==0`、6 线程 **`>=3.0×`**）；保 `"D8V2"` CRC32C 坏尾容错 `user_learned.dw8vk`（截断注入 PASS、W2 `pso_misses==0`）。

- [ ] **`M2.5`：`16:10 Vert+` 相机探针与确定性重 lift 挂接（`WP-B4` | `P1-05`, `D-14`）**
  - **改动**：新 `tests/fixtures/phase_b_cam_probe.json`；改 `dw8_lift.py:173`、`verify_chunk_equivalence.py`、`ktgl_hook.{h,cpp}`、`smoke_test.c:1712`；重跑 `dw8_lift.py`。
  - **DoD**：探针固化 `L_00515A60`/`L_00515AF0` 参数；`DIRECT_CALL_WRAPPERS` 挂 `dw8_ktgl_cam_persp_wrapper` 保水平 FOV 重写 `Vert+` `(fovY', aspect')`（零着色器/64B PC 改动，清 `hor_plus`）。重跑 `dw8_lift.py` 过 `verify_chunk_equivalence.py --allow-wrapper 0x00515A60`（除 `decls.h`、`L_005158A0` 调点与 `L_00515A60` EFLAGS 外 `25,899` 函数全等）；`smoke_test` `<1e-5`、`dzn` 中心 `3040×1710` **`SSIM>=0.95`**、`MENU_2D |ΔY|<2/255`、`VUID==0`。

- [ ] **`M2.6a`：D3D9 格式表、子资源偏移与原生 BC1–5 完备（`WP-B5a` | `P1-09`, `NEW-B05/15`）**
  - **改动**：新 `d3d9_fmt_table.{h,c}`；改 `d3d9_shim.c`、`vk_adreno_core.cpp:1330-1340,2876`、`vk_adreno_ops.cpp:3141`；同步 `m2` 三方注册表。
  - **DoD**：统一格式表（`G16R16F=4B`、`R16F=2B`、`RG32F=8B`）；`g_subres_parent` 补 `vol_GetContainer`、`LockRect`/`LockBox` 偏移与 Volume `level>0` 上传（COM 头无碰撞）；`core.cpp:1330-1340` 经 `vkGetPhysicalDeviceFeatures2` 条件开 `textureCompressionBC=VK_TRUE`，原生 BC 禁 CPU `2×2` box mip 并按 `4×4` 块算上传与 `DEVICE_LOST` shadow（含 `ATI2` `r=G,g=R` swizzle；Lavapipe vs 软解 **`PSNR>=40 dB`**、BC 内存 **`-50%+`**、`VUID==0`）。

- [ ] **`M2.6b`：StateBlock/Gamma/Reset、2P Clear、`"D8V2"` 双面模板与收口（`WP-B5b` | `P1-10/11`, `P2-04`, `NEW-B06/07`）**
  - **改动**：新 `tests/host_d3d9_state_test.cpp`；改 `d3d9_shim.c`、`d3d9_ctab.c:920`、`vk_adreno_{internal.h,core.cpp,ops.cpp}`（含 `ENC_OP_CLEAR`/`ENC_OP_DRAW` dispatch）、`ktgl_hook.cpp`。
  - **DoD**：StateBlock 扩至 21 采样器/16 流/全状态（300 轮 `0` 失配），补 `GetViewport`/`GetScissorRect`/`IBUFFER vtbl`（`P2-04`）与 6 处 `1920×1200` 回退收口（`P1-10`），`dev_Reset` 清 `g_vk_live`+KTGL 常量，超分后挂 `256×3` Gamma LUT；`dw8_vk_clear` 交集+DRS `sx/sy` `VkClearRect[]`（修 2P 分屏）、动态 `BLEND_CONSTANTS`/因子 `12,13`/模板掩码；双面模板 `17 bit` 复用 `PsoKey::depth_stencil_key[6..22]` 保 `64B` `"D8V2"` 兼容；惰性 RT 快照、`D32F/D16` 偏移及 `ctab_SetIntArray` 零填充+16 钳制（ASan PASS、2P `VUID==0`、`host_d3d9_state_test` 离线合成 Lavapipe vs CPU + 静态 `dxvk_ref_3040x1904.ppm` **`PSNR>=35 dB`**）。

- [ ] **`M2.7`：电源治理、FDM 解耦、纯 C 虚拟 `120Hz` 节奏与帧步器（`WP-B6` | `P1-12/13`, `D-13/17`, `NEW-B01/02/03/10`）**
  - **改动**：新 `dw8_{present_pacer,frame_step_gov}.{h,c}`、`{DisplayMode,Power}Policy.kt`、`tests/host_pacer_power_test.c`、`DisplayModePolicyJvmTests.kt`；改 `dw8_telemetry.c`、`vk_adreno_core.cpp:585,2722-2729,3034`、`vk_adreno_ops.cpp`、`misc_win32_shim.c`、`jni_bridge.cpp`、`MainActivity.kt`；同步 `m4` 三方注册表与 `SRC_FILES`。
  - **DoD**：破除 `250ms` `pe=1` 死覆盖，解耦 `pe`/`want_fdm` 并清 `core.cpp:585,3034` `level>=2` 强开 FDM（`NORMAL` `want_fdm==0`）；Eco=`60Hz`(`id=5`)/Balanced&Turbo=`120Hz`(`id=1`，`0` 选 `165Hz`）；`D-13` 电池默认 `DRS 2`（**`<7.0 W` / `~6.73 W`**）；`dw8_present_pacer.c`（或 `liby700_sim.a`）在仿真无扩展时启**纯 C 虚拟 `120Hz`（`8.333ms`）时钟**（零 ICD 伪造，间隔 `2×refresh±0.5ms`）；`AThermal` `dlsym`、默认关（`D-17`）护过场 `dw8_frame_step_gov` 与 TLS `dt` 钳制全绿。

- [ ] **`M2.8`：关切内存回收、COM Slab、VFS 退出与 Steam 21-DLC（`WP-B7` | `P1-19/20/21`, `NEW-B08/09`）**
  - **改动**：新 `dw8_level_watch.{h,c}`、`steam_dlc_table.{h,c}`、`TrimPolicy.kt`、`tests/host_mem_vfs_dlc_test.c`、`TrimPolicyJvmTests.kt`；改 `mem.c`、`dinput8_shim.c`、`d3d9_shim.c`、`dw8_crash_handler.h`、`dw8_crash_handler.c:130`（`g_wd_exempt_cap_ns[7]→[8]`）、`archive_vfs.{h,c}`、`kernel32_shim.c`、`steam_api_shim.c`、`jni_bridge.cpp`、`MainActivity.kt`；同步 `m1` 三方注册表与 `SRC_FILES`。
  - **DoD**：`dw8_level_watch`（`>=30` 帧防抖+`world_va` 异步回收，扩 `g_wd_exempt_cap_ns[8]` `bit 7` `5s`）与 `TrimPolicy.kt`→`nativeOnTrimMemory`（`S5` 3 次切换 `dontneed_calls>0`、斜率 **`<=0.5 MiB/次`**）；COM slab+`dinput8` 锁+堆回退兼容；`extract_shutdown`+JNI `unmount`（线程/FD 归零）+惰性 `32,768` 槽 `g_path_cache`（命中 **`>=98%`**）；21 行 `steam_dlc_table`（`uint64_t` 掩码、替 `pipe()`，`21/21` 往返与 ASan/TSan PASS）。

- [ ] **`M2.9`：双端 `libFAudio.a` 重编、BS.1770 `4×` 审计与 HD FMV 色域（`WP-B8` | `P1-22/23`, `P2-11/12`, `D-15/16`, `NEW-B13`）**
  - **改动**：新 `tests/host_{fmv_colorspace,dshow_setrate}_test.c`、`tools/sim/eval_delta_e2000.py`；改 `FAudio_platform_sdl2.c`、`build_host.sh:214`、`build_apk.sh:264-265`、`faudio_backend.c`、`xaudio2_shim.c`、`dshow_shim.c`、`audit_sim_quality.py`。
  - **DoD**：`FAudio_platform_sdl2.c` 读 `DW8_AUDIO_QUANTUM`（`D-16` 默认 `480`，`192/480` 生效），`build_host.sh:214`/`build_apk.sh:264-265` 增 `-nt libFAudio.a` 自动重编，**`strings` 守卫验双份 `libFAudio.a` 含 `DW8_AUDIO_QUANTUM`**；动态设备表（`dev_id>16` PASS）；48-tap BS.1770 `4×` 审计（WAV `<=-1.0 dBTP`、`clipped==0`，削顶注入拦）+`libSDL2.so` 零 `"SDL AAudio play"` 守卫；修 `mseek_SetRate` 锚点；`sws_setColorspaceDetails`（`DW8_FMV_COLORSPACE`）+`build/ffmpeg_x64` 彩条 **`ΔE2000<2.0`** 且实解 `H*.bin`。

- [ ] **`M2.10`：触控单死区、圆角避让、5 图元表、双马达与同句柄 Resize（`WP-B9` | `P1-24/25/26`, `P2-13`, `NEW-B11`）**
  - **改动**：新 `{TouchLayoutMath,RumbleRouter}.kt`、`tests/host_input_rumble_test.c`、`TouchAndRumbleJvmTests.kt`；改 `sdl_input_backend.c`、`dinput8_shim.c`、`dispatch.c`、`y700_glyphs.c`、`d3d9_shim.c`、`dw8_sched.{h,c}`（`:1661`）、`dw8_surface_lease.{h,c}`、`jni_bridge.cpp`、`MainActivity.kt`、`TouchOverlayView.kt`、`smoke_test.c`、`host_surface_lease_test.cpp`；同步 `SRC_FILES`。
  - **DoD**：触控 `pre_shaped` 单死区（`>0.04` 线性 `<=±1%`）；四角 `max(22px, RoundedCorner)` 内缩；`{TOUCH,XBOX,DUALSENSE,GAMESIR_X5L,ORIG}` 5 图元表+`256` 缓存；经 `dw8_sched.{h,c}`（`:1661`）与 `dinput8_shim.c` 透传 `pad_idx`/`preset_id`+`CombinedVibration.startParallel` 双马达；`trig_z` `last-wins` 保 Profile 10；复用 `dw8_surface_lease.c:258-269` `nativeSurfaceResized(w,h)`（TSan/ASan `0` 告警、[check_jni_exports.py](../tools/android/check_jni_exports.py) 1:1 PASS）。

- [ ] **`M2.11`：权威 Prewarm 重采、`m164b` 终态刷新与双 APK 总签核（总收口）**
  - **改动**：更新 `build/android_arm64/prewarm/*`、`phase_b_gate_verdict.json`、`build/symbols/<build-id>/*`、`build/android_arm64/qemu_test/m164b/*`。
  - **DoD**：基于 `"D8V2"` `64B` `PsoKey` + `.dw8spv v2`（`"8SPV"` 非零 `options_hash32`）跑唯一一次权威 6 并发双波重采（`VUID==0`、`Y700_SIM VIOLATION==0`、`premature_exit==false`、W2 `pso_misses==0`、`w2_peak>=0.70*w1_peak`）；**`DW8_REGEN_PGO=1`** 出 `release`+`debug-repro` 双 APK 并**重跑 [run_arm64_qemu_test.sh](../tools/android/run_arm64_qemu_test.sh) 刷 `m164b` 对齐终态 chunks 与 `build-id`**；`--phase-a`/`--phase-b` 双 **`overall_pass: true`**（`S3` vs `M1.8` `prod+enc<=+3%`、`gpu/watts<=+2%`，电池 `DRS 2` `<7.0 W`）；过 `x28`/JNI/`SVE=0 MOPS=0 CSSC=0`/证书指纹与 [check_docs_links.py](../tools/docs/check_docs_links.py) `0` 断链，放行 Phase C。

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
