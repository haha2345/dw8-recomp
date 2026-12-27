# 联想拯救者 Y700 第五代（TB323FU）《真·三国无双 7 with 猛将传》Phase A 止血、本地可观测与数据安全详细实施方案与里程碑（v2.0 Swarm 源码级核验定版）

> [!IMPORTANT]
> **文档状态、基线指纹与验证铁律（v2.0 权威定版）**
> - **文档状态**：Implementation-Ready Specification **v2.0（Swarm 源码级交叉核验定版）**；v1.0 原始快照已完整归档于同目录 [Y700_Phase_A_止血与可信观测详细实施方案与里程碑_v1.0_归档.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/archive/Y700_Phase_A_止血与可信观测详细实施方案与里程碑_v1.0_归档.md)（`110,546 B`，SHA-256 `57D2A13DAA47F6A0F40B2839EA4E86756A2447AE1B60D60DCE79C8BD7524FDEF`）。
> - **项目定位**：**个人独享旗舰移植工程** —— 仅个人自用、绝不对外分发、不上架应用商店、仅针对唯一目标硬件 **`Lenovo Legion Y700 Gen 5（TB323FU）`** 做商业级稳定性与画音操控品质定制（豁免商店审核、版权法务、多机型适配、云端遥测与 RAR5 在线流式解压）。
> - **目标平台指纹**：`SM8850P`（`ro.board.platform=canoe`，Oryon 2 Prime `CPU 6..7` @ `4.61 GHz` + 6 Perf `CPU 0..5` @ `3.63 GHz`，无小核）、Adreno 840（`0x5143:0x44050A31`, Vulkan `1.4.295`, `driverVersion=0x8034A01F`）、内核可见内存 `10.98 GiB` + ZRAM `12.00 GiB`、Linux `6.12.30-android16`（页大小 `4096 B`）、Android 16 / ZUXOS `2.0.12.088`（`compileSdk=36`, `targetSdk=36`, `minSdk=29`, `ndkVersion=28.2.13676358`）、8.8" `3040×1904` 16:10 面板（`modeId=1` `120.00 Hz` / `modeId=5` `60.00 Hz`，四角圆角 `22 px`）、`aw-haptic-hv` 线性马达、Dolby Atmos（`dap`）、双 USB-C 旁路供电、主测试手柄 **`GameSir X5 Lite`（`0x3537:0x1116`）**。
> - **代码仓与持久证据基线**：Git `HEAD = 88756cb97bc57253c30708f9f34479e60801cd0d` + 工作区 **`97`** 项 RP6→Y700 未提交变更。v1.0 中全部临时会话编号已替换为仓内持久证据：
>   - 总方案基线：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md)
>   - 真机探测与系统转储：[Y700_DEVICE_AND_DRIVER_PROFILE.md](file:///d:/BaiduNetdiskDownload/wushuang7/y700_tablet_pack/y700_tablet_pack/Y700_DEVICE_AND_DRIVER_PROFILE.md)、[MANIFEST_EXTRA.md](file:///d:/BaiduNetdiskDownload/wushuang7/y700_extra_dump/y700_extra_dump/MANIFEST_EXTRA.md)
>   - 标定仿真工作流与 VCOMP 规范：[y700_wsl2_calibrated_sim_workflow.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/y700_wsl2_calibrated_sim_workflow.md)、[vcomp_openmp_spec.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/vcomp_openmp_spec.md)
>   - 实测标定模型：`/home/xx/workspace/y700-sim-kit/device_profile/y700_calibrated_perf_model.json`（**`model_version: 2`**，4 特征，基于 `2128×1332` 标定，GPU MAPE **`5.3%`** / Watts MAPE **`6.18%`**）
> - **验证边界（`D-08` 硬锁）**：**Phase A → Phase B → Phase C 全周期 100% 在本地 WSL2 已标定仿真环境闭环**（Host ASan/UBSan/TSan + Lavapipe VVL + RTX 4090 `dzn` + NDK ARM64 交叉编译与静态门禁），**零真机依赖**。物理 `TB323FU` 平板仅在 Phase A–C 全部闭环后、于 **`Gate-HW0`（Phase D 入口）** 首次接入。

---

## 第 1 章：全局决策定版基线（`D-01`–`D-12`）与全周期路线图重排

本章对齐总方案 v2.0 与 `2026-12-27` 源码审计结论，完整锁定全部 12 项全局决策（`D-01`–`D-12`），纠正 v1.0 中 `D-02`（比例公式与黑边方向）、`D-04`（刷新率双路径）、`D-05`（永久个人证书与外部备份）、`D-06`（分级画质阈值）及缺失 `D-09`–`D-12` 的偏差。

### 1.1 已锁定全局决策基线表（`D-01`–`D-12`）

| 决策编号 | 决策议题 | 定版结论与量化规格 | 对 Phase A 的直接约束与落地项 |
| :---: | :--- | :--- | :--- |
| **`D-01`** | **47 个 `H*.bin` HD FMV（`5.20 GiB`）** | **Option B（全量 `25.37 GiB` 资产）**：必须含 `DW8/RES/` 全部 **47 个 `H*.bin`**（`H00000..H00047`，无 `H00035.bin`，共 `5,582,332,871 B`）与全部 **4 个 `.dpk`**（`12,240,948,416 B`）。严禁回退 SD 动画。 | `DW8_Canonical/` 与 `tools/sim/check_dw8_assets.py` 已存在；Phase A 补齐 `y700_parallel_runner.py` 强制预检接入与单测。 |
| **`D-02`** | **默认屏幕比例策略** *(v2.0 核心纠偏)* | **默认 `16:10 Vert+`**：`16:10`（`1.59664`）窄于 `16:9`（`1.77778`），**保持 `m[0]` 不变，将 `m[5] *= 0.89811`**（上下视野 **`+11.35%`**），并按 D3D9 行向量约定同步缩放 `InvViewProj`（或经扩展 push constant 下发 `ndc_scale`）。**`16:9` 模式为 `3040×1710` 上下各 `97 px` letterbox**，无横向黑边。 | Phase A 在 `WP-A2` 仅固化 3D/2D UI 视口裁剪分离，并修正 [MainActivity.kt:1930](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt#L1930) 文案为诚实描述 **`16:10 视口（待 Vert+）`**；真 `Vert+` 在 Phase B（`GAP-P1-05`）激活并须先抓帧验证 DW8 是否上传独立 `Proj` 或预乘 `ViewProj`/`WVP`。 |
| **`D-03`** | **阴影分辨率双档策略** | 电池放电默认 **`2048×2048`** + 旋转泊松 PCF；AC-Bypass 插电自动升档 **`4096×4096`**（均 `D24S8`）。 | Phase A 仅保证阴影附件在 DRS `0..4` 切换与 `depth_copy_img` 重建时不崩溃、`VUID == 0`。 |
| **`D-04`** | **刷新率与插帧双路径** | **Eco 档**请求 **`modeId=5` 原生 `60.00 Hz`**（降低一半显示扫描功耗）；**Balanced / Bypass 档**使用 **`modeId=1` `120.00 Hz 2:1`** 锁 `60 FPS`；`120 FPS` 相机插帧仅 AC-Bypass 可选开启。 | Phase A 保持 `60 FPS` 节拍口径不变，并在 `M1.0` 评估 `3040×1904` 标定预测 **`7.60 W > 7.0 W`** 时，明确把 Eco `60 Hz` / DRS 作为后续降耗备选手段。 |
| **`D-05`** | **永久个人签名与存档时光机** | 统一版本号 **`1.0.0-y700`**；锁定永久唯一 **`~/.dw8_y700_personal.jks`**（`DW8_KEYSTORE_PATH`），缺失即硬失败，**严禁回退 `debug.keystore`**；启用 **`/sdcard/DW8_Backups/saves/` 10 槽 SHA-256 滚动备份**。 | Phase A 在 **`WP-A7`（`M1.7`）** 与 **`WP-A4`（`M1.4`）** 完整落地，含构建硬失败门禁、`apksigner` 证书指纹校验与 Host 模拟目录备份单测。 |
| **`D-06`** | **桌面 DXVK 预言机与分级画质阈值** | 保留 `DW8_ENABLE_DXVK_NATIVE` 作 **1:1 确定性 Oracle（`SSIM >= 0.985` / `PSNR >= 35.0 dB`）**；**废止**对 DRS `1..4` 空间超分套用固定 `35 dB` 的错误指标，改用 **§5.5 分级阈值表**（`DRS 4` 为 `SSIM >= 0.85` / `PSNR >= 24.5 dB`）。已核验过期文件 `pso_manifest_0x06803003.dw8vk` **已不存在**。 | Phase A `WP-A2` 按 §5.5 分级表执行 RTX 4090 `dzn` 回归；`M1.0` 仅做 `pso_manifest_0x06803003.dw8vk` 零残留复核。 |
| **`D-07`** | **主测试手柄与双域振感** | 锁定 **`GameSir X5 Lite`（`0x3537:0x1116`）** + 触控 + Xbox/DualSense，区分外设与机身 `aw-haptic-hv` 双震动域。 | Phase A 在 `WP-A3` 固化硬件档案常量、霍尔摇杆默认死区桩与双 USB-C 旁路供电拓扑说明。 |
| **`D-08`** | **仿真先行与真机介入闸门** | **Phase A → Phase B → Phase C 全部 100% 在本地 WSL2 已标定仿真环境验收，`Gate-HW0`（Phase D 入口）才首次接入 `TB323FU`**。 | Phase A 全部里程碑 **`M1.0`–`M1.8`** 必须具备 100% 确定性零真机 DoD，绝不出现“待真机验证”阻塞项。 |
| **`D-09`** | **资产存取路径与权限** | 保留 `MANAGE_EXTERNAL_STORAGE` 直读 `/sdcard/DW8`（或 TF 卡），**豁免**压缩 RAR5 在线解压与 SAF FD 虚拟挂载。 | Phase A 不引入 RAR5 流式解压或 SAF FUSE 封装，零性能拖累。 |
| **`D-10`** | **纯本地全链路可观测性** | 不搭云端 Crashpad/Sentry；**100% 本地取证**（信号捕获、`8 MiB` `mmap` 日志、看门狗、纯 Vulkan 1.0 面包屑、`ApplicationExitInfo`、`build-id` 归档、`symbolize_crash.py`、一键诊断 ZIP、`debug-repro` HWASan）。 | Phase A 新增 **`WP-A6`（第 9 章 / `M1.6`）** 全量落地（含 `-ffixed-x28` 安全规范与 BOLT `--update-debug-sections`）。 |
| **`D-11`** | **免手动测试策略** | Phase A 落地遥测硬门禁、Wave 隔离、状态探针 MVP（`GAP-P0-06a`）；Phase C 落地确定性机器人、`~280` 场景 DSL 与每晚 HTML 报告；Phase D 跑 ADB L3 无人值守套件。 | Phase A `WP-A5`（`M1.5`）完成可信遥测与 `0x00AAEEF4` 状态探针基座。 |
| **`D-12`** | **超越原版增强默认值** | 改变原版上限/AI/高功耗的特性（`1.25×/1.5×` 兵力、`lod_scale`、HDR10 `750 nits`、`120 FPS` 插帧）**默认关闭，局内抽屉可选开启**。 | Phase A 保持全部增强开关默认关闭，确保基线最稳、最忠实原版。 |

### 1.2 全周期路线图重排（`D-08`：A → B → C 全仿真闭环 → `Gate-HW0` → D → E）

```mermaid
flowchart LR
    PA["Phase A: 止血 / 本地可观测 / 数据安全<br/>(100% 仿真 + Host + NDK, M1.0..M1.8)"]
    PB["Phase B: Vert+ / 全量着色器 / 音视频 / 操控<br/>(100% WSL2 仿真 + VVL + dzn)"]
    PC["Phase C: 确定性机器人 & L0–L2 全内容<br/>(WSL2 6路并行 ~280 场景)"]
    HW0["Gate-HW0: 首次接入 TB323FU 真机标定"]
    PD["Phase D: 真机 ADB L3 无人验收 & 30m 热浸泡"]
    PE["Phase E: 实测驱动优化 & 可选超越增强<br/>(HW PGO / BOLT / Tile / FDM)"]

    PA --> PB --> PC --> HW0 --> PD --> PE
```

**`Gate-HW0`（Phase D 入口）前置放行条件**：
1. Phase A 里程碑 `M1.0`–`M1.8` 全部签核，**`GAP-P0-01`–`GAP-P0-09`** 与 **`GAP-P2-08/14/15`** 全部清零。
2. Phase B（`16:10 Vert+`、全量 `LINKDATA/DPK` 着色器与 `options_hash32`、`pipelineCacheUUID` 校验、音视频/操控修复、`cg_cluster <= 75` TU）与 Phase C（确定性回放、DXVK 1:1 `SSIM >= 0.985` / `PSNR >= 35.0 dB`、Wave 2 `pso_misses == 0`、`~280` 场景 `NAV_FAIL == 0`、L2 VVL `VUID == 0`）全部仿真通过。
3. 永久个人证书 `~/.dw8_y700_personal.jks` 已生成并离线备份，`build/symbols/<build-id>/` 符号归档完整，`check_arm64_isa.sh`、`llvm-nm` JNI 符号门禁、`aapt2 dump xmltree` 游戏豁免门禁、`apksigner` 证书指纹门禁全部通过。

---

## 第 2 章：Phase A 止血与可信观测总览、文件改动边界矩阵与「零真机依赖」验证原则

Phase A v2.0 由七大工程工作包（**`WP-A1`–`WP-A7`**）组成，完整覆盖总方案 v2.0 分配给 Phase A 的全部 **`GAP-P0-01..09`** 与 **`GAP-P2-08/14/15`**。

### 2.1 工作包与缺陷编号映射总表

| 工作包 | 覆盖缺陷 / 决策 | 核心工程目标 | 核心验证方式（100% 零真机） |
| :--- | :--- | :--- | :--- |
| **前置与对齐（`M1.0`）** | `D-01`、`D-06`、`y700-sim-kit` v2 | 核验 `model_version: 2`（`5.3% / 6.18%` MAPE）、明确 `3040×1904` **`7.60 W`** 预算风险、修复 `y700_preload.c` NULL 守卫与 `y700_parallel_runner.py` 预检接入、复核过期 `.dw8vk` 已清 | `check_dw8_assets.py`、`test_y700_preload_coexist`、`test_phase_a_gates.py` |
| **`WP-A1`（第 4 章）** | `GAP-P0-01` | 将 `glyph_spr` 移出 D3D9 32B 头 `+0x1C` 至 `g_glyph_tags[4096]` 侧表并加固全部 23 处引用与 `g_vtbl_texture` 双重守卫 | `host_pc/smoke_test.c` `test_d3d9_com_header_no_glyph_collision()`（5/5 用例 + ASan/UBSan） |
| **`WP-A2`（第 5 章）** | `GAP-P0-02`、`RC-03`、`RC-07`、`D-02`、`D-06` | 统一 `resolve_scene_to_composite` 双路径、剥离错误深度附件与 1-RT SGSR2（含修复 `get_or_build_sgsr2_pso` `rt_count=0`）、上线纯 FP32 `SPATIAL_CR_CAS`、诚实化 `MainActivity.kt:1930` 文案 | Lavapipe VVL (`VUID==0`) + RTX 4090 `dzn` **分级画质阈值门禁** |
| **`WP-A3`（第 6 章）** | `GAP-P0-03`、`GAP-P0-04`、`GAP-P0-08`、`D-07` | `WP-A3a` `ANativeWindow` 引用计数租约；`WP-A3b` `AudioFocus`/`NOISY` 位掩码与 **`duck_pos=duck_target=duck_len` 正确初始化** + `-12 dB` 闪避；`WP-A3c` **`android:appCategory="game"` + `resizeableActivity="false"`**；固化小鸡 X5 Lite 档案 | Host TSan+ASan `1,000` 次表面抖动压测 + WAV 包络测试 + `llvm-nm` JNI 门禁 + `aapt2 dump xmltree` 静态门禁 |
| **`WP-A4`（第 7 章）** | `GAP-P0-07`、`GAP-P2-08`、`D-05` | `atomic_file.h/.c` + `AtomicFileUtil.kt` 五步原子落盘与单 fd `.bak` 自愈（**含漏项 `vk_adreno_core.cpp:2884`**）+ `/sdcard/DW8_Backups/saves/` 10 槽 SHA-256 滚动备份 | Host 1..5 步故障注入 + `SIGKILL` + 8 线程并发风暴 + 模拟目录备份/轮转/回滚单测 |
| **`WP-A5`（第 8 章）** | `GAP-P0-05`、`GAP-P0-06a`、`GAP-P2-15` | 修复 `audit_sim_quality.py` 剩余漏洞（`premature_exit`/`d3d9_stats_seen`/`mpix_3d`/假 MAPE `2.35/2.42`/`SHARD_MIN_PEAK_DRAWS`）、对齐 `13/41` 裁决、落地 `S3b` 与 `--state-script` 状态探针（移除 `dinput8_shim.c:1180` 提前返回） | `tools/sim/test_phase_a_gates.py` 真实日志与变异单测 |
| **`WP-A6`（第 9 章）** | **`GAP-P0-09`**、`D-10` | `-ffixed-x28` 安全信号崩溃处理器、全线程 `64 KiB` `sigaltstack`、`8 MiB` `mmap(MAP_SHARED)` 环形日志、看门狗、`hitches.jsonl`、**纯 Vulkan 1.0 `vkCmdFillBuffer` GPU 面包屑**、`ApplicationExitInfo`、诊断 ZIP、`debug-repro` HWASan、`-Wl,--build-id=sha1` + BOLT **`--update-debug-sections`** + `symbolize_crash.py` | `--inject-crash=segv\|abrt\|hang` + `SIGKILL` 日志存活 + 端到端 `symbolize_crash.py` + `llvm-readelf -n` 构建门禁 |
| **`WP-A7`（第 10 章）** | **`GAP-P2-14`**、`D-05` | 强制 `~/.dw8_y700_personal.jks`（缺失即硬失败，禁回退 `debug.keystore`）、`apksigner` 证书指纹门禁、统一 `1.0.0-y700`、移除 FFmpeg `--cpu=armv8.2-a`、`build_apk.sh` 默认切 `DW8_Canonical` | 缺证书构建必失败断言 + `apksigner` SHA-256 指纹校验 + `check_arm64_isa.sh` |

### 2.2 严格文件改动边界矩阵（Modify / New / Already-Done / Read-Only）

下表已按 `2026-12-27` 实盘代码状态更新：**解冻**需最小化修改的 `y700-sim-kit` 文件，**精确标注已存在/已完成项**防止重复开发，并补充 `WP-A3c` / `WP-A6` / `WP-A7` 全部涉及文件。

| 分类 | 文件路径 | 状态 | 改动职责与精确约束 |
| :--- | :--- | :--- | :--- |
| **修改** | [d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c) | 允许 | `WP-A1` `g_glyph_tags[4096]` 侧表、全部 **23 处** `+0x1C` 审计改造与 `g_sc.epoch` 失效；`dw8_d3d9_get_last_frame_draws()` **已存在于 `:477-479`（勿重复新增）** |
| **修改** | [smoke_test.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/smoke_test.c) | 允许 | `WP-A1` 新增 `test_d3d9_com_header_no_glyph_collision()`；同步标注 `:1249,:1259` 过时 `hor_plus` 注释待 Phase B 更新 |
| **修改** | [sm3_spv_emit.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.h)、[sm3_spv_emit.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.cpp) | 允许 | `WP-A2` 新增纯 FP32 `DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS = 14`，保留 `10`/`11` 枚举占位给 Phase E 双 RT SGSR2 |
| **修改** | [vk_adreno_backend.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_backend.h)、[vk_adreno_internal.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_internal.h) | 允许 | `WP-A2` `drs_level`、`TextureObj`（**`:458`**）加 `depth_copy_w`/`h`；`WP-A3a` 加 `surface_gen`/`surface_win_lease`；`WP-A6` 加 `vkCmdFillBuffer` GPU 面包屑环缓冲成员 |
| **修改** | [vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp) | 允许 | `WP-A2` `drs_changed`/温控/5 档表；`WP-A3a` 租约与销毁 `b.surface`；`WP-A4` 预热缓存原子写（**含漏项 `:2884` `pipeline_cache_0x%08X.cache`**）；`WP-A6` `VK_EXT_device_fault` 探测入 `candidate_exts`（按能力守卫） |
| **修改** | [vk_adreno_ops.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp) | 允许 | `WP-A2` 统一双路径、去深度附件、`depth_format=UNDEFINED`、`composite_touched_this_frame=1`、`active_depth_target` UI 守卫、修复/禁用 `get_or_build_sgsr2_pso`（`:1017-1029`）`key.rt_count=0` 漏洞；`WP-A3a` 锁外租约；`WP-A6` 写入 `vkCmdFillBuffer` 面包屑与 `hitches.jsonl` |
| **修改** | [jni_bridge.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp) | 允许 | `WP-A3a` 租约 API、延迟回收队列、音频锁外调用与去重（`:1167` & `:1174`）；`WP-A3b` `nativeSetAudioFocusState`；`WP-A4` `dw8_config.ini` 原子写 + 异步备份触发；`WP-A6` 注册 `sigaltstack` / 崩溃处理器 / 诊断包打包 JNI |
| **修改** | [faudio_backend.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.h)、[faudio_backend.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.c) | 允许 | `WP-A3b` 复合 `g_pause_reasons` 位掩码、**`duck_pos = duck_target = duck_len`（`720`）显式初始化**与 15 ms `-12 dB` 余弦闪避 |
| **修改** | [AndroidManifest.xml](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/AndroidManifest.xml) | 允许 | `WP-A3c`（`GAP-P0-08`）：`<application>` 增 `android:appCategory="game"`；`<activity>` 显式声明 `android:resizeableActivity="false"` |
| **修改** | [MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt) | 允许 | `WP-A2` `:1930` 诚实文案（去 `Hor+`）；`WP-A3b` `AudioFocus`/`NOISY`/`noisyResumeBanner`；`WP-A4` 预热与导入原子写（`:466/:501/:510`、`importSaveFromUri:2216/:2247`）+ 10 槽备份恢复 UI；`WP-A6` `ApplicationExitInfo`、`UncaughtExceptionHandler`、诊断 ZIP 导出与 Mark Issue；`D-07` X5 Lite 常量 |
| **修改** | [TouchControlConfig.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/TouchControlConfig.kt) | 允许 | `WP-A4` `save()`（**`:346-357`**，非 `:337` `load()`）接入 `AtomicFileUtil.writeAtomic()` 与 `.bak` 回退 |
| **修改** | [kernel32_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/kernel32_shim.c)、[misc_win32_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/misc_win32_shim.c)、[steam_api_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/steam_api_shim.c) | 允许 | `WP-A4` / `GAP-P2-08` 接入 `atomic_file` 与 `.bak` 自愈恢复 + 存档落盘后镜像 10 槽外部备份（`reg_save_config_ini:217-240`、`steam_api_shim.c:206-207` 补齐唯一 `.tmp`/`.bak`/`fsync_parent_dir`） |
| **修改** | [dshow_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/video/dshow_shim.c)、[vcomp_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vcomp/vcomp_shim.c)、[dinput8_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/input/dinput8_shim.c) | 允许 | `WP-A5` 导出 `dw8_dshow_is_playing()`、`[vcomp] KTGL:` + `DW8_KTGL_FORCE_OMP=1`；**移除 `dinput8_shim.c:1180` 提前返回守卫**以便 `--state-script` 独立生效 |
| **修改** | [main.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/main.c) | 允许 | `WP-A5` 修复 `:214` 硬编码 `mpix_3d = 3040*1904/1e6`（改为实际 DRS 3D RT 尺寸）；`WP-A6` 新增 `--inject-crash=segv\|abrt\|hang` |
| **修改** | [CMakeLists.txt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/CMakeLists.txt)、[CMakeLists.txt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt)、[m1_sources.cmake](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/cmake/m1_sources.cmake)、[build.gradle.kts](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/build.gradle.kts)、[build_apk.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh)、[build_android_arm64.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_android_arm64.sh)、[build_ffmpeg_arm64.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_ffmpeg_arm64.sh) | 允许 | 注册 `atomic_file.c`；**`dw8_crash_handler.c` 单独无 `-ffixed-x28` 编译**（将 `DW8_USE_FIXED_X28=1` 限制为 `dw8_runtime` `PRIVATE`）；补 `-Wl,--build-id=sha1`、`-gline-tables-only -fno-omit-frame-pointer`、BOLT **`--update-debug-sections`**、pre-strip `build/symbols/<build-id>/` 归档、`llvm-readelf -n` / `llvm-symbolizer` / `aapt2 dump xmltree` / `llvm-nm` / `apksigner` 门禁；`1.0.0-y700` 版本统一、强校验 `.jks`、新增 `debug-repro`（HWASan）flavor、去 FFmpeg `--cpu=armv8.2-a`、`build_apk.sh:69-72` 默认切 `DW8_Canonical` |
| **修改** | [audit_sim_quality.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/audit_sim_quality.py)、[run_y700_parallel_matrix.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_parallel_matrix.py)、[run_y700_calibrated_sim.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh) | 允许 | `WP-A5` 修复 `premature_exit`/`d3d9_stats_seen` 漏判、`mpix_3d` DRS 计算、`2.35/2.42` 假回退 MAPE、`"1520x952"` 错注释、`SHARD_MIN_PEAK_DRAWS` 对齐、`13/41` 注释与 `verdict` 单一裁决、Wave 2 worker 参数与 Wave 1 PNG 审计 |
| **修改（解冻）** | `y700-sim-kit/profiles/dw8_y700_matrix.json`、`y700-sim-kit/tools/y700_compare_and_calibrate.py`、`y700-sim-kit/tools/y700_parallel_runner.py`、`y700-sim-kit/src/y700_preload.c` | 允许（最小范围） | `matrix.json` 补齐预热双波次环境变量/`S3b`/`--state-script`；`compare_and_calibrate.py` 保留正则组 `8..11`；`parallel_runner.py` 强制调用 `check_dw8_assets.py`；`y700_preload.c` **仅补 NULL 守卫**（`:1100,1117,1145,1164,1183,1221`） |
| **已存在/复核** | [check_dw8_assets.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/check_dw8_assets.py)、`DW8_Canonical/` | 只验证 | **已建成**（90 行，`run_y700_parallel_matrix.py:1098-1105` 与 `run_y700_calibrated_sim.sh:81-83` 已调用）；仅纳入 `test_phase_a_gates.py` 回归 |
| **新建** | `runtime/win32/atomic_file.h/.c`、`android/app/src/main/java/com/dw8recomp/AtomicFileUtil.kt`、`runtime/win32/save_backup.h/.c`（或合并于 `atomic_file`） | 新增 | `WP-A4` 五步原子写、`.bak` 自愈与 10 槽外部存档时光机 |
| **新建** | `runtime/debug/dw8_crash_handler.h/.c`、`tools/debug/symbolize_crash.py` | 新增 | `WP-A6`（`GAP-P0-09`）`-ffixed-x28` 安全崩溃捕获、`8 MiB` 环形日志、看门狗、GPU 面包屑与符号化脚本 |
| **新建** | `tools/sim/test_phase_a_gates.py`、`tests/host_surface_lease_test.cpp`、`tests/host_audio_focus_test.c`、`tests/host_atomic_file_test.c`、`tests/host_crash_observability_test.c` | 新增 | 100% 零真机确定性单元测试、故障注入与 Sanitizers 压测 |
| **禁止改动** | `generated/chunks/*.c`（只读）、`shaders_v1.dw8spv`（格式不变）、`y700_glyphs.c`（哈希表不变） | **严禁** | 客机反编译产物与现有 SPV 格式（magic `0x56505338`）保持只读 |
| **P1 延后** | [archive_vfs.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/archive_vfs.c) | 延后 | `:1976` `rename` 缺 `fsync_parent_dir` 记录为后续 P1 跟踪项 |

### 2.3 「零真机依赖」验证原则（Four-Pillar Sim-Only Matrix）

1. **内存、并发与崩溃自证（Host Sanitizers）**：`WP-A1`/`WP-A3a`/`WP-A4`/`WP-A6` 在宿主机通过 `-fsanitize=address,undefined`、`-fsanitize=thread` 及 `--inject-crash` 达成 `0 UAF / 0 data race / 0 lock-order inversion / 0 leak` 与精确符号化还原。
2. **Vulkan 规范与同步正确性（Lavapipe VVL）**：`WP-A2` 与 `WP-A6` 面包屑在 WSL2 Lavapipe + `VK_LAYER_KHRONOS_validation`（含 sync validation）上遍历 `DW8_VK_ASYNC_ENC=1/0`，达成 `vuid_errors == 0`、`sim_violations == 0`。
3. **图像质量分级回归（RTX 4090 `dzn`）**：**严格先过 Lavapipe VVL 再跑 `dzn`**，执行 `DRS 0->1->2->3->4->0` 分级 `SSIM/PSNR` 与白像素增量 `< 0.1%` 校验。
4. **Android ABI、豁免、签名与符号归档（NDK Static Gates）**：`build_apk.sh` 一次执行 `check_arm64_isa.sh`、`llvm-nm` JNI 匹配、`aapt2 dump xmltree` 游戏豁免、`llvm-readelf -n` `NT_GNU_BUILD_ID` 存活、`llvm-symbolizer` 热/冷符号冒烟、`apksigner` 个人证书 SHA-256 指纹断言。

---

## 第 3 章：统一仿真套件 `~/workspace/y700-sim-kit` 实时状态（`2026-12-27`）、v2 标定模型与 `25.37 GiB` 资产门禁

本章已按 `2026-12-27` 实盘核验全面刷新，清除 v1.0 中已经修复的陈旧风险项，聚焦真实剩余漏洞与 **`3040×1904` 功耗超标预警**。

### 3.1 `2026-12-27` 已修复 / 已建成清单（从 TODO 移除，勿重复开发）

1. **`y700-sim-kit/src/y700_preload.c` 并发锁与防递归**：`g_vk_wrap_mtx` 已保护 `g_real_gipa`、`g_real_enum_dev_exts`、`g_real_create_dev`、`g_real_get_props*`、`g_real_gdpa`、`g_real_alloc_mem`、`g_real_free_mem`，含 `if (!g_real_gipa)`（`:1221-1228`）与自递归检查（`:903-1055`）。
2. **`y700-sim-kit/src/y700_sim.c:1005-1035` TB323FU 温控陷阱**：已完整具备 `tz59=40`、`tz74=3994`、`tz76=477`、`tz62/68/71/80/82/84=0`、`tz56/58=105000`、`tz98=64767`、`24..27=30100`、`36..46=29400`。
3. **双份 allowlist 风险在 Host/WSL2 已消除**：[CMakeLists.txt:46-66](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/CMakeLists.txt#L46-L66) 检出 kit 时定义 `DW8_USE_Y700_SIM_KIT=1` 并链接 `liby700_sim.a`；Android 端仅编译 `runtime/sim/y700_sim.c` 无 `liby700_preload.so`。（仅当 Host 回退内置 `y700_sim.c` 且强设 `LD_PRELOAD` 时才可能复现。）
4. **`tools/sim/check_dw8_assets.py`**：已存在（90 行），且已接入 `run_y700_parallel_matrix.py:1098-1105` 与 `run_y700_calibrated_sim.sh:81-83`。
5. **遥测正则与假常量回退清除**：[audit_sim_quality.py:570-605](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/audit_sim_quality.py#L570-L605) 已匹配 `RE_VK_FRAME` / `RE_HOST_METRICS` / `RE_VCOMP_STATS` / `RE_TD_DONT_CARE` / `RE_DRAM_SAVED` 并移除 `40.85 MB/f` 假回退（`:759-778` 返 `None`）；`y700_compare_and_calibrate.py:290-297` `RE_DW8_VK` 已含可选组 `8..11`。
6. **`dw8_y700_matrix.json` 基础路径与波次隔离**：`default_game_dir` 已指向 `/home/xx/workspace/DW8_Canonical`，已含 `DW8_AUDIO_DUMP_WAV` 与多抓帧点；`run_y700_parallel_matrix.py:1172-1208` 已镜像至独立 `wave1_cold/`、`wave2_warm/`、`fast/`。
7. **`dw8_d3d9_get_last_frame_draws()`**：已存在于 [d3d9_shim.c:477-479](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L477-L479)。
8. **`pso_manifest_0x06803003.dw8vk`**：全仓扫描已不存在（仅存现行 `build/android_arm64/prewarm/pso_manifest_0x8034A01F.dw8vk`）。

### 3.2 `y700_calibrated_perf_model.json` v2 权威参数与 **`3040×1904` 功耗预警**

| 字段 | 实时值（`model_version: 2`） | 旧文档陈旧错误值（严禁再用） |
| :--- | :--- | :--- |
| **标定参考分辨率** | **`2128×1332`（`2.834 MPix`）** | `1520×952` |
| **GPU 回归特征（4 维）** | `["1.0", "mpix_3d", "fdraws_k", "active_ib_k"]`<br/>权重 `[1.5, 1.55137, 0.67301, 1.08302]` | 3 特征 v1 |
| **功耗回归特征（4 维）** | `["1.0", "mpix_3d", "fdraws_k", "pred_gpu_ms"]`<br/>权重 `[1.75, 0.25, 0.57301, 0.31361]` | 3 特征 v1 |
| **CPU 换算系数** | `k_prod_cpu_host_to_y700 = 0.9712`, `k_enc_cpu_host_to_y700 = 0.9471` | 旧常数 |
| **模型实测精度（vs 旧模型）** | **GPU MAPE `5.3%`（max `13.97%`），Watts MAPE `6.18%`（max `9.12%`）**<br/>（旧模型：`54.68% / 42.22%`） | `5.61% / 10.85%`（`52.79% / 41.06%`）及 `audit_sim_quality.py` 假回退 `2.35% / 2.42%` |

> [!CAUTION]
> **原生 `3040×1904` 功耗预算预警（关键工程发现）**：实测 JSON 中 `dw8_3040x1904_sanity`（`1070 draws, 823 IB, 5.788 MPix`）预测值为 **`12.09 ms / 7.60 W`**，**超出 `< 7.0 W` 持续整机功耗红线 `+0.60 W`（`+8.6%`）**！因此后续 Phase B–E 必须结合 **Eco 档 `modeId=5` 原生 `60 Hz`、DRS 空间超分（`0.75×`–`0.85×`）、以及 Phase E 的 Tile Memory / `local_read` / 外圈 `32×32` FDM** 将整机功耗压回 `< 7.0 W` 以内。

### 3.3 实时剩余 Bug 与 `Lavapipe VVL → dzn` 强制执行顺序

**真实未修复清单（Phase A `M1.0` / `M1.5` 必须清零）**：
1. **`audit_sim_quality.py`**：`compute_y700_budget_model()` 忽略了 `parse_sim_log()` 已置位的 `premature_exit` 与 `d3d9_stats_seen`；`:739` 文档注释仍写 v1；`:789-793` fallback MAPE 硬编码假值 **`2.35% / 2.42%`**；`:818` `cal_ref_note` 错写 `"1520x952_guest3D->3040x1904_UI"`；`:797` 把 swapchain `rt_w*rt_h` 代入 `mpix_3d`（未取 DRS 3D RT）；`SHARD_MIN_PEAK_DRAWS`（`:800-805`：`S3=1000, S2/S4=300, S5=800`）与第 8 章门禁不一致。
2. **`host_pc/main.c:214`**：硬编码 `mpix_3d = 3040*1904/1e6`，未反映实际 DRS 3D 目标分辨率。
3. **`y700_preload.c`**：`:1100,1117,1145,1164,1183` 在 `pathname[0] != '/'` 前缺失 `if (!pathname)`；`:1221` 缺失 `symbol` NULL 检查。
4. **`y700_compare_and_calibrate.py:495-506`**：正则已捕获组 `8..11`（`depth_dc`/`dram_saved_mb`/`fdm`/`cpu_only`），但提取逻辑静默丢弃。
5. **`y700_parallel_runner.py`**：未调用 `check_dw8_assets.py`；`dw8_y700_matrix.json` 尚缺 Wave 1→合并→Wave 2 的 `DW8_VK_PREWARM_DIR`/`DW8_VK_SAVE_PREWARM_DIR`、`S3b_XLCombat_ForceOMP1` 与 `--state-script`。
6. **`run_y700_parallel_matrix.py`**：`:13,:62` 仍写 `12/38`（实际 `13/41`）；缺失 `schema_version: "dw8-y700-matrix/v2"` 与统一 `verdict`；`:1145` Wave 2 调用漏传 worker slot/total；`:1159` 仅审计 Wave 2 PNG（跳过 Wave 1）。

**强制后端验证顺序（防 `dzn` Vulkan `1.2.363` 驱动崩溃）**：历史 `gta4_host_y700` `rc=139` 调用栈已证实崩于 `libvulkan_dzn.so` 管线构建而非 `liby700_preload.so`。因此一切新着色器与管线变更必须遵循 **`Lavapipe VVL（严格校验 VUID==0） → RTX 4090 dzn（图像质量回归）`** 的单向顺序。

### 3.4 `D-01 = Option B` 资产规格与零拷贝 `DW8_Canonical/`（复核基线）

| 资产组件 | 精确字节数 / 校验基准 | 来源 |
| :--- | :--- | :--- |
| `Launch.exe` | `7,347,648 B`（SHA-256 `236FF7B7...AA182`） | `DW8/Launch.exe` |
| `LINKDATA.IDX` + `LINKDATA0..3.BIN` | `1,306,464 B` + `2,030,114,304` / `2,040,569,344` / `1,823,848,192` / `1,243,733,760 B` | `DW8/` |
| `RES/`（含全部 **47 个 `H*.bin`**） | 47 `H*.bin` 合计 **`5,582,332,871 B`**（不含 `H00035.bin`） | `DW8/RES/` |
| `RES_EMP/` | `1,360,886,227 B`（`1,463` 文件） | `DW8/RES_EMP/` |
| `DW8_DLC_00..03.dpk` | `3,768,513,088` / `3,799,649,920` / `3,799,066,496` / `873,718,912 B`（合计 **`12,240,948,416 B`**） | `DW8_RP6_Test/DW8/` |

*隔离纪律*：排除 `steamclient*.dll`、`laoquzhang*.dll`、`*.url` 与历史日志；`dw8_save/` 必须位于每次运行的 `--writable-dir` 内。

---

## 第 4 章：工作包 WP-A1 — D3D9 `+0x1C` 客机对象头碰撞根除详细设计（`GAP-P0-01`）

*(全部行号已按最新 [d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c) 精确校准 `+12` 行，总计数修正为 **`23` 处**)*

### 4.1 完整 32 字节客机 COM 对象头布局全表

所有 D3D9 客机对象均由 `alloc_d3d_res`（`:746-767`）分配：清零全部 32 字节，随后写 `+0x18 = 1u`（refcnt）与 `+0x1C = 0xFFFFFFFFu`（类型专用辅助字段初值）。

| `DW8_D3D9_KIND_*` / 虚表与说明 | `+0x00` | `+0x04` | `+0x08` | `+0x0C` | `+0x10` | `+0x14` | `+0x18` | `+0x1C` |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `D3D9` / `DEVICE` | `vtbl` | `0` | `0` | `w` | `h` | `fmt` | `refcnt` | `0xFFFFFFFF`（未用） |
| `SURFACE` (`g_vtbl_surface`) | `vtbl` | `buf` | `bsz` | `w` | `h` | `fmt` | `refcnt` | `parent tex_va`（`tex_GetSurfaceLevel:1512`）；立方体面（`:1693`）为 `0xFFFFFFFF` |
| `TEXTURE` (`g_vtbl_texture`) | `vtbl` | level-0 `buf` | `bsz` | `w` | `h` | `fmt` | `refcnt` | **`glyph_spr`（`-1` 或 `114..160`，严重碰撞源）** |
| `CUBETEXTURE` (`g_vtbl_cubetex`) | `vtbl` | face0/lvl0 `buf` | `bsz` | `edge` | `edge` | `fmt` | `refcnt` | `0xFFFFFFFF`（会被 `UpdateTexture:2767-2768` 盲拷污染） |
| `VOLTEXTURE` (`g_vtbl_voltex`) | `vtbl` | lvl0 `buf` | `bsz` | `w` | `h` | `fmt` | `refcnt` | **`depth`（`:2604`，`depth ∈ [114..160]` 时碰撞）** |
| `VOLUME` (`g_vtbl_volume`) | `vtbl` | lvl0 `buf` | `bsz` | `mw` | `mh` | `fmt` | `refcnt` | **`md`（mip 深度，`:1985`）** |
| `VBUFFER` / `IBUFFER` | `vtbl` | `buf` | `bsz` | `len` | `eff_off` | `eff_sz` | `refcnt` | 锁定 `flags`（`:2108`，解锁重置于 `:2133`） |
| `STATEBLOCK` | `vtbl` | `0` | `0` | `0` | `0` | `0` | `refcnt` | 槽位 `idx+1`（`:3112, :3154`） |
| `QUERY` / `VDECL` / `VSHADER` / `PSHADER` | `vtbl` | `data/0` | `bytes/0` | `bytes/0` | `elem/0` | `type/0` | `refcnt` | `0xFFFFFFFF`（未用） |

*附注*：`dw8_d3d9_alloc_guest_obj` 实际在 **`:769-788`**；`cube_GetCubeMapSurface` 实际在 **`:1693`**；`dev_Reset` 实际在 **`:2489-2494`**（另注意 `:880,:882,:2501-2502` 存在硬编码 `1920×1200` 回退值，Phase B 清理）。

### 4.2 全部 **23 处** `+0x1C` 读写点审计表（[d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c)）

| 序号 | 精确行号 | 函数 | 读/写与当前语义 | 风险等级 | Phase A 处置策略 |
| :---: | :--- | :--- | :--- | :---: | :--- |
| 1 | **`:765`** | `alloc_d3d_res` | W `0xFFFFFFFFu`（初始化） | 安全 | 注释更新为 `/* type-specific aux field */` |
| 2 | **`:870`** | `vk_resolve_surface_id` | R `parent` | 中 | **加固**：追加 `rd32(surf_va + 0x00u) == g_vtbl_surface` 守卫 |
| 3 | **`:909`** | `dw8_d3d9_recycle_guest_obj` | W `0xFFFFFFFFu`（回收清零） | 安全 | 在此之前调用 `d3d9_glyph_tag_scrub(guest_va)` |
| 4 | **`:1368`** | `surf_UnlockRect` | R `parent` | 安全 | 仅经由 `g_vtbl_surface` 派发 |
| 5 | **`:1388`** | `surf_GetContainer` | R `parent` | 安全 | 仅经由 `g_vtbl_surface` 派发 |
| 6 | **`:1512`** | `tex_GetSurfaceLevel` | W `s+0x1C = self` | 安全 | 目标 `s` 为新建 `g_vtbl_surface` |
| 7 | **`:1604`** | `tex_UnlockRect` | W `spr`（[y700_glyphs.c:61-63](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/y700_glyphs.c#L61-L63)） | **P0 根因(1)** | **迁出 `+0x1C`**：写 `g_glyph_tags[4096]`；注意 `:1571,:1601-1602` 已有 `level > 0u` 提前返回与正确谓词优先级，**仅缺 `rd32(self + 0x00u) == g_vtbl_texture` 守卫** |
| 8 | **`:1853`** | `stub_write_vol_desc` | R `d0`（体积深度） | 安全 | 仅由 `vol_*`/`voltex_*` 调用 |
| 9 | **`:1866`** | `stub_lock_box_fallback` | R `d0`（体积深度） | 安全 | 仅由 `vol_*`/`voltex_*` 调用 |
| 10 | **`:1979`** | `voltex_GetVolumeLevel` | R `d0` | 安全 | 体积纹理专属 |
| 11 | **`:1985`** | `voltex_GetVolumeLevel` | W `v+0x1C = mip_depth` | 安全 | 体积纹理专属 |
| 12 | **`:2021`** | `voltex_UnlockBox` | R `d` | 安全 | 体积纹理专属 |
| 13 | **`:2108`** | `buf_Lock` | W `flags` | 安全 | 仅由 `buffer`/`ibuffer*` 虚表派发 |
| 14 | **`:2126`** | `buf_Unlock` | R `flags` | 安全 | 仅由 `buffer`/`ibuffer*` 虚表派发 |
| 15 | **`:2133`** | `buf_Unlock` | W `0xFFFFFFFFu`（重置） | 安全 | 仅由 `buffer`/`ibuffer*` 虚表派发 |
| 16 | **`:2231`** | `sb_Capture` | R `idx` | 安全 | 仅由 `stateblock` 虚表派发 |
| 17 | **`:2276`** | `sb_Apply` | R `idx` | 安全 | 仅由 `stateblock` 虚表派发 |
| 18 | **`:2604`** | `dev_CreateVolumeTexture` | W `depth` | 安全 | `glyph_spr` 迁出后不再冲突 |
| 19 | **`:2767`** | `dev_UpdateTexture` | **R 盲读 `src+0x1C`** | **P0 漏洞** | **移除盲拷**：双侧校验 `g_vtbl_texture` 后仅在侧表间复制 `glyph_spr` |
| 20 | **`:2768`** | `dev_UpdateTexture` | **W 盲写 `dst+0x1C`** | **P0 漏洞** | 同上，并隔离 `2D` 上传路径（`:2757-2781`） |
| 21 | **`:3112`** | `dev_CreateStateBlock` | W `idx+1` | 安全 | 状态块专属 |
| 22 | **`:3154`** | `dev_EndStateBlock` | W `idx+1` | 安全 | 状态块专属 |
| 23 | **`:3191`** | `dev_SetTexture` | **R 盲读 `tex+0x1C`** | **P0 漏洞** | **双重守卫侧表查询**：校验 `g_vtbl_texture` 后调 `d3d9_glyph_tag_get(tex)` |

### 4.3 `g_glyph_tags[4096]` 侧表完整实现与边界语义

镜像 [d3d9_shim.c:1170-1220](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L1170-L1220) 已验证的 `g_tex_levels` 侧表范式，客机 32B COM 头 **零 ABI 变更**：

```c
/* Insert immediately after g_tex_levels helpers in runtime/d3d9_bridge/d3d9_shim.c (:1170-1220) */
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
        fprintf(stderr, "[d3d9] WARN: g_glyph_tags[4096] full; leaving tex=0x%08X untagged\n", tex_va);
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
1. `vk_resolve_surface_id`（`:870`）：增加 `if (is_valid_guest_com_va_c(surf_va) && rd32(surf_va + 0x00u) == g_vtbl_surface)`。
2. `dw8_d3d9_recycle_guest_obj`（`:909`）：紧跟 `d3d9_tex_levels_scrub(guest_va);` 后调用 `d3d9_glyph_tag_scrub(guest_va);`。
3. `tex_UnlockRect`（`:1571, :1601-1604`）：补 `rd32(self + 0x00u) == g_vtbl_texture` 守卫；写入侧表后若 `old_spr != spr` 则调 `d3d9_sc_scrub_destroyed_obj(self)` 推进 `g_sc.epoch`。
4. `dev_UpdateTexture`（`:2757-2781`）：删除 `:2767-2768` 盲拷，仅在双侧均为 `g_vtbl_texture` 时复制 `glyph_spr` 并隔离 2D 上传路径。
5. `dev_SetTexture`（`:3191`）：双重校验 `g_vtbl_texture` 后查 `d3d9_glyph_tag_get(tex)`。
6. **`dev_Reset`（`:2489-2494`）保留策略**：保留 `g_glyph_tags` 不清空（托管源 `Texture2D` VA 在 Reset 后仍存活），仅 D3D9 完全退出时调 `d3d9_glyph_tag_clear_all()`。满表时告警并回退原始纹理，绝不碰撞。

### 4.4 宿主机单元测试（5 组冒烟断言）

在 [smoke_test.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/smoke_test.c) 新增并调用 `test_d3d9_com_header_no_glyph_collision()`：
1. **`VolumeTexture` 边界深度防撞（`depth = 114 / 128 / 160`）**：`GetTexture(0) == voltex` 且 `GetLevelDesc(0).Depth == depth`。
2. **`dev_UpdateTexture` 跨类型防污染**：`UpdateTexture(voltex_128, voltex_64)` 后深度仍为 `64u`；`UpdateTexture(voltex_128, tex2d_32x32)` 不污染 2D 纹理。
3. **`CubeTexture` 防污染**：`rd32(cube + 0x1C) == 0xFFFFFFFFu`，`UpdateTexture(voltex_128, cube)` 不篡改。
4. **Pack-7 `Texture2D` 替换与 `g_sc.epoch` 失效**：填充精灵 `#114`（`k_pack7_hashes[0] = 0x4B55E2BB119DF1CEULL`）解锁后断言 `rd32(tex2d + 0x1C) == 0xFFFFFFFFu` 且被替换；清零重新解锁后断言 `GetTexture == tex2d`。
5. **回收槽位安全复用**：释放 `tex2d` 后分配 `VolumeTexture(depth=128)` 复用槽位，断言 `d3d9_glyph_tag_get(reused) == -1` 且 `GetTexture == reused`。

---

## 第 5 章：工作包 WP-A2 — Vulkan `resolve_scene_to_composite`、SGSR2 `rt_count=0` 漏洞与 DRS `0..4` 止血设计（`GAP-P0-02`, `RC-03`, `RC-07`）

### 5.1 直出 / 异步双路径统一与额外发现的 SGSR2 `rt_count=0` 漏洞

[vk_adreno_ops.cpp:1062-1219](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L1062-L1219) 双路径缺陷及统一契约：

| 对比维度 | 修复前 `b.enc_running == 1` | 修复前 `b.enc_running == 0` | 修复后双路径统一契约 |
| :--- | :--- | :--- | :--- |
| **着色器执行条件** | 仅此路径走 `cas_pipe` | 静默降级 `vkCmdBlitImage(LINEAR)` | **移除 `b.enc_running` 门控**，双路径等价走 `SPATIAL_CR_CAS` / `CAS` |
| **深度附件状态** | 错绑 `scene_depth` 到 `composite_rt` 且虚增 `depth_dc`/`dram_bw_saved_bytes` | 无深度附件 | 删除 `scene_depth` 屏障与计数递增；`br.depth_view_u64 = 0ULL`、`pDepthAttachment = nullptr` |
| **PSO `depth_format`** | 错设 `b.depth_vk_fmt`（`D24S8`） | 未走着色器 PSO | **强制 `key.depth_format = VK_FORMAT_UNDEFINED`** 与 `key.rt_count = 1u` |
| **动态状态与绑定** | 经 `ENC_OP_DRAW` 设置 | 缺失等价动态状态 | 直出路径补齐 `vkCmdSetViewport`（负高）、`Scissor`、`DepthBias`、`StencilReference`、`PushConstants`、`BindDescriptorSets`（保留 `b.default_sampler`）、`vkCmdDraw(3,1,0,0)` |
| **Post-resolve 标志** | `composite_touched_this_frame`（`vk_adreno_internal.h:650`）从不置 `1` | 同左（仅在 `core:2336,2360` & `ops:2366` 清零） | 双路径及 Blit 回退末尾均置 `scene_rt.layout = SHADER_READ_ONLY_OPTIMAL`、`composite_rt.layout = COLOR_ATTACHMENT_OPTIMAL`（Blit 为 `TRANSFER_DST_OPTIMAL`）、**`b.composite_touched_this_frame = 1;`** |

> [!WARNING]
> **源码审计新发现缺陷（`get_or_build_sgsr2_pso` `key.rt_count = 0`）**：[vk_adreno_ops.cpp:1017-1029](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L1017-L1029) 中 `get_or_build_sgsr2_pso` 遗漏设置 `key.rt_count`（留为 **`0`**，对比 `get_or_build_cas_pso:1046` 正确设 `1u`），而 `build_fs_sgsr2_upscale`（[sm3_spv_emit.cpp:2704-2709](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.cpp#L2704-L2709)）声明了 **2 个输出**（`o_shp`/`o_hst`）与 **3 个采样器**。Phase A 中须将其从 `prewarm_builtin_psos:1916` 摘除并加注释封存（Phase E 重建真双 RT SGSR2 时必须设 `key.rt_count = 2u` 并匹配历史/MV/深度描述符）。

**同步屏障与 UI 深度剥离**：
- `composite_rt` 入口屏障（`:1084-1086`）扩宽至 `ALL_COMMANDS_BIT / (TRANSFER_READ_BIT | TRANSFER_WRITE_BIT | COLOR_ATTACHMENT_WRITE_BIT)`。
- `active_depth_target(b)`（`:538-548`）默认分支前插入 `if (dw8_ktgl_is_ui_pass()) return nullptr;`，阻止 2D UI Pass（`3040×1904`）误挂低分辨率 `scene_depth`。

### 5.2 内置 Resolve 着色器 `key.ps_hash` 防撞表与 `SPATIAL_CR_CAS` FP32 数学

| `key.ps_hash` | 枚举名（[sm3_spv_emit.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.h#L135-L145)） | 精度与布局 | Phase A 状态 |
| :--- | :--- | :--- | :--- |
| `0xBEEF0001ULL` | `DW8_VK_BUILTIN_FS_HEX_DOF_FAST`（`= 9`） | 景深后处理 | 保持现有 |
| `0xBEEF0002ULL` | `DW8_VK_BUILTIN_FS_SGSR2_UPSCALE`（`= 11`） | 遗留 1-RT 错误路径（`rt_count=0` + 白雾） | **永久禁用**（枚举 `10`/`11` 留 Phase E 双 RT SGSR2） |
| `0xBEEF0003ULL` | `DW8_VK_BUILTIN_FS_CAS`（`= 13`） | 1:1 锐化 | `scene == out && cas_sharp > 1e-4f` 启用 |
| **`0xBEEF0004ULL`** | **`DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS`（`= 14`，新增）** | **严格纯 FP32（零 `OpTypeFloat 16`）**、1 RT、1 采样器（`b.default_sampler`: `LINEAR+CLAMP_TO_EDGE+aniso OFF`，`core:700-708`） | **Phase A 默认 DRS `1..4` 路径** |
| `0xBEEF0005ULL` | `DW8_VK_BUILTIN_FS_SGSR_V1_5TAP`（`= 4`） | 含 `RelaxedPrecision` | 独立哈希隔离，禁共用 PSO 缓存 |

**UBO `Set 0, Binding 1`（`3 × vec4 = 48 B`）**：`c0={1/src_w, 1/src_h, src_w, src_h}`、`c1={sharpness=0.15, anti_ring_bias=0, dst_w, dst_h}`、`c2={upscale_enable, 0, 0, 1}`（**`uc[10]=0.0f` 彻底杜绝混白**）。数学流程：5-tap 双线性折叠 Catmull-Rom（十字采样 `sN/sW/sC/sE/sS`）→ `[min,max]` 邻域抗振铃夹紧 → 轻度 CAS（`peak = -1/(8 - 3*uc[4])`）→ 输出 `[0,1]`，`alpha = sC.a`。

### 5.3 `drs_changed` 修复、5 档表、`depth_copy_w/h` 与 `MainActivity.kt:1930` 诚实文案

1. **修复中局 DRS 切换失效（`core:2143-2148, :2292-2293, :2425-2431, :2702-2708`）**：增加 `b.drs_level`（`0..4`），`drs_changed = (target_level != b.drs_level) || (want_drs != b.telemetry.drs_active)`；用户显式设 `DW8_VK_ENABLE_DRS=0` 时，即使温控 `CRITICAL` 也不得强开 DRS；`b.telemetry.sgsr2_active = 0` 为 Phase A 硬不变量。
2. **5 档偶数对齐表（基准 `3040×1904`）**：`0`: `3040×1904`（`1.00×`）、`1`: `2584×1618`（`0.85×`）、`2`: `2280×1428`（`0.75×`）、`3`: `2028×1270`（`0.67×`）、`4`: `1520×952`（`0.50×`）；2D UI 全程锁死 `3040×1904`。
3. **`depth_copy_w/h` 防御重建**：在 [vk_adreno_internal.h:458](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_internal.h#L458) `TextureObj`（`depth_copy_img` `:477`、`depth_copy_layout` `:480`）增加 `depth_copy_w/h`，于 `ensure_depth_snapshot_ready`（`ops:390-394`）尺寸失配时延迟销毁重建。
4. **`MainActivity.kt:1930` 诚实文案（修正 v1.0 错误）**：现文 `"当前参数：3040×1904 原生直出 · 120Hz 2:1 锁 60 FPS · 16:10 Hor+ · 无 DRS/缩放"`。因 Phase A 尚未启用 `Vert+`（当前 `hor_plus_enabled == 0` 且旧公式实为 `Hor-`），**必须删去 `16:10 Hor+`**，改为：
   `"当前参数：3040×1904 原生直出 · 120Hz 2:1 锁 60 FPS · 16:10 视口（待 Vert+） · 无 DRS/缩放"`

### 5.4 `16:10 Vert+` Phase B 激活前置提醒（架构对齐）

`vk_adreno_ops.cpp:2619-2624` 仅在 FFP（`bound_vs == 0`）覆盖 `c0..c3`；SM3.0 绘制全走 `ktgl_hook.cpp:648` → `is_d3d9_persp_16x9`（`:131-180`），该函数要求旋转/平移项全 `0` 且 `cur_pass != UNKNOWN`（`:611-612, :655-656`），**若 DW8 上传 CPU 预乘 `ViewProj`/`WVP` 则会被 100% 静默拒绝**！同时 `dw8_vk_push_constants_t`（`sm3_spv_emit.h:57-72`）已满 **64 B**。Phase B 实现 `D-02`（`Vert+`）前，必须先抓帧确认上传矩阵类型，并优先 hook 相机投影构建函数或扩充 push constant（72/80 B）同步处理 `InvViewProj`。

### 5.5 Lavapipe VVL 与 RTX 4090 `dzn` **分级画质阈值门禁**（纠正 v1.0 物理不可达 `35 dB` 错误）

1. **Lavapipe + `VK_LAYER_KHRONOS_validation`（WSL2）**：遍历 `DW8_VK_ASYNC_ENC=1` 与 `0` × `DRS 0->1->2->3->4->0` + `thermal_level=3 + ENABLE_DRS=0`。硬断言：`vuid_errors == 0`、`sim_violations == 0`、SPIR-V 零 `OpTypeFloat 16`、`resolve` 不增 `depth_dc`、温控下 `drs_active==0 && sgsr2_active==0`、`depth_copy_w/h == scene_depth.w/h`。
2. **RTX 4090 `dzn` 分级图像质量门禁（`D-06` 权威表）**：

| 对比场景 / 档位 | 分辨率（3D → 输出） | 最小 `SSIM` | 最小 `PSNR` | 附加硬指标 |
| :--- | :--- | :---: | :---: | :--- |
| **1:1 vs DXVK Oracle**（`DW8_DETERMINISTIC=1`） | `3040×1904 → 3040×1904` | **`>= 0.985`** | **`>= 35.0 dB`** | Phase C 确定性回归权威基准 |
| **DRS `0` 返回 `0`** | `3040×1904 → 3040×1904` | **`1.000`** | **`inf dB`** | 逐位一致 |
| **DRS `1`（`0.85×`）** | `2584×1618 → 3040×1904` | **`>= 0.95`** | **`>= 31.0 dB`** | 白像素增量 `< 0.1%`，`\|ΔY\| < 1.5/255`，UI 锁 `3040×1904` |
| **DRS `2`（`0.75×`）** | `2280×1428 → 3040×1904` | **`>= 0.92`** | **`>= 28.5 dB`** | 同上 |
| **DRS `3`（`0.67×`）** | `2028×1270 → 3040×1904` | **`>= 0.89`** | **`>= 26.5 dB`** | 同上 |
| **DRS `4`（`0.50×`）** | `1520×952 → 3040×1904` | **`>= 0.85`** | **`>= 24.5 dB`** | 同上 |

---

## 第 6 章：工作包 WP-A3 — Surface 租约（`WP-A3a`）、音频焦点合规（`WP-A3b`）与 Android 16 大屏游戏豁免（`WP-A3c`）

### 6.1 `WP-A3a`：`ANativeWindow` 引用计数租约与无锁序反转协议（`GAP-P0-03`）

*(行号已按最新 [jni_bridge.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp) 核验：`nativeSetSurface` **`:1124-1212`**、`wait_for(15ms)` **`:1138-1144`**、重复 `dw8_faudio_set_paused(1)` **`:1167` & `:1174`**、锁内 `dw8_faudio_set_paused(0)` `:1192`、`nativeSetAppPaused` `:1231`、`nativeStopGame` **`:1554`**、`dw8_android_get_native_window` **`:967`**、`g_active_presents` `:254,:1047,:1073`)*

**全局唯一锁序契约**：
- 严禁在持有 `b.mtx` 时等待 `g_surface_cv`；
- `jni_bridge.cpp` 内部严格保持 `g_surface_mutex -> g_state_mutex`；
- **所有** `dw8_faudio_set_surface_paused(0/1)` 严格移出锁外并去重（删除 `:1167` 与 `:1174` 重复调用；同步审查 `:1554` `nativeStopGame` 的 `dw8_faudio_set_paused(0)` 确保不误解除用户/NOISY 暂停）；
- `vkQueuePresentKHR` 与 `vkDestroySurfaceKHR` 均在 `b.mtx` 下串行化（根绝 `VUID-vkDestroySurfaceKHR-surface-01266`）。

```c
typedef struct dw8_window_lease {
    void     *win;        /* ANativeWindow* retained by ANativeWindow_acquire */
    uint32_t  generation; /* snapshot of g_surface_generation at acquire */
    int       valid;      /* 1 iff lease holds live ref (+ active_presents++ for present) */
} dw8_window_lease_t;

int  dw8_android_acquire_native_window(dw8_window_lease_t *out_lease);      /* non-blocking */
void dw8_android_release_native_window(dw8_window_lease_t *lease);
int  dw8_android_acquire_window_for_present(dw8_window_lease_t *out_lease); /* waits WITHOUT b.mtx */
void dw8_android_release_window_after_present(dw8_window_lease_t *lease);
int  dw8_android_is_surface_gen_stale(uint32_t gen);
```

- **延迟回收 `gen` 守卫**：队列存储 `{gen, old_win}`，仅当 `entry.gen >= b.surface_gen` 时销毁 `b.swapchain` + `b.surface` + 释放 `b.surface_win_lease`。
- **RAII 外层守卫**：`WindowLeaseGuard` 声明于 `std::lock_guard<std::recursive_mutex> lk(b.mtx)` 外侧，保证即使 `VK_ERROR_DEVICE_LOST` 提前返回也先解锁 `b.mtx` 再释放 lease。

### 6.2 `WP-A3b`：`AudioFocusRequest`、`ACTION_AUDIO_BECOMING_NOISY` 与初始化防踩坑（`GAP-P0-04`）

- **Kotlin 侧（[MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt)）**：注册 `AudioFocusRequest(AUDIOFOCUS_GAIN, USAGE_GAME)` 与 `ACTION_AUDIO_BECOMING_NOISY`（API >= 33 必传 `Context.RECEIVER_NOT_EXPORTED`）；新增 `noisyResumeBanner`（仅在玩家点击/菜单恢复/可选重连回调时发送 `DW8_AUDIO_FOCUS_CLEAR_NOISY`，`AUDIOFOCUS_GAIN` 绝不自动清除 `PAUSE_NOISY`）。
- **原生位掩码与 15 ms `-12 dB` 余弦闪避（[faudio_backend.h/.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.c)）**：
  - 以 `g_pause_reasons` 位掩码（`APP=1<<0, SURFACE=1<<1, FOCUS=1<<2, NOISY=1<<3`）取代标量 `g_faudio_paused`（`:184`），核对 `:786,:1090,:1268-1269,:2405` 全改为 `(g_pause_reasons != 0u)`（`faudio_master_process_block` 结尾约 **`:428`**）；
  - > [!CAUTION]
    > **强制初始化要求（防启动即静音 `-12 dB`）**：在 `faudio_backend.c:1268-1269` 的 `fade_pos`/`fade_target` 旁新增 `duck_pos`/`duck_target`（`duck_len = 720` @ 48 kHz）时，**必须在初始化路径显式赋值为 `duck_pos = duck_target = duck_len`**！若 `memset` 后遗留为 `0`，每次启动游戏都将默认被闪避在 `-12.0 dB`！
  - 注：`faudio_backend.c:1080` 的 `SDL_AUDIO_SAMPLES="192"` 当前受 `DW8_Y700_SIM_FAST_AUDIO` 门控（生产环境默认未开启，Phase B `GAP-P1-22` 再正式打开）；`dev_id <= 16u` 上限（`:2251,:2275`）同样留 Phase B 改造。

### 6.3 `WP-A3c`（新增）：Android 16 大屏游戏豁免（`GAP-P0-08`）

TB323FU 横屏最短边 `≈ 747dp >= 600dp`；在 `targetSdk=36`（Android 16）下，系统会**强制忽略** `screenOrientation` 与 `resizeableActivity="false"`，除非声明 `android:appCategory="game"`。现 [AndroidManifest.xml:36](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/AndroidManifest.xml#L36) 仅有已弃用的 `android:isGame="true"`。

**精确修改**：
1. `<application>` 增加 **`android:appCategory="game"`**（保留 `android:allowBackup="false"` 于 `:31`）；
2. `<activity>`（`:44-48`）显式声明 **`android:resizeableActivity="false"`** 并保留 `android:screenOrientation="sensorLandscape"`（同时 `MainActivity.kt` `surfaceChanged:1188-1201` 保持防御式重配）。
3. **`build_apk.sh` 静态硬门禁**：
   ```bash
   MANIFEST_TREE="$($AAPT2 dump xmltree "$APK_WORK/base.apk" --file AndroidManifest.xml)"
   grep -q 'android:appCategory(0x01010545)=(type 0x10)0x0' <<<"$MANIFEST_TREE" || { echo "FAIL: appCategory!=game"; exit 1; }
   grep -q 'android:resizeableActivity(0x010104f6)=(type 0x12)0x0' <<<"$MANIFEST_TREE" || { echo "FAIL: resizeableActivity!=false"; exit 1; }
   grep -q 'android:screenOrientation(0x0101001e)=(type 0x10)0x6' <<<"$MANIFEST_TREE" || { echo "FAIL: screenOrientation!=sensorLandscape"; exit 1; }
   ```

### 6.4 `D-07` `GameSir X5 Lite` 接口预留与零真机压测门禁

- **固化档案常量**：USB `0x3537:0x1116`、Android HID/Switch/G-Touch 协议识别桩、霍尔摇杆默认内死区 `0.06f`（通用 `0.12f`）、`M+A` 2 s ABXY 互换备注、双 USB-C 旁路供电拓扑（短边口接手柄、长边口接 AC-Bypass）。
- **门禁**：
  1. `tests/host_surface_lease_test.cpp`（ASan+UBSan 与 TSan 双跑 `1,000` 次抖动）：`0 UAF / 0 race / 0 lock-order / 0 leak`，重绑 `p99 < 20 ms`；
  2. `tests/host_audio_focus_test.c`：初始化首块 RMS `0 dB`（证明 `duck_pos=duck_len` 正确）、闪避 `-12.0 ± 0.15 dB`、时长 `15 ms ± 1 block`、最大跳变 `< 0.05f`；
  3. `build_apk.sh` `llvm-nm` 门禁：核对 [MainActivity.kt:141-201](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt#L141-L201) 全部 25 个 `external fun native*` 均匹配导出 `Java_com_dw8recomp_MainActivity_native*`；
  4. `aapt2 dump xmltree` 静态门禁全绿。

---

## 第 7 章：工作包 WP-A4 — 跨模块五步原子落盘、漏项补齐与 10 槽外部存档时光机（`GAP-P0-07`, `GAP-P2-08`, `D-05`）

### 7.1 全部持久化写入点审计表（补齐 `vk_adreno_core.cpp:2884` 重大漏项）

| 持久化目标 | 文件与精确行号 | 现有缺陷审计（含 v2.0 纠偏） | Phase A 修复方案 |
| :--- | :--- | :--- | :--- |
| `save.dat`、`inputmap*.dat`、`*.dat/.sav` | [kernel32_shim.c:1849-1926, :2038](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/kernel32_shim.c#L1853) | 固定 `%s.tmp` 并发冲突；`save_maybe_recover_from_bak` 跳过截断文件 | `dw8_atomic_write_file()` + `dw8_atomic_recover_from_bak()` + 10 槽外部备份触发 |
| `dw8_config.ini`（Win32 运行时） | [misc_win32_shim.c:217-240](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/misc_win32_shim.c#L217-L240) | 无 `fflush`/`fsync`/`.bak`/`fsync_parent_dir`/恢复 | `dw8_atomic_write_file()` + `dw8_validate_ini` |
| `dw8_achievements.ini`（`GAP-P2-08`） | [steam_api_shim.c:131-222](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/steam_api_shim.c#L206-L207) | `:206-207` 已调 `fflush`+`fsync`，缺唯一 `.tmp`/`.bak`/`fsync_parent_dir` | `dw8_atomic_write_file()` + `dw8_validate_ini` + 镜像 10 槽备份 |
| `dw8_config.ini`（JNI 启动器） | [jni_bridge.cpp:920-954](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp#L920-L954) | `std::ofstream` 固定 `.tmp`、无 `fsync`/`.bak`/目录同步 | `dw8_atomic_write_file()` |
| 触控布局 JSON | [TouchControlConfig.kt:346-357](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/TouchControlConfig.kt#L346-L357) | *(v1.0 误标 `:337` 为 `load()`)* `save()` 固定 `.tmp`、无 `fd.sync`/`.bak`/目录 sync | `AtomicFileUtil.writeAtomic()` + `readWithBakFallback()` |
| 预热解包 / `.prewarm_stamp` / SAF 存档导入 | [MainActivity.kt:466, :501, :510, :2216, :2247](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt#L466) | `renameTo` 前删目标、`stampFile.writeText`（`:510`）非原子、`importSaveFromUri`（`:2247`）`copyTo` 非原子 | 全路由 `AtomicFileUtil.writeAtomic()`，导入后触发备份槽快照 |
| **`pipeline_cache_0x%08X.cache`** *(v2.0 新增漏项)* | **[vk_adreno_core.cpp:2884](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L2884)** | **裸 `std::ofstream` 直写**，无 `.tmp`、无 `fsync`、无 `.bak`、无错误检查！ | 接入 `dw8_atomic_write_file()`（Phase B 再补 `pipelineCacheUUID[16]` 头校验） |
| `shaders_v1.dw8spv` / `pso_manifest_*.dw8vk` | [vk_adreno_core.cpp:2930-2944, :2968-2990](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L2930-L2944) | 固定 `.tmp`、`std::ofstream`、无 `fsync`/`.bak`/目录同步 | `dw8_atomic_write_file()` + `dw8_validate_magic_u32` |

### 7.2 `atomic_file.h/.c` 与 `AtomicFileUtil.kt` 五步原子流（契约）

步骤：`1. open(unique_tmp, O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC)` → `2. full write (EINTR)` → `3. fsync(fd) + checked close` → `4. 单 fd open+fstat 无撕裂 .bak 快照并验证原子 rename` → `5. rename(tmp, target) + fsync_parent_dir(target)`（无 `'/'` 路径同步 `"."`）。任意步骤失败仅 `unlink(unique_tmp)` 并保留主文件与 `.bak` 完好。

### 7.3 `/sdcard/DW8_Backups/saves/` 10 槽 SHA-256 滚动存档时光机（`D-05`）

因 `allowBackup="false"`，每次 `save.dat` / `inputmap*.dat` / `dw8_achievements.ini` 经原子落盘成功后，异步镜像至外部存储根目录（可通过 `DW8_BACKUP_ROOT` 环境变量重定向供 Host 单测）：
```text
/sdcard/DW8_Backups/saves/
├── manifest.json             # schema=1, slots[<=10], daily_snapshots[], 每文件 size+sha256
├── 20261227_120000_001/
│   ├── save.dat
│   ├── inputmap1.dat
│   ├── dw8_achievements.ini
│   └── slot.sha256
└── ...                       # 超过 10 槽自动 FIFO 淘汰最旧非每日快照，卸载 APK 仍存活
```
- **写入安全性**：槽目录先写 `.staging_<ts>` → 逐文件计算 SHA-256 → 原子写 `slot.sha256` → `rename` 成正式槽目录 → 原子更新 `manifest.json`。
- **回滚校验**：启动器列出槽位时间戳与大小，一键回滚前强制复算 SHA-256；校验不符拒绝覆写当前存档。

### 7.4 零真机单测门禁（`tests/host_atomic_file_test.c`）

编译：`-DDW8_ATOMIC_ENABLE_FAULTS=1 -fsanitize=address,undefined`：
1. 五步故障注入：`v1` 逐字节不变、`0` 残留 `.tmp`；
2. `fork()` + `SIGKILL` 子进程：主文件或 `.bak` 严格等于完整 `v1` 或 `v2`；
3. 8 线程 × 250 次并发写风暴：`0` 损坏、`0` 碰撞、`0` 残留 `.tmp`；
4. INI/存档/SPV 校验器自愈 100% 恢复；
5. **10 槽备份时光机单测（隔离 mock 目录 `DW8_BACKUP_ROOT`）**：连续写入 15 次断言仅留最新 10 槽、篡改槽内 1 字节断言回滚拒绝、正常回滚断言 SHA-256 逐字节还原。

---

## 第 8 章：工作包 WP-A5 — 可信遥测硬门禁、Wave 隔离、`_vcomp_fork` 双轨与客机内存状态探针 MVP（`GAP-P0-05`, `GAP-P0-06a`, `GAP-P2-15`）

### 8.1 遥测解析与剩余漏洞清零（`GAP-P0-05`、`GAP-P2-15`）

正则 `RE_VK_FRAME` / `RE_HOST_METRICS` / `RE_VCOMP_STATS` / `RE_TD_DONT_CARE` / `RE_DRAM_SAVED` 与去假 `40.85 MB/f` 回退**已落地**（见 §3.1）。Phase A 聚焦修复以下真实剩余问题：
1. **`audit_sim_quality.py` 硬失败补齐**：在 `compute_y700_budget_model()` 中显式判失败 `premature_exit == True` 与 `d3d9_stats_seen == False`；修正 `:739` docstring、`:789-793` fallback MAPE（改为读取 JSON 的 **`5.3% / 6.18%`** 或 `None`，删除假 **`2.35% / 2.42%`**）、`:818` `cal_ref_note`（改为 **`2128x1332`**）、`:797` `mpix_3d`（取实际 DRS 3D RT 尺寸而非 swapchain）；统一 `SHARD_MIN_PEAK_DRAWS`（`:800-805`）与本表：**`S3 >= 1500`、`S5 >= 500`、`S2/S4 >= 500`、`S1/S6 >= 15`**。
2. **`run_y700_parallel_matrix.py` 一致性**：`:13,:62` 注释动态化为 **`13` 类 / `41` 子场景**；增加 `"schema_version": "dw8-y700-matrix/v2"` 与单一权威 `verdict = {"overall_pass": bool, "blocking_reasons": list[str]}` 同步渲染于 JSON 与 Markdown 页眉/页脚；补 `:1145` Wave 2 worker 参数；修正 `:1159` 同时审计 Wave 1 与 Wave 2 PNG。
3. **`y700_compare_and_calibrate.py:495-506`**：保留并透出已解析的 `RE_DW8_VK` 组 `8..11`（`depth_dc`, `dram_saved_mb`, `fdm`, `cpu_only`）。
4. **`y700_parallel_runner.py` & `dw8_y700_matrix.json`**：接入 `check_dw8_assets.py` 硬失败预检，补齐双波次预热 env、`S3b` 与 `--state-script`。

**单分片硬失败判定规则**：`len(vk_frames)==0`、`d3d9_stats_seen==False`、`premature_exit==True`、`peak_draws < min_expected`、`max_vuid>0`、`max_sim_viol>0`、Wave 2 `max_pso_misses>0`、Wave 2 `peak_draws < 0.70 * wave1_peak_draws`。

### 8.2 Wave 物理目录隔离与 `_vcomp_fork == 0` 双轨策略（`S3` / `S3b_XLCombat_ForceOMP1`）

目录隔离 `wave1_cold/<shard_id>/` 与 `wave2_warm/<shard_id>/` 已建成，报告须并排展示双波次指标。

**`_vcomp_fork == 0` 源码铁证**：[dw8_chunk_011.c:51314-51406](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_011.c#L51314-L51406) 证实零售版 `00499E41` 初始化成功跳转 `00499E84` 后，**`00499E93: mov byte ptr [eax+0x34], bl` 主动将 `g_ktgl_ctx->use_omp` 写回 `0`**。因此：
- **默认 `S3`（`DW8_KTGL_FORCE_OMP=0`）**：诚实标注 `"vcomp_mode": "RETAIL_ST_COLLISION"`，要求 `omp_get_num_procs >= 3`，新增 `[vcomp] KTGL: ktgl_ctx=0x%08X ktgl_use_omp=%d`。
- **实验分片 `S3b_XLCombat_ForceOMP1`（`DW8_KTGL_FORCE_OMP=1`）**：仅在 `rd32(GVA(ctx)) == GVA(0x00A1D5F0u)` 虚表守卫成立时写 `use_omp = 1u`；硬门禁：`_vcomp_fork > 0`、`mt > 0`、`unique_tasks >= 1`、`vuid==0`、`sim_viol==0`、零死锁且 `peak_draws` 在 `S3` 的 `±10%` 内。

### 8.3 客机内存状态探针 MVP 与 `--state-script`（修复 `dinput8_shim.c:1180` 提前返回）

| 客机 VA | 类型 | 已核验源码语义 |
| :--- | :--- | :--- |
| `0x00AAEEF4` | `uint32_t ptr` | `world_mgr`（`!=0` 处于 3D 关卡，[dw8_chunk_000.c:124491](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_000.c#L124491)） |
| **`world_mgr + 0x08`** | `uint32_t ptr` | 持久态 **`collision_mgr`**（[dw8_chunk_075.c:3356](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_075.c#L3356)） |
| `0x00AAEDFE` | `uint8_t` | **【禁用】瞬态标志**（`:3347` 置 1，`:3377` 清 0） |
| `0x00AAF1D4` | `uint32_t ptr` | `g_ktgl_ctx`（`+0x34` = `use_omp`，[dw8_chunk_011.c:51326, :51406](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_011.c#L51406)） |
| `0x00AAECF0` / `0x00AAECE8` | `ptr` / `u8[2]` | UI 上下文 / P1,P2 激活标志（[dw8_chunk_000.c:5811, :5819-5824](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_000.c#L5811)） |

- **挂接点修正**：`dw8_d3d9_get_last_frame_draws()` **已存在于 [d3d9_shim.c:477-479](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L477-L479)**；仅需在 [dshow_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/video/dshow_shim.c) 新增 3 行 `dw8_dshow_is_playing()`。`dw8_input_script_tick()`（[dinput8_shim.c:1179](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/input/dinput8_shim.c#L1179)，由 [d3d9_shim.c:4099](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L4099) 调用）第 **`:1180`** 行存在 `if (g_script_ev_count == 0) return;` 早退守卫——**必须放宽为 `if (g_script_ev_count == 0 && g_state_rule_count == 0) return;`** 并在 `dw8_dinput8_shutdown()`（`:1222`）清空规则状态。
- **`main_exit_jb` 行号纠偏**：[host_pc/main.c:566-575](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/main.c#L566-L575)（非 `:479`）。
- **状态机分类**：`BOOT_FMV`、`MENU_2D`、`LOADING_OR_PREP`、`WORLD_3D_ACTIVE`、`COMBAT_PEAK`；配合 `--state-script`（`WHEN <state> [STABLE_FRAMES >= N] [COOLDOWN >= M] [MAX_FIRES K] -> <action>`），彻底消除 `S6` 盲发 `UP` 退游与 `S3` W2 时序漂移。

### 8.4 `D-08` 离线单测套件（`tools/sim/test_phase_a_gates.py`）

1. `test_check_dw8_assets`：4 组断言（全量 PASS、删 `H00001.bin`、截空 `H00010.bin`、删 `DW8_DLC_03.dpk` 均 exit `2`）。
2. `test_audit_sim_quality_fixtures`：回放真实 Wave 1/2 日志精确还原 **`342` 次 `pso_misses`** 与 `prewarm_pso=208`；逐项变异（空 `vk_frames`、缺 `Stats:`、`premature_exit`、`peak_draws=82`、`vuid=1`、`sim_viol=1`、W2 `pso_misses=1`、W2 `peak` 骤降、`S3b` `_vcomp_fork=0`）100% 触发 `FAIL` 且空帧返回 `null`；校验 `verdict` 单一权威性与 `13/41`。
3. `test_y700_preload_coexist`：8 线程并发 `dlsym`、`pathname=NULL` 安全性、TB323FU 陷阱返回值、Lavapipe `LD_PRELOAD` 冒烟 `rc=0, vuid=0, sim_viol=0`。

---

## 第 9 章：工作包 WP-A6 — 本地全链路可观测性、`-ffixed-x28` 安全崩溃取证与 BOLT 符号化架构（`GAP-P0-09`, `D-10`）

> [!CAUTION]
> **CRITICAL ABI 安全红线（`-ffixed-x28` vs 异步信号处理器）**：当前 `android/app/src/main/cpp/CMakeLists.txt:57,190` 对 `dw8_runtime` 启用 `-ffixed-x28`，且 `cmake/m1_sources.cmake:10` 将 `DW8_USE_FIXED_X28=1` 加到 **`PUBLIC` `DW8_MOD_COMPILE_DEFS`** 污染了 `dw8recomp`；`build_apk.sh:87` 亦将 `-ffixed-x28` 嵌入 `ISA_FLAGS`。当崩溃发生在 `libc.so`、`vulkan.adreno.so`、`libSDL2.so`、ART 或 `jni_bridge.cpp` 时，**`x28` 不是 `g_dw8_mem_base`**！同时 `seh_unwinder.c:88-107` 持 `pthread_mutex_lock(&g_safeseh_lock)`，`dw8_seh_raise_exception()` 调 `fprintf()`/`dispatch()`，`dw8_seh_push_frame()` 全仓 `0` 调用者——**严禁在信号处理器中直接调用 SEH 逻辑或解引用 `dw8_x28_base`**。

### 9.1 `-ffixed-x28` 安全崩溃处理器（`runtime/debug/dw8_crash_handler.h/.c`）

**必须满足的 5 条硬性实现约束**：
1. **编译隔离**：将 `dw8_crash_handler.c` 加入 `dw8recomp`（**非 `dw8_runtime`**），**不加 `-ffixed-x28`**，文件顶部显式 `#undef DW8_USE_FIXED_X28`；同步修改 `cmake/m1_sources.cmake:10` / `CMakeLists.txt:182` 将 `DW8_USE_FIXED_X28=1` 降为 `dw8_runtime` `PRIVATE`；若加入 `build_apk.sh:182` `PGO_C_SRCS`，必须使用独立的非 `x28` 编译标志变量。
2. **禁止 `x28` 访存**：信号上下文中严禁触碰 `dw8_x28_base`、`DW8_PTR()`、`rd32()`、`wr32()`；仅从 `((ucontext_t*)uctx)->uc_mcontext.regs[28]` 读取中断时 `x28`，与普通原子全局 `g_dw8_mem_base` 比对记录 `x28_is_guest_base=0|1`。
3. **无锁客体上下文与栈边界**：用 relaxed atomic `_Thread_local CPU* g_tls_active_cpu` 跟踪当前客体 CPU；检查 `si_addr ∈ [g_dw8_mem_base, g_dw8_mem_base + DW8_HEAP_END)`；线程启动时**预先捕获**栈上下界 `[stack_lo, stack_hi]`，信号内严禁调 `pthread_getattr_np()` 走 FP 回溯。
4. **信号覆盖与 SEH 解耦**：用 `sigaction(SA_SIGINFO | SA_ONSTACK)` 捕获 `SIGSEGV`/`SIGBUS`/`SIGILL`/`SIGFPE`/`SIGABRT`/`SIGTRAP` 及看门狗 `SIGRTMIN+3`；**Phase A 绝不从信号处理器调 `dw8_seh_raise_exception()`**（硬件异常转客体 SEH 留 Phase C `GAP-P1-18`），始终无锁转储后链式交还前任 `sigaction`（`libsigchain` / `tombstoned`）。
5. **全线程 `64 KiB` `sigaltstack`**：覆盖 `DW8_Main`、`DW8_LogPipe`、`DW8_StopEsc`、`DW8_Rumble`、`DW8_Telemetry`、`DW8_VkEnc`、`DW8_VCOMP_*`、`DW8_Aud*`、`DW8_FFmpeg*`、`DW8_Extract`、`DW8_Watchdog` 及全部 Win32 `CreateThread` 线程。

**纯异步信号安全转储字段**（预开 FD + 静态缓冲，仅 `write()` + 手写 hex）：
- `build_id`（`NT_GNU_BUILD_ID`）、`sig`/`code`/`si_addr`、`tid`/`thread_name`、`x28_is_guest_base`；
- 主机寄存器（ARM64 `x0..x30/sp/pc/pstate` 或 x86_64）；
- `-fno-omit-frame-pointer` 原生调用栈（直调 `L_00XXXXXX` 即客体调用链）；
- 客体 `CPU*` 快照（`eax..edi/esp/ebp/eip/eflags` 与 x87 栈顶）；
- 游戏快照：帧号、`world_mgr`/`collision_mgr`、最近 **32 个** VFS/LINKDATA 打开 ID、最近 **64 次** D3D9/Vulkan 调用环。

### 9.2 `8 MiB` `mmap(MAP_SHARED)` 持久化环形日志与卡顿/看门狗格式

```c
#define DW8_RING_LOG_BYTES (8u * 1024u * 1024u) /* 8 MiB, files/diagnostics/dw8_ring.log */
#define DW8_RING_MAGIC     0x31474C52u          /* "RLG1" */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity;       /* payload bytes = DW8_RING_LOG_BYTES - 64 */
    uint32_t reserved;
    _Atomic uint64_t write_off; /* monotonic CAS byte cursor */
    _Atomic uint32_t wrap_gen;
    uint8_t  pad[36];
} dw8_ring_header_t; /* 64 B cacheline-aligned */
```
- `ftruncate(8 MiB)` + `mmap(PROT_READ|PROT_WRITE, MAP_SHARED)`；**即使 `SIGKILL`/LMK 瞬间强杀，已写页仍留在内核页缓存中不丢失**。
- **`DW8_Watchdog`**：每 `250 ms` 轮询 `DW8_Main` / `DW8_Render` / `DW8_VkEnc` 原子心跳（暂停/后台/解压期豁免）；停滞 **`> 2,000 ms`** 发送 `SIGRTMIN+3` 无锁采集全线程栈落盘 `hang_<ts>.txt`；Kotlin `Looper` `2,500 ms` 监测 UI 阻塞。
- **`>50 ms` 卡顿帧自动取证（`hitches.jsonl`）**：单行 JSON：`{"ts_ns":0,"frame":0,"dt_ms":0.0,"world_va":"0x0","col_va":"0x0","fdraws":0,"pso_misses_delta":0,"vfs_bytes_delta":0,"drs_level":0,"gpu_temp_mc":0,"bat_temp_mc":0}`。

### 9.3 **纯 Vulkan 1.0 `vkCmdFillBuffer`** GPU 面包屑（严禁 `VK_AMD_buffer_marker`！）

> [!WARNING]
> **allowlist 纠偏**：经核对 [y700_sim.c:20-203](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/sim/y700_sim.c#L20-L203)（`k_builtin_allow_183`），Y700 **不包含任何 `VK_AMD_*` / `buffer_marker` 扩展**！任何 AMD 私有 buffer marker 调用均会直接触发 `y700_sim` 违规（`sim_viol > 0` / `SIGABRT`），**彻底禁用**。

- **唯一合规实现**：分配小型 `HOST_VISIBLE | HOST_COHERENT` 环形缓冲（`USAGE_TRANSFER_DST_BIT`，64 KiB），在每个渲染 Pass 起止及关键 Draw 批调用 **纯 Vulkan 1.0 `vkCmdFillBuffer`** 写入 32-bit 打包标记（`(frame & 0xFFFF) << 16 | (pass_id & 0xFF) << 8 | stage`，另槽写 `vs_hash32`/`ps_hash32`/`draw_idx`）。
- **`VK_EXT_device_fault` 探测**：该扩展**在** Y700 183 扩展白名单内（`y700_sim.c:41`、`vk_adreno_core.cpp:68`），但当前尚未加入 `candidate_exts`（`:1147-1157`）。Phase A 按能力探测加入并链入 feature struct，**在 Lavapipe/`dzn` 不支持时干净守卫跳过**；触发 `VK_ERROR_DEVICE_LOST` 时同步转储最后面包屑与故障页信息。

### 9.4 `ApplicationExitInfo`、一键诊断 ZIP、`debug-repro` HWASan

- **`MainActivity.onCreate()`**：查询 `ActivityManager.getHistoricalProcessExitReasons(packageName, 0, 5)`，区分 `CRASH_NATIVE`、`ANR`、`LOW_MEMORY`（LMK）、`CRASH`，流式转存 `traceInputStream` 至 `files/diagnostics/exit_<ts>.txt` 并显示非阻塞提示条；同时注册 `Thread.setDefaultUncaughtExceptionHandler`。
- **一键导出诊断包**：启动器设置页 / 异常恢复条 / 局内快捷抽屉三处异步打包 `/sdcard/Download/DW8_Diag_<ts>_<buildid>.zip`（崩溃/卡死转储、`dw8_ring.log`、`ApplicationExitInfo`/trace、`hitches.jsonl`、遥测 CSV、`dw8_config.ini`、驱动指纹与 `pipelineCacheUUID`、`build-id`、末帧 PNG、可选 `save.dat`）。
- **局内「标记问题」**：抽屉按钮或手柄 `Select+R3` 保存当前 PNG + 最近 30 s 日志切片 + 客体状态/shader 哈希至 `files/diagnostics/marks/`。
- **`debug-repro` Gradle Flavor**：在 `android/app/build.gradle.kts` 新增独立 flavor，开启 `-fsanitize=hwaddress`（真机 arm64 可用，替代不可用 TSan）并支持 `adb` 挂载 `libVkLayer_khronos_validation.so`。

### 9.5 `-Wl,--build-id=sha1`、BOLT `--update-debug-sections` 符号归档与 `symbolize_crash.py`

*(全部缺失项均经 `audit-core-sys` 源码 0 命中确认)*

1. **构建标志补齐**：
   - `-Wl,--build-id=sha1` → [CMakeLists.txt:234](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt#L234) 与 [build_apk.sh:286](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L286)（`CMAKE_SHARED_LINKER_FLAGS`）；
   - `-gline-tables-only -fno-omit-frame-pointer` → [build_android_arm64.sh:34](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_android_arm64.sh#L34)（`ARCH_FLAGS`）、`CMakeLists.txt:185`（`dw8_runtime`）、`CMakeLists.txt:225`（`dw8recomp`）、`build_apk.sh:87`（`ISA_FLAGS`）。
2. **BOLT 行表同步（CRITICAL）**：[build_apk.sh:320-328](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L320-L328) 的 `llvm-bolt` 调用**必须追加 `--update-debug-sections`**！否则 `.debug_line` 停留在 pre-BOLT VA，导致 `llvm-symbolizer` 对重排与 `.cold` 分片返回错误/缺失行号。
3. **Pre-strip 自动归档（`build_apk.sh:470` `$STRIP_BIN --strip-unneeded` 之前）**：归档至 `build/symbols/<build-id>/`：`libdw8recomp.so.bolt.unstripped`、`.prebolt`、`dw8_recomp.fdata`、`meta.json`（Git commit、脏文件数、NDK、`.dw8spv`/`.dw8vk`/`.profdata` SHA-256）。
4. **双构建门禁**：
   - `llvm-readelf -n` 断言 `NT_GNU_BUILD_ID` 在 `.prebolt` → `.bolt` → stripped `$ABI_DIR/libdw8recomp.so` **三处完全一致**；
   - `llvm-symbolizer` 构建期冒烟检查：解析 1 个热函数与 1 个 `.cold` 拆分符号，均必须返回合法 `dw8_chunk_*.c:line`。
5. **`tools/debug/symbolize_crash.py`**：自动按 `build-id` 定位 `libdw8recomp.so.bolt.unstripped`，调用 `llvm-symbolizer --inlines --demangle`，**剥离 `*.cold.*` 后缀**还原 `L_00XXXXXX`，再回查 `dw8_chunk_*.c` 行号上方最近的 `/* 0x00XXXXXX */` 客体 x86 指令地址与 KTGL 符号字典。

### 9.6 100% 零真机 DoD（`tests/host_crash_observability_test.c`）

1. `--inject-crash=segv` / `abrt` / `hang`：验证 `dw8_crash_handler` 写出完整转储（含 `x28_is_guest_base`、`si_addr`、FP 链、客体 `CPU*`）与 `hang_<ts>.txt`；
2. **`SIGKILL` 环形日志存活**：写入标记行后立即 `kill(pid, SIGKILL)`，父进程重新 `mmap` 读取 `dw8_ring.log` 断言标记行完好无损；
3. **端到端 `symbolize_crash.py`**：解析 `--inject-crash=segv` 转储，断言精确还原 `L_00XXXXXX`、`dw8_chunk_*.c:line` 与客体 `/* 0x00XXXXXX */` 地址；
4. **`vkCmdFillBuffer` 面包屑**：Lavapipe VVL 跑通过 `VUID==0` 与 `sim_viol==0`。

---

## 第 10 章：工作包 WP-A7 — 永久个人签名、版本统一与构建卫生门禁（`GAP-P2-14`, `D-05`）

| 整改项 | 精确位置与现状 | Phase A 定版硬修改 | 零真机静态门禁（DoD） |
| :--- | :--- | :--- | :--- |
| **强制永久个人签名** | [build_apk.sh:515-528](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L515-L528) & [build.gradle.kts:54-68](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/build.gradle.kts#L54-L68) 仍静默回退 `debug.keystore` / `"android"` / `"androiddebugkey"` | 默认读 `DW8_KEYSTORE_PATH`（默认 **`~/.dw8_y700_personal.jks`**）；**缺失、不可读或口令未设时立即 `exit 1` 硬失败，彻底删除 `debug.keystore` 回退与自动生成分支** | (1) 缺 `.jks` 跑构建断言返回非 `0`；(2) 签后跑 **`apksigner verify --verbose --print-certs "$OUT_APK"`** 断言匹配锁死的个人证书 SHA-256 指纹 |
| **版本号统一** | `build_apk.sh:404` = `"1.0.0-y700"`；`build.gradle.kts:20` = **`"0.3.0-y700"`** | 全部统一为 **`"1.0.0-y700"`** | 构建脚本正则断言两处 `versionName` 完全一致 |
| **FFmpeg ISA 卫生** | [build_ffmpeg_arm64.sh:95](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_ffmpeg_arm64.sh#L95) 残留 `--cpu=armv8.2-a` | 移除 `--cpu=armv8.2-a`，统一对齐主库 `-march=armv9.2-a+...+nosve -mtune=cortex-x4` | `check_arm64_isa.sh` 全库 `SVE_TOTAL == 0` |
| **默认资产目录修正** | [build_apk.sh:69-72](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L69-L72) 仍默认指向 `DW8_RP6_Test/DW8`（缺 47 `H*.bin`） | 默认 `DW8_GAME_DIR` 改为 **`DW8_Canonical`** | 静态扫描脚本与 preflight 校验均通过 |
| **陈旧 `.dw8vk` 复核** | `pso_manifest_0x06803003.dw8vk` | 审计确认已不存在 | `find` 断言 `0` 匹配 |

---

## 第 11 章：Phase A 里程碑（`M1.0`–`M1.8`）、依赖拓扑、熔断开关与最终签核总表

### 11.1 里程碑依赖拓扑（`M1.0`–`M1.8`）

```mermaid
flowchart TD
    M10["M1.0: sim-kit v2 对齐 & 7.60W 评估"]
    M11["M1.1: WP-A1 D3D9 +0x1C 侧表"]
    M12["M1.2: WP-A2 Resolve / SGSR2 / 分级 DRS"]
    M13["M1.3: WP-A3 Surface / Audio / appCategory=game"]
    M14["M1.4: WP-A4 原子写 / :2884 / 10槽备份"]
    M15["M1.5: WP-A5 遥测硬门禁 / S3b / 状态探针"]
    M16["M1.6: WP-A6 x28安全崩溃 / 日志 / 面包屑 / BOLT符号"]
    M17["M1.7: WP-A7 永久 .jks / 1.0.0-y700 / 构建卫生"]
    M18["M1.8: Phase A 联合门禁回归 → 放行 Phase B"]

    M10 --> M11
    M10 --> M12
    M10 --> M13
    M10 --> M14
    M10 --> M16
    M10 --> M17
    M11 --> M15
    M12 --> M15
    M13 --> M18
    M14 --> M18
    M15 --> M18
    M16 --> M18
    M17 --> M18
```

*关键路径*：`M1.0 → M1.2 → M1.5 → M1.8`；`M1.1`、`M1.3`、`M1.4`、`M1.6`、`M1.7` 可在 `M1.0` 完成后高度并行。

### 11.2 回滚熔断开关清单（Feature Flags & Kill Switches）

| 环境变量 / 编译开关 | 默认值 | 熔断回滚行为 | 所属里程碑 |
| :--- | :--- | :--- | :--- |
| `Y700_PRELOAD_DISABLE` | `0` | 设为 `1` 旁路 `liby700_preload.so` 全部拦截 | `M1.0` |
| `DW8_VK_ENABLE_DRS` | `0` | 显式设为 `0` 时锁死原生 `3040×1904`（温控 `CRITICAL` 亦不得强开） | `M1.2` |
| `DW8_VK_ALLOW_THERMAL_DRS` | `0` | 未显式设 `ENABLE_DRS` 且设为 `1` 时才允许温控紧急档切至 DRS `2` | `M1.2` |
| `DW8_VK_ASYNC_ENC` | `1` | 设为 `0` 切换直出路径（已统一着色器） | `M1.2` |
| `DW8_KTGL_FORCE_OMP` | `0` | 设为 `1` 仅对 `S3b` 执行虚表守卫 `+0x34 = 1` | `M1.5` |
| `DW8_VK_BREADCRUMBS` | `1` | 设为 `0` 临时关闭 `vkCmdFillBuffer` GPU 面包屑 | `M1.6` |
| `DW8_ATOMIC_ENABLE_FAULTS` | 未定义 | 仅宿主机单测编译期开启故障注入 | `M1.4` |

### 11.3 逐项打勾进度确认表（Execution Progress Checklist）

#### `M1.0`：仿真基线对齐、`model_version: 2` 校准与 `7.60 W` 预算决策（`D-01`、`D-06`）
- [ ] **`M1.0.1`** 核验 `DW8_Canonical/` 与 `check_dw8_assets.py`（已建成）退出 `0`（47 `H*.bin` = `5,582,332,871 B`，4 `.dpk` = `12,240,948,416 B`），复核 `pso_manifest_0x06803003.dw8vk` 零残留。
- [ ] **`M1.0.2`** 在 `y700_preload.c`（`:1100,1117,1145,1164,1183,1221`）补齐 `pathname`/`symbol` NULL 守卫；在 `y700_parallel_runner.py` 强制接入 `check_dw8_assets.py`。
- [ ] **`M1.0.3`** 锁定 `y700_calibrated_perf_model.json` v2（4 特征、`2128×1332`、MAPE **`5.3% / 6.18%`**），在报告记录原生 `3040×1904` 预测 **`12.09 ms / 7.60 W`（> `7.0 W`）** 并关联 Phase B/E Eco `60 Hz` / DRS / Tile 降耗计划。

#### `M1.1`：`WP-A1` — D3D9 `+0x1C` 碰撞根除（`GAP-P0-01`）
- [ ] **`M1.1.1`** 在 [d3d9_shim.c:1170-1220](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L1170-L1220) 后新增 `g_glyph_tags[4096]` 侧表及全部辅助函数。
- [ ] **`M1.1.2`** 按 §4.2 精确行号改造全部 **23 处** `+0x1C`（含 `vk_resolve_surface_id:870`、`recycle:909`、`tex_UnlockRect:1604` `g_vtbl_texture` 守卫、`dev_UpdateTexture:2767-2768`、`dev_SetTexture:3191`）。
- [ ] **`M1.1.3`** 运行 `./build/host_pc_san/asan_ubsan/dw8_smoke_test --test d3d9_com_header_no_glyph_collision` → **`5/5` PASS、`0` ASan/UBSan 告警**。

#### `M1.2`：`WP-A2` — Vulkan Resolve、`SGSR2 rt_count=0` 封存与 DRS `0..4` 止血（`GAP-P0-02`、`RC-03`、`RC-07`）
- [ ] **`M1.2.1`** 实现纯 FP32 `DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS = 14`（`0xBEEF0004ULL`），摘除 `get_or_build_sgsr2_pso`（`:1017-1029` `rt_count=0`）预热。
- [ ] **`M1.2.2`** 剥离 resolve 深度附件与计数误记、`depth_format=UNDEFINED`、统一双路径、设 `composite_touched_this_frame=1`（`internal.h:650`）、`active_depth_target` UI 守卫。
- [ ] **`M1.2.3`** 修复 `drs_changed`、`depth_copy_w/h`（`TextureObj:458/:477/:480`）、温控不覆写 `ENABLE_DRS=0`，更新 `MainActivity.kt:1930` 为 **`16:10 视口（待 Vert+）`**。
- [ ] **`M1.2.4`** **Lavapipe VVL**（`ASYNC_ENC=1/0` × `DRS 0..4..0` + `thermal=3`）→ **`vuid==0`、`sim_viol==0`、零 `OpTypeFloat 16`**。
- [ ] **`M1.2.5`** **RTX 4090 `dzn` 分级画质回归**：按 **§5.5 分级表** 全绿（`0->0` `inf dB`、`1` `>=0.95/31.0`、`2` `>=0.92/28.5`、`3` `>=0.89/26.5`、`4` `>=0.85/24.5`，白像素增量 `<0.1%`，`|ΔY|<1.5/255`，UI 锁 `3040×1904`）。

#### `M1.3`：`WP-A3` — Surface 租约、AudioFocus 与 Android 16 游戏豁免（`GAP-P0-03`、`GAP-P0-04`、`GAP-P0-08`、`D-07`）
- [ ] **`M1.3.1`** 实现 `dw8_window_lease_t`、延迟回收 `gen` 守卫、RAII 外层守卫、去重 `:1167/:1174` 音频暂停并全部移出锁外（审查 `:1554` `nativeStopGame`）。
- [ ] **`M1.3.2`** 实现 `AudioFocusRequest`、`ACTION_AUDIO_BECOMING_NOISY`、`noisyResumeBanner`、`g_pause_reasons` 位掩码与 **`duck_pos = duck_target = duck_len`（`720`）显式初始化**。
- [ ] **`M1.3.3`** 更新 `AndroidManifest.xml`：`<application android:appCategory="game">` + `<activity android:resizeableActivity="false">` + 固化 `D-07` X5 Lite 档案。
- [ ] **`M1.3.4`** 零真机门禁全绿：`host_surface_lease_test`（TSan+ASan `1,000` 次、`p99 < 20 ms`）、`host_audio_focus_test`（启动 `0 dB` + `-12.0±0.15 dB / 15 ms`）、`llvm-nm` 25 项 JNI 全匹配、`aapt2 dump xmltree` 断言 `appCategory=0` / `resizeableActivity=0x0` / `screenOrientation=0x6`。

#### `M1.4`：`WP-A4` — 原子落盘（含 `:2884`）、`GAP-P2-08` 与 10 槽外部存档时光机（`GAP-P0-07`、`D-05`）
- [ ] **`M1.4.1`** 实现 `atomic_file.h/.c`、`AtomicFileUtil.kt` 与 10 槽 SHA-256 备份模块，迁移 §7.1 全部 8 组写入点（含漏项 **`vk_adreno_core.cpp:2884`**、`TouchControlConfig.kt:346-357`、`MainActivity.kt:466/:501/:510/:2216/:2247`）。
- [ ] **`M1.4.2`** 运行 `tests/host_atomic_file_test.c`（故障注入 `1..5` + `SIGKILL` + 8 线程并发 + 校验器自愈 + 10 槽模拟目录轮转/篡改拒收/回滚）→ **100% PASS、`0` 残留 `.tmp`**。

#### `M1.5`：`WP-A5` — 遥测硬门禁、`S3b` 与状态探针 MVP（`GAP-P0-05`、`GAP-P0-06a`、`GAP-P2-15`）
- [ ] **`M1.5.1`** 修复 `audit_sim_quality.py`（`premature_exit`/`d3d9_stats_seen`、`2.35/2.42` 假 MAPE、`2128x1332`、DRS `mpix_3d`、`SHARD_MIN_PEAK_DRAWS`）、`host_pc/main.c:214`、`run_y700_parallel_matrix.py`（`13/41`、`verdict`、Wave 2 args、Wave 1 PNG）及 `y700_compare_and_calibrate.py` 组 `8..11`。
- [ ] **`M1.5.2`** 落地 `S3b_XLCombat_ForceOMP1`、导出 `dw8_dshow_is_playing()`、移除 `dinput8_shim.c:1180` 早退守卫并上线 `--state-script`（`0x00AAEEF4` + `world_mgr+0x08`）。
- [ ] **`M1.5.3`** 运行 `python3 -m unittest tools/sim/test_phase_a_gates.py -v` → **全部真实日志回放（`342` misses / `208` prewarm）与变异硬失败单测 100% PASS**。

#### `M1.6`：`WP-A6` — 本地可观测性、`-ffixed-x28` 崩溃取证与 BOLT 符号化（`GAP-P0-09`、`D-10`）
- [ ] **`M1.6.1`** 实现 `runtime/debug/dw8_crash_handler.h/.c`（`dw8recomp` **无 `-ffixed-x28` 编译**、`#undef DW8_USE_FIXED_X28`、`ucontext regs[28]`、全线程 `64 KiB` `sigaltstack`、不调 SEH）、`8 MiB` `mmap(MAP_SHARED)` 环形日志、`DW8_Watchdog`、`hitches.jsonl`、`host_pc/main.c --inject-crash`。
- [ ] **`M1.6.2`** 落地纯 Vulkan 1.0 **`vkCmdFillBuffer`** GPU 面包屑（禁用 `VK_AMD_*`）+ 受守卫 `VK_EXT_device_fault` 探测；落地 Kotlin `ApplicationExitInfo`、`UncaughtExceptionHandler`、诊断 ZIP 导出、Mark Issue 与 `debug-repro` HWASan flavor。
- [ ] **`M1.6.3`** 补齐 `-Wl,--build-id=sha1`、`-gline-tables-only -fno-omit-frame-pointer`、BOLT **`--update-debug-sections`**、pre-strip `build/symbols/<build-id>/` 归档及 `tools/debug/symbolize_crash.py`（剥离 `*.cold.*` + 回查 `/* 0x00XXXXXX */`）。
- [ ] **`M1.6.4`** 零真机门禁全绿：`--inject-crash=segv|abrt|hang` + `SIGKILL` 环形日志存活 + `symbolize_crash.py` 端到端还原 + `llvm-readelf -n` 三阶段 `build-id` 一致 + `llvm-symbolizer` 热/冷冒烟 PASS + 面包屑 VVL `VUID==0`。

#### `M1.7`：`WP-A7` — 永久个人签名、版本统一与构建卫生（`GAP-P2-14`、`D-05`）
- [ ] **`M1.7.1`** `build_apk.sh:515-528` 与 `build.gradle.kts:54-68` 强制使用 `~/.dw8_y700_personal.jks`（彻底删除 `debug.keystore` 回退），统一 `versionName = "1.0.0-y700"`，去 `build_ffmpeg_arm64.sh:95` `--cpu=armv8.2-a`，`build_apk.sh:69-72` 默认切 `DW8_Canonical`。
- [ ] **`M1.7.2`** 静态门禁全绿：缺 `.jks` 构建必失败、`apksigner verify --verbose --print-certs` 匹配锁死指纹、`check_arm64_isa.sh` `SVE_TOTAL == 0`。

#### `M1.8`：Phase A 联合门禁回归与放行 Phase B（零真机）
- [ ] **`M1.8.1`** 用 `DW8_Canonical/` + `--state-script` 跑完双波次仿真矩阵：全部必须分片无提前退出、`vuid==0`、`sim_viol==0`、W2 `pso_misses==0`、`wave2_peak >= 0.70 * wave1_peak`、`verdict.overall_pass == true`；单独评估 `S3b` 实验数据。
- [ ] **`M1.8.2`** 完成全量 Android ARM64 APK 交叉编译与 §11.4 全部静态门禁复核，签署放行 Phase B（仍保持 100% 零真机依赖直至 `Gate-HW0`）。

### 11.4 Phase A 整体验收签核总表（`GAP-P0-01..09` + `GAP-P2-08/14/15` 全覆盖）

| 签核项 | 对应 GAP / 决策 | 100% 零真机量化 DoD | 状态 |
| :--- | :--- | :--- | :---: |
| **`M1.0` 资产与仿真 v2** | `D-01`, `D-06` | `47 H*.bin` + `4 .dpk` exit `0`；`y700_preload` NULL 守卫完成；`7.60 W` 风险登记 | `[ ]` |
| **`M1.1` COM 头防撞** | `GAP-P0-01` | `smoke_test` `5/5` 全绿，23 处 `+0x1C` 收口，`0` ASan/UBSan 告警 | `[ ]` |
| **`M1.2` Resolve / DRS** | `GAP-P0-02`, `RC-03`, `RC-07` | Lavapipe `VUID==0`；`dzn` **分级表**全绿（DRS 4 `>=0.85/24.5 dB`）；白增量 `<0.1%`；文案诚实 | `[ ]` |
| **`M1.3` 租约 / 音频 / 豁免** | `GAP-P0-03/04/08`, `D-07` | Host TSan `1,000` 次 `0` 竞态/`p99<20ms`；启动 `0 dB` + 闪避 `-12 dB`；`aapt2` `appCategory=game`；`llvm-nm` 25/25 | `[ ]` |
| **`M1.4` 原子写 / 备份** | `GAP-P0-07`, `GAP-P2-08`, `D-05` | 故障 `1..5` + `SIGKILL` + 8 线程 + `:2884` + 10 槽备份单测全绿 | `[ ]` |
| **`M1.5` 遥测与探针** | `GAP-P0-05/06a`, `GAP-P2-15` | `test_phase_a_gates.py` 全绿；Wave 1/2 隔离；`13/41` 单一 `verdict` | `[ ]` |
| **`M1.6` 本地可观测 / 符号化** | `GAP-P0-09`, `D-10` | `--inject-crash` 还原至 `L_00XXXXXX`+x86；`SIGKILL` 日志存活；`vkCmdFillBuffer` `VUID==0`；BOLT `build-id` 一致 | `[ ]` |
| **`M1.7` 永久签名与卫生** | `GAP-P2-14`, `D-05` | 缺 `.jks` 必失败；`apksigner` 指纹锁死；`1.0.0-y700` 统一；`SVE_TOTAL==0` | `[ ]` |
| **`M1.8` 总评放行** | `D-08` | 以上全部 `[x]` → **放行 Phase B（保持零真机至 `Gate-HW0`）** | `[ ]` |
