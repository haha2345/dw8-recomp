# 专项细则 07：Phase B 核心体验正确性与编译提速专题技术附录（勘误、缺陷台账、模块规格与红队处置台账）

> 返回总控索引：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md) ｜ Phase B v1.0 执行清单：[Y700_Phase_B_核心体验正确性与编译提速详细实施方案与里程碑.md](../Y700_Phase_B_核心体验正确性与编译提速详细实施方案与里程碑.md) ｜ 玩家总进度看板：[PROGRESS_ROADMAP.md](../PROGRESS_ROADMAP.md)
> 关联既有细则（本文严格去重）：[02a_gaps_p0_p1.md](02a_gaps_p0_p1.md) ｜ [02b_gaps_p2.md](02b_gaps_p2.md) ｜ [03_recomp_memory_vfs_rendering_av_input.md](03_recomp_memory_vfs_rendering_av_input.md) ｜ [06_beyond_pc_enhancements.md](06_beyond_pc_enhancements.md)

---

## 1. 源码级全量实测勘误总表（`ERR-B01`..`ERR-B25`，基线 `HEAD = 45ddf60`，已合入 `RT-01..12`）

凡与 [02a](02a_gaps_p0_p1.md) / [02b](02b_gaps_p2.md) / [03](03_recomp_memory_vfs_rendering_av_input.md) 原表述冲突处，**一律以本表与 Phase B v1.0 主清单为准**。

| 编号 | 关联项 | 旧文档前提假设 | `HEAD = 45ddf60` 源码与构建产物实证真相 | Phase B v1.0 权威工程裁决 |
| :---: | :---: | :--- | :--- | :--- |
| **`ERR-B01`** | `P1-05` | 假设客体构建 `16:9` 裸 `Proj` 上传 VS 常量 | [misc_win32_shim.c](../../runtime/win32/misc_win32_shim.c#L120) 报 `1920×1200`（`16:10`）；`is_d3d9_persp_16x9`（[ktgl_hook.cpp](../../runtime/ktgl_hook/ktgl_hook.cpp#L131-L180)）仅放行 `aspect ∈ [1.70, 1.85]` 裸 `Proj`。已定位唯一透视构造器 **`L_00515A60`**（仅在 `L_005158A0` 直调 1 次；宽高/正交分支 `L_00515AF0`） | 探针固化真实 `(fovY, aspect)`，经 [dw8_lift.py](../../tools/lift/dw8_lift.py#L173-L175) `DIRECT_CALL_WRAPPERS` 挂接（`D-14`）；重跑 `dw8_lift.py` 并以 `--allow-wrapper 0x00515A60` 验其余 `25,899` 函数全等（`RT-04`） |
| **`ERR-B02`** | `P1-06/08` | 仅称“`options_hash32=0` 且加载不验” | CLI（[dw8_shader_lift_cli.cpp](../../tools/shader_lift/dw8_shader_lift_cli.cpp#L485-L487)）传非 NULL 全零 `opts{}`，与 JIT（[vk_adreno_ops.cpp](../../runtime/vk_adreno/vk_adreno_ops.cpp#L3862-L3867) `strict=1, water=1, rt=0xF`）失配且仅按 `hash64` 查表，致 `68` cube PS 带 `RelaxedPrecision` | 导出 `dw8_vk_default_prewarm_opts()`；**冻结 `.dw8spv` v2（`0x56505338` `"8SPV"`，`16B` 头+`64B` 条目）**，复用 `options_hash32` 写非零 `fnv1a32`，升双键查表/合并（`RT-02`）；修 [m3.sh:17-20](../../host_pc/modules.d/m3.sh#L17-L20) mtime（`RT-03`） |
| **`ERR-B03`** | `P1-06` | 称盲区为“`102 LINKDATA + 12,137 DPK` 未解析” | `12,137` DLC 在 `DW8/RES/` 为松散 `D*.bin`/`3*.bin`，[extract_dw8_shaders.py](../../tools/shader_lift/extract_dw8_shaders.py#L213-L237) 裸扫命中 `0`（缺 Koei 分块 `zlib` 解压）；`DW8DPK01` 解析器已在 [pack_dlc.py](../../tools/pack_dlc.py#L182-L245) 就绪 | `>16 MiB` `LINKDATA` `64 KiB` 滑动窗口流式解压 + 松散 `RES/DLC` 分块解压 + 复用 `pack_dlc.py` 遍历 `.dpk` |
| **`ERR-B04`** | `P1-07` | 未点明锁竞争与合并脚本吞键 | `prewarm_builtin_psos` 在 `b.mtx` 锁内串行编译；`.cache` 加载（[vk_adreno_core.cpp](../../runtime/vk_adreno/vk_adreno_core.cpp#L3191-L3209)）无 `UUID` 校验；[merge_prewarm_caches.py](../../tools/sim/merge_prewarm_caches.py#L261-L270) 仅按 `hash64` 去重 | `vk_pso_prewarm.cpp` 锁外私有 `VkPipelineCache` + `vkMergePipelineCaches`；六维指纹严限驱动 `.cache`/`.cache.meta`（`RT-02`）；`gen_pso_recipes.py` 归 Stretch（`RT-12`） |
| **`ERR-B05`** | `P1-08` | 将循环/`CALL` 与现存画质缺陷并列 | 现语料 `596` PS 中 `0` 个用 `CALL`/`LOOP`/`REP`/相对寻址；精度问题主因是 `ERR-B02` + `is_high_prec_math_op`（[sm3_ir.cpp](../../tools/shader_lift/sm3_ir.cpp#L123-L149)）未向源操作数反向播种 | 先修 `ERR-B02`，再补反向播种、循环不动点、保守 `CALL`/相对寻址与 `water_2d_samp_mask` |
| **`ERR-B06`** | `P1-14` | 要求 `chunk_size=500` 压至 `<=75` TU | `20` 个满 500 函数块占 `~137 MB`（`chunk_000.c` **`21.1 MB`**），`9,503` 单函数仅 `32 MB`；构建脚本均 glob 枚举且开 ThinLTO，强压 `<=75` TU 会造巨块拖垮多核 | **`D-18` 按 Pass-1 IR 指令数估算字节 `<=3 MB/TU` 确定性切分+装箱**（`~70–150` TU，`RT-04`），修 `build_android_arm64.sh:4` 注释 |
| **`ERR-B07`** | `BOLT` | 未查明 BOLT 匹配 `2.3%` 的副作用 | [gen_bolt_fdata_from_pgo.py](../../tools/android/gen_bolt_fdata_from_pgo.py) 含 `0` 条分支记录，盲排基本块致 **无条件跳转 `+65.2%`、指令 `+1.9%`** | `DW8_BOLT_MODE` 默认 **`functions`**（`--reorder-functions=cdsort`），`meta.json` 写 `bolt_mode`，适配 Gate 7/`run_phase_a_all_gates.py` 并刷 `m164b`（`RT-01`） |
| **`ERR-B08`** | `P1-14` | 拟用 `difftest.py` 验重分块 | [difftest.py](../../tools/lift/difftest.py#L511-L560) 自建单 TU 独立重 lift，与 `generated/chunks/` 分块解耦 | 新建 `verify_chunk_equivalence.py` 归一化 `_ic_[cjsw]\d+` 逐函数比对 SHA-256 + `llvm-nm` 全等，支持 `--allow-wrapper` |
| **`ERR-B09`** | `P1-12` | 仅提 `jni_bridge.cpp` 死开关 | ① [dw8_telemetry.c](../../runtime/sched/dw8_telemetry.c#L178) 每 `250 ms` 强写 `pe=1`；② `vk_adreno_core.cpp:2722-2729` 及 `:585,3034` 在 `pe!=0`/`level>=2` 强开 FDM；③ [MainActivity.kt](../../android/app/src/main/java/com/dw8recomp/MainActivity.kt#L599-L615) `maxByOrNull` **错选 `165 Hz`** | 破除 `pe=1` 死覆盖；3 处解耦 FDM（`RT-10`）；`DisplayModePolicy.kt` 禁 `maxByOrNull`；pacer 仿真用**纯 C 虚拟 `120 Hz` 时钟**（禁 `LD_PRELOAD` 伪造扩展，`RT-05`） |
| **`ERR-B10`** | `P1-13` | 拟用 `dw8_hooks.c` 做浮点累加器 | `0x00AB9A90` 为整数步 `1\|2`，目标函数为静态 C 直调；`dw8_dt_advance_monotonic_ns` 单全局变量被音频线程冲刷 | Present 边界定步器 `dw8_frame_step_gov`（`D-17` 默认 `0`，护 `007AD816` 过场）+ TLS `dt` 钳制 |
| **`ERR-B11`** | `P1-19` | 仅提 `on_level_transition` 0 调用 | `dw8_com_alloc`（[mem.c](../../runtime/core/mem.c#L533-L558)）满后回退堆分配被 `dinput8`/`xaudio2` 区间检查拒收，且 `dinput8` freelist 无锁 | 补带锁 slab + 堆回退登记；`dw8_level_watch` + `TrimPolicy.kt` + 扩 `dw8_crash_handler.c:130` `g_wd_exempt_cap_ns[8]`（`RT-10`） |
| **`ERR-B12`** | `P1-20` | 仅提缺 `extract_shutdown` | `dw8_archive_unmount`（[archive_vfs.c](../../runtime/win32/archive_vfs.c#L1505)）JNI `0` 调用；`32,768` 槽静态数组会增 `16 MiB` BSS | `nativeStopGame`/`onDestroy` 调 `shutdown`+`unmount`；`g_path_cache` 首次惰性 `calloc` |
| **`ERR-B13`** | `P1-21` | 行号写 `:521` 且未计缺失 AppID | [steam_api_shim.c](../../runtime/win32/steam_api_shim.c#L530) 误写 `rid`、`g_dyn_dlc_scanned` 无锁、`:451` 调 `pipe()`、缺 9 个真实 AppID | `steam_dlc_table.{h,c}` 补齐 21 行、加锁、`uint64_t` 掩码、`dw8_mem_is_committed` 替 `pipe()` |
| **`ERR-B14`** | `P1-22` | 设 `SDL_AUDIO_SAMPLES=192`、关 `LOGI`、必上限幅 | ① `FAudio_platform_sdl2.c:163` 硬传 `480` 且双端脚本不自动重编 `libFAudio.a`；② `SDL_aaudio.c:32` 已 `#if 0` 禁 `LOGI`；③ 10 日志峰值 `-4.4 dBFS` | `FAudio_platform_sdl2.c` 读 `DW8_AUDIO_QUANTUM`（默认 `480`），双端 `-nt` 重编+`strings` 守卫（`RT-07`）；BS.1770 `4×` 审计；限幅归 Stretch |
| **`ERR-B15`** | `P2-11` | 拟改 XAPO 静态缓存并补 Freeverb | `xaudio2_shim.c:106` 要求 `CoTaskMemFree` 释堆，静态缓存必炸堆；10 日志 `0` 混响 | 驳回静态缓存；砍掉 Freeverb；`110` `B*.bin` KOVS 循环点校验归入 Stretch（`RT-11`） |
| **`ERR-B16`** | `P1-23` | 引错行号、盲按 `h>=720` 切 BT.709 | 全仓 `DW8_PREFER_SD_MOVIES` **0 处设 `1`**，真因为 [run_acceptance.sh:42](../../tests/acceptance/run_acceptance.sh#L42) 仍指旧 `DW8_RP6_Test/DW8`（`RT-10`）；PC DMO 多默认 BT.601 | `M2.0` 将 `run_acceptance.sh:42` 默认切 `DW8_Canonical`；实现 `DW8_FMV_COLORSPACE=auto\|601\|709`（`D-15`）+ 彩条 `ΔE2000<2.0` |
| **`ERR-B17`** | `P2-12` | 称忽略 `MovieMode` | `MovieMode` 已热重载就绪；仅 `mseek_SetRate`（[dshow_shim.c](../../runtime/video/dshow_shim.c#L1750-L1766)）漏重置 `a_clock_base_100ns` | `mseek_SetRate` 调 `graph_reset_clock_anchor_locked(g)` + 拒 NaN |
| **`ERR-B18`** | `P1-24` | 称 `TouchControlConfig.save()` 非原子 | Phase A 已原子化；双死区 `0.117` 与缺 `RoundedCorner` 属实 | 触控单死区直通 + `TouchLayoutMath.kt` `max(22px, RoundedCorner)` 内缩；morphing HUD 归 Stretch |
| **`ERR-B19`** | `P1-26` | 称未用 `InputDevice.vibratorManager` | `MainActivity.kt:798` 已用；真缺陷是 `dw8_sched.{h,c}`（`:1661`）丢 `pad_idx` 且双马达被 `max` 塌缩 | 经 `dw8_sched.{h,c}` 与 `dinput8_shim.c` 透传 `pad_idx` + `CombinedVibration.startParallel`（`RT-10`）；`0x00ABBA78` 归 Stretch（`RT-11`） |
| **`ERR-B20`** | `P2-13` | 直接拆 `trig_z = lt - rt` 为双轴 | Profile 10 依赖 `lZ±`，拆轴会废扳机；`MainActivity.kt:1279` 同 `Surface` 改尺寸早退；[dw8_surface_lease.c](../../runtime/sched/dw8_surface_lease.c#L258-L269) 已支持同句柄改尺寸 | `trig_z` 改 **`last-wins`**；`nativeSurfaceResized(w,h)` 复用 `dw8_surface_lease_set_window` |
| **`ERR-B21`** | `P1-09` | 称 `cube_UnlockRect` 漏 `level>0` | 真缺陷为 `LockRect`/`LockBox` 忽略偏移、`d3d9_shim.c:1114` `G16R16F=2B`（应 `4B`）、`ops.cpp:3003` `R16F/RG32F=4B` | 共享 `d3d9_fmt_table` + `g_subres_parent`；原生 BC 开启 `textureCompressionBC`、禁 CPU box mip、按 `4×4` 块算上传与 shadow（`RT-08`） |
| **`ERR-B22`** | `P1-11` | 称混淆 `RS194` 与 `RS195/RS175` | 错在非 `D24` 缩放写死 `1024`、`dw8_vk_clear` 忽略 viewport/scissor、模板掩码写死 `0xFF`、`ctab_SetIntArray` 越界多读 `12B` | 修 `VkClearRect[]`（含 `core.cpp` 编码器）；双面模板复用 `depth_stencil_key[6..22]` 保 `"D8V2"`（`RT-06`）；收口 `P2-04` 与 6 处回退（`RT-11`） |
| **`ERR-B23`** | ISA 门禁 | 默认 `check_arm64_isa.sh` 全覆 MOPS | [check_arm64_isa.sh](../../tools/android/check_arm64_isa.sh#L57) 与 sim-kit 副本漏检 `set[pme]`，宽泛前缀易误杀 `setf8` | 锁死 `^[[:space:]]*(cpyf?\|setg?)[pme][a-z0-9]*([[:space:]]\|$)`，同步 sim-kit，双盲测 `setp`/`setpn`/`cpyfpn` + `setf8`（`RT-09`） |
| **`ERR-B24`** | 构建/PGO | 写 `cmake/m*_sources.cmake` 即生效 | `host_pc/modules.d/m1..m4.sh` 与 [build_apk.sh](../../tools/android/build_apk.sh#L331-L365) `PGO_*_SRCS` 均硬编码源表不读 CMake | 升级为 `cmake/m1..m4_sources.cmake ↔ host_pc/modules.d/m1..m4.sh ↔ build_apk.sh(PGO_*)` 三方守卫（`RT-03`） |
| **`ERR-B25`** | VVL 门禁 | `--mode vvl` 与矩阵场景名一致 | `run_y700_calibrated_sim.sh:129` 为 `S7_LavapipeVVL_StrictAudit`，矩阵验收为 `S9_LavapipeVVL` | `WP-B0` 统一 `--mode vvl` 与 `run_phase_b_all_gates.py` 场景映射 |

---

## 2. 源码复核新增缺陷台账（`NEW-B01`..`NEW-B17`）

| 编号 | 级别 | 精确源码锚点 | 缺陷根因与运行期危害 | 里程碑 |
| :---: | :---: | :--- | :--- | :---: |
| **`NEW-B01`** | P1 | `MainActivity.kt:599-615` | `requestY700120HzDisplayMode` 用 `maxByOrNull { it.refreshRate }` 错选 `165 Hz`（`modeId=2`）而非 `120 Hz`（`modeId=1`） | `M2.7` |
| **`NEW-B02`** | P1 | `dw8_telemetry.c:178,426` | 每 `250 ms` 硬写 `prefer_power_efficiency=1`，覆写一切 JNI 电源档位设置 | `M2.7` |
| **`NEW-B03`** | P1 | `vk_adreno_core.cpp:585,2722-2729,3034` | `prefer_power_eff != 0` 令 `level=2`、`want_fdm=1` 且 `:585,3034` 在 `level>=2` 强开 FDM，温控 `NORMAL` 恒开 FDM | `M2.7` |
| **`NEW-B04`** | P0/P1 | `dw8_shader_lift_cli.cpp:485-487` | CLI 全零 `opts{}` 与 JIT 失配且仅按 `hash64` 查表，致 `68` cube PS 与 `597` PS 失 FP32 保护 | `M2.2` |
| **`NEW-B05`** | P1 | `d3d9_shim.c:1947,2161,2241` | `cube_LockRect` / `vol_LockBox` / `voltex_LockBox` 忽略 `pRect`/`pBox` 返回首地址 | `M2.6a` |
| **`NEW-B06`** | P1 | `vk_adreno_ops.cpp:2191` | `dw8_vk_clear` 忽略 viewport 与 scissor，2P 分屏清屏抹掉半屏画面 | `M2.6b` |
| **`NEW-B07`** | P1 | `vk_adreno_ops.cpp:1778-1787` | 模板掩码写死 `0xFF`、`back=front`，混合因子 `12/13` 漏映射 | `M2.6b` |
| **`NEW-B08`** | P1 | `archive_vfs.c:1505` | `dw8_archive_unmount` 在 JNI 生命周期 `0` 调用，退游残留 VFS 挂载态 | `M2.8` |
| **`NEW-B09`** | P1 | `mem.c:533-558`, `dinput8_shim.c:49` | `dw8_com_alloc` 满后回退堆分配被 `dinput8`/`xaudio2` 区间检查拒收，损坏引用计数 | `M2.8` |
| **`NEW-B10`** | P2 | `misc_win32_shim.c:363-404` | `dw8_dt_advance_monotonic_ns` 单全局变量被音频线程冲刷，主线程长卡顿钳制失效 | `M2.7` |
| **`NEW-B11`** | P1 | `MainActivity.kt:1279-1292` | `surfaceChanged` 同 `Surface` 尺寸变化早退不通知 native，租约宽高过期 | `M2.10` |
| **`NEW-B12`** | P1 | `gen_bolt_fdata_from_pgo.py` | 合成调用边含 `0` 条分支数据，BOLT 盲排致无条件跳转 `+65.2%`、指令 `+1.9%` | `M2.1` |
| **`NEW-B13`** | P1 | `tests/acceptance/run_acceptance.sh:42` | 验收脚本默认仍指旧 SD 目录 `DW8_RP6_Test/DW8`（全仓 `DW8_PREFER_SD_MOVIES` 0 处设 `1`），未切 `DW8_Canonical` | `M2.0`/`M2.9` |
| **`NEW-B14`** | P2 | `check_arm64_isa.sh:57` | MOPS 正则 `(cpy\|setg)[a-z0-9]*` 漏检 `setp`/`setm`/`sete`（sim-kit 副本同患） | `M2.1` |
| **`NEW-B15`** | P1 | `d3d9_shim.c:1114`, `vk_adreno_ops.cpp:3003` | `G16R16F(112)=2B`（应 `4B`）；vk 上传表 `R16F`/`RG32F` 落入 `4B` 默认值（应 `2B`/`8B`） | `M2.6a` |
| **`NEW-B16`** | P1 | `host_pc/modules.d/m*.sh`, `build_apk.sh:331` | Host 模块脚本与 PGO `PGO_*_SRCS` 硬编码源表且与 CMake 脱节，新增文件易漏编断链 | `M2.0`/全局 |
| **`NEW-B17`** | P2 | `run_y700_calibrated_sim.sh:129` | `--mode vvl` 场景名 `S7_LavapipeVVL_StrictAudit` 与矩阵 `S9_LavapipeVVL` 不一致 | `M2.0` |

---

## 3. 各工作包（`WP-B0`..`WP-B9`）技术细则与双盲验证设计

### 3.1 `WP-B0`（`M2.0`）：统一门禁、三方源码表守卫与 `DW8_Canonical` 默认化
- **`gate_common.py` 与 `run_phase_b_all_gates.py`**：抽离 `_run_step`、`_compile_and_run_c_test`、`_check_apk_cert`、`_check_matrix_summary`；`phase_b_gate_verdict.json`（Schema `"dw8-phase-b-gate-verdict/v1"`）为每项 check 标记 `scope_tier`（`core|rescoped|stretch`），前置硬检 `phase_a_gate_verdict.json` `overall_pass == true`。
- **三方源码表与 JVM 单测静态守卫（`RT-03`）**：自动解析 ① `CMakeLists.txt` + `cmake/m1..m4_sources.cmake`、② `host_pc/modules.d/m1..m4.sh`（`MOD_C_SOURCES`/`MOD_CXX_SOURCES`）、③ `build_apk.sh:331-365`（`PGO_C_SRCS + PGO_NO_X28_C_SRCS + PGO_CXX_SRCS`）运行时源集（剔除平台专有 `jni_bridge.cpp` 及可选外设后端），做三方两两对称差断言；扫描 `tests/kotlin/*JvmTests.kt` 引用的纯业务类，断言均在 `run_kotlin_jvm_tests.sh` `SRC_FILES` 内。
- **禁伪造 ICD 扩展 & `run_acceptance.sh:42` 切 `DW8_Canonical`（`RT-05`, `RT-10`）**：废除 `y700_preload` `LD_PRELOAD` 拦截/伪造 `VK_GOOGLE_display_timing`（防击穿 Lavapipe VVL 与 Phase A `-R --dry-run` 门禁）；若 `M2.0` 仍需改 `y700-sim-kit`，补丁必与 `y700_sim_kit_phase_a.patch` **零 hunk 重叠**并断言 Phase A `-R --dry-run` PASS。`run_acceptance.sh:42` 默认切至 `~/workspace/DW8_Canonical`。

### 3.2 `WP-B1`（`M2.1`）：IR 估算确定性装箱、BOLT `cdsort`、`m164b` 刷新与 MOPS 锁死
- **Pass-1 IR 指令数估算装箱（`D-18`, `RT-04`）**：`cg_cluster.py` 提取直调连通分量后，改按 **Pass-1 IR 指令数估算字节**（解耦单条 `DIRECT_CALL_WRAPPERS` 替换文本，保证 `M2.5` 重 lift 时分块边界 100% 确定不变）：① 超大簇（如 `21.1 MB` `chunk_000.c`）在函数边界按 `3.0 MB` 切分；② 小分量与 `9,503` 单函数按客体 VA 升序装箱至 `1.5–3.0 MB/TU`（产 `~70–150` 个 TU），使 `dw8_lifted_decls.h` 重复预处理从 `~8.9 GB` 降至 `< 125 MB`。`L_00XXXXXX` 为 `extern` 符号，PGO `profdata` 100% 兼容。
- **等价校验器 `verify_chunk_equivalence.py`（`RT-04`）**：提取 `25,901` 函数体，将 `_ic_[cjsw]\d+` 归一化为 `_ic_slot_N` 比对 SHA-256 + `libdw8_lifted.a` `llvm-nm --defined-only` 全等；支持 `--allow-wrapper <hex_va>` 供 `M2.5` 豁免目标 wrapper 调用点与 callee EFLAGS。
- **`DW8_BOLT_MODE=functions`（`cdsort`）与 `m164b` 刷新（`RT-01`）**：移除 `--reorder-blocks=ext-tsp` 与 `--split-all-cold`，沿用 NDK 28 实证可用的 **`--reorder-functions=cdsort --icf=safe --update-debug-sections`**。同步改 `build_apk.sh:686-688` Gate 7 与 `run_phase_a_all_gates.py:482-511`（M1.6 BOLT 符号门禁）：`meta.json` 写 `"bolt_mode"`，`bolt_mode == "functions"` 时验 **2 个不同热 `L_00XXXXXX`** 解析到 `dw8_chunk_*.c:line`（`.cold` 留给 `full` 与 `symbolize_crash.py --self-test`）。`M2.1` 与 `M2.11` 重跑 [run_arm64_qemu_test.sh](../../tools/android/run_arm64_qemu_test.sh) 刷新 `m164b` 对齐新 chunks 与 `build-id`。
- **MOPS 正则锁死（`RT-09`）**：锁死 `^[[:space:]]*(cpyf?|setg?)[pme][a-z0-9]*([[:space:]]|$)`，同步 `check_arm64_isa.sh:57` 与 `y700-sim-kit/tools/check_y700_arm64_isa.sh`，双盲注入 `setp`/`setpn`/`cpyfpn`（100% 拦截）与正向 `setf8`（0 误杀）。

### 3.3 `WP-B2a & WP-B2b`（`M2.2`–`M2.3`）：冻结 `.dw8spv v2` 双键、污点完备与流式提取
- **冻结 `.dw8spv v2` 格式（`RT-02`, `RT-03`）**：**严禁升 `.dw8spv v3` 或写 `uuid[16]`**！冻结 `shaders_v1.dw8spv` v2（[sm3_spv_emit.h:175-201](../../tools/shader_lift/sm3_spv_emit.h#L175-L201)）`16 B` 头 `{magic(0x56505338 "8SPV"), version(2), driver_version, entry_count}` 与 `64 B` 条目布局；`dw8_vk_default_prewarm_opts()` 统一 `ps_fp32_rt_mask=0xF, strict_fp16_taint=1, water_refl_fp32=1`，复用 `dw8_spv_cache_entry_t.options_hash32` 写入非零 `fnv1a32(canonical_opts || DW8_SM3_EMITTER_SCHEMA_VER)`（若 `0` 置 `0x80000001u`），升级 `(bytecode_hash64, options_hash32)` 双键查表与合并。同步在 `host_pc/modules.d/m3.sh:17-20` 补 `sm3_ir.cpp` 与 `sm3_spv_emit.h` mtime 依赖。
- **`sm3_ir.cpp` 四项污点补强**：① `is_high_prec_math_op`（`rcp/rsq/pow/log/exp/sincos/nrm`）向源操作数反向播种 `TAINT_PRECISE`；② `LOOP..ENDLOOP` / `REP..ENDREP` 不动点迭代至收敛；③ `a0.x` 相对寻址或 `CALL`/`LABEL` 寄存器组保守升 FP32；④ 与 `SAMP_CUBE` 同 PS 或动态 UV 扰动的 2D 采样器并入 `water_2d_samp_mask` 强升 FP32。
- **流式提取器**：`extract_dw8_shaders.py` 对 `LINKDATA` 逐块 `zlib.decompress`，以 `prev_tail[-65536:] + cur_chunk` 窗口扫 SM3 `0xFFFE0300`/`0xFFFF0300` 头，经结构与 `spirv-val` 过滤伪魔数。

### 3.4 `WP-B3`（`M2.4`）：驱动 `.cache` 六维指纹、并行预编译与 `user_learned.dw8vk`
- **六维指纹自愈（严限 `.cache`/`.cache.meta`，`RT-02`）**：仅对驱动二进制 `.cache`/`.cache.meta` 校验 `{schema_ver, vendorID, deviceID, driverVersion, pipelineCacheUUID[16], options_hash32}`；OTA 变更 UUID 时删旧 `.cache`、保留 `"D8V2"` `.dw8vk` 并行重建原子落盘。
- **锁外并行预编译 `vk_pso_prewarm.cpp`**：锁外预建只读 `VkShaderModule` 表，按 `DW8_PSO_PARALLEL_THREADS`（默认 `min(8, cores)`）每 worker 私有 `VkPipelineCache` 编译切片，`vkMergePipelineCaches` 合入主缓存后短锁发布（`gen_pso_recipes.py` 归 Stretch，`RT-12`）。
- **`user_learned.dw8vk`（保 `"D8V2"` `64B` `PsoKey`，`RT-06`）**：记录 `{magic_rec(0x4C524E31), total_bytes, PsoKey("D8V2" 64B), options_hash32, attr_count, attrs[], crc32c}`；遇坏 `crc32c` 截断尾部，超 `8 MiB` 原子压缩合并。

### 3.5 `WP-B4`（`M2.5`）：`16:10 Vert+` 源头相机确定性挂接（`L_00515A60`）
- **客体签名与全量等价校验（`RT-04`）**：`L_00515A60` `ESI = out_mat_va`，栈参 `[ebp+8]=fovY`、`[+0xC]=aspect`、`[+0x10]=zn`、`[+0x14]=zf`、`[+0x18]=scale`，全仓仅在 `L_005158A0` 直调 1 次；`L_00515AF0` 处理宽高/正交分支。废除写死 `dw8_chunk_010.c` 单文件重生成：依托 `M2.1` IR 指令估算确定性分块，重跑 `dw8_lift.py` 并以 **`verify_chunk_equivalence.py --allow-wrapper 0x00515A60`** 断言除 `dw8_lifted_decls.h`、`L_005158A0` 调点与 `L_00515A60` EFLAGS 外其余 **`25,899`** 函数 100% 全等。
- **变换规则**（[细则 06 §9.1](06_beyond_pc_enhancements.md)）：`DW8_KTGL_VERT_PLUS=1`、`0.3f < fovY < 2.5f` 且 `aspect` 匹配 $A_{\text{base}}$ 时，以 $A_{\text{out}} = \frac{3040}{1904} \approx 1.5966387$ 覆写 $\operatorname{fovY}' = 2\arctan(\tan(\operatorname{fovY}/2)\cdot A_{\text{base}}/A_{\text{out}})$、$\operatorname{aspect}' = A_{\text{out}}$ 转调原 `L_00515A60(c)`，保 $m_{00}$ 不变、$m_{11}$ 缩放 $s_y \approx 0.89811$。

### 3.6 `WP-B5`（`M2.6a` & `M2.6b`）：D3D9 格式表、原生 BC 与 `"D8V2"` 状态对齐
- **`d3d9_fmt_table.{h,c}` 与原生 BC1–5（`RT-08`）**：修 `G16R16F(112)=4B`、`R16F(111)=2B`、`G32R32F(115)=8B`，补 `20/27/29/30/40/52/110/117`；`vk_adreno_core.cpp:1330-1340` 经 `vkGetPhysicalDeviceFeatures2` 探测条件开启 `features.textureCompressionBC = VK_TRUE`（防 VVL `02537`）；原生 BC 禁 CPU `2×2` box mip，上传（`ops.cpp:3141`）与 `DEVICE_LOST` shadow（`core.cpp:2876`）统一按 `4×4` 块字节算；**`ATI2` 绑定 `VkComponentMapping{r=G, g=R, b=ONE, a=ONE}`**。
- **`g_subres_parent` 与 Lock 偏移**：宿主哈希 `subres_va -> {parent_va, face, level, rtype}`；`LockRect`/`LockBox` 返回 `base + slice * slice_pitch + (top / bh) * row_pitch + (left / bw) * block_bytes`。
- **局部 Clear、`"D8V2"` 双面模板与边界收口（`RT-06`, `RT-10`, `RT-11`）**：
  - `dw8_vk_clear`（含 `vk_adreno_core.cpp` 异步编码器 `ENC_OP_CLEAR`/`ENC_OP_DRAW` 与 dispatch）取 `(rects[i] ∩ viewport ∩ scissor)` 乘 DRS `(sx, sy)` 产 `VkClearRect[]`；
  - 双面模板 `17 bit`（`two_sided(1)+back_{fn,fail,zfail,pass}(4×4)`）直接复用 `PsoKey::depth_stencil_key` 闲置 bits **`6..22`**（`0` 即单面 `back=front`），保持 `64 B` **`"D8V2"`** 100% 向后兼容；`RS58/59` 走动态掩码；深度偏移按 `D16→2^16`、`D24S8→2^24`、`D32F/D32S8→2^23` 缩放；
  - 补 `GetViewport`/`GetScissorRect`/`IBUFFER vtbl`（`GAP-P2-04`）与 `d3d9_shim.c` 6 处 `1920×1200` 回退收口（`GAP-P1-10`）；`ctab_SetIntArray` `staging[64]={0}` 零填充+16 钳制；`PSNR>=35 dB` 锚定 `host_d3d9_state_test.cpp` 离线合成场景（Lavapipe vs CPU 参考）+ 静态 `build/host_pc/dxvk_ref_3040x1904.ppm`。

### 3.7 `WP-B6`（`M2.7`）：`D-13` 功耗核算、FDM 解耦、纯 C 虚拟 `120 Hz` 节奏与帧步治理
- **`D-13` v2 模型复核**（[y700_calibrated_perf_model_v2.json](../../tools/sim/models/y700_calibrated_perf_model_v2.json)）：`DRS 2`（`2280×1428 = 3.25584 MPix`）相对 `3040×1904`（`5.78816 MPix`）：$\Delta\text{mpix} = -2.53232 \Rightarrow \Delta\text{gpu\_ms} = -3.9286\text{ ms} \Rightarrow \Delta\text{watts} = -1.8651\text{ W}$，由 `8.60 W` 降至 **`6.735 W ≈ 6.73 W < 7.0 W`**（`DRS 1` `~7.42 W` 仍超标）。
- **FDM 3 点解耦与 `DisplayModePolicy.kt`（`RT-10`）**：`set_thermal_mode`（`:2722-2729`）改 `level = drs ? 3 : (fdm ? 2 : (pe ? 1 : 0))`、`want_fdm = (fdm != 0) || env`，同步清 `vk_adreno_core.cpp:585,3034` 两处 `level >= 2` 强开 FDM；`DisplayModePolicy.kt` 按 `|hz - target| <= 1.0f` 锁 Eco=`60 Hz`(`id=5`)/Balanced&Turbo=`120 Hz`(`id=1`)。
- **纯 C 虚拟 `120 Hz` 时钟与 pacer（`RT-05`）**：真机走 `next = prev + N * refresh_ns` + `PastPresentationTimingGOOGLE`；当 **`DW8_Y700_SIM=1 && !b.has_display_timing`**（或 `liby700_sim.a`）时启用纯 C 单调虚拟 `120 Hz`（`8.333 ms` 量化，零 ICD 伪造）；`dw8_frame_step_gov`（`D-17` 默认 `0`）护 `AB9A90==2 && ABBAB8!=2` 过场；`dw8_dt_advance_monotonic_ns` 改 `_Thread_local`。

### 3.8 `WP-B7`–`WP-B9`（`M2.8`–`M2.10`）：内存/DLC、双端 FAudio 重编与操控细则
- **内存/VFS/DLC（`M2.8`, `RT-10`）**：`dw8_level_watch` 进 `LOADING_OR_PREP` 稳 `>=30` 帧且 `world_va` 变化时挂 `DW8_WD_EXEMPT_MEM_RECLAIM = 1u << 7`（扩 `dw8_crash_handler.c:130` `g_wd_exempt_cap_ns[7]→[8]`，上限 `5 s`）异步调 `dw8_mem_on_level_transition()`；COM 建 `16/32/64 B` 带锁 slab 并兼容堆回退；`steam_dlc_table` 升 `uint64_t` 掩码、以 `dw8_mem_is_committed` 替 `pipe()`。
- **音视频与双端 `libFAudio.a` 重编（`M2.9`, `RT-07`）**：`FAudio_platform_sdl2.c` 读 `DW8_AUDIO_QUANTUM`（`[128, 2048]`，默认 `480`）；改 [build_host.sh:214](../../host_pc/build_host.sh#L214) 与 [build_apk.sh:264-265](../../tools/android/build_apk.sh#L264-L265) 增 `FAudio_platform_sdl2.c -nt libFAudio.a` 调 [build_faudio.sh](../../tools/build_faudio.sh) / [build_faudio_arm64.sh](../../tools/android/build_faudio_arm64.sh)，以 `strings` 守卫验双份 `libFAudio.a` 含 `DW8_AUDIO_QUANTUM`；48-tap BS.1770-4 多相 FIR；直链 `build/ffmpeg_x64` 验彩条 `ΔE2000 < 2.0`。
- **操控与 Resize（`M2.10`, `RT-10`）**：触控 `pre_shaped=1` 跳 C 层 `0.08` 死区；5 图元枚举+`256` 缓存；经 `dinput8_shim.c` 与 `dw8_sched.{h,c}`（`:1661`）透传 `pad_idx`/`preset_id`；`nativeSurfaceResized(w,h)` 复用 `dw8_surface_lease.c:258-269` 原地改尺寸。

---

## 4. 新增模块构建三方注册对照表（防 Host、`DW8_REGEN_PGO=1` 与单测漏链）

> [!CAUTION]
> **三方同步铁律（`RT-03`）**：新增 C/C++ 源文件必同步登记 `cmake/m*_sources.cmake`、`host_pc/modules.d/m*.sh` 与 [build_apk.sh](../../tools/android/build_apk.sh#L331-L365) `PGO_*_SRCS`（纯 `.kt` 同步 [run_kotlin_jvm_tests.sh](../../tools/android/run_kotlin_jvm_tests.sh#L39-L45) `SRC_FILES`），由 `M2.0` 门禁校验。

| 新增模块路径 | 里程碑/泳道 | CMake 注册文件 | Host 模块脚本 (`host_pc/modules.d/`) | `-ffixed-x28` | `build_apk.sh` / JVM 单测数组 |
| :--- | :---: | :--- | :--- | :---: | :--- |
| `runtime/vk_adreno/vk_pso_prewarm.cpp` | `M2.4` (`L1`) | `cmake/m3_sources.cmake` | `m3.sh` (`MOD_CXX_SOURCES`) | 带 (`dw8_runtime`) | `build_apk.sh` → **`PGO_CXX_SRCS`** |
| `runtime/d3d9_bridge/d3d9_fmt_table.c` | `M2.6a` (`L2`) | `cmake/m2_sources.cmake` | `m2.sh` (`MOD_C_SOURCES`) | 带 (`dw8_runtime`) | `build_apk.sh` → **`PGO_C_SRCS`** |
| `runtime/sched/dw8_present_pacer.c` | `M2.7` (`L3`) | `cmake/m4_sources.cmake` | `m4.sh` (`MOD_C_SOURCES`) | 带 (`dw8_runtime`) | `build_apk.sh` → **`PGO_C_SRCS`** |
| `runtime/sched/dw8_frame_step_gov.c` | `M2.7` (`L3`) | `cmake/m4_sources.cmake` | `m4.sh` (`MOD_C_SOURCES`) | 带 (`dw8_runtime`) | `build_apk.sh` → **`PGO_C_SRCS`** |
| `runtime/core/dw8_level_watch.c` | `M2.8` (`L3`) | `cmake/m1_sources.cmake` | `m1.sh` (`MOD_C_SOURCES`) | 带 (`dw8_runtime`) | `build_apk.sh` → **`PGO_C_SRCS`** |
| `runtime/win32/steam_dlc_table.c` | `M2.8` (`L3`) | `cmake/m1_sources.cmake` | `m1.sh` (`MOD_C_SOURCES`) | 带 (`dw8_runtime`) | `build_apk.sh` → **`PGO_C_SRCS`** |
| `DisplayModePolicy.kt` / `PowerPolicy.kt` | `M2.7` (`L3`) | Gradle 自动扫描 | N/A | N/A | `run_kotlin_jvm_tests.sh` → **`SRC_FILES`** |
| `TrimPolicy.kt` | `M2.8` (`L3`) | Gradle 自动扫描 | N/A | N/A | `run_kotlin_jvm_tests.sh` → **`SRC_FILES`** |
| `TouchLayoutMath.kt` / `RumbleRouter.kt` | `M2.10` (`L4`) | Gradle 自动扫描 | N/A | N/A | `run_kotlin_jvm_tests.sh` → **`SRC_FILES`** |

---

## 5. Phase B 运行期熔断开关总表（直通 `dw8_env_overrides.ini` / `--es dw8_env`）

| 环境变量名 | 默认值 | 熔断 / 回退语义 | 里程碑 |
| :--- | :---: | :--- | :---: |
| `DW8_BOLT_MODE` | `functions` | `functions`（`cdsort` 安全重排）/ `full`（需真实分支 profile）/ `off` | `M2.1` |
| `DW8_SPV_STRICT_OPTIONS` | `1` | `1` 拒收 `.dw8spv` v2 `options_hash32` 失配条目回退 JIT；`0` 排障旁路 | `M2.2` |
| `DW8_PSO_PARALLEL_THREADS` | `min(8,cores)` | 设为 `1` 退回单线程串行 PSO 预编译 | `M2.4` |
| `DW8_PSO_USER_LEARNED` | `1` | `0` 禁用 `user_learned.dw8vk` 追加与重放 | `M2.4` |
| `DW8_PSO_UUID_CHECK` | `1` | `0` 仅调试跳过驱动 `.cache.meta` 六维指纹校验 | `M2.4` |
| `DW8_KTGL_VERT_PLUS` | `1` | `0` 旁路 `dw8_ktgl_cam_persp_wrapper` 恢复原相机参数 | `M2.5` |
| `DW8_VK_NATIVE_BC` | `1` | `0` 强制回退 CPU BC1–5 软解 BGRA8 | `M2.6a` |
| `DW8_VK_GAMMA_LUT` | `1` | `0` 旁路超分后 `256×3` Gamma LUT | `M2.6b` |
| `DW8_VK_RT_SNAPSHOT` | `1` | `0` 关闭颜色 RT 惰性快照（退回 `dummy_white_tex`） | `M2.6b` |
| `DW8_PACER_MODE` | `auto` | `auto`（仿真走纯 C 虚拟 `120Hz`）/ `anchored` / `legacy` / `mailbox` | `M2.7` |
| `DW8_FRAME_STEP_GOV` | `0` | **`D-17` 默认关**；`1` 启用 `0x00AB9A90` `1\|2` 动态步进 | `M2.7` |
| `DW8_LEVEL_RECLAIM` | `1` | `0` 关闭 `dw8_level_watch` 自动关切 `MADV_DONTNEED` | `M2.8` |
| `DW8_TRIM_MEMORY` | `1` | `0` 忽略 Android `onTrimMemory` 回收触发 | `M2.8` |
| `DW8_AUDIO_QUANTUM` | `0` (`480`) | **`D-16` 默认 `480`**；设 `192` 供真机低延迟 A/B | `M2.9` |
| `DW8_FMV_COLORSPACE` | `auto` | **`D-15`**：`auto`（流元数据否则 `601`）/ `601` / `709` | `M2.9` |
| `DW8_TOUCH_SINGLE_DEADZONE` | `1` | `0` 恢复 C 层 `0.08` 二次死区叠加 | `M2.10` |
| `DW8_RUMBLE_DUAL_MOTOR` | `1` | `0` 退回单马达 `max(low,high)` 兼容模式 | `M2.10` |
| `DW8_TRIGGER_MODE` | `last_wins` | `last_wins`（保 Profile 10）/ `cancel`（旧 `lt - rt`） | `M2.10` |

---

## 6. 现实工期估算表（纠偏总方案 `~3–4 周` 乐观口径，已按 `RT-12` 精简）

| 里程碑 | 核心预估（人日） | 关键构成与 Stretch 备注 |
| :--- | :---: | :--- |
| `M2.0` (`WP-B0`) | `2.5–3.5` | `gate_common`、三方源码表守卫、耗时基线、`run_acceptance.sh` 切 `DW8_Canonical` |
| `M2.1` (`WP-B1`) | `2.5–3.5` | IR 估算 `<=3 MB` 装箱、25,901 校验、BOLT `cdsort`+`m164b`、MOPS（Stretch `+2–3 d`） |
| `M2.2` (`WP-B2a`) | `4.5–5.5` | `m3.sh` mtime、冻结 `.dw8spv v2` 双键、非零 `options_hash32`、`sm3_ir` 4 项污点 |
| `M2.3` (`WP-B2b`) | `2.5–3.5` | `LINKDATA` 滑动流式、`RES/DLC` Koei 解压、`DW8DPK01` 遍历 |
| `M2.4` (`WP-B3`) | `6.0–7.0` | `.cache.meta` 六维指纹、锁外并行 `vk_pso_prewarm`、`user_learned`（`gen_pso_recipes` 移 Stretch 减 `2–3 d`） |
| `M2.5` (`WP-B4`) | `3.0–4.0` | `L_00515A60` 探针、`DIRECT_CALL_WRAPPERS` 重 lift + `--allow-wrapper`、`dzn` `SSIM` |
| `M2.6a` (`WP-B5a`) | `4.5–5.5` | `d3d9_fmt_table`、`g_subres_parent`、Lock 偏移、`textureCompressionBC`+原生 BC1–5 |
| `M2.6b` (`WP-B5b`) | `8.0–9.5` | StateBlock、Gamma、2P `VkClearRect[]`、`"D8V2"` 双面模板、RT 快照、`P2-04`/`P1-10` |
| `M2.7` (`WP-B6`) | `9.0–13.0` | 电源死覆盖修复、FDM 3 点解耦、`DisplayModePolicy`、`D-13`、纯 C `120Hz` pacer、帧步器 |
| `M2.8` (`WP-B7`) | `7.0–10.5` | `dw8_level_watch` + `g_wd_exempt_cap_ns[8]`、COM slab、VFS 退出、`steam_dlc_table` |
| `M2.9` (`WP-B8`) | `4.0–5.0` | 双端 `libFAudio.a` 重编+`strings` 守卫、动态设备表、BS.1770 `4×`、`SetRate`、FMV `ΔE2000` |
| `M2.10` (`WP-B9`) | `8.0–10.0` | 单死区、圆角、5 图元表+256 缓存、`dw8_sched` 双马达、`last-wins`、`nativeSurfaceResized` |
| `M2.11`（总签核） | `4.0–5.0` | 权威 prewarm 重采、双波 6 并发矩阵、`DW8_REGEN_PGO=1`+`m164b` 刷新、双 APK 门禁 |
| **Core+Rescoped 合计** | **`65.5–85.5` 人日** | **含 ~12% 缓冲约 `75–92` 人日**：单人 **`~12–15 周`**；**4 泳道并行约 `~5.5–6.5 周`** |

---

## 7. 风险登记册（`R-B01`..`R-B10`）与跨阶段交接明细

### 7.1 风险登记册与 `Re-plan` 触发阈值

| ID | 高风险事项 | 影响 | 缓解策略 | 触发 `Re-plan` 硬条件 |
| :-: | :--- | :-: | :--- | :--- |
| **`R-B01`** | 重 lift 致分块漂移或非目标函数意外变动 | 高 | Pass-1 IR 指令估算确定性装箱；`M2.5` `--allow-wrapper 0x00515A60` 验 `25,899` 函数全等 | 出现豁免项外的任何函数体或符号集差异 |
| **`R-B02`** | 部分 3D 场景绕过 `L_00515A60` / `L_00515AF0` | 高 | `M2.5` 先跑 `S1`–`S5` 探针 + `ctab_upload_matrix` 日志固化夹具 | 核心 3D 通道未命中两入口 → 补挂入口或用 `80 B` PC 备选 |
| **`R-B03`** | `420 MiB` 大块扫描命中大量伪魔数或撑爆 `.dw8spv` | 中 | SM3 结构校验 + `spirv-val` 过滤，记 `false_positives_rejected` | 有效着色器暴增 `>5×` 或 APK 增量超 `25 MiB` |
| **`R-B04`** | Lavapipe 与 Adreno 840 多线程管线编译行为差异 | 中 | 每 worker 私有 `VkPipelineCache`；留 `DW8_PSO_PARALLEL_THREADS=1` | VVL 线程安全报错或 `Gate-HW0` 首启死锁/崩溃 |
| **`R-B05`** | `"D8V2"` `depth_stencil_key[6..22]` 双面模板位致学习配方膨胀 | 低 | `TWOSIDEDSTENCILMODE=0` 时置 `0` 折叠；静态笛卡尔扩展已移 Stretch | 学习配方膨胀 `>4×` → 改走 `VK_DYNAMIC_STATE_STENCIL_OP` |
| **`R-B06`** | `0x00AB9A90` 其余写点（`006316A1`）与动态步进冲突 | 中 | `D-17` 默认 `DW8_FRAME_STEP_GOV=0`；严护 `AB9A90==2 && ABBAB8!=2` | 检出竞争风险 → 永久禁写 `0x00AB9A90`，仅留呈现节流 |
| **`R-B07`** | 双按 L2+R2 时 `last-wins` 个别蓄力手感不顺 | 低 | 数字键 `btns[10]/[11]` 独立；留 `DW8_TRIGGER_MODE=cancel` | 冲突明显 → 改在客体 Profile 表重绑按钮 `10/11` |
| **`R-B08`** | 扩量 DLC 着色器首现复杂 `CALL`/`LOOP` 触发边界 | 中 | `WP-B2a` 对 `CALL`/相对寻址保守升 FP32 并全量过 `--spirv-val` | 扩量语料出现 `spirv-val` 失败或 `OpTypeFloat 16 > 0` |
| **`R-B09`** | ThinLTO 链接占比过高挤压 TU 装箱总提速比 | 低 | `M2.0` 分项采集 `COMPILE_MS` 与 `LINK_MS` | 链接占比 `>70%` → 启用 `--thinlto-cache-dir` 并分项考核 |
| **`R-B10`** | 新增源文件漏写 `host_pc/modules.d/m*.sh`、`PGO_*` 或 `SRC_FILES` | 高 | §4 三方对照表 + `M2.0` 三方对称差门禁自动拦截 | 门禁检出未同步源文件时禁止合入当前里程碑 |

### 7.2 向 Phase C 与 Phase D（`Gate-HW0`）交接清单

- **移交 Phase C**：① `S2`/`S4` `nav_warnings` 由文字钩子机器人清零（`NAV_FAIL == 0`）；② 10 连战 RSS 斜率 **`<= 0.5 MiB/场`**、稳态 `<= 3.20 GiB`；③ `DW8_DETERMINISTIC=1` 下 2P 分屏/赤壁/樊城相对在线 DXVK Oracle **`SSIM >= 0.985` / `PSNR >= 35.0 dB`**；④ `~280` 场景充实 `user_learned.dw8vk`。
- **移交 Phase D（`Gate-HW0` 首接 `TB323FU`）**：① `DW8_AUDIO_QUANTUM` **`480` vs `192`** 真机 A/B；② `preferredDisplayModeId` vs `setFrameRate` 及 pacer `P99 < 17.5 ms` A/B；③ **Eco `60 Hz` vs Balanced `120 Hz 2:1` + `DRS 2`** 真实放电 `< 7.0 W` 与温升（`<36°C / <40°C`）签核；④ `AThermal` 与电池微安校准；⑤ Adreno 840 8 核首启预编 **`< 3.0 s`**、原生 BC1–5 带宽与双马达手感确认。

---

## 8. 冷启动红队审阅处置台账（`RT-01`..`RT-12` 全量闭环记录）

全新空白上下文 `Gemini Neon (High)` 红队审阅检出的 **12 条**实证问题（`5 BLOCKER + 4 HIGH + 2 MEDIUM + 1 LOW`）已 100% 采纳落盘：

| ID | 级别 | 红队实证问题摘要 | v1.0 定稿处置与落点 |
| :-: | :-: | :--- | :--- |
| **`RT-01`** | BLOCKER | `hfsort+` 未经 NDK 28 实证；`functions` 无 `.cold` 会卡死 Gate 7 与 `run_phase_a_all_gates.py`；重分块后旧 `m164b` 失配 | 沿用 `--reorder-functions=cdsort`；`meta.json` 写 `bolt_mode`，`functions` 验 2 热符号；`M2.1` & `M2.11` 重跑 `run_arm64_qemu_test.sh` 刷新 `m164b`（清单 `M2.1`/`M2.11`、§3.2） |
| **`RT-02`** | BLOCKER | 升 `.dw8spv v3` 写 `uuid` 违背 `AGENTS.md` §3 格式冻结红线，且原附录误写魔数为 `'D8SP'` | 冻结 `.dw8spv v2`（`0x56505338` `"8SPV"`，`16B`+`64B`），复用 `options_hash32` 双键查表/合并；六维指纹严限 `M2.4` `.cache`/`.cache.meta`（清单 §1/`M2.2`/`M2.4`、§3.3/§3.4） |
| **`RT-03`** | BLOCKER | `host_pc/modules.d/m1..m4.sh` 硬编码源表未入守卫；`m3.sh:17-20` 漏 `sm3_ir.cpp`/`sm3_spv_emit.h` mtime | 升级为 `cmake/m1..m4 ↔ host_pc/modules.d/m1..m4.sh ↔ build_apk.sh(PGO_*)` 三方守卫；`M2.2` 修 `m3.sh:17-20` mtime（清单 §1/§3/`M2.0`/`M2.2`、§3.1/§3.3/§4） |
| **`RT-04`** | BLOCKER | `M2.1` 重分块后 `chunk_010.c` 已变，文本字节装箱会因 wrapper 替换漂移边界 | `M2.1` 改按 Pass-1 IR 指令估算字节确定性装箱；`M2.5` 重跑 `dw8_lift.py` 并以 `--allow-wrapper 0x00515A60` 验 `25,899` 函数全等（清单 `M2.1`/`M2.5`、§3.2/§3.5） |
| **`RT-05`** | BLOCKER | `LD_PRELOAD` 伪造 `VK_GOOGLE_display_timing` 击穿 Lavapipe VVL 与 Phase A `-R --dry-run` 门禁 | 废除伪造 ICD 扩展，改在 `dw8_present_pacer.c`（或 `liby700_sim.a`）用纯 C 虚拟 `120 Hz`（`8.333 ms`）时钟；sim-kit 补丁严守零 hunk 重叠（清单 `M2.0`/`M2.7`、§3.1/§3.7） |
| **`RT-06`** | HIGH | `"D8V3"` 致 `M2.6b→M2.11` 预热断层；`M2.6b` 漏列 `vk_adreno_core.cpp` 异步编码器 | 双面模板 `17 bit` 复用 `PsoKey::depth_stencil_key[6..22]` 保 `64B` `"D8V2"` 100% 兼容；`M2.6b` 补 `vk_adreno_core.cpp`（清单 §1/`M2.6b`/`M2.11`、§3.6） |
| **`RT-07`** | HIGH | `build_host.sh:214` 与 `build_apk.sh:264-265` 已有 `libFAudio.a` 时不重编 | 双端增 `FAudio_platform_sdl2.c -nt libFAudio.a` 触发重编，DoD 补 `strings` 验双份 `libFAudio.a` 含 `DW8_AUDIO_QUANTUM`（清单 `M2.9`、§3.8） |
| **`RT-08`** | HIGH | 原生 BC 未开 `textureCompressionBC` 报 VVL `02537`，且 CPU box mip 与 shadow 字节数不适配 BC | `core.cpp:1330-1340` 探测开启 `textureCompressionBC`，原生 BC 禁 CPU box mip 并按 `4×4` 块算上传（`ops.cpp:3141`）与 shadow（`core.cpp:2876`）（清单 `M2.6a`、§3.6） |
| **`RT-09`** | HIGH | MOPS 正则需防 `setf8`/`setf16` 误杀并同步 `y700-sim-kit` | 锁死 `^[[:space:]]*(cpyf?\|setg?)[pme][a-z0-9]*([[:space:]]\|$)`，双盲测 `setp`/`setpn`/`cpyfpn` + `setf8`，同步 sim-kit（清单 `M2.1`、§3.2） |
| **`RT-10`** | MEDIUM | `M2.6b` `PSNR>=35dB` 缺锚点；`NEW-B13` 真因为 `run_acceptance.sh:42`；3 处热文件漏列 | 锚定离线合成场景+静态 `dxvk_ref_3040x1904.ppm`；纠偏 `NEW-B13`；补 `M2.10` `dw8_sched.c:1661`/`dinput8_shim.c`、`M2.7` `core.cpp:585,3034`、`M2.8` `dw8_crash_handler.c:130`（清单 `M2.0`/`M2.6b..10`） |
| **`RT-11`** | MEDIUM | 4 处上游 GAP 子项静默遗漏（`P2-04`、`P1-10` 6 处回退、`P2-11` KOVS、`P1-25` `0x00ABBA78`） | `M2.6b` DoD 补 `GetViewport`/`GetScissorRect`/`IBUFFER vtbl` 与 6 处 `1920×1200` 收口；§2 Stretch 归档 `110` `B*.bin` KOVS 与 `0x00ABBA78`（清单 §2/`M2.6b`、§3.6） |
| **`RT-12`** | LOW | `gen_pso_recipes.py` 静态笛卡尔易膨胀首启 PSO 并虚增 `M2.4` 工时 | `gen_pso_recipes.py` 移入 Stretch；`M2.4` 工时由 `8–10 d` 减至 `6–7 d`，总工期同步扣减 `2–3 d`（清单 §2/`M2.4`、§6） |
