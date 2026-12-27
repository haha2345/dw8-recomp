# 联想拯救者 Y700 第五代（TB323FU）《真·三国无双 7 with 猛将传》Phase B 核心体验正确性与编译提速详细实施方案与里程碑（v0.1 初稿）

> [!IMPORTANT]
> **文档状态、基线指纹、范围边界与行号约定（v0.1 Draft）**
> - **文档状态**：**v0.1 初稿（Draft）** —— 本次仅输出工程规划文档，未修改任何源码、构建脚本、已有文档或二进制产物。待用户审阅确认第 17 章待决策项（`D-13`–`D-18` 等）后，定版为 v1.0 并同步回写总方案勘误表。
> - **代码基线**：分支 **`y700-phase-a`**，当前 **`HEAD = d5328b9`**（`docs(phase-a): complete M1.8 joint sign-off (32/32 PASS) and fix M1.6.4b artifact path`），Phase A 起点冻结标签 **`y700-phase-a-base`**。
> - **Phase A 签核锚点**：[phase_a_gate_verdict.json](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/build/host_pc/y700_matrix_out/phase_a_gate_verdict.json) **`overall_pass: true`（`32/32` PASS，0 失败，0 跳过）**；Release `NT_GNU_BUILD_ID` **`6f1cf51bf1122d78b49f2a58beb4c7699c32305f`**（`prebolt=6f1cf51bf1122d78b49f2a58beb4c7699c32305e`）；Release APK **`build/android_arm64/dw8-recomp-y700.apk`**（`36,198,619 B`，SHA-256 `74176c685b8cdc3fba15a07506dec235a58053b04695fc6e88099047664ddbf2`）；`debug-repro` HWASan APK（`106,846,591 B`，SHA-256 `2083d3675df274ac5c3d77a99c6d6a0515968accf2a74970a5313a97ce24a534`）；永久个人签名指纹 `a7d0eb27d840e1508bbc9a3e112a9f71c1ef6e20814f5e6a2bc55df951f28674`（详见 [Phase A 实施文档 v2.1 §11.5](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/Y700_Phase_A_止血与可信观测详细实施方案与里程碑.md)）。
> - **对齐基线**：[Phase A 止血与可信观测详细实施方案与里程碑.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/Y700_Phase_A_止血与可信观测详细实施方案与里程碑.md)（v2.1 定版）与 [Y700_商业上线差距审计与超越级全内容闭环实施方案.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md)（v2.2 总方案）。
> - **验证边界（`D-08` 硬锁）**：**Phase B 全周期 100% 在本地 WSL2 已标定仿真环境闭环**（Host ASan/UBSan/TSan + Kotlin JVM 单测 + Lavapipe VVL + RTX 4090 `dzn` + ARM64 `qemu-aarch64` 用户态验证 + NDK ARM64 交叉编译与静态门禁；可选 API 36 `sw>=600dp` AVD 验证 Android API 调用不崩），**零物理 `TB323FU` 真机依赖**。为确认 `D-15`（FMV 色彩矩阵）与原版行为，允许引用 **Windows PC 原版参考截帧**（非真机）。物理 `TB323FU` 仅在 Phase C 闭环后 **`Gate-HW0`** 首次接入。
> - **范围覆盖**：严格对齐总方案 v2.2 §10 Phase B 行 —— **`GAP-P1-05..14`**、**`GAP-P1-19..26`**、**`GAP-P2-04/11/12/13`**（共计 22 项），并纳入本次源码级复核新发现的 **`NEW-B01..NEW-B15`**。
> - **行号政策**：**本文全部源码行号以 `d5328b9`（分支 `y700-phase-a`）为准**。经 4 组只读源码核验，总方案 v2.2 中多处行号已漂移 10–300 行且存在多项前提性误判（详见第 2 章勘误表）。凡未在本次核验中定位到精确行号处，一律仅引用函数名或文件级路径，绝不杜撰行号。

---

## 第 1 章：Phase A 交接基线与继承硬约束

### 1.1 Phase A（`M1.8`）实测交接指标总表

| 指标维度 | Phase A `M1.8` 实测值 | 基线 / 门禁对比 | Phase B 含义 |
| :--- | :---: | :---: | :--- |
| **`S3` `prod_cpu + enc_cpu`** | **`57.750 ms`** | vs `M1.0` `59.778 ms`（`-3.39%`） | 冻结为 `phase_b_perf_baseline.json`；M2.11 退化红线 `<= +3.0%` |
| **`S3` `pred_y700_gpu_ms`**（v2 模型） | **`12.96 ms`** | vs `M1.0` `12.87 ms`（`+0.70%`） | 冻结为原生 `3040×1904` 基线；M2.11 退化红线 `<= +2.0%` |
| **`S3` `pred_y700_watts`**（v2 模型） | **`8.60 W`** | vs `M1.0` `8.49 W`（`+1.30%`） | **已超 `7.0 W` 预算！** 需经 **`D-13` 电池默认 DRS 2**（预测 `~6.74 W`）压入红线 |
| **`S3` `peak_draws` / `p99` / `RSS`** | **`2340` / `14.96 ms` / `1265.6 MB`** | `vuid==0`, `sim_viol==0`, `p99<17.5 ms` | 正常基线（`Oryon CPU = 6.64 ms`） |
| **Wave 2 `prewarm_pso` / `unique_spv`** | **`204` / `509`** | `corrupt_entries=0`, W2 `pso_misses==0` | 仅覆盖 Phase A 窄语料；Phase B 重提着色器与升级 `PsoKey v3` 后于 `M2.11` 全量重采 |
| **BOLT profile 匹配率** | **`785 / 33651`（`2.3%`）** | 1,089 hot / 2,015 cold stubs | **实为合成调用边假 profile 副作用**（见 `ERR-B07`），`WP-B1` 默认切为 `functions` 模式 |
| **Release / `debug-repro` APK 门禁** | `SVE=0 MOPS=0 CSSC=0`、`x28` A+B+C PASS | JNI `34/34` 双向精确匹配、`Hor+` 0 命中 | Phase B 全部新增导出与模块必须维持全绿（`MOPS` 正则将于 `WP-B1` 补漏） |

### 1.2 遗留告警交接去向

| Phase A 告警项 | 实测详情 | 责任阶段与处理去向 |
| :--- | :--- | :--- |
| **`nav_warnings`** | `S2` `peak_draws=91 < 500`、`S4` `peak_draws=126 < 500` | **交接 Phase C**（待 KTGL 文字渲染钩子菜单导航解决；Phase B 继续诚实披露不伪装） |
| **`power_warnings`** | 原生 `3040×1904` `est_power_w=8.60 W >= 7.00 W` | **Phase B `D-13`（电池 Balanced 默认 DRS 2 → `~6.74 W`）** + Phase E（`Heap[2]`/`Type[9]`/`local_read`/FDM/Eco `60 Hz`）联合闭环 |

### 1.3 Phase B 必须继承的 9 条硬约束

1. **D3D9 32 字节客机 COM 对象头已满载**：Phase A `e97cf2b` 已将 `glyph_spr` 迁出至 `416 KiB` 无锁 LUT + `1024` 槽溢出表（[d3d9_shim.c:1233-1470](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L1233-L1470)），`+0x1C` 初始化为 `0xFFFFFFFF`（`:772`）并保留给各对象原有辅助字段（StateBlock 索引、Volume 深度等）。**Phase B 严禁在 32 B COM 头新增任何元数据**，所有新关系（如 `g_subres_parent`）一律使用宿主机侧表，且必须保持 `test_d3d9_com_header_no_glyph_collision`（[smoke_test.c:365](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/smoke_test.c#L365)）常绿。
2. **DRS `sx/sy` 坐标映射全覆盖**：Phase A `db64a2a` 上线了 5 档 DRS 与 `120` 帧冷却迟滞后，场景 RT 尺寸可能小于客体逻辑/输出尺寸。**所有客体空间矩形**（`VkClearRect`、scissor、viewport、RT 快照拷贝区域）必须统一经过 `sx/sy` 缩放映射。
3. **内置着色器零 FP16 与 `SGSR2` 封存**：`SPATIAL_CR_CAS`（builtin `14`）及全部内置着色器严禁出现 `OpTypeFloat 16`；`10`/`11` 号 `SGSR2` 枚举保持封存至 Phase E（须双 RT `rt_count=2`）。
4. **Gamma / LUT 必须在超分之后执行**：`dev_SetGammaRamp` 的 256×3 LUT 须挂在 `SPATIAL_CR_CAS` 放大完成后应用，默认旁路恒等。
5. **`PsoKey` / Push Constant 变更联动规则**：任何修改 `PsoKey` 布局或 `dw8_vk_push_constants_t` 尺寸的操作，都必须触发 prewarm 配方重建、递增 schema 版本号，并通过 `y700-sim-kit` 的 `dw8_y700_sim_check_pipeline_limits` 校验（[vk_adreno_core.cpp:706](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L706)）。
6. **`-ffixed-x28` 编译隔离铁律**：新 C/C++ 模块不得破坏 `ISA_BASE_FLAGS` / `ISA_X28_FLAGS` 分离；涉及信号/崩溃/JNI 的模块严禁带 `-ffixed-x28`；必须持续通过 `tools/android/check_x28_abi.py` Gate A+B+C。
7. **持久化一律走 `atomic_file`**：Phase B 新增配置项（如电源模式、帧步治理开关）、`user_learned.dw8vk` 压缩落盘及缓存侧车均须使用 [atomic_file.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/atomic_file.h) 双级策略（`CRITICAL_DATA` 或 `REGENERABLE_CACHE`）。
8. **环境变量熔断白名单**：Phase B 全部新开关必须以 **`DW8_`** 或 **`Y700_`** 开头，直接复用现有 `applyEarlyEnvOverrides`（[MainActivity.kt:516-523](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt#L516-L523)）→ `nativeApplyEnvOverrides`（`jni_bridge.cpp:2071`, `:399-401`）下发通道，无需改白名单逻辑。
9. **长阻塞操作必须挂接看门狗豁免位**：内存回收、并行 PSO 预编译、VFS 退出 `join` 等可能超 `2,000 ms` 的操作必须挂接 [dw8_crash_handler.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/debug/dw8_crash_handler.h) 的 `dw8_watchdog_set_exempt(mask, enable)`（弱符号导入范式见 `vk_adreno_ops.cpp:50`）。

---

## 第 2 章：源码级复核勘误表（`ERR-B01`..`ERR-B23`）

在编写本规划前，我们于 `HEAD d5328b9` 对总方案 v2.2 涉及 Phase B 的 22 项 GAP 做了全量只读源码复核。以下 **23 项**勘误/新发现直接改变设计方案、优先级与验收门禁。

| 勘误编号 | 关联 GAP | 总方案 v2.2 原陈述 | `d5328b9` 源码/实测真相 | Phase B 权威裁决 |
| :---: | :---: | :--- | :--- | :--- |
| **`ERR-B01`** | `P1-05` | 宣称 `ktgl_hook.cpp` 需先抓帧确认上传 `Proj` 还是预乘 `VP`/`WVP`，并假设游戏构建 16:9 矩阵 | `misc_win32_shim.c:120` 告知游戏后备缓冲为 **`1920×1200`（16:10）**！`is_d3d9_persp_16x9`（`ktgl_hook.cpp:131-180`）仅接受裸 `Proj` 且要求 `aspect ∈ [1.70, 1.85]`，**若游戏按后备缓冲算出 `aspect=1.6`，现有钩子大概率是死代码**；且仓内零日志记录矩阵形态。同时已定位 **唯一 KTGL 相机透视构造器 `L_00515A60`**（`dw8_chunk_010.c:71053`，仅 1 个调用点 `L_005158A0`@`0x005159A1`） | **先探针实测 `L_00515A60` 的 `fovY`/`aspect`**，首选经 `DIRECT_CALL_WRAPPERS` 挂接相机源头（零着色器/push-constant 改动，`D-14`）；着色器 `80 B` 备选方案仅在探针/重 lift 失败时经 Re-plan 启用 |
| **`ERR-B02`** | `P1-06` / `P1-08` | 仅称 “`options_hash32=0` 且加载端不校验” | **更严重的静默失配缺陷！** 离线 CLI（`dw8_shader_lift_cli.cpp:485-487`）传入全零 `opts{}`（`strict_fp16_taint=0, water_refl_fp32=0, ps_fp32_rt_mask=0`；`sm3_spv_emit.cpp:3199-3203` 仅在 `opts==NULL` 时启用安全默认！），而运行期 JIT（`vk_adreno_ops.cpp:3862-3867`）传入 `strict=1, water=1, rt_mask=0xF`；运行期查表仅按 **`bytecode_hash64`**（`vk_adreno_ops.cpp:3855-3856`, `vk_adreno_internal.h:787`），加载器（`vk_adreno_core.cpp:3168-3183`）从不比对 `options_hash32`；且 `options_hash32` 目前实为标志位（`0` 或 `0x100`）而非哈希！**这直接解释了全部 68 个 cube shader 均带 `RelaxedPrecision` 且 597 个发布 PS 缺乏 RT 保护的根因** | 统一提取 `dw8_vk_default_prewarm_opts()`；改为真 `fnv1a32` 选项+emitter 版本哈希；升级 `DW8_SPV_CACHE_VERSION=3`；查表键改为 `(hash64, options_hash32)`，失配即拒绝并回退 JIT |
| **`ERR-B03`** | `P1-06` | 称提取盲区为 “`102 LINKDATA + 12,137 DPK` 条目未解析” | `build_apk.sh:745-747` 指向的本地 `$GAME_DIR`（`DW8/`）中，DLC 以 **`12,137` 个松散 `RES/D*.bin` / `3*.bin`** 形式存在（仅 5 个 `>64 MiB`）。`extract_dw8_shaders.py:213-237` 的 `scan_extra_dirs` 已裸扫 `<=64 MiB` RES 文件但命中 `0` 着色器——**真正卡点是未对 RES/DLC 载荷做 Koei 分块 zlib 解压**（而 Python DPK 解析器已现成存在于 `tools/pack_dlc.py:21-27,182-245`） | 提取器同步支持：① `>16 MiB` `LINKDATA` 流式分块解压（`64 KiB` 重叠滑动）；② 松散 `RES/DLC` Koei 分块解压；③ 复用 `pack_dlc.py` 结构的 `DW8DPK01` 遍历器 |
| **`ERR-B04`** | `P1-07` | 未点明并行预编译锁模型与合并脚本撞哈希问题 | `prewarm_builtin_psos`（`vk_adreno_ops.cpp:2124-2167`，旧行 `:1909-1949`）在 `b.mtx` 锁内串行编译；`.cache` 加载（`vk_adreno_core.cpp:3191-3209`）确无 `pipelineCacheUUID`/vendor/device 校验（Vulkan 规范允许驱动自忽略不兼容数据，校验属纵深防御与触发重建）；`tools/sim/merge_prewarm_caches.py:261-270` 仅按 `bytecode_hash64` 去重并保留首条，混合选项时会静默吞掉新条目 | 新建独立模块 `vk_pso_prewarm.cpp` 实现锁外多线程私有 `VkPipelineCache` + `vkMergePipelineCaches`；`merge_prewarm_caches.py` 同步改用 `(hash64, options_hash32)` 复合键 |
| **`ERR-B05`** | `P1-08` | 将循环不动点/相对寻址/`CALL` 与当前问题并列 | 实测当前语料 `596` 个 PS 中 **`0` 个使用 `CALL`/`LOOP`/`REP`/`LABEL` 或相对寻址**（FP16 仅限 PS，`analyze_fp16` 对 VS 早退于 `sm3_ir.cpp:659`）；这三项当前为潜在缺口（待 `P1-06` 扩量语料后可能出现） | 优先修复 `ERR-B02`（离线选项统一立刻激活全部 597 PS 的严格污点与 cube FP32），再补齐 `is_high_prec_math_op` 反向播种 `TAINT_PRECISE`、循环回边、保守相对/`CALL` 与 `water_2d_samp_mask` |
| **`ERR-B06`** | `P1-14` | 要求合并至 **`<= 75` 个 TU**（按函数数 `chunk_size=500`）并称需改构建列表 | 实测 `generated/chunks/` 共 `10,768` 文件：**`20` 个满 500 函数（占 `~137 MB`！`dw8_chunk_000.c` 高达 `21.1 MB`）**、`1,245` 个 2–499 函数、`9,503` 个单函数（仅占 `32 MB`）。`build_android_arm64.sh:54,75` 与 `build_lifted.sh:66` **均为 glob 枚举而非硬编码列表**，ThinLTO 已默认开启（`build_android_arm64.sh:35-38`）；`build_android_arm64.sh:4` “74 chunks + 1 = 75” 注释失实。**按函数数强凑 `<=75` TU 会产生 `>20 MB` 巨无霸 TU，严重拖垮并行编译墙钟时间！** | 改为 **`D-18` 按字节/IR 预算装箱（`<= 3 MB/TU`，约 `70–150` 个均衡 TU）**，合并单函数并拆分 `21.1 MB` 超大 chunk，无需改 CMake/脚本清单，仅修注释 |
| **`ERR-B07`** | `BOLT`（Phase A 遗留） | 未查明 BOLT profile 匹配率仅 `785/33651`（`2.3%`）原因 | `build/symbols/6f1cf51.../bolt.log` 证实：**`gen_bolt_fdata_from_pgo.py` 生成的是纯调用边合成假 profile（0 条条件分支记录！）**；BOLT 在无分支数据下盲排基本块，导致 **无条件跳转 `+65.2%`、执行指令数 `+1.9%`**，实际可能劣化性能！ | `WP-B1` 新增 `DW8_BOLT_MODE=functions\|full\|off`，**默认 `functions`**（移除 `--reorder-blocks`/`--split-all-cold`），硬门禁 BOLT 后执行指令数 `<=` prebolt；真实 `bb-addr-map` 分支 profile 归入 Stretch |
| **`ERR-B08`** | `difftest`（`P1-14` 验证） | 暗示用 `difftest` 回归 `cg_cluster` 分块合并 | `tools/lift/difftest.py:511-560` 自建单 TU 重 lift 种子，**与 `generated/chunks/` 分块完全解耦**，无法检出分块 bug；且 `build/difftest_run.log` 仍为 `1 PASS / 7 FAIL` 噪声基线（`eax` 高 16 位 / Unicorn x87 状态字差异） | `WP-B1` 改用 **25,901/25,901 函数体归一化哈希一致**（归一化 `_ic_[cjsw]\d+`）+ `.a` `nm` 符号集全等 + 矩阵 `S0/S3` 验收 |
| **`ERR-B09`** | `P1-12` | 仅指出 `jni_bridge.cpp:684`（现 `:868`）死开关、`target_fps=60` 忽略 `Vsync=0/2` | **三项严重漏报**：① `dw8_telemetry.c:178,426` **每 `250 ms` 强制把 `prefer_power_efficiency=1` 写回调度器**，覆写任何 JNI 层修复！② `prefer_pe=1` 在 `vk_adreno_core.cpp:2719-2729` 使 `level=2`、`want_fdm=1`，导致 **连 `NORMAL` 温控下都恒常请求 FDM**！③ `MainActivity.kt:599-615` `requestY700120HzDisplayMode()` 取 `maxByOrNull { it.refreshRate }`，对照真实 TB323FU 6 档模式表，**实际错选了 `165 Hz`（`modeId=2`）而非 `120 Hz`（`modeId=1`）！** 另：`target_fps` 已响应 `Vsync=2`（`30 FPS`），真正未实现的是 `Vsync=0`；`vk_adreno_ops.cpp:2554-2574` 基于 `now + 2*refresh` 非锚定，`vkGetPastPresentationTimingGOOGLE` 从未加载；`Y700_SIM_REFRESH_HZ` 在 `y700-sim-kit` 零引用，仿真中从未演练节奏路径；`AThermal` 仍 0 引用 | 治理器引入 `dw8_telemetry_set_user_power_mode`；解耦 FDM 与 `pe`；抽离 `DisplayModePolicy.kt` 严禁 `maxByOrNull`；新建可单测的 `dw8_present_pacer.{h,c}`；`y700_sim_kit_phase_b.patch` 模拟 `120 Hz` 时序；`dlsym` 接入 `AThermal` 与电压/电流上报 |
| **`ERR-B10`** | `P1-13` | 建议挂接 `0x00AB9A90`/`L_009CA3B0`/`L_0078C600` 做 `1/60s` 可变累加器与 `150ms` 三次缓动慢动作 | 源码证伪：**引擎本身就是定步帧计数模型**！`0x00AB9A90` 是**每帧逻辑步数整数（`1` 或 `2`）**；`L_009CA3B0`（`chunk_311.c:8`）为 setter，`L_0078C600`（`chunk_017.c:8`）为重算/初始化（读 `0xABBAB8`，写 `0xA4E050=60/ecx` 等），**两者均为直接 C 调用，`dw8_hooks.c` 无法拦截**！现有 `dw8_dt_advance_monotonic_ns`（`misc_win32_shim.c:363-404`）共享单一全局 `g_dt_prev_raw_ns`，音频线程高频轮询使主线程卡顿几乎永不触发钳制；`dw8_dt_normalize_sec`/`get_scale`/`set_target_fps` 均 `0` 调用死代码 | 范围重定义为 **`dw8_frame_step_gov.{h,c}`（`D-17` 默认关）**：在 Present 边界按 P95 帧耗直接写 `0xAB9A90/0xAB9A94/0xA4E050` 切换原生 `1|2` 步进模式（保护 `007AD816` 强制过场模式不被覆写）+ 将 `dt` 钳制改为 per-thread TLS |
| **`ERR-B11`** | `P1-19` | 仅提 `dw8_mem_on_level_transition` 0 调用与 `com_alloc` 只增不减 | **补充高危隐患**：`dw8_com_alloc`（`mem.c:533-558`）在 `6.5 MiB` 竞技场满后回退 `dw8_heap_alloc`，但 **`dinput8_shim.c:49-53`（`di_addref_va`）与 `xaudio2_shim.c:59-91` 的区间检查会拒收非竞技场对象，直接破坏引用计数**！且 `dinput8` freelist（`:35-41`，上限 `64`）无互斥锁；`onTrimMemory` 在 Kotlin 中 `0` 实现 | 补 per-size slab + 互斥锁 + 竞技场回退告警；`dw8_level_watch_tick()` 独立于脚本引擎每帧探测；新增 `TrimPolicy.kt` + `nativeOnTrimMemory`；看门狗增 `bit 7 MEM_RECLAIM` |
| **`ERR-B12`** | `P1-20` | 仅提缺 `dw8_archive_extract_shutdown()` 与 `g_path_cache` 超订 | **补充遗漏**：`dw8_archive_unmount()`（`archive_vfs.c:1505`）在 JNI 层 **从未调用**；`g_path_cache` 位于 `kernel32_shim.c:114-115`（扩至 `16384×2` 后 BSS 增至 `16 MiB`） | 补齐 `shutdown`（`cancel` + 线程循环检查 + `join`）与 `nativeStopGame`/`onDestroy` 调 `unmount`；`g_path_cache` 改惰性 `calloc` 防常驻膨胀 |
| **`ERR-B13`** | `P1-21` | 行号引用 `steam_api_shim.c:521` | 实际声明 `:519`、误写 `rid` 至 `p_appid` 位于 **`:530`**；`g_dyn_dlc_scanned`（`:97`）无锁竞态；`pipe()`（`:451-459`）每次调用新建管道；21 项中仍有 **9 个缺失 Steam AppID**（对应 `316446-8`、`316864-9`）需外部/离线考证 | 新建 `steam_dlc_table.{h,c}` 收录全 21 项映射、互斥锁、`steam_invalidate_dlc_cache()`、`uint64_t` 日志掩码，并复用 `dw8_mem_is_committed` 替代 `pipe()` |
| **`ERR-B14`** | `P1-22` | 要求“默认生产启用 `SDL_AUDIO_SAMPLES=192`”、“包裹 `SDL_aaudio.c:384` `LOGI`”、“加 `1.5 ms` 前瞻 `-1.0 dBTP` 真峰值限幅” | **三项重大失实**：① **`SDL_AUDIO_SAMPLES=192` 在仿真与生产均完全无效！** `SDL_audio.c:1287-1294` 仅在 `want.samples==0` 时读该变量，而 `FAudio_platform_sdl2.c:158-170` 恒显式传 `480`（全部 10 份参考日志均实测 `q=480`）；② **`SDL_aaudio.c:384` `LOGI` 早已由 `:31-35` `#if 0` 编译移除**，已交付 `libSDL2.so` 不含该字符串；③ 全部 10 份参考日志 **`limiter_active_blocks=0`，最大 `peak_pre_limiter=0.600`（`-4.4 dBFS`）**，限幅器从未介入 | 范围重定义：patch `FAudio_platform_sdl2.c` 真正支持 `DW8_AUDIO_QUANTUM`（`D-16` 默认保持 `480` 待 `Gate-HW0` A/B）；动态登记 `SDL_AudioDeviceID` 废除 `2..16` 循环；`audit_sim_quality.py` 增纯 Python BS.1770 `4×` 真峰值离线检测；静态门禁守卫 `LOGI` 保持关闭；前瞻 TP 限幅降为 Stretch |
| **`ERR-B15`** | `P2-11` | 称 `faudio_backend.c:927-942` 每次漏 `1060 B` 并建议“静态缓存”；称非 `{1,2,6}` 声道静音丢弃 | **多处错误**：① `GetRegistrationProperties` 分配位于 **`xaudio2_shim.c:106-117`**（非 `faudio_backend.c`）；② **静态缓存会直接破坏客体堆！**（按 XAPO 契约调用方须 `CoTaskMemFree` → `misc_win32_shim.c:498` `dw8_heap_free`）；③ 实际运行的是原生 FAudio/FAPO（`FAudio.c:1629-1643` 自行释放），客体路径几乎不触达（实测泄漏≈`0`）；④ 非 `{1,2,6}` 声道**仅跳过混响、干声照常播放**（`faudio_backend.c:1092-1097`），且 10 份参考日志 **`0` 次创建 `AudioReverb` XAPO** | **拒绝静态缓存方案**，保持契约正确分配并仅加调用计数器监控；**正式砍掉无实测需求支撑的 NEON Freeverb 兜底** |
| **`ERR-B16`** | `P1-23` | 引用 `vk_adreno_core.cpp:701-702`；假设 `h>=720` 必用 BT.709；假设在 shim 做 16:10 黑边 | `vk_adreno_core.cpp:701-702` 实为管线布局代码，Vulkan 侧无 FMV 专用路径；宽高比由客体 D3D9 四边形几何决定（`dshow_shim.c` 宣称 RGB24，纹理拷贝按 `tw/th` 钳制）；**全部仿真日志均因 `DW8_PREFER_SD_MOVIES=1` 或缺 `H*.bin` 回落播放 `M*.bin`（`800×452`），HD/BT.709 从未在仿真中运行！** 且 PC 原版 WMV DMO 多默认 BT.601，按高度盲切 BT.709 反可能偏离原版 | `M2.0` 立即将仿真切至 `DW8_Canonical` + `DW8_PREFER_SD_MOVIES=0`；补 `sws_setColorspaceDetails` 并设 `DW8_FMV_COLORSPACE=auto\|601\|709`（`D-15` 待 PC 原版截帧定夺）；基于 `build/ffmpeg_x64` 静态库（6.1.2）做纯 C 合成彩条 `ΔE2000` 离线验证；客体四边形 letterbox 列为 Stretch |
| **`ERR-B17`** | `P2-12` | 称忽略 `dw8_config.ini` `MovieMode` | `MovieMode` 早已在 `misc_win32_shim.c:137-141` 注册表默认值、`reg_load_config_ini` 与 `jni_bridge.cpp:1162` 热重载中支持，**且由客体自行读取（`0x00ABBA80`）**，shim 不应重复读取；`mseek_SetRate`（`dshow_shim.c:1750-1766`）未重置 `a_clock_base_100ns` 属实 | 仅修 `mseek_SetRate`（调用 `graph_reset_clock_anchor_locked(g)` + 防 NaN）；`MovieMode=0/1/2` 改为仿真行为验证 |
| **`ERR-B18`** | `P1-24` | 称 `TouchControlConfig.save()` 非原子 | Phase A `WP-A4` 已完成迁移（`TouchControlConfig.kt:353-360` 已调 `AtomicFileUtil.writeAtomicText(... CRITICAL_DATA)`）；双死区 `0.04 + 0.08×0.96 = 0.117` 属实；`22 px` 圆角零避让属实但对角实际裁切仅 `~6 px`、最近默认按钮距边 `~58 px`（低风险） | Core 聚焦单层死区直通与 `TouchLayoutMath.kt` 圆角安全内缩；场景 morphing HUD 与 6 扇区护卫轮盘列为 Stretch |
| **`ERR-B19`** | `P1-26` | 称 Android 层混用机身马达与手柄马达、未调 `InputDevice.getVibratorManager()` | `MainActivity.kt:798-810` **早已按 `InputDevice.getDevice(id).vibratorManager` 路由并仅在 `pad 0` 无外设马达时回退机身**！真正缺陷是：① `dw8_rumble_event_t`（`dw8_sched.h:102-108`）丢弃 `pad_idx`（`jni_bridge.cpp:597-611` 硬编码 `0`）；② 将双马达 `max(low, high)` 塌缩为单马达 `createOneShot`；③ 无 `Composition` 波形 | Core 补全 `pad_idx`/`preset_id` 全链路与双马达 `CombinedVibration.startParallel`；7 类 `Composition` 波形列为 Stretch |
| **`ERR-B20`** | `P2-13` | 要求直接拆分 `trig_z = lt - rt` 为独立双轴 | `sdl_input_backend.c:543-548` 注释指出 `Launch.exe` **Profile 10 将 L2/R2 映射到 `lZ±`**（数字按钮 `btns[10]/[11]` 已带施密特迟滞独立上报于 `:529-541`）—— **直接拆分会破坏 Profile 10！** 另：`MainActivity.kt:1279-1292` `surfaceChanged` 对同 `Surface` 纯尺寸变更直接返回，导致 `dw8_surface_lease` 记录尺寸过期 | `trig_z` 改为 **`last-wins`（双按时 `lZ` 输出最后按下侧）** 保留数字键兼容 Profile 10；新增轻量 `nativeSurfaceResized(w, h)` 更新租约尺寸与 resize epoch |
| **`ERR-B21`** | `P1-09` | 称 `cube_UnlockRect` 漏 `level>0`、shim `bpp` 错算 `R16F`/`RG32F` | `cube_UnlockRect`（`d3d9_shim.c:1978-2017`）**现已上传 `level>0`**；**新缺陷**：`cube_LockRect`（`:1947`）、`vol_LockBox`（`:2161`）、`voltex_LockBox`（`:2241`）**忽略 `pRect`/`pBox` 偏移！** `d3d9_calc_pitch`（`:1099-1129`）错的是 **`G16R16F (112)=2 B`（应 `4 B`）** 且缺 `R8G8B8`/`Q16W16V16U16` 等；`R16F`/`RG32F` 错在 **vk 上传表 `vk_adreno_ops.cpp:3003-3013`**；`dw8_vk_upload_volume_box`（`:3507-3523`）确拒 `level!=0` 且 `bpp` 仅支持 `1/4` | 抽离共享 `d3d9_fmt_table.{h,c}` 统一双端；补 `g_subres_parent` 侧表、Lock 偏移、Volume `level>0`、`vol_GetContainer` QI 与原生 BC1-5（含 `ATI2` 通道 swizzle） |
| **`ERR-B22`** | `P1-11` | 称混淆 `RS194` 与 `RS195`/`RS175` 阴影偏移 | 源码 `vk_adreno_ops.cpp:907-914` 已正确使用 `RS195`/`RS175`（`RS194` 仅作 `SRGBWRITE`），真正错误是**非 `D24` 偏移缩放硬编码 `1024`**（`D32F`/`D32S8` 应 `2^23`，`D16` 应 `2^16`）；**新发现三项缺陷**：① `dw8_vk_clear`（`:2191`）忽略 viewport 与 scissor，破坏 **2P 分屏**；② 模板掩码 `compareMask`/`writeMask` 硬编码 `0xFF`（忽略 `RS58/59`），`back=front`（忽略 `RS185..189`）；③ 混合因子 `12/13`（`BOTHSRCALPHA`/`BOTHINVSRCALPHA`）漏映射 | 全面修复 `VkClearRect[]`（交集 viewport/scissor + DRS 缩放）、动态 `BLEND_CONSTANTS` + 因子 `12/13`、动态模板掩码 + 背面操作（升级 `PsoKey v3`）、惰性颜色 RT 快照、精确深度偏移比例 |
| **`ERR-B23`** | 静态门禁 | 默认 `check_arm64_isa.sh` 完整覆盖 MOPS 指令 | `tools/android/check_arm64_isa.sh` 的 MOPS awk 正则仅匹配 `cpy*` / `setg*`，**漏检标准 `set[pme]` 形式！** | 在 `WP-B1` 扩展正则为 **`(cpyf?[pme]\|setg?[pme])`** 并复核全库零命中 |

---

## 第 3 章：范围分层裁决、新增缺陷台账（`NEW-B01..15`）与待确认决策（`D-13..18`）

### 3.1 Phase B 全部 GAP 分层裁决表（Core / Rescoped / Stretch / Dropped）

| 分层 | 涵盖 GAP | 说明与纳入依据 |
| :--- | :--- | :--- |
| **Core（必达主干）** | `P1-05`、`P1-06`、`P1-07`、`P1-08`、`P1-09`、`P1-10`、`P1-11`、`P1-12`、`P1-14`、`P1-19`、`P1-20`、`P1-21`、`P1-23`（色彩矩阵 + 离线 `ΔE2000` + HD 实跑）、`P1-24`（单死区 + 圆角内缩）、`P1-25`（统一图元真值表）、`P1-26`（`pad_idx` + 双马达）、`P2-04`、`P2-12`（`SetRate` 锚点 + `MovieMode` 实测）、`P2-13`（`last-wins` + `nativeSurfaceResized`） | 全部具备明确源码根因、确定性收益与零真机可验证 DoD，构成 `M2.11` 退出硬门禁 |
| **Rescoped（范围重定义）** | `P1-13`（→ `dw8_frame_step_gov` 定步切换器，默认关，`D-17`）、`P1-22`（→ 真正响应 `DW8_AUDIO_QUANTUM` + 动态设备表 + 离线 BS.1770 `4×` 真峰值审计，`D-16`） | 原方案设计与实测源码或引擎架构不符，按真实机制重定义 |
| **Stretch（可选增强，不阻断 Phase C）** | 前瞻 `1.5 ms` `4×` TP 限幅器；场景 morphing 触控 HUD 与 6 扇区护卫轮盘；`aw-haptic-hv` 7 类 `Composition` 波形；FMV 16:10 letterbox（客体四边形逆向）；`0x00AAFA60` 确认/取消互换逆向；`16:9` 手动 letterbox 开关；BOLT `-fbasic-block-address-map` 真实分支 profile | 工时较大且非当前阻断项，按精力余量或 Phase E 需求选做 |
| **Dropped / Deferred（正式砍掉/延期）** | NEON Freeverb 混响兜底（**Dropped**：10 日志 0 次混响创建，干声直通）；XAPO 静态缓存（**Rejected**：破坏客体堆）；FMV GPU `VK_KHR_sampler_ycbcr_conversion`（**Deferred → Phase E**） | 拒绝无收益或有害改动 |

### 3.2 源码复核新增缺陷台账（`NEW-B01`..`NEW-B15`）

| 编号 | 严重度 | 缺陷摘要与精确锚点 | 归属工作包 |
| :---: | :---: | :--- | :---: |
| **`NEW-B01`** | **P1** | `requestY700120HzDisplayMode`（`MainActivity.kt:599-615`）取最大刷新率，错选 **`165 Hz`（`modeId=2`）** 而非 `120 Hz`（`modeId=1`） | `WP-B6` |
| **`NEW-B02`** | **P1** | `dw8_telemetry.c:178,426` 每 `250 ms` 强制写回 `prefer_power_efficiency=1`，覆写 JNI 电源档位设置 | `WP-B6` |
| **`NEW-B03`** | **P1** | `vk_adreno_core.cpp:2719-2729` 将 `pe=1` 误映射到 `level=2`/`want_fdm=1`，导致温控 `NORMAL` 下恒常请求 FDM | `WP-B6` |
| **`NEW-B04`** | **P0/P1** | 离线 CLI 全零 `opts{}` 与运行期 JIT `opts` 失配，且查表仅按 `bytecode_hash64` 忽略选项，导致 597 发布 PS 缺失保护 | `WP-B2a` |
| **`NEW-B05`** | **P1** | `cube_LockRect`（`:1947`）、`vol_LockBox`（`:2161`）、`voltex_LockBox`（`:2241`）忽略 `pRect`/`pBox` 返回首地址 | `WP-B5` |
| **`NEW-B06`** | **P1** | `dw8_vk_clear`（`:2191`）忽略 viewport 与 scissor，直接破坏 2P 分屏局部清屏 | `WP-B5` |
| **`NEW-B07`** | **P1** | 模板 `compareMask`/`writeMask` 硬编码 `0xFF`，混合因子 `12/13` 漏映射 | `WP-B5` |
| **`NEW-B08`** | **P1** | `dw8_archive_unmount`（`archive_vfs.c:1505`）在 JNI 层从未调用，退出/重启残留挂载 | `WP-B7` |
| **`NEW-B09`** | **P1** | `dw8_com_alloc` 满后回退 `dw8_heap_alloc` 会击穿 `dinput8`/`xaudio2` 区间校验导致引用计数损坏 | `WP-B7` |
| **`NEW-B10`** | **P2** | `dw8_dt_advance_monotonic_ns` 跨线程共享单一 `g_dt_prev_raw_ns`，主线程卡顿几乎永不触发钳制 | `WP-B6` |
| **`NEW-B11`** | **P1** | `MainActivity.kt:1279-1292` `surfaceChanged` 同 `Surface` 改尺寸不通知 native，租约尺寸陈旧 | `WP-B9` |
| **`NEW-B12`** | **P1** | `gen_bolt_fdata_from_pgo.py` 合成调用边假 profile 令 BOLT 盲排（无条件跳转 `+65.2%`、指令 `+1.9%`） | `WP-B1` |
| **`NEW-B13`** | **P1** | 仿真矩阵长期缺/禁用 `H*.bin`，HD FMV 与 BT.709 解码路径从未在仿真中跑过 | `WP-B0` / `WP-B8` |
| **`NEW-B14`** | **P2** | `check_arm64_isa.sh` MOPS 正则漏检 `set[pme]` 形式 | `WP-B1` |
| **`NEW-B15`** | **P1** | `d3d9_calc_pitch` `G16R16F=2`（应 `4`）与 `vk_adreno_ops.cpp:3003-3013` `R16F`/`RG32F` 错误 bpp | `WP-B5` |

### 3.3 待用户确认决策草案（`D-13`..`D-18`）

| 决策编号 | 议题 | 建议方案（均**「待用户确认」**） | 关键量化依据 |
| :---: | :--- | :--- | :--- |
| **`D-13`** | **电池模式默认分辨率档位** | 电池放电 **Balanced 默认采用 DRS `2`（场景 `2280×1428` + UI 锁定 `3040×1904`）**；**AC-Bypass 旁路供电保持原生 `3040×1904`** | 代入 `y700_calibrated_perf_model_v2.json`（`gpu_weights=[1.5, 1.55137, 0.67301, 1.08302]`, `watts_weights=[1.75, 0.25, 0.57301, 0.31361]`）：<br/>• `DRS 2`（`3.256 MPix` vs 原生 `5.788 MPix`，`Δmpix=-2.532`）：`Δgpu ≈ -3.93 ms` → `Δwatts ≈ -0.633 - 1.232 = -1.87 W` → 预测 **`8.60 - 1.87 ≈ 6.74 W < 7.0 W`**（且紧贴 `2128×1332` / `2.834 MPix` 标定甜点，置信度高）；<br/>• 对比 `DRS 1`（`4.181 MPix`）：预测 **`≈ 7.42 W > 7.0 W`** 仍超标 |
| **`D-14`** | **`16:10 Vert+` 实现路线** | 探针确认后，首选在 **`L_00515A60` 相机透视构造器经 `DIRECT_CALL_WRAPPERS` 挂接**（单调用点，需重 lift）；**不修改着色器与 64 B push constant**；着色器 `80 B` 方案仅作为重 lift/探针失败时的 Re-plan 备选 | 一次修改天然同步 `V·P`、`InvViewProj`、视锥裁剪与级联阴影，避免使全部 `.dw8spv` 失效 |
| **`D-15`** | **FMV 色彩矩阵默认值** | 新增 `DW8_FMV_COLORSPACE=auto\|601\|709`，默认 **`auto`（优先取流内 `frame->colorspace` 元数据，未标注时回退 BT.601）**，待取得 Windows PC 原版 `H00000` 参考截帧后定案 | PC 原版 WMV DMO 多使用 BT.601，按 `h>=720` 盲切 BT.709 有偏色风险 |
| **`D-16`** | **音频回调量子默认值** | 实现 `FAudio_platform_sdl2.c` 真正响应 `DW8_AUDIO_QUANTUM`（如 `192`），但**默认保持 `480`** 直至 `Gate-HW0` 真机做 underrun/CPU 唤醒 A/B | `192` 量子将回调频率拉高 `2.5×`，无真机证据前盲切易增欠载与功耗 |
| **`D-17`** | **帧步治理器默认值** | 实现 `dw8_frame_step_gov`（`DW8_FRAME_STEP_GOV`）但**默认设为 `0`（关闭）**，待 Phase D 真机验证与音频/QTE 同步性后再决定是否默认开 | 涉及 `0x00AB9A90` 多处写入点，需防干扰原生过场模式 |
| **`D-18`** | **`P1-14` 重分块目标** | 将总方案 “`<= 75` 个 TU（按函数数）” 修订为 **按字节/IR 预算装箱（`<= 3 MB/TU`，约 `70–150` 个均衡 TU）** | 消除 `21.1 MB` 巨无霸 TU 导致的并行编译木桶效应 |

---

## 第 4 章：工作包 WP-B0 — 基础设施、统一门禁与 HD 仿真对齐（`M2.0`）

### 4.1 现状证据
- `tools/sim/run_phase_a_all_gates.py`（734 行）内含通用执行与汇总辅助函数：`_run_step`（`:106`）、`_compile_and_run_c_test`（`:293`）、`_check_apk_cert`、`_check_matrix_summary`，产出 Schema `"dw8-phase-a-gate-verdict/v1"` 的 JSON（`:710-722`），CLI 支持 `--sim-only`、`--out`、`--game-dir`、`--s3-metrics-json`。
- `y700-sim-kit` 的 `include/y700_sim.h:23` 定义了 `Y700_SIM_REFRESH_HZ 120u`，但在源码中 **0 次引用**；宿主机 `dzn`/Lavapipe 不提供 `VK_GOOGLE_display_timing`，导致 `has_display_timing` 恒为 `0`，帧节奏代码在仿真中从未被实际执行。
- 现有仿真参考日志全部播放 SD `M*.bin`（`800×452`），因缺文件或 `DW8_PREFER_SD_MOVIES=1` 回落（`kernel32_shim.c:509-531`），导致 `47` 个 `H*.bin` HD FMV 路径从未真正验收。
- 仓内尚无全量 lift + 编译的基准耗时日志（`build_android_arm64.sh` 仅向 stdout 打印 `COMPILE_MS`/`TOTAL_MS`，`:138-142`）。

### 4.2 工程设计
1. **分支与基线标签**：从 `d5328b9`（分支 `y700-phase-a`）切出分支 **`y700-phase-b`**，打标签 **`y700-phase-b-base`**。
2. **抽离共享门禁库 `tools/sim/gate_common.py`**：原样迁出 `run_phase_a_all_gates.py` 中的 `_run_step`、`_compile_and_run_c_test`、`_check_apk_cert`、`_check_matrix_summary` 及 verdict 读写工具，保持行为 **100% 等价**（`run_phase_a_all_gates.py` 复跑必须仍为 **`32/32 PASS`**）。
3. **新增 `tools/sim/run_phase_b_all_gates.py`**：
   - 复用 `gate_common.py`；前置校验 `phase_a_gate_verdict.json` 的 `overall_pass == true`；
   - Schema **`"dw8-phase-b-gate-verdict/v1"`**，输出 **`build/host_pc/y700_matrix_out/phase_b_gate_verdict.json`**；
   - 沿用 Phase A 全部字段（`timestamp_utc`、`mode`、`overall_pass`、`milestones`、`blocking_reasons`、`nav_warnings`、`power_warnings`、`checks`），每条 check 增加 **`scope_tier`**（`core|rescoped|stretch`）；
   - 保持 `--sim-only` 语义兼容，并接入 `tests/acceptance/run_acceptance.sh --phase-b` 与 `tools/sim/run_y700_calibrated_sim.sh --mode gates`（串联 A + B）。
4. **性能与构建耗时基线固化**：
   - 将 Phase A `M1.8` `S3` 指标拷贝固化为 **`tests/fixtures/phase_b_perf_baseline.json`**（`prod+enc=57.750 ms`、`gpu=12.96 ms`、`watts=8.60 W`、`peak=2340`、`p99=14.96 ms`、`RSS=1265.6 MB`）；
   - 实测一次全量 `build_lifted.sh` + `build_android_arm64.sh` 墙钟耗时并归档为 `tests/fixtures/phase_b_build_time_baseline.json`（可选附 `-ftime-trace` 热点摘要）。
5. **HD FMV 仿真激活**：矩阵脚本切至 `DW8_Canonical` + **`DW8_PREFER_SD_MOVIES=0`**，新增 HD FMV 专项验证场景，断言日志明确打开 `H*.bin`（而非回落 `M*.bin`）。
6. **仿真套件补丁 `tools/sim/patches/y700_sim_kit_phase_b.patch`**：在 `y700_preload` 中拦截并伪造 `120 Hz` `vkGetRefreshCycleDurationGOOGLE` 与 `vkGetPastPresentationTimingGOOGLE`，使 Phase B 的帧节奏逻辑首次可在仿真中闭环验证。

### 4.3 文件改动边界
- **新建**：`tools/sim/gate_common.py`、`tools/sim/run_phase_b_all_gates.py`、`tests/fixtures/phase_b_perf_baseline.json`、`tests/fixtures/phase_b_build_time_baseline.json`、`tools/sim/patches/y700_sim_kit_phase_b.patch`。
- **修改**：`tools/sim/run_phase_a_all_gates.py`、`tests/acceptance/run_acceptance.sh`、`tools/sim/run_y700_calibrated_sim.sh`、`tools/sim/run_y700_parallel_matrix.py`。

### 4.4 零真机验证门禁
- `run_phase_a_all_gates.py` 回归仍为 **`32/32 PASS`**；
- `run_acceptance.sh --phase-b` 可正确读取 `phase_a_gate_verdict.json` 并输出合法 schema 的 `phase_b_gate_verdict.json`；
- HD FMV 场景日志确认打开 **`H*.bin`**（零意外 `H→M` 回退）；
- `y700_sim_kit_phase_b.patch` 可干净 `git apply --check` 并通过 `test_y700_contracts` 回归。

### 4.5 风险与工时
- **风险**：重构 `run_phase_a_all_gates.py` 时误改判定语义（以 32/32 复跑兜底）；`y700_preload` 拦截 `GOOGLE_display_timing` 若未处理多 swapchain 句柄可能触发 NULL 解引用。
- **预估工时**：**`2.5–3.5` 人日**（含构建耗时基线实测）。

---

## 第 5 章：工作包 WP-B1 — 编译提速、字节预算装箱与 BOLT 诚实化（`M2.1`, `GAP-P1-14`, `NEW-B12`, `NEW-B14`）

### 5.1 现状证据
- `generated/chunks/` 实测 **`10,768` 个 `dw8_chunk_*.c`**（合计 `207.6 MB`，`25,901` 函数）：`20` 个满 500 函数（约 `137 MB`，最大 **`dw8_chunk_000.c` = `21.1 MB`**，其次 `12.2 / 8.6 / 8.5 MB`）、`1,245` 个 2–499 函数、`9,503` 个单函数（仅 `32 MB`）。`dw8_lifted_decls.h`（`829,350 B`）被重复预处理 ~10.8k 次（约 `8.9 GB` 输入）。
- `tools/lift/dw8_opt_pass/cg_cluster.py:46-61` 每个未分配种子起新批次且 BFS 止于连通分量边界，导致无直调边的函数全成单文件。
- 构建枚举均为 glob 而非清单：[build_android_arm64.sh:54,75](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_android_arm64.sh#L54)、`tools/lift/build_lifted.sh:66`；CMake 仅链接 `.a`（`CMakeLists.txt:181-186`）。ThinLTO 已默认开启（`build_android_arm64.sh:35-38`）。`:4` 注释仍错写 `"74 chunks + 1 = 75"`。
- **BOLT 2.3% 真相**（`build/symbols/6f1cf51.../bolt.log`）：`gen_bolt_fdata_from_pgo.py` 仅生成调用边（`2,614` 条边 / `802` 函数，匹配 `785`，**0 条条件分支记录**）；BOLT 盲排基本块导致 **无条件跳转 `+65.2%`、执行指令数 `+1.9%`**。
- **`difftest.py`**：自建单 TU 重 lift（`:511-560`），**无法检出分块回归**；旧日志 `build/difftest_run.log` 仍为 `1 PASS / 7 FAIL`（`eax` 高 16 位 / Unicorn x87 状态字噪声）。
- **`check_arm64_isa.sh`**：MOPS 正则漏检纯 `set[pme]` 形式（仅匹配 `cpy*` / `setg*`）。

### 5.2 工程设计
1. **按字节/IR 预算装箱（`D-18`）**：改造 [cg_cluster.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/lift/dw8_opt_pass/cg_cluster.py)，先按连通分量聚簇，再执行：
   - **合并**：按 VA 顺序将小分量与 `9,503` 个单函数装箱至 **`<= 3 MB/TU`**；
   - **拆分**：将 `dw8_chunk_000.c`（`21.1 MB`）等超大簇在函数边界切分为 `<= 3 MB` 子 TU，消除并行编译木桶效应；
   - 预期产出 **`~70–150` 个均衡 TU**（每块 `1.5–3.0 MB`）。同步修正 `build_android_arm64.sh:4` 过时注释。
   - **PGO / BOLT 兼容性**：重编译函数均为 `extern void L_XXXXXXXX(CPU *c);`（无 TU 前缀），故现有 `profdata` 跨重分块天然有效；`fdata` 每次从 `prebolt` `.so` 重新生成，亦不受影响。
2. **分块等价性校验工具**：新建 `tools/lift/verify_chunk_equivalence.py`，对重构前后 `generated/chunks/` 做：
   - 全部 **`25,901`** 个函数体逐一归一化 `_ic_[cjsw]\d+`（`inline_cache.py:22-26` 按 chunk 编号的静态槽）后比对 SHA-256；
   - 对产出 `.a` 执行 `llvm-nm` 全局函数符号集全等比对。
3. **BOLT 模式解耦与诚实化（`NEW-B12`）**：在 `build_apk.sh` 新增 **`DW8_BOLT_MODE=functions|full|off`**，**默认 `functions`**（仅保留 `--reorder-functions`，移除盲排的 `--reorder-blocks`/`--split-all-cold`），直到 Stretch 阶段完成 `-fbasic-block-address-map` 真实分支转换或 Phase D 真机 LBR/BRBE 采集后再评估 `full`。
4. **修复 `check_arm64_isa.sh` MOPS 正则（`NEW-B14`）**：扩展为 **`(cpyf?[pme]|setg?[pme])`**。

### 5.3 文件改动边界
- **修改**：`tools/lift/dw8_opt_pass/cg_cluster.py`、`tools/lift/build_lifted.sh`、`tools/android/build_android_arm64.sh`（仅注释）、`tools/android/build_apk.sh`（`DW8_BOLT_MODE`）、`tools/android/check_arm64_isa.sh`。
- **新建**：`tools/lift/verify_chunk_equivalence.py`。
- **重新生成**：`generated/chunks/dw8_chunk_*.c`（通过 `dw8_lift.py` 全量重生成，同时须为 `WP-B4` 确认可复现性）。

### 5.4 零真机验证门禁
- `verify_chunk_equivalence.py`：**`25,901 / 25,901`** 函数体归一化哈希 100% 一致，`.a` `nm` 符号集全等；
- `generated/chunks/` 单文件最大值 **`<= 3.5 MB`**；
- 相对 `M2.0` `phase_b_build_time_baseline.json`：全量编译墙钟耗时提速 **`>= 2.0×`**（目标 **`>= 3.0×`**）；
- `DW8_BOLT_MODE=functions` 下 `bolt.log` 执行指令数 **`<= prebolt`**，且 Phase A 的三阶段 `build-id` 一致与 `llvm-symbolizer` 热/冷冒烟门禁维持 PASS；
- 修复正则后的 `check_arm64_isa.sh`：`SVE=0 MOPS=0 CSSC=0`；
- 矩阵 `S0`/`S3` 与 `smoke_test` 全部 PASS。

### 5.5 风险与工时
- **风险**：单 TU 过高导致 Clang `-O3` 内存飙升（以 `<= 3 MB` 硬上限控制）；ThinLTO 链接时间可能占比更高，因此硬门禁设 `>= 2.0×` 而非盲承诺 `3×`；重 lift 需要本地 PE 与 Python venv 完整可用。
- **预估工时**：**`2.5–3.5` 人日**（装箱 1 d、等价校验 0.5 d、耗时基准/实测与 BOLT 模式 1–2 d）。*（Stretch：`-fbasic-block-address-map` 真实分支 profile 转换另计 `2–3` 人日。）*

---

## 第 6 章：工作包 WP-B2a & WP-B2b — 着色器选项统一、FP16 污点完备性与全量提取（`M2.2`–`M2.3`, `GAP-P1-06`, `GAP-P1-08`, `NEW-B04`）

> **强依赖顺序**：必须先完成 **`WP-B2a`**（统一选项与哈希校验）→ **`WP-B2b`**（全量提取与扩量语料回归 FP16 污点）→ **`WP-B3`**（PSO 指纹与配方重建）。

### 6.1 `WP-B2a`：着色器选项统一、复合键校验与 FP16 污点修复（`M2.2`）

#### 6.1.1 现状证据
- 离线 CLI（[dw8_shader_lift_cli.cpp:485-487](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/dw8_shader_lift_cli.cpp#L485-L487)）构造全零 `opts{}`（仅 `ps_allowed_loc_mask=0xFFFF`）；而 [sm3_spv_emit.cpp:3199-3203](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.cpp#L3199-L3203) 仅在 `opts==NULL` 时启用安全默认，导致离线产出 **`strict_fp16_taint=0, water_refl_fp32=0, ps_fp32_rt_mask=0`**。
- 运行期 JIT（[vk_adreno_ops.cpp:3862-3867](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L3862-L3867)）传入 `loc=0xFFFFFFFF, ps_fp32_rt_mask=0xF, strict_fp16_taint=1, water_refl_fp32=1`。
- 查表仅按 **`bytecode_hash64`**（`vk_adreno_ops.cpp:3855-3856`，映射类型 `unordered_map<uint64_t,…>` `vk_adreno_internal.h:787`），加载器（`vk_adreno_core.cpp:3168-3183`）从不校验 `options_hash32`；JIT 新建条目亦未写 `options_hash32`（`ops.cpp:3880-3897`）；CLI 中 `options_hash32` 实为标志位 `0`/`0x100`（`cli:535`）而非哈希。
- 实测 `build/android_arm64/prewarm/shaders_v1.dw8spv`：`951` 条、`options_hash32==0` 占 **`951/951`**、`68` 个 cube PS 全部带 `RelaxedPrecision`。
- `sm3_ir.cpp` 缺陷：`is_high_prec_math_op`（`:123-149`）仅在 step 4（`:869-880`）保护自身输出，从未播种 `TAINT_*` 反向传播至输入生产者（`:803-830`）；`ENDLOOP`（`:635-645`）无回边传播；相对寻址（`:647`）被跳过；未建模 `CALL`/`LABEL`；`water_refl_fp32`（`:712`, `emit.cpp:1761,1831`）仅覆 `SAMP_CUBE` 未覆 2D 水面法线/折射采样器。（注：当前 596 PS 中 `0` 个含 `CALL/LOOP/REP/LABEL`/相对寻址，修完选项统一即可立即生效于现有语料。）
- `build_apk.sh:739` 仅在 `.dw8spv` 缺失时重新生成，且 `:754-761` 门禁不校验 `options_hash32`。

#### 6.1.2 工程设计
1. **单一选项真值与真哈希**：在 `sm3_spv_emit.h/.cpp` 导出 **`dw8_vk_default_prewarm_opts()`** 供离线 CLI 与运行期 JIT 共用；定义 **`options_hash32 = fnv1a32(canonicalized_opts_bytes || emitter_schema_ver)`**（强制规避 `0` 值，若结果 `0` 则异或常数）。
2. **`.dw8spv` 格式升级（`DW8_SPV_CACHE_VERSION = 3`）**：头文件（原 16 B `{magic, ver, drv, cnt}`）扩充 `schema_version` 与 `emitter_src_hash32`（并预留 6 维指纹字段对接 `WP-B3`）。
3. **运行期双键查表与严格拒绝**：`prewarm_spv` 改为以 `(bytecode_hash64, options_hash32)` 复合键索引；失配时在 `DW8_SPV_STRICT_OPTIONS=1`（默认开）下丢弃旧条目、记告警计数并回退安全 JIT；JIT 创建条目必须写入真实 `options_hash32`。
4. **合并与构建门禁联动**：`tools/sim/merge_prewarm_caches.py:261-270` 改为按 `(bytecode_hash64, options_hash32)` 去重；`build_apk.sh` 改为按 `tools/shader_lift/*.{h,cpp}` 源码 SHA 判定是否失效重编，并硬断言 `.dw8spv` 中 **`options_hash32 == 0` 计数为 `0`**。
5. **FP16 污点完备化（`GAP-P1-08`）**：① `is_high_prec_math_op` 反向播种 `TAINT_PRECISE`；② `LOOP`/`REP` 循环体双遍迭代或回边合并至头；③ 相对寻址与 `CALL`/`LABEL` 保守降级 FP32；④ 新增 `water_2d_samp_mask`（同 PS 与 cube 共用或 UV 经扰动的 2D 采样器保守 FP32）。

#### 6.1.3 零真机验证门禁
- CLI 内置自测覆盖 `TAINT_PRECISE`、循环回边、相对寻址、`CALL`/`LABEL`、2D 水面反射 5 类模式；
- 全语料 `--spirv-val` `100%` 通过、**`OpTypeFloat 16 == 0`**、**`options_hash32 == 0` 为 `0`**；
- **`68` 个 cube PS** 的 cube 采样路径 `RelaxedPrecision` 计数为 **`0`**；
- **篡改测试**：人为翻转某条 `.dw8spv` 条目的 `options_hash32`，运行 Lavapipe VVL 确认被拒绝并触发 JIT，**`VUID == 0`**；
- （附加）`--sim-quantize-fp16`（`OpQuantizeToF16`）模拟量化对比 FP32 基准，赤壁/夷陵无明显量化色带。

### 6.2 `WP-B2b`：全量 `LINKDATA` 与 `RES/DLC` / `DPK` 流式着色器提取（`M2.3`）

#### 6.2.1 现状证据
- [extract_dw8_shaders.py:254](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/extract_dw8_shaders.py#L254) 默认 `--max-entry-mb 16`（`:146,189,192`），跳过 **`102`** 个 `LINKDATA` 大条目（`BIN0=85, BIN1=7, BIN2=4, BIN3=6`，合计 `3.81 GiB`，最大 `420 MiB`）—— `BIN0` 贡献了现 `806/950` 着色器，收益高度集中。
- `:229` 对 RES/`.dpk` 设 `64 MiB` 上限且无 `DW8DPK01` 解析器；本地 `DW8/` 的 `12,137` 个 DLC 条目为松散 `RES/D*.bin`/`3*.bin`（仅 5 个 `>64 MiB`），未做 Koei 分块 zlib 解压。
- Python 版 DPK 解析器已现成存在于 `tools/pack_dlc.py:21-27,182-245`（`<8sIIQQ` 32 B 头 + `<48sQQ` 64 B TOC，`verify_dpk_file` 可直接复用）。

#### 6.2.2 工程设计
1. **流式分块解压器**：改造 `extract_dw8_shaders.py`，对 `>16 MiB` `LINKDATA` 按 Koei chunk table 逐块 `zlib` 解压并保留 **`64 KiB` 重叠滑动窗口**扫描着色器魔数（防跨块边界漏扫），峰值内存有界。
2. **RES/DLC Koei 解压与 DPK 遍历器**：对松散 `RES/D*.bin`/`3*.bin` 与 `DW8DPK01` TOC 条目统一接入 `decompress_koei_chunked()`；直接复用 `tools/pack_dlc.py` 的 TOC 读取逻辑（无需移植 C `archive_vfs.c`）。
3. **溯源统计清单**：`manifest.json` 增按来源（`BIN0..3`、`RES`、`DPK`）的 `total_entries` / `scanned` / `skipped` / `shaders_found` / `false_positives_rejected` 计数器。

#### 6.2.3 文件改动边界（WP-B2a + B2b）
- **修改**：`tools/shader_lift/sm3_spv_emit.h`、`sm3_spv_emit.cpp`、`sm3_ir.cpp`、`dw8_shader_lift_cli.cpp`、`extract_dw8_shaders.py`、`runtime/vk_adreno/vk_adreno_internal.h`、`vk_adreno_core.cpp`、`vk_adreno_ops.cpp`、`tools/sim/merge_prewarm_caches.py`、`tools/android/build_apk.sh`。
- **新建**：`tools/shader_lift/test_extractor.py`（合成 `>16 MiB` Koei 分块与 `pack_dlc --selftest` DPK 单测）。

#### 6.2.4 零真机验证门禁（WP-B2b）
- `LINKDATA0..3` `skipped == 0`（原 `102` 个大条目 100% 扫完）；
- `12,137` 个 DLC 条目（松散或 DPK）`100%` 扫描上报；
- 提取着色器总数 `>= 950` 且来源分布完整可见；
- 全量重编译 `.dw8spv` **`--spirv-val` `100%` 通过**、`OpTypeFloat 16 == 0`；
- 提取器峰值 RSS **`<= 2.0 GiB`**；合成大块与 DPK 单测全绿。

#### 6.2.5 风险与工时（WP-B2a + B2b）
- **风险**：大二进制中存在着色器魔数误匹配（依靠 SM3 严格校验 + `spirv-val` 过滤）；全量扩增着色器可能略微增大 APK 体积（以 gzip/压缩后体积入账追踪）；误伤未覆盖的 `water_2d` 启发式规则导致少量非水面 PS 升 FP32（偏安全方向）。
- **预估工时**：`WP-B2a`（选项统一 + 污点修复）**`4.5–5.5` 人日**；`WP-B2b`（流式提取 + DPK + 单测）**`2.5–3.5` 人日**，合计 **`7–9` 人日**。

---

## 第 7 章：工作包 WP-B3 — PSO 六维指纹、并行预编译与增量学习（`M2.4`, `GAP-P1-07`）

### 7.1 现状证据
- `PsoKey` 为 `64 B`（`vk_adreno_internal.h:465-491`，魔数 `D8V2` `:156`）；现有 `pso_manifest_0x8034A01F.dw8vk` 仅含 `214` 键（`VS 71/354`, `PS 111/597`, `rt_count {1:170, 2:44}`, 无 3/4-RT、无 depth-only shadow）。
- `pipeline_cache_*.cache` 加载（`vk_adreno_core.cpp:3191-3209`）**无 `pipelineCacheUUID[16]` / `vendorID` / `deviceID` 校验**（Phase A 已将该文件写盘迁至 `dw8_atomic_write_file(..., DW8_ATOMIC_REGENERABLE_CACHE)`，`:3268-3299`）。
- `prewarm_builtin_psos`（`vk_adreno_ops.cpp:2124-2167`）在 **`b.mtx` 锁内串行编译**；全目录零 `vkMergePipelineCaches`、零 `std::thread`。
- 矩阵脚本（`run_y700_parallel_matrix.py:494-504,552-553,1348-1360`）已支持 Wave 1 → merge → Wave 2 隔离预热流程，但不会自动回写主仓库 `build/android_arm64/prewarm/`。

### 7.2 工程设计
1. **六维指纹头与侧车**：为 `.dw8spv`、`.dw8vk` 与 `.cache.meta` 侧车统一写入 `{magic, schema_version, vendorID, deviceID, driverVersion, pipelineCacheUUID[16], options_hash32}`。当 `pipelineCacheUUID` 或驱动指纹失配（如 ZUI OTA）时：**丢弃二进制 `.cache` 但保留驱动无关的 `.dw8vk` 配方清单**，自动触发并行重建并用 `atomic_file` 落盘。
2. **并行预编译模块 `runtime/vk_adreno/vk_pso_prewarm.cpp`**：
   - 将 `build_pipeline_from_attrs` 拆分为 **无锁纯编译阶段** + **`b.mtx` 短锁发布阶段**；
   - 主线程先行创建全部 `VkShaderModule`，随后按 **`DW8_PSO_PARALLEL_THREADS`**（默认 `min(8, cores)`，可设 `1` 熔断回串行）启动 worker，**每线程持有独立私有 `VkPipelineCache`** 执行 `vkCreateGraphicsPipelines`，全部完成后 `vkMergePipelineCaches` 合入主缓存；
   - 全程包裹 `dw8_watchdog_set_exempt(DW8_WD_EXEMPT_PSO_PREWARM, 1)`（现有 `60 s` 硬上限）。
3. **增量 `user_learned.dw8vk`（防强杀追加日志）**：
   - Miss 发生时由后台线程追加记录 `{PsoKey, attr_count, attrs[], options_hash32, crc32c}`；
   - **半截尾容错**：重放遇首个坏 CRC32C 即停止；达体积上限（如 `8 MiB`）或启动时压缩合并至主内存集合并经 `atomic_file` 原子重写；
   - 更新 `tools/sim/merge_prewarm_caches.py` 兼容新版本头与 `user_learned.dw8vk`。
4. **离线 `VS ↔ PS` 配方生成器**：新建 `tools/shader_lift/gen_pso_recipes.py`，从 `WP-B2b` 扩量后的全语料匹配 `VS.vs_out_loc_mask` 与 `PS.ps_in_loc_mask`，与 Wave 1 实测观察到的 `vdecl`/渲染状态元组做笛卡尔精简交叉，生成初始全覆盖配方包。*(权威全量 prewarm 重建统一在 **`M2.11`** 完成，避免 `WP-B5` 升级 `PsoKey v3` 造成双重重采。)*

### 7.3 文件改动边界
- **新建**：`runtime/vk_adreno/vk_pso_prewarm.h`、`runtime/vk_adreno/vk_pso_prewarm.cpp`、`tools/shader_lift/gen_pso_recipes.py`。
- **修改**：`runtime/vk_adreno/vk_adreno_internal.h`、`vk_adreno_core.cpp`、`vk_adreno_ops.cpp`、`tools/sim/merge_prewarm_caches.py`、`cmake/m3_sources.cmake`（注册新 `.cpp`）。

### 7.4 零真机验证门禁
- **UUID 篡改单测**：翻转 `.cache.meta` 中 1 字节 UUID → 自动弃用旧 `.cache`、保留 `.dw8vk` 重建、零崩溃；
- **`kill -9` 尾截断单测**：追加 `user_learned.dw8vk` 中途注入截断/损坏字节 → 重放准确在首个坏 CRC32C 处停止且已提交条目 100% 保留；
- **Lavapipe VVL 线程安全层**：多线程并行预编译 **`VUID == 0`**；
- **宿主机吞吐门禁**：6 线程并行预编译耗时较单线程 **`>= 3.0×`** 加速（注：Lavapipe 绝对毫秒数不代表 Adreno `3.0 s` 目标，真机耗时留待 `Gate-HW0`）；
- **矩阵门禁**：Wave 2 全分片 `pso_misses == 0`；VS/PS 覆盖率显著高于且不低于 Phase A（`VS 71/354, PS 111/597`）。

### 7.5 风险与工时
- **风险**：重构 `build_pipeline_from_attrs` 解耦 `b.mtx` 时遗漏共享描述符布局读写竞态（依靠 TSan + VVL 线程安全层拦截）；Lavapipe 与 Adreno 驱动并发行为差异需在 `Gate-HW0` 复测（保留 `DW8_PSO_PARALLEL_THREADS=1` 熔断开关）。
- **预估工时**：**`8–10` 人日**（六维指纹 1.5 d、并行预编译 3 d、`user_learned` + merge 2 d、配方生成器 2–3 d）。

---

## 第 8 章：工作包 WP-B4 — `16:10 Vert+` 源头相机挂接（`M2.5`, `GAP-P1-05`, `D-14`）

### 8.1 现状证据
- [ktgl_hook.cpp:357](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/ktgl_hook/ktgl_hook.cpp#L357) `hor_plus_enabled` 默认 `0`；`:120-126` `get_hor_plus_ratio() = (16/9)/(out_w/out_h) ≈ 1.1134`；`:595,625` 乘 `m[0] *= ratio`（**实为 `Hor-` 裁窄左右视野**）。
- `is_d3d9_persp_16x9`（`:131-180`）仅接受裸投影矩阵且要求 `m5/m0 ∈ [1.70, 1.85]`；且 `:612-614,651-654` 跳过 `UNKNOWN` pass。PS 路径（`:665-673`）零 `InvViewProj` 修补。SM3 常量上传走 `vk_adreno_ops.cpp:3942-3946`。
- `misc_win32_shim.c:120` 向游戏报告后备缓冲为 **`1920×1200`（`16:10`）**；若游戏据此算出 `aspect = 1.6`，现有钩子大概率完全未命中。
- `smoke_test.c:1712-1740`（原 `:1249`）仅断言 `fixed == 0`。
- `sm3_spv_emit.h:55-75` 的 `dw8_vk_push_constants_t` 已 **64 B 满载**（`static_assert == 64`），受 `vk_adreno_core.cpp:697,706` `dw8_y700_sim_check_pipeline_limits` 约束。
- **已找到 KTGL 源头相机透视构造器**：
  - **`L_00515A60`**（[dw8_chunk_010.c:71053](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_010.c#L71053)）：内联 `PerspectiveFovRH`，参数 `ESI = out_mat`、`[ebp+8]=fovY`、`[+0xC]=aspect`、`[+0x10]=zn`、`[+0x14]=zf`、`[+0x18]=scale`；**全程序仅 1 个调用点**（`L_005158A0` @ `0x005159A1`）；
  - **`L_005158A0`**（`dw8_chunk_010.c:70039`）：`CCamera::UpdateProjection`，`flag != 0` 分支调 `L_00515AF0`（宽高投影/正交构造器），约 13 个调用点；
  - 静态直调无法被 `dw8_hooks.c` 运行期拦截，但 `tools/lift/dw8_lift.py:173` 已提供 **`DIRECT_CALL_WRAPPERS`** 机制（现有范例 `0x009C1380`，`:1485-1487` 重写直调点并保留原函数）。

### 8.2 工程设计（两步法：`D-14`）
1. **第 1 步：实测探针（0.5 d）**：在调试探针中记录 `L_00515A60`（及 `L_00515AF0`）在 `S1`–`S5` 下的 `(fovY, aspect, zn, zf, scale)` 实测值，并可选在 `d3d9_ctab.c:637` `ctab_upload_matrix` 打印常量名/寄存器（`DW8_TRACE_VS_PROJ=1`），将观测结果固化为测试夹具。
2. **第 2 步：源头挂接（1.5–2 d）**：
   - 在 `dw8_lift.py:173` `DIRECT_CALL_WRAPPERS` 注册 **`0x00515A60: "dw8_ktgl_cam_persp_wrapper"`**（仅改 1 个调用点，需重 lift）；
   - **`dw8_ktgl_cam_persp_wrapper(CPU *c)`**：保持 `16:9` 水平视野不变，若 `!dw8_hook_is_disabled("KTGL_VERT_PLUS")`（且 `DW8_KTGL_VERT_PLUS != 0`）、`0.3 < fovY < 2.5 rad`、且（`|aspect - 16/9| < 0.02` 或强制模式），重写参数：
     - `fovY' = 2.0 * atan(tan(fovY * 0.5) * (16.0 / 9.0) / out_aspect)`
     - `aspect' = out_aspect`（`3040 / 1904 ≈ 1.59664`）
     - 写回栈参数后转调原 `L_00515A60(c)`；
   - 对 `L_00515AF0` 分支做等价 `h` 缩放处理；预留相机类型/过场排除守卫防止影响电影过场特写构图；
   - **收益**：`V·P`、`InvViewProj`、视锥剔除与级联阴影自然 100% 同步一致，**完全无需修改任何着色器或扩充 64 B push constant**！
   - 清理/重命名遗留误导符号 `hor_plus_enabled`、`get_hor_plus_ratio`、`dw8_ktgl_adjust_vs_proj_constants`（或封存为 legacy 标志）。
   - **备选路径**：仅当探针证实存在绕过 `L_00515A60` 的独立投影源，或重 lift 无法通过差异校验时，**触发 Re-plan** 评估裁剪空间 `gl_Position.y` + `80 B` push constant 备选方案。

### 8.3 文件改动边界
- **修改**：`tools/lift/dw8_lift.py`、`runtime/ktgl_hook/ktgl_hook.cpp`、`runtime/ktgl_hook/ktgl_hook.h`、`runtime/d3d9_bridge/d3d9_ctab.c`（可选 trace 探针）、`host_pc/smoke_test.c`（重写 `:1712-1740`）。
- **重新生成**：`generated/chunks/dw8_chunk_010.c`（严控差异门禁：除该单调用点外逐字节一致）。
- **新建**：`tests/fixtures/phase_b_cam_probe.json`（探针记录夹具）。

### 8.4 零真机验证门禁
- **重 lift 差异门禁**：`git diff generated/chunks/` 仅含 `L_00515A60`（及 `L_00515AF0`，若纳入）调用点替换为 wrapper，**零其余函数改动**；
- **解析数学单测**（`smoke_test.c` 重写）：构造模拟客体栈调用 `dw8_ktgl_cam_persp_wrapper` 与 stub `L_00515A60`，断言 `m00`（水平焦距）误差 `< 1e-5`，`m11` 精确等于解析 `Vert+` 值；
- **静态暂停 `dzn` 截图对拍**：截取 `Vert+`（`3040×1904`）中心 `3040×1710` 裁剪区，对比 `16:9` FOV 基准帧 **`SSIM >= 0.95`**（水平边缘特征重合、上下视野 `+11.35%`）；
- **`MENU_2D` UI 不畸变**：开关 `DW8_KTGL_VERT_PLUS=0/1` 下 `|ΔY| < 2.0 / 255`；
- **Lavapipe VVL**：`VUID == 0`。

### 8.5 风险与工时
- **风险**：UI/过场相机共用 `CCamera` 导致特写构图裁切（以过场排除开关与 `S1`/`S2` 截帧人工抽检兜底）；重 lift 依赖 `WP-B1` 的可复现性。
- **预估工时**：**`3–4` 人日**（探针 0.5 d、挂接与重 lift 1.5–2 d、单测与对拍 1–1.5 d）。

---

## 第 9 章：工作包 WP-B5 — D3D9 渲染状态、体积/立方体纹理、原生 BC、Gamma 与 StateBlock 正确性（`M2.6`, `GAP-P1-09/10/11`, `GAP-P2-04`, `NEW-B05/06/07/15`）

### 9.1 现状证据（`d5328b9` 校准）
- **纹理与格式（`P1-09`, `NEW-B05`, `NEW-B15`）**：
  - `cube_GetCubeMapSurface`（`d3d9_shim.c:1928-1946`）丢弃 `face`、无 parent/face/level 关联；`cube_UnlockRect`（`:1978-2017`）**现已上传 `level>0`**。
  - **新缺陷**：`cube_LockRect`（`:1947`）、`vol_LockBox`（`:2161`）、`voltex_LockBox`（`:2241`）均忽略 `pRect`/`pBox`，直接返回首地址。
  - `vol_GetContainer`（`:2085-2098`）返回 `0`；`vol_UnlockBox`（`:2174-2186`）不上传；`voltex_UnlockBox`（`:2255-2284`）与 `dw8_vk_upload_volume_box`（`vk_adreno_ops.cpp:3507-3510,3523`）均拒 `level!=0` 且 `bpp` 仅 `1`/`4`。
  - `d3d9_calc_pitch`（`:1099-1129`）：`G16R16F(112)=2 B`（应 `4 B`），缺 `R8G8B8(20)/R3G3B2(27)/29/30/40/A4L4(52)/Q16W16V16U16(110)/CxV8U8(117)`；vk 表（`ops.cpp:3003-3013`）：`R16_SFLOAT` 与 `R32G32_SFLOAT` 默认落到 `4 B`（应 `2`/`8`）。
  - `BC` 现于 CPU 软解为 BGRA（`:3022-3127`），`d3d_to_vk_format`（`:968-1003`）映至 `B8G8R8A8`；`textureCompressionBC` 从未查询或启用（`vk_adreno_core.cpp:1341-1343` 仅开 `samplerAnisotropy`）。
- **Gamma / StateBlock / Reset（`P1-10`）**：
  - `dev_SetGammaRamp`（`:2778-2793`）仅 `memcpy` 进 `g_stub_gamma_ramp`，无 Vulkan 通道；
  - `DW8_VK_SB_CAP 128`（`:337`）环绕覆写（`CreateStateBlock:3372` / `EndStateBlock:3421`），Release 不归还；`vk_sb_apply_to_backend`（`:343-396`）仅遍历 `16` 采样器（应 `21`：`DW8_SC_MAX_SAMPLERS=21 :245`）与 `4` 流（应 `16`）；`sb_Capture`（`:2475-2509`）漏纹理/流及常量/viewport/scissor/transforms/clip；
  - `dev_Reset`（`:2739-2776`）不清理 `g_vk_live`，`g_ktgl.consts` 从不复位；硬编码 `1920×1200` 回退散落于 `:889,:891,:2717,:2749-2752,:3285,:4723,:4861-4865`。
- **渲染状态（`P1-11`, `NEW-B06`, `NEW-B07`）**：
  - `dw8_vk_clear`（`vk_adreno_ops.cpp:2191,2225-2239`）注释掉 `count`/`rects`，且**忽略 viewport 与 scissor**（破坏 2P 分屏）；
  - `dyn_states`（`:1829-1832`）缺 `BLEND_CONSTANTS`（`RS193` 恒 `0`），混合因子 `12/13` 错落 `ONE`；
  - 模板（`:1778-1787`）硬编码 `compareMask`/`writeMask = 0xFF`（忽略 `RS58/59`）且 `back=front`（忽略 `RS185..189`）；`PsoKey._pad` 仅余 2 bit（bits `0..29` 已占）；
  - 采样当前颜色 RT 绑定 `dummy_white_tex`（`:841-858`）；`TILE_MEMORY` 无 `view_srgb` 时 PS 末尾编码（`:818-821`）致 gamma 空间混合误差；
  - `RS195`/`RS175` 已正确读取（`:907-914`），错误在非 `D24` 偏移缩放硬编码 `1024`（`D32F`/`D32S8` 应 `2^23`，`D16` 应 `2^16`）。
- **`GAP-P2-04`**：`dev_GetViewport`（`:3277-3289`）固定返回后备缓冲；`dev_GetScissorRect`（`:3704-3709`）空实现返回垃圾；`dw8_d3d9_alloc_guest_obj`（`:787`）`IBUFFER` 错绑 `get_buffer_vtbl()`；`ctab_SetIntArray`（`d3d9_ctab.c:920-935`）尾块越界读最多 `12 B` 且缺 16 寄存器钳制。

### 9.2 工程设计
1. **共享格式真值表 `runtime/d3d9_bridge/d3d9_fmt_table.{h,c}`**：定义 `dw8_d3dfmt_info(fmt) -> {bpp, block_w, block_h, block_bytes, vk_fmt_native, vk_fmt_fallback}`，统一替换 `d3d9_calc_pitch` 与 `vk_adreno_ops.cpp` 的两套表，补全全部缺项。
2. **宿主机子资源父表与 Lock 偏移**：遵守第 1 章 32 B COM 头铁律，新增宿主机哈希 `g_subres_parent[va] -> {container_va, face, level}`；`vol_GetContainer` 对 parent 执行 QI；`cube_LockRect`/`vol_LockBox`/`voltex_LockBox` 按 `top*pitch + left*bpp`（BC 按块对齐）计算 `pBits`；打通 Volume `level>0` 与任意格式上传。
3. **原生 BC1–5 直传（`DW8_VK_NATIVE_BC=1`）**：探测 `features.textureCompressionBC` 与 `BC1..5_UNORM_BLOCK` 格式特性后启用；原始块经 `VkBufferImageCopy` 直传（保留软解回退路径）；**`ATI2`（3Dc）视图补 `r=G, g=R` component swizzle**；`DEVICE_LOST` shadow copy 增加原始块模式。
4. **StateBlock 空闲表、Reset 与 Gamma**：
   - 将 `128` 环改为 `std::vector` + 空闲槽链表（Release 归还，`+0x1C` 索引不变）；扩展捕获/应用全部 **`21` 采样器**（含slot→D3D `256/257..260` 反向映射）、**`16` 流**、常量脏位掩码、viewport/scissor/clip/transforms；
   - `dev_Reset` 清零 `g_vk_live` 并调用新增 `dw8_ktgl_reset_consts()`；
   - 统一提取 `1920×1200` 逻辑 / `3040×1904` 物理回退尺寸单入口；
   - `dev_SetGammaRamp` 构建 `256×3` LUT，在 **`SPATIAL_CR_CAS` 超分之后** 应用（`DW8_VK_GAMMA_LUT=1`，默认恒等旁路）。
5. **渲染状态精准对齐与 `PsoKey v3`**：
   - `dw8_vk_clear` 计算 `rects ∩ viewport (∩ scissor when RS174)` 并经 **DRS `sx/sy` 缩放** 输出 `VkClearRect[]`（`EncClearPayload` 支持多矩形）；
   - `dyn_states` 加入 `VK_DYNAMIC_STATE_BLEND_CONSTANTS`、`STENCIL_COMPARE_MASK`、`STENCIL_WRITE_MASK`；补映射因子 `12/13`；
   - **升级 `PsoKey` 至 v3 schema** 容纳双面模板 `back` 操作（或探测 Adreno 支持的 `VK_EXT_extended_dynamic_state` / Vulkan 1.3 `STENCIL_OP`）；同步通知 `WP-B3` 与 `M2.11` 重建配方；
   - 颜色 RT 读写冒险改为复用 `ensure_depth_snapshot_ready` 模式的 **惰性颜色 RT 快照**（`DW8_VK_RT_SNAPSHOT=1`）；
   - 深度偏移缩放修正为 `D32F/D32S8 → 2^23`、`D16 → 2^16`。
6. **`GAP-P2-04` 四项收尾**：持久化 `D3DVIEWPORT9`/`RECT` 返回值；`IBUFFER` 改绑 `get_ibuffer_vtbl(fmt==102)`；`ctab_SetIntArray` 按 `SetFloatArray` 尾块零填充并钳制 16 寄存器。

### 9.3 文件改动边界
- **新建**：`runtime/d3d9_bridge/d3d9_fmt_table.h`、`runtime/d3d9_bridge/d3d9_fmt_table.c`、`tests/host_d3d9_state_test.cpp`。
- **修改**：`runtime/d3d9_bridge/d3d9_shim.c`、`runtime/d3d9_bridge/d3d9_ctab.c`、`runtime/vk_adreno/vk_adreno_internal.h`、`vk_adreno_core.cpp`、`vk_adreno_ops.cpp`、`runtime/ktgl_hook/ktgl_hook.cpp`（`dw8_ktgl_reset_consts`）、`host_pc/smoke_test.c`。

### 9.4 零真机验证门禁
- `d3d9_fmt_table` 全格式 × mip × face 单测 100% PASS；
- **Lavapipe 原生 BC**（暴露 `textureCompressionBC`）：原生 BC vs CPU 软解输出 **`PSNR >= 40.0 dB`**，BC 纹理显存占用下降 **`>= 50%`**，`VUID == 0`；
- **StateBlock 压测**：300 次 create/capture/apply/release 对比参考状态模型 **`0` 失配**；
- **Gamma LUT**：恒等 LUT 逐比特一致，调整曲线后直方图可测偏移；
- **状态对齐（Lavapipe VVL）**：`VkClearRect`（含 DRS 缩放 + 2P 双视口）、`BLEND_CONSTANTS`、双面模板、惰性 RT 快照、深度偏移 **`VUID == 0`**；
- **静态帧参考**：对比仓内现有 `dxvk_ref_3040x1904.ppm`（`tests/acceptance/verify_golden_psnr.py`）静态参考 **`PSNR >= 35.0 dB`**（全确定性 1:1 逐帧对拍留待 Phase C）；
- `GAP-P2-04` ASan 边界单测 100% PASS；`test_d3d9_com_header_no_glyph_collision` 持续全绿。

### 9.5 风险与工时
- **风险**：`PsoKey v3` 必然作废旧 `.dw8vk`（已在 `M2.11` 统一重采）；`ATI2` 通道 swizzle 与 `<4 px` BC mip 对齐需覆盖边界用例；惰性颜色 RT 快照在 Adreno TBDR 上增加 load/store（严格仅在实际读写冒险时触发）。
- **预估工时**：**`12.5–15` 人日**（`P1-09` 4–5 d、`P1-10` 3 d、`P1-11` 5–6 d、`P2-04` 0.5–1 d）。

---

## 第 10 章：工作包 WP-B6 — 电源治理、精准帧节奏、显示模式修复与帧步治理器（`M2.7`, `GAP-P1-12`, `GAP-P1-13`, `D-13`, `D-17`, `NEW-B01/02/03/10`）

### 10.1 现状证据（`d5328b9` 校准）
- **`GAP-P1-12` 四重缺陷**：
  1. `jni_bridge.cpp:833-834` 写入 `g_gpu_power_mode` 后全局无读取，`:868` `prefer_pe = (power_mode == 1) ? 1 : 1` 为死开关；
  2. **`NEW-B02`**：`dw8_telemetry.c:178,426` **每 `250 ms` 强制把 `prefer_power_efficiency=1` 写回调度器**，覆写任何 JNI 层修复；
  3. **`NEW-B03`**：`vk_adreno_core.cpp:2719-2729` 将 `pe=1` 映射到 `level=2`、`want_fdm=1`，导致连温控 `NORMAL` 下都恒常请求 FDM；
  4. **`NEW-B01`**：`MainActivity.kt:599-615` `requestY700120HzDisplayMode()` 使用 `maxByOrNull { it.refreshRate }`，在 TB323FU 6 档模式表（`id1=120, id2=165, id3=144, id4=90, id5=60, id6=30 Hz`）上 **错选 `165 Hz`（`modeId=2`）**！
- **呈现节奏**：`vk_adreno_ops.cpp:2554-2574` 使用 `now + rcd.refreshDuration * 2ULL` 非锚定漂移公式，忽略 `Vsync`；**`vkGetPastPresentationTimingGOOGLE` 从未加载**（仅加载 `GetRefreshCycleDurationGOOGLE`，`core.cpp:435`）；`Vsync=2` 在 `target_fps` 已生效（`30 FPS`），`Vsync=0` 未实现。
- **遥测**：Phase A 已落地 `telemetry_source` 与基础 `BatteryManager` 温度/供电推送（`MainActivity.kt:284-295,526-536`、`jni_bridge.cpp:2234`），但未推电压/电流，**`AThermal` 仍 0 引用**。
- **`GAP-P1-13`**：`0x00AB9A90` 为每帧逻辑步数整数（`1` 或 `2`）；`L_009CA3B0`（`chunk_311.c:8`）为其 setter，`L_0078C600`（`chunk_017.c:8`）为重算/初始化（读 `0xABBAB8` 写 `0xA4E050=60/ecx`、浮点 `0xA4E054/5C` 与 `0xAB9A94`），`007AD816` 会暂存并强设 `2`（过场模式）。两者均为直调，`dw8_hooks.c` 无法拦截。`misc_win32_shim.c:363-404` `dw8_dt_advance_monotonic_ns` 跨线程共享单一全局 `g_dt_prev_raw_ns`（`NEW-B10`）。

### 10.2 工程设计
1. **治理器与 FDM 解耦**：
   - `dw8_telemetry.c` 新增 `dw8_telemetry_set_user_power_mode(int mode)`：`0=Auto`（仅 `ELEVATED+` 或电池态设 `pe=1`）、`1=Eco`（`pe=1`）、`2=Turbo`（`pe=0`），取代 `:178` 常量；删除 `jni_bridge.cpp:868` 三元死开关；
   - `vk_adreno_core.cpp:2719-2729` 解耦：`level = drs ? 3 : (fdm ? 2 : (pe ? 1 : 0))`，`want_fdm = fdm || env`。
2. **电池默认 `DRS 2` 策略（`D-13`）**：接入 `PowerPolicy.kt`，电池放电 Balanced 模式默认启用 **`DRS 2`（`2280×1428` 场景 + `3040×1904` UI）**，AC-Bypass 旁路供电自动切原生 `3040×1904`。
3. **纯 C 可单测呈现节奏器 `runtime/sched/dw8_present_pacer.{h,c}`**：
   - 输入 `refresh_ns` 与 `target_fps`（`Vsync=0` 60/可选 `MAILBOX`、`Vsync=1` 60、`Vsync=2` 30），`N = round(refresh_hz / target_fps)`；
   - 锚定 `target = last_target + N * refresh_ns`（若滞后 `< now + margin` 则对齐跳跃至下一 `N` 倍边沿）；
   - 加载 `vkGetPastPresentationTimingGOOGLE` + 附带 `presentID` 校正时钟漂移；
   - **硬规则**：绑定于 `dw8_surface_lease` 持有期间运行，在 `surface_gen` 变更时重置锚点。
4. **纯 Kotlin 显示与电源策略 `DisplayModePolicy.kt` / `PowerPolicy.kt`**：
   - Eco → 选 `refreshRate ≈ 60 Hz`（`modeId=5`）+ `setFrameRate(60)`；
   - Balanced / Turbo → 选 `refreshRate ≈ 120 Hz`（`modeId=1`）+ `setFrameRate(120)`；**严禁 `maxByOrNull`**；
   - 加入 `tools/android/run_kotlin_jvm_tests.sh` `SRC_FILES` 清单。
5. **`AThermal` 与电池电压/电流**：在 `dw8_telemetry.c` 以 `dlsym("libandroid.so")` 动态加载 `AThermal_acquireManager` / `AThermal_getCurrentThermalStatus` / `AThermal_getThermalHeadroom`（兼容 `minSdk=29`），扩展 Kotlin 推送 `EXTRA_VOLTAGE` 与 `BATTERY_PROPERTY_CURRENT_NOW`（校准符号/单位留待 `Gate-HW0`）。
6. **帧步治理器 `runtime/sched/dw8_frame_step_gov.{h,c}`（`P1-13` Rescoped, `D-17` 默认 `0`）**：
   - 於 d3d9 Present 边界统计最近 30 帧 P95：当 `Vsync=1` 且 `P95 > 20 ms` 时写 `0xAB9A90=2, 0xAB9A94=2, 0xA4E050=30` 及配套浮点；`P95 < 15 ms` 持续 `2 s` 后恢复 `1`；
   - **强制保护**：检测到 `AB9A90==2 && ABBAB8!=2`（过场强设模式）时严禁覆写；
   - 将 `dw8_dt_advance_monotonic_ns` 改为 **per-thread TLS `prev_raw_ns`**（修复 `NEW-B10`），并在蒙皮上传前加独立 NaN/Inf 清洗守卫。

### 10.3 文件改动边界
- **新建**：`runtime/sched/dw8_present_pacer.h/.c`、`runtime/sched/dw8_frame_step_gov.h/.c`、`android/app/src/main/java/com/dw8recomp/DisplayModePolicy.kt`、`PowerPolicy.kt`、`tests/host_pacer_power_test.c`、`tests/kotlin/DisplayModePolicyJvmTests.kt`。
- **修改**：`runtime/sched/dw8_telemetry.c`、`runtime/vk_adreno/vk_adreno_core.cpp`、`vk_adreno_ops.cpp`、`runtime/win32/misc_win32_shim.c`、`android/app/src/main/cpp/jni_bridge.cpp`、`android/app/src/main/java/com/dw8recomp/MainActivity.kt`、`tools/android/run_kotlin_jvm_tests.sh`。

### 10.4 零真机验证门禁
- `host_pacer_power_test`（伪时钟 + 模拟 past-timing）：`120 Hz` 稳态 `2:1` 节奏、`Vsync=2` `4:1`、晚帧对齐跳跃、`surface_gen` 切换重置锚点、三档电源模式覆盖 `250 ms` 轮询、`NORMAL` 下 `want_fdm == 0`；
- **JVM 单测**：对照 TB323FU 真实 6 档模式表验证 Eco 必选 `modeId=5`（`60 Hz`）、Balanced/Turbo 必选 `modeId=1`（`120 Hz`），绝不选 `165 Hz`；
- **仿真时序验证**（配合 `WP-B0` `y700_sim_kit_phase_b.patch`）：呈现间隔直方图聚集于 **`2 × refresh ± 0.5 ms`**；
- **帧步等价与卡顿注入**：调用 lifted `L_009CA3B0` 验证全局一致性；注入 `100 ms` 卡顿断言 per-thread 钳制与治理器启停不破坏过场强制模式；
- **`D-13` 功耗门禁**：`S3` 在电池 `DRS 2` 策略下 v2 模型预测 **`pred_y700_watts < 7.0 W`**（预计 `~6.74 W`）。

### 10.5 风险与工时
- **风险**：Android 16 上 `preferredDisplayModeId` 与 `setFrameRate` 优先级与 Adreno `GOOGLE_display_timing` 实际精度须在 `Gate-HW0` 与 `SwappyVk` 做 A/B；`pe=0`（Turbo）可能抬高功耗；`006316A1` 等其余 `0x00AB9A90` 写入点语义需在开启 `DW8_FRAME_STEP_GOV=1` 前核验完毕。
- **预估工时**：**`9–13` 人日**（`P1-12` 5–7 d、`P1-13` Rescoped 4–6 d）。

---

## 第 11 章：工作包 WP-B7 — 内存治理、VFS 安全退出与 Steam 21-DLC 契约修复（`M2.8`, `GAP-P1-19/20/21`, `NEW-B08/09`）

### 11.1 现状证据（`d5328b9` 校准）
- **`GAP-P1-19`（内存）**：
  - `dw8_mem_on_level_transition()`（`mem.c:942-946`）生产调用数为 **`0`**（仅 `smoke_test.c:1700`、`dw8_pgo_harness.c:118` 与验收测试调用）；
  - `dw8_com_alloc`（`mem.c:533-558`）只增不减，`6.5 MiB` 竞技场（`0x0E180000–0x0E800000`, `mem.h:33-34`）满后回退 `dw8_heap_alloc`，**`NEW-B09`**：`dinput8_shim.c:49-53` 与 `xaudio2_shim.c:59-91` 的区间检查会拒收非竞技场对象并破坏引用计数；
  - Freelist 满额静默丢弃：`d3d9` 上限 `16384`（`d3d9_shim.c:748,:923`），`dinput8` 上限 `64`（`dinput8_shim.c:35-41`，**无互斥锁**），TIB `256` / stack `128`（`mem.c:30-31`）；
  - Kotlin 侧 **`0` 处 `onTrimMemory`**；
  - `dw8_probe_current_state()`（`dinput8_shim.c:1287-1299`）当前仅在加载了 `--state-script` 规则时运行（`:1846`），且 `LOADING_OR_PREP` 为兜底默认分支（`:1284`）。
- **`GAP-P1-20`（VFS）**：`dw8_archive_extract_start`（`archive_vfs.c:2005-2049`）无 `dw8_archive_extract_shutdown()`，`cancel`（`:2077`）不 join 线程；**`NEW-B08`**：`dw8_archive_unmount`（`:1505`）在 JNI 层 **`0` 调用**；`g_path_cache`（`kernel32_shim.c:114-115`）`4096 × 2 = 8192` 槽（`4 MiB` BSS）。
- **`GAP-P1-21`（DLC）**：`steam_api_shim.c:530` 误写 `rid` 至 `p_appid`（声明 `:519`）；兜底表仅 `12/21`（`:61-74`），清单有 `21` 项（`:76-80`）；`g_dyn_dlc_scanned`（`:97`）无锁竞态（`:498-499`）；`steam_guest_readable`（`:451-459`）每次新建 `pipe()`；32 位日志掩码（`:561` `pair_idx < 32u`）漏掉索引 20 的 `316869`。

### 11.2 工程设计
1. **独立关卡切换监视器 `runtime/core/dw8_level_watch.{h,c}`**：
   - 每帧于 Present 边界运行（**独立于 `--state-script`**，`DW8_LEVEL_RECLAIM=1`）；
   - 当状态由 `WORLD_3D_ACTIVE`/`COMBAT_PEAK` 切入 `LOADING_OR_PREP` 并稳定 **`>= 30` 帧**，且 `world_va` 变更或归零时，单次去抖触发异步工作线程调用 `dw8_mem_on_level_transition()`；
   - **看门狗扩展**：在 `dw8_crash_handler.h:21-30` 新增 `DW8_WD_EXEMPT_MEM_RECLAIM = 1u << 7`（硬上限 `5 s`）并在 `.c` 补上限表项。
2. **`onTrimMemory` 联动**：新增纯 Kotlin **`TrimPolicy.kt`** 映射级别（`RUNNING_LOW/BACKGROUND` → 回收竞技场空闲冷页；`COMPLETE` → 追加清理闲置 VFS/PSO 缓存），经 `nativeOnTrimMemory(level)` 下发（`DW8_TRIM_MEMORY=1`）。
3. **COM 竞技场 slab 回收与锁保护**：为 `dw8_com_alloc` 增 per-size slab（`16/32 B` 分档）带互斥锁回收；freelist 改动态扩容；给 `dinput8` freelist 补互斥锁；竞技场满额回退堆时输出显眼告警日志并记账，避免悄无声息损坏引用计数。
4. **VFS 退出清理与惰性缓存**：新增 `dw8_archive_extract_shutdown()`（加锁置 cancel、inflate 循环内响应、join 并复位），在 `nativeStopGame(true)` / `onDestroy` 依次调 `shutdown` 与 **`dw8_archive_unmount`**；`g_path_cache` 扩至 **`16384 × 2`（`32,768` 槽）** 并改为惰性 `calloc`（避免 `16 MiB` 常驻 BSS）。
5. **Steam 21-DLC 独立表 `runtime/win32/steam_dlc_table.{h,c}`**：
   - 收录全 21 行 `{steam_appid, res_id, name}`（待考证补齐 `316446-8`、`316864-9` 共 9 个缺失 Steam AppID，见第 17 章）；
   - `GetDLCDataByIndex` 修正返回 `steam_appid`，`BIsDlcInstalled` 同时兼容两种 ID；
   - 增加互斥锁、`steam_invalidate_dlc_cache()`、`uint64_t` 日志掩码；
   - 以 `dw8_mem_check_guest_range` + `dw8_mem_is_committed` 彻底替代 `pipe()` 探测。

### 11.3 文件改动边界
- **新建**：`runtime/core/dw8_level_watch.h/.c`、`runtime/win32/steam_dlc_table.h/.c`、`android/app/src/main/java/com/dw8recomp/TrimPolicy.kt`、`tests/host_mem_vfs_dlc_test.c`、`tests/kotlin/TrimPolicyJvmTests.kt`。
- **修改**：`runtime/core/mem.c`、`runtime/input/dinput8_shim.c`、`runtime/d3d9_bridge/d3d9_shim.c`、`runtime/debug/dw8_crash_handler.h/.c`、`runtime/win32/archive_vfs.h/.c`、`runtime/win32/kernel32_shim.c`、`runtime/win32/steam_api_shim.c`、`android/app/src/main/cpp/jni_bridge.cpp`、`MainActivity.kt`、`tools/android/run_kotlin_jvm_tests.sh`。

### 11.4 零真机验证门禁
- `host_mem_vfs_dlc_test`（Host ASan/TSan）：slab 分配/释放/回退告警 `0` 竞态；关卡状态转换去抖单测全绿；VFS 解压中途取消/关闭后 **`/proc/self/task` 线程数与 FD 数回归基线**；21 项 DLC 全往返（含 `316869` 日志位）100% PASS；
- `TrimPolicyJvmTests`：全 `onTrimMemory` 级别映射 100% PASS；
- `g_path_cache` 命中率 **`>= 98%`**（`dw8_win32_get_path_cache_stats`）；
- **WSL2 `S5` 3 次状态切换实跑**：`dw8_mem_get_gov_stats` 中 `dontneed_calls > 0` 且 RSS 斜率 **`<= 0.5 MiB/次`**（10 连战硬门禁按原计划留待 Phase C）。

### 11.5 风险与工时
- **风险**：探针误判战斗中切换导致多余 `MADV_DONTNEED` 引发缺页抖动（以 `>= 30` 帧防抖 + `world_va` 变化双重门控兜底）；需复核 `GetDLCDataByIndex` 全部客体消费点是否预期 `steam_appid`。
- **预估工时**：**`7–10.5` 人日**（`P1-19` 4–6 d、`P1-20` 1–1.5 d、`P1-21` 2–3 d）。

---

## 第 12 章：工作包 WP-B8 — 音视频正确性与 HD FMV 闭环（`M2.9`, `GAP-P1-22/23`, `GAP-P2-11/12`, `D-15`, `D-16`, `NEW-B13`）

### 12.1 现状证据（`d5328b9` 校准）
- **`GAP-P1-22`（音频，重大纠偏）**：
  - 限幅常量在 `faudio_backend.c:215-220`（`THRESHOLD=0.82, CEILING=0.985f`），无前瞻硬钳制 `:527-575`；**全部 10 份参考日志实测 `limiter_active_blocks=0`，最大 `peak_pre_limiter=0.600`（`-4.4 dBFS`）**；
  - 暂停循环仍写死 `dev_id = 2..16`（`:2439,:2463`）；
  - **`SDL_AUDIO_SAMPLES=192`（`:1243-1251`）完全失效！** `SDL_audio.c:1287-1294` 仅在 `want.samples==0` 时读该变量，而 `FAudio_platform_sdl2.c:158-170` 恒传 `480`（所有日志均 `q=480`）；
  - `SDL_aaudio.c:384` `LOGI` **早已由 `:31-35` `#if 0` 编译移除**，已交付 `libSDL2.so` 不含该字符串。
- **`GAP-P2-11`（XAPO）**：分配位于 **`xaudio2_shim.c:106-117`**（非 `faudio_backend.c`），调用方按契约 `CoTaskMemFree` → `dw8_heap_free`（**静态缓存必崩！**）；实际运行原生 FAudio/FAPO（`FAudio.c:1629-1643`）；非 `{1,2,6}` 声道仅跳过混响、干声照播（`faudio_backend.c:1092-1097`），10 份日志 `0` 次创建 `AudioReverb`。
- **`GAP-P1-23`（FMV）**：`dshow_shim.c:1187-1189` `sws_getContext(w,h → w,h, BGRA)` 零 `sws_setColorspaceDetails`（默认 BT.601 limited→full）；`d3d9_shim.c:69-107` CPU 行翻转拷贝至客体 D3D9 纹理（宽高比由客体四边形决定）；WSL 宿主机无 `numpy`/`scipy`/`ffmpeg CLI`，但 `build/ffmpeg_x64` 备有 **静态 FFmpeg 6.1.2** 库。
- **`GAP-P2-12`**：`mseek_SetRate`（`dshow_shim.c:1750-1766`）漏重置 `a_clock_base_100ns` 致位置双计跳变；`MovieMode` 已由注册表/INI 加载且客体自行读取（`0x00ABBA80`）。

### 12.2 工程设计
1. **音频量子真正可控（`D-16`）**：patch `FAudio_platform_sdl2.c` 优先读取 **`DW8_AUDIO_QUANTUM`**（未设或 `0` 时维持 **`480`** 默认值直至 `Gate-HW0` 压测；设 `192` 可真生效），并将真实 `q_frames` 写入启动日志。
2. **动态 `SDL_AudioDeviceID` 登记表**：记录 FAudio 打开的真实设备 ID，替换 `faudio_apply_pause_state` 的 `2..16` 硬编码循环。
3. **纯 Python BS.1770 `4×` 真峰值审计**：在 `tools/sim/audit_sim_quality.py` 新增基于 **48-tap BS.1770 Annex 2 多相 FIR** 的纯 Python 真峰值测量（无外部依赖），覆盖全部产出 WAV（目标 `<= -1.0 dBTP`、`clipped == 0`）。
4. **静态回归门禁与 XAPO 监控**：构建/门禁脚本增加 `libSDL2.so` 不含 `"SDL AAudio play"` 静态断言（防止未来升级 SDL2 误放开 `LOGI`）；`xaudio2_shim.c:106-117` 保留契约正确分配，仅增调用计数日志。*(前瞻 `1.5 ms` `4×` TP 限幅器列为 Stretch；NEON Freeverb 正式砍掉。)*
5. **`mseek_SetRate` 锚点修复**：调用 `graph_reset_clock_anchor_locked(g)`（`:575`）并守卫 `!(r >= 0.1)` 防 NaN；仿真中验证 `MovieMode=0/1/2` 客体行为。
6. **FMV 色彩矩阵可控化（`D-15`）**：在 `sws_getContext` 后调用 `sws_setColorspaceDetails`，支持 **`DW8_FMV_COLORSPACE=auto|601|709`**（默认 `auto`：优先 `frame->colorspace` 元数据，否则 BT.601），待取得 Windows PC 原版 `H00000` 截帧后锁定最终默认值。*(客体四边形 `16:10` letterbox 列为 Stretch；GPU `VK_KHR_sampler_ycbcr_conversion` 延至 Phase E。)*
7. **纯 C 离线 `ΔE2000` 验证器**：链接 `build/ffmpeg_x64` 静态 FFmpeg 6.1.2 编译轻量 harness，生成已知码值的 BT.601 / BT.709 合成彩条 YUV420P 帧并走相同 `sws` 路径转 BGRA，由纯 Python `sRGB → Lab → ΔE2000` 校验。

### 12.3 文件改动边界
- **修改**：`third_party/FAudio/.../FAudio_platform_sdl2.c`、`runtime/audio/faudio_backend.c`、`runtime/audio/xaudio2_shim.c`（仅计数）、`runtime/video/dshow_shim.c`、`tools/sim/audit_sim_quality.py`。
- **新建**：`tests/host_fmv_colorspace_test.c`（链接 `build/ffmpeg_x64`）、`tests/host_dshow_setrate_test.c`、`tools/sim/eval_delta_e2000.py`。

### 12.4 零真机验证门禁
- `DW8_AUDIO_QUANTUM=192` 日志实测 `q_frames=192`；默认 `0/480` 日志实测 `q_frames=480`；
- 动态设备列表单测：模拟 `>20` 次设备增删且 `dev_id > 16` 全部准确响应暂停/恢复；
- `audit_sim_quality.py` BS.1770 `4×` 真峰值检查：全部仿真 WAV **`true-peak <= -1.0 dBTP`、`clipped == 0`**；
- 静态门禁确认 `libSDL2.so` 不含 `"SDL AAudio play"`；
- `host_dshow_setrate_test`（模拟时钟）：`SetRate` 后时钟位置无双计跳变、NaN 被拒；
- `host_fmv_colorspace_test` + `eval_delta_e2000.py`：BT.601 与 BT.709 合成彩条各自相对参考 **`ΔE2000 < 2.0`**；
- `WP-B0` 开启 `DW8_Canonical` + `DW8_PREFER_SD_MOVIES=0` 后，仿真日志证实真实解码 **`H*.bin`**（非 `M*.bin`）并抽帧核验。

### 12.5 风险与工时
- **风险**：无 Windows 原版参考帧前无法 100% 确定原版 `H*.bin` 应走 601 还是 709（`D-15` 通过环境变量规避）；纯 Python `4×` FIR 约需 `1–2 min / 3 min` 立体声 WAV（离线可接受）。
- **预估工时**：**`4–5` 人日**（音频量子/设备表/TP 审计 2 d、XAPO 计数与 SetRate 0.75 d、FMV 矩阵与 `ΔE2000` harness 1.5–2 d）。*（Stretch：前瞻 TP 限幅器 +`3 d`；客体四边形 letterbox +`2–3 d`。）*

---

## 第 13 章：工作包 WP-B9 — 输入单死区、圆角避让、统一图元、双马达振感与 Resize 同步（`M2.10`, `GAP-P1-24/25/26`, `GAP-P2-13`, `NEW-B11`）

### 13.1 现状证据（`d5328b9` 校准）
- **`GAP-P1-24`**：`TouchControlConfig.save()`（`:353-360`）已于 Phase A 原子化；`TouchOverlayView.kt:389-401`（`0.04`）+ `sdl_input_backend.c:483-516`（`0.08` 圆转方，`finalize_and_pack_pad:525`）双重死区实测 **`0.117`**；`getRoundedCorner` 0 引用（但 `22 px` 圆角对角裁切仅 `~6 px`，风险低）。
- **`GAP-P1-25`**：`dispatch.c:285-293` 标任天堂序 `"B/A/Y/X"`，而 `y700_glyphs.c:594-611` 绘 `"N/C/M/J"`（极性均映射 `id0→SOUTH` 仅标签冲突）；`d3d9_shim.c:984` 拒 `layout >= DW8_GLYPH_LAYOUT_ORIG`（现 `=2`），`y700_glyphs.c:20-24` 仅识 `0/1/2`，图元纹理缓存上限 `128` 项在 `4+` 布局下易溢出回退原图。`0x00AAFA60` 为 `0x28` 步长键位表（`DIK_UP/DOWN/LEFT/RIGHT`），`0x00ABBA78` 语义未明。
- **`GAP-P1-26`**：`MainActivity.kt:798-810` 已使用 `InputDevice.vibratorManager`；真正缺陷在 `dw8_sched.h:102-108` 缺 `pad_idx`（`jni_bridge.cpp:597-611` 硬编码 `0`）且 `max(low, high)` 塌缩为单马达 `createOneShot`。
- **`GAP-P2-13`**：`sdl_input_backend.c:543-548` `trig_z = lt - rt`（数字 `btns[10]/[11]` 已带迟滞 `:529-541`），`Launch.exe` **Profile 10 依赖 `lZ±`**；`NEW-B11`：`MainActivity.kt:1279-1292` `surfaceChanged` 同 `Surface` 尺寸变化不通知 native，`dw8_surface_lease` 尺寸陈旧。

### 13.2 工程设计
1. **触控单层死区（`DW8_TOUCH_SINGLE_DEADZONE=1`）**：在 `sdl_input_backend.c` 维护逐源标记 `g_touch_pad.pre_shaped`，`finalize_and_pack_pad` 跟踪胜出轴来源，对触控源跳过 C 层 `0.08` 径向死区与二次方化。
2. **纯 Kotlin 圆角安全内缩 `TouchLayoutMath.kt`**：统一以 `inset = max(22px, getRoundedCorner(pos).radius)` 约束 `computeButtonRect` 四角边界。*(场景 morphing HUD 与 6 扇区护卫轮盘列为 Stretch。)*
3. **单一图元真值表与扩展缓存**：
   - 重排枚举为 `{TOUCH, XBOX, DUALSENSE, GAMESIR_X5L, ORIG}`（**`ORIG` 置末位**）；
   - 同步更新 `d3d9_shim.c:984` 与 `y700_glyphs.c:20-24` 布局上限检查，并将图元纹理缓存从 **`128` 扩至 `256`**；
   - 统一 `dispatch.c` 与 `y700_glyphs.c` 文本标签至单一表（锁定 `GameSir X5 Lite` `0x3537:0x1116`）。*(深入逆向 `0x00AAFA60` 确认/取消互换列为 Stretch。)*
4. **双域双马达振感（`DW8_RUMBLE_DUAL_MOTOR=1`）**：
   - 扩展 `dw8_rumble_event_t` 与 `dw8_rumble_push` 携带 `uint8_t pad_idx; uint8_t preset_id;` 全链透传至 JNI；
   - 抽离纯 Kotlin **`RumbleRouter.kt`**（区分外设与机身开关），支持双马达 **`CombinedVibration.startParallel`** 按 `vibratorIds` 分发左右独立振幅。*(7 类 `Composition` 波形列为 Stretch。)*
5. **扳机 `last-wins` 与 `nativeSurfaceResized`**：
   - `DW8_TRIGGER_MODE=last_wins`（默认）保留数字 `btns[10]/[11]` 独立的同时，双按时 `lZ` 输出最后按下侧（100% 兼容 Profile 10）；
   - 新增轻量 JNI `nativeSurfaceResized(w, h)`，调用 `dw8_surface_lease_set_window(same_win, w, h)` 并递增 resize epoch 触发交换链重建（避免重做全量 `wait_idle`）。
6. **Kotlin JVM 测试清单同步**：将全部新增纯 Kotlin 文件（`DisplayModePolicy.kt`、`PowerPolicy.kt`、`TrimPolicy.kt`、`TouchLayoutMath.kt`、`RumbleRouter.kt`）追加至 [run_kotlin_jvm_tests.sh:39-43](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/run_kotlin_jvm_tests.sh#L39-L43) 的 **`SRC_FILES`** 列表。

### 13.3 文件改动边界
- **新建**：`android/app/src/main/java/com/dw8recomp/TouchLayoutMath.kt`、`RumbleRouter.kt`、`tests/host_input_rumble_test.c`、`tests/kotlin/TouchAndRumbleJvmTests.kt`。
- **修改**：`runtime/input/sdl_input_backend.c`、`runtime/core/dispatch.c`、`runtime/d3d9_bridge/y700_glyphs.c`、`runtime/d3d9_bridge/d3d9_shim.c`、`runtime/sched/dw8_sched.h`、`runtime/sched/dw8_surface_lease.h/.c`、`android/app/src/main/cpp/jni_bridge.cpp`、`MainActivity.kt`、`TouchOverlayView.kt`、`host_pc/smoke_test.c`、`tests/host_surface_lease_test.cpp`、`tools/android/run_kotlin_jvm_tests.sh`。

### 13.4 零真机验证门禁
- `host_input_rumble_test`：触控轴输入 **`> 0.04` 后线性度误差 `<= ±1%`**；`trig_z` 双按 `last-wins` + 数字 L2/R2 独立；`pad_idx`/`preset_id` 零丢包；
- `TouchAndRumbleJvmTests`：四角内缩 `>= 22 px`（及模拟更大 `RoundedCorner`）、外设/机身双域双马达路由断言 100% PASS；
- `smoke_test.c` 逐布局断言：5 种布局 `dispatch.c` / `y700_glyphs.c` 标签 100% 一致，缓存 `<= 256` 零溢出回退；
- `host_surface_lease_test`：新增同 `Surface` 纯改尺寸用例，`surface_lease` 尺寸更新且无 retire/UAF（TSan+ASan 0 告警）；
- `check_jni_exports.py` 维持 1:1 双向精确匹配（含新增 `nativeSurfaceResized`、`nativeOnTrimMemory`）。

### 13.5 风险与工时
- **风险**：`TouchOverlayView` 自身依赖 Android View 无法直接在 JVM 运行，须保持计算逻辑纯函数抽离至 `TouchLayoutMath.kt`；`nativeSurfaceResized` 需避免并发改变 `surface_gen`；`dw8_rumble_push` 签名变更需同步检查全部调用点。
- **预估工时**：**`8–10` 人日**（触控死区/圆角 2 d、图元真值表/缓存 3.5 d、双马达/pad_idx 1.5 d、扳机与 resize 1.5–2 d、测试联调 1 d）。

---

## 第 14 章：Phase B 里程碑（`M2.0`–`M2.11`）、依赖拓扑、四泳道排期与合并顺序

### 14.1 依赖拓扑与关键路径

```mermaid
flowchart TD
    M20["M2.0: WP-B0 gate_common / phase_b_gate / HD FMV / 120Hz sim patch"]
    M21["M2.1: WP-B1 字节预算装箱(<=3MB) / BOLT functions / MOPS正则"]
    M22["M2.2: WP-B2a 着色器选项统一 / options_hash32 / FP16污点"]
    M23["M2.3: WP-B2b 流式 LINKDATA / RES Koei / DPK 提取"]
    M24["M2.4: WP-B3 六维指纹 / 并行 prewarm / user_learned / 配方器"]
    M25["M2.5: WP-B4 16:10 Vert+ 探针 + L_00515A60 重 lift"]
    M26["M2.6: WP-B5 D3D9 格式表 / 原生BC / StateBlock / Clear / PsoKey v3"]
    M27["M2.7: WP-B6 电源治理 / FDM解耦 / 120Hz节奏 / D-13 / 帧步治理"]
    M28["M2.8: WP-B7 关卡切换回收 / COM slab / VFS退出 / 21-DLC"]
    M29["M2.9: WP-B8 音频量子 / BS.1770 4x / SetRate / FMV ΔE2000"]
    M210["M2.10: WP-B9 单死区 / 圆角 / 5图元表 / 双马达 / Resize"]
    M211["M2.11: 权威 prewarm 重采 / Phase A+B 联合总回归 / 放行 Phase C"]

    M20 --> M21
    M20 --> M22
    M20 --> M26
    M20 --> M27
    M20 --> M28
    M20 --> M29
    M20 --> M210
    M21 --> M25
    M22 --> M23
    M23 --> M24
    M22 --> M211
    M23 --> M211
    M24 --> M211
    M25 --> M211
    M26 --> M211
    M27 --> M211
    M28 --> M211
    M29 --> M211
    M210 --> M211
```

- **主关键路径**：**`M2.0 → M2.2 → M2.3 → M2.4 → M2.11`**（着色器选项统一 → 全量语料提取 → PSO 指纹/并行预编译/配方生成器 → `M2.11` 权威 prewarm 全量重采与联合签核）。
- **次关键路径**：`M2.0 → M2.1 → M2.5 → M2.11`（`M2.1` 验证可复现分块重 lift 后，`M2.5` 才能安全重生成 `dw8_chunk_010.c`）。
- **权威 prewarm 重采节点**：`M2.6`（`PsoKey v3`）与 `M2.2/M2.3/M2.4` 均影响缓存格式或语料集合，因此**全量权威 prewarm 重采只在 `M2.11` 执行一次**，避免重复劳动。

### 14.2 四泳道并行分工、热文件防冲突与合并顺序

- **四条并行泳道**：
  - **泳道 L1（构建 / 着色器 / PSO）**：`M2.1 → M2.2 → M2.3 → M2.4`；
  - **泳道 L2（图形渲染与视角）**：`M2.6 → M2.5`；
  - **泳道 L3（平台 / 调度 / 内存 / DLC）**：`M2.7`、`M2.8`；
  - **泳道 L4（音视频 / 输入 / 振感）**：`M2.9`、`M2.10`。
- **热文件防冲突拆分清单**（保护 `MainActivity.kt` **`2,844` 行**、`vk_adreno_ops.cpp`、`jni_bridge.cpp` 不被四泳道同时大改）：
  - C/C++ 新独立模块：`vk_pso_prewarm.cpp`（`L1`）、`d3d9_fmt_table.{h,c}`（`L2`）、`dw8_present_pacer.{h,c}`、`dw8_frame_step_gov.{h,c}`、`dw8_level_watch.{h,c}`、`steam_dlc_table.{h,c}`（`L3`）；
  - 纯 Kotlin 新独立模块：`DisplayModePolicy.kt`、`PowerPolicy.kt`、`TrimPolicy.kt`（`L3`）、`TouchLayoutMath.kt`、`RumbleRouter.kt`（`L4`）—— **全部登记入 `run_kotlin_jvm_tests.sh` `SRC_FILES`**。
- **推荐合入顺序**（每子里程碑独立 commit，零巨型冲突）：
  **`M2.0 → M2.1 → M2.2 → M2.6 → M2.3 → M2.7 / M2.8 → M2.9 / M2.10 → M2.5 → M2.4 → M2.11`**

### 14.3 现实工期评估（诚实修正总方案 `~3–4 周` 乐观估算）

> [!WARNING]
> **工期勘误**：总方案 v2.2 估算 Phase B 为 `~3–4 周`，但经 `d5328b9` 全量源码复核（含 `ERR-B01..B23` 与 `NEW-B01..15`），真实工作量如下，严禁按 3 周盲排导致延期或削减门禁。

| 工作包 | 核心预估（人日） | 含 Stretch / 缓冲说明 |
| :--- | :---: | :--- |
| `M2.0` (`WP-B0`) | `2.5–3.5` | 门禁重构、HD FMV、120 Hz sim patch、构建基线 |
| `M2.1` (`WP-B1`) | `2.5–3.5` | 装箱、等价校验、BOLT `functions`、MOPS 正则（Stretch: real profile `+2–3 d`） |
| `M2.2` (`WP-B2a`) | `4.5–5.5` | 选项统一、真哈希、复合键查表、FP16 污点 |
| `M2.3` (`WP-B2b`) | `2.5–3.5` | 流式 `LINKDATA`、Koei RES/DLC、DPK、单测 |
| `M2.4` (`WP-B3`) | `8–10` | 六维指纹、并行预编译、`user_learned`、配方器 |
| `M2.5` (`WP-B4`) | `3–4` | 相机探针、`L_00515A60` 挂接、重 lift、对拍 |
| `M2.6` (`WP-B5`) | `12.5–15` | `P1-09/10/11` + `P2-04` |
| `M2.7` (`WP-B6`) | `9–13` | `P1-12` + `P1-13` Rescoped |
| `M2.8` (`WP-B7`) | `7–10.5` | `P1-19/20/21` |
| `M2.9` (`WP-B8`) | `4–5` | `P1-22` Rescoped + `P1-23` + `P2-11/12`（Stretch: TP 限幅 `+3 d`, letterbox `+2–3 d`） |
| `M2.10` (`WP-B9`) | `8–10` | `P1-24/25/26` + `P2-13`（Stretch: morph HUD `+5+ d`, Composition `+2 d`） |
| `M2.11`（联合签核） | `4–5` | 权威 prewarm 重采、双波矩阵、PGO 重采、双 APK 门禁 |
| **合计（Core + Rescoped）** | **`~68–88` 人日** | **叠加联调/返工缓冲（~12%）≈ `~78–95` 人日** |

- **单人全职（全量 Core+Rescoped+少量 Stretch）**：**`~16–19 周`**（纯 Core 最小闭环约 **`~12–14 周`**）；
- **4 泳道多 Agent 并行流水线**：**`~6–7 周`**（按关键路径 + `M2.11` 串行收口折算）。

### 14.4 逐项打勾进度确认表（Execution Progress Checklist）

#### `M2.0`：`WP-B0` 基础设施与 HD 仿真对齐
- [ ] **`M2.0.1`** 从 `d5328b9` 切分支 `y700-phase-b` 并打标签 `y700-phase-b-base`。
- [ ] **`M2.0.2`** 抽离 `tools/sim/gate_common.py`（复跑 Phase A 仍 `32/32 PASS`），新建 `tools/sim/run_phase_b_all_gates.py`（Schema `dw8-phase-b-gate-verdict/v1`）并接入 `run_acceptance.sh --phase-b` / `run_y700_calibrated_sim.sh --mode gates`。
- [ ] **`M2.0.3`** 固化 `phase_b_perf_baseline.json` 与 `phase_b_build_time_baseline.json`；切换矩阵至 `DW8_Canonical` + `DW8_PREFER_SD_MOVIES=0` 并确认日志打开 `H*.bin`；落地 `y700_sim_kit_phase_b.patch`（`120 Hz` 模拟时序）。

#### `M2.1`：`WP-B1` 编译提速与 BOLT 诚实化（`P1-14`, `NEW-B12/14`）
- [ ] **`M2.1.1`** 改造 `cg_cluster.py` 为字节预算装箱（`<= 3 MB/TU`），重生成 `generated/chunks/`，修正 `build_android_arm64.sh:4` 注释与 `check_arm64_isa.sh` MOPS 正则 `(cpyf?[pme]|setg?[pme])`。
- [ ] **`M2.1.2`** 跑 `verify_chunk_equivalence.py`（`25,901/25,901` 归一化哈希一致 + `nm` 全等）与全量编译计时（提速 **`>= 2.0×`**）。
- [ ] **`M2.1.3`** 落地 `DW8_BOLT_MODE=functions|full|off`（默认 `functions`），确认执行指令数 `<= prebolt`、Phase A 符号化门禁全绿、`SVE/CSSC/MOPS == 0`。

#### `M2.2`：`WP-B2a` 着色器选项统一与 FP16 污点（`P1-06` 部分 / `P1-08`, `NEW-B04`）
- [ ] **`M2.2.1`** 导出 `dw8_vk_default_prewarm_opts()`，实现真 `fnv1a32` `options_hash32`（禁 `0`），升 `DW8_SPV_CACHE_VERSION=3`，改为 `(hash64, options_hash32)` 双键查表与失配拒绝回退 JIT，同步 `merge_prewarm_caches.py` 与 `build_apk.sh` 源码 SHA 失效门禁。
- [ ] **`M2.2.2`** 修复 `sm3_ir.cpp` `TAINT_PRECISE` 反向播种、循环回边、相对寻址/`CALL` 保守 FP32、`water_2d_samp_mask`。
- [ ] **`M2.2.3`** 门禁全绿：5 类 CLI 自测、全语料 `--spirv-val`、`OpTypeFloat16==0`、68 cube PS 零 `RelaxedPrecision`、篡改哈希 VVL `VUID==0`。

#### `M2.3`：`WP-B2b` 全量着色器提取（`P1-06`）
- [ ] **`M2.3.1`** `extract_dw8_shaders.py` 支持 `>16 MiB` `LINKDATA` 流式（`64 KiB` 重叠）、松散 RES/DLC Koei 分块解压与复用 `pack_dlc.py` 的 `DW8DPK01` 遍历，输出分来源统计。
- [ ] **`M2.3.2`** 通过 `test_extractor.py`、`LINKDATA0..3 skipped==0`、`12,137` DLC 100% 扫描、`shaders >= 950`、`--spirv-val 100%`、峰值 RSS `<= 2.0 GiB`。

#### `M2.4`：`WP-B3` PSO 六维指纹、并行预编译与增量学习（`P1-07`）
- [ ] **`M2.4.1`** 上线六维指纹头与 `.cache.meta` 侧车（UUID 失配弃 `.cache` 保 `.dw8vk`）。
- [ ] **`M2.4.2`** 新建 `vk_pso_prewarm.cpp` 实现锁外多线程私有 `VkPipelineCache` + `vkMergePipelineCaches`（挂 `PSO_PREWARM` 豁免）。
- [ ] **`M2.4.3`** 上线 CRC32C 尾截断容错的 `user_learned.dw8vk` 与离线 `gen_pso_recipes.py`；过 UUID 篡改、`kill -9` 尾截断、VVL 线程安全 `VUID==0`、6 线程提速 **`>= 3.0×`**。

#### `M2.5`：`WP-B4` `16:10 Vert+`（`P1-05`, `D-14`）
- [ ] **`M2.5.1`** 实跑 `L_00515A60`（及 `ctab_upload_matrix` 可选日志）探针，固化 `phase_b_cam_probe.json`。
- [ ] **`M2.5.2`** 注册 `DIRECT_CALL_WRAPPERS[0x00515A60]` 实现 `dw8_ktgl_cam_persp_wrapper`（及 `L_00515AF0`），仅改单调用点重 lift `dw8_chunk_010.c`，清理旧 `hor_plus` 误导符号。
- [ ] **`M2.5.3`** 重写 `smoke_test.c:1712-1740` 解析单测；静态暂停 `dzn` 中心 `3040×1710` `SSIM >= 0.95`、`MENU_2D |ΔY|<2/255`、VVL `VUID==0`。

#### `M2.6`：`WP-B5` D3D9 渲染正确性（`P1-09/10/11`, `P2-04`, `NEW-B05/06/07/15`）
- [ ] **`M2.6.1`** 落地 `d3d9_fmt_table.{h,c}`、`g_subres_parent`、Lock 偏移、Volume `level>0`、`vol_GetContainer` 与原生 BC1-5（含 `ATI2` swizzle）。
- [ ] **`M2.6.2`** 落地 StateBlock 空闲表与全状态扩展、`dev_Reset` 清 `g_vk_live` + `dw8_ktgl_reset_consts`、超分后 Gamma LUT、统一尺寸回退入口。
- [ ] **`M2.6.3`** 落地 `VkClearRect[]`（交集 + DRS `sx/sy`）、动态 `BLEND_CONSTANTS` + 因子 `12/13`、动态模板掩码 + `PsoKey v3` 背面操作、惰性颜色 RT 快照、精确深度偏移比例及 `P2-04` 四项。
- [ ] **`M2.6.4`** 全门禁 PASS：原生 BC vs 软解 `>= 40 dB` / 内存 `-50%+`、StateBlock 300 循环 `0` 失配、Gamma 恒等逐位+偏移、VVL `VUID==0`、静态参考 `>= 35 dB`、ASan 全绿。

#### `M2.7`：`WP-B6` 电源治理、帧节奏、显示与帧步治理（`P1-12/13`, `D-13/17`, `NEW-B01/02/03/10`）
- [ ] **`M2.7.1`** 修复 `dw8_telemetry_set_user_power_mode`（移除 `:178` 死覆盖与 `:868` 三元）、解耦 FDM 与 `pe`、接入 `AThermal` `dlsym` 与电压/电流推送、落地 `D-13` 电池 `DRS 2`。
- [ ] **`M2.7.2`** 实现 `dw8_present_pacer.{h,c}`（加载 `vkGetPastPresentationTimingGOOGLE`、锚定 `N*refresh`、`surface_gen` 复位）与 `DisplayModePolicy.kt` / `PowerPolicy.kt`（修 `165 Hz` 误选）。
- [ ] **`M2.7.3`** 实现 `dw8_frame_step_gov.{h,c}`（默认 `0`、保护过场模式）与 per-thread `dt` 钳制；全部 Host/JVM/仿真时序单测全绿，`D-13` 预测 **`< 7.0 W`**。

#### `M2.8`：`WP-B7` 内存、VFS 与 Steam 21-DLC（`P1-19/20/21`, `NEW-B08/09`）
- [ ] **`M2.8.1`** 实现 `dw8_level_watch.{h,c}`、`TrimPolicy.kt` + `nativeOnTrimMemory`、看门狗 `bit 7 MEM_RECLAIM`、COM slab 回收与 `dinput8` freelist 锁及堆回退告警。
- [ ] **`M2.8.2`** 实现 `dw8_archive_extract_shutdown()`、`nativeStopGame`/`onDestroy` 调 `dw8_archive_unmount`、惰性 `16384×2` `g_path_cache`。
- [ ] **`M2.8.3`** 实现 `steam_dlc_table.{h,c}`（21 行、互斥锁、`uint64` 掩码、替代 `pipe()`）；单测、`>=98%` 命中率、S5 3 次切换 `dontneed_calls>0` 且 RSS 斜率 `<= 0.5 MiB/次`。

#### `M2.9`：`WP-B8` 音视频与 HD FMV（`P1-22/23`, `P2-11/12`, `D-15/16`, `NEW-B13`）
- [ ] **`M2.9.1`** patch `FAudio_platform_sdl2.c` 响应 `DW8_AUDIO_QUANTUM`（默认 `480`）、动态设备表、BS.1770 `4×` 纯 Python 真峰值检查、`LOGI` 静态守卫、XAPO 计数器。
- [ ] **`M2.9.2`** 修 `mseek_SetRate` 锚点 + 实测 `MovieMode=0/1/2`；补 `sws_setColorspaceDetails`（`DW8_FMV_COLORSPACE`）+ `build/ffmpeg_x64` 合成彩条 `ΔE2000 < 2.0` + 仿真真解码 `H*.bin`。

#### `M2.10`：`WP-B9` 输入、图元、双马达与 Resize（`P1-24/25/26`, `P2-13`, `NEW-B11`）
- [ ] **`M2.10.1`** 实现触控单层死区直通、`TouchLayoutMath.kt` 圆角避让。
- [ ] **`M2.10.2`** 重排 5 布局图元真值表（`ORIG` 末位）+ 缓存 `128→256` + 同步 `dispatch.c`/`y700_glyphs.c`。
- [ ] **`M2.10.3`** 透传 `pad_idx`/`preset_id` + `RumbleRouter.kt` `CombinedVibration.startParallel`；`trig_z` `last-wins`；`nativeSurfaceResized(w,h)`；登记全部新 `.kt` 入 `run_kotlin_jvm_tests.sh`；全单测与 `check_jni_exports.py` 全绿。

#### `M2.11`：Phase B 权威 prewarm 重采与联合总回归（零物理真机）
- [ ] **`M2.11.1`** 基于最终 `PsoKey v3` + 全量 `.dw8spv` 执行一次权威 prewarm 重建（Wave 1 → `merge_prewarm_caches.py` → Wave 2），全分片 `VUID==0`、`sim_viol==0`、W2 `pso_misses==0`。
- [ ] **`M2.11.2`** 联合运行 `run_acceptance.sh --phase-a` 与 **`--phase-b`**：两份 verdict JSON 均 **`overall_pass == true`**；原生 `S3` 相对 `M1.8`（`phase_b_perf_baseline.json`）`prod+enc <= +3.0%`、`gpu_ms/watts <= +2.0%`；`D-13` 电池 `DRS 2` 配置预测 **`< 7.0 W`**。
- [ ] **`M2.11.3`** 强制跑一次 **`DW8_REGEN_PGO=1`**（默认 `DW8_BOLT_MODE=functions`），产出 Release 与 `debug-repro` 双签名 APK，复核全部 Phase A 静态门禁与修复正则后的 **`SVE/CSSC/MOPS == 0`**，签核放行 Phase C。

---

## 第 15 章：Phase B 熔断开关总表（复用 `dw8_env_overrides.ini` / Intent）

全部开关严格遵守 `DW8_` / `Y700_` 前缀白名单，直接通过既有 `applyEarlyEnvOverrides` → `nativeApplyEnvOverrides` 零重编下发：

| 环境变量 | 默认值 | 熔断 / 切换行为 | 所属里程碑 |
| :--- | :---: | :--- | :---: |
| `DW8_BOLT_MODE` | `functions` | `functions`（安全函数重排）/ `full`（需真实分支 profile）/ `off` | `M2.1` |
| `DW8_SPV_STRICT_OPTIONS` | `1` | `0` 仅调试用；`1` 失配 `options_hash32` 强制拒收并回退 JIT | `M2.2` |
| `DW8_PSO_PARALLEL_THREADS` | `min(8,cores)` | 设为 `1` 立即退回串行预编译 | `M2.4` |
| `DW8_PSO_USER_LEARNED` | `1` | `0` 关闭增量 `user_learned.dw8vk` 追加与重放 | `M2.4` |
| `DW8_PSO_UUID_CHECK` | `1` | `0` 仅调试跳过 `.cache.meta` UUID 校验 | `M2.4` |
| `DW8_KTGL_VERT_PLUS` | `1` | `0` 旁路 `dw8_ktgl_cam_persp_wrapper`，恢复原相机参数 | `M2.5` |
| `DW8_VK_NATIVE_BC` | `1` | `0` 强制回退 CPU BC 软解路径 | `M2.6` |
| `DW8_VK_GAMMA_LUT` | `1` | `0` 跳过超分后 Gamma LUT 查表 | `M2.6` |
| `DW8_VK_RT_SNAPSHOT` | `1` | `0` 回退旧 `dummy_white_tex`（排查 TBDR 带宽） | `M2.6` |
| `DW8_PACER_MODE` | `auto` | `auto` / `anchored` / `legacy` / `mailbox`（`Vsync=0`） | `M2.7` |
| `DW8_FRAME_STEP_GOV` | `0` | **`D-17` 默认关**；设为 `1` 开启 `0x00AB9A90` 动态步进切换 | `M2.7` |
| `DW8_LEVEL_RECLAIM` | `1` | `0` 关闭自动关卡切换 `MADV_DONTNEED` 回收 | `M2.8` |
| `DW8_TRIM_MEMORY` | `1` | `0` 忽略 Android `onTrimMemory` 回收触发 | `M2.8` |
| `DW8_AUDIO_QUANTUM` | `0` (`480`) | **`D-16` 默认 `480`**；设为 `192` 可 A/B 测试低延迟回调 | `M2.9` |
| `DW8_FMV_COLORSPACE` | `auto` | **`D-15`**：`auto`（元数据否则 `601`）/ `601` / `709` | `M2.9` |
| `DW8_TOUCH_SINGLE_DEADZONE` | `1` | `0` 恢复 C 层径向死区叠加（对比手感用） | `M2.10` |
| `DW8_RUMBLE_DUAL_MOTOR` | `1` | `0` 退回单马达 `max(low, high)` 兼容模式 | `M2.10` |
| `DW8_TRIGGER_MODE` | `last_wins` | `last_wins`（保 Profile 10）/ `cancel`（原 `lt-rt`） | `M2.10` |

---

## 第 16 章：Phase B 退出 DoD 签核总表与向 Phase C / D 交接清单

### 16.1 修订版 Phase B 退出硬门禁（替代总方案 v2.2 §10 原表述）

| 序号 | 退出门禁项（取代原失效口径） | 量化验收标准（100% 零物理真机） |
| :---: | :--- | :--- |
| **1** | **Phase A 回归常绿** | `run_acceptance.sh --phase-a` **`32/32 PASS`**（无任何回退） |
| **2** | **分块重编译与 BOLT 诚实化** *(取代 `<=75 TU`)* | `<= 3 MB/TU` 装箱、`25,901/25,901` 归一化哈希全等、墙钟提速 **`>= 2.0×`**、`DW8_BOLT_MODE=functions` 执行指令数 `<= prebolt` |
| **3** | **着色器选项与全量语料** | `options_hash32 == 0` 计数 **`== 0`**、`OpTypeFloat16 == 0`、`68` cube PS 零 `RelaxedPrecision`、`LINKDATA0..3 skipped == 0`、`12,137` DLC 已扫、全量 `--spirv-val` `100%` |
| **4** | **PSO 指纹 / 并行 / 覆盖** | UUID 篡改自动重建、`user_learned` 截断容错、VVL 线程安全 `VUID==0`、6 线程预编译 `>= 3.0×`、W2 **`pso_misses == 0`** |
| **5** | **`16:10 Vert+` 与 D3D9 正确性** | 探针夹具就位、单调用点重 lift、解析单测 PASS、静态 `3040×1710` `SSIM >= 0.95`；原生 BC `>= 40 dB` / 内存 `-50%+`、StateBlock 300 次 `0` 失配、Gamma PASS、VVL `VUID==0`、静态参考 `>= 35 dB` |
| **6** | **电源 / 显示 / 节奏 / `D-13`** | `DisplayModePolicy` 必选 `120/60 Hz`（非 `165 Hz`）；`NORMAL` 下 `want_fdm == 0`；节奏 `2×refresh ±0.5 ms`；**`D-13` 电池 `DRS 2` 预测 `< 7.0 W`**；帧步治理器等价测试 PASS |
| **7** | **内存 / VFS / DLC** | ASan/TSan slab PASS；退出后线程/FD 归基线；21-DLC 往返 `21/21`；`g_path_cache >= 98%`；S5 3 次切换 `dontneed_calls>0` 且斜率 `<= 0.5 MiB/次` |
| **8** | **音视频正确性** *(取代 “192/LOGI 删刷屏”)* | `DW8_AUDIO_QUANTUM` 真生效（默认 `480`）；`libSDL2.so` 不含 `"SDL AAudio play"`；BS.1770 `4×` 真峰值 **`<= -1.0 dBTP`**、`clipped==0`；`SetRate` 锚点单测 PASS；合成彩条 `ΔE2000 < 2.0`；仿真日志实解 **`H*.bin`** |
| **9** | **输入 / 图元 / 振感 / Resize** | 触控 `>0.04` 线性 `±1%`；四角 `>=22 px`；5 图元布局一致；双马达 `pad_idx` 零丢包；`last-wins` 兼容 Profile 10；`nativeSurfaceResized` TSan PASS；JVM 单测与 `check_jni_exports.py` 全绿 |
| **10** | **总门禁 / 性能 / 双包签核** | `phase_b_gate_verdict.json` **`overall_pass: true`**；原生 `S3` vs `M1.8` `prod+enc <= +3.0%`、`gpu/watts <= +2.0%`；`DW8_REGEN_PGO=1` + Release/`debug-repro` 双签名 APK + 修复正则 **`SVE/CSSC/MOPS == 0`** |

### 16.2 向 Phase C 与 Phase D（`Gate-HW0`）交接清单

- **交接 Phase C（确定性机器人与 L0–L2 全内容）**：
  1. `S2`/`S4` `nav_warnings`（待 KTGL 文字渲染钩子菜单导航解决，`NAV_FAIL == 0`）；
  2. 10 连战连续运行 RSS 斜率 **`<= 0.5 MiB/场`** 硬门禁（Phase B 仅做 S5 3 次切换预检）；
  3. `DW8_DETERMINISTIC=1` 下 DXVK 1:1 逐帧 **`SSIM >= 0.985` / `PSNR >= 35.0 dB`** 全量回归（含 `P1-11` 2P 分屏、赤壁火水、樊城暴雨）；
  4. `~280` 场景运行采集进一步扩充 `user_learned.dw8vk` 与覆盖率账本。
- **交接 Phase D（`Gate-HW0` 真机实测标定）**：
  1. 音频回调量子 **`480` vs `192`** 真机 underrun、延迟与功耗 A/B；
  2. `preferredDisplayModeId` vs `setFrameRate` 实际优先级、`VK_GOOGLE_display_timing` vs `SwappyVk` 帧节奏 A/B；
  3. **Eco `60 Hz`（`modeId=5`）vs Balanced `120 Hz 2:1`（`modeId=1`）** 真实放电功耗实测；
  4. `AThermal` Headroom 曲线、`BATTERY_PROPERTY_CURRENT_NOW` 符号/单位与旁路供电判定校准；
  5. Adreno 840 上 `vkCreateGraphicsPipelines` 并行预编译 `< 3.0 s` 实测、原生 BC1-5 带宽/画面实测与 `CombinedVibration` 双马达/机身 `aw-haptic-hv` 手感确认。

---

## 第 17 章：待用户确认决策问题清单

请在批准本初稿升格为 v1.0 前确认以下 **11 项**决策：

1. **`D-13`**：是否同意电池放电 Balanced 模式默认采用 **`DRS 2`（`2280×1428` 场景 + `3040×1904` UI，预测 `~6.74 W < 7.0 W`）**，AC-Bypass 保留原生 `3040×1904`？
2. **`D-14`**：是否同意 `16:10 Vert+` 采用 **`L_00515A60` 相机源头 `DIRECT_CALL_WRAPPERS` 挂接（单调用点重 lift）**，不动着色器与 64 B push constant？
3. **`D-15`**：是否同意 `DW8_FMV_COLORSPACE` 默认 `auto`（元数据优先，否则 BT.601），待 Windows 参考帧定案？
4. **`D-16`**：是否同意实现 `DW8_AUDIO_QUANTUM` 支持但默认保持 **`480`** 至 `Gate-HW0` 实测 A/B？
5. **`D-17`**：是否同意 `dw8_frame_step_gov`（`DW8_FRAME_STEP_GOV`）默认设为 **`0`** 至 Phase D 复核？
6. **`D-18`**：是否同意将 `P1-14` “`<=75 TU`” 修订为 **按字节预算装箱 `<= 3 MB/TU`**（约 `70–150` 个均衡 TU）？
7. **Windows PC 原版 `H00000` 参考截帧**：你是否方便在 Windows 原版游戏上截取 1 帧 `H00000` 过场画面（或色卡帧），用于最终拍板 `D-15` BT.601 vs BT.709？
8. **缺失 9 个 Steam DLC AppID 来源**：`316446-8` 与 `316864-9` 对应的 9 个 Steam AppID，是否允许查阅公开 SteamDB 数据库补充入 `steam_dlc_table.{h,c}`？
9. **`16:9` 手动 letterbox 开关优先级**：是否维持在 Stretch（非 Phase B 退出阻断），还是希望提入 Core？
10. **分支合并时机**：进入 Phase B 前，是否先将 `y700-phase-a`（含 Phase A 32/32 签核）合入 `main`，还是直接从 `d5328b9` 开 `y700-phase-b`？
11. **执行人力与并发策略**：按 **单人串行**（Core 最小闭环 `~12–14 周`）还是 **4 泳道多 Agent 并行**（`~6–7 周`）排期推进？

---

## 第 18 章：风险登记册与 `Re-plan` 触发条件

| 风险 ID | 风险描述 | 影响 | 缓解策略 | 触发 `Re-plan` 条件 |
| :---: | :--- | :---: | :--- | :--- |
| **`R-B01`** | `M2.1`/`M2.5` 重 lift 产物与现有 `generated/chunks/` 无法归一化一致（工具链或版本漂移） | 高 | 先跑 `verify_chunk_equivalence.py`；仅重生成 `dw8_chunk_010.c` 时做严格 `git diff` | 出现除目标调用点与 `_ic_*` 编号外的任何语义差异 |
| **`R-B02`** | `L_00515A60` 探针实测发现游戏还存在其他未覆盖的投影构建入口或直接硬编码 `16:9` 矩阵 | 高 | 先做 `S1`–`S5` 探针 + `ctab_upload_matrix` 常量名抓取 | 若有核心场景绕过 `L_00515A60`/`L_00515AF0` → 评估扩展 wrapper 或重审 `80 B` push constant 备选方案 |
| **`R-B03`** | 全量流式着色器提取在 `420 MiB` 大块中命中大量伪魔数，或显著拉高编译/APK 体积 | 中 | 严格 SM3 结构校验 + `spirv-val` 过滤；`manifest.json` 记录 `false_positives_rejected` | 有效着色器数暴增 `>5×` 或 `.dw8spv` 体积致 APK 增量超预期 |
| **`R-B04`** | Lavapipe 与 Adreno 840 的 `vkCreateGraphicsPipelines` 并发线程行为不一致 | 中 | `vk_pso_prewarm.cpp` 每线程私有 `VkPipelineCache`；保留 `DW8_PSO_PARALLEL_THREADS=1` 熔断 | 若 VVL 线程安全层报错或 `Gate-HW0` 真机出现驱动死锁/崩溃 |
| **`R-B05`** | `PsoKey v3` 字段变更引发配方膨胀或旧预热缓存加载异常 | 中 | 递增 schema 版本 + 六维指纹强校验；统一在 `M2.11` 重采 | 若 Vulkan 1.3 `STENCIL_OP` 动态态可用则优先走动态态避免扩 key |
| **`R-B06`** | `0x00AB9A90` 其余写入点（如 `006316A1` 含 `xor ecx,ecx; div ecx` 路径）与治理器假设冲突 | 中 | 默认 `DW8_FRAME_STEP_GOV=0`；实现前逆向核清全部 7 个写入点 | 若确认存在动态除数覆盖风险 → 放弃写入 `0x00AB9A90` 改用纯呈现节流 |
| **`R-B07`** | `Launch.exe` Profile 10 强依赖 `lZ±`，单轴 `last-wins` 在极少数双按场景表现不顺 | 低 | 数字 `btns[10]/[11]` 已独立带迟滞；保留 `DW8_TRIGGER_MODE=cancel` 开关 | 若实测确认客体读取模拟 `lZ` 且双按冲突不可接受 → 同步评估 Profile 改绑按钮 10/11 |
| **`R-B08`** | 扩量语料（`WP-B2b`）中首次出现 `CALL`/`LOOP`/相对寻址 PS，触发 `sm3_ir.cpp` 未覆盖边界 | 中 | `WP-B2a` 预先按保守 FP32 处理 `CALL`/相对寻址并加自测 | 若扩量后出现 `spirv-val` 失败或 `OpTypeFloat16 > 0` |
| **`R-B09`** | `M2.1` ThinLTO 链接时间占比过高，导致总构建提速未达 `2.0×` | 低 | `M2.0` 先采 `-ftime-trace` 明确预处理 vs 链接占比 | 若链接占 `>70%` → 调整硬门禁口径至编译阶段提速并单独优化 ThinLTO 缓存 |

---

*本文档为 **Phase B v0.1 初稿（Draft）**（行号基线：`y700-phase-a` / `HEAD d5328b9`）。本次仅新增本规划文档，未修改任何源码、构建脚本、已有文档或二进制产物。待用户审阅确认第 17 章全部待决策项后，将正式升格为 **v1.0 定版** 并同步回写 [总方案 v2.2](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md) 对应勘误。*
