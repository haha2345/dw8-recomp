# 联想拯救者 Y700 第五代（TB323FU）《真·三国无双 7 with 猛将传》Phase A 止血与可信观测详细实施方案与里程碑

> **文档状态**：定版待执行（Implementation-Ready Specification v1.0）
> **目标平台**：Lenovo Legion Y700 Gen 5（`TB323FU` / Snapdragon 8 Elite Gen 5 / Adreno 840 / `3040×1904` 16:10 120Hz / Android 16 `targetSdk=36`）
> **关联基线**：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md)
> **验证边界（`D-08` 锁定）**：Phase A 全周期 **100% 零真机依赖**，所有退出门禁均由 **Host 单元测试（ASan/UBSan/TSan）+ Lavapipe VVL 严格校验 + RTX 4090 `dzn` 图像质量回归 + Android NDK ARM64 交叉编译与 `llvm-nm` 符号门禁** 构成闭环。
> **决策溯源**：全部设计细节均按最终裁决修订稿固化（`WP-A1`/`WP-A2` 以 `#41` 为准；`WP-A3a`/`WP-A3b`/`D-07`/`WP-A4` 以 `#42` 与 `#45` 为准；`y700-sim-kit`/`D-01`/`WP-A5a`/`WP-A5b` 以 `#46` 为准）。

---

## 第 1 章：全局产品与架构决策定版基线（`D-01`–`D-08`）与全周期路线图重排

本章锁定全项目 8 项已拍板决策（`D-01` 至 `D-08`），并依据 `D-08` 重排项目全周期里程碑拓扑，明确 Phase A 作为「止血与可信观测」阶段的硬性进入与退出契约。

### 1.1 已锁定全局决策基线表（`D-01`–`D-08`）

| 决策编号 | 拍板结论 | 量化规格与架构约束 | 对 Phase A 的直接影响 |
| :--- | :--- | :--- | :--- |
| **`D-01`** | **Option B（全量 `25.37 GiB` 资产）** | 必须包含 `DW8/RES/` 下全部 **47 个 `H*.bin` 高清过场动画**（`H00000.bin`–`H00047.bin`，不含不存在的 `H00035.bin`，合计 `5,582,332,871 B` / `5,323.73 MiB`）与 `DW8_RP6_Test/DW8/` 下全部 **4 个 DLC 归档**（`DW8_DLC_00.dpk`–`DW8_DLC_03.dpk`，合计 `12,240,948,416 B`）。严禁在 Release 或 Phase A 门禁中回退到 SD 动画。 | 新建零拷贝 `DW8_Canonical/` 目录并强制执行 `tools/sim/check_dw8_assets.py` 硬失败预检门禁（退出码 `2`）。 |
| **`D-02`** | **Option A（默认 `16:10 Hor+`）** | 在 Phase B 完成 `InvViewProj` 投影矩阵修复后，默认启用 `3040×1904` 原生 `16:10 Hor+` 扩展视野，同时保留 `16:9` 左右黑边（pillarbox）切换开关供竞技或老玩家选用。 | Phase A 在 `WP-A2` 中固化 3D 与 2D UI 视口/裁剪分离及 `MainActivity.kt:1930` 文案一致性，确保默认 `3040×1904` 原生路径干净无裁剪。 |
| **`D-03`** | **Option A（阴影分辨率双档策略）** | 电池供电默认 `2048×2048` 阴影贴图 + PCF 滤波；插线旁路供电（AC-Bypass）自动升档至 `4096×4096`。 | Phase A 仅保持现有阴影资源在 DRS `0..4` 切换与 `depth_copy_img` 重建时不崩溃、无 VUID 错误，不提前引入 `4096` 功耗变更。 |
| **`D-04`** | **Option A（帧率与插帧策略）** | 默认锁定 `60 FPS`（`120 Hz` 面板 `2:1` 节拍同步，降低功耗与抖动）；实验性 `120 FPS` 相机插帧仅在 AC-Bypass 模式下允许 opt-in 开启。 | Phase A 保持 `60 FPS` 节拍与遥测口径不变，并在 `MainActivity.kt:1930` 中如实反映 `120Hz 2:1 锁 60 FPS`。 |
| **`D-05`** | **Option A（统一版本与 Release 签名）** | 全链路统一版本号 `1.0.0-y700`；Release 构建强制校验外部环境变量 `DW8_KEYSTORE_PATH`，禁止使用调试密钥兜底。 | Phase A 在 `build_apk.sh` 阶段新增 `llvm-nm` Kotlin/JNI 导出符号门禁，为后续 `1.0.0-y700` 签名打包奠定确定性校验基础。 |
| **`D-06`** | **Option A（保留桌面 DXVK 预言机）** | 保留桌面端 `DW8_ENABLE_DXVK_NATIVE` 作为 L1 图像质量 PSNR Oracle（目标 `>= 35.0 dB`）；清理历史遗留的过期缓存 `pso_manifest_0x06803003.dw8vk`。 | Phase A `WP-A2` 在 RTX 4090 `dzn` 上强制执行 `DRS 0->1->2->3->4->0` 相对 0 档参考帧 `PSNR >= 35.0 dB` 与白像素增量 `< 0.1%` 门禁。 |
| **`D-07`** | **GameSir X5 Lite（盖世小鸡 X5 Lite）** | 锁定主测试外设型号（USB `VID:PID = 0x3537:0x1116`），完整兼容 Android HID / Switch / G-Touch 模式检测、霍尔摇杆、薄膜数字扳机与模拟变体探测、`M+A` 2 秒 ABXY 互换及机身马达回退，并文档化双 USB-C 旁路充电拓扑。 | Phase A 在 `WP-A3` 中固化硬件档案常量与接口预留契约，不改动 `resolvePadSlot` 既有稳定路径，避免引入回归。 |
| **`D-08`** | **真机介入时机后置** | **物理 Y700 第五代平板仅在 Phase B 与 Phase C 全部仿真闭环后、Phase D 启动前首次接入**（即 `Gate-HW0`）。 | **Phase A 所有任务（`M1.0`–`M1.6`）必须具备 100% 确定性的仿真/宿主机与 NDK 交叉编译退出门禁**，不得存在“待真机验证”的阻塞项。 |

> [!IMPORTANT]
> **关于 `D-08` 门禁纪律**：在 `Gate-HW0` 之前，任何提交若声称“代码已写好但需等真机才能测”，均视为不符合 Phase A 退出标准。每一项 P0 缺陷必须在宿主机单测、Lavapipe VVL、RTX 4090 `dzn` 或 NDK 交叉编译阶段给出可复现的硬证据。

### 1.2 全周期路线图重排（`D-08` 拓扑图与 `Gate-HW0`）

```mermaid
flowchart LR
    PA["Phase A: 止血与可信观测 (100% 仿真/Host + NDK)"]
    PBC["Phase B & C: 视觉/操控/性能/SGSR2 双RT (100% 仿真闭环)"]
    HW0["Gate-HW0: 首次 Y700 Gen 5 真机接入与基线标定"]
    PD["Phase D: 全量 25.37 GiB 内容遍历与 DLC/47 HD FMV 验收"]
    PE["Phase E: Beyond-PC 增强特性与最终 L3 商业上线签核"]

    PA --> PBC
    PBC --> HW0
    HW0 --> PD
    PD --> PE
```

`Gate-HW0`（首次真机点火闸门）在 Phase B & C 结束后执行，必须同时满足以下前置条件才允许开启：

1. Phase A 全部里程碑 `M1.0`–`M1.6` 签核通过，且无未闭环的 P0 缺陷（`GAP-P0-01` 至 `GAP-P0-07` 与 `GAP-P2-15` 全部清零）。
2. `DW8_Canonical/` 全量 `25.37 GiB` 资产通过 `check_dw8_assets.py` 校验（含 47 个 `H*.bin` 与 4 个 `.dpk`）。
3. Phase B（`16:10 Hor+`、`GameSir X5 Lite` 字形与死区、UI/设置完善）与 Phase C（双 RT 时域 SGSR2、着色器与调度优化、热策略）在 Lavapipe VVL 与 RTX 4090 `dzn` 上达成 `vuid == 0`、`sim_viol == 0`、`PSNR >= 35.0 dB`。
4. APK 构建脚本 `build_apk.sh` 通过 `check_arm64_isa.sh`、`llvm-nm` Kotlin/JNI 符号匹配检查及 `D-05` 外部 `DW8_KEYSTORE_PATH` 校验。

---

## 第 2 章：Phase A 止血与可信观测总览、文件改动边界矩阵与「零真机依赖」验证原则

Phase A 聚焦五大工程工作包（`WP-A1` 至 `WP-A5`），旨在在不破坏现有可运行基线与提升后客机代码的前提下，彻底止住渲染碰撞、表面生命周期 UAF、音频合规缺失、非原子落盘损坏与遥测失真五大出血点。

### 2.1 工作包与缺陷编号映射总表

| 工作包 | 覆盖缺陷 / 决策 | 核心工程目标 | 核心验证方式（零真机） |
| :--- | :--- | :--- | :--- |
| **前置与门禁** | `D-01` (`Option B`)、`y700-sim-kit` 兼容 | 零拷贝装配 `DW8_Canonical/`、修复/隔离 `liby700_preload.so` 并发陷阱、对齐 `y700_compare_and_calibrate.py` | `check_dw8_assets.py`、`test_y700_preload_coexist` |
| **`WP-A1`** | `GAP-P0-01` | 将 `glyph_spr` 移出 D3D9 32B 客机头 `+0x1C`，引入 `g_glyph_tags[4096]` 侧表与 `g_vtbl_texture` 双重守卫 | `host_pc/smoke_test.c` 新增 `test_d3d9_com_header_no_glyph_collision()` |
| **`WP-A2`** | `GAP-P0-02`、`RC-03`、`RC-07`、`D-06` | 统一 `resolve_scene_to_composite` 双路径、剥离错误深度附件与 `OpTypeFloat 16`、上线 `SPATIAL_CR_CAS` 与 DRS `0..4` | Lavapipe VVL (`VUID==0`) + RTX 4090 `dzn` (`PSNR >= 35.0 dB`、白像素增量 `< 0.1%`) |
| **`WP-A3`** | `GAP-P0-03`、`GAP-P0-04`、`D-07` | 实现 `ANativeWindow` 引用计数租约与有界 15 ms UI 等待；落地 `AudioFocus`/`NOISY` 复合状态机与 `-12 dB` 闪避；固化小鸡 X5 Lite 接口常量 | Host TSan+ASan 1,000 次表面抖动压测 + WAV 包络测试 + `llvm-nm` JNI 门禁 |
| **`WP-A4`** | `GAP-P0-07` | 建立 `atomic_file.h/.c` 与 `AtomicFileUtil.kt` 五步原子落盘与单 fd 无撕裂 `.bak` 自愈恢复层 | Host 1..5 步故障注入 + `SIGKILL` 子进程 + 8 线程并发写风暴 + 校验器自愈单测 |
| **`WP-A5`** | `GAP-P0-05`、`GAP-P0-06`、`GAP-P2-15` | 修复遥测正则与假回退、物理隔离 Wave 1/2 目录、固化 `_vcomp_fork==0` 根因结论、上线持久态客机内存状态探针 MVP | `test_phase_a_gates.py` 真实日志回放与合成变异硬失败单测 |

### 2.2 严格文件改动边界矩阵（Modify vs Read-Only）

下表严格界定 Phase A 允许修改、新建及绝对禁止修改的文件清单，防止范围蔓延或意外破坏反编译产物。

| 分类 | 文件路径 | 状态 | 改动职责与约束 |
| :--- | :--- | :--- | :--- |
| **修改** | [d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c) | 允许 | `WP-A1` 侧表 `g_glyph_tags[4096]`、`+0x1C` 守卫与 `g_sc.epoch` 失效；`WP-A5b` 导出 3 行 `dw8_d3d9_get_last_frame_draws()` |
| **修改** | [smoke_test.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/smoke_test.c) | 允许 | `WP-A1` 新增 `test_d3d9_com_header_no_glyph_collision()` |
| **修改** | [sm3_spv_emit.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.h) | 允许 | `WP-A2` 新增 `DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS = 14`，保留 `10`/`11` 枚举占位 |
| **修改** | [sm3_spv_emit.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.cpp) | 允许 | `WP-A2` 新增纯 FP32 5-tap Catmull-Rom + 抗振铃 + 轻度 CAS 着色器实现 |
| **修改** | [vk_adreno_backend.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_backend.h) | 允许 | `WP-A2` 增加 `drs_level`；保持 `sgsr2_active = 0` 语义 |
| **修改** | [vk_adreno_internal.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_internal.h) | 允许 | `WP-A2` `TextureObj` 增加 `depth_copy_w`/`depth_copy_h`；`WP-A3a` 增加 `surface_gen`/`surface_win_lease` |
| **修改** | [vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp) | 允许 | `WP-A2` 修复 `drs_changed`、温控 DRS 覆盖与 `0..4` 偶数表；`WP-A3a` 租约获取与销毁 `b.surface`；`WP-A4` 预热缓存原子写 |
| **修改** | [vk_adreno_ops.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp) | 允许 | `WP-A2` 统一 `resolve_scene_to_composite` 双路径、去深度附件、`depth_format=UNDEFINED`、`composite_touched_this_frame=1`、`active_depth_target` UI 守卫；`WP-A3a` 锁外租约与 `01266` 串行 |
| **修改** | [jni_bridge.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp) | 允许 | `WP-A3a` 租约 API、有界 15 ms UI 等待、gen 守卫延迟回收队列、音频锁外调用与去重；`WP-A3b` `nativeSetAudioFocusState`；`WP-A4` `dw8_config.ini` 原子写 |
| **修改** | [faudio_backend.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.h) | 允许 | `WP-A3b` 导出 `g_pause_reasons` 宏、`dw8_audio_focus_mode_t` 与复合 API |
| **修改** | [faudio_backend.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.c) | 允许 | `WP-A3b` 复合位掩码、原子 `duck_pos`/`duck_target`、`duck_steady_unity` 快路径与 15 ms `-12 dB` 余弦闪避 |
| **修改** | [MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt) | 允许 | `WP-A2` `:1930` 参数文案纠偏；`WP-A3b` `AudioFocusRequest`、`ACTION_AUDIO_BECOMING_NOISY`、`noisyResumeBanner`；`WP-A4` 预热与存档导入原子写；`D-07` 小鸡 X5 Lite 常量表 |
| **修改** | [TouchControlConfig.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/TouchControlConfig.kt) | 允许 | `WP-A4` 触控布局 JSON 改为 `AtomicFileUtil.writeAtomic()` 与 `.bak` 回退 |
| **修改** | [kernel32_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/kernel32_shim.c) | 允许 | `WP-A4` `save.dat` 与 `inputmap*.dat` 接入 `atomic_file` 与校验器自愈 |
| **修改** | [misc_win32_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/misc_win32_shim.c) | 允许 | `WP-A4` `dw8_config.ini` 接入 `atomic_file` 与 `.bak` 恢复 |
| **修改** | [steam_api_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/steam_api_shim.c) | 允许 | `WP-A4` `dw8_achievements.ini` 补齐唯一 `.tmp`、`.bak` 轮转与 `fsync_parent_dir` |
| **修改** | [dshow_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/video/dshow_shim.c) | 允许 | `WP-A5b` 导出 3 行 `dw8_dshow_is_playing()` 供状态探针调用 |
| **修改** | [vcomp_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vcomp/vcomp_shim.c) | 允许 | `WP-A5b` 增加独立 `[vcomp] KTGL:` 日志行与虚表守卫 `DW8_KTGL_FORCE_OMP=1` 实验开关 |
| **修改** | [dinput8_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/input/dinput8_shim.c) | 允许 | `WP-A5b` 在 `dw8_input_script_tick()` 内挂接状态探针 MVP 与 `--state-script` 规则执行器 |
| **修改** | [CMakeLists.txt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/CMakeLists.txt)、[CMakeLists.txt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt)、[build_apk.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh) | 允许 | `WP-A4` 注册 `atomic_file.c`（含 `PGO_C_SRCS`）；`WP-A3b` 在 `build_apk.sh` 插入 `llvm-nm` Kotlin/JNI 符号门禁 |
| **修改** | [audit_sim_quality.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/audit_sim_quality.py)、[run_y700_parallel_matrix.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_parallel_matrix.py) | 允许 | `WP-A5a`/`WP-A5b` 精确正则、消除假回退、单一权威裁决、`13 类 / 41 子场景` 动态统计、Wave 1/2 目录隔离、调用 `check_dw8_assets.py` |
| **新建** | `runtime/win32/atomic_file.h`、`runtime/win32/atomic_file.c`、`android/app/src/main/java/com/dw8recomp/AtomicFileUtil.kt` | 新增 | `WP-A4` 跨平台五步原子写与 `.bak` 自愈基础设施 |
| **新建** | `tools/sim/check_dw8_assets.py`、`tools/sim/test_phase_a_gates.py` | 新增 | `D-01` 资产硬失败门禁与 `WP-A5` 离线单测套件 |
| **新建** | `tests/host_surface_lease_test.cpp`、`tests/host_audio_focus_test.c`、`tests/host_atomic_file_test.c` | 新增 | `WP-A3a`/`WP-A3b`/`WP-A4` 宿主机确定性压测与故障注入测试 |
| **新建** | `DW8_Canonical/`（符号链接目录树） | 新增 | `D-01` 零拷贝全量 `25.37 GiB` 资产挂载入口 |
| **禁止改动** | `generated/chunks/*.c`（含 [dw8_chunk_000.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_000.c)、[dw8_chunk_007.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_007.c)、[dw8_chunk_011.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_011.c)、[dw8_chunk_016.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_016.c)、[dw8_chunk_075.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_075.c)） | **严禁** | 反编译生成的客机逻辑保持只读，所有修复均在 `runtime/` 垫片与探针层完成 |
| **禁止改动** | `shaders_v1.dw8spv`（现有二进制预热资产格式与内容） | **严禁** | 仅允许在 `WP-A4` 中将其**保存路径**接入原子写，不修改其格式 magic（`0x56505338`） |
| **暂不动（待拍板）** | `/home/xx/workspace/y700-sim-kit/` 未授权公共接口文件 | **冻结** | 仅记录缺陷与对齐清单（见第 3 章），待跨仓协调后与 `dw8-recomp` 同步合入 |
| **暂不动（P1 延后）** | [archive_vfs.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/archive_vfs.c) | **延后** | `:1976` `rename(tmp_file, dst_file)` 缺 `fsync_parent_dir`，记录为 P1 后续跟进，不纳入 Phase A 关键路径 |

> [!WARNING]
> **红线提示**：Phase A 禁止触碰 [y700_glyphs.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/y700_glyphs.c) 的哈希识别表、禁止改动 `generated/chunks/` 下任何 C 文件，也禁止删除 `SM3` 预留枚举 `DW8_VK_BUILTIN_FS_SGSR2_CONVERT = 10` 与 `DW8_VK_BUILTIN_FS_SGSR2_UPSCALE = 11`。同时，按 `D-06` 要求清理历史过期文件 `pso_manifest_0x06803003.dw8vk`。

### 2.3 「零真机依赖」验证原则（Four-Pillar Sim-Only Matrix）

1. **内存与并发正确性（Host Sanitizers）**：涉及指针生命周期、线程锁序、原子落盘的代码（`WP-A1`、`WP-A3a`、`WP-A4`），必须在宿主机以 `-fsanitize=address,undefined` 与 `-fsanitize=thread` 运行确定性压测，达成 `0 UAF / 0 data race / 0 lock-order inversion / 0 leak`。
2. **Vulkan 规范与同步正确性（Lavapipe VVL）**：所有渲染管线、动态渲染附件、屏障与描述符改动（`WP-A2`），必须在 WSL2 Lavapipe + `VK_LAYER_KHRONOS_validation` 上遍历 `DW8_VK_ASYNC_ENC=1` 与 `0` 双路径，达成 `vuid_errors == 0`、`sim_violations == 0`。
3. **图像质量与硬件语义回归（RTX 4090 `dzn`）**：使用桌面 GPU `dzn` 后端执行 DRS `0->1->2->3->4->0` 帧捕获对比，量化验证 `PSNR >= 35.0 dB` 与白像素增量 `< 0.1%`（`D-06`）。
4. **Android ABI 与二进制契约（NDK Cross-Compile）**：通过 `tools/android/build_apk.sh` 完成 ARM64 交叉编译、`check_arm64_isa.sh` 检查以及新增的 `llvm-nm` Kotlin/JNI 符号全匹配校验，在没有物理平板的前提下杜绝 `UnsatisfiedLinkError` 与构建断链。

---

## 第 3 章：统一仿真套件 `~/workspace/y700-sim-kit` 对接规范与 `25.37 GiB` 全量资产（含 47 个 `H*.bin`）零拷贝挂载门禁

本章明确 `dw8-recomp` 与外部统一仿真套件 `/home/xx/workspace/y700-sim-kit` 的共生边界、`liby700_preload.so` 风险清单、`gta4` 历史崩溃的客观归因，以及 `D-01 = Option B` 的零拷贝目录装配与硬失败预检门禁。

### 3.1 `y700-sim-kit` 执行链路与 `gta4 rc=139` 客观归因

- **执行路径**：`y700-sim-kit/profiles/dw8_y700_matrix.json` 通过 `tools/y700_parallel_runner.py` 拉起 `dw8_host_y700`，注入 `LD_PRELOAD=build/liby700_preload.so`、`VK_ICD_FILENAMES=~/.local/y700_sim_dzn/dzn_icd.json`（回退 `~/.local/dw8_dzn_rtx4090/dzn_icd.json`）、`Y700_SIM=1`、`DW8_Y700_SIM=1` 及 `Y700_SIM_ALLOWLIST=device_profile/y700_vk_allowlist.txt`。
- **ELF 符号零冲突确认**：[y700_sim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/sim/y700_sim.c) 导出 `dw8_y700_sim_*` 前缀符号；`liby700_preload.so` 导出 `y700_sim_*` 前缀符号。头文件别名 `dw8_y700_sim_* -> y700_sim_*` 仅在直接编译包含 `y700-sim-kit/include/y700_sim.h` 时生效，因此链接层面不存在重名冲突。
- **`gta4_host_y700` `rc=139`（`SIGSEGV`）客观归因**：依据 `sim_runs/gta4_wsl2_sim_latest/sim_run_summary.json` 证据，全部 5 次 `WSL2_DZN_HW_GPU` 运行均以 `rc=139` 退出，而同一二进制在 `vvl_strict_audit`（Lavapipe）下返回 `rc=0`。`y700_bench_iv.log` 调用栈明确显示崩溃发生于 **`libvulkan_dzn.so`（偏移 `+0x84678` / `+0x868e6`）**，调用来源为 `gta4::vk::VkAdrenoContext::build_pipeline_internal <- prewarm_builtin_helper_psos`，**并非由 `liby700_preload.so` 引发**。

> [!NOTE]
> `dzn` 后端当前对外暴露的 Vulkan API 版本为 **`1.2.363`**（而非 `1.4`）。因此任何新管线或预热着色器在 `dzn` 上运行前，必须先通过 Lavapipe VVL 严格校验，避免触发 `dzn` 在管线编译阶段的驱动缺陷。

### 3.2 `liby700_preload.so` 共存风险与修复契约清单

| 风险项 | 源码位置 | 客观现象与危害 | Phase A 对接 / 修复契约 |
| :--- | :--- | :--- | :--- |
| **并发 `dlsym` 无锁覆写** | `y700_preload.c:120-122, 206-214, 366-374` | `dw8_host_y700` 在 [vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L301-L308) 调用 `dlopen("libvulkan.so.1")` 与 `dlsym("vkGetInstanceProcAddr")`。`y700_preload.c` 无锁覆写全局 `g_real_gipa`、`g_real_enum_dev_exts`、`g_real_create_dev`，多线程下存在覆写与自递归风险。 | 使用 `pthread_mutex_t` 保护；`g_real_gipa` 仅在首次非 NULL 加载器查询时捕获，且禁止被 `wrapped_vkGetInstanceProcAddr` 覆写。 |
| **双份 allowlist 与 `SIGABRT`** | `y700_preload.c:185-197` 与 [y700_sim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/sim/y700_sim.c) | 两者各自维护独立的 `g_allow_exts`、`g_violation_count`、`g_sim_mtx`。`wrapped_vkCreateDevice` 未设 `Y700_SIM_NO_ABORT=1` 时遇违规直接 `abort()`（`rc=134`）。经核验，[vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L1147-L1157) 全部 9 个候选扩展（`VK_KHR_swapchain`、`VK_KHR_dynamic_rendering`、`VK_KHR_dynamic_rendering_local_read`、`VK_KHR_synchronization2`、`VK_KHR_timeline_semaphore`、`VK_KHR_maintenance5`、`VK_QCOM_tile_memory_heap`、`VK_EXT_fragment_density_map`、`VK_GOOGLE_display_timing`）均位于 `k_builtin_allow_183` 且不在 `k_builtin_block_9`。 | 统一以 `device_profile/y700_vk_allowlist.txt` 为唯一源，测试默认关闭 `Y700_SIM_NO_ABORT` 以确保违规即硬失败。 |
| **`sysfs` 返回值与 TB323FU 陷阱缺失** | `y700-sim-kit/src/y700_sim.c:683` 与 [y700_sim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/sim/y700_sim.c#L780-L810) | kit 模拟 `policy0/policy6`、`cpuN/online`、`cluster_cpus_list`、`core_ctl/active_cpus`、`battery/capacity`（返回 `0 / -1(PASSTHROUGH) / -2(ENOENT) / -3(EACCES)`），但**缺失** TB323FU 特有陷阱：`thermal_zone59` socd=`40`、`76` ibat=`477`、`62/68/71/80/82/84` bcl=`0`、`56/58`=`105000`、`98`=`64767`、`24..27`、`36..46`。[dw8_sched.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/sched/dw8_sched.c)、[dw8_telemetry.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/sched/dw8_telemetry.c)、[vcomp_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vcomp/vcomp_shim.c) 均先调 `dw8_y700_sim_read_sysfs()`，返回 `-1` 再回退 `fopen()`。 | 将两套 `sysfs` 表合并为严格超集；保留 `Y700_PRELOAD_DISABLE=1` 应急旁路；`openat`/`fopen` 遇到含 `'w'` / `O_CREAT` 或非绝对路径相对 `dirfd` 时原样透传。 |
| **过时 DW8 Profile** | `profiles/dw8_y700_matrix.json` | `default_game_dir` 仍指向仅有 `0` 个 `H*.bin` 的 `DW8_RP6_Test/DW8`；缺失 Wave 1->合并->Wave 2 环境变量（`DW8_VK_PREWARM_DIR`/`DW8_VK_SAVE_PREWARM_DIR`）、缺失 `DW8_AUDIO_DUMP_WAV`，且每个分片仅导出 1 张 `dump_frame`（丢弃 `fmv_decode`、`main_menu`、`officer_select`、`cutscene_pre`、`freemode_menu`、`ambition_menu`、`challenge_menu`）。 | 默认目录切换至 `DW8_Canonical/`，补齐双波次预热与音频 WAV 抓取，扩充关键画面抓帧点。 |
| **遥测解析正则同步失效** | `tools/y700_compare_and_calibrate.py:289-297` | 内置旧版 `RE_DW8_VK` 正则缺失 `depth_dc`、`dram_saved_mb`、`fdm`、`cpu_only` 字段，与 [audit_sim_quality.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/audit_sim_quality.py#L508-L526) 存在完全相同的解析断层。 | 与第 8 章 `RE_VK_FRAME` / `RE_HOST_METRICS` 同步锁死升级，保证跨工具统计结果一致。 |

**共生 CLI 与环境变量契约**：`dw8_host_y700` 必须统一支持 `--writable-dir`、`--max-frames`、`--input-script`、`--state-script`（新增）、`--dump-frame [N] out.ppm` 以及位置参数 `<game-dir>`；同时识别 `DW8_Y700_SIM*`（独立运行）与 `Y700_SIM*`（套件运行）双前缀环境变量，并在两条路径上原样输出 `[vk_adreno] Frame #<N> telemetry:`、`[d3d9] Stats:`、`[vcomp] Stats:`、`[faudio] Stats:` 与 `[y700_host_metrics]`。

### 3.3 `D-01 = Option B` 磁盘清点与零拷贝 `DW8_Canonical/` 装配规范

经实盘哈希与字节级清点（根目录 `d:\BaiduNetdiskDownload\wushuang7\`）：

| 资产组件 | `DW8/` 状态 | `DW8_RP6_Test/DW8/` 状态 | SHA-256 / 精确字节数（`D-01` 基准） | `DW8_Canonical/` 来源 |
| :--- | :--- | :--- | :--- | :--- |
| [Launch.exe](file:///d:/BaiduNetdiskDownload/wushuang7/DW8/Launch.exe) | 存在 | 存在（相同） | `236FF7B708A6CAB55ABA4A3EC4617E44BBD8B85AF7C81F7215A5ACA3F56AA182`（`7,347,648 B`） | `DW8/Launch.exe` |
| [LINKDATA.IDX](file:///d:/BaiduNetdiskDownload/wushuang7/DW8/LINKDATA.IDX) | 存在 | 存在（相同） | `5B08F8AD2694040912342C7246EE54EB585A0D959A931F68D41E76C2BB4CDBF1`（`1,306,464 B`） | `DW8/LINKDATA.IDX` |
| `LINKDATA0.BIN` | 存在 | 存在（相同） | `2,030,114,304 B` | `DW8/LINKDATA0.BIN` |
| `LINKDATA1.BIN` | 存在 | 存在（相同） | `2,040,569,344 B` | `DW8/LINKDATA1.BIN` |
| `LINKDATA2.BIN` | 存在 | 存在（相同） | `1,823,848,192 B` | `DW8/LINKDATA2.BIN` |
| `LINKDATA3.BIN` | 存在 | 存在（相同） | `1,243,733,760 B` | `DW8/LINKDATA3.BIN` |
| `RES/`（全量） | `10,909` 文件 | 仅 `268` 文件（无独有文件） | 含全部 **47 个 `H*.bin` = `5,582,332,871 B`（`5,323.73 MiB`）** | `DW8/RES/` |
| `RES_EMP/` | `1,463` 文件 | 无 | `1,360,886,227 B` | `DW8/RES_EMP/` |
| `DW8_DLC_00.dpk` | 无 | 存在 | `3,768,513,088 B` | `DW8_RP6_Test/DW8/DW8_DLC_00.dpk` |
| `DW8_DLC_01.dpk` | 无 | 存在 | `3,799,649,920 B` | `DW8_RP6_Test/DW8/DW8_DLC_01.dpk` |
| `DW8_DLC_02.dpk` | 无 | 存在 | `3,799,066,496 B` | `DW8_RP6_Test/DW8/DW8_DLC_02.dpk` |
| `DW8_DLC_03.dpk` | 无 | 存在 | `873,718,912 B` | `DW8_RP6_Test/DW8/DW8_DLC_03.dpk` |
| **DLC 合计** | `0` 个 | **4 个** | **`12,240,948,416 B`** | 零拷贝符号链接挂载 |

**装配与隔离规则**：
1. 在 WSL2 中于 `/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_Canonical`（或原生 ext4 暂存路径 `/home/xx/dw8_assets_complete/`）创建符号链接树。
2. **明确排除** `steamclient*.dll`、`laoquzhang*.dll`、`*.url` 与历史运行日志。
3. `dw8_save/` 必须按次隔离于 `--writable-dir` 内，**禁止**以可写符号链接挂回 `DW8_Canonical/`。
4. 若宿主机不支持符号链接，备用方案为在 [kernel32_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/kernel32_shim.c) 的 `resolve_case_insensitive` 与 `.dpk` 扫描器中增加 `--secondary-res-dir` / `DW8_DLC_DIR` 环境变量支持，实现零磁盘冗余双目录直读。

### 3.4 强制预检门禁脚本 `tools/sim/check_dw8_assets.py` 规范

该脚本必须在 Wave 1 启动前由 [run_y700_parallel_matrix.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_parallel_matrix.py) 与 `y700_parallel_runner.py` 自动调用，任一条件不满足立即 **硬失败退出码 `2`**：

```python
#!/usr/bin/env python3
"""Pre-flight hard-fail gate for D-01 Option B (full 25.37 GiB DW8XLCE dataset)."""
import json
import sys
from pathlib import Path

EXPECTED_CORE_SIZES = {
    "Launch.exe": 7_347_648,
    "LINKDATA.IDX": 1_306_464,
    "LINKDATA0.BIN": 2_030_114_304,
    "LINKDATA1.BIN": 2_040_569_344,
    "LINKDATA2.BIN": 1_823_848_192,
    "LINKDATA3.BIN": 1_243_733_760,
}

EXPECTED_DLC_SIZES = {
    "DW8_DLC_00.dpk": 3_768_513_088,
    "DW8_DLC_01.dpk": 3_799_649_920,
    "DW8_DLC_02.dpk": 3_799_066_496,
    "DW8_DLC_03.dpk": 873_718_912,
}

EXPECTED_HBIN_NAMES = {f"H{i:05d}.bin" for i in range(48) if i != 35}
EXPECTED_HBIN_TOTAL_BYTES = 5_582_332_871
EXPECTED_DLC_TOTAL_BYTES = 12_240_948_416


def verify_assets(game_dir: Path, out_json: Path, allow_sd_fallback: bool = False) -> int:
    errors = []
    if allow_sd_fallback:
        errors.append("FORBIDDEN: --allow-sd-fallback is prohibited under D-01 Option B")

    for name, want_size in EXPECTED_CORE_SIZES.items():
        p = game_dir / name
        if not p.is_file() or p.stat().st_size != want_size:
            got = p.stat().st_size if p.is_file() else -1
            errors.append(f"CORE_MISMATCH {name}: got={got}, expected={want_size}")

    res_dir = game_dir / "RES"
    found_hbin = {}
    if res_dir.is_dir():
        for name in sorted(EXPECTED_HBIN_NAMES):
            hp = res_dir / name
            if hp.is_file() and hp.stat().st_size > 0:
                found_hbin[name] = hp.stat().st_size
    else:
        errors.append("MISSING_DIR RES")

    missing_hbin = sorted(EXPECTED_HBIN_NAMES - set(found_hbin.keys()))
    hbin_total = sum(found_hbin.values())
    if missing_hbin:
        errors.append(f"MISSING_HBIN count={len(missing_hbin)} sample={missing_hbin[:5]}")
    if hbin_total != EXPECTED_HBIN_TOTAL_BYTES:
        errors.append(f"HBIN_TOTAL_MISMATCH got={hbin_total}, expected={EXPECTED_HBIN_TOTAL_BYTES}")

    dlc_total = 0
    for name, want_size in EXPECTED_DLC_SIZES.items():
        dp = game_dir / name
        if not dp.is_file() or dp.stat().st_size != want_size:
            got = dp.stat().st_size if dp.is_file() else -1
            errors.append(f"DLC_MISMATCH {name}: got={got}, expected={want_size}")
        else:
            dlc_total += dp.stat().st_size

    report = {
        "game_dir": str(game_dir),
        "d01_mode": "OPTION_B_COMPLETE_47_HBIN",
        "hbin_count": len(found_hbin),
        "hbin_total_bytes": hbin_total,
        "dlc_count": sum(1 for n in EXPECTED_DLC_SIZES if (game_dir / n).is_file()),
        "dlc_total_bytes": dlc_total,
        "ok": len(errors) == 0,
        "errors": errors,
    }
    out_json.parent.mkdir(parents=True, exist_ok=True)
    out_json.write_text(json.dumps(report, indent=2), encoding="utf-8")
    return 0 if not errors else 2


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print("usage: check_dw8_assets.py <game_dir> <preflight_assets.json>", file=sys.stderr)
        sys.exit(2)
    sys.exit(verify_assets(Path(sys.argv[1]), Path(sys.argv[2]), "--allow-sd-fallback" in sys.argv[3:]))
```

---

## 第 4 章：工作包 WP-A1 — D3D9 `+0x1C` 客机对象头碰撞根除详细设计（`GAP-P0-01`）

### 4.1 完整 32 字节客机 COM 对象头布局全表

所有 D3D9 客机对象均由 [d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L734-L755) 中的 `alloc_d3d_res` 分配：清零全部 32 字节，随后写入 `+0x18 = 1u`（引用计数）和 `+0x1C = 0xFFFFFFFFu`（类型专用辅助字段初值）。

| `DW8_D3D9_KIND_*` / 虚表与分配行 | `+0x00` | `+0x04` | `+0x08` | `+0x0C` | `+0x10` | `+0x14` | `+0x18` | `+0x1C` |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `D3D9` (`g_vtbl_d3d9`, `:4657`) | `vtbl` | `0` | `0` | `1280` | `720` | `22` | `refcnt` | `0xFFFFFFFF`（未使用） |
| `DEVICE` (`g_vtbl_device`, `:4594`) | `vtbl` | `0` | `0` | `w` | `h` | `fmt` | `refcnt` | `0xFFFFFFFF`（未使用） |
| `SURFACE` (`g_vtbl_surface`, `:868,870,1496,1681,2692,2713,2733`) | `vtbl` | `buf`（锁定时） | `bsz` | `w` | `h` | `fmt` | `refcnt` | `parent tex_va`（`tex_GetSurfaceLevel:1500`）；其余/立方体面（`:1681`）为 `0xFFFFFFFF` |
| `TEXTURE` (`g_vtbl_texture`, `:1009,2564`) | `vtbl` | level-0 `buf` | `bsz` | `w` | `h` | `fmt` | `refcnt` | **`glyph_spr`（`-1` 或 `114..160`，严重碰撞源）** |
| `CUBETEXTURE` (`g_vtbl_cubetex`, `:2620`) | `vtbl` | face0/lvl0 `buf` | `bsz` | `edge` | `edge` | `fmt` | `refcnt` | `0xFFFFFFFF`（但会被 `UpdateTexture:2755` 盲拷污染） |
| `VOLTEXTURE` (`g_vtbl_voltex`, `:2591`) | `vtbl` | lvl0 `buf` | `bsz` | `w` | `h` | `fmt` | `refcnt` | **`depth`（`:2592`，当 `depth ∈ [114..160]` 时触发碰撞）** |
| `VOLUME` (`g_vtbl_volume`, `:1969`) | `vtbl` | lvl0 `buf` | `bsz` | `mw` | `mh` | `fmt` | `refcnt` | **`md`（mip 深度，`:1973`）** |
| `VBUFFER` / `IBUFFER` (`g_vtbl_buffer:2650` / `g_vtbl_ibuffer[32]:2671`) | `vtbl` | `buf` | `bsz` | `len` | `eff_off`（`:2094`） | `eff_sz`（`:2095`） | `refcnt` | **锁定 `flags`（`:2096`，解锁重置 `0xFFFFFFFF` 于 `:2121`）** |
| `STATEBLOCK` (`g_vtbl_stateblock`, `:3088,3137`) | `vtbl` | `0` | `0` | `0` | `0` | `0` | `refcnt` | **槽位 `idx+1`（`1..DW8_VK_SB_CAP`，`:3100,3142`）** |
| `QUERY` (`g_vtbl_query`, `:3980`) | `vtbl` | `0` | `0` | `0` | `0` | `0` | `refcnt` | `0xFFFFFFFF`（未使用） |
| `VDECL`/`VSHADER`/`PSHADER` (`g_vtbl_shader`, `:3448,3602,3704`) | `vtbl` | `data` | `bytes` | `bytes` | `elem_cnt`（vdecl）/ `0`（shader） | `2`（vdecl）/ `1`（shader） | `refcnt` | `0xFFFFFFFF`（未使用） |

*附注*：`dw8_d3d9_alloc_guest_obj`（`:768`）将 `DW8_D3D9_KIND_IBUFFER` 映射至 `get_buffer_vtbl()`（16/32 位拆分仅发生在 `dev_CreateIndexBuffer:2671`）；`cube_GetCubeMapSurface:1681` 未建立 `parent` 回指，保持 `s+0x1C = 0xFFFFFFFF`。

### 4.2 全部 22 处 `+0x1C` 读写点审计表（[d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c)）

| 序号 | 行号 | 函数 | 读/写与当前语义 | 风险等级 | Phase A 处置策略 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| 1 | `:753` | `alloc_d3d_res` | W `0xFFFFFFFFu`（初始化） | 安全 | 注释更新为 `/* type-specific aux field */` |
| 2 | `:858` | `vk_resolve_surface_id` | R `parent` | 中 | **加固**：追加 `rd32(surf_va + 0x00u) == g_vtbl_surface` 守卫，防非 Surface VA 误解释 |
| 3 | `:897` | `dw8_d3d9_recycle_guest_obj` | W `0xFFFFFFFFu`（回收清零） | 安全 | 在此之前调用 `d3d9_glyph_tag_scrub(guest_va)` |
| 4 | `:1356` | `surf_UnlockRect` | R `parent` | 安全 | 仅经由 `g_vtbl_surface` 派发 |
| 5 | `:1376` | `surf_GetContainer` | R `parent` | 安全 | 仅经由 `g_vtbl_surface` 派发 |
| 6 | `:1500` | `tex_GetSurfaceLevel` | W `s+0x1C = self` | 安全 | 目标 `s` 为新建 `g_vtbl_surface` |
| 7 | `:1592` | `tex_UnlockRect` | W `spr`（[y700_glyphs.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/y700_glyphs.c#L116)） | **P0 根因(1)** | **迁出 `+0x1C`**：写入 `g_glyph_tags[4096]` 侧表并修正尺寸谓词优先级与 `level == 0u` 守卫 |
| 8–9 | `:1841, :1854` | `stub_write_vol_desc` / `stub_lock_box_fallback` | R `d0`（体积深度） | 安全 | 仅由 `vol_*`/`voltex_*` 调用 |
| 10–11 | `:1967, :1973` | `voltex_GetVolumeLevel` | R `d0`, W `v+0x1C = mip_depth` | 安全 | 体积纹理专属 |
| 12 | `:2009` | `voltex_UnlockBox` | R `d` | 安全 | 体积纹理专属 |
| 13–15 | `:2096, :2114, :2121` | `buf_Lock` / `buf_Unlock` | W/R/重置 `flags` | 安全 | 仅由 `buffer`/`ibuffer*` 虚表派发 |
| 16–17 | `:2219, :2264` | `sb_Capture` / `sb_Apply` | R `idx` | 安全 | 仅由 `stateblock` 虚表派发 |
| 18 | `:2592` | `dev_CreateVolumeTexture` | W `depth` | 安全 | `glyph_spr` 迁出后不再冲突 |
| 19–20 | `:2755, :2756` | `dev_UpdateTexture` | **R/W 盲拷 `src+0x1C -> dst+0x1C`** | **P0 漏洞** | **移除盲拷**：双侧校验 `g_vtbl_texture` 后仅在侧表间复制 `glyph_spr`，且隔离 2D 上传路径 |
| 21–22 | `:3100, :3142` | `dev_CreateStateBlock` / `dev_EndStateBlock` | W `idx+1` | 安全 | 状态块专属 |
| 23* | `:3179` | `dev_SetTexture` | **R 盲读 `tex+0x1C`** | **P0 漏洞** | **改为双重守卫侧表查询**：校验 `g_vtbl_texture` 后调用 `d3d9_glyph_tag_get(tex)` |

*注*：按实际源码逐行引用计共 22 处 `+0x1C` 表达式（`dev_UpdateTexture` 两处合并于 `:2755-2756`，`dev_SetTexture` 为第 22 处；上表展开列出完整语境便于评审逐行核对）。

### 4.3 `g_glyph_tags[4096]` 侧表设计、精确代码改动与边界语义

完全镜像 [d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L1165-L1208) 已验证的 `g_tex_levels[DW8_D3D9_TEX_LEVELS_CAP]` 侧表范式，保持客机 32B COM 头布局 **零 ABI 变更**：

```c
/* Insert immediately after g_tex_levels helpers in runtime/d3d9_bridge/d3d9_shim.c */
#define DW8_D3D9_GLYPH_TAG_CAP 4096u
typedef struct {
    uint32_t tex_va;
    int32_t  spr;
} dw8_d3d9_glyph_tag_t;

static pthread_mutex_t      g_glyph_tag_mtx = PTHREAD_MUTEX_INITIALIZER;
static dw8_d3d9_glyph_tag_t g_glyph_tags[DW8_D3D9_GLYPH_TAG_CAP];
static int                  g_glyph_tag_full_warned = 0;

static int32_t d3d9_glyph_tag_get(uint32_t tex_va) {
    if (tex_va == 0u) return -1;
    int32_t res = -1;
    uint32_t start = (tex_va >> 5) & (DW8_D3D9_GLYPH_TAG_CAP - 1u);
    pthread_mutex_lock(&g_glyph_tag_mtx);
    for (uint32_t i = 0u; i < 64u; ++i) {
        uint32_t idx = (start + i) & (DW8_D3D9_GLYPH_TAG_CAP - 1u);
        if (g_glyph_tags[idx].tex_va == tex_va) {
            res = g_glyph_tags[idx].spr;
            pthread_mutex_unlock(&g_glyph_tag_mtx);
            return res;
        }
    }
    for (uint32_t idx = 0u; idx < DW8_D3D9_GLYPH_TAG_CAP; ++idx) {
        if (g_glyph_tags[idx].tex_va == tex_va) {
            res = g_glyph_tags[idx].spr;
            break;
        }
    }
    pthread_mutex_unlock(&g_glyph_tag_mtx);
    return res;
}

static void d3d9_glyph_tag_scrub(uint32_t tex_va) {
    if (tex_va == 0u) return;
    pthread_mutex_lock(&g_glyph_tag_mtx);
    for (uint32_t idx = 0u; idx < DW8_D3D9_GLYPH_TAG_CAP; ++idx) {
        if (g_glyph_tags[idx].tex_va == tex_va) {
            g_glyph_tags[idx].tex_va = 0u;
            g_glyph_tags[idx].spr = -1;
        }
    }
    pthread_mutex_unlock(&g_glyph_tag_mtx);
}

static void d3d9_glyph_tag_set(uint32_t tex_va, int32_t spr) {
    if (tex_va == 0u) return;
    if (spr < 0) {
        /* Only live Pack-7 matches (~50 textures) occupy slots */
        d3d9_glyph_tag_scrub(tex_va);
        return;
    }
    uint32_t start = (tex_va >> 5) & (DW8_D3D9_GLYPH_TAG_CAP - 1u);
    pthread_mutex_lock(&g_glyph_tag_mtx);
    uint32_t free_idx = DW8_D3D9_GLYPH_TAG_CAP;
    for (uint32_t i = 0u; i < 64u; ++i) {
        uint32_t idx = (start + i) & (DW8_D3D9_GLYPH_TAG_CAP - 1u);
        if (g_glyph_tags[idx].tex_va == tex_va) {
            g_glyph_tags[idx].spr = spr;
            pthread_mutex_unlock(&g_glyph_tag_mtx);
            return;
        }
        if (free_idx == DW8_D3D9_GLYPH_TAG_CAP && g_glyph_tags[idx].tex_va == 0u) {
            free_idx = idx;
        }
    }
    if (free_idx != DW8_D3D9_GLYPH_TAG_CAP) {
        g_glyph_tags[free_idx].tex_va = tex_va;
        g_glyph_tags[free_idx].spr = spr;
        pthread_mutex_unlock(&g_glyph_tag_mtx);
        return;
    }
    /* Secondary linear scan over all 4096 slots before giving up */
    for (uint32_t idx = 0u; idx < DW8_D3D9_GLYPH_TAG_CAP; ++idx) {
        if (g_glyph_tags[idx].tex_va == tex_va) {
            g_glyph_tags[idx].spr = spr;
            pthread_mutex_unlock(&g_glyph_tag_mtx);
            return;
        }
        if (free_idx == DW8_D3D9_GLYPH_TAG_CAP && g_glyph_tags[idx].tex_va == 0u) {
            free_idx = idx;
        }
    }
    if (free_idx != DW8_D3D9_GLYPH_TAG_CAP) {
        g_glyph_tags[free_idx].tex_va = tex_va;
        g_glyph_tags[free_idx].spr = spr;
    } else if (!g_glyph_tag_full_warned) {
        g_glyph_tag_full_warned = 1;
        fprintf(stderr, "[d3d9] WARN: g_glyph_tags[4096] full; leaving tex=0x%08X untagged (fail-safe)\n", tex_va);
    }
    pthread_mutex_unlock(&g_glyph_tag_mtx);
}

static void d3d9_glyph_tag_clear_all(void) {
    pthread_mutex_lock(&g_glyph_tag_mtx);
    memset(g_glyph_tags, 0, sizeof(g_glyph_tags));
    g_glyph_tag_full_warned = 0;
    pthread_mutex_unlock(&g_glyph_tag_mtx);
}
```

**关键调用点精确改动**：

1. **`vk_resolve_surface_id`（`:858`）**：增加 `if (is_valid_guest_com_va_c(surf_va) && rd32(surf_va + 0x00u) == g_vtbl_surface)` 守卫。
2. **`dw8_d3d9_recycle_guest_obj`（`:890`）**：紧跟 `d3d9_tex_levels_scrub(guest_va);` 之后、解锁与 `d3d9_sc_scrub_destroyed_obj(guest_va)` 之前调用 `d3d9_glyph_tag_scrub(guest_va);`，防止复用 VA 继承旧标签。
3. **`tex_UnlockRect`（`:1559-1596`）**：`:1559` 已提前返回 `level > 0u`，在 `level == 0u` 分支内显式加固谓词（根治 `#38` 中曾出现的优先级笔误）：
   ```c
   if (level == 0u && rd32(self + 0x00u) == g_vtbl_texture &&
       fmt == 21u && buf != 0u &&
       w > 0u && w <= 128u && h > 0u && h <= 64u &&
       (uint64_t)w * (uint64_t)h * 4ull <= (uint64_t)bsz) {
       int old_spr = d3d9_glyph_tag_get(self);
       int spr = dw8_rp6_identify_pack7_tex(w, h, w * 4u, DW8_PTR(buf));
       d3d9_glyph_tag_set(self, spr); /* spr < 0 clears/removes slot */
       if (old_spr != spr) {
           d3d9_sc_scrub_destroyed_obj(self); /* bumps g_sc.epoch and evicts stale binding */
       }
   }
   ```
4. **`dev_UpdateTexture`（`:2754-2765`）**：删除盲拷 `src+0x1C -> dst+0x1C`：
   ```c
   if (rd32(src + 0x00u) == g_vtbl_texture && rd32(dst + 0x00u) == g_vtbl_texture) {
       int old_spr = d3d9_glyph_tag_get(dst);
       int spr = d3d9_glyph_tag_get(src);
       d3d9_glyph_tag_set(dst, spr);
       if (old_spr != spr) {
           d3d9_sc_scrub_destroyed_obj(dst);
       }
   }
   /* Also gate the 2D upload path at :2759-2765 on src/dst == g_vtbl_texture */
   ```
5. **`dev_SetTexture`（`:3178-3183`）**：双重守卫侧表查找：
   ```c
   if (is_valid_guest_com_va_c(tex) && g_vtbl_texture != 0u && rd32(tex + 0x00u) == g_vtbl_texture) {
       int32_t spr = d3d9_glyph_tag_get(tex);
       if (__builtin_expect(spr >= 114 && spr <= 160, 0)) {
           tex = rp6_glyph_get_or_create_tex(self, tex, spr);
       }
   }
   ```
6. **满表与 `dev_Reset`（`:2478-2480`）语义**：
   - **满表降级**：仅匹配成功的 Pack-7 纹理（约 50 个）占用槽位；先探测 64 槽，若全占则单次扫描全部 4096 槽；极端全满时打印一次性告警并保持未标记（`-1`），安全回退原始纹理，**绝不产生别名碰撞**。
   - **`dev_Reset` 保留策略**：**保留** `g_glyph_tags` 不清空——`rp6_glyph_release_cache()` 仅释放替换出的徽章纹理，`d3d9_sc_invalidate_all(self)` 清空状态缓存 `g_sc`，而托管源 `Texture2D` 的客机 VA 在 Reset 后依然存活。仅在 D3D9 完全退出清理时调用 `d3d9_glyph_tag_clear_all()`。
   - **Phase B 预留提示**：后续切换 `dw8_ui_set_glyph_layout(layout)` 时需同步调用 `d3d9_sc_invalidate_keep_dev()`，因为 `g_sc.tex_va[s]` 缓存的是替换后的纹理 VA。

### 4.4 宿主机单元测试（[smoke_test.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/smoke_test.c)）

在 `main()` 中新增并调用 `test_d3d9_com_header_no_glyph_collision()`，覆盖全部 5 组断言：

1. **`VolumeTexture` 边界深度防撞（`depth = 114 / 128 / 160`）**：创建 `16×16×depth` `D3DFMT_A8R8G8B8` 体积纹理，断言 `rd32(voltex + 0x00) == voltex_vtbl` 且 `rd32(voltex + 0x1C) == depth`；经 `dev_SetTexture(dev, 0, voltex)` 绑定后断言 `dev_GetTexture(dev, 0) == voltex`（未被替换），且 `voltex_GetLevelDesc(voltex, 0).Depth == depth`。
2. **`dev_UpdateTexture` 跨类型防污染**：创建 `voltex_dst(16×16×64)` 与 `tex2d_32x32`；执行 `dev_UpdateTexture(dev, voltex_128, voltex_dst)` 后断言 `voltex_dst` 深度保持 `64u`；执行 `dev_UpdateTexture(dev, voltex_128, tex2d_32x32)` 后断言 `dev_GetTexture` 返回原 `tex2d_32x32`。
3. **`CubeTexture` 防污染**：创建 `64×64` 立方体纹理，断言 `rd32(cube + 0x1C) == 0xFFFFFFFFu`，绑定返回原 `cube`，且 `UpdateTexture(voltex_128, cube)` 不篡改 `cube + 0x1C`。
4. **Pack-7 `Texture2D` 替换与 `g_sc.epoch` 失效**：创建 `32×32` `D3DFMT_A8R8G8B8` 2D 纹理并填入精灵 `#114` 像素（对应 [y700_glyphs.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/y700_glyphs.c#L61-L63) 的 `k_pack7_hashes[0] = 0x4B55E2BB119DF1CEULL`），解锁 level 0 后断言 `rd32(tex2d + 0x1C) == 0xFFFFFFFFu`（客机头零修改）且在 `TOUCH`/`XBOX` 布局下 `GetTexture != tex2d`；随后清零像素并重新解锁 level 0、再次绑定，断言 `GetTexture == tex2d`（证明 `g_sc.epoch` 失效生效）。
5. **回收槽位安全复用**：释放 `tex2d`，分配 `VolumeTexture(depth=128)` 复用空闲槽位，断言 `d3d9_glyph_tag_get(reused) == -1` 且 `GetTexture == reused`。

---

## 第 5 章：工作包 WP-A2 — Vulkan `resolve_scene_to_composite` 与 DRS `0..4` 空间超分止血详细设计（`GAP-P0-02`, `RC-03`, `RC-07`）

### 5.1 直出（`!b.enc_running`）与异步编码器（`b.enc_running == 1`）双路径审计与统一

当前 [vk_adreno_ops.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L1062-L1219) 存在 4 处结构性缺陷：

| 对比维度 | 修复前 `b.enc_running == 1` | 修复前 `b.enc_running == 0` | 修复后双路径统一契约 |
| :--- | :--- | :--- | :--- |
| **着色器执行条件** | 仅此路径走 `cas_pipe` | 静默降级为 `vkCmdBlitImage(LINEAR)`（丢弃锐化与超分） | **移除 `b.enc_running` 门控**，两条路径执行完全等价的 `SPATIAL_CR_CAS` / `CAS` 着色器 Pass |
| **深度附件状态** | 错绑 `scene_depth`（`1520×952`）到 `composite_rt`（`3040×1904`）且虚增 `transient_depth_dont_care_passes` / `dram_bw_saved_bytes` | 无深度附件 | 删除 `scene_depth` 屏障与计数递增；`br.depth_view_u64 = 0ULL`、`br.clear_depth = 0`、`br.discard_depth_store = 0u`、`pDepthAttachment = nullptr`、`pStencilAttachment = nullptr` |
| **PSO `depth_format`** | 错设为 `b.depth_vk_fmt`（`D24_UNORM_S8_UINT`） | 未走着色器 PSO | **强制 `key.depth_format = VK_FORMAT_UNDEFINED`** 与 `key.rt_count = 1u`（[vk_adreno_ops.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L1627-L1629) 已自动同步至 `depthAttachmentFormat`/`stencilAttachmentFormat`） |
| **动态状态与账本** | 经 `ENC_OP_DRAW` 设置 viewport/scissor/depthBias/stencilRef/pushConstants | 缺失全屏直出等价状态设置 | `!b.enc_running` 同步执行 `vkCmdSetViewport`（负高）、`vkCmdSetScissor`、`vkCmdSetDepthBias(0,0,0)`、`vkCmdSetStencilReference(FRONT_AND_BACK, 0)`、`vkCmdPushConstants(64B zero, VS\|FS)`、`vkCmdBindDescriptorSets(sets[0..2], dyn_offs[0..1])`、`vkCmdDraw(3,1,0,0)` |
| **Post-resolve 状态标志** | 依赖后续分支，可能重复 resolve | 未统一更新布局 | **双路径与 Blit 回退末尾均必须设置**：`b.scene_rt.layout = SHADER_READ_ONLY_OPTIMAL`、`b.composite_rt.layout = COLOR_ATTACHMENT_OPTIMAL`（Blit 回退为 `TRANSFER_DST_OPTIMAL`）以及 **`b.composite_touched_this_frame = 1;`** |

**同步屏障加固**：将 `composite_rt` 入口屏障（`:1084-1086`）从 `TOP_OF_PIPE_BIT / 0` 扩宽至 `ALL_COMMANDS_BIT / (TRANSFER_READ_BIT | TRANSFER_WRITE_BIT | COLOR_ATTACHMENT_WRITE_BIT)`。

**UI 深度附件剥离（防左上角裁剪漏洞）**：在 `active_depth_target(b)`（`:538-548`）默认分支前增加：
```cpp
if (dw8_ktgl_is_ui_pass()) return nullptr;
return &b.scene_depth;
```
防止 DRS 下 2D UI Pass（`composite_rt 3040×1904`）在 `b.bound_ds == 0` 时错误挂载低分辨率 `scene_depth`（`1520×952`），避免 `renderArea = min(3040,1520) × min(1904,952)` 造成的裁剪与 VUID 报错。

### 5.2 内置 Resolve 着色器 `key.ps_hash` 防撞表与采样器契约

| `key.ps_hash` | 枚举名（[sm3_spv_emit.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.h#L135-L145)） | 精度与输入布局 | Phase A 状态与职责 |
| :--- | :--- | :--- | :--- |
| `0xBEEF0001ULL` | `DW8_VK_BUILTIN_FS_HEX_DOF_FAST`（`= 9`） | 景深后处理 | 保持现有 |
| `0xBEEF0002ULL` | `DW8_VK_BUILTIN_FS_SGSR2_UPSCALE`（`= 11`） | 遗留 1-RT 错误路径（含 `dummy_white_tex` 白雾） | **Phase A 永久禁用**：从 `prewarm_builtin_psos`（`:1916`）与 `resolve_scene_to_composite`（`:1067-1068`）移除；枚举 `10`/`11` 保留给 Phase C 双 RT 时域 SGSR2 |
| `0xBEEF0003ULL` | `DW8_VK_BUILTIN_FS_CAS`（`= 13`） | 1:1 对比度自适应锐化 | `scene == out && cas_sharp > 1e-4f` 时启用（零模糊） |
| **`0xBEEF0004ULL`** | **`DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS`（`= 14`，新增）** | **严格纯 FP32（零 `OpTypeFloat 16`）**、1 RT `Location 0`、1 采样器 `Set 1 Binding 0 = scene_rt`；UBO `c0/c1/c2` | **Phase A 默认空间超分路径**（DRS `1..4`） |
| `0xBEEF0005ULL` | `DW8_VK_BUILTIN_FS_SGSR_V1_5TAP`（`= 4`） | 含 `RelaxedPrecision`、硬编码 `alpha = 1.0f`、UBO `c0={inv_w,inv_h,sharp,edge_threshold}` | **独立哈希隔离**，仅作临时备选，绝不与 `0xBEEF0004ULL` 共用 PSO 缓存或预热清单 |

> [!TIP]
> **采样器契约**：已核实 [vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L700-L708) 中 `b.default_sampler` 配置为 `LINEAR + CLAMP_TO_EDGE + anisotropy=OFF`。`resolve_scene_to_composite` 必须持续绑定 **`b.default_sampler`**，严禁误用客机 Stage-0 的 D3D9 采样器状态。

### 5.3 `DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS` 常量布局与精确 FP32 数学

**`Set 0, Binding 1` UBO 常量布局（3 × vec4 = 48 字节，位于 4448 字节切片起始处）**：
- `c0`（`uc[0..3]`）：`{1.0f / src_w, 1.0f / src_h, src_w, src_h}`
- `c1`（`uc[4..7]`）：`{sharpness, anti_ring_bias, dst_w, dst_h}`（超分时默认 `sharpness = 0.15f`，`anti_ring_bias = 0.0f`）
- `c2`（`uc[8..11]`）：`{upscale_enable, 0.0f, 0.0f, 1.0f}`（`scene != out` 时为 `1.0f`；**严格 `uc[10] = 0.0f`，彻底根除白雾混合因子**）

**FP32 着色器数学流程（5-tap 双线性折叠 Catmull-Rom + 邻域抗振铃 + 轻度 CAS）**：
1. 纹素坐标：`samplePos = uv * c0.zw`，`tc = floor(samplePos - 0.5) + 0.5`，`f = samplePos - tc`，`f2 = f * f`，`f3 = f2 * f`。
2. Catmull-Rom 权重：`w0 = f2 - 0.5 * (f3 + f)`，`w1 = 1.5 * f3 - 2.5 * f2 + 1.0`，`w3 = 0.5 * (f3 - f2)`，`w2 = 1.0 - w0 - w1 - w3`。
3. 双线性合并偏移：`w12 = w1 + w2`，`offset12 = w2 / max(w12, 1e-6)`，`tc0 = (tc - 1.0) * c0.xy`，`tc12 = (tc + offset12) * c0.xy`，`tc3 = (tc + 2.0) * c0.xy`（分别 clamp 至 `[0.5 * c0.xy, 1.0 - 0.5 * c0.xy]`）。
4. 5 次硬件双线性采样（全部采自 `Set 1, Binding 0`）：
   `sN = tex(tc12.x, tc0.y)`，`sW = tex(tc0.x, tc12.y)`，`sC = tex(tc12.x, tc12.y)`，`sE = tex(tc3.x, tc12.y)`，`sS = tex(tc12.x, tc3.y)`。
5. 归一化可分离十字权重求和：
   `wtN = w12.x * w0.y`，`wtW = w0.x * w12.y`，`wtC = w12.x * w12.y`，`wtE = w3.x * w12.y`，`wtS = w12.x * w3.y`；
   `cr_rgb = (sN * wtN + sW * wtW + sC * wtC + sE * wtE + sS * wtS) / (wtN + wtW + wtC + wtE + wtS)`。
6. 邻域抗振铃夹紧：将 `cr_rgb` clamp 至 `[min(sC, sN, sS, sW, sE), max(sC, sN, sS, sW, sE)]`，彻底消除边缘过冲光晕。
7. 轻度 CAS 锐化：采用与 `build_fs_cas`（[sm3_spv_emit.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.cpp#L2905-L2960)）一致的核 `peak = -1.0f / (8.0f - 3.0f * uc[4])`，将结果 clamp 至 `[0.0f, 1.0f]`，输出 `alpha = sC.a`。
8. `scene_w == out_w && scene_h == out_h` 时，若 `cas_sharp > 1e-4f` 保留 `build_fs_cas`（零模糊），否则直走 `vkCmdBlitImage`。

### 5.4 `drs_changed` 修复、5 档偶数对齐表、`depth_copy_w/h` 与温控策略对账

1. **修复中局 DRS 切换失效 Bug（[vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L2426) 与 `:2703`）**：
   旧代码仅判断 `want_drs != b.telemetry.drs_active`，导致 `DRS 1 -> 2 -> 3 -> 4` 切换时因双方均为 `1` 而跳过重建。必须同时在 `:2143-2152`、`:2292-2293`、`:2425-2432`、`:2702-2709` 跟踪 `b.drs_level`（`0..4`）：
   ```cpp
   const bool user_drs_explicit = (std::getenv("DW8_VK_ENABLE_DRS") != nullptr);
   const bool user_drs_on = env_truthy("DW8_VK_ENABLE_DRS");
   const bool allow_therm_drs = env_truthy("DW8_VK_ALLOW_THERMAL_DRS");
   int target_level = 0;
   if (user_drs_on) {
       target_level = clamp_drs_level(env_u32("DW8_VK_DRS_LEVEL", 4u));
   } else if (!user_drs_explicit && allow_therm_drs && (enable_drs_sgsr || level >= 3)) {
       target_level = 2; /* safe 0.75x spatial, never broken 1-RT SGSR2 */
   }
   const int want_drs = (target_level > 0) ? 1 : 0;
   const bool drs_changed = (target_level != b.drs_level) || (want_drs != b.telemetry.drs_active);
   b.drs_level = target_level;
   b.telemetry.drs_active = want_drs;
   b.telemetry.sgsr2_active = 0; /* Phase A hard invariant */
   ```
   当用户显式设置 `DW8_VK_ENABLE_DRS=0` 时，即使进入温控 `CRITICAL` 档也**不得**强行开启 DRS（仅允许降频/能效策略与可选 FDM 32×32）。同步校验 [MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt#L1930) 摘要文案：若默认 `allow_therm_drs=0`，维持 `无 DRS/缩放` 即 100% 诚实；若允许 opt-in，则更新为 `"当前参数：3040×1904 原生直出 · 120Hz 2:1 锁 60 FPS · 16:10 Hor+ · 默认无 DRS（温控紧急档可 opt-in 空间缩放）"`。

2. **5 档偶数对齐缩放表**（通用公式：`round_even(std::max(320u, uint32_t(std::lround(out_w * s))))`）：

| DRS 档位 | 目标缩放比 | `scene_w × scene_h`（基准 `3040×1904`） | 实际缩放比 | 3D 视口 / 2D UI 视口 |
| :---: | :---: | :---: | :---: | :--- |
| **`0`** | `1.00×` | `3040 × 1904` | `1.000 × 1.000` | 3D → `scene_rt (3040×1904)`；UI → `composite_rt (3040×1904)` |
| **`1`** | `0.85×` | `2584 × 1618` | `0.850 × 0.850` | 3D → `scene_rt (2584×1618)`；UI → `composite_rt (3040×1904)` |
| **`2`** | `0.75×` | `2280 × 1428` | `0.750 × 0.750` | 3D → `scene_rt (2280×1428)`；UI → `composite_rt (3040×1904)` |
| **`3`** | `0.67×` | `2028 × 1270` | `0.667 × 0.667` | 3D → `scene_rt (2028×1270)`；UI → `composite_rt (3040×1904)` |
| **`4`** | `0.50×` | `1520 × 952` | `0.500 × 0.500` | 3D → `scene_rt (1520×952)`；UI → `composite_rt (3040×1904)` |

3. **`depth_copy_w/h` 防御字段**：在 [vk_adreno_internal.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_internal.h#L408) 的 `TextureObj` 中增加 `uint32_t depth_copy_w = 0, depth_copy_h = 0;`。在 `ensure_depth_snapshot_ready`（[vk_adreno_ops.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L394)）中检查若 `ds.depth_copy_img != VK_NULL_HANDLE && (ds.depth_copy_w != ds.width || ds.depth_copy_h != ds.height)`，立即通过 `queue_deferred_destroy_tex` 回收旧快照并按 `{ds.width, ds.height, 1u}` 重建。

### 5.5 Lavapipe VVL 与 RTX 4090 `dzn` 退出门禁

1. **Lavapipe + `VK_LAYER_KHRONOS_validation`（WSL2）**：同时遍历 `DW8_VK_ASYNC_ENC=1` 与 `DW8_VK_ASYNC_ENC=0`（`!b.enc_running` 直出）两条路径，执行 `DRS 0 -> 1 -> 2 -> 3 -> 4 -> 0` 以及 `thermal_level = 3 + DW8_VK_ENABLE_DRS=0`。硬断言：`vuid_errors == 0`、`sim_violations == 0`、SPIR-V 零 `OpTypeFloat 16`、`resolve_scene_to_composite` 不递增 `transient_depth_dont_care_passes`、`thermal_level=3` 下 `drs_active == 0 && sgsr2_active == 0`、每次切换后 `depth_copy_w/h == scene_depth.width/height`。
2. **RTX 4090 `dzn` 图像质量门禁（`D-06`）**：同机位/同种子捕获 `0..4` 及返回 `0` 的 PPM 帧，相对初始 `0` 档 `3040×1904` 参考帧硬断言：
   - DRS `1..4` 每档 **`PSNR >= 35.0 dB`**；最终返回 `0` 档为 **逐位一致（`inf dB`）**。
   - **白像素增量 `< 0.1%`**（`min(R,G,B) >= 245` 像素占比相对 `0` 档基线差值 `< 0.001`）。
   - 2D UI 边缘锁定 `3040×1904` 原生全幅，无左上角 `1520×952` 裁剪。

---

## 第 6 章：工作包 WP-A3 — Android 16 `ANativeWindow` 引用计数租约与 `AudioFocus` / `ACTION_AUDIO_BECOMING_NOISY` 商业合规详细设计（`GAP-P0-03`, `GAP-P0-04` 及 `D-07` 小鸡 X5 Lite 接口预留）

### 6.1 WP-A3a：`ANativeWindow` 引用计数租约、有界 15 ms UI 等待与无锁序反转协议（`GAP-P0-03`）

当前 [jni_bridge.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp#L975-L1204) 与 [vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L2303-L2475) 存在 5 处并发隐患：15 ms 超时无条件 `ANativeWindow_release(old_win)` 导致 UAF、`dw8_android_get_native_window()` 返回裸指针、`native_window == nullptr` 时未销毁 `b.surface`、`b.mtx` 与 `g_surface_mutex` 形成 AB-BA 锁序反转，以及 `:1166-1175` 重复调用 `dw8_faudio_set_paused(1)` 且 `:1192` 在持表面/状态锁时调用可能 `nanosleep` 12 ms 的音频函数。

**全局唯一锁序契约**：
- 严禁在持有 `b.mtx` 时等待 `g_surface_cv`；
- `jni_bridge.cpp` 内部严格保持 `g_surface_mutex -> g_state_mutex`；
- **所有** `dw8_faudio_set_surface_paused(0/1)` 调用必须严格移出 `g_surface_mutex` 与 `g_state_mutex` 之外；
- `vkQueuePresentKHR` 与 `vkDestroySurfaceKHR` 均严格受 `b.mtx` 串行化保护，从结构上杜绝 `VUID-vkDestroySurfaceKHR-surface-01266`。

```mermaid
sequenceDiagram
    participant UI as UI Thread (nativeSetSurface)
    participant JM as g_surface_mutex -> g_state_mutex
    participant RT as Render Thread (dw8_vk_present_frame)
    participant BM as b.mtx (Vulkan Swapchain/Surface)

    RT->>JM: acquire_window_for_present (wait ready WITHOUT b.mtx)
    JM-->>RT: lease{win(ref+1), gen=G, valid=1}, active_presents++
    RT->>BM: lock b.mtx
    RT->>RT: check !stale(gen) && gen == b.surface_gen
    RT->>RT: vkAcquireNextImageKHR .. vkQueuePresentKHR
    RT->>BM: drain retire queue (destroy surface ONLY if entry.gen >= b.surface_gen)
    RT->>BM: unlock b.mtx
    RT->>JM: release_window_after_present (active_presents--, notify_all, ANativeWindow_release)

    UI->>JM: alive=false, ready=false, gen=G+1, detach old_win, notify_all
    UI->>JM: wait_for(15ms, active_presents == 0)
    alt Fast path (active_presents == 0 within 15 ms)
        UI->>BM: lock b.mtx -> waitIdle -> destroy swapchain & surface -> release b.surface_win_lease -> unlock
        UI->>UI: ANativeWindow_release(old_win)
    else Stalled path (timeout > 15 ms, zero 5 s ANR)
        UI->>UI: enqueue retire_entry{gen=G+1, old_win} to leaf-mutex queue & return immediately
        Note over RT,BM: old_win stays alive via RT lease; RT drains retire queue safely after present
    end
    UI->>UI: call dw8_faudio_set_surface_paused(1) OUTSIDE all locks (deduplicated)
```

**导出租约 API 签名（[jni_bridge.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp)，兼容 `DW8_X28_ENTER_HOST/EXIT_HOST`）**：

```c
typedef struct dw8_window_lease {
    void     *win;        /* ANativeWindow* retained by ANativeWindow_acquire */
    uint32_t  generation; /* snapshot of g_surface_generation at acquire */
    int       valid;      /* 1 iff lease holds a live ref (+ active_presents++ for present leases) */
} dw8_window_lease_t;

/* Non-blocking acquire for vkCreateAndroidSurfaceKHR / hot-recover (never waits on g_surface_cv) */
int  dw8_android_acquire_native_window(dw8_window_lease_t *out_lease);
void dw8_android_release_native_window(dw8_window_lease_t *lease);

/* Present-path acquire/release: waits WITHOUT holding b.mtx until ready or abort/stop,
 * atomically calls ANativeWindow_acquire(g_native_window) under lock + ++g_active_presents. */
int  dw8_android_acquire_window_for_present(dw8_window_lease_t *out_lease);
void dw8_android_release_window_after_present(dw8_window_lease_t *lease);
int  dw8_android_is_surface_gen_stale(uint32_t gen);
```

**三项核心不变量**：
1. **延迟回收 `gen` 守卫（防快速 detach->reattach 误毁新表面）**：延迟回收队列每项存储 `{uint32_t gen; ANativeWindow *old_win;}`。渲染线程在 `b.mtx` 下排空该队列时，**仅当 `entry.gen >= b.surface_gen`** 时才销毁 `b.swapchain` + `b.surface` 并释放 `b.surface_win_lease`；若期间已重新 attach 新表面（`b.surface_gen > entry.gen`），跳过销毁新 `b.surface`，仅对已退役的 `entry.old_win` 调用 `ANativeWindow_release`。
2. **`b.surface` 全生命周期绑定**：`dw8_vk_hot_recover_swapchain` 在 `!native_window || native_window != b.native_window` 时均销毁 `b.surface`；`AdrenoBackend` 持有 `b.surface_win_lease`，仅在 `vkDestroySurfaceKHR` 完成之后释放。
3. **RAII 守卫覆盖全部退出路径**：在 `dw8_vk_present_frame()` 中将 `WindowLeaseGuard` 声明于 `std::lock_guard<std::recursive_mutex> lk(b.mtx)` **外侧**，确保即使命中 `VK_ERROR_DEVICE_LOST`（`:2234`）提前返回，析构顺序也恒为「先解锁 `b.mtx`，后释放 `lease`」。同时移除 `:1165-1168` 重复的 `dw8_faudio_set_paused(1)`，统一改为锁外单一调用 `dw8_faudio_set_surface_paused(1/0)`。

### 6.2 WP-A3b：`AudioFocusRequest`、`ACTION_AUDIO_BECOMING_NOISY` 与复合暂停/闪避状态机（`GAP-P0-04`）

#### Kotlin 侧生命周期与显式 `CLEAR_NOISY` 交互（[MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt)）

```kotlin
private var audioManager: AudioManager? = null
private var audioFocusRequest: AudioFocusRequest? = null
private var noisyReceiverRegistered = false
private var audioFocusHeld = false
private var audioPausedByNoisy = false
private val mainHandler = Handler(Looper.getMainLooper())
private external fun nativeSetAudioFocusState(focusMode: Int)

private val focusChangeListener = AudioManager.OnAudioFocusChangeListener { change ->
    when (change) {
        AudioManager.AUDIOFOCUS_GAIN ->
            nativeSetAudioFocusState(AUDIO_FOCUS_GAIN)
        AudioManager.AUDIOFOCUS_LOSS -> {
            audioFocusHeld = false
            nativeSetAudioFocusState(AUDIO_FOCUS_LOSS)
        }
        AudioManager.AUDIOFOCUS_LOSS_TRANSIENT ->
            nativeSetAudioFocusState(AUDIO_FOCUS_LOSS_TRANSIENT)
        AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK ->
            nativeSetAudioFocusState(AUDIO_FOCUS_LOSS_TRANSIENT_CAN_DUCK)
    }
}

private val becomingNoisyReceiver = object : BroadcastReceiver() {
    override fun onReceive(context: Context?, intent: Intent?) {
        if (intent?.action == AudioManager.ACTION_AUDIO_BECOMING_NOISY) {
            audioPausedByNoisy = true
            nativeSetAudioFocusState(AUDIO_FOCUS_NOISY_UNPLUG)
            mainHandler.post { noisyResumeBanner.visibility = View.VISIBLE }
        }
    }
}

private fun initAudioFocus() {
    val am = getSystemService(Context.AUDIO_SERVICE) as? AudioManager ?: return
    audioManager = am
    val attrs = AudioAttributes.Builder()
        .setUsage(AudioAttributes.USAGE_GAME)
        .setContentType(AudioAttributes.CONTENT_TYPE_GAME)
        .build()
    audioFocusRequest = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
        .setAudioAttributes(attrs)
        .setAcceptsDelayedFocusGain(true)
        .setWillPauseWhenDucked(false)
        .setOnAudioFocusChangeListener(focusChangeListener, mainHandler)
        .build()
}
```

- **Android 16 合规注册**：`onResume()` 注册 `becomingNoisyReceiver` 时，在 `Build.VERSION.SDK_INT >= 33` 上强制传入 `Context.RECEIVER_NOT_EXPORTED`，受 `noisyReceiverRegistered` 幂等守卫。
- **焦点生命周期**：`onPause()` 仅在非分屏状态下于 `onStop()` 放弃焦点（分屏保持注册以支持通话后延迟恢复）；`onDestroy()` 必须注销广播接收器并执行 `abandonAudioFocusRequest`。
- **显式 `CLEAR_NOISY` 恢复按钮（消除静音死胡同）**：新增悬浮顶部药丸按钮 `noisyResumeBanner`（初始 `View.GONE`，文案 `"耳机已断开，音频已静音 — 点击恢复"`）。`DW8_AUDIO_FOCUS_CLEAR_NOISY` **仅**在以下显式触发时发送：（1）玩家点击 `noisyResumeBanner`；（2）玩家在启动器悬浮菜单点击 `"返回游戏 / 恢复"`；（3）用户 opt-in 的 `AudioDeviceCallback.onAudioDevicesAdded()` 检测到耳机重连（默认仍需点击）。**`AUDIOFOCUS_GAIN` 绝不自动清除 `DW8_AUDIO_PAUSE_NOISY` 或隐藏横幅。**

#### 原生复合状态机与零 `cosf` 快路径（[faudio_backend.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.h)、[faudio_backend.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.c)）

以正交位掩码 `g_pause_reasons` 取代旧标量 `g_faudio_paused`（`:184`），`effective_paused = (g_pause_reasons != 0u)`：

```c
#define DW8_AUDIO_PAUSE_APP      (1u << 0)  /* nativeSetAppPaused(true/false) */
#define DW8_AUDIO_PAUSE_SURFACE  (1u << 1)  /* nativeSetSurface(null/valid) */
#define DW8_AUDIO_PAUSE_FOCUS    (1u << 2)  /* AUDIOFOCUS_LOSS / LOSS_TRANSIENT */
#define DW8_AUDIO_PAUSE_NOISY    (1u << 3)  /* ACTION_AUDIO_BECOMING_NOISY */

typedef enum dw8_audio_focus_mode {
    DW8_AUDIO_FOCUS_GAIN                    = 0, /* clears PAUSE_FOCUS only, duck_target = duck_len */
    DW8_AUDIO_FOCUS_LOSS                    = 1, /* sets PAUSE_FOCUS only, duck = 0 */
    DW8_AUDIO_FOCUS_LOSS_TRANSIENT          = 2, /* sets PAUSE_FOCUS only, duck = 0 */
    DW8_AUDIO_FOCUS_LOSS_TRANSIENT_CAN_DUCK = 3, /* leaves g_pause_reasons & fade_target untouched, duck_target = 0 */
    DW8_AUDIO_FOCUS_NOISY_UNPLUG            = 4, /* sets PAUSE_NOISY only */
    DW8_AUDIO_FOCUS_CLEAR_NOISY             = 5  /* clears PAUSE_NOISY only (explicit user resume) */
} dw8_audio_focus_mode_t;

void dw8_faudio_set_paused(int paused);
void dw8_faudio_set_surface_paused(int paused);
void dw8_faudio_set_focus_state(int focus_mode);
int  dw8_faudio_is_effectively_paused(void);
int  dw8_faudio_is_ducked(void);
```

在 `faudio_master_process_block()`（`:267-420`）内实现原子 15 ms `-12.0 dB`（`0.2511886f`）余弦闪避与稳态零 `cosf` 快路径（`#define DW8_MASTER_DUCK_MS 15u`、`#define DW8_MASTER_DUCK_GAIN 0.2511886f`，48 kHz 下 `duck_len = 720` 采样）：

```c
const uint32_t duck_len    = dsp->duck_len ? dsp->duck_len : 1u;
const uint32_t duck_target = __atomic_load_n(&dsp->duck_target, __ATOMIC_ACQUIRE);
uint32_t       duck_pos    = __atomic_load_n(&dsp->duck_pos, __ATOMIC_RELAXED);
const int      duck_steady_unity  = (duck_pos == duck_len && duck_target == duck_len);
const int      duck_steady_ducked = (duck_pos == 0u       && duck_target == 0u);

/* Per-frame loop alongside fade_gain: */
float duck_gain = 1.0f;
if (duck_steady_ducked) {
    duck_gain = DW8_MASTER_DUCK_GAIN; /* -12.0 dB, zero cosf */
} else if (!duck_steady_unity) {
    if (duck_pos < duck_target) duck_pos++;
    else if (duck_pos > duck_target) duck_pos--;
    if (duck_pos == 0u) duck_gain = DW8_MASTER_DUCK_GAIN;
    else if (duck_pos >= duck_len) duck_gain = 1.0f;
    else {
        float t = 0.5f * (1.0f - cosf(DW8_MASTER_PI * (float)duck_pos / (float)duck_len));
        duck_gain = DW8_MASTER_DUCK_GAIN + (1.0f - DW8_MASTER_DUCK_GAIN) * t;
    }
}
float total_g = g * fade_gain * duck_gain;

/* End of block: */
__atomic_store_n(&dsp->duck_pos, duck_pos, __ATOMIC_RELEASE);
```

```mermaid
stateDiagram-v2
    [*] --> Playing: PAUSE=0, duck=1.0
    Playing --> Ducked: CAN_DUCK (15ms cosine to -12dB)
    Ducked --> Playing: FOCUS_GAIN (15ms cosine to 0dB)
    Playing --> Paused: APP / SURFACE / FOCUS_LOSS / NOISY
    Ducked --> Paused: APP / SURFACE / FOCUS_LOSS / NOISY
    Paused --> Paused: Partial clear while other bit != 0
    Paused --> Playing: All pause bits cleared (5ms fade-in)
```

同步修订 `faudio_backend.c:786,1090,1268-1269,2405` 改判 `(g_pause_reasons != 0u)`，并在 `dw8_faudio_shutdown()` 中重置 `g_pause_reasons = 0u`、`g_faudio_ducked = 0`。

### 6.3 `D-07` 盖世小鸡 X5 Lite（GameSir X5 Lite）核验规格与 Phase A 预留接口

| 属性 | 已核验硬件/协议规格 | Phase A 预留契约 / Phase B 接入点（`GAP-P1-25/26`） |
| :--- | :--- | :--- |
| **物理连接** | 可活动有线 USB-C 拉伸夹（`105–213 mm`，兼容 Y700 机身约 `207 mm`，重约 `135–145 g`） | 复用 [MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt#L628-L660) 标准 `InputDevice` 热插拔监听，零蓝牙延迟 |
| **USB `VID:PID`** | **`0x3537:0x1116`**（GameSir / Flash Gaming） | 在 `MainActivity.kt` 固化常量 `DW8_PAD_GAMESIR_X5_LITE_VID = 0x3537`、`PID = 0x1116` 与 `GamepadProfile` 档案桩 |
| **协议模式** | **Android HID**（深蓝灯，默认）· **Switch 模式**（红灯，长按 `View+Menu` 2 s）· **G-Touch**（浅蓝灯，映射模式不支持并提示）· PC/XInput | 保持 `resolvePadSlot` / `refreshConnectedPads` 与 `dw8_ui_set_glyph_layout` 解耦，Phase B 自动警示 `G-Touch` / `Switch` 键值互换 |
| **摇杆** | **霍尔效应（Hall-effect）**非接触磁感应摇杆 | 预留按设备档案配置径向内死区（霍尔默认 **`0.06f`**，通用手柄默认 `0.12f`） |
| **按键与扳机** | 标准版：缓冲薄膜按键与数字扳机（`KEYCODE_BUTTON_L2/R2`）；Xbox 授权/地区变体含线性模拟扳机 | `MainActivity.kt:822-829` 已维护 `digitalL2Down/R2Down`；Phase B 通过 `dev.getMotionRange(AXIS_LTRIGGER/AXIS_BRAKE)` 动态探测区分 |
| **ABXY 布局互换** | 硬件组合键：**`M + A` 长按 2 秒**互换 Xbox（ABXY）↔ Switch（BAYX） | 按物理方位映射（下=跳、左=普攻、上=蓄力、右=无双），Phase B 提供极性切换同步字形 |
| **震动马达** | 标准版 X5 Lite 无内置双转子马达 | `MainActivity.kt:677-695` 已检测 `devVib?.hasVibrator()` 并对 `padIdx==0` 自动回退 Y700 机身马达 |
| **双 USB-C 旁路供电拓扑** | 手柄底部自带透传 USB-C 口 | **Y700 Gen 5 双口拓扑规范**：短边口接 X5 Lite，长边口作为独立旁路充电（AC-Bypass）主口；严禁盲目同时在双口接入高功率 PD 充电 |

### 6.4 宿主机确定性压测与 `llvm-nm` JNI 符号门禁

1. **`tests/host_surface_lease_test.cpp`（ASan+UBSan 与 TSan 双编译）**：模拟带原子引用计数与释放填毒（`0xDD`）的 `ANativeWindow`，在 `vkCreateAndroidSurfaceKHR`/`vkQueuePresentKHR` 入口和出口断言 `refcount >= 1` 且未填毒；并发运行渲染线程、表面抖动线程、`nativeSetAppPaused` 线程 **`1,000` 次迭代**（随机种子注入 `0..35 ms` 延迟覆盖 `> 15 ms` 超时分支）。退出阈值：`0 UAF`、`0 data race`、`0 lock-order inversion`、`0 leak`（总引用归零）、无停顿重绑耗时 **`p99 < 20 ms`**。
2. **`tests/host_audio_focus_test.c`（WAV 包络验证）**：向 `faudio_master_process_block()` 注入 `48 kHz` 立体声 `440 Hz / 0.5f` 正弦波（`200 ms` 分块），执行 `GAIN -> CAN_DUCK -> GAIN -> PAUSE_APP=1 -> FOCUS_LOSS_TRANSIENT -> FOCUS_GAIN -> NOISY_UNPLUG -> PAUSE_APP=0 -> CLEAR_NOISY`。退出阈值：闪避稳态 RMS 为 **`-12.0 dB ± 0.15 dB`**、斜坡时长 **`15 ms ± 1 block`**、相邻采样最大跳变 **`< 0.05f`**；背景与拔耳机守卫态均保持 `effective_paused == 1`；最终导出测试 WAV 备查。
3. **[build_apk.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh) Kotlin/JNI 符号门禁**（插于 `check_arm64_isa.sh` 行 ~488 之后）：用 Python 解析 `MainActivity.kt` 中全部 `external fun (native\w+)`，对比 `llvm-nm -D --defined-only "$ABI_DIR/libdw8recomp.so"` 的 `Java_com_dw8recomp_MainActivity_native\w+` 导出集合，任一缺失即 **硬失败中止打包**。

---

## 第 7 章：工作包 WP-A4 — 跨模块统一四步原子落盘与 `.bak` 自愈恢复层详细设计（`GAP-P0-07`）

### 7.1 全部持久化写入点审计表

| 持久化目标 | 文件与精确行号 | 现有缺陷审计（含 `#42` 纠偏） | Phase A 修复方案 |
| :--- | :--- | :--- | :--- |
| `save.dat`、`inputmap1/2/m.dat`、`*.dat/.sav` | [kernel32_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/kernel32_shim.c#L1849-L1926)、`:2038` | 固定 `%s.tmp` 并发冲突；`save_maybe_recover_from_bak`（`:1877`）跳过截断/损坏文件；`.bak` 用固定 `%s.bak.tmp` | 接入 `dw8_atomic_write_file()` 与 `dw8_atomic_recover_from_bak()` + `dw8_validate_nonempty` |
| `dw8_config.ini`（Win32 运行时） | [misc_win32_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/misc_win32_shim.c#L81-L115)、`:217-240` | 固定 `%s.tmp`、**无 `fflush`、无 `fsync(fd)`、无 `.bak`、无 `fsync_parent_dir`、无恢复** | 接入 `dw8_atomic_write_file()` + `dw8_validate_ini` |
| `dw8_achievements.ini` | [steam_api_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/steam_api_shim.c#L131-L222) | **纠偏记录**：`:206-207` **已调用 `fflush(fp)` 与 `fsync(fileno(fp))`**；仅缺唯一 `.tmp`、`.bak` 轮转恢复与 `fsync_parent_dir()` | 接入 `dw8_atomic_write_file()` + `dw8_validate_ini`，统一补齐缺失环节 |
| `dw8_config.ini`（JNI 启动器） | [jni_bridge.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp#L920-L954) | `std::ofstream` 固定 `.tmp`、无 `fsync(fd)`、无 `.bak`、无 `fsync_parent_dir` | 接入 `dw8_atomic_write_file()`（`!DW8_LINK_RUNTIME` 场景走等价 POSIX 封装） |
| 触控布局 JSON | [TouchControlConfig.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/TouchControlConfig.kt#L337) | 固定 `.tmp`、无 `fd.sync()`、无 `.bak`、无目录 `Os.fsync`、非原子 `copyTo` 回退、解析失败静默清零用户布局 | 接入 `AtomicFileUtil.writeAtomic()` 与 `readWithBakFallback()` |
| 预热解包 / `.prewarm_stamp` / 存档导入 | [MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt#L490-L509)、`:2220-2250` | `unpackPrewarmAssets` 在 `renameTo` 前执行 `dst.delete()`（崩溃空窗）；`stampFile.writeText()` 非原子；`importSaveFromUri` 用非原子 `copyTo` | 全部路由至 `AtomicFileUtil.writeAtomic()`，严禁 `renameTo` 前删除目标文件 |
| 着色器 / PSO 预热缓存 | [vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L2930-L2944)、`L2969-L2990`（保存例程） | 固定 `.tmp`、`std::ofstream`、无 `fsync(fd)`、无 `fsync_parent_dir`、无 `.bak` | `shaders_v1.dw8spv`（magic `0x56505338`）与 `pso_manifest_0x%08X.dw8vk` 接入 `dw8_atomic_write_file()` + `dw8_validate_magic_u32` |
| 归档解包器（P1 范围外备忘） | [archive_vfs.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/archive_vfs.c#L1902) | CRC32 后 `rename` 缺 `fsync_parent_dir` | Phase A 不改，仅作后续 P1 跟踪项 |

### 7.2 `atomic_file.h/.c` 与 `AtomicFileUtil.kt` 完整签名及五步原子流

新建 `runtime/win32/atomic_file.h` 与 `runtime/win32/atomic_file.c`，同步加入 [CMakeLists.txt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/CMakeLists.txt)、[CMakeLists.txt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt) 与 [build_apk.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh) 的 `PGO_C_SRCS`。

```c
/* runtime/win32/atomic_file.h */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*dw8_file_validator_fn)(const char *path, void *user_ctx);

/* Unique temp path: "%s.%lu.%lu.%llu.tmp" (pid, tid, atomic monotonic seq) */
int dw8_atomic_make_tmp_path(const char *target_path, char *out_tmp, size_t cap);

/* Crash-safe 5-step atomic write pipeline:
 *  Step 1: open(unique_tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode)
 *  Step 2: full write loop handling EINTR + short writes
 *  Step 3: fsync(fd) (ignore EINVAL only on pseudo-fs) + checked close(fd)
 *  Step 4: tear-free .bak snapshot using SINGLE open(target_path, O_RDONLY | O_CLOEXEC) fd
 *          + fstat(orig_fd) (NEVER stat(path) then open(path)) -> stream to EOF into unique bak_tmp
 *          -> fsync(bak_fd) -> close -> validator(bak_tmp) -> rename(bak_tmp, bak_path) -> fsync_parent_dir
 *  Step 5: rename(unique_tmp, target_path) -> fsync_parent_dir(target_path)
 * On ANY error in steps 1..5: unlink(unique_tmp) and leave target & .bak untouched. */
int dw8_atomic_write_file(const char *target_path,
                          const void *data, size_t len,
                          uint32_t mode,
                          dw8_file_validator_fn validator,
                          void *user_ctx);

/* Self-healing recovery before reading primary:
 * Returns: 0 = primary healthy, 1 = atomically recovered from .bak, -1 = unrecoverable. */
int dw8_atomic_recover_from_bak(const char *target_path,
                                dw8_file_validator_fn validator,
                                void *user_ctx);

/* Built-in validators */
int dw8_validate_nonempty(const char *path, void *user_ctx);
int dw8_validate_ini(const char *path, void *user_ctx);
int dw8_validate_magic_u32(const char *path, void *user_ctx); /* user_ctx -> const uint32_t* */

#ifdef DW8_ATOMIC_ENABLE_FAULTS
void dw8_atomic_set_fault_step(int step_1_to_5, int inject_errno);
#endif

#ifdef __cplusplus
}
#endif
```

**两项关键工程实现约束**：
1. **无 `'/'` 相对路径父目录处理**：`fsync_parent_dir(path)` 通过 `strrchr(path, '/')` 提取目录；若 `!slash` 则打开 **`"."`**，若 `slash == path` 则打开 **`"/"`**，否则取 `slash` 前缀，以 `O_RDONLY | O_DIRECTORY | O_CLOEXEC` 打开并调用 `fsync(dir_fd)`。
2. **单 fd 无撕裂 `.bak` 快照**：步骤 4 仅对 `target_path` 执行一次 `int orig_fd = open(target_path, O_RDONLY | O_CLOEXEC);`，随后以 `fstat(orig_fd, &st)` 检查 `S_ISREG(st.st_mode) && st.st_size > 0` 并持续读至 `EOF` 写入 `bak_tmp`，确保 8 线程并发 `rename()` 下 `.bak` 永远来自同一完整 inode，绝不出现新旧内容撕裂拼接。

**Kotlin 镜像 `AtomicFileUtil.kt` 契约**：与 C 层严格对等，使用 `"$name.${Process.myPid()}.${Thread.currentThread().id}.${seq.incrementAndGet()}.tmp"`、`FileOutputStream.fd.sync()`、`Os.fsync(Os.open(parent, OsConstants.O_RDONLY, 0))`、单流 `.bak` 轮转与 `renameTo`，**彻底禁止** `copyTo` 兜底与 `renameTo` 前的 `dst.delete()`。

### 7.3 故障注入、`SIGKILL` 与 8 线程并发写风暴验证（`tests/host_atomic_file_test.c`）

编译参数：`-DDW8_ATOMIC_ENABLE_FAULTS=1 -fsanitize=address,undefined`：
1. **步骤 `1..5` 确定性故障注入**：预埋有效 `v1` 主文件与 `.bak`，在步骤 1（`open`）、2（写入中途）、3（`fsync/close`）、4（`.bak` 轮转）、5（`rename`）逐一注入 `ENOSPC`/`EIO`。断言返回 `< 0`、`v1` 内容与 SHA-256 **逐字节不变**、残留 `.tmp` 文件数为 **`0`**。
2. **`SIGKILL` 子进程崩溃测试**：`fork()` 子进程循环写入 `512 KiB` `v2` 并在阶梯延迟后自发 `SIGKILL`；父进程每次回收后校验主文件（或自动从 `.bak` 恢复后的文件）**严格等于完整 `v1` 或完整 `v2`**（零 0 字节、零撕裂），手动截断为 0 或填充 `0xFF` 后断言 `dw8_atomic_recover_from_bak()` 精确恢复。
3. **8 线程并发写风暴**：8 线程各执行 250 次带唯一标签与 SHA-256 校验尾的同路径写入，并发 1 读线程持续读取验证。断言 `0` 损坏读取、`0` `.tmp` 命名碰撞、退出时残留 `.tmp` 为 `0`、主文件与 `.bak` 均通过校验。
4. **校验器自愈测试**：截断 `dw8_config.ini`、0 字节 `save.dat`、篡改 magic 的 `shaders_v1.dw8spv` 各自逐字节从 `.bak` 恢复。

---

## 第 8 章：工作包 WP-A5 — 可信遥测正则锁死、Wave 物理隔离、`_vcomp_fork==0` 根因破案与客机内存状态探针 MVP 详细设计（`GAP-P0-05`, `GAP-P0-06`, `GAP-P2-15`）

### 8.1 精确遥测正则锁死与假回退清除（`GAP-P0-05`、`GAP-P2-15`）

经核对 [vk_adreno_ops.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L2258-L2269)、[main.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/main.c#L160-L164) 与 [vcomp_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vcomp/vcomp_shim.c#L470-L479) 源码原串，同步更新 [audit_sim_quality.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/audit_sim_quality.py#L508-L526) 与 `y700-sim-kit/tools/y700_compare_and_calibrate.py:289-297`：

```python
import re

RE_VK_FRAME = re.compile(
    r"\[vk_adreno\]\s+Frame\s+#(\d+)\s+telemetry:\s+"
    r"rt=(\d+)x(\d+)\s+"
    r"pso_hits=(\d+)\s+"
    r"pso_misses=(\d+)\s+"
    r"prewarm_pso=(\d+)\s+"
    r"rs194=(\d+)\s+"
    r"depth_dc=(\d+)\s+"
    r"dram_saved_mb=([\d.]+)\s+"
    r"fdm=(-?\d+)\s+"
    r"cpu_only=(-?\d+)\s+"
    r"vuid=(\d+)\s+"
    r"sim_viol=(\d+)"
)

RE_HOST_METRICS = re.compile(
    r"\[y700_host_metrics\]\s+frames=(\d+)\s+rss_mb=([\d.]+)\s+"
    r"avg_ms=([\d.]+)\s+p99_ms=([\d.]+)"
    r"(?:\s+sim_viol=(\d+)\s+vuid=(\d+)\s+depth_fmt=(\d+)\s+"
    r"swap_imgs=(\d+)\s+ftz=(-?\d+))?"
)

RE_VCOMP_STATS = re.compile(
    r"\[vcomp\]\s+Stats:\s+pool=(\d+)\s+_vcomp_fork=(\d+)\s+\(mt=(\d+)\)\s+"
    r"omp_get_num_procs=(\d+)\s+static_init=(\d+)\s+dyn_init=(\d+)\s+"
    r"dyn_next=(\d+)\s+barriers=(\d+)\s+unique_tasks=(\d+)"
)

RE_TD_DONT_CARE = re.compile(r"depth_dc=(\d+)")
RE_DRAM_SAVED   = re.compile(r"dram_saved_mb=([\d.]+)")
```

- **累计单位换算**：`depth_dc` 与 `dram_saved_mb` 均为累计值（例如 `S3` W1 `f2390`：`depth_dc=12176`、`dram_saved_mb=265425.57` → `111.06 MB/f`）。换算公式为 `dram_bw_saved_bytes = int(float(dram_saved_mb) * 1024 * 1024)`，计算单帧节省量时除以 `frame_num`。
- **彻底删除假回退**：当 `vk_frames == []` 或 `explicit_saved` 为空时，严禁再按 `frame_bytes_rgba * 1.85` 伪造 `40.85 MB/f`、`5.62 W`、`11.45 ms`；必须如实输出 `"dram_bw_saved_mb_per_frame": null`、`"est_power_w": null`、`"est_y700_p99_ms": null` 并标记失败原因。
- **`SCENARIO_CATALOG` 对账与单一权威裁决（`GAP-P2-15`）**：将 [run_y700_parallel_matrix.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_parallel_matrix.py#L12) 过期注释 `"12 Categories / 38 Sub-Scenarios"` 动态化，对齐实际 `SCENARIO_CATALOG`（`:58-127`）的 **`13` 大类（`S0..S12`）/ `41` 子场景**（`2+4+4+6+3+3+2+2+2+3+3+2+5 = 41`）。新增 `"schema_version": "dw8-y700-matrix/v2"`，生成唯一裁决对象 `verdict = {"overall_pass": bool, "blocking_reasons": list[str]}` 同步渲染于 `matrix_summary.json`、`matrix_report.md` 页眉及 `audit_sim_quality.format_markdown_report()` 页脚，彻底消除头部 `PASS` 底部 `FAIL` 的自相矛盾。

**单分片硬失败判定规则**：
- `len(vk_frames) == 0` → `FAIL`
- `d3d9_stats_seen == False` → `FAIL`
- `premature_exit == True`（到达 `max_frames` 或 `target_state` 前触发 `[kernel32] ExitProcess(`）→ `FAIL`
- `peak_draws < shard.min_expected_peak_draws`（Phase A 下限：`S3 >= 1500`、`S5 >= 500`、`S2/S4 >= 500`、`S1/S6 >= 15`）→ `FAIL`
- `max_vuid > 0` 或 `host_metrics.vuid > 0` → `FAIL`
- `max_sim_viol > 0` 或 `host_metrics.sim_viol > 0` → `FAIL`
- Wave 2 `max_pso_misses > 0` → `FAIL`
- Wave 2 `peak_draws < 0.70 * wave1_peak_draws` → `FAIL`（捕获如 `S3` W2 `2890 -> 82` 时序漂移）

### 8.2 Wave 1 / Wave 2 物理目录隔离

修改 [run_y700_parallel_matrix.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_parallel_matrix.py#L1066-L1080) 的产物镜像逻辑，禁止 Wave 2 覆盖 Wave 1：

```text
build/host_pc/y700_matrix_out/
├── preflight_assets.json
├── matrix_summary.json          (schema_version: "dw8-y700-matrix/v2")
├── matrix_report.md
├── fast/
├── wave1_cold/<shard_id>/
│   ├── <shard_id>.log
│   └── shots/*.png, *.wav
└── wave2_warm/<shard_id>/
    ├── <shard_id>.log
    └── shots/*.png, *.wav
```

报告强制并排展示 `wave1_peak_draws` vs `wave2_peak_draws` 与 `wave1_pso_misses` vs `wave2_pso_misses`，独立审计双波次全部 PNG 与 WAV。

### 8.3 `_vcomp_fork == 0` 根因破案（源码铁证）与 `S3b` 实验分片策略

`S3_XLCombat_VCOMP4` Wave 1（`peak=2890@f2391`）出现 `omp_get_num_procs=3` 但 `_vcomp_fork=0` 的根本原因已从反编译源码完全证毕：

1. `_vcomp_fork`（`0x009D32B8`）全部 3 处调用点（见 [vcomp_openmp_spec.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/vcomp_openmp_spec.md) 与 [dw8_chunk_016.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_016.c#L48558-L50708)）均受 `broadphase + 0x408` 或 `*(uint8_t*)(g_ktgl_ctx + 0x34)` 门控。
2. **`g_ktgl_ctx = *(uint32_t*)0x00AAF1D4`**：[dw8_chunk_011.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_011.c#L52102-L52110) 的 `L_0049B130` 以及 [dw8_chunk_016.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_016.c#L48183-L48234)、`:53233-53240` 每帧都将 `*(uint8_t*)(g_ktgl_ctx + 0x34)` 覆盖写入 `broadphase + 0x408`。
3. **零售版自身写零铁证（[dw8_chunk_011.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_011.c#L51314-L51406)，由 [dw8_chunk_007.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_007.c#L47322) 调用）**：
   - `00499CFC`: `xor ebx, ebx`（`bl = 0`）；
   - `00499DE3`: 写入虚表指针 `0x00A1D5F0`（`:51314`）；
   - `00499E0B`: 乐观置 `*(eax + 0x34) = 1`；
   - `00499E41`: 调用 `L_0049A620`（`:51351`，**成功返回 `al = 1`**）；
   - `00499E48`: `jne L_00499E84`（**初始化成功跳转**）；
   - **`00499E93`: `mov byte ptr [eax + 0x34], bl`（`:51406`，强制将 `g_ktgl_ctx->use_omp` 写回 `0`！）**

**Phase A 诚实口径与双轨策略（消除误杀矛盾）**：
- **默认基线（`DW8_KTGL_FORCE_OMP=0`，零售忠实模式）**：`S3` **不**因 `_vcomp_fork == 0` 失败，改为要求 `omp_get_num_procs >= 3`，并在报告中如实标注 `"vcomp_mode": "RETAIL_ST_COLLISION"`（严禁在 `_vcomp_fork == 0` 时宣称“4x VCOMP 已激活”）。同时在 [vcomp_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vcomp/vcomp_shim.c) 新增独立日志行 `[vcomp] KTGL: ktgl_ctx=0x%08X ktgl_use_omp=%d`，保持原 `[vcomp] Stats:` 格式 100% 向后兼容。
- **独立实验分片 `S3b_XLCombat_ForceOMP1`（`DW8_KTGL_FORCE_OMP=1`）**：在 `dw8_input_script_tick()` 或 [vcomp_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vcomp/vcomp_shim.c#L790) 的 `vc_omp_get_num_procs` 中执行**虚表守卫写入**：
  ```c
  uint32_t ctx = rd32(GVA(0x00AAF1D4u));
  if (ctx >= 0x00010000u && ctx < 0x7FFF0000u &&
      rd32(GVA(ctx + 0x00u)) == GVA(0x00A1D5F0u)) { /* exact vtable set at 0x00499DE3 */
      wr8(GVA(ctx + 0x34u), 1u);
  }
  ```
  `S3b` 硬门禁：`_vcomp_fork > 0`、`mt > 0`、`unique_tasks >= 1`、`(static_init > 0 || dyn_init > 0)`、`vuid == 0`、`sim_viol == 0`、零崩溃/死锁且 `peak_draws` 位于 `S3` 基线的 `±10%` 内。仅当 `S3b` 长期稳定性与画音一致性通过后，才在后续阶段评估转为默认。

### 8.4 已验证客机内存地址表与状态探针 MVP（根除瞬态 `0x00AAEDFE` 陷阱）

| 客机 VA | 类型 | 已验证语义与源码依据 |
| :--- | :--- | :--- |
| `0x00AAEEF4` | `uint32_t ptr` | 3D 战斗/世界管理器指针 `world_mgr`（`!= 0` 表示处于 3D 关卡；[dw8_chunk_000.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_000.c#L124491)） |
| **`world_mgr + 0x08`** | `uint32_t ptr` | **持久态 `collision_mgr` 指针**（[dw8_chunk_075.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_075.c#L3356) `0082F3AA: mov eax, dword ptr [esi + 8]`） |
| `0x00AAEDFE` | `uint8_t` | **【禁用】瞬态作用域标志**：[dw8_chunk_075.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_075.c#L3347) 置 `1` 后仅 30 行即于 `:3377` 清 `0`，在 `Present()` 读取几乎恒为 `0` |
| `0x00AAF1D4` | `uint32_t ptr` | `g_ktgl_ctx` 单例（`+0x34` 为 `uint8_t use_omp`；[dw8_chunk_011.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_011.c#L51406)） |
| `0x00AAECF0` | `uint32_t ptr` | 全局 UI/手柄上下文指针（[dw8_chunk_000.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_000.c#L5811)） |
| `0x00AAECE8` | `uint8_t[2]` | **P1/P2 激活标志数组**（并非菜单/战斗枚举；[dw8_chunk_000.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_000.c#L5819-L5824)） |
| `0x00AAF2C8` | table | 按键绑定表（步长 `0x28`；[y700_glyphs.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/y700_glyphs.c#L143-L179)） |

*`S6` `ExitProcess(0)@f943` 根因定性*：脚本发送 `500:UP:8,560:RETURN:8` 在主菜单首项按 `UP` 循环回绕到底部 `"Quit Game"` 并确认退出，导致 `win32_handle_process_exit` 长跳转至 [main.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/main.c#L479) 前未能打印 `[d3d9] Stats:` 与 `[vcomp] Stats:`。

**状态探针 MVP 挂接点与分类规则**：
挂接于 [dinput8_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/input/dinput8_shim.c#L1179) 的 `dw8_input_script_tick(uint32_t frame)`（由 [d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L4087) 每帧 `Present()` 调用）；同时新增两个 3 行导出 getter：`dw8_d3d9_get_last_frame_draws()`（[d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L473) 旁，当前仅存 `dw8_d3d9_get_frame_count()`）与 `dw8_dshow_is_playing()`（[dshow_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/video/dshow_shim.c)）。

- **持久态信号采样**：`world_mgr = rd32(GVA(0x00AAEEF4))`；`collision_mgr = world_mgr ? rd32(GVA(world_mgr + 0x08u)) : 0u`；可选原子帧计数 `col_ticks_this_frame = __atomic_exchange_n(&g_col_ticks, 0u, __ATOMIC_ACQ_REL)`（未挂载 lifted hook 时干净回退至 `collision_mgr != 0u`）。
- **状态分类机**：
  - `BOOT_FMV`：`movie_playing != 0`
  - `MENU_2D`：`world_mgr == 0 && fdraws < 150`
  - `LOADING_OR_PREP`：`world_mgr != 0 && (collision_mgr == 0 || fdraws < 400)`
  - `WORLD_3D_ACTIVE`：`world_mgr != 0 && collision_mgr != 0 && fdraws >= 400`
  - `COMBAT_PEAK`：`world_mgr != 0 && collision_mgr != 0 && fdraws >= 1500`
- **状态触发规则 DSL（`--state-script`）**：格式 `WHEN <state> [STABLE_FRAMES >= N] [COOLDOWN >= M] [MAX_FIRES K] -> <key:dur|axis|btn>`。`S6` 严禁在主菜单盲发 `UP`；`S3` 在 `COMBAT_PEAK` 连续稳定 `>= 10` 帧后才触发战斗输入并动态抓取 `xl_combat_peak`，彻底根除 Wave 2 时序漂移与 `S6` 误退。状态迁移打印 `[state_sensor] f=%u %s -> %s world=0x%08X col=0x%08X fdraws=%u omp=%u p1=%u`。

### 8.5 `D-08` 离线单测套件规范（`tools/sim/test_phase_a_gates.py` 与 `test_y700_preload_coexist`）

1. **`test_check_dw8_assets`**：构建临时模拟资产目录（含 `Launch.exe`、`LINKDATA.IDX`、`LINKDATA0..3.BIN`、47 个 `H*.bin` 与 4 个 `.dpk`）：（i）全量通过并返回 `d01_mode == "OPTION_B_COMPLETE_47_HBIN"`；（ii）删 `H00001.bin` → 退出 `2`；（iii）将 `H00010.bin` 截为 `0 B` → 退出 `2`；（iv）删 `DW8_DLC_03.dpk` → 退出 `2`。
2. **`test_audit_sim_quality_fixtures`**：（i）回放真实 `~/dw8_parallel_v2/wave1/*/*.log`（或脱敏 fixture），精准还原 Wave 1 合计 `342` 次 `pso_misses`（`S1=6, S2=21, S3=178, S4=12, S5=120, S6=5`）、非零 `depth_dc`/`dram_saved_mb`、`fdm=0`、`cpu_only=0` 与 Wave 2 `prewarm_pso=208`；（ii）合成变异逐项触发硬失败：空 `vk_frames`、缺 `[d3d9] Stats:`、`f943` 提前 `ExitProcess`、`peak_draws = 82 < 1500`、`vuid=1`、`sim_viol=1`、Wave 2 `pso_misses=1`、Wave 2 `peak_draws=82 < 0.70 * 2890`、`S3b`（`force_omp=1`）下 `_vcomp_fork=0`，并断言空帧绝不输出假值（`null`），页眉/页脚/JSON 裁决 100% 一致且 `13 类 / 41 子场景` 动态准确。
3. **`test_y700_preload_coexist`**：8 线程并发 `dlsym("vkGetInstanceProcAddr")` 压测断言 `g_real_gipa` 恒定不自递归；校验 `sysfs` 超集返回 TB323FU 陷阱（`tz59=40`、`tz76=477`、`tz98=64767`）及 `policy0/policy6`/`cpu8=ENOENT`；校验 `openat` 写/相对路径透传；在 Lavapipe 下以 `LD_PRELOAD=liby700_preload.so` 冒烟运行 `dw8_host_y700`（`rc=0`、`vuid=0`、`sim_viol=0`、零 `SIGABRT`）。

---

## 第 9 章：Phase A 严格里程碑（`M1.0` → `M1.6`）、依赖拓扑、回滚熔断开关与逐项打勾进度确认表（Execution Progress Checklist）

### 9.1 里程碑依赖拓扑与关键路径

```mermaid
flowchart TD
    M10["M1.0: 资产装配 D-01 & sim-kit 对齐"]
    M11["M1.1: WP-A1 D3D9 +0x1C 碰撞根除"]
    M12["M1.2: WP-A2 Vulkan Resolve & DRS 0..4"]
    M13["M1.3: WP-A3 Surface 租约 / AudioFocus / D-07"]
    M14["M1.4: WP-A4 跨模块原子写与 .bak 自愈"]
    M15["M1.5: WP-A5 遥测正则 / Wave 隔离 / 状态探针"]
    M16["M1.6: Phase A 联合门禁与 Gate-HW0 前置签核"]

    M10 --> M11
    M10 --> M12
    M10 --> M13
    M10 --> M14
    M11 --> M15
    M12 --> M15
    M13 --> M16
    M14 --> M16
    M15 --> M16
```

*关键路径*：`M1.0 -> M1.2 -> M1.5 -> M1.6`；其中 `M1.1`、`M1.3`、`M1.4` 在 `M1.0` 完成后可完全并行推进。

### 9.2 回滚熔断开关清单（Feature Flags & Kill Switches）

| 环境变量 / 编译开关 | 默认值 | 熔断回滚行为 | 所属工作包 |
| :--- | :--- | :--- | :--- |
| `Y700_PRELOAD_DISABLE` | `0` | 设为 `1` 时旁路 `liby700_preload.so` 全部拦截逻辑 | `M1.0` / `y700-sim-kit` |
| `DW8_VK_ENABLE_DRS` | `0`（显式关闭） | 设为 `0` 时强制锁死原生 `3040×1904`，即使温控 `CRITICAL` 也不降分 | `M1.2` / `WP-A2` |
| `DW8_VK_ALLOW_THERMAL_DRS` | `0` | 设为 `1` 且未显式设 `DW8_VK_ENABLE_DRS` 时才允许紧急温控切至 DRS 档位 `2` | `M1.2` / `WP-A2` |
| `DW8_VK_ASYNC_ENC` | `1` | 设为 `0` 时切换至 `!b.enc_running` 同步直出路径（已统一着色器） | `M1.2` / `WP-A2` |
| `DW8_KTGL_FORCE_OMP` | `0`（零售忠实） | 设为 `1` 时仅对 `S3b` 实验分片执行虚表守卫 `+0x34 = 1`；出问题立即保持 `0` | `M1.5` / `WP-A5b` |
| `DW8_ATOMIC_ENABLE_FAULTS` | 未定义（Release 禁用） | 仅宿主机单测编译期开启故障注入钩子，零线上风险 | `M1.4` / `WP-A4` |

### 9.3 逐项打勾进度确认表（Execution Progress Checklist）

#### `M1.0`：全量资产装配（`D-01 Option B`）、旧缓存清理（`D-06`）与仿真基线对齐
- **前置依赖**：无
- **涉及文件**：`DW8_Canonical/`（新增）、`tools/sim/check_dw8_assets.py`（新增）、清理 `pso_manifest_0x06803003.dw8vk`
- **进度与门禁复选框**：
  - [ ] **`M1.0.1`** 完成 `DW8_Canonical/` 零拷贝符号链接装配（排除 `steamclient*.dll`、`laoquzhang*.dll`、`*.url` 与旧日志；隔离 `dw8_save/`）。
  - [ ] **`M1.0.2`** 实现 `tools/sim/check_dw8_assets.py` 并运行验证：
    `python3 tools/sim/check_dw8_assets.py /mnt/d/BaiduNetdiskDownload/wushuang7/DW8_Canonical build/host_pc/y700_matrix_out/preflight_assets.json`
    **DoD**：退出码 `0`、`hbin_count == 47`、`hbin_total_bytes == 5582332871`、`dlc_count == 4`、`dlc_total_bytes == 12240948416`、`d01_mode == "OPTION_B_COMPLETE_47_HBIN"`。
  - [ ] **`M1.0.3`** 清理历史过期预热文件 `pso_manifest_0x06803003.dw8vk`（`D-06`）。
  - [ ] **`M1.0.4`** 完成 `y700-sim-kit` 对齐差异清单归档（`dlsym` 互斥锁、TB323FU `sysfs` 超集、`profiles/dw8_y700_matrix.json`、`y700_compare_and_calibrate.py` 正则），并确认 `test_y700_preload_coexist` 在 Lavapipe 下返回 `rc=0, vuid=0, sim_viol=0`。

#### `M1.1`：`WP-A1` — D3D9 `+0x1C` 客机对象头碰撞根除（`GAP-P0-01`）
- **前置依赖**：`M1.0`
- **涉及文件**：[d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c)、[smoke_test.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/smoke_test.c)
- **进度与门禁复选框**：
  - [ ] **`M1.1.1`** 新增 `g_glyph_tags[4096]` 侧表及 `d3d9_glyph_tag_get/set/scrub/clear_all`（含 64 槽探测、4096 全表扫描与满表一次性告警）。
  - [ ] **`M1.1.2`** 改造 `alloc_d3d_res:753` 注释、`vk_resolve_surface_id:858` 虚表守卫、`dw8_d3d9_recycle_guest_obj:890` 清理、`tex_UnlockRect:1590`（`level==0u` + 修正优先级）、`dev_UpdateTexture:2754`（去盲拷 + 隔离 2D 上传）、`dev_SetTexture:3178`（双重守卫）。
  - [ ] **`M1.1.3`** 在 [smoke_test.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/smoke_test.c) 实现并接入 `test_d3d9_com_header_no_glyph_collision()`（覆盖 `VolumeTexture 114/128/160`、`UpdateTexture` 跨类型、`CubeTexture`、Pack-7 `#114` 替换与 `g_sc.epoch` 失效、回收复用）。
  - [ ] **`M1.1.4`** 编译并运行 Host 冒烟测试（ASan+UBSan）：
    `./build/host_pc_san/asan_ubsan/dw8_smoke_test --test d3d9_com_header_no_glyph_collision`
    **DoD**：退出码 `0`、`5/5` 子用例全绿、`0` ASan/UBSan 告警。

#### `M1.2`：`WP-A2` — Vulkan `resolve_scene_to_composite` 与 DRS `0..4` 空间超分止血（`GAP-P0-02`、`RC-03`、`RC-07`）
- **前置依赖**：`M1.0`
- **涉及文件**：[sm3_spv_emit.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.h)、[sm3_spv_emit.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.cpp)、[vk_adreno_backend.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_backend.h)、[vk_adreno_internal.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_internal.h)、[vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp)、[vk_adreno_ops.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp)、[MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt)
- **进度与门禁复选框**：
  - [ ] **`M1.2.1`** 在 `sm3_spv_emit` 实现纯 FP32 `DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS = 14`（`key.ps_hash = 0xBEEF0004ULL`），与 `SGSR_V1_5TAP`（`0xBEEF0005ULL`）严格隔离，禁用 1-RT `SGSR2_UPSCALE`（`0xBEEF0002ULL`）。
  - [ ] **`M1.2.2`** 剥离 `resolve_scene_to_composite` 深度附件与 `depth_dc`/`dram_bw_saved_bytes` 误记，将 resolve PSO `key.depth_format` 改为 `VK_FORMAT_UNDEFINED`，扩宽 `composite_rt` 屏障，在 `active_depth_target` 加 `dw8_ktgl_is_ui_pass()` 守卫。
  - [ ] **`M1.2.3`** 统一 `b.enc_running == 1` 与 `== 0` 着色器直出路径（保留 `b.default_sampler`、补齐动态状态设置、双路径与 Blit 回退末尾写 `b.composite_touched_this_frame = 1`）。
  - [ ] **`M1.2.4`** 修复 `drs_changed = (target_level != b.drs_level) || (want_drs != b.telemetry.drs_active)`、落地 5 档偶数对齐表、`depth_copy_w/h` 防御重建、温控不覆盖显式 `DW8_VK_ENABLE_DRS=0`，并核对 `MainActivity.kt:1930` 文案。
  - [ ] **`M1.2.5`** WSL2 Lavapipe VVL 门禁（`DW8_VK_ASYNC_ENC=1` 与 `0` 双跑 `DRS 0->1->2->3->4->0` + `thermal_level=3, ENABLE_DRS=0`）：
    **DoD**：`vuid_errors == 0`、`sim_violations == 0`、零 `OpTypeFloat 16`、`resolve` 不增 `depth_dc`、温控下 `drs_active == 0 && sgsr2_active == 0`。
  - [ ] **`M1.2.6`** RTX 4090 `dzn` 图像质量门禁（`DRS 0->1->2->3->4->0` PPM 捕获对比 `0` 档参考帧）：
    **DoD**：`1..4` 档每档 `PSNR >= 35.0 dB`、返回 `0` 档逐位一致（`inf dB`）、白像素增量 `< 0.1%`、2D UI 锁定 `3040×1904`。

#### `M1.3`：`WP-A3` — Android 16 Surface 租约、音频焦点合规与 `D-07` 预留（`GAP-P0-03`、`GAP-P0-04`）
- **前置依赖**：`M1.0`
- **涉及文件**：[jni_bridge.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp)、[vk_adreno_internal.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_internal.h)、[vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp)、[vk_adreno_ops.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp)、[faudio_backend.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.h)、[faudio_backend.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.c)、[MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt)、[build_apk.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh)、`tests/host_surface_lease_test.cpp`（新增）、`tests/host_audio_focus_test.c`（新增）
- **进度与门禁复选框**：
  - [ ] **`M1.3.1`** 实现 `dw8_window_lease_t` 租约 API、有界 15 ms UI 等待 + `entry.gen >= b.surface_gen` 延迟回收队列、RAII 外层守卫与 `b.surface` 全生命周期绑定；删除重复 `dw8_faudio_set_paused(1)` 并将全部音频暂停调用移出锁外。
  - [ ] **`M1.3.2`** 实现 `AudioFocusRequest(AUDIOFOCUS_GAIN, USAGE_GAME)`、`ACTION_AUDIO_BECOMING_NOISY`（SDK >= 33 `RECEIVER_NOT_EXPORTED`）、`noisyResumeBanner` 显式恢复触发器、`g_pause_reasons` 位掩码与原子 15 ms `-12.0 dB` 余弦闪避（含 `duck_steady_unity` 快路径）。
  - [ ] **`M1.3.3`** 固化 `D-07` 小鸡 X5 Lite 档案常量（`0x3537:0x1116`、死区钩子 `0.06f`、数字/模拟扳机与 `M+A` 注释契约）。
  - [ ] **`M1.3.4`** 运行 `tests/host_surface_lease_test.cpp`（ASan+UBSan 与 TSan 双跑 `1,000` 次抖动压测）：
    **DoD**：`0 UAF`、`0 data race`、`0 lock-order inversion`、`0 leak`、无停顿重绑 `p99 < 20 ms`。
  - [ ] **`M1.3.5`** 运行 `tests/host_audio_focus_test.c` WAV 包络测试：
    **DoD**：闪避稳态 `-12.0 dB ± 0.15 dB`、时长 `15 ms ± 1 block`、最大样本跳变 `< 0.05f`、背景与拔耳机守卫态不误恢复。
  - [ ] **`M1.3.6`** 在 [build_apk.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh) 插入 `llvm-nm` Kotlin/JNI 符号门禁并通过 ARM64 交叉编译：
    **DoD**：`check_arm64_isa.sh` 退出 `0` 且 `MainActivity.kt` 全部 `external fun native*` 匹配导出 `Java_com_dw8recomp_MainActivity_native*`。

#### `M1.4`：`WP-A4` — 跨模块统一五步原子落盘与 `.bak` 自愈恢复层（`GAP-P0-07`）
- **前置依赖**：`M1.0`
- **涉及文件**：`runtime/win32/atomic_file.h`、`runtime/win32/atomic_file.c`、`android/app/src/main/java/com/dw8recomp/AtomicFileUtil.kt`（新增）、[CMakeLists.txt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/CMakeLists.txt)、[CMakeLists.txt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt)、[build_apk.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh)、[kernel32_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/kernel32_shim.c)、[misc_win32_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/misc_win32_shim.c)、[steam_api_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/steam_api_shim.c)、[jni_bridge.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp)、[vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp)、[TouchControlConfig.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/TouchControlConfig.kt)、[MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt)、`tests/host_atomic_file_test.c`（新增）
- **进度与门禁复选框**：
  - [ ] **`M1.4.1`** 实现 `atomic_file.h/.c`（含相对路径 `"."` 目录 sync、单 fd 无撕裂 `.bak` 快照、3 个内置校验器）与 `AtomicFileUtil.kt` 镜像，并接入三个构建脚本。
  - [ ] **`M1.4.2`** 完成全部 7 组持久化写入点迁移（含 [steam_api_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/steam_api_shim.c#L206-L207) 增量补齐、预热解包去 `dst.delete()`、`TouchControlConfig.kt` 去静默重置与 `copyTo` 兜底）。
  - [ ] **`M1.4.3`** 编译并运行 `tests/host_atomic_file_test.c`（`-DDW8_ATOMIC_ENABLE_FAULTS=1 -fsanitize=address,undefined`）：
    **DoD**：步骤 `1..5` 故障注入 `v1` 逐字节不变、`SIGKILL` 子进程零撕裂、8 线程 × 250 次并发写风暴零损坏/零碰撞/零残留 `.tmp`、INI/存档/SPV 校验器自愈 100% 通过。

#### `M1.5`：`WP-A5` — 可信遥测正则、Wave 隔离、`_vcomp_fork` 策略与状态探针 MVP（`GAP-P0-05`、`GAP-P0-06`、`GAP-P2-15`）
- **前置依赖**：`M1.1`、`M1.2`
- **涉及文件**：[audit_sim_quality.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/audit_sim_quality.py)、[run_y700_parallel_matrix.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_parallel_matrix.py)、[d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c)、[dshow_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/video/dshow_shim.c)、[vcomp_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vcomp/vcomp_shim.c)、[dinput8_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/input/dinput8_shim.c)、`tools/sim/test_phase_a_gates.py`（新增）
- **进度与门禁复选框**：
  - [ ] **`M1.5.1`** 更新精确 `RE_VK_FRAME` / `RE_HOST_METRICS` / `RE_VCOMP_STATS` / `RE_TD_DONT_CARE` / `RE_DRAM_SAVED` 正则，删除 `40.85 MB/f` 假回退，统一 `"schema_version": "dw8-y700-matrix/v2"` 单一权威裁决与 `13 类 / 41 子场景` 动态统计。
  - [ ] **`M1.5.2`** 完成 Wave 1（`wave1_cold/`）与 Wave 2（`wave2_warm/`）物理目录隔离，并在报告中并排展示双波次指标对比。
  - [ ] **`M1.5.3`** 落地 `_vcomp_fork==0` 诚实口径（默认 `RETAIL_ST_COLLISION` + `[vcomp] KTGL:` 日志行）及虚表守卫 `DW8_KTGL_FORCE_OMP=1` 实验分片 `S3b_XLCombat_ForceOMP1`。
  - [ ] **`M1.5.4`** 实现持久态客机内存状态探针 MVP（基于 `0x00AAEEF4` + `collision_mgr = world_mgr+0x08` + 两个 3 行导出 getter，弃用瞬态 `0x00AAEDFE`）与 `--state-script` 规则执行器，修复 `S6` 误退与 `S3` W2 时序漂移。
  - [ ] **`M1.5.5`** 运行离线单测套件：
    `python3 -m unittest tools/sim/test_phase_a_gates.py -v`
    **DoD**：`test_check_dw8_assets`（4 断言）与 `test_audit_sim_quality_fixtures`（精确还原 `342` misses、Wave 2 `prewarm_pso=208` 与全部 9 项合成变异硬失败）100% 通过。

#### `M1.6`：Phase A 联合门禁回归与 `Gate-HW0` 前置衔接签核
- **前置依赖**：`M1.3`、`M1.4`、`M1.5`
- **进度与门禁复选框**：
  - [ ] **`M1.6.1`** 使用 `DW8_Canonical/`（47 `H*.bin` + 4 `.dpk`）与 `--state-script` 执行完整双波次仿真矩阵：
    `python3 tools/sim/run_y700_parallel_matrix.py --game-dir /mnt/d/BaiduNetdiskDownload/wushuang7/DW8_Canonical`
    **DoD**：Wave 1 与 Wave 2 全部必须分片无提前 `ExitProcess`、`vuid == 0`、`sim_viol == 0`、Wave 2 `pso_misses == 0`、`wave2_peak_draws >= 0.70 * wave1_peak_draws`、单一权威裁决 `overall_pass == true`。
  - [ ] **`M1.6.2`** 汇总独立评估 `S3b_XLCombat_ForceOMP1` 实验结果（记录 `_vcomp_fork`、`mt`、`unique_tasks` 与 `peak_draws` 偏差，决定是否纳入 Phase C 默认开启）。
  - [ ] **`M1.6.3`** 完成 Android ARM64 全量构建门禁检查（含 `check_arm64_isa.sh`、`llvm-nm` JNI 符号校验与零新增编译告警）。
  - [ ] **`M1.6.4`** 在下表签署 Phase A 关闭确认，正式放行 Phase B & C 仿真闭环工作。

### 9.4 Phase A 整体验收签核单

| 签核项 | 量化阈值（DoD） | 实际结果记录 | 状态 |
| :--- | :--- | :--- | :---: |
| **`D-01` 全量资产预检** | `47` `H*.bin`（`5,582,332,871 B`）+ `4` `.dpk`（`12,240,948,416 B`），exit `0` | 待执行 | `[ ]` |
| **`WP-A1` COM 头防撞** | `smoke_test.c` `5/5` 全绿，ASan/UBSan `0` 告警 | 待执行 | `[ ]` |
| **`WP-A2` Resolve 与 DRS** | Lavapipe 双路径 `vuid==0`；RTX 4090 `dzn` `PSNR>=35.0 dB`、白像素增量 `<0.1%` | 待执行 | `[ ]` |
| **`WP-A3a` Surface 租约** | Host TSan+ASan `1,000` 次压测 `0 UAF/race/leak`，重绑 `p99 < 20 ms` | 待执行 | `[ ]` |
| **`WP-A3b` AudioFocus 合规** | WAV 闪避 `-12.0±0.15 dB / 15 ms`，`llvm-nm` JNI 符号 `100%` 匹配 | 待执行 | `[ ]` |
| **`WP-A4` 原子写与自愈** | 故障注入 `1..5` + `SIGKILL` + 8 线程风暴 `0` 撕裂/`0` 残留 `.tmp` | 待执行 | `[ ]` |
| **`WP-A5` 遥测与探针** | `test_phase_a_gates.py` 全绿；Wave 1/2 隔离；单一权威裁决 `PASS` | 待执行 | `[ ]` |
| **Phase A 总评与放行** | 以上 7 项全部 `[x]` 且无未决 P0 缺陷 → **放行 Phase B & C（仍保持零真机）** | 待执行 | `[ ]` |
