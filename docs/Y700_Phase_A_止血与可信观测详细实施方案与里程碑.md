# 联想拯救者 Y700 第五代（TB323FU）《真·三国无双 7 with 猛将传》Phase A 止血、本地可观测与数据安全详细实施方案与里程碑（v2.1 工程可落地性深度修订定版）

> [!IMPORTANT]
> **文档状态、基线指纹与验证铁律（v2.1 权威定版）**
> - **文档状态**：Implementation-Ready Specification **v2.1（工程可落地性深度修订定版）**，对齐 **`总体实施方案 v2.2`**（[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md)）。历史快照完整归档于同目录：
>   - v2.0 归档快照：[Y700_Phase_A_止血与可信观测详细实施方案与里程碑_v2.0_归档.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/archive/Y700_Phase_A_止血与可信观测详细实施方案与里程碑_v2.0_归档.md)（`91,541 B`，SHA-256 `4CF5B9DFD42CF0AD0EABDC307AF8654C7385A053821053248FF4786EF83433E6`）
>   - v1.0 归档快照：[Y700_Phase_A_止血与可信观测详细实施方案与里程碑_v1.0_归档.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/archive/Y700_Phase_A_止血与可信观测详细实施方案与里程碑_v1.0_归档.md)（`110,546 B`，SHA-256 `57D2A13DAA47F6A0F40B2839EA4E86756A2447AE1B60D60DCE79C8BD7524FDEF`）
> - **项目定位**：**个人独享旗舰移植工程** —— 仅个人自用、绝不对外分发、不上架应用商店、仅针对唯一目标硬件 **`Lenovo Legion Y700 Gen 5（TB323FU）`** 做商业级稳定性与画音操控品质定制（豁免商店审核、版权法务、多机型适配、云端遥测与 RAR5 在线流式解压）。
> - **目标平台指纹**：`SM8850P`（`ro.board.platform=canoe`，Oryon 2 Prime `CPU 6..7` @ `4.61 GHz` + 6 Perf `CPU 0..5` @ `3.63 GHz`，无小核）、Adreno 840（`0x5143:0x44050A31`, Vulkan `1.4.295`, `driverVersion=0x8034A01F`）、内核可见内存 `10.98 GiB` + ZRAM `12.00 GiB`、Linux `6.12.30-android16`（页大小 `4096 B`）、Android 16 / ZUXOS `2.0.12.088`（`compileSdk=36`, `targetSdk=36`, `minSdk=29`, `ndkVersion=28.2.13676358`）、8.8" `3040×1904` 16:10 面板（`modeId=1` `120.00 Hz` / `modeId=5` `60.00 Hz`，四角圆角 `22 px`）、`aw-haptic-hv` 线性马达、Dolby Atmos（`dap`）、双 USB-C 旁路供电、主测试手柄 **`GameSir X5 Lite`（`0x3537:0x1116`）**。
> - **代码仓与持久证据基线**：Git `HEAD = 88756cb97bc57253c30708f9f34479e60801cd0d` + 工作区 RP6→Y700 未提交变更（v2.0 审计基线 `97` 项，当前实测 `git status --porcelain` **`99`** 项（归档前 `99` 项，含两份新归档后 `101` 项）；`M1.0.0` 第一步即独立提交冻结并打标签 **`y700-phase-a-base`**）。v1.0 中全部临时会话编号已替换为仓内持久证据：
>   - 总方案基线（已同步至 v2.2）：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md)
>   - 真机探测与系统转储：[Y700_DEVICE_AND_DRIVER_PROFILE.md](file:///d:/BaiduNetdiskDownload/wushuang7/y700_tablet_pack/y700_tablet_pack/Y700_DEVICE_AND_DRIVER_PROFILE.md)、[MANIFEST_EXTRA.md](file:///d:/BaiduNetdiskDownload/wushuang7/y700_extra_dump/y700_extra_dump/MANIFEST_EXTRA.md)
>   - 标定仿真工作流与 VCOMP 规范：[y700_wsl2_calibrated_sim_workflow.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/y700_wsl2_calibrated_sim_workflow.md)、[vcomp_openmp_spec.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/vcomp_openmp_spec.md)
>   - 实测标定模型：WSL2 `/home/xx/workspace/y700-sim-kit/device_profile/y700_calibrated_perf_model.json`（Windows 同源路径已核验存在：[y700_calibrated_perf_model.json](file:///D:/BaiduNetdiskDownload/y700_universal_sim_kit_bundle/y700-sim-kit/device_profile/y700_calibrated_perf_model.json)），v2.1 同步镜像入仓 **`tools/sim/models/y700_calibrated_perf_model_v2.json`**（**`model_version: 2`**，4 特征，基于 `2128×1332` 标定，GPU MAPE **`5.3%`** / Watts MAPE **`6.18%`**）。
> - **验证边界（`D-08` 硬锁）**：**Phase A → Phase B → Phase C 全周期 100% 在本地 WSL2 已标定仿真环境闭环**（Host ASan/UBSan/TSan + JVM 单测 + Lavapipe VVL + RTX 4090 `dzn` + ARM64 `qemu-aarch64` 用户态验证 + NDK ARM64 交叉编译与静态门禁；可选使用 API 36 `sw>=600dp` 平板模拟器 AVD 验证 Android 系统行为），**零物理真机依赖**。物理 `TB323FU` 平板仅在 Phase A–C 全部闭环后、于 **`Gate-HW0`（Phase D 入口）** 首次接入。

---

## v2.0 → v2.1 28 项工程审计缺陷闭环对照总表

以下 **28 项** 工程可落地性审计缺陷（`#1`–`#28`，含 `#28a`–`#28e`）已在 v2.1 中全部完成源码级复核、设计闭环与量化门禁绑定，**零遗留、零口头约定**。

| 编号 | 类别 | 原 v2.0 缺陷摘要 | v2.1 权威修订裁决 | 落点章节 | 验证门禁 |
| :---: | :---: | :--- | :--- | :--- | :--- |
| **`#1`** | 硬伤 | `M1.2.5` 在 Phase C 确定性模式前要求动态 `dzn` 帧逐像素对拍，物理不可达 | 拆分为 **`M1.2.5a`** 离线超分黄金测试（固定 `3040×1904` PNG 下采样过 `SPATIAL_CR_CAS`，考核 §5.5 分级 `SSIM/PSNR` 与 `DRS 0` `inf dB`）+ **`M1.2.5b`** 局内 `dzn` 动态切档门禁（`VUID==0`、白像素 `<0.1%`、静态菜单 `\|ΔY\|<2.0/255`、零 NaN/Inf、UI 锁 `3040×1904`、静态暂停 `0->4->0` `PSNR>=45.0 dB`） | 第 5 章 §5.5、第 11 章 | `M1.2.5a` / `M1.2.5b` |
| **`#2`** | 硬伤 | 在 Render Pass 内或 Draw 批内调 `vkCmdFillBuffer` 违反 `VUID-vkCmdFillBuffer-renderpass` 且打断 Adreno TBDR tiling | 严禁 Render Pass 内调 `vkCmdFillBuffer`；改为仅在 `vkCmdBeginRendering` 前/`vkCmdEndRendering` 后写入 `64 KiB` 环缓冲 **16 B 槽位**，并设分级开关 **`DW8_VK_BREADCRUMBS=0/1/2`**（`=2` 叠加 CPU 侧 `dw8_vk_cpu_draw_ring[256]`） | 第 9 章 §9.3、第 11 章 | `M1.6.2` / `M1.6.4`（VVL `VUID==0`） |
| **`#3`** | 硬伤 | `dev_SetTexture` 查 `g_glyph_tags[4096]` 在未命中时加锁扫满 4096 槽，热路径严重退化 | 改为四层极速架构：① `_Atomic g_glyph_tagged_count==0` 早退；② COM 头热缓存行快速过滤（`g_vtbl_texture` + `fmt==21u`）；③ `416 KiB` BSS 无锁直接映射 `g_com_glyph_lut[]`（O(1) `ACQUIRE` 读）；④ 仅区间外查带墓碑的 `g_glyph_overflow[1024]`（严格上限 64 次探测，删除全表扫描） | 第 4 章 §4.3–4.4、第 11 章 | `M1.1.3`（`1,000,000` 次未标记调用 `<5%` / `<3 ns/call` + 墓碑用例） |
| **`#4`** | 硬伤 | 缺少 ARM64 用户态真实寄存器/`x28`/BOLT `.cold` 崩溃符号化闭环验证 | 新增 **`M1.6.4b`**：依托 `tools/android/run_arm64_qemu_test.sh` 在 `qemu-aarch64` 实跑 `-ffixed-x28` 客体 `SIGSEGV`（`x28_is_guest_base=1`）、宿主污染 `--inject-crash=x28_poison`（`x28_is_guest_base=0` 无二次崩溃）及 BOLT 热/`.cold` PC 端到端符号化还原 | 第 9 章 §9.6、第 11 章 | `M1.6.4b`（ARM64 QEMU 三组全绿） |
| **`#5`** | 硬伤 | `-ffixed-x28` 编译隔离靠手工约定，`build_apk.sh:87,182` 与 `PUBLIC` 定义仍会污染非 `x28` 模块，无二进制校验 | 拆分 `ISA_BASE_FLAGS` 与 `ISA_X28_FLAGS`；`DW8_USE_FIXED_X28=1` 降为 `dw8_runtime` `PRIVATE`；非 `x28` 文件头加 `#error` 守卫；新增 **`tools/android/check_x28_abi.py`** 用 `llvm-objdump -d` 静态断言零越权写 `x28` / 零误引 `dw8_x28_base` | 第 9 章 §9.1、第 2 章 §2.2、第 11 章 | `M1.6.1` / `M1.6.4`（`check_x28_abi.py` PASS） |
| **`#6`** | 硬伤 | `SHARD_MIN_PEAK_DRAWS` 在 v2.0 误把 `S5` 从 `800` 降至 `500`，且 `S2/S4=500` 未与 Phase C 文字钩子导航解耦 | 修正为 **`S3 >= 1500`**、**`S5 >= 800`**、**`S1 >= 15`**、**`S6 >= 15`（零提前 `ExitProcess`）**；`S2`/`S4` 在 Phase A 设防退化底线 **`>= 80`** 与目标 **`combat_target_draws = 500`**，`80 <= peak < 500` 记入 **`verdict.nav_warnings`** 诚实披露（Phase C 升级为 `NAV_FAIL == 0` 硬阻断） | 第 8 章 §8.1、第 11 章 | `M1.5.1` / `M1.5.3` / `M1.8.1` |
| **`#7`** | 硬伤 | `build_apk.sh` 与 `build.gradle.kts` 双入口易漂移，且 `debug-repro` HWASan 缺打包与 TBI 兼容规格 | 锁定 **`tools/android/build_apk.sh`** 为唯一权威出包流水线（`build.gradle.kts` 仅作 IDE 同步/索引，由脚本校验一致）；`--variant debug-repro` 关 BOLT、开 HWASan + `android:debuggable="true"` + `libclang_rt.hwasan-aarch64-android.so` + `wrap.sh`（`0755`），写明 TBI 与 32-bit 客体 VA 兼容性 | 第 9 章 §9.4、第 10 章、第 11 章 | `M1.7.1` / `M1.7.2`（打包与符号完整性） |
| **`#8`** | 硬伤 | Surface 租约延迟回收谓词 `entry.gen >= b.surface_gen` 反写；耦合 NDK 难做 Host 单测；`<20 ms` 口径混用 | 修正为仅当 **`b.surface_gen != active_bound_gen`** 时销毁交换链与表面，补齐四态转换表；抽离跨平台 **`runtime/sched/dw8_surface_lease.h/.c`**；区分 Host（`p99 < 2.0 ms`, `max <= 15.0 ms`）与 Phase D 真机（`< 20.0 ms`）双阶段口径 | 第 6 章 §6.1、第 2 章 §2.2、第 11 章 | `M1.3.1` / `M1.3.4`（TSan+ASan 1,000 次） |
| **`#9`** | 设计缺口 | `g_pause_reasons` 缺原子语义，且 `AudioFocus` 5 类事件未逐一定义行为映射 | 改为 `static _Atomic uint32_t g_pause_reasons`（`ACQ_REL` 更新 / `ACQUIRE` 读取）；补全 `LOSS` / `LOSS_TRANSIENT` / `LOSS_TRANSIENT_CAN_DUCK` / `GAIN` / `BECOMING_NOISY` 完整事件→行为映射表，保留 `duck_pos=duck_target=duck_len=720` 显式初始化 | 第 6 章 §6.2、第 11 章 | `M1.3.2` / `M1.3.4`（`host_audio_focus_test`） |
| **`#10`** | 设计缺口 | `dw8_config.ini` 存在 JNI 与 Win32 双写者竞态；可再生缓存留 `.bak` 体积翻倍；`/sdcard` FUSE 目录 `fsync` 报错；无孤儿 `.tmp` 清扫 | 收口至互斥锁保护的 `dw8_config_ini_write_atomic()`（运行期禁启动器覆写）；增加双级策略 **`DW8_ATOMIC_CRITICAL_DATA`** vs **`DW8_ATOMIC_REGENERABLE_CACHE`（免 `.bak` 异步写）**；FUSE `EINVAL/EROFS/EACCES/EBADF` 容错；启动单线程调 `dw8_atomic_cleanup_dir()` | 第 7 章 §7.1–7.2、第 11 章 | `M1.4.1` / `M1.4.2`（免 `.bak`/FUSE/清扫断言） |
| **`#11`** | 设计缺口 | 10 槽存档备份缺去重/去抖/每日上限/运行期回滚互斥与无全盘权限降级策略 | 复合 SHA-256 去重；局内自动存档 **`60 s`** 去抖（退游/暂停/手动立即刷盘）；`daily_snapshots` 上限 **`7` 天**（总 `<= 17` 槽）；`nativeIsGameRunning()==true` 硬锁禁回滚 + `pre_rollback` 快照；无全盘权限降级 `getExternalFilesDir("backups/saves")` 并黄条告警 | 第 7 章 §7.3–7.4、第 2 章 §2.2、第 11 章 | `M1.4.2`（去重/去抖/7 天上限/回滚互斥） |
| **`#12`** | 设计缺口 | `8 MiB` 环形日志缺记录帧头与半截记录容错，`hitches.jsonl` 存在渲染线程同步写盘风险 | 定义 **20 B 记录帧头** `{rec_len, state_flag(0=RESERVED/1=COMMITTED), seq_no, ts_mono_ns, payload_crc32c}`（解析器跳过半截记录标 `[truncated_record]`）；渲染线程无锁写 `dw8_hitch_event_t[256]` 环，后台线程每 `250 ms` 批量刷盘（未知温度写 `-1`） | 第 9 章 §9.2、第 2 章 §2.2、第 11 章 | `M1.6.1` / `M1.6.4`（截断容错+无同步写盘） |
| **`#13`** | 设计缺口 | `ApplicationExitInfo` 缺 API 30 守卫与去重，未解析 API 31+ 二进制 Protobuf Tombstone | 加 `SDK_INT >= Build.VERSION_CODES.R` 守卫（兼容 `minSdk=29`）+ `last_handled_exit_ts` 去重；`symbolize_crash.py` 内置零依赖纯 Python Protobuf wire-format Tombstone 解析器与文本 `crash_<ts>.txt` 解析器 | 第 9 章 §9.4–9.5、第 11 章 | `M1.6.2` / `M1.6.3` / `M1.6.4` |
| **`#14`** | 设计缺口 | `sigaltstack` 无单帧预算且可能覆盖第三方线程栈；看门狗写死 `SIGRTMIN+3`；豁免位与链式交还协议不完整 | `dw8_crash_handler.c` 强制 `-Wframe-larger-than=4096`；第三方线程复用 Bionic 默认 `sigaltstack`；看门狗调 **`dw8_watchdog_signum()`** 运行时取 `SIGRTMIN + 2`（校验 `<= SIGRTMAX`）；定义 **7 类豁免位掩码**；明确 `old_act[sig]` / `SIG_DFL + tgkill` 交还协议 | 第 9 章 §9.1–9.2、第 11 章 | `M1.6.1` / `M1.6.4`（编译帧上限+看门狗测试） |
| **`#15`** | 设计缺口 | 未锁定 DWARF-4（BOLT 兼容性风险），缺少 `profdata/fdata` 重采与匹配率门禁 | 显式锁定 **`-gdwarf-4 -gline-tables-only -fno-omit-frame-pointer`**；`M1.8.2` 强制跑一次 **`DW8_REGEN_PGO=1`** 并由 `build_apk.sh` 校验 `llvm-bolt` profile 匹配率；明确 `217 MB` chunk 构建时间/未剥离体积预算与剥离后 `.so` 零膨胀 | 第 9 章 §9.5、第 11 章 | `M1.6.3` / `M1.8.2` |
| **`#16`** | 设计缺口 | 全文档缺少性能与功耗不退化的量化回归红线 | `M1.0.3` 冻结修正解析器后的基线 **`tests/fixtures/phase_a_perf_baseline.json`**；`M1.8.1` 硬断言开启全套可观测性与侧表后，`S3` 宿主 `prod_cpu + enc_cpu` 退化 **`<= +3.0%`**，标定预测 `pred_y700_gpu_ms` 与 `pred_y700_watts` 退化 **`<= +2.0%`** | 第 3 章 §3.2、第 11 章 | `M1.0.3` / `M1.8.1` |
| **`#17`** | 设计缺口 | DRS 动态切档缺缓存描述符失效、尺寸复位与温控防抖迟滞 | 如实写明 `vk_adreno_core.cpp:2434-2448, 2711-2727` 已通过 `flush_enc_worker + vkDeviceWaitIdle + flush_deferred_destroys` 排空；补齐 `drs_changed` 失效旧描述符与重置 `depth_copy_w/h`、正常温控强制 **`>= 120` 帧（`2.0 s`）** 冷却迟滞与 `DW8_WD_EXEMPT_DRS_RESIZE` | 第 5 章 §5.3、第 11 章 | `M1.2.3` / `M1.2.4` |
| **`#18`** | 设计缺口 | 状态探针缺指针安全性校验、无 5 状态精确定量判定式、缺 `--state-script` 形式化语法 | 封装 **`dw8_probe_safe_rd32(va, &out)`**（校验 `[DW8_IMAGE_BASE, DW8_HEAP_END - 4]`、4 字节对齐与已提交区间）；给出 `BOOT_FMV`、`MENU_2D`、`LOADING_OR_PREP`、`WORLD_3D_ACTIVE`（`150..999 draws`）、`COMBAT_PEAK`（`>=1000 draws`）精确表达式及完整 EBNF、动作枚举与语法错 `exit(2)` | 第 8 章 §8.3、第 11 章 | `M1.5.2` / `M1.5.3` |
| **`#19`** | 设计缺口 | `dw8_telemetry.c:29,50-93` 遇 sysfs `EACCES` 读 `0.0f` 卡死 `NORMAL`，责任归属模糊 | 不打乱既有 50 个 GAP 编号：将 `telemetry_source = {SIM, SYSFS, ANDROID_API, DEGRADED}` 诚实降级（`EACCES` 仅报一次、`hitches.jsonl` 不可用写 `-1`、未知温控不伪装 `NORMAL`）+ 基础 `BatteryManager` 温度/供电推送纳入 Phase A **`WP-A6`（`GAP-P0-09`）**；完整 NDK `AThermal` `dlsym` 与旁路电流校准归入 Phase B **`GAP-P1-12`** | 第 9 章 §9.3（同步总体方案 v2.2 §2.1/§2.2/§9.3） | `M1.6.2` / `M1.6.4` |
| **`#20`** | 设计缺口 | `MainActivity.kt` 遗漏 `:111` 另一处 `16:10 Hor+` 文案且无静态防回归门禁 | 同时修正 `MainActivity.kt:111` 与 `:1930` 为 `16:10 视口（待 Vert+）`，并在 `build_apk.sh` 增加 `grep -rn "Hor+" android/app/src/main/java/` 零命中静态门禁 | 第 5 章 §5.3、第 11 章 | `M1.2.3` / `M1.7.2` |
| **`#21`** | 设计缺口 | `llvm-nm` JNI 符号门禁写死“25 个”（现已 26 个，新增后约 30 个） | 废除固定数字，新增 **`tools/android/check_jni_exports.py`** 动态扫描 `android/app/src/main/java/**/*.kt` 全部 `external fun` 并与 `llvm-nm -D libdw8recomp.so` 做 1:1 双向校验 | 第 6 章 §6.4、第 2 章 §2.2、第 11 章 | `M1.3.4` |
| **`#22`** | 设计缺口 | Kotlin 业务逻辑缺乏零真机单元测试方案 | 新增宿主机纯 JVM 单测入口 **`tools/android/run_kotlin_jvm_tests.sh`**（直测 `AtomicFileUtil.kt`、`SaveBackupManager.kt`、`AudioFocusController.kt` 状态机）；明确 `D-08` 仅禁物理 `TB323FU`，可选 API 36 `sw>=600dp` AVD 验证系统豁免与退出原因 | 第 6 章 §6.4、第 2 章 §2.2、第 11 章 | `M1.3.4` |
| **`#23`** | 工程管理 | 工作区 `97/99` 项未提交 RP6→Y700 迁移基线未冻结，后续改动难回滚/难审计 | 新增 **`M1.0.0`**：第一步独立提交当前工作区 RP6→Y700 迁移基线并打标签 **`y700-phase-a-base`**，后续 `WP-A1..A7` 逐包独立 commit | 第 11 章 §11.3 | `M1.0.0`（`git tag -l y700-phase-a-base`） |
| **`#24`** | 工程管理 | 测试参考日志、v2 模型与外部 `y700-sim-kit` 最小改动滞留仓外，缺乏版本化与可复现性 | 迁入脱敏真实 Wave 1/2 参考日志至 **`tests/fixtures/phase_a_logs/`**（附 `SHA256SUMS`）；镜像 v2 模型至 **`tools/sim/models/y700_calibrated_perf_model_v2.json`**；导出最小改动补丁 **`tools/sim/patches/y700_sim_kit_phase_a.patch`** + 清单 JSON | 第 2 章 §2.2、第 3 章 §3.2、第 8 章 §8.4、第 11 章 | `M1.0.1` / `M1.0.2` / `M1.5.3` |
| **`#25`** | 工程管理 | Phase A 各项单测与静态门禁分散，未接入既有 `tests/acceptance/` 持续回归入口 | 新增 **`tools/sim/run_phase_a_all_gates.py`** 并接入 **`tests/acceptance/run_acceptance.sh --phase-a`** 与 **`run_y700_calibrated_sim.sh --mode gates`**，统一输出机器可读 **`phase_a_gate_verdict.json`**，在 Phase B–E 持续回归 | 第 2 章 §2.3、第 11 章 | `M1.8.1`（`--phase-a` exit `0` + verdict JSON） |
| **`#26`** | 工程管理 | `~2 周` 估算过于乐观，未明确 `M1.1/M1.2 → M1.5` 依赖原因及热文件并行防冲突合并顺序 | 单人全职调整为 **`~3.5–4.5 周`**（多 Agent 并行流水线 **`~2.5–3 周`**）；明确 **`M1.0 → M1.6 → M1.8`** 为主关键路径与 `M1.1/M1.2 → M1.5` 原因；列出模块化拆文件清单与 **`M1.0 → M1.7 → M1.1/M1.4 → M1.3 → M1.2 → M1.6 → M1.5 → M1.8`** 合并顺序 | 第 11 章 §11.1 & §11.3 | 里程碑依赖与 PR/commit 合并核验 |
| **`#27`** | 工程管理 | 熔断开关表遗漏租约/音频/原子写/备份/崩溃/看门狗/环形日志，且缺 Android 下发机制 | 补齐全部模块熔断开关（18 项），并明确 Android 端通过 **`<internalDataDir>/dw8_docs/dw8_env_overrides.ini`**（JNI 初始化前 `setenv`）及调试 Intent **`--es dw8_env`** 下发 | 第 11 章 §11.2 | 熔断开关解析单测 + Android 端覆写冒烟 |
| **`#28`** | 工程管理 | 跨章节细节漂移：`a` 崩溃注入参数名不一、`b` 文档版本号未对齐总方案 v2.2、`c` `M1.1.3` 漏 VVL、`d` 缺证书指纹仓内模板与初始化脚本、`e` 缺 `Gate-HW0` 旧 debug 包防丢档规程 | **`#28a`** 统一 `--inject-crash=segv\|abrt\|hang\|x28_poison`（兼容 `abort` 别名）；**`#28b`** 页眉升 **v2.1** 对齐 **总体方案 v2.2**；**`#28c`** `M1.1.3` 补 Lavapipe `VUID==0`；**`#28d`** 新增 `tools/android/expected_signing_cert_sha256.txt` + `init_personal_keystore.sh`；**`#28e`** 补 `Gate-HW0` 旧 `debug.keystore` 包迁移防丢档规程 | 页眉、第 4/9/10/11 章（同步总体方案 v2.2） | 各对应子项 `M1.1.3` / `M1.6.4` / `M1.7.1-2` |

---

## 第 1 章：全局决策定版基线（`D-01`–`D-12`）与全周期路线图重排

本章对齐总方案 **v2.2** 与 `2026-12-27` 源码级工程审计结论，完整锁定全部 12 项全局决策（`D-01`–`D-12`），保留 v2.0 对 `D-02`（比例公式与黑边方向）、`D-04`（刷新率双路径）、`D-05`（永久个人证书与外部备份）、`D-06`（分级画质阈值）及 `D-09`–`D-12` 的权威定版，并同步融入 v2.1 工程可落地性契约。

### 1.1 已锁定全局决策基线表（`D-01`–`D-12`）

| 决策编号 | 决策议题 | 定版结论与量化规格 | 对 Phase A（v2.1）的直接约束与落地项 |
| :---: | :--- | :--- | :--- |
| **`D-01`** | **47 个 `H*.bin` HD FMV（`5.20 GiB`）** | **Option B（全量 `25.37 GiB` 资产）**：必须含 `DW8/RES/` 全部 **47 个 `H*.bin`**（`H00000..H00047`，无 `H00035.bin`，共 `5,582,332,871 B`）与全部 **4 个 `.dpk`**（`12,240,948,416 B`）。严禁回退 SD 动画。 | `DW8_Canonical/` 与 `tools/sim/check_dw8_assets.py` 已存在；Phase A 补齐 `y700_parallel_runner.py` 强制预检接入、仓内补丁导出（`#24`）与单测。 |
| **`D-02`** | **默认屏幕比例策略** *(v2.0 核心纠偏)* | **默认 `16:10 Vert+`**：`16:10`（`1.59664`）窄于 `16:9`（`1.77778`），**保持 `m[0]` 不变，将 `m[5] *= 0.89811`**（上下视野 **`+11.35%`**），并按 D3D9 行向量约定同步缩放 `InvViewProj`（或经扩展 push constant 下发 `ndc_scale`）。**`16:9` 模式为 `3040×1710` 上下各 `97 px` letterbox**，无横向黑边。 | Phase A 在 `WP-A2` 仅固化 3D/2D UI 视口裁剪分离，并同步修正 **`MainActivity.kt:111` 与 `:1930` 两处**（`#20`）文案为 **`16:10 视口（待 Vert+）`**，同时在 `build_apk.sh` 增 `Hor+` 零命中静态门禁；真 `Vert+` 在 Phase B（`GAP-P1-05`）激活并须先抓帧验证 DW8 上传独立 `Proj` 还是预乘 `ViewProj`/`WVP`。 |
| **`D-03`** | **阴影分辨率双档策略** | 电池放电默认 **`2048×2048`** + 旋转泊松 PCF；AC-Bypass 插电自动升档 **`4096×4096`**（均 `D24S8`）。 | Phase A 仅保证阴影附件在 DRS `0..4` 切换与 `depth_copy_img` 重建（含 `#17` 描述符失效与 `>=120` 帧迟滞防抖）时不崩溃、`VUID == 0`。 |
| **`D-04`** | **刷新率与插帧双路径** | **Eco 档**请求 **`modeId=5` 原生 `60.00 Hz`**（降低一半显示扫描功耗）；**Balanced / Bypass 档**使用 **`modeId=1` `120.00 Hz 2:1`** 锁 `60 FPS`；`120 FPS` 相机插帧仅 AC-Bypass 可选开启。 | Phase A 保持 `60 FPS` 节拍口径不变，并在 `M1.0.3` 评估 `3040×1904` 标定预测 **`7.60 W > 7.0 W`** 时，明确把 Eco `60 Hz` / DRS 作为后续降耗备选手段。 |
| **`D-05`** | **永久个人签名与存档时光机** | 统一版本号 **`1.0.0-y700`**；锁定永久唯一 **`~/.dw8_y700_personal.jks`**（`DW8_KEYSTORE_PATH`），缺失即硬失败，**严禁回退 `debug.keystore`**；启用 **`/sdcard/DW8_Backups/saves/` 10 槽 SHA-256 滚动备份**（+ 上限 7 天 `daily_snapshots`）。 | Phase A 在 **`WP-A7`（`M1.7`）** 落地 `init_personal_keystore.sh`、`expected_signing_cert_sha256.txt`、`build_apk.sh` 唯一出包流水线与 `Gate-HW0` 旧 `debug.keystore` 迁移防丢档规程（`#7`/`#28d`/`#28e`）；在 **`WP-A4`（`M1.4`）** 落地去重/60s 去抖/7 天上限/运行期硬锁回滚备份（`#11`）。 |
| **`D-06`** | **桌面 DXVK 预言机与分级画质阈值** | 保留 `DW8_ENABLE_DXVK_NATIVE` 作 **1:1 确定性 Oracle（`SSIM >= 0.985` / `PSNR >= 35.0 dB`）**；**废止**对 DRS `1..4` 空间超分套用固定 `35 dB` 的错误指标，改用 **§5.5 分级阈值表**（`DRS 4` 为 `SSIM >= 0.85` / `PSNR >= 24.5 dB`）。已核验过期文件 `pso_manifest_0x06803003.dw8vk` **已不存在**。 | Phase A `WP-A2` 按 **`M1.2.5a` 离线黄金测试 + `M1.2.5b` 动态切档门禁**（`#1`）执行回归；`M1.0.1` 复核 `pso_manifest_0x06803003.dw8vk` 零残留。 |
| **`D-07`** | **主测试手柄与双域振感** | 锁定 **`GameSir X5 Lite`（`0x3537:0x1116`）** + 触控 + Xbox/DualSense，区分外设与机身 `aw-haptic-hv` 双震动域。 | Phase A 在 `WP-A3` 固化硬件档案常量、霍尔摇杆默认死区桩与双 USB-C 旁路供电拓扑说明。 |
| **`D-08`** | **仿真先行与真机介入闸门** | **Phase A → Phase B → Phase C 全部 100% 在本地 WSL2 已标定仿真环境验收，`Gate-HW0`（Phase D 入口）才首次接入物理 `TB323FU`**（仅禁物理真机，允许可选使用 API 36 `sw>=600dp` 平板模拟器 AVD 验证系统豁免与退出原因，`#22`）。 | Phase A 全部里程碑 **`M1.0`–`M1.8`** 必须具备 100% 确定性零物理真机 DoD，绝不出现“待真机验证”阻塞项。 |
| **`D-09`** | **资产存取路径与权限** | 保留 `MANAGE_EXTERNAL_STORAGE` 直读 `/sdcard/DW8`（或 TF 卡），**豁免**压缩 RAR5 在线解压与 SAF FD 虚拟挂载。 | Phase A 不引入 RAR5 流式解压或 SAF FUSE 封装；但 `WP-A4` 备份模块须处理无全盘权限时降级 `getExternalFilesDir("backups/saves")` 并黄条告警（`#11`），且 `fsync_parent_dir` 须容错 `/sdcard` FUSE 常见 `EINVAL/EROFS/EACCES/EBADF`（`#10`）。 |
| **`D-10`** | **纯本地全链路可观测性** | 不搭云端 Crashpad/Sentry；**100% 本地取证**（`-ffixed-x28` 安全信号捕获、`8 MiB` `mmap` 20B 帧头日志、看门狗 `SIGRTMIN+2`、异步 `hitches.jsonl`、纯 Vulkan 1.0 Pass 边界 `vkCmdFillBuffer` 面包屑、`dw8_telemetry.c` `EACCES` 诚实降级、`ApplicationExitInfo`+Protobuf 解析、`-gdwarf-4` BOLT `build-id` 归档、`symbolize_crash.py`、一键诊断 ZIP、`build_apk.sh --variant debug-repro` HWASan）。 | Phase A 新增 **`WP-A6`（第 9 章 / `M1.6`）** 全量落地（含 `check_x28_abi.py` 静态门禁与 `M1.6.4b` ARM64 `qemu-aarch64` 用户态验证，`#2/#4/#5/#7/#12/#13/#14/#15/#19/#28a`）。 |
| **`D-11`** | **免手动测试策略** | Phase A 落地遥测硬门禁、Wave 隔离、`dw8_probe_safe_rd32` 状态探针 MVP（`GAP-P0-06a`）与 `--state-script` 完整 EBNF；Phase C 落地确定性机器人、`~280` 场景 DSL 与每晚 HTML 报告；Phase D 跑 ADB L3 无人值守套件。 | Phase A `WP-A5`（`M1.5`）完成可信遥测、`S5>=800`、`S2/S4` `nav_warnings` 解耦（`#6`）与安全状态探针 EBNF 基座（`#18`）。 |
| **`D-12`** | **超越原版增强默认值** | 改变原版上限/AI/高功耗的特性（`1.25×/1.5×` 兵力、`lod_scale`、HDR10 `750 nits`、`120 FPS` 插帧）**默认关闭，局内抽屉可选开启**。 | Phase A 保持全部增强开关默认关闭，确保基线最稳、最忠实原版。 |

### 1.2 全周期路线图重排（`D-08`：A → B → C 全仿真闭环 → `Gate-HW0` → D → E）

```mermaid
flowchart LR
    PA["Phase A v2.1: 止血 / 本地可观测 / 数据安全<br/>(100% 仿真 + Host + QEMU + NDK, M1.0..M1.8,<br/>单人 ~3.5-4.5 周 / 多 Agent ~2.5-3 周)"]
    PB["Phase B: Vert+ / 全量着色器 / 音视频 / 操控<br/>(100% WSL2 仿真 + VVL + dzn)"]
    PC["Phase C: 确定性机器人 & L0–L2 全内容<br/>(WSL2 6路并行 ~280 场景, NAV_FAIL==0)"]
    HW0["Gate-HW0: 首次接入 TB323FU 真机标定<br/>(含旧 debug.keystore 包迁移防丢档)"]
    PD["Phase D: 真机 ADB L3 无人验收 & 30m 热浸泡"]
    PE["Phase E: 实测驱动优化 & 可选超越增强<br/>(HW PGO / BOLT / Tile / FDM)"]

    PA --> PB --> PC --> HW0 --> PD --> PE
```

**`Gate-HW0`（Phase D 入口）前置放行条件**：
1. Phase A v2.1 里程碑 `M1.0`–`M1.8` 全部签核（含 `phase_a_gate_verdict.json` 全绿、性能/功耗退化 `<= +3.0% / +2.0%` 与 `DW8_REGEN_PGO=1` 重采完成），**`GAP-P0-01`–`GAP-P0-09`** 与 **`GAP-P2-08/14/15`** 全部清零。
2. Phase B（`16:10 Vert+`、全量 `LINKDATA/DPK` 着色器与 `options_hash32`、`pipelineCacheUUID` 校验、完整 NDK `AThermal` 与电流校准、音视频/操控修复、`cg_cluster <= 75` TU）与 Phase C（确定性回放、DXVK 1:1 `SSIM >= 0.985` / `PSNR >= 35.0 dB`、Wave 2 `pso_misses == 0`、`~280` 场景 `NAV_FAIL == 0`、L2 VVL `VUID == 0`）全部仿真通过。
3. 永久个人证书 `~/.dw8_y700_personal.jks` 已生成并离线备份（匹配仓内 `tools/android/expected_signing_cert_sha256.txt`），`build/symbols/<build-id>/` 符号归档完整，`check_arm64_isa.sh`、`check_x28_abi.py`、`check_jni_exports.py`、`aapt2 dump xmltree` 游戏豁免门禁、`apksigner` 证书指纹门禁及 `tests/acceptance/run_acceptance.sh --phase-a` 全部通过；若真机已装有旧 `debug.keystore` 包，必须先按第 10 章 **`Gate-HW0` 迁移防丢档规程**（`#28e`）SAF 导出并校验 SHA-256 后再卸载重装。

---

## 第 2 章：Phase A 止血与可信观测总览、文件改动边界矩阵与「零真机依赖」验证原则

Phase A v2.1 由七大工程工作包（**`WP-A1`–`WP-A7`**）组成，完整覆盖总方案 **v2.2** 分配给 Phase A 的全部 **`GAP-P0-01..09`** 与 **`GAP-P2-08/14/15`**，并明确纳入 **`dw8_telemetry.c` sysfs `EACCES` 诚实降级（`#19`）** 与 **28 项工程审计缺陷闭环**。

### 2.1 工作包与缺陷编号映射总表

| 工作包 | 覆盖缺陷 / 决策 / 审计项 | 核心工程目标 | 核心验证方式（100% 零物理真机） |
| :--- | :--- | :--- | :--- |
| **前置与对齐（`M1.0`）** | `D-01`、`D-06`、`y700-sim-kit` v2、`#16`/`#23`/`#24` | **`M1.0.0` 提交冻结当前工作区并打标签 `y700-phase-a-base`**；仓内固化 `tests/fixtures/phase_a_logs/`、`tools/sim/models/`、`tools/sim/patches/`；核验 `model_version: 2`（`5.3% / 6.18%` MAPE）、登记 `3040×1904` **`7.60 W`** 预算风险、修复 `y700_preload.c` NULL 守卫与 `y700_parallel_runner.py` 预检接入、复核过期 `.dw8vk` 已清；冻结 **`tests/fixtures/phase_a_perf_baseline.json`** | `git tag`、`check_dw8_assets.py`、`test_y700_preload_coexist`、`test_phase_a_gates.py` |
| **`WP-A1`（第 4 章）** | `GAP-P0-01`、`#3`/`#28c` | 将 `glyph_spr` 移出 D3D9 32B 头 `+0x1C`，改为 **4 层 O(1) 无锁直接映射架构**（`g_glyph_tagged_count==0` 早退 + COM 头快速过滤 + `416 KiB` `g_com_glyph_lut` + 有界 64 次墓碑溢出表 `g_glyph_overflow[1024]`），加固全部 23 处引用与 `g_vtbl_texture` 双重守卫 | `smoke_test` `test_d3d9_com_header_no_glyph_collision()`（5/5 + 溢出墓碑 + `1M` 未标记 `<5%` / `<3 ns/call` 微基准 + ASan/UBSan）+ **Lavapipe `VUID == 0`** |
| **`WP-A2`（第 5 章）** | `GAP-P0-02`、`RC-03`、`RC-07`、`D-02`、`D-06`、`#1`/`#17`/`#20` | 统一 `resolve_scene_to_composite` 双路径、剥离错误深度附件与 1-RT SGSR2（封存 `rt_count=0`）、上线纯 FP32 `SPATIAL_CR_CAS`；补齐 DRS 切档失效旧描述符/重置 `depth_copy_w/h`、`>=120` 帧冷却迟滞与 `DW8_WD_EXEMPT_DRS_RESIZE`；同步修改 **`MainActivity.kt:111` 与 `:1930`**（去 `Hor+`）并加静态零命中门禁 | Lavapipe VVL (`VUID==0`) + **`M1.2.5a`** 离线超分黄金测试（§5.5 分级表）+ **`M1.2.5b`** 局内 `dzn` 动态切档门禁 |
| **`WP-A3`（第 6 章）** | `GAP-P0-03`、`GAP-P0-04`、`GAP-P0-08`、`D-07`、`#8`/`#9`/`#21`/`#22` | `WP-A3a` 跨平台 **`dw8_surface_lease.h/.c`** 引用计数租约（修正 `b.surface_gen != active_bound_gen` 谓词、四态表、双阶段 `<20 ms`）；`WP-A3b` `_Atomic g_pause_reasons` 位掩码、5 类 `AudioFocus`/`NOISY` 事件映射表、**`duck_pos=duck_target=duck_len=720`** 与 `-12 dB` 闪避；`WP-A3c` **`android:appCategory="game"` + `resizeableActivity="false"`**；固化 `GameSir X5 Lite` 档案 | Host TSan+ASan `1,000` 次抖动（`p99 < 2.0 ms`, `max <= 15.0 ms`）+ WAV 包络测试 + **`check_jni_exports.py` 动态双向 1:1 校验** + **`run_kotlin_jvm_tests.sh` JVM 单测** + `aapt2 dump xmltree`（可选 AVD） |
| **`WP-A4`（第 7 章）** | `GAP-P0-07`、`GAP-P2-08`、`D-05`、`#10`/`#11` | `atomic_file.h/.c` + `AtomicFileUtil.kt` 五步原子落盘（`CRITICAL_DATA` vs `REGENERABLE_CACHE` **免 `.bak`**）、`dw8_config_ini_write_atomic()` 收口、FUSE `EINVAL/EROFS/EACCES/EBADF` 容错、启动 `dw8_atomic_cleanup_dir()`（覆盖 `vk_adreno_core.cpp:2884`）；**`save_backup.h/.c` + `SaveBackupManager.kt`** 10 槽 SHA-256 去重/60s 去抖/7 天 `daily_snapshots`/运行期硬锁回滚/`pre_rollback`/权限降级 | Host 1..5 步故障注入 + `SIGKILL` + 8 线程并发风暴 + 去重/去抖/7 天上限/孤儿清扫/FUSE 容错/免 `.bak`/回滚互斥单测 |
| **`WP-A5`（第 8 章）** | `GAP-P0-05`、`GAP-P0-06a`、`GAP-P2-15`、`#6`/`#18`/`#24` | 修复 `audit_sim_quality.py` 剩余漏洞（`premature_exit`/`d3d9_stats_seen`/`mpix_3d`/假 MAPE `2.35/2.42`/`:832` 错注释/`SHARD_MIN_PEAK_DRAWS`: `S3>=1500, S5>=800, S1/S6>=15, S2/S4>=80+nav_warnings`）；对齐 `13/41` 与 `verdict`；落地 `S3b`、**`dw8_probe_safe_rd32`**、5 状态定量式与 `--state-script` 完整 EBNF（移除 `dinput8_shim.c:1180` 提前返回） | `tools/sim/test_phase_a_gates.py` 仓内夹具回放（`342` misses / `208` prewarm）与变异/EBNF 单测 |
| **`WP-A6`（第 9 章）** | **`GAP-P0-09`**、`D-10`、`#2`/`#4`/`#5`/`#12`/`#13`/`#14`/`#15`/`#19`/`#28a` | `dw8_crash_handler.c`（无 `-ffixed-x28`、`-Wframe-larger-than=4096`、`#error` 守卫、第三方线程复用 Bionic `sigaltstack`、`libsigchain` 交还）+ **`check_x28_abi.py`**；**`dw8_ring_log.h/.c`** `8 MiB` 20B 帧头+CRC32C；看门狗 **`dw8_watchdog_signum()`（`SIGRTMIN+2`）** + 7 类豁免位；异步 `hitches.jsonl`；**仅 Pass 边界** `vkCmdFillBuffer` 16B 面包屑（`DW8_VK_BREADCRUMBS=0/1/2`）；`dw8_telemetry.c` `EACCES` 诚实降级；`ApplicationExitInfo` API 30 守卫+去重+纯 Python Protobuf 解析；`DiagnosticsExporter.kt`；**`-gdwarf-4 -gline-tables-only -fno-omit-frame-pointer`** + BOLT `--update-debug-sections` + `build-id` 归档 + `symbolize_crash.py` | `--inject-crash=segv\|abrt\|hang\|x28_poison` + `SIGKILL` 环形日志截断容错 + 端到端 `symbolize_crash.py` + `check_x28_abi.py` + `llvm-readelf -n` + **`M1.6.4b` `qemu-aarch64` 三组 ARM64 用户态验证** + Pass 边界 VVL `VUID==0` |
| **`WP-A7`（第 10 章）** | **`GAP-P2-14`**、`D-05`、`#7`/`#20`/`#28d`/`#28e` | 锁定 **`build_apk.sh` 为唯一权威出包流水线**（支持 **`--variant debug-repro`** HWASan + `wrap.sh` `0755`）；强制 `~/.dw8_y700_personal.jks`（缺失即硬失败）+ **`init_personal_keystore.sh`** + **`expected_signing_cert_sha256.txt`**；统一 `1.0.0-y700`；移除 FFmpeg `--cpu=armv8.2-a`；默认切 `DW8_Canonical`；增 `Hor+` 零命中门禁；建立 **`Gate-HW0` 旧 `debug.keystore` 迁移防丢档规程** | 缺证书构建必失败 + `apksigner` SHA-256 指纹校验 + `check_arm64_isa.sh` + `Hor+` 零命中 + `--variant debug-repro` 打包与符号校验 |

### 2.2 严格文件改动边界矩阵（Modify / New / Already-Done / Read-Only）

下表已按 `2026-12-27` 实盘代码与 **Phase A v2.1 全部 28 项工程审计修订** 完整更新：列明全部新增模块化源文件、静态门禁脚本、仓内夹具/模型/补丁目录，以及严格禁止改动的只读资产。

| 分类 | 文件 / 目录路径 | 状态 | 改动职责与精确约束 |
| :--- | :--- | :--- | :--- |
| **修改** | [d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c) | 允许 | `WP-A1` **四层 O(1) 无锁直接映射侧表**（`g_glyph_tagged_count`、`g_com_glyph_lut[]`、`g_glyph_overflow[1024]` 墓碑上限 64 探测，`#3`）、全部 **23 处** `+0x1C` 审计改造与 `g_sc.epoch` 失效；`dw8_d3d9_get_last_frame_draws()` **已存在于 `:477-479`（勿重复新增）** |
| **修改** | [smoke_test.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/smoke_test.c) | 允许 | `WP-A1` 新增 `test_d3d9_com_header_no_glyph_collision()`（5 组 + 溢出墓碑 + `1M` 未标记微基准）；同步标注 `:1249,:1259` 过时 `hor_plus` 注释待 Phase B 更新 |
| **修改** | [sm3_spv_emit.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.h)、[sm3_spv_emit.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.cpp) | 允许 | `WP-A2` 新增纯 FP32 `DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS = 14`，保留 `10`/`11` 枚举占位给 Phase E 双 RT SGSR2 |
| **修改** | [vk_adreno_backend.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_backend.h)、[vk_adreno_internal.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_internal.h) | 允许 | `WP-A2` `drs_level`、DRS 迟滞计数、`TextureObj`（`:458`）加 `depth_copy_w`/`h`；`WP-A3a` 加 `surface_gen`/`surface_win_lease`；`WP-A6` 加 Pass 边界 `vkCmdFillBuffer` 16B 面包屑环缓冲与 `dw8_vk_cpu_draw_ring[256]` |
| **修改** | [vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp) | 允许 | `WP-A2` `drs_changed`/温控/5 档表/失效旧描述符与重置 `depth_copy_w/h`/`>=120` 帧冷却迟滞（`#17`）；`WP-A3a` 租约与 `b.surface_gen != active_bound_gen` 销毁守卫（`#8`）；`WP-A4` 缓存原子写（含漏项 `:2884`，**免 `.bak`**，`#10`）；`WP-A6` `VK_EXT_device_fault` 探测入 `candidate_exts` |
| **修改** | [vk_adreno_ops.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp) | 允许 | `WP-A2` 统一双路径、去深度附件、`depth_format=UNDEFINED`、`composite_touched_this_frame=1`、`active_depth_target` UI 守卫、封存 `get_or_build_sgsr2_pso`（`:1017-1029` `rt_count=0`）；`WP-A3a` 锁外租约；`WP-A6` **仅 Pass 边界** `vkCmdFillBuffer` 面包屑（`#2`）与无锁写 `dw8_hitch_event_t[256]`（`#12`） |
| **修改** | [jni_bridge.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp) | 允许 | `WP-A3a` 接入 `dw8_surface_lease` API、音频锁外调用与去重（`:1167` & `:1174`）；`WP-A3b` `nativeSetAudioFocusState`；`WP-A4` `:920-962` 路由至 `dw8_config_ini_write_atomic()`（`#10`）+ 异步备份触发 + `nativeIsGameRunning()`；`WP-A6` 注册 `sigaltstack` / 崩溃处理器 / 诊断包打包 JNI / 读取 `dw8_env_overrides.ini`（`#27`）；`#5` 维持无 `-ffixed-x28` |
| **修改** | [faudio_backend.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.h)、[faudio_backend.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.c) | 允许 | `WP-A3b` **`_Atomic uint32_t g_pause_reasons`** 位掩码（`#9`）、**`duck_pos = duck_target = duck_len`（`720`）显式初始化**与 15 ms `-12 dB` 余弦闪避 |
| **修改** | [AndroidManifest.xml](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/AndroidManifest.xml) | 允许 | `WP-A3c`（`GAP-P0-08`）：`<application>` 增 `android:appCategory="game"`；`<activity>` 显式声明 `android:resizeableActivity="false"` |
| **修改** | [MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt) | 允许 | `WP-A2` **`:111` 与 `:1930` 两处**诚实文案（去 `Hor+`，`#20`）；`WP-A3b` 委托 `AudioFocusController.kt` + `noisyResumeBanner`；`WP-A4` 委托 `AtomicFileUtil.kt` / `SaveBackupManager.kt`（`:466/:501/:510/:2216/:2247`）；`WP-A6` 委托 `DiagnosticsExporter.kt`、`ApplicationExitInfo`（`SDK_INT>=R` + 去重，`#13`）、`dw8_env_overrides.ini` / `--es dw8_env`（`#27`）；`D-07` X5 Lite 常量 |
| **修改** | [TouchControlConfig.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/TouchControlConfig.kt) | 允许 | `WP-A4` `save()`（`:346-357`）接入 `AtomicFileUtil.writeAtomic()`（`CRITICAL_DATA`）与 `.bak` 回退 |
| **修改** | [kernel32_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/kernel32_shim.c)、[misc_win32_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/misc_win32_shim.c)、[steam_api_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/steam_api_shim.c) | 允许 | `WP-A4` / `GAP-P2-08` 接入 `atomic_file` 与 `.bak` 自愈恢复、`misc_win32_shim.c:266` 统一路由 `dw8_config_ini_write_atomic()`（`#10`）、存档落盘后镜像 `save_backup`（`#11`） |
| **修改** | [dw8_telemetry.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/sched/dw8_telemetry.c) | 允许 | `WP-A6`（`#19`）新增 `telemetry_source = {SIM, SYSFS, ANDROID_API, DEGRADED}` 诚实降级（sysfs `EACCES` 仅报一次警告、未知温度置 `-1`、未知温控不伪装 `NORMAL`）+ 接收基础 `BatteryManager` 温度/供电状态 |
| **修改** | [mem.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/core/mem.h)、[mem.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/core/mem.c) | 允许 | `WP-A5`（`#18`）提供只读已提交区间查询（如 `dw8_mem_is_committed(va, size)`），供 `dw8_probe_safe_rd32()` 安全校验防探针自身 `SIGSEGV` |
| **修改** | [dshow_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/video/dshow_shim.c)、[vcomp_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vcomp/vcomp_shim.c)、[dinput8_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/input/dinput8_shim.c) | 允许 | `WP-A5` 导出 `dw8_dshow_is_playing()`（遍历 `g_graphs[]` `:242`）、`[vcomp] KTGL:` + `DW8_KTGL_FORCE_OMP=1`；**放宽 `dinput8_shim.c:1180` 提前返回守卫**并实现 `dw8_probe_safe_rd32` + `--state-script` 完整 EBNF 解析（`#18`） |
| **修改** | [main.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/main.c) | 允许 | `WP-A5` 修复 `:214` 硬编码 `mpix_3d = 3040*1904/1e6`（改为实际 DRS 3D RT 尺寸）；`WP-A6` 新增 **`--inject-crash=segv\|abrt\|hang\|x28_poison`**（兼容 `abort` 别名，`#28a`）；`WP-A4` 启动调 `dw8_atomic_cleanup_dir()`（`#10`） |
| **修改** | [CMakeLists.txt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/CMakeLists.txt)、[CMakeLists.txt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt)、[m1_sources.cmake](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/cmake/m1_sources.cmake)、[build.gradle.kts](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/build.gradle.kts)、[build_apk.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh)、[build_android_arm64.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_android_arm64.sh)、[build_ffmpeg_arm64.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_ffmpeg_arm64.sh)、[run_arm64_qemu_test.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/run_arm64_qemu_test.sh) | 允许 | 注册 `dw8_surface_lease.c`/`atomic_file.c`/`save_backup.c`/`dw8_ring_log.c`/`dw8_crash_handler.c`；**拆分 `ISA_BASE_FLAGS`/`ISA_X28_FLAGS`（`#5`）**、`DW8_USE_FIXED_X28=1` 降为 `dw8_runtime` `PRIVATE`、`-Wframe-larger-than=4096`（`#14`）；补 `-Wl,--build-id=sha1`、**`-gdwarf-4 -gline-tables-only -fno-omit-frame-pointer`（`#15`）**、BOLT `--update-debug-sections` + profile 匹配率校验、`DW8_REGEN_PGO=1`、pre-strip `build/symbols/<build-id>/`；`build_apk.sh` 唯一出包流水线 + **`--variant debug-repro`**（HWASan+`wrap.sh`，`#7`）；接入 `check_x28_abi.py`、`check_jni_exports.py`、`Hor+` 零命中、`expected_signing_cert_sha256.txt`、统一 `1.0.0-y700`、去 FFmpeg `--cpu=armv8.2-a`、默认切 `DW8_Canonical` |
| **修改** | [audit_sim_quality.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/audit_sim_quality.py)、[run_y700_parallel_matrix.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_parallel_matrix.py)、[run_y700_calibrated_sim.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh)、[run_acceptance.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tests/acceptance/run_acceptance.sh) | 允许 | `WP-A5` 修复 `premature_exit`/`d3d9_stats_seen`/`mpix_3d`/假 MAPE `2.35/2.42`/`:832` 错注释/`SHARD_MIN_PEAK_DRAWS`（`S5>=800`, `S2/S4>=80+nav_warnings`，`#6`）、`13/41`、`verdict`、Wave 2 worker 参数、Wave 1 PNG；`#25` `run_acceptance.sh --phase-a` 与 `run_y700_calibrated_sim.sh --mode gates` 接入 `run_phase_a_all_gates.py` |
| **修改（解冻）** | `y700-sim-kit/profiles/dw8_y700_matrix.json`、`y700-sim-kit/tools/y700_compare_and_calibrate.py`、`y700-sim-kit/tools/y700_parallel_runner.py`、`y700-sim-kit/src/y700_preload.c` | 允许（最小范围+导出仓内补丁） | 最小修改导出为 **`tools/sim/patches/y700_sim_kit_phase_a.patch`** + 清单 JSON（`#24`）：`matrix.json` 补齐预热双波次 env/`S3b`/`--state-script`；`compare_and_calibrate.py` 保留正则组 `8..11`；`parallel_runner.py` 强调 `check_dw8_assets.py`；`y700_preload.c` 仅补 NULL 守卫（`:1100,1117,1145,1164,1183,1221`） |
| **已存在/复核** | [check_dw8_assets.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/check_dw8_assets.py)、`DW8_Canonical/` | 只验证 | **已建成**（90 行，`run_y700_parallel_matrix.py:1007-1011` 与 `run_y700_calibrated_sim.sh:81-83` 已调用）；仅纳入 `test_phase_a_gates.py` 回归 |
| **新建（C/C++）** | `runtime/sched/dw8_surface_lease.h/.c`、`runtime/win32/atomic_file.h/.c`、`runtime/win32/save_backup.h/.c`、`runtime/debug/dw8_ring_log.h/.c`、`runtime/debug/dw8_crash_handler.h/.c` | 新增 | `WP-A3a` 跨平台租约（`#8`）；`WP-A4` 五步原子写与双策略（`#10`）、10 槽备份时光机（`#11`）；`WP-A6` `8 MiB` 20B 帧头环形日志（`#12`）、`-ffixed-x28` 安全崩溃与看门狗（`#5/#14`） |
| **新建（Kotlin）** | `android/app/src/main/java/com/dw8recomp/AtomicFileUtil.kt`、`SaveBackupManager.kt`、`AudioFocusController.kt`、`DiagnosticsExporter.kt` | 新增 | 模块化抽离 `MainActivity.kt` 热文件（`#26`）并直接支撑纯宿主机 JVM 单元测试（`#22`） |
| **新建（工具/脚本）** | `tools/debug/symbolize_crash.py`、`tools/android/check_x28_abi.py`、`tools/android/check_jni_exports.py`、`tools/android/run_kotlin_jvm_tests.sh`、`tools/android/init_personal_keystore.sh`、`tools/android/expected_signing_cert_sha256.txt`、`tools/sim/run_phase_a_all_gates.py`、`tools/sim/test_phase_a_gates.py` | 新增 | Protobuf+文本符号化（`#13`）、x28 ABI 静态门禁（`#5`）、动态 JNI 校验（`#21`）、Kotlin JVM 单测（`#22`）、永久签名初始化与指纹锁（`#28d`）、统一 Phase A 门禁总入口（`#25`）与离线回归单测 |
| **新建（测试）** | `tests/host_surface_lease_test.cpp`、`tests/host_audio_focus_test.c`、`tests/host_atomic_file_test.c`、`tests/host_crash_observability_test.c` | 新增 | 100% 零物理真机确定性单元测试、故障注入与 Sanitizers 压测 |
| **新建（夹具/模型/补丁）** | `tests/fixtures/phase_a_logs/`（含 `SHA256SUMS`）、`tests/fixtures/phase_a_perf_baseline.json`、`tools/sim/models/y700_calibrated_perf_model_v2.json`、`tools/sim/patches/y700_sim_kit_phase_a.patch` + 清单 JSON | 新增 | 仓内版本化脱敏参考日志、性能/功耗基线（`#16`）、v2 模型镜像与 `y700-sim-kit` 受控补丁（`#24`） |
| **禁止改动** | `generated/chunks/*.c`（只读）、`shaders_v1.dw8spv`（格式不变）、`y700_glyphs.c`（哈希表不变） | **严禁** | 客机反编译产物与现有 SPV 格式（magic `0x56505338`）保持只读 |
| **P1 延后** | [archive_vfs.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/archive_vfs.c) | 延后 | `:1976` `rename` 缺 `fsync_parent_dir` 记录为后续 P1 跟踪项 |

### 2.3 「零真机依赖」验证原则与统一回归入口（Five-Pillar Sim-Only Matrix + `#25`）

1. **内存、并发、性能微基准与崩溃自证（Host Sanitizers + JVM）**：`WP-A1`/`WP-A3a`/`WP-A4`/`WP-A6` 在宿主机通过 `-fsanitize=address,undefined`、`-fsanitize=thread`、`1M` 次未标记 `dev_SetTexture` 微基准（`#3`）及 `--inject-crash=segv|abrt|hang|x28_poison` 达成 `0 UAF / 0 data race / 0 lock-order inversion / 0 leak` 与精确符号化还原；Kotlin 核心状态机通过 **`tools/android/run_kotlin_jvm_tests.sh`** 宿主机 JVM 单测（`#22`）。
2. **Vulkan 规范与同步正确性（Lavapipe VVL）**：`WP-A1`（`#28c`）、`WP-A2` 与 `WP-A6` Pass 边界 `vkCmdFillBuffer` 面包屑在 WSL2 Lavapipe + `VK_LAYER_KHRONOS_validation`（含 sync validation）上遍历 `DW8_VK_ASYNC_ENC=1/0`，达成 `vuid_errors == 0`、`sim_violations == 0`。
3. **图像质量离线黄金与动态切档回归（RTX 4090 `dzn`）**：**严格先过 Lavapipe VVL 再跑 `dzn`**，执行 **`M1.2.5a`** 离线超分黄金测试（§5.5 分级 `SSIM/PSNR` 与 `DRS 0` `inf dB`）与 **`M1.2.5b`** 局内动态切档门禁（`#1`）。
4. **ARM64 用户态真实寄存器与 BOLT 符号化（QEMU aarch64）**：`M1.6.4b` 依托 `tools/android/run_arm64_qemu_test.sh` 在 `qemu-aarch64` 实跑 `-ffixed-x28` 客体 `SIGSEGV`、`x28_poison` 与 BOLT 热/`.cold` PC 符号化（`#4`）。
5. **Android ABI、豁免、签名与符号归档（NDK Static Gates）**：唯一权威入口 `tools/android/build_apk.sh` 一次执行 `check_arm64_isa.sh`、**`check_x28_abi.py`（`#5`）**、**`check_jni_exports.py`（`#21`）**、`Hor+` 零命中扫描（`#20`）、`aapt2 dump xmltree` 游戏豁免、`llvm-readelf -n` `NT_GNU_BUILD_ID` 存活、`llvm-symbolizer` 热/冷符号冒烟、`apksigner` 匹配 `expected_signing_cert_sha256.txt`（`#28d`）及 `--variant debug-repro` HWASan 打包完整性检查（`#7`）。

**统一门禁总入口（`#25`）**：新增 **`tools/sim/run_phase_a_all_gates.py`**，串联上述全部自动化检查并输出机器可读 **`phase_a_gate_verdict.json`**，同时接入两个现有常驻入口以便在 Phase B–E 持续做回归门禁：
- **`tests/acceptance/run_acceptance.sh --phase-a`**（在既有 `--stage0 | --gate1` 旁新增 `--phase-a` 分支，调用 `run_phase_a_all_gates.py` 并按其退出码阻断）；
- **`tools/sim/run_y700_calibrated_sim.sh --mode gates`**（在既有 `y700_sim_selftest` / `audit_sim_quality.py --self-test` / `y700_twin_selftest` 后追加 `run_phase_a_all_gates.py --sim-only`）。

---

## 第 3 章：统一仿真套件 `~/workspace/y700-sim-kit` 实时状态（`2026-12-27`）、v2 标定模型与 `25.37 GiB` 资产门禁

本章已按 `2026-12-27` 实盘核验全面刷新，清除 v1.0 中已经修复的陈旧风险项，精准校准源码行号，聚焦真实剩余漏洞、仓内版本化方案（`#24`）、性能基线冻结（`#16`）与 **`3040×1904` 功耗超标预警**。

### 3.1 `2026-12-27` 已修复 / 已建成清单（从 TODO 移除，勿重复开发）

1. **`y700-sim-kit/src/y700_preload.c` 并发锁与防递归**：`g_vk_wrap_mtx` 已保护 `g_real_gipa`、`g_real_enum_dev_exts`、`g_real_create_dev`、`g_real_get_props*`、`g_real_gdpa`、`g_real_alloc_mem`、`g_real_free_mem`，含 `if (!g_real_gipa)`（`:1221-1228`）与自递归检查（`:903-1055`）。
2. **`y700-sim-kit/src/y700_sim.c:1005-1035` TB323FU 温控陷阱**：已完整具备 `tz59=40`、`tz74=3994`、`tz76=477`、`tz62/68/71/80/82/84=0`、`tz56/58=105000`、`tz98=64767`、`24..27=30100`、`36..46=29400`。
3. **双份 allowlist 风险在 Host/WSL2 已消除**：[CMakeLists.txt:46-66](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/CMakeLists.txt#L46-L66) 检出 kit 时定义 `DW8_USE_Y700_SIM_KIT=1` 并链接 `liby700_sim.a`；Android 端仅编译 `runtime/sim/y700_sim.c` 无 `liby700_preload.so`。（仅当 Host 回退内置 `y700_sim.c` 且强设 `LD_PRELOAD` 时才可能复现。）
4. **`tools/sim/check_dw8_assets.py`**：已存在（90 行），且已接入 [run_y700_parallel_matrix.py:1007-1011](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_parallel_matrix.py#L1007-L1011)（v2.0 误标 `:1098-1105`）与 [run_y700_calibrated_sim.sh:81-83](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh#L81-L83)。
5. **遥测正则与假常量回退清除**：[audit_sim_quality.py:508](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/audit_sim_quality.py#L508)（`RE_VK_FRAME` 等）至 `:699` 已匹配 `RE_VK_FRAME` / `RE_HOST_METRICS` / `RE_VCOMP_STATS` / `RE_TD_DONT_CARE` / `RE_DRAM_SAVED` 并移除 `40.85 MB/f` 假回退（缺失时返 `None`）；`y700_compare_and_calibrate.py:290-297` `RE_DW8_VK` 已含可选组 `8..11`。
6. **`dw8_y700_matrix.json` 基础路径与波次隔离**：`default_game_dir` 已指向 `/home/xx/workspace/DW8_Canonical`，已含 `DW8_AUDIO_DUMP_WAV` 与多抓帧点；[run_y700_parallel_matrix.py:1204-1231](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_parallel_matrix.py#L1204-L1231)（v2.0 标 `:1172-1208`）已镜像至独立 `wave1_cold/`、`wave2_warm/`、`fast/`。
7. **`dw8_d3d9_get_last_frame_draws()`**：已存在于 [d3d9_shim.c:477-479](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L477-L479)。
8. **`pso_manifest_0x06803003.dw8vk`**：全仓扫描已不存在（仅存现行 `build/android_arm64/prewarm/pso_manifest_0x8034A01F.dw8vk`）。
9. **Windows 侧 `y700-sim-kit` 源文件核验存在**：[y700_calibrated_perf_model.json](file:///D:/BaiduNetdiskDownload/y700_universal_sim_kit_bundle/y700-sim-kit/device_profile/y700_calibrated_perf_model.json) 已核验在位（`151` 行，`model_version: 2`）。

### 3.2 `y700_calibrated_perf_model.json` v2 权威参数、仓内版本化（`#24`）与 **`3040×1904` 功耗预警**

| 字段 | 实时值（`model_version: 2`） | 旧文档陈旧错误值（严禁再用） |
| :--- | :--- | :--- |
| **标定参考分辨率** | **`2128×1332`（`2.834 MPix`）** | `1520×952` |
| **GPU 回归特征（4 维）** | `["1.0", "mpix_3d", "fdraws_k", "active_ib_k"]`<br/>权重 `[1.5, 1.55137, 0.67301, 1.08302]` | 3 特征 v1 |
| **功耗回归特征（4 维）** | `["1.0", "mpix_3d", "fdraws_k", "pred_gpu_ms"]`<br/>权重 `[1.75, 0.25, 0.57301, 0.31361]` | 3 特征 v1 |
| **CPU 换算系数** | `k_prod_cpu_host_to_y700 = 0.9712`, `k_enc_cpu_host_to_y700 = 0.9471` | 旧常数 |
| **模型实测精度（vs 旧模型）** | **GPU MAPE `5.3%`（max `13.97%`），Watts MAPE `6.18%`（max `9.12%`）**<br/>（旧模型：`54.68% / 42.22%`） | `5.61% / 10.85%`（`52.79% / 41.06%`）及 `audit_sim_quality.py:792-793` 假回退 `2.35% / 2.42%` |

> [!CAUTION]
> **原生 `3040×1904` 功耗预算预警（关键工程发现）**：实测 JSON 中 `dw8_3040x1904_sanity`（`1070 draws, 823 IB, 5.788 MPix`）预测值为 **`12.09 ms / 7.60 W`**，**超出 `< 7.0 W` 持续整机功耗红线 `+0.60 W`（`+8.6%`）**！因此后续 Phase B–E 必须结合 **Eco 档 `modeId=5` 原生 `60 Hz`、DRS 空间超分（`0.75×`–`0.85×`）、以及 Phase E 的 Tile Memory / `local_read` / 外圈 `32×32` FDM** 将整机功耗压回 `< 7.0 W` 以内。

**外部套件版本化与性能不退化基线（`#24`、`#16`）**：
- **仓内夹具**：脱敏真实 Wave 1/2 参考日志（含 `342` 次 `pso_misses` 与 `208` prewarm）迁入 **`tests/fixtures/phase_a_logs/`** 并生成 **`SHA256SUMS`**，彻底解耦 `test_phase_a_gates.py` 对 `/tmp` 或旧 `build/` 的隐式依赖。
- **仓内模型镜像**：将 `y700_calibrated_perf_model.json`（v2）原样镜像至 **`tools/sim/models/y700_calibrated_perf_model_v2.json`**（`load_calibrated_perf_model()` 在外部 kit 缺失时优先回退该受控镜像，绝不使用硬编码 `2.35/2.42` 假 MAPE）。
- **外部套件受控补丁**：将 `y700-sim-kit` 全部最小修改导出为 **`tools/sim/patches/y700_sim_kit_phase_a.patch`** 与清单 JSON（记录目标文件、基线 SHA-256 与补丁 SHA-256），确保换机或重拉上游 kit 可一条命令重放。
- **性能与功耗不退化基线（`#16`）**：`M1.0.3` 修正解析器（修复 `mpix_3d` 与假 MAPE）后，立即冻结基线至 **`tests/fixtures/phase_a_perf_baseline.json`**（记录 `S3` 宿主 `prod_cpu + enc_cpu`、`pred_y700_gpu_ms`、`pred_y700_watts` 与 `active_draws`）；`M1.8.1` 硬断言开启全套可观测性与侧表后：`S3` 宿主 `prod_cpu + enc_cpu` 退化 **`<= +3.0%`**，标定预测 `pred_y700_gpu_ms` 与 `pred_y700_watts` 退化 **`<= +2.0%`**。

### 3.3 实时剩余 Bug 与 `Lavapipe VVL → dzn` 强制执行顺序

**真实未修复清单（Phase A `M1.0` / `M1.5` 必须清零，行号已按最新源码实测校准）**：
1. **[audit_sim_quality.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/audit_sim_quality.py)**：`compute_y700_budget_model()`（`:703`）忽略了 `parse_sim_log()` 已置位的 `premature_exit`（`:699`）与 `d3d9_stats_seen`（`:649`）；**`:711-717`** 函数 docstring 仍写 v1（3 特征与 `52.8%/41.1%`）；**`:792-793`**（v2.0 标 `:789-793`）fallback MAPE 硬编码假值 **`2.35% / 2.42%`**；**`:832`**（v2.0 标 `:818`）`cal_ref_note` 错写 `"1520x952_guest3D->3040x1904_UI"`；**`:783`**（v2.0 标 `:797`）把 swapchain `rt_w*rt_h` 代入 `mpix_3d`（未取 DRS 3D RT）；**`:804-810`**（v2.0 标 `:800-805`）`SHARD_MIN_PEAK_DRAWS`（`S3=1000, S2/S4=300, S5=800`）与第 8 章 v2.1 门禁不一致。
2. **[host_pc/main.c:214](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/main.c#L214)**：硬编码 `mpix_3d = 3040*1904/1e6`，未反映实际 DRS 3D 目标分辨率（注：`:566-575` 为 `main_exit_jb`）。
3. **`y700_preload.c`**：`:1100,1117,1145,1164,1183` 在 `pathname[0] != '/'` 前缺失 `if (!pathname)`；`:1221` 缺失 `symbol` NULL 检查。
4. **`y700_compare_and_calibrate.py:495-506`**：正则已捕获组 `8..11`（`depth_dc`/`dram_saved_mb`/`fdm`/`cpu_only`），但提取逻辑静默丢弃。
5. **`y700_parallel_runner.py`**：未调用 `check_dw8_assets.py`；`dw8_y700_matrix.json` 尚缺 Wave 1→合并→Wave 2 的 `DW8_VK_PREWARM_DIR`/`DW8_VK_SAVE_PREWARM_DIR`、`S3b_XLCombat_ForceOMP1` 与 `--state-script`。
6. **[run_y700_parallel_matrix.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/sim/run_y700_parallel_matrix.py)**：`:13,:62` 仍写 `12/38`（实际 `13/41`）；缺失 `schema_version: "dw8-y700-matrix/v2"` 与统一 `verdict`（含 `nav_warnings`）；**`:1130-1133`**（v2.0 标 `:1145`）Wave 2 调用漏传 `worker_slot`/`total_workers`（参见 `run_heavy_shard` `:427-443`）；**`:1151`**（v2.0 标 `:1159`）仅审计 Wave 2 PNG（`target_results = wave2_results if wave2_results else wave1_results`，跳过 Wave 1）。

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

## 第 4 章：工作包 WP-A1 — D3D9 `+0x1C` 客机对象头碰撞根除与 O(1) 无锁直接查表设计（`GAP-P0-01`）

*(本章全部行号已按当前 [d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c) 精确核验，全部 `+0x1C` 读写点共 **`23` 处**；v2.1 按工程审计项 **#3** 废除 v2.0 每次未命中加锁扫满 4096 槽的 `g_glyph_tags[4096]` 退化方案，升级为 **4 层 O(1) 无锁直接映射查表架构**，并按 **#28c** 在 `M1.1.3` 增补 Lavapipe `VUID == 0` 验证。)*

### 4.1 完整 32 字节客机 COM 对象头布局全表

所有 D3D9 客机对象均由 `alloc_d3d_res`（`:746-767`）分配：清零全部 32 字节，随后写 `+0x18 = 1u`（refcnt）与 `+0x1C = 0xFFFFFFFFu`（类型专用辅助字段初值）。分配器 `dw8_com_alloc`（[mem.c:480-493](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/core/mem.c)）保证对象首地址 **16 字节对齐**，优先落在 `DW8_COM_ARENA_BASE..DW8_COM_ARENA_END`（`0x0E180000u..0x0E800000u`，`6.5 MiB`，[mem.h:33-34](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/core/mem.h#L33-L34)）；仅当 COM 竞技场耗尽时回退至 `dw8_heap_alloc`（`>= DW8_COM_ARENA_END`）。

| `DW8_D3D9_KIND_*` / 虚表与说明 | `+0x00` | `+0x04` | `+0x08` | `+0x0C` | `+0x10` | `+0x14` | `+0x18` | `+0x1C` |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `D3D9` / `DEVICE` | `vtbl` | `0` | `0` | `w` | `h` | `fmt` | `refcnt` | `0xFFFFFFFF`（未用） |
| `SURFACE` (`g_vtbl_surface`) | `vtbl` | `buf` | `bsz` | `w` | `h` | `fmt` | `refcnt` | `parent tex_va`（`tex_GetSurfaceLevel:1512`）；立方体面（`:1693`）为 `0xFFFFFFFF` |
| `TEXTURE` (`g_vtbl_texture`) | `vtbl` | level-0 `buf` | `bsz` | `w` | `h` | `fmt` | `refcnt` | **`glyph_spr`（`-1` 或 `114..160`，严重碰撞源；Phase A 迁出）** |
| `CUBETEXTURE` (`g_vtbl_cubetex`) | `vtbl` | face0/lvl0 `buf` | `bsz` | `edge` | `edge` | `fmt` | `refcnt` | `0xFFFFFFFF`（会被 `UpdateTexture:2767-2768` 盲拷污染） |
| `VOLTEXTURE` (`g_vtbl_voltex`) | `vtbl` | lvl0 `buf` | `bsz` | `w` | `h` | `fmt` | `refcnt` | **`depth`（`:2604`，`depth ∈ [114..160]` 时碰撞）** |
| `VOLUME` (`g_vtbl_volume`) | `vtbl` | lvl0 `buf` | `bsz` | `mw` | `mh` | `fmt` | `refcnt` | **`md`（mip 深度，`:1985`）** |
| `VBUFFER` / `IBUFFER` | `vtbl` | `buf` | `bsz` | `len` | `eff_off` | `eff_sz` | `refcnt` | 锁定 `flags`（`:2108`，解锁重置于 `:2133`） |
| `STATEBLOCK` | `vtbl` | `0` | `0` | `0` | `0` | `0` | `refcnt` | 槽位 `idx+1`（`:3112, :3154`） |
| `QUERY` / `VDECL` / `VSHADER` / `PSHADER` | `vtbl` | `data/0` | `bytes/0` | `bytes/0` | `elem/0` | `type/0` | `refcnt` | `0xFFFFFFFF`（未用） |

*附注*：`dw8_d3d9_alloc_guest_obj` 位于 **`:769-788`**；`cube_GetCubeMapSurface` 位于 **`:1693`**；`dev_Reset` 位于 **`:2489-2494`**；另注意 `vk_reset_surface_singletons`（`:880, :882`）与 `dev_Reset`（`:2499-2502`）存在硬编码 `1920×1200` 回退值，待 Phase B 清理。`is_valid_guest_com_va_c`（`:936-940`）强校验 16B 对齐（`(va & 15u) == 0u`）及 `[DW8_COM_ARENA_BASE, DW8_COM_ARENA_END)` / `[DW8_HEAP_BASE, DW8_HEAP_END)` 双区间。

### 4.2 全部 **23 处** `+0x1C` 读写点审计表（[d3d9_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c)）

| 序号 | 精确行号 | 函数 | 读/写与当前语义 | 风险等级 | Phase A 处置策略 |
| :---: | :--- | :--- | :--- | :---: | :--- |
| 1 | **`:765`** | `alloc_d3d_res` | W `0xFFFFFFFFu`（初始化） | 安全 | 注释更新为 `/* type-specific aux field */` |
| 2 | **`:870`** | `vk_resolve_surface_id` | R `parent` | 中 | **加固**：追加 `rd32(surf_va + 0x00u) == g_vtbl_surface` 守卫 |
| 3 | **`:909`** | `dw8_d3d9_recycle_guest_obj` | W `0xFFFFFFFFu`（回收清零） | 安全 | 在此之前紧随 `d3d9_tex_levels_scrub(guest_va)`（`:902`）调用 `d3d9_glyph_tag_scrub(guest_va)` |
| 4 | **`:1368`** | `surf_UnlockRect` | R `parent` | 安全 | 仅经由 `g_vtbl_surface` 派发 |
| 5 | **`:1388`** | `surf_GetContainer` | R `parent` | 安全 | 仅经由 `g_vtbl_surface` 派发 |
| 6 | **`:1512`** | `tex_GetSurfaceLevel` | W `s+0x1C = self` | 安全 | 目标 `s` 为新建 `g_vtbl_surface` |
| 7 | **`:1604`** | `tex_UnlockRect` | W `spr`（[y700_glyphs.c:61-114](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/y700_glyphs.c#L61-L114)） | **P0 根因(1)** | **迁出 `+0x1C`**：写直接映射 LUT `g_com_glyph_lut`（溢出写 `g_glyph_overflow[1024]`）；`:1571, :1601-1602` 已有 `level > 0u` 提前返回与正确谓词优先级，**补 `rd32(self + 0x00u) == g_vtbl_texture` 守卫** |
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
| 19 | **`:2767`** | `dev_UpdateTexture` | **R 盲读 `src+0x1C`** | **P0 漏洞** | **移除盲拷**：双侧校验 `g_vtbl_texture` 后仅通过 `d3d9_glyph_tag_get/set` 复制 `glyph_spr` |
| 20 | **`:2768`** | `dev_UpdateTexture` | **W 盲写 `dst+0x1C`** | **P0 漏洞** | 同上，并隔离 `2D` 上传路径（`:2757-2781`） |
| 21 | **`:3112`** | `dev_CreateStateBlock` | W `idx+1` | 安全 | 状态块专属 |
| 22 | **`:3154`** | `dev_EndStateBlock` | W `idx+1` | 安全 | 状态块专属 |
| 23 | **`:3191`** | `dev_SetTexture` | **R 盲读 `tex+0x1C`** | **P0 漏洞** | **四层 O(1) 无锁极速查询**：早退 + COM 头快滤 + `g_com_glyph_lut` 直接索引 + 有界溢出墓碑表 |

### 4.3 `dev_SetTexture` 四层 O(1) 无锁直接映射架构与可编译级 C 实现（AUDIT `#3`）

v2.0 的 `g_glyph_tags[4096]` 存在严重热路径退化：每帧数千次未命中 `dev_SetTexture` 都会获取 `g_glyph_tag_mtx` 并退化扫满全部 4096 槽。v2.1 彻底废除全表扫描与主路径加锁，镜像 [mem.h:33-34](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/core/mem.h#L33-L34) 与 `g_tex_levels`（[d3d9_shim.c:1176-1225](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L1176-L1225)）旁路契约，客机 32B COM 头 **零 ABI 变更**，改为 **四层极速架构**：

| 层级 | 判定条件 / 数据结构 | 内存与同步开销 | 典型命中场景 |
| :---: | :--- | :--- | :--- |
| **L1 零开销早退** | `__atomic_load_n(&g_glyph_tagged_count, __ATOMIC_RELAXED) == 0u` | 1 条加载 + 预测跳转（`< 0.5 ns`），**零互斥锁、不碰 COM 头** | 启动期 / 切原版 PC 图标 / 尚未解锁任何 Pack-7 精灵时 |
| **L2 COM 头热缓存行过滤** | `is_valid_guest_com_va_c(tex) && rd32(tex + 0x00u) == g_vtbl_texture && rd32(tex + 0x14u) == 21u` | 复用 `tex` 热缓存行（Pack-7 必为 2D `D3DFMT_A8R8G8B8 = 21`） | 过滤全部非 2D 纹理（`Cube`/`Vol`）与非 `A8R8G8B8` 压缩贴图（DXT1/3/5 等占游戏 90%+） |
| **L3 主路径 O(1) 无锁直接映射** | `DW8_COM_ARENA_BASE..END`（`0x0E180000..0x0E800000`，`6.5 MiB`，16B 对齐）→ `_Atomic uint8_t g_com_glyph_lut[(END - BASE) >> 4]`（**`425,984 B = 416 KiB` BSS**；`0`=未标记，`1..48`=`spr - 113`，实测 [y700_glyphs.c:63-110](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/y700_glyphs.c#L63-L110) 有效 `spr ∈ [114..160]` 映射 `1..47`，`48` 预留） | **1 次无锁 `__atomic_load_n(..., __ATOMIC_ACQUIRE)`**，`O(1)` 恒定延迟，零锁零碰撞 | `99.99%+` 正常分配的客机 `IDirect3DTexture9` |
| **L4 溢出兜底有界墓碑表** | 仅当 `tex >= DW8_COM_ARENA_END` 且 `g_glyph_overflow_count > 0u` 时查 `g_glyph_overflow[1024]`（带 `DW8_GLYPH_OVF_TOMBSTONE = 0xFFFFFFFFu`） | **严格上限 `64` 次线性探测，彻底删除全表扫描**；堆上无溢出标记时连互斥锁都不取 | 极罕见 COM 竞技场耗尽回退 `dw8_heap_alloc` 的纹理 |

```c
/* Insert immediately after g_tex_levels helpers in runtime/d3d9_bridge/d3d9_shim.c (:1176-1225).
 * Requires #include "core/mem.h" for DW8_COM_ARENA_BASE / DW8_COM_ARENA_END. */
#define DW8_COM_GLYPH_LUT_LEN    ((DW8_COM_ARENA_END - DW8_COM_ARENA_BASE) >> 4) /* 425,984 B = 416 KiB BSS */
#define DW8_GLYPH_SPR_MIN        114
#define DW8_GLYPH_SPR_MAX        160
#define DW8_GLYPH_SPR_BIAS       113 /* spr 114..160 -> tag 1..47 (48 reserved; 0 = untagged) */

#define DW8_GLYPH_OVF_CAP        1024u
#define DW8_GLYPH_OVF_MAX_PROBE  64u
#define DW8_GLYPH_OVF_EMPTY      0u
#define DW8_GLYPH_OVF_TOMBSTONE  0xFFFFFFFFu

_Static_assert(((DW8_COM_ARENA_END - DW8_COM_ARENA_BASE) & 15u) == 0u,
               "COM arena size must be 16-byte aligned");
_Static_assert((DW8_GLYPH_OVF_CAP & (DW8_GLYPH_OVF_CAP - 1u)) == 0u,
               "DW8_GLYPH_OVF_CAP must be a power of two");
_Static_assert((DW8_GLYPH_SPR_MAX - DW8_GLYPH_SPR_BIAS) <= 48,
               "Pack-7 glyph tag must fit inside 1..48");

typedef struct {
    uint32_t tex_va; /* 0 = EMPTY, 0xFFFFFFFFu = TOMBSTONE, else guest VA >= DW8_COM_ARENA_END */
    int32_t  spr;    /* -1 when empty/tombstone, else 114..160 */
} dw8_glyph_ovf_entry_t;

static _Atomic uint32_t      g_glyph_tagged_count   = 0u;
static _Atomic uint32_t      g_glyph_overflow_count = 0u;
static _Atomic uint8_t       g_com_glyph_lut[DW8_COM_GLYPH_LUT_LEN];
static pthread_mutex_t       g_glyph_ovf_mtx        = PTHREAD_MUTEX_INITIALIZER;
static dw8_glyph_ovf_entry_t g_glyph_overflow[DW8_GLYPH_OVF_CAP];
static int                   g_glyph_ovf_full_warned = 0;

static inline int d3d9_glyph_in_com_arena(uint32_t tex_va) {
    return (tex_va >= DW8_COM_ARENA_BASE &&
            tex_va <  DW8_COM_ARENA_END  &&
            (tex_va & 15u) == 0u);
}

static inline uint32_t d3d9_glyph_ovf_slot(uint32_t tex_va) {
    return ((tex_va >> 4) * 2654435761u) >> 22; /* 32 - log2(1024) = 22 */
}

static int32_t d3d9_glyph_tag_get(uint32_t tex_va) {
    if (__builtin_expect(tex_va == 0u, 0)) return -1;
    /* L1: zero-cost early exit when no texture is tagged anywhere */
    if (__builtin_expect(__atomic_load_n(&g_glyph_tagged_count, __ATOMIC_RELAXED) == 0u, 1)) {
        return -1;
    }
    /* L3: O(1) lock-free direct-mapped LUT for COM arena (6.5 MiB / 16 B = 416 KiB) */
    if (__builtin_expect(d3d9_glyph_in_com_arena(tex_va), 1)) {
        uint32_t idx = (tex_va - DW8_COM_ARENA_BASE) >> 4;
        uint8_t  tag = __atomic_load_n(&g_com_glyph_lut[idx], __ATOMIC_ACQUIRE);
        return (tag != 0u) ? ((int32_t)tag + DW8_GLYPH_SPR_BIAS) : -1;
    }
    /* L4: heap overflow fallback (tex_va >= DW8_COM_ARENA_END), bounded 64-probe tombstone table */
    if (tex_va < DW8_COM_ARENA_END) return -1;
    if (__builtin_expect(__atomic_load_n(&g_glyph_overflow_count, __ATOMIC_ACQUIRE) == 0u, 1)) {
        return -1;
    }
    int32_t  res   = -1;
    uint32_t start = d3d9_glyph_ovf_slot(tex_va);
    pthread_mutex_lock(&g_glyph_ovf_mtx);
    for (uint32_t i = 0u; i < DW8_GLYPH_OVF_MAX_PROBE; ++i) {
        uint32_t idx = (start + i) & (DW8_GLYPH_OVF_CAP - 1u);
        uint32_t va  = g_glyph_overflow[idx].tex_va;
        if (va == DW8_GLYPH_OVF_EMPTY) break;          /* probe chain ends; guaranteed absent */
        if (va == DW8_GLYPH_OVF_TOMBSTONE) continue;   /* keep probing past deleted slot */
        if (va == tex_va) {
            res = g_glyph_overflow[idx].spr;
            break;
        }
    }
    pthread_mutex_unlock(&g_glyph_ovf_mtx);
    return res;
}

static void d3d9_glyph_tag_scrub(uint32_t tex_va) {
    if (tex_va == 0u) return;
    if (__atomic_load_n(&g_glyph_tagged_count, __ATOMIC_RELAXED) == 0u) return;

    if (d3d9_glyph_in_com_arena(tex_va)) {
        uint32_t idx = (tex_va - DW8_COM_ARENA_BASE) >> 4;
        /* Avoid cache-line write-for-ownership when recycling untagged COM objects */
        if (__atomic_load_n(&g_com_glyph_lut[idx], __ATOMIC_RELAXED) == 0u) return;
        uint8_t prev = __atomic_exchange_n(&g_com_glyph_lut[idx], 0u, __ATOMIC_ACQ_REL);
        if (prev != 0u) {
            __atomic_fetch_sub(&g_glyph_tagged_count, 1u, __ATOMIC_RELAXED);
        }
        return;
    }
    if (tex_va < DW8_COM_ARENA_END) return;
    if (__atomic_load_n(&g_glyph_overflow_count, __ATOMIC_ACQUIRE) == 0u) return;

    uint32_t start = d3d9_glyph_ovf_slot(tex_va);
    pthread_mutex_lock(&g_glyph_ovf_mtx);
    for (uint32_t i = 0u; i < DW8_GLYPH_OVF_MAX_PROBE; ++i) {
        uint32_t idx = (start + i) & (DW8_GLYPH_OVF_CAP - 1u);
        uint32_t va  = g_glyph_overflow[idx].tex_va;
        if (va == DW8_GLYPH_OVF_EMPTY) break;
        if (va == tex_va) {
            g_glyph_overflow[idx].tex_va = DW8_GLYPH_OVF_TOMBSTONE;
            g_glyph_overflow[idx].spr    = -1;
            __atomic_fetch_sub(&g_glyph_overflow_count, 1u, __ATOMIC_RELEASE);
            __atomic_fetch_sub(&g_glyph_tagged_count,   1u, __ATOMIC_RELAXED);
            break;
        }
    }
    pthread_mutex_unlock(&g_glyph_ovf_mtx);
}

static void d3d9_glyph_tag_set(uint32_t tex_va, int32_t spr) {
    if (tex_va == 0u) return;
    if (spr < DW8_GLYPH_SPR_MIN || spr > DW8_GLYPH_SPR_MAX) {
        d3d9_glyph_tag_scrub(tex_va);
        return;
    }
    if (d3d9_glyph_in_com_arena(tex_va)) {
        uint32_t idx  = (tex_va - DW8_COM_ARENA_BASE) >> 4;
        uint8_t  tag  = (uint8_t)(spr - DW8_GLYPH_SPR_BIAS);
        uint8_t  prev = __atomic_exchange_n(&g_com_glyph_lut[idx], tag, __ATOMIC_ACQ_REL);
        if (prev == 0u) {
            __atomic_fetch_add(&g_glyph_tagged_count, 1u, __ATOMIC_RELAXED);
        }
        return;
    }
    if (tex_va < DW8_COM_ARENA_END) return;

    uint32_t start      = d3d9_glyph_ovf_slot(tex_va);
    uint32_t first_tomb = DW8_GLYPH_OVF_CAP;
    pthread_mutex_lock(&g_glyph_ovf_mtx);
    for (uint32_t i = 0u; i < DW8_GLYPH_OVF_MAX_PROBE; ++i) {
        uint32_t idx = (start + i) & (DW8_GLYPH_OVF_CAP - 1u);
        uint32_t va  = g_glyph_overflow[idx].tex_va;
        if (va == tex_va) {
            g_glyph_overflow[idx].spr = spr;
            pthread_mutex_unlock(&g_glyph_ovf_mtx);
            return;
        }
        if (va == DW8_GLYPH_OVF_TOMBSTONE) {
            if (first_tomb == DW8_GLYPH_OVF_CAP) first_tomb = idx;
            continue;
        }
        if (va == DW8_GLYPH_OVF_EMPTY) {
            uint32_t ins = (first_tomb != DW8_GLYPH_OVF_CAP) ? first_tomb : idx;
            g_glyph_overflow[ins].tex_va = tex_va;
            g_glyph_overflow[ins].spr    = spr;
            __atomic_fetch_add(&g_glyph_overflow_count, 1u, __ATOMIC_RELEASE);
            __atomic_fetch_add(&g_glyph_tagged_count,   1u, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_glyph_ovf_mtx);
            return;
        }
    }
    /* Probe window exhausted: reuse first tombstone if found, otherwise warn once (NO full scan) */
    if (first_tomb != DW8_GLYPH_OVF_CAP) {
        g_glyph_overflow[first_tomb].tex_va = tex_va;
        g_glyph_overflow[first_tomb].spr    = spr;
        __atomic_fetch_add(&g_glyph_overflow_count, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_glyph_tagged_count,   1u, __ATOMIC_RELAXED);
    } else if (!g_glyph_ovf_full_warned) {
        g_glyph_ovf_full_warned = 1;
        fprintf(stderr,
                "[d3d9] WARN: g_glyph_overflow[%u] probe window (%u) full; leaving tex=0x%08X untagged\n",
                DW8_GLYPH_OVF_CAP, DW8_GLYPH_OVF_MAX_PROBE, tex_va);
    }
    pthread_mutex_unlock(&g_glyph_ovf_mtx);
}

/* Single-threaded D3D9 shutdown only (do NOT call from dev_Reset). */
static void d3d9_glyph_tag_clear_all(void) {
    for (uint32_t i = 0u; i < DW8_COM_GLYPH_LUT_LEN; ++i) {
        __atomic_store_n(&g_com_glyph_lut[i], 0u, __ATOMIC_RELEASE);
    }
    pthread_mutex_lock(&g_glyph_ovf_mtx);
    memset(g_glyph_overflow, 0, sizeof(g_glyph_overflow));
    g_glyph_ovf_full_warned = 0;
    __atomic_store_n(&g_glyph_overflow_count, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_glyph_tagged_count,   0u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_glyph_ovf_mtx);
}
```

**`dev_SetTexture`（[d3d9_shim.c:3188-3195](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L3188-L3195)）热路径集成**：

```c
static void dev_SetTexture(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), stage = DW8_ARG(c, 1), tex = DW8_ARG(c, 2);
    /* L1: zero-overhead early exit before touching COM header or LUT */
    if (__builtin_expect(__atomic_load_n(&g_glyph_tagged_count, __ATOMIC_RELAXED) != 0u, 0) &&
        is_valid_guest_com_va_c(tex) &&
        /* L2: COM header hot cache-line filter (2D D3DFMT_A8R8G8B8 = 21 only) */
        rd32(tex + 0x00u) == g_vtbl_texture &&
        rd32(tex + 0x14u) == 21u) {
        /* L3/L4: O(1) lock-free COM LUT, or bounded 64-probe overflow tombstone table */
        int32_t spr = d3d9_glyph_tag_get(tex);
        if (__builtin_expect(spr >= DW8_GLYPH_SPR_MIN && spr <= DW8_GLYPH_SPR_MAX, 0)) {
            tex = rp6_glyph_get_or_create_tex(self, tex, spr);
        }
    }
    /* ... 后续状态缓存与后端绑定逻辑保持不变 ... */
}
```

**全部 6 处关键调用点精确改动**：
1. `vk_resolve_surface_id`（`:870`）：增加 `if (is_valid_guest_com_va_c(surf_va) && rd32(surf_va + 0x00u) == g_vtbl_surface)`。
2. `dw8_d3d9_recycle_guest_obj`（`:902, :909`）：紧跟 `d3d9_tex_levels_scrub(guest_va);` 后调用 `d3d9_glyph_tag_scrub(guest_va);`，防止回收槽位将旧精灵标记继承给新分配对象。
3. `tex_UnlockRect`（`:1571, :1601-1604`）：补 `rd32(self + 0x00u) == g_vtbl_texture` 守卫；用 `int32_t old_spr = d3d9_glyph_tag_get(self); d3d9_glyph_tag_set(self, spr);` 替代 `+0x1C` 原子写，若 `old_spr != spr` 则调 `d3d9_sc_scrub_destroyed_obj(self)` 推进 `g_sc.epoch`。
4. `dev_UpdateTexture`（`:2757-2781`）：删除 `:2767-2768` 盲拷，仅在双侧均为 `g_vtbl_texture`（`rd32(src + 0x00u) == g_vtbl_texture && rd32(dst + 0x00u) == g_vtbl_texture`）时执行 `d3d9_glyph_tag_set(dst, d3d9_glyph_tag_get(src))`，否则若 `dst` 为 `g_vtbl_texture` 则清零其标记（`d3d9_glyph_tag_scrub(dst)`），并隔离 2D 上传路径。
5. `dev_SetTexture`（`:3191`）：替换为上方 L1–L4 极速查表序列（严禁再读取 `tex + 0x1Cu`）。
6. **`dev_Reset`（`:2489-2494`）与 `dw8_d3d9_shutdown`（`:4755`）生命周期策略**：`dev_Reset` 期间保留 `g_com_glyph_lut` 与 `g_glyph_overflow` 不清空（托管源 `Texture2D` VA 在 Reset 后仍存活，仅释放 `rp6_glyph_release_cache()` 派生替换纹理）；仅 D3D9 完全退出时在 `dw8_d3d9_shutdown()`（`:4755`）调用 `d3d9_glyph_tag_clear_all()`。溢出表探测窗饱和时单次告警并回退原始纹理，**绝不触发全表扫描、绝不碰撞**。

### 4.4 宿主机单元测试、微基准门禁与 `M1.1.3` Lavapipe 校验（AUDIT `#3`, `#28c`）

在 [smoke_test.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/smoke_test.c) 新增并调用 `test_d3d9_com_header_no_glyph_collision()`，包含 **6 组硬门禁断言 + 溢出墓碑专项用例**：

1. **`VolumeTexture` 边界深度防撞（`depth = 114 / 128 / 160`）**：`GetTexture(0) == voltex` 且 `GetLevelDesc(0).Depth == depth`。
2. **`dev_UpdateTexture` 跨类型防污染**：`UpdateTexture(voltex_128, voltex_64)` 后深度仍为 `64u`；`UpdateTexture(voltex_128, tex2d_32x32)` 不污染 2D 纹理（且不触发 `d3d9_glyph_tag_set` 误标记）。
3. **`CubeTexture` 防污染**：`rd32(cube + 0x1C) == 0xFFFFFFFFu`，`UpdateTexture(voltex_128, cube)` 不篡改。
4. **Pack-7 `Texture2D` 替换与 `g_sc.epoch` 失效**：填充精灵 `#114`（`k_pack7_hashes[0] = 0x4B55E2BB119DF1CEULL`，[y700_glyphs.c:63](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/y700_glyphs.c#L63)）解锁后断言 `rd32(tex2d + 0x1C) == 0xFFFFFFFFu`、`g_glyph_tagged_count == 1u` 且 `GetTexture` 返回替换纹理；清零重新解锁后断言 `g_glyph_tagged_count == 0u`、`GetTexture == tex2d` 且 `g_sc.epoch` 递增。
5. **回收槽位安全复用**：释放已标记 `tex2d` 后分配 `VolumeTexture(depth=128)` 复用槽位，断言 `d3d9_glyph_tag_get(reused) == -1`、`g_glyph_tagged_count == 0u` 且 `GetTexture == reused`。
6. **`dev_SetTexture` 热路径微基准与溢出墓碑路径门禁（AUDIT `#3`）**：
   - **微基准门禁**：在存在已标记精灵（`g_glyph_tagged_count > 0u`，禁用 L1 早退、强制走 L2/L3）的稳态下，连续执行 **`1,000,000` 次未标记 `A8R8G8B8` 2D 纹理 `dev_SetTexture`**：相对零查表基线耗时增幅 **`< 5%`**（折合单次增量 **`< 3 ns/call`**），确保杜绝退化为锁竞争或全表扫描。
   - **溢出墓碑专项用例**：人工构造落于 `tex >= DW8_COM_ARENA_END` 且哈希冲突（强制同一 `d3d9_glyph_ovf_slot`）的测试纹理序列 `T0..T64`：① 插入 `T0, T1, T2` 后 `scrub(T1)` 写入 `DW8_GLYPH_OVF_TOMBSTONE`，断言 `d3d9_glyph_tag_get(T2)` 不断链仍命中；② 插入 `T3` 验证墓碑槽被正确复用且 `g_glyph_overflow_count` 与 `g_glyph_tagged_count` 精确一致；③ 塞满连续 `64` 探测窗后插入第 `65` 个冲突 VA，断言不发生越界/全表扫描、单次告警并返回 `-1`（保持未标记）；④ 回收全部对象后断言 `g_glyph_overflow_count == 0u && g_glyph_tagged_count == 0u`。

> [!IMPORTANT]
> **`M1.1.3` 里程碑验证口径（AUDIT `#28c`）**：除 ASan/UBSan 宿主机运行 `dw8_smoke_test --test d3d9_com_header_no_glyph_collision`（`6/6` + 溢出墓碑全绿、`0` ASan/UBSan 告警）外，**同步增补 WSL2 Lavapipe + `VK_LAYER_KHRONOS_validation` 端到端验证**：覆盖 `tex_UnlockRect` / `dev_UpdateTexture` / `dev_SetTexture` 路径的纹理上传与采样生命周期，硬断言 **`VUID == 0`**。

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
| **Post-resolve 标志** | `composite_touched_this_frame`（[vk_adreno_internal.h:650](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_internal.h#L650)）从不置 `1` | 同左（仅在 `core:2336, 2360` & `ops:2366` 清零） | 双路径及 Blit 回退末尾均置 `scene_rt.layout = SHADER_READ_ONLY_OPTIMAL`、`composite_rt.layout = COLOR_ATTACHMENT_OPTIMAL`（Blit 为 `TRANSFER_DST_OPTIMAL`）、**`b.composite_touched_this_frame = 1;`** |

> [!WARNING]
> **源码审计发现缺陷（`get_or_build_sgsr2_pso` `key.rt_count = 0`）**：[vk_adreno_ops.cpp:1017-1037](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L1017-L1037) 中 `get_or_build_sgsr2_pso` 遗漏设置 `key.rt_count`（留为 **`0`**，对比 `get_or_build_cas_pso:1046` 正确设 `1u`），而 `build_fs_sgsr2_upscale`（[sm3_spv_emit.cpp:2704-2709](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.cpp#L2704-L2709)）声明了 **2 个输出**（`o_shp`/`o_hst`）与 **3 个采样器**（`s_col`/`s_mvd`/`s_hst`）。Phase A 中须将其从 `prewarm_builtin_psos:1916` 摘除并加注释封存（Phase E 重建真双 RT SGSR2 时必须设 `key.rt_count = 2u` 并匹配历史/MV/深度描述符）。

**同步屏障与 UI 深度剥离**：
- `composite_rt` 入口屏障（`vk_adreno_ops.cpp:1083-1087`）扩宽至 `ALL_COMMANDS_BIT / (TRANSFER_READ_BIT | TRANSFER_WRITE_BIT | COLOR_ATTACHMENT_WRITE_BIT)`。
- `active_depth_target(b)`（[vk_adreno_ops.cpp:538-548](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L538-L548)）默认分支前插入 `if (dw8_ktgl_is_ui_pass()) return nullptr;`，阻止 2D UI Pass（`3040×1904`）误挂低分辨率 `scene_depth`。

### 5.2 内置 Resolve 着色器 `key.ps_hash` 防撞表与 `SPATIAL_CR_CAS` FP32 数学

| `key.ps_hash` | 枚举名（[sm3_spv_emit.h:132-147](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.h#L132-L147)） | 精度与布局 | Phase A 状态 |
| :--- | :--- | :--- | :--- |
| `0xBEEF0001ULL` | `DW8_VK_BUILTIN_FS_HEX_DOF_FAST`（`= 9`） | 景深后处理 | 保持现有 |
| `0xBEEF0002ULL` | `DW8_VK_BUILTIN_FS_SGSR2_UPSCALE`（`= 11`） | 遗留 1-RT 错误路径（`rt_count=0` + 白雾） | **永久禁用**（枚举 `10`/`11` 留 Phase E 双 RT SGSR2） |
| `0xBEEF0003ULL` | `DW8_VK_BUILTIN_FS_CAS`（`= 13`） | 1:1 锐化 | `scene == out && cas_sharp > 1e-4f` 启用 |
| **`0xBEEF0004ULL`** | **`DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS`（`= 14`，新增）** | **严格纯 FP32（零 `OpTypeFloat 16`）**、1 RT、1 采样器（`b.default_sampler`: `LINEAR+CLAMP_TO_EDGE+aniso OFF`，[vk_adreno_core.cpp:700-708](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L700-L708)） | **Phase A 默认 DRS `1..4` 路径** |
| `0xBEEF0005ULL` | `DW8_VK_BUILTIN_FS_SGSR_V1_5TAP`（`= 4`） | 含 `RelaxedPrecision` | 独立哈希隔离，禁共用 PSO 缓存 |

**UBO `Set 0, Binding 1`（`3 × vec4 = 48 B`）**：`c0={1/src_w, 1/src_h, src_w, src_h}`、`c1={sharpness=0.15, anti_ring_bias=0, dst_w, dst_h}`、`c2={upscale_enable, 0, 0, 1}`（**`uc[10]=0.0f` 彻底杜绝混白**）。数学流程：5-tap 双线性折叠 Catmull-Rom（十字采样 `sN/sW/sC/sE/sS`）→ `[min,max]` 邻域抗振铃夹紧 → 轻度 CAS（`peak = -1/(8 - 3*uc[4])`）→ 输出 `[0,1]`，`alpha = sC.a`。

### 5.3 `drs_changed` 修复、资源生命周期/描述符失效/迟滞防抖（`#17`）、5 档表与文案门禁（`#20`）

1. **修复中局 DRS 切换失效（[vk_adreno_core.cpp:2143-2152, :2292-2293, :2425-2448, :2702-2727](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L2425-L2448)）**：增加 `b.drs_level`（`0..4`），`drs_changed = (target_level != b.drs_level) || (want_drs != b.telemetry.drs_active)`；用户显式设 `DW8_VK_ENABLE_DRS=0` 时，即使温控 `CRITICAL` 也不得强开 DRS；`b.telemetry.sgsr2_active = 0` 为 Phase A 硬不变量。
2. **DRS 切档资源生命周期排空、描述符失效与迟滞防抖（AUDIT `#17`）**：
   - **现状如实确认**：[vk_adreno_core.cpp:2434-2448](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L2434-L2448) 与 [vk_adreno_core.cpp:2711-2727](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L2711-L2727) 已在 `drs_changed` 重建前执行 `end_rendering_if_active(b)` → `flush_enc_worker(b)` → `vkEndCommandBuffer`（若录制中）→ `vkDeviceWaitIdle(b.device)` → 逐帧 `vkResetCommandPool` + `flush_deferred_destroys(b, b.frames[i])`，在途帧排空路径完备。
   - **补齐缺口①（缓存描述符失效与 `depth_copy_w/h` 重置）**：在 `drs_changed` 排空完成后、`create_render_targets(b)` + `recreate_promoted_offscreen_textures(b)` 之前，必须 **失效全部引用旧 `scene_rt` / `scene_depth` / `depth_copy_view` 的缓存描述符集**（含每帧描述池/缓存键清零与绑定表归位，严禁向新帧复用悬挂 `VkImageView`），并对所有被重建或销毁的深度对象同步清零 **`depth_copy_w = 0u; depth_copy_h = 0u; depth_copy_dirty = 1u; depth_copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;`**（避免 `vk_adreno_internal.h` 中 `depth_copy_img` 保留旧尺寸视图造成采样越界或 VVL 报错）。
   - **补齐缺口②（迟滞防抖与看门狗豁免位）**：正常温控触发的 DRS 切换强制执行 **`>= 120` 帧（`@60 FPS = 2.0 s`）冷却迟滞**，阻止温度临界点每帧抖动反复触发 `vkDeviceWaitIdle`；仅测试参数 `--drs-sweep` 模式可旁路该冷却期。在执行排空与目标重建临界区前后，显式置位/清除看门狗豁免标志 **`DW8_WD_EXEMPT_DRS_RESIZE`**，防止 `vkDeviceWaitIdle` + 目标重建被误判为渲染卡死。
3. **5 档偶数对齐表（基准 `3040×1904`）**：`0`: `3040×1904`（`1.00×`）、`1`: `2584×1618`（`0.85×`）、`2`: `2280×1428`（`0.75×`）、`3`: `2028×1270`（`0.67×`）、`4`: `1520×952`（`0.50×`）；2D UI 全程锁死 `3040×1904`。
4. **`depth_copy_w/h` 防御重建**：在 [vk_adreno_internal.h:458-480](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_internal.h#L458-L480) `TextureObj`（`depth_copy_img` `:477`、`depth_copy_view` `:479`、`depth_copy_layout` `:480`）增加 `uint32_t depth_copy_w = 0; uint32_t depth_copy_h = 0;`，于 `ensure_depth_snapshot_ready`（[vk_adreno_ops.cpp:390-410](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L390-L410)）检测到 `ds.depth_copy_w != ds.width || ds.depth_copy_h != ds.height` 时延迟销毁旧快照并按新尺寸重建。
5. **`MainActivity.kt:111` 与 `:1930` 双处诚实文案修复及构建静态门禁（AUDIT `#20`）**：因 Phase A 尚未启用 `Vert+`（当前 `hor_plus_enabled == 0` 且旧公式实为 `Hor-`），**必须同步修改两处残留的 `16:10 Hor+` 文案**，并在 [build_apk.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh) 增加零命中静态门禁：
   - [MainActivity.kt:111](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt#L111)（`GRAPHICS_PROFILE_LABELS[0]`）：
     - 现文：`"0: Y700 原生 3K 60帧 (3040x1904 · 16:10 Hor+ · 推荐)"`
     - 改为：`"0: Y700 原生 3K 60帧 (3040x1904 · 16:10 视口（待 Vert+） · 推荐)"`
   - [MainActivity.kt:1930](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt#L1930)（`graphicsProfileSummary.text`）：
     - 现文：`"当前参数：3040×1904 原生直出 · 120Hz 2:1 锁 60 FPS · 16:10 Hor+ · 无 DRS/缩放"`
     - 改为：`"当前参数：3040×1904 原生直出 · 120Hz 2:1 锁 60 FPS · 16:10 视口（待 Vert+） · 无 DRS/缩放"`
   - **`tools/android/build_apk.sh` 静态门禁**：打包前执行 `if grep -rn "Hor+" android/app/src/main/java/; then echo "ERROR: stale Hor+ UI text found" >&2; exit 1; fi`，强制 **`0` 命中**。

### 5.4 `16:10 Vert+` Phase B 激活前置提醒（架构对齐）

[vk_adreno_ops.cpp:2616-2625](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L2616-L2625) 仅在 FFP（`bound_vs == 0u`）覆盖 `c0..c3`；SM3.0 绘制全走 [ktgl_hook.cpp:648-660](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/ktgl_hook/ktgl_hook.cpp#L648-L660) → `is_d3d9_persp_16x9`（`:131-183`），该函数要求旋转/平移项全 `0` 且 `cur_pass != UNKNOWN`（`:612-613, :655-656`），**若 DW8 上传 CPU 预乘 `ViewProj`/`WVP` 则会被 100% 静默拒绝**！同时 `dw8_vk_push_constants_t`（[sm3_spv_emit.h:57-72](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/shader_lift/sm3_spv_emit.h#L57-L72)）已满 **64 B**。Phase B 实现 `D-02`（`Vert+`）前，必须先抓帧确认上传矩阵类型，并优先 hook 相机投影构建函数或扩充 push constant（72/80 B）同步处理 `InvViewProj`。

### 5.5 Lavapipe VVL 与 RTX 4090 `dzn` **分级画质阈值门禁及 `M1.2.5a / M1.2.5b` 拆分（AUDIT `#1`）**

1. **Lavapipe + `VK_LAYER_KHRONOS_validation`（WSL2）**：遍历 `DW8_VK_ASYNC_ENC=1` 与 `0` × `DRS 0->1->2->3->4->0` + `thermal_level=3 + ENABLE_DRS=0`（覆盖 `--drs-sweep` 旁路与正常迟滞路径）。硬断言：`vuid_errors == 0`、`sim_violations == 0`、SPIR-V 零 `OpTypeFloat 16`、`resolve` 不增 `depth_dc`、温控下 `drs_active == 0 && sgsr2_active == 0`、`depth_copy_w/h == scene_depth.w/h`、描述符失效后零悬挂视图。
2. **RTX 4090 `dzn` 分级图像质量门禁（`D-06` 权威表）**：

| 对比场景 / 档位 | 分辨率（3D → 输出） | 最小 `SSIM` | 最小 `PSNR` | 附加硬指标 |
| :--- | :--- | :---: | :---: | :--- |
| **1:1 vs DXVK Oracle**（`DW8_DETERMINISTIC=1`） | `3040×1904 → 3040×1904` | **`>= 0.985`** | **`>= 35.0 dB`** | Phase C 确定性回归权威基准 |
| **DRS `0` 返回 `0`** | `3040×1904 → 3040×1904` | **`1.000`** | **`inf dB`** | 逐位一致（`CAS(sharpness=0)` 直通） |
| **DRS `1`（`0.85×`）** | `2584×1618 → 3040×1904` | **`>= 0.95`** | **`>= 31.0 dB`** | 白像素增量 `< 0.1%`，`\|ΔY\| < 1.5/255`，UI 锁 `3040×1904` |
| **DRS `2`（`0.75×`）** | `2280×1428 → 3040×1904` | **`>= 0.92`** | **`>= 28.5 dB`** | 同上 |
| **DRS `3`（`0.67×`）** | `2028×1270 → 3040×1904` | **`>= 0.89`** | **`>= 26.5 dB`** | 同上 |
| **DRS `4`（`0.50×`）** | `1520×952 → 3040×1904` | **`>= 0.85`** | **`>= 24.5 dB`** | 同上 |

3. **`M1.2.5` 拆分为确定性离线与局内动态双门禁（AUDIT `#1`）**：因 Phase C `DW8_DETERMINISTIC=1` 落地前，实时游戏动态帧（粒子、动画、异步时序）无法实现跨切档逐像素对齐，原单一 `M1.2.5` 门禁拆分为两项独立可证伪验收：
   - **`M1.2.5a` 离线超分黄金测试**（`dw8_smoke_test --test spatial_cr_cas_graded` 或独立 harness，**先跑 WSL2 Lavapipe VVL 确认 `VUID == 0`，再跑 RTX 4090 `dzn`**）：输入版本化固定的 `3040×1904` 参考帧 PNG，按 DRS `1..4`（`2584×1618`、`2280×1428`、`2028×1270`、`1520×952`）确定性下采样后单独过 `DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS`（`0xBEEF0004ULL`），逐档考核上方 **§5.5 分级 `SSIM/PSNR` 表**（`1`: `>= 0.95 / 31.0 dB`、`2`: `>= 0.92 / 28.5 dB`、`3`: `>= 0.89 / 26.5 dB`、`4`: `>= 0.85 / 24.5 dB`）、白像素增量 **`< 0.1%`**、`|ΔY| < 1.5/255`，以及 `DRS 0` `CAS(sharpness=0)` 输出与参考帧 **逐位一致（`SSIM = 1.000`、`PSNR = inf dB`）**。
   - **`M1.2.5b` 局内 `dzn` 动态切档门禁**：实跑游戏（`--drs-sweep` 旁路迟滞）遍历 **`DRS 0->1->2->3->4->0`**，考核 **`VUID == 0`（先过 Lavapipe VVL）**、零崩溃/零看门狗误触发、白像素比例 **`< 0.1%`**、相邻静态菜单帧 **`|ΔY| < 2.0/255`**、帧缓冲零 `NaN/Inf`、2D UI 裁剪视口锁死 **`3040×1904`**、静态暂停画面 `0->4->0` 往返恢复 **`PSNR >= 45.0 dB`**。全动态 3D 战斗画面逐位一致（`inf dB`）明确移交 **Phase C `DW8_DETERMINISTIC=1`** 验收。

---

## 第 6 章：工作包 WP-A3 — Surface 租约（`WP-A3a`）、音频焦点合规（`WP-A3b`）与 Android 16 大屏游戏豁免（`WP-A3c`）

### 6.1 `WP-A3a`：`ANativeWindow` 引用计数租约与无锁序反转协议（`GAP-P0-03`）

*(行号已按最新 [jni_bridge.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp) 与 [vk_adreno_core.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp) 逐行核验：`nativeSetSurface` **`:1124-1212`**、`wait_for(15ms)` **`:1138-1144`**、重复 `dw8_faudio_set_paused(1)` **`:1167` & `:1174`**、锁内 `dw8_faudio_set_paused(0)` **`:1192`**、`nativeSetAppPaused` **`:1231`**、`nativeStopGame` **`:1554`**、`dw8_android_get_native_window` **`:967`**、`g_active_presents` **`:254, :1047, :1073`**、`g_surface_mutex` **`:249`**、`g_state_mutex` **`:248`**、`g_surface_cv` **`:250`**；渲染侧 `b.surface_gen` 声明于 [vk_adreno_internal.h:627](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_internal.h#L627)，`dw8_vk_wait_idle_for_surface_loss` `:2385`、`dw8_vk_adreno_notify_surface_changed` `:2403`、`vkDestroySurfaceKHR` `:2249-2250, :2464-2465`、`b.surface_gen = generation` `:2476`、`vkQueuePresentKHR` 于 [vk_adreno_ops.cpp:2345](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L2345))*

**全局唯一锁序契约**：
- 严禁在持有 `b.mtx` 时等待 `g_surface_cv`；
- `jni_bridge.cpp` 内部严格保持 **`g_surface_mutex -> g_state_mutex`** 单向加锁；
- **所有** `dw8_faudio_set_surface_paused(0/1)`（替代现有 `dw8_faudio_set_paused` 直调）严格移出锁外并去重：删除 `:1167` 与 `:1174` 的重复暂停调用；将 `:1192` 的恢复调用移出 `lk2` + `lock` 临界区；同步审查 `:1554` `nativeStopGame` 中的 `dw8_faudio_set_paused(0)`，改为仅清除 `PAUSE_APP` / `PAUSE_SURFACE`，确保不误解除用户暂停、`PAUSE_FOCUS` 或 `PAUSE_NOISY`；
- `vkQueuePresentKHR` 与 `vkDestroySurfaceKHR` 均在 `b.mtx` 下串行化（根绝 `VUID-vkDestroySurfaceKHR-surface-01266`）。

**跨平台租约核心抽离（`runtime/sched/dw8_surface_lease.h/.c`）**：
为避免 `tests/host_surface_lease_test.cpp` 被迫依赖 Android NDK `<android/native_window.h>` 或仅压测 mock 副本，将窗口引用计数、代际推进、有界排水等待与延迟回收队列完整抽离为零平台依赖模块 **`runtime/sched/dw8_surface_lease.h/.c`**，通过可注入 `acquire` / `release` 钩子解耦原生句柄生命周期：

```c
typedef struct dw8_surface_lease_ops {
    void (*acquire)(void *win); /* Android: ANativeWindow_acquire; Host: atomic refcount++ */
    void (*release)(void *win); /* Android: ANativeWindow_release; Host: atomic refcount-- */
} dw8_surface_lease_ops_t;

typedef struct dw8_window_lease {
    void     *win;        /* ANativeWindow* retained by ops.acquire */
    uint32_t  generation; /* snapshot of g_surface_generation at acquire */
    int       valid;      /* 1 iff lease holds live ref (+ active_presents++ for present) */
} dw8_window_lease_t;

typedef struct dw8_retired_window {
    void     *old_win;     /* detached window awaiting drain == 0 before ops.release */
    uint32_t  retired_gen; /* generation assigned when this window was detached */
} dw8_retired_window_t;

void dw8_surface_lease_init(dw8_surface_lease_ops_t ops);
int  dw8_android_acquire_native_window(dw8_window_lease_t *out_lease);      /* non-blocking */
void dw8_android_release_native_window(dw8_window_lease_t *lease);
int  dw8_android_acquire_window_for_present(dw8_window_lease_t *out_lease); /* waits WITHOUT b.mtx */
void dw8_android_release_window_after_present(dw8_window_lease_t *lease);
int  dw8_android_is_surface_gen_stale(uint32_t gen);
```

- **v2.0 反写代际谓词修正（关键缺陷修复）**：
  - 延迟回收队列存储 **`{retired_gen, old_win}`**：当 `nativeSetSurface` 分离旧窗口时，推进 `generation` 并入队，**仅在所有借出计数归零（`ref_count == 0 && active_presents == 0`）后**调用 `ops.release(old_win)`（Android 上即 `ANativeWindow_release(old_win)`），根绝释放后使用（UAF）；
  - Vulkan 渲染端判断当前绑定对象是否需要销毁时，**严格使用谓词 `b.surface_gen != active_bound_gen`**（即当前已绑定的 `b.surface_gen` 与权威活跃代际 `active_bound_gen` 不相等，或窗口已置 `NULL` / `active_bound_gen == 0`），**绝非** v2.0 误写的 `entry.gen >= b.surface_gen`！（v2.0 谓词会在新旧代际并存或刚完成热切换时误杀仍处活跃态的新 `swapchain`。）仅当 `b.surface_gen != active_bound_gen` 时，在 `b.mtx` 下执行 `vkDeviceWaitIdle` → 销毁 `b.swapchain` → 销毁 `b.surface` → 释放 `b.surface_win_lease`。
- **RAII 外层守卫**：`WindowLeaseGuard` 声明于 `std::lock_guard<std::recursive_mutex> lk(b.mtx)` **外侧**，保证即使 `VK_ERROR_DEVICE_LOST` 或 `VK_ERROR_SURFACE_LOST_KHR` 提前返回，也严格先解锁 `b.mtx` 再释放 lease。

**Surface 租约四态状态转换表**：

| 当前状态 | 触发事件 | 前置守卫 | 动作（严守锁序） | 下一状态 |
| :--- | :--- | :--- | :--- | :--- |
| `UNBOUND` | `nativeSetSurface(non-null)` | `new_win != NULL` | `ops.acquire(new_win)`；置 `active_win = new_win`、`active_bound_gen = ++gen`、`surface_ready = true`；唤醒 `g_surface_cv`；锁外调用 `dw8_faudio_set_surface_paused(0)` | `BOUND_ACTIVE` |
| `BOUND_ACTIVE` | `acquire_native_window` / `acquire_window_for_present` | `surface_ready && !app_paused && !stop_requested` | 原子快照 `win`/`gen`，`ops.acquire(win)`（present 路径额外 `active_presents++`） | `BOUND_ACTIVE` |
| `BOUND_ACTIVE` | `nativeSetSurface(NULL)` 或 `nativeSetSurface(new_win != old_win)` | 当前存在 `active_win` | 置 `surface_ready = false`、推进 `retired_gen = ++gen`、将 `{retired_gen, old_win}` 压入延迟回收队列；通知 `g_surface_cv`；锁外最多 `wait_for(15 ms)` 等 `active_presents == 0`；锁外调用 `dw8_faudio_set_surface_paused(1)`（仅 `NULL` 时） | `RETIRING` |
| `RETIRING` | `release_native_window` / `release_window_after_present` 归零 | 队列头 `{retired_gen, old_win}` 对应借出计数 `== 0` | 渲染线程在 `b.mtx` 下核对 **`b.surface_gen != active_bound_gen`**（或 `active_win == NULL`）后销毁旧 `b.swapchain` + `b.surface` 并释放 `b.surface_win_lease`；再执行 `ops.release(old_win)` 并出队 | `UNBOUND`（无新窗）或 `BOUND_ACTIVE`（若期间已绑定 `new_win`） |
| `RETIRING` | `nativeSetSurface(new_win)`（排水未完或已完成） | `new_win != NULL` | 保持旧 `{retired_gen, old_win}` 留在回收队列等待归零；立即 `ops.acquire(new_win)`、更新 `active_win = new_win`、`active_bound_gen = ++gen`、`surface_ready = true` 并唤醒渲染线程重建 | `BOUND_ACTIVE`（旧窗仍在队内后台退场） |
| `UNBOUND` / `BOUND_ACTIVE` / `RETIRING` | `nativeStopGame` / 进程退出 | `stop_requested == true` | 置 `surface_ready = false`、`active_bound_gen = 0`、唤醒全部等待线程；排空 `b.mtx` 下全部 `swapchain`/`surface` 并冲刷回收队列对所有存活句柄执行 `ops.release` | `DESTROYED` |
| `DESTROYED` | 任意 `acquire_*` / `nativeSetSurface` | 终态不可逆 | 立即返回 `0`（失败/无效），拒绝再次创建或借出句柄 | `DESTROYED` |

**`< 20 ms` 热恢复双阶段验收口径（禁止混用）**：
- **阶段 A（Host TSan 门禁，`D-08` 零真机）**：`tests/host_surface_lease_test.cpp` 直链真实 `dw8_surface_lease.c`，仅测量租约切换与有界排水等待开销，门槛为 **`p99 < 2.0 ms`、`max <= 15.0 ms`**；
- **阶段 D（`Gate-HW0` 后 TB323FU 真机门禁）**：从 JNI `nativeSetSurface(non-null)` 入口至 Adreno 840 `vkCreateSwapchainKHR` 完成返回，端到端热恢复耗时 **`< 20.0 ms`**（上报 `hot_recovery_ms` 遥测字段）。

### 6.2 `WP-A3b`：`AudioFocusRequest`、`ACTION_AUDIO_BECOMING_NOISY` 与初始化防踩坑（`GAP-P0-04`）

*(行号已按最新 [faudio_backend.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.h) 与 [faudio_backend.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.c) 核验：`g_faudio_paused` **`:184`**、`faudio_master_process_block` 结尾 **`:428`**、`lookup_engine` **`:786`**、`SDL_AUDIO_SAMPLES="192"` 门控 **`:1080`**、`dw8_faudio_engine_initialize` **`:1090`**、`fade_pos`/`fade_target` 初始化 **`:1268-1269`**、`dw8_faudio_set_paused` **`:2184`（含 `:2193, :2197`）**、`dev_id <= 16u` 循环 **`:2251, :2275`**、`dw8_faudio_shutdown` 复位 **`:2405`**)*

- **Kotlin 侧（[MainActivity.kt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt) + 抽离状态机 `AudioFocusController.kt`）**：
  - 将音频焦点与耳机拔出状态机抽离为纯 Kotlin（零 Android Framework 强耦合依赖可测核）`AudioFocusController.kt`，便于 JVM 单元测试直测；
  - `MainActivity.kt` 注册 `AudioFocusRequest(AUDIOFOCUS_GAIN, AudioAttributes.USAGE_GAME)` 与 `BroadcastReceiver(ACTION_AUDIO_BECOMING_NOISY)`（**API >= 33 必传 `Context.RECEIVER_NOT_EXPORTED`**）；
  - 新增 UI 组件 `noisyResumeBanner`（仅在玩家显式点击横幅、菜单点击恢复或可选蓝牙重连确认回调时发送 `DW8_AUDIO_FOCUS_CLEAR_NOISY`；`AUDIOFOCUS_GAIN` 绝不自动清除 `PAUSE_NOISY`）。
- **原生位掩码原子化（[faudio_backend.h/.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/audio/faudio_backend.c)）**：
  - 以 **`static _Atomic uint32_t g_pause_reasons = 0u;`** 彻底取代非原子标量 `g_faudio_paused`（`:184`），定义四枚正交原因位：
    - `DW8_PAUSE_APP     = (1u << 0)`（前后台 `onPause`/`onResume`）
    - `DW8_PAUSE_SURFACE = (1u << 1)`（Surface 丢失/销毁）
    - `DW8_PAUSE_FOCUS   = (1u << 2)`（音频焦点丢失）
    - `DW8_PAUSE_NOISY   = (1u << 3)`（耳机拔出/路由突变，需人工显式清除）
  - 写侧统一使用 `__atomic_fetch_or(&g_pause_reasons, bit, __ATOMIC_ACQ_REL)` / `__atomic_fetch_and(&g_pause_reasons, ~bit, __ATOMIC_ACQ_REL)`；
  - 音频渲染回调与跨线程只读路径统一使用 `__atomic_load_n(&g_pause_reasons, __ATOMIC_ACQUIRE) != 0u`（零数据竞争、无锁安全）；
  - 逐一核对并替换 `:786`、`:1090`、`:1268-1269`、`:2193/:2197`、`:2405` 处全部 `g_faudio_paused` 访问为原子位掩码判定；`dw8_faudio_shutdown`（`:2405`）复位为 `__atomic_store_n(&g_pause_reasons, 0u, __ATOMIC_RELEASE)`。

**音频焦点与路由事件 → 原生行为映射表**：

| 系统事件 | `g_pause_reasons` 位操作（`ACQ_REL`） | `duck_target` 与增益坡道 | UI / 恢复语义 |
| :--- | :--- | :--- | :--- |
| **`AUDIOFOCUS_LOSS`**（永久丢失） | `fetch_or(DW8_PAUSE_FOCUS)` | 不触发闪避（随暂停 5 ms 余弦淡出至 `0`） | **不自动恢复**；须待玩家切回/重新获焦并显式点击恢复或主动 `requestAudioFocus` |
| **`AUDIOFOCUS_LOSS_TRANSIENT`**（临时丢失，如来电） | `fetch_or(DW8_PAUSE_FOCUS)` | 不触发闪避（随暂停 5 ms 余弦淡出至 `0`） | 等待后续 `AUDIOFOCUS_GAIN` 自动清除 `PAUSE_FOCUS` 并恢复（前提：`PAUSE_NOISY` / `PAUSE_APP` / `PAUSE_SURFACE` 均为 `0`） |
| **`AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK`**（通知音可闪避） | **不置任何暂停位** | 置 **`duck_target = 0u`**（15 ms / `720` 样本 @ 48 kHz 余弦坡道压低至 **`-12.0 dB`**，线性增益 `0.251189f`） | 持续出声无中断；等待 `GAIN` 拉回 `0 dB` |
| **`AUDIOFOCUS_GAIN`**（重新获得焦点） | `fetch_and(~DW8_PAUSE_FOCUS)`（**绝不清 `PAUSE_NOISY` / `PAUSE_APP` / `PAUSE_SURFACE`**） | 置 **`duck_target = duck_len`**（`720u`，15 ms 余弦坡道恢复 `0.0 dB`） | 仅当剩余 `(g_pause_reasons == 0u)` 时真正重启音频引擎 |
| **`ACTION_AUDIO_BECOMING_NOISY`**（耳机拔出/蓝牙断开） | `fetch_or(DW8_PAUSE_NOISY)` | 随暂停淡出至静音 | 立即弹出 **`noisyResumeBanner`**；**仅用户显式点击恢复**发送 `DW8_AUDIO_FOCUS_CLEAR_NOISY`（`fetch_and(~DW8_PAUSE_NOISY)`） |

- **15 ms `-12 dB` 余弦闪避与强制初始化要求（`faudio_backend.c:428, :1268-1269`）**：
  - 在 `faudio_master_process_block`（结尾 `:428`）既有 5 ms `fade_pos`/`fade_target` 之后叠加独立闪避包络：`duck_len = (q_rate * 15u) / 1000u`（48 kHz 下等于 **`720`** 样本）；
  - 增益曲线对齐既有余弦风格：`duck_gain = DW8_DUCK_MIN_GAIN + (1.0f - DW8_DUCK_MIN_GAIN) * 0.5f * (1.0f - cosf(DW8_MASTER_PI * (float)duck_pos / (float)duck_len))`，其中 `DW8_DUCK_MIN_GAIN = 0.25118864f`（`-12.0 dB`）。
  - > [!CAUTION]
    > **强制初始化要求（防启动即静音 `-12 dB`）**：在 `faudio_backend.c:1268-1269` 的 `fade_pos`/`fade_target` 旁新增 `duck_pos`/`duck_target`（`duck_len = 720` @ 48 kHz）时，**必须在 `memset(&es->master_dsp, 0, ...)`（`:1260`）之后的初始化路径显式赋值为 `duck_pos = duck_target = duck_len`**（即 `720`）！若遗留为 `0`，每次启动游戏都将默认被闪避在 `-12.0 dB`！
- **Phase B 遗留边界备忘**：`faudio_backend.c:1080` 的 `SDL_AUDIO_SAMPLES="192"` 当前受 `DW8_Y700_SIM_FAST_AUDIO` 门控（生产环境默认未开启，Phase B `GAP-P1-22` 再正式打开）；`dev_id <= 16u` 上限（`:2251, :2275`）同样留 Phase B 改造。

### 6.3 `WP-A3c`（新增）：Android 16 大屏游戏豁免（`GAP-P0-08`）

TB323FU 横屏最短边 `≈ 747dp >= 600dp`；在 `targetSdk=36`（Android 16）下，系统会**强制忽略** `screenOrientation` 与 `resizeableActivity="false"`，除非声明 `android:appCategory="game"`。现 [AndroidManifest.xml:36](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/AndroidManifest.xml#L36) 仅有已弃用的 `android:isGame="true"`。

**精确修改**：
1. `<application>` 增加 **`android:appCategory="game"`**（保留 `android:allowBackup="false"` 于 [AndroidManifest.xml:31](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/AndroidManifest.xml#L31)）；
2. `<activity>`（[AndroidManifest.xml:44-48](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/AndroidManifest.xml#L44-L48)）显式声明 **`android:resizeableActivity="false"`** 并保留 `android:screenOrientation="sensorLandscape"`（同时 `MainActivity.kt` `surfaceChanged` `:1188-1201` 保持防御式重配）。
3. **`build_apk.sh` 静态硬门禁**：
   ```bash
   MANIFEST_TREE="$($AAPT2 dump xmltree "$APK_WORK/base.apk" --file AndroidManifest.xml)"
   grep -q 'android:appCategory(0x01010545)=(type 0x10)0x0' <<<"$MANIFEST_TREE" || { echo "FAIL: appCategory!=game"; exit 1; }
   grep -q 'android:resizeableActivity(0x010104f6)=(type 0x12)0x0' <<<"$MANIFEST_TREE" || { echo "FAIL: resizeableActivity!=false"; exit 1; }
   grep -q 'android:screenOrientation(0x0101001e)=(type 0x10)0x6' <<<"$MANIFEST_TREE" || { echo "FAIL: screenOrientation!=sensorLandscape"; exit 1; }
   ```

### 6.4 `D-07` `GameSir X5 Lite` 接口预留与零真机压测门禁

- **固化档案常量**：USB `0x3537:0x1116`、Android HID/Switch/G-Touch 协议识别桩、霍尔摇杆默认内死区 `0.06f`（通用手柄 `0.12f`）、`M+A` 2 s ABXY 互换备注、双 USB-C 旁路供电拓扑（短边口接手柄、长边口接 AC-Bypass）。
- **门禁（含动态 JNI 导出校验与 Kotlin 零真机测试体系）**：
  1. **`tests/host_surface_lease_test.cpp`（直链生产模块 `runtime/sched/dw8_surface_lease.c`）**：在 ASan+UBSan 与 TSan 双跑 `1,000` 次并发创建/抖动/销毁/热重绑压测：`0 UAF / 0 race / 0 lock-order / 0 leak`；租约切换与有界等待耗时 **`p99 < 2.0 ms`、`max <= 15.0 ms`**（真机端到端 `nativeSetSurface -> vkCreateSwapchainKHR < 20.0 ms` 留 Phase D 验证）；覆盖四态转换表全部边界与 `b.surface_gen != active_bound_gen` 谓词断言。
  2. **`tests/host_audio_focus_test.c`**：验证初始化首块 RMS `0.0 dB`（证明 `duck_pos = duck_target = duck_len = 720` 正确）、`CAN_DUCK` 闪避 `-12.0 ± 0.15 dB`、时长 `15 ms ± 1 block`、最大样本间跳变 `< 0.05f`、`AUDIOFOCUS_GAIN` 绝不误清 `PAUSE_NOISY` / `PAUSE_APP`、TSan 下并发读写 `g_pause_reasons` 零数据竞争。
  3. **JNI 导出符号动态双向门禁（`tools/android/check_jni_exports.py`，废除写死的“25 个”）**：
     - 实测 [MainActivity.kt:141-201](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt#L141-L201) 当前已存在 **26 个** `external fun native*`（其他 `.kt` 文件当前 0 个；Phase A 新增音频焦点、备份回滚、崩溃诊断等接口后预计约 30 个），继续写死数字必然立即失准；
     - 在 `build_apk.sh` 接入新增脚本 **`tools/android/check_jni_exports.py`**，动态扫描 `android/app/src/main/java/**/*.kt` 中全部 `external fun` 声明并推导出预期 JNI 符号名 `Java_<pkg>_<Class>_<method>`，与 `llvm-nm -D --defined-only libdw8recomp.so` 中 `Java_com_dw8recomp_*` 导出集合执行 **1:1 精确双向校验**（缺导出或多余孤儿导出均判构建失败）。
  4. **Kotlin 层零真机单元测试体系（`tools/android/run_kotlin_jvm_tests.sh`）**：
     - 新增纯宿主机 JVM 单元测试入口 **`tools/android/run_kotlin_jvm_tests.sh`**（使用本地 JDK + `kotlinc` + JUnit 离线/本地缓存执行，不依赖真机），直接测试抽离出的 **`AtomicFileUtil.kt`**、**`SaveBackupManager.kt`**、**`AudioFocusController.kt`** 核心状态机与边界异常路径；
     - **明确 `D-08` 边界**：`D-08` 仅禁止依赖物理 `TB323FU` 真机；在具备 Android Emulator 的开发机上，支持**可选** API 36 `sw>=600dp` 平板模拟器（AVD）执行系统级集成冒烟，验证 `android:appCategory="game"` 横屏锁定豁免、`AudioFocusRequest` / `BECOMING_NOISY` 系统广播与 `ApplicationExitInfo` 回收链路（模拟器不作为 CI 强制阻塞项，真机签核仍严格归入 `Gate-HW0`）。
  5. **`aapt2 dump xmltree` 静态门禁全绿**（见 §6.3）。

---

## 第 7 章：工作包 WP-A4 — 跨模块五步原子落盘、漏项补齐与 10 槽外部存档时光机（`GAP-P0-07`, `GAP-P2-08`, `D-05`）

### 7.1 全部持久化写入点审计表（含 `vk_adreno_core.cpp:2884` 补齐与写入分级）

| 持久化目标 | 文件与精确行号 | 写入策略分级枚举 | 现有缺陷审计（含 v2.0 纠偏） | Phase A 修复方案 |
| :--- | :--- | :--- | :--- | :--- |
| `save.dat`、`inputmap*.dat`、`*.dat/.sav` | [kernel32_shim.c:1849-1926, :2038](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/kernel32_shim.c#L1849-L1926) | `DW8_ATOMIC_CRITICAL_DATA` | 固定 `%s.tmp`（`:1853, :2038`）并发冲突；`save_maybe_recover_from_bak`（`:1876`）跳过截断文件 | `dw8_atomic_write_file(..., DW8_ATOMIC_CRITICAL_DATA)` + `dw8_atomic_recover_from_bak()` + 触发 10 槽外部备份 |
| `dw8_config.ini`（Win32 运行时） | [misc_win32_shim.c:217-240, :266](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/misc_win32_shim.c#L217-L240) | `DW8_ATOMIC_CRITICAL_DATA` | `reg_save_config_ini` 无 `fflush`/`fsync`/`.bak`/`fsync_parent_dir`/恢复；与 JNI 启动器存在双写竞态 | 路由至进程级互斥锁保护的 **`dw8_config_ini_write_atomic()`** + `dw8_validate_ini` |
| `dw8_achievements.ini`（`GAP-P2-08`） | [steam_api_shim.c:131-222](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/steam_api_shim.c#L206-L207) | `DW8_ATOMIC_CRITICAL_DATA` | `:206-207` 已调 `fflush`+`fsync`，缺唯一 `.tmp`/`.bak`/`fsync_parent_dir` | `dw8_atomic_write_file(..., DW8_ATOMIC_CRITICAL_DATA)` + `dw8_validate_ini` + 镜像 10 槽备份 |
| `dw8_config.ini`（JNI 启动器） | [jni_bridge.cpp:920-962](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp#L920-L962) | `DW8_ATOMIC_CRITICAL_DATA` | `std::ofstream` 固定 `.tmp`、无 `fsync`/`.bak`/目录同步；`:962` 设置 `DW8_CONFIG_INI` | 路由至同一 **`dw8_config_ini_write_atomic()`**（**游戏运行期禁止启动器并发覆写，防后写覆盖先写**） |
| 触控布局 JSON | [TouchControlConfig.kt:346-357](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/TouchControlConfig.kt#L346-L357) | `DW8_ATOMIC_CRITICAL_DATA` | *(v1.0 误标 `:337` 为 `load()`)* `save()` 固定 `.tmp`、无 `fd.sync`/`.bak`/目录 sync | `AtomicFileUtil.writeAtomic(..., CRITICAL_DATA)` + `readWithBakFallback()` |
| 预热解包 / `.prewarm_stamp` / SAF 存档导入 | [MainActivity.kt:466, :501, :510, :2216, :2247](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/java/com/dw8recomp/MainActivity.kt#L466) | 导入：`CRITICAL_DATA`；`.prewarm_stamp` / 预热缓存：`REGENERABLE_CACHE` | `renameTo` 前删目标（`:498`）、`stampFile.writeText`（`:510`）非原子、`importSaveFromUri`（`:2247`）`copyTo` 非原子 | 分别路由 `AtomicFileUtil.writeAtomic()`；SAF 导入后立即触发备份槽快照（豁免 `60 s` 去抖） |
| **`pipeline_cache_0x%08X.cache`** *(v2.0 新增漏项)* | **[vk_adreno_core.cpp:2884](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L2884)** | **`DW8_ATOMIC_REGENERABLE_CACHE`** | **裸 `std::ofstream` 直写**（函数 `dw8_vk_save_prewarm_caches` `:2867`），无 `.tmp`、无 `fsync`、无错误检查！ | 接入 `dw8_atomic_write_file(..., DW8_ATOMIC_REGENERABLE_CACHE)`（**不留 `.bak`**，后台/退出异步落盘；Phase B 再补 `pipelineCacheUUID[16]` 头校验） |
| `shaders_v1.dw8spv` / `pso_manifest_*.dw8vk` | [vk_adreno_core.cpp:2930-2944, :2968-2990](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L2930-L2944) | **`DW8_ATOMIC_REGENERABLE_CACHE`** | 固定 `.tmp`、`std::ofstream`、无 `fsync`/目录同步 | `dw8_atomic_write_file(..., DW8_ATOMIC_REGENERABLE_CACHE)` + `dw8_validate_magic_u32`（**不留 `.bak`**，校验失败直接删除重建） |

**`dw8_config.ini` 双写者收口契约**：
- 将 `jni_bridge.cpp:920-954` 与 `misc_win32_shim.c:217-240, :266` 统一收口到进程级互斥锁 `g_config_ini_mtx` 保护的 **`dw8_config_ini_write_atomic(const char *ini_path, const void *buf, size_t len, int from_launcher)`**；
- 当 `from_launcher != 0 && dw8_android_is_game_running() != 0` 时直接返回 `-EBUSY` 并记日志警告，**严禁启动器在游戏运行期并发覆写 `dw8_config.ini`**，彻底根除“后写覆盖先写”与设置静默丢失。

### 7.2 `atomic_file.h/.c` 与 `AtomicFileUtil.kt` 两级策略与五步原子流

**两级写入策略枚举（防止缓存 `.bak` 导致存储体积翻倍与渲染掉帧）**：
```c
typedef enum dw8_atomic_policy {
    DW8_ATOMIC_CRITICAL_DATA = 0,     /* 存档/配置/成就/触控布局: 全 5 步含单 fd .bak 快照 */
    DW8_ATOMIC_REGENERABLE_CACHE = 1  /* pipeline_cache/dw8spv/dw8vk/.prewarm_stamp: 无 .bak */
} dw8_atomic_policy_t;
```
- **`DW8_ATOMIC_CRITICAL_DATA`**：执行完整五步原子流（含第 4 步单 fd `.bak` 备份与损坏自愈）；
- **`DW8_ATOMIC_REGENERABLE_CACHE`**：仅执行步骤 1–3 与步骤 5 的原子替换（**跳过第 4 步 `.bak` 复制，防止数十至数百 MiB 着色器/管线缓存体积翻倍**）；由后台/退出线程异步落盘，**严禁阻塞渲染帧**；启动读取若魔数/长度校验失败直接 `unlink` 删除并重新生成。

**五步原子流契约**：
1. `open(unique_tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644)`：唯一临时文件名格式为 **`<target>.<pid>.<tid>.<seq>.tmp`**（根绝固定 `*.tmp` 并发冲突）；
2. Full `write()` 循环处理 `EINTR` 与短写；
3. `fsync(fd)` + 检查返回值 `close(fd)`（任意失败即 `unlink(unique_tmp)`）；
4. *（仅 `DW8_ATOMIC_CRITICAL_DATA`）* 单 fd `open(target, O_RDONLY)` + `fstat` 校验非空且有效后，写入临时 `.bak.<pid>.<tid>.<seq>.tmp`、`fsync`、`close` 并原子 `rename` 为 `<target>.bak`，确保无撕裂快照；
5. `rename(unique_tmp, target)` + `fsync_parent_dir(target)`（无 `'/'` 路径同步 `"."`）。任意步骤失败仅 `unlink(unique_tmp)`，主文件与旧 `.bak` 保持完好。

**`/sdcard` FUSE `fsync_parent_dir` 容错契约**：
- 现有 [kernel32_shim.c:1807](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/kernel32_shim.c#L1807) 未检查返回也未区分文件系统特性。新版 `fsync_parent_dir()` 对 Android `/sdcard`（FUSE / `sdcardfs`）常见的 **`EINVAL`、`EROFS`、`EACCES`、`EBADF`** 予以容错并仅记录 `debug` 级别日志，**绝不据此判定 `rename` 失败**；仅在 `EIO`/`ENOSPC` 等真实介质错误时上报警告或失败状态。

**启动阶段孤儿临时文件清扫（`dw8_atomic_cleanup_dir()`）**：
- 在进程启动单线程初始化阶段（引擎与游戏线程启动前），扫描存档、配置、预热缓存及备份目录，自动清扫以下进程崩溃/断电残留垃圾：
  - 新格式孤儿文件：`*.<pid>.<tid>.<seq>.tmp`
  - 旧版本遗留固定临时文件：`*.tmp`
  - 中断的备份暂存目录：`.staging_*`
- **严格保留**校验通过的有效旧 `*.bak`（严禁误删自愈源）；若主文件缺失或 0 字节则优先交由 `dw8_atomic_recover_from_bak()` 恢复。

### 7.3 `/sdcard/DW8_Backups/saves/` 10 槽 SHA-256 滚动存档时光机（`D-05`）

因 `AndroidManifest.xml:31` 设置 `allowBackup="false"`，每次 `save.dat` / `inputmap*.dat` / `dw8_achievements.ini` 经原子落盘成功后，由 `SaveBackupManager.kt`（或原生镜像钩子）异步镜像至外部存储根目录（可通过环境变量 `DW8_BACKUP_ROOT` 重定向供 Host 单测）：
```text
/sdcard/DW8_Backups/saves/
├── manifest.json             # schema=1, slots[<=10], daily_snapshots[<=7], 每文件 size+sha256
├── 20261227_120000_001/
│   ├── save.dat
│   ├── inputmap1.dat
│   ├── dw8_achievements.ini
│   └── slot.sha256
└── ...                       # 常规槽 >10 按 FIFO 淘汰；daily_snapshots >7 按最旧淘汰；总槽数 <=17
```

**可靠性、去重与回滚防呆契约**：
- **写入安全性**：槽目录先写 `.staging_<ts>` → 逐文件计算 SHA-256 → 原子写 `slot.sha256` → `rename` 为正式槽目录 → 原子更新 `manifest.json`（均走 `DW8_ATOMIC_CRITICAL_DATA`）。
- **复合 SHA-256 零写入去重**：计算本次待备份集合（`save.dat` + `inputmap*.dat` + `dw8_achievements.ini`）的复合 SHA-256，若与最新槽一致则直接**跳过本次写入**（零磁盘 I/O、不挤占历史槽位）。
- **局内自动存档 `60 s` 去抖**：游戏运行期连续触发的自动存档镜像设 **`60 s` 最小写入间隔去抖**，避免高频连写损耗闪存并防止短时间内把 10 个有效历史槽洗空；**例外**：`onPause()`、正常退游（`nativeStopGame`）、SAF 导入及用户手动点击“立即备份”**必须绕过去抖立即刷盘**。
- **`daily_snapshots` 明确上限 `7` 天**：按日历日最多保留最新 **`7`** 个每日快照，与常规滚动 **`10`** 槽合并计算，**总保留槽数硬上限 `<= 17`**，防止外部存储无限增长。
- **运行期回滚硬锁死 + `pre_rollback` 保护快照**：当 **`nativeIsGameRunning() == true`** 时，UI 与底层接口双重**硬锁死禁止回滚**（返回错误码拒绝覆写）；合法回滚前**强制复算目标槽全部文件 SHA-256**（校验不符拒绝覆写当前存档），且在覆写当前存档前**自动拍一份 `pre_rollback` 快照**，确保玩家误点回滚仍可一键后悔恢复。
- **无 `MANAGE_EXTERNAL_STORAGE` 权限降级**：当 Android 11+ 未授予 `Environment.isExternalStorageManager()` 时，备份根目录自动降级至应用私有外部目录 **`getExternalFilesDir("backups/saves")`**（免权限可立即工作），同时在启动器界面**常驻亮黄条提醒用户**：“当前备份位于应用私有目录，卸载 APK 将丢失备份；授予全部文件访问权限可启用跨卸载保留。”

### 7.4 零真机单测门禁（`tests/host_atomic_file_test.c`）

编译：`-DDW8_ATOMIC_ENABLE_FAULTS=1 -fsanitize=address,undefined`（并配合 §6.4 的 `tools/android/run_kotlin_jvm_tests.sh` 覆盖 `AtomicFileUtil.kt` 与 `SaveBackupManager.kt` 状态机）：
1. 五步故障注入：`v1` 逐字节不变、`0` 残留 `.tmp`；
2. `fork()` + `SIGKILL` 子进程：主文件或 `.bak` 严格等于完整 `v1` 或 `v2`；
3. 8 线程 × 250 次并发写风暴：`0` 损坏、`0` 碰撞、`0` 残留 `.tmp`；
4. INI/存档/SPV 校验器自愈 100% 恢复；
5. **10 槽备份时光机单测（隔离 mock 目录 `DW8_BACKUP_ROOT`）**：连续写入 15 次不同内容断言仅留最新 10 常规槽、篡改槽内 1 字节断言回滚拒绝、正常回滚断言 SHA-256 逐字节还原且自动生成 `pre_rollback` 快照、模拟 `game_running=1` 断言回滚被硬锁拒绝；
6. **去重断言**：连续两次写入完全相同复合内容的存档，断言跳过第 2 次写入且槽计数与 `mtime` 不变；
7. **去抖断言**：模拟局内连续自动存档 `< 60 s` 触发 5 次仅落盘 1 槽；模拟 `onPause`/手动触发立即绕过去抖落盘；
8. **`daily_snapshots` 7 天上限断言**：模拟跨 12 个自然日写入，断言 `daily_snapshots.length == 7` 且总槽数 **`<= 17`**；
9. **孤儿清扫断言**：预置 `save.dat.1234.5678.9.tmp`、旧版 `save.dat.tmp`、中断目录 `.staging_20261227` 与有效 `save.dat.bak`，执行 `dw8_atomic_cleanup_dir()` 后断言三类垃圾 100% 清除且有效 `.bak` 完好保留；
10. **FUSE `EINVAL` 容错断言**：通过故障注入令 `fsync_parent_dir` 返回 `EINVAL`/`EROFS`/`EACCES`/`EBADF`，断言 `dw8_atomic_write_file()` 仍返回成功并完成 `rename`；
11. **免 `.bak` 缓存策略断言**：使用 `DW8_ATOMIC_REGENERABLE_CACHE` 连续写入两次 `pipeline_cache_0x1234.cache`，断言磁盘上**不存在** `.bak` 备份文件，且新文件完整替换旧文件。
12. **`dw8_config.ini` 双写者互斥断言**：模拟游戏运行期 `from_launcher=1` 调用 `dw8_config_ini_write_atomic()` 返回 `-EBUSY` 不覆写运行期配置；多线程竞争写入零交叉撕裂。

---

## 第 8 章：工作包 WP-A5 — 可信遥测硬门禁、Wave 隔离、`_vcomp_fork` 双轨与安全状态探针 MVP（`GAP-P0-05`, `GAP-P0-06a`, `GAP-P2-15`）

### 8.1 遥测解析、`SHARD_MIN_PEAK_DRAWS` 修正与 Phase C 导航解耦（`GAP-P0-05`、`GAP-P2-15`、`#6`）

正则 `RE_VK_FRAME` / `RE_HOST_METRICS` / `RE_VCOMP_STATS` / `RE_TD_DONT_CARE` / `RE_DRAM_SAVED` 与去假 `40.85 MB/f` 回退**已落地**（见 §3.1）。Phase A 聚焦修复以下真实剩余问题：
1. **`audit_sim_quality.py` 硬失败补齐**：在 `compute_y700_budget_model()`（`:703`）中显式判失败 `premature_exit == True` 与 `d3d9_stats_seen == False`；修正 `:711-717` docstring、`:792-793` fallback MAPE（改为读取仓内镜像 `tools/sim/models/y700_calibrated_perf_model_v2.json` 的 **`5.3% / 6.18%`** 或 `None`，彻底删除假 **`2.35% / 2.42%`**）、`:832` `cal_ref_note`（改为 **`2128x1332`**）、`:783` `mpix_3d`（取实际 DRS 3D RT 尺寸而非 swapchain）。
2. **`SHARD_MIN_PEAK_DRAWS` 权威修正与 Phase C 导航解耦（`#6`）**：彻底修正 v2.0 误把 `S5` 降至 `500` 的倒退，并解耦尚需 Phase C 文字钩子导航的 `S2`/`S4`：

| 分片标识 | Phase A 硬底线 `min_peak_draws`（低于即 `FAIL`） | 目标值 `combat_target_draws` | `min <= peak < target` 处置规则 | Phase C 升级口径 |
| :--- | :---: | :---: | :--- | :--- |
| **`S3_XLCombat_VCOMP4`（及 `S3b`）** | **`>= 1500`** | `1500` | 硬阻断（无豁免） | 硬阻断 + `NAV_FAIL == 0` |
| **`S5_Ambition_S7_Tempering` / `S5_Ambition_Tempering`** | **`>= 800`** *(修正 v2.0 误降 `500`)* | `800` | 硬阻断（无豁免） | 硬阻断 + `NAV_FAIL == 0` |
| **`S1_FMV_BootSave`** | **`>= 15`** | `15` | 硬阻断（无豁免） | 硬阻断 |
| **`S6_Challenge5_S10_DLC_Gallery`** | **`>= 15`**（且 **`premature_exit == False`**，零提前 `ExitProcess`） | `15` | 硬阻断（无豁免） | 硬阻断 + 进挑战菜单 |
| **`S2_StoryFactions_Camp`** | **`>= 80`**（防退化底线） | **`500`** | **记入 `verdict.nav_warnings`** 诚实披露，不静默伪装、不阻断 Phase A | 升级为 `NAV_FAIL == 0` 硬阻断（`>= 500`） |
| **`S4_FreeMode_WeatherStages`** | **`>= 80`**（防退化底线） | **`500`** | **记入 `verdict.nav_warnings`** 诚实披露，不静默伪装、不阻断 Phase A | 升级为 `NAV_FAIL == 0` 硬阻断（`>= 500`） |

3. **`run_y700_parallel_matrix.py` 一致性**：`:13,:62` 注释动态化为 **`13` 类 / `41` 子场景**；增加 `"schema_version": "dw8-y700-matrix/v2"` 与单一权威 `verdict = {"overall_pass": bool, "blocking_reasons": list[str], "nav_warnings": list[str]}` 同步渲染于 JSON 与 Markdown 页眉/页脚；补 **`:1130-1133`** Wave 2 `worker_slot`/`total_workers` 参数；修正 **`:1151`** 同时审计 Wave 1 与 Wave 2 PNG。
4. **`y700_compare_and_calibrate.py:495-506`**：保留并透出已解析的 `RE_DW8_VK` 组 `8..11`（`depth_dc`, `dram_saved_mb`, `fdm`, `cpu_only`）。
5. **`y700_parallel_runner.py` & `dw8_y700_matrix.json`**：接入 `check_dw8_assets.py` 硬失败预检，补齐双波次预热 env、`S3b` 与 `--state-script`（同步导出补丁至 `tools/sim/patches/y700_sim_kit_phase_a.patch`，`#24`）。

**全分片硬阻断判定规则**：任一必须分片满足以下任一条件即判 **`FAIL`**：`len(vk_frames) == 0`、`d3d9_stats_seen == False`、`premature_exit == True`、`peak_draws < min_peak_draws`、`max_vuid > 0`、`max_sim_viol > 0`、Wave 2 `max_pso_misses > 0`、Wave 2 `peak_draws < 0.70 * wave1_peak_draws`。（注：对于 `S2`/`S4` 满足 `80 <= peak_draws < 500`，不阻断 Phase A `overall_pass`，但必须显式出现在 `verdict.nav_warnings` 与报告顶部提示条中。）

### 8.2 Wave 物理目录隔离与 `_vcomp_fork == 0` 双轨策略（`S3` / `S3b_XLCombat_ForceOMP1`）

目录隔离 `wave1_cold/<shard_id>/` 与 `wave2_warm/<shard_id>/` 已建成，报告须并排展示双波次指标。

**`_vcomp_fork == 0` 源码铁证**：[dw8_chunk_011.c:51314-51406](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_011.c#L51314-L51406) 证实零售版 `00499E41` 初始化成功跳转 `00499E84` 后，**`00499E93: mov byte ptr [eax+0x34], bl` 主动将 `g_ktgl_ctx->use_omp` 写回 `0`**。因此：
- **默认 `S3`（`DW8_KTGL_FORCE_OMP=0`）**：诚实标注 `"vcomp_mode": "RETAIL_ST_COLLISION"`，要求 `omp_get_num_procs >= 3`，新增 `[vcomp] KTGL: ktgl_ctx=0x%08X ktgl_use_omp=%d`。
- **实验分片 `S3b_XLCombat_ForceOMP1`（`DW8_KTGL_FORCE_OMP=1`）**：仅在 `rd32(GVA(ctx)) == GVA(0x00A1D5F0u)` 虚表守卫成立时写 `use_omp = 1u`；硬门禁：`_vcomp_fork > 0`、`mt > 0`、`unique_tasks >= 1`、`vuid==0`、`sim_viol==0`、零死锁且 `peak_draws` 在 `S3` 的 `±10%` 内。

### 8.3 安全状态探针 `dw8_probe_safe_rd32`、定量状态阈值与 `--state-script` 完整 EBNF（`#18`）

#### (1) 客机内存状态探针地址表（已核验源码语义）

| 客机 VA | 类型 | 已核验源码语义 |
| :--- | :--- | :--- |
| `0x00AAEEF4` | `uint32_t ptr` | `world_mgr`（`!=0` 处于 3D 关卡，[dw8_chunk_000.c:124491](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_000.c#L124491)） |
| **`world_mgr + 0x08`** | `uint32_t ptr` | 持久态 **`collision_mgr`**（[dw8_chunk_075.c:3356](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_075.c#L3356)） |
| `0x00AAEDFE` | `uint8_t` | **【禁用】瞬态标志**（`:3347` 置 1，`:3377` 清 0） |
| `0x00AAF1D4` | `uint32_t ptr` | `g_ktgl_ctx`（`+0x34` = `use_omp`，[dw8_chunk_011.c:51326, :51406](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_011.c#L51406)） |
| `0x00AAECF0` / `0x00AAECE8` | `ptr` / `u8[2]` | UI 上下文 / P1,P2 激活标志（[dw8_chunk_000.c:5811, :5819-5824](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_000.c#L5811)） |

- **挂接点修正**：`dw8_d3d9_get_last_frame_draws()` **已存在于 [d3d9_shim.c:477-479](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L477-L479)**；仅需在 [dshow_shim.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/video/dshow_shim.c) 新增 3 行 `dw8_dshow_is_playing()`（遍历 `g_graphs[]`，`:242`）。`dw8_input_script_tick()`（[dinput8_shim.c:1179](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/input/dinput8_shim.c#L1179)，由 [d3d9_shim.c:4099](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L4099) 调用）第 **`:1180`** 行存在 `if (g_script_ev_count == 0) return;` 早退守卫——**必须放宽为 `if (g_script_ev_count == 0 && g_state_rule_count == 0) return;`** 并在 `dw8_dinput8_shutdown()`（`:1222`）清空规则状态。
- **`main_exit_jb` 行号纠偏**：[host_pc/main.c:566-575](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/main.c#L566-L575)（非 `:479`）。

#### (2) `dw8_probe_safe_rd32(va, &out)` 指针安全校验（严防探针自身 `SIGSEGV`）

经核查，现有 [mem.c:283-293](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/core/mem.c#L283-L293) 的 `dw8_mem_check_guest_range()` 仅检查 `< DW8_HEAP_END`，**未检查下界 `DW8_IMAGE_BASE`、4 字节对齐及页已提交状态**。状态探针每帧解引用 `world_mgr` 与 `world_mgr + 0x08` 时，必须统一经由 `dw8_probe_safe_rd32()` 读取：

```c
/* Uses DW8_IMAGE_BASE = 0x00400000u and DW8_HEAP_END = 0x80000000u from runtime/core/mem.h:25,42 */
static int dw8_probe_safe_rd32(uint32_t va, uint32_t *out) {
    if (!out) return 0;
    *out = 0u;
    if (va < DW8_IMAGE_BASE || va > (DW8_HEAP_END - 4u)) return 0;
    if ((va & 3u) != 0u) return 0;                          /* strict 4-byte alignment */
    if (dw8_mem_check_guest_range((uint64_t)va, 4u) != 0) return 0;
    if (!dw8_mem_is_committed(va, 4u)) return 0;            /* mem.c page-commit bitmap / range check */
    *out = rd32(va);
    return 1;
}
```

#### (3) 5 个状态的精确定量判定表达式（自上而下互斥短路求值）

设每帧采集变量：`fmv = dw8_dshow_is_playing()`、`draws = dw8_d3d9_get_last_frame_draws()`、`world_ok = dw8_probe_safe_rd32(0x00AAEEF4u, &world_va)`、`col_ok = (world_ok && world_va != 0u) ? dw8_probe_safe_rd32(world_va + 0x08u, &col_va) : 0`、`ui_ok = dw8_probe_safe_rd32(0x00AAECF0u, &ui_va)`。

| 优先级 | 状态枚举 | 精确定量判定表达式 | 语义说明 |
| :---: | :--- | :--- | :--- |
| **1** | **`BOOT_FMV`** | `fmv == 1` | 任意 `dshow_graph_t` 处于播放态（含启动 Logo/过场 FMV） |
| **2** | **`COMBAT_PEAK`** | `fmv == 0 && world_ok && world_va != 0u && col_ok && col_va != 0u && draws >= 1000u` | 3D 关卡 + 持久 `collision_mgr` 存活且高密度同屏绘制（`>= 1000 draws`） |
| **3** | **`WORLD_3D_ACTIVE`** | `fmv == 0 && world_ok && world_va != 0u && col_ok && col_va != 0u && draws >= 150u && draws <= 999u` | 3D 关卡/营地/轻度探索活跃（`150..999 draws`） |
| **4** | **`MENU_2D`** | `fmv == 0 && (!world_ok \|\| world_va == 0u \|\| !col_ok \|\| col_va == 0u) && ui_ok && ui_va != 0u && draws >= 1u && draws < 150u` | 主菜单、势力/模式选择、战前准备或鉴赏 2D UI |
| **5** | **`LOADING_OR_PREP`** | 上述均不满足（包括 `world_va != 0` 但 `col_va == 0`、`draws == 0` 黑屏过渡、或探针读取未提交页） | 加载过渡、场景切换或初始化准备期 |

*(安全兜底：`dw8_probe_safe_rd32` 任意失败仅将对应 `*_ok` 置 `0`，绝不崩溃；连续切换状态须满足 `STABLE_FRAMES` 去抖。)*

#### (4) `--state-script` 完整 EBNF 语法、合法动作枚举与启动期硬校验

```ebnf
script      = rule { ( "\n" | ";" ) rule } ;
rule        = "WHEN" ws state { ws clause } ws "->" ws action ;
state       = "BOOT_FMV" | "MENU_2D" | "LOADING_OR_PREP"
            | "WORLD_3D_ACTIVE" | "COMBAT_PEAK" | "ANY" ;
clause      = "STABLE_FRAMES" ws ">=" ws uint
            | "COOLDOWN"      ws ">=" ws uint
            | "MAX_FIRES"     ws uint
            | "FRAME"         ws ">=" ws uint
            | "DRAWS"         ws ">=" ws uint ;
action      = key_action | btn_action | pov_action | axis_action | "NOOP" ;
key_action  = "KEY"  ":" key_name  ":" hold_frames ;
btn_action  = "BTN"  ":" btn_name  ":" hold_frames ;
pov_action  = "POV"  ":" pov_dir   ":" hold_frames ;
axis_action = "AXIS" ":" axis_name ":" signed_int16 ":" hold_frames ;
key_name    = "SPACE" | "RETURN" | "ESCAPE" | "UP" | "DOWN" | "LEFT" | "RIGHT"
            | "J" | "K" | "L" | "I" | "W" | "A" | "S" | "D" | "F12" ;
btn_name    = "A" | "B" | "X" | "Y" | "LB" | "RB" | "START" | "BACK" | "L3" | "R3" ;
pov_dir     = "N" | "NE" | "E" | "SE" | "S" | "SW" | "W" | "NW" ;
axis_name   = "LX" | "LY" | "RX" | "RY" | "LT" | "RT" ;
hold_frames = uint ;          (* 必须满足 1 <= hold_frames <= 600 *)
uint        = digit { digit } ;
signed_int16 = [ "-" ] uint ; (* 必须满足 -32768 <= val <= 32767 *)
ws          = " " { " " } ;
```

- **解析与错误行为（硬门禁）**：允许 `#` 行注释与空行；每脚本最多 `DW8_MAX_STATE_RULES = 64` 条规则；**任何语法错误、未知状态名/动作名/按键枚举、`hold_frames` 越界、整数溢出或超限规则数，均在启动解析阶段向 `stderr` 打印精确行号/列号并立即 `exit(2)`**，严禁静默忽略错误规则。
- **确定性执行语义**：默认 `STABLE_FRAMES >= 3`、`COOLDOWN >= 30`、`MAX_FIRES = 1`（省略时）；动作通过既有 `dw8_input_inject_*` 通道触发并在 `hold_frames` 归零后自动释放，彻底消除 `S6` 盲发 `UP` 退游与 `S3` W2 时序漂移。

### 8.4 `D-08` 离线单测套件（`tools/sim/test_phase_a_gates.py`）

1. `test_check_dw8_assets`：4 组断言（全量 PASS、删 `H00001.bin`、截空 `H00010.bin`、删 `DW8_DLC_03.dpk` 均 exit `2`）。
2. `test_audit_sim_quality_fixtures`：回放**仓内版本化夹具 `tests/fixtures/phase_a_logs/`**（校验 `SHA256SUMS`，`#24`），精确还原 **`342` 次 `pso_misses`** 与 `prewarm_pso=208`；逐项变异（空 `vk_frames`、缺 `Stats:`、`premature_exit`、`S3 peak=82`、`S5 peak=500` 须 FAIL、`S2/S4 peak=120` 须 PASS 且记 `nav_warnings`、`S2/S4 peak=40` 须 FAIL、`vuid=1`、`sim_viol=1`、W2 `pso_misses=1`、W2 `peak` 骤降、`S3b` `_vcomp_fork=0`）100% 按契约判定且空帧返回 `null`；校验 `verdict` 单一权威性与 `13/41`。
3. `test_state_script_ebnf_and_probe`：验证合法 EBNF 解析、8 组非法语法启动即 `exit(2)`、`dw8_probe_safe_rd32` 拦截 `< DW8_IMAGE_BASE` / `>= DW8_HEAP_END - 4` / 非对齐 / 未提交页不崩溃，以及 5 状态边界（`draws=149/150/999/1000`）。
4. `test_y700_preload_coexist`：8 线程并发 `dlsym`、`pathname=NULL`/`symbol=NULL` 安全性、TB323FU 陷阱返回值、Lavapipe `LD_PRELOAD` 冒烟 `rc=0, vuid=0, sim_viol=0`。

---

## 第 9 章：工作包 WP-A6 — 本地全链路可观测性、`-ffixed-x28` 安全崩溃取证与 BOLT 符号化架构（`GAP-P0-09`, `D-10`）

> [!CAUTION]
> **CRITICAL ABI 安全红线（`-ffixed-x28` vs 异步信号处理器）**：当前 [android/app/src/main/cpp/CMakeLists.txt:57,190](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt#L57) 对 `dw8_runtime` 启用 `-ffixed-x28`，且 [cmake/m1_sources.cmake:10](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/cmake/m1_sources.cmake#L10) 将 `DW8_USE_FIXED_X28=1` 加到 **`PUBLIC` `DW8_MOD_COMPILE_DEFS`**（经 [android/app/src/main/cpp/CMakeLists.txt:182](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt#L182) 与根目录 [CMakeLists.txt:121](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/CMakeLists.txt#L121) 向下游传播，污染了 `dw8recomp`）；[build_apk.sh:87](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L87) 亦将 `-ffixed-x28 -DDW8_USE_FIXED_X28=1` 嵌入全局 `ISA_FLAGS`。当崩溃发生在 `libc.so`、`vulkan.adreno.so`、`libSDL2.so`、ART 或 `jni_bridge.cpp` 时，**`x28` 不是 `g_dw8_mem_base`**！同时 [seh_unwinder.c:88-107](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/win32/seh_unwinder.c#L88-L107) 的 `dw8_seh_is_valid_handler()` 持有 `pthread_mutex_lock(&g_safeseh_lock)`，`dw8_seh_raise_exception()`（`:228-293`）调用 `fprintf()`/`dispatch()`，`dw8_seh_push_frame()`（`:110`）全仓 **`0` 调用者**——**严禁在信号处理器中直接调用 SEH 逻辑或解引用 `dw8_x28_base`**。

### 9.1 `-ffixed-x28` 全量 TU 边界审计、安全崩溃处理器与二进制静态门禁

#### 9.1.1 全仓 `-ffixed-x28` 编译边界权威表

| 目标 / 模块 | 涵盖翻译单元（TU） | ARM64 `x28` 编译标志 | `DW8_USE_FIXED_X28` | 文件头硬断言 / 说明 |
| :--- | :--- | :--- | :--- | :--- |
| **`dw8_runtime`**（静态库） | `runtime/core/*.c`（含 `dispatch.c` 跳板）、`hooks/`、`sim/y700_sim.c`、`win32/*.c`、`vcomp/`、`d3d9_bridge/*`、`audio/`、`video/`、`input/`、`ktgl_hook/`、`vk_adreno/`、`tools/shader_lift/`、`sched/` | **`-ffixed-x28`**（`ISA_X28_FLAGS`） | **`PRIVATE` `DW8_USE_FIXED_X28=1`** | [cpu.h:37-39](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/core/cpu.h#L37-L39) 声明 `register uint8_t *dw8_x28_base __asm__("x28")`；跨边界调用走 [dw8_abi.h:244-251](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/core/dw8_abi.h#L244-L251) 跳板 |
| **`libdw8_lifted_arm64.a`** | `generated/chunks/dw8_chunk_*.c` + `dw8_lifted_table.c` | **`-ffixed-x28`**（`build_android_arm64.sh:34`） | **`-DDW8_USE_FIXED_X28=1`** | 全部客体反编译代码依赖 `x28` 缓存 `g_dw8_mem_base` |
| **`dw8_pgo_harness.c`** | [build_apk.sh:182](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L182) `PGO_C_SRCS` 末尾 | **`-ffixed-x28`**（`ISA_X28_FLAGS`） | **`-DDW8_USE_FIXED_X28=1`** | 直接驱动客体入口，与 `dw8_runtime` 保持一致 |
| **`dw8recomp`**（动态库边界） | `jni_bridge.cpp`、`runtime/debug/dw8_crash_handler.c`、`runtime/debug/dw8_ring_log.c` | **严禁 `-ffixed-x28`**（仅 `ISA_BASE_FLAGS`） | **严禁定义（`0` 污染）** | **三文件顶部必须显式写入**：`#ifdef DW8_USE_FIXED_X28` / `#error "Must compile without -ffixed-x28"` / `#endif` |
| **第三方预编译库** | `libSDL2.so`、`libFAudio.a`、`libFFmpeg*.a`、`libc++_shared.so` | **无 `-ffixed-x28`** | 无 | 调用方必须经 `DW8_X28_ENTER_HOST()` / `DW8_X28_EXIT_HOST()` 或 [dispatch.c:649-687](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/core/dispatch.c#L649-L687) 恢复 |

**构建脚本与 CMake 精确整改（缺陷 `#5`）**：
1. **`cmake/m1_sources.cmake:10` & `android/app/src/main/cpp/CMakeLists.txt:182`（含根 `CMakeLists.txt:112-125`）**：将 `DW8_USE_FIXED_X28=1` 从 `PUBLIC` `DW8_MOD_COMPILE_DEFS` 移出，改为仅通过 `target_compile_definitions(dw8_runtime PRIVATE DW8_USE_FIXED_X28=1)`（仅在 `ANDROID OR CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$"` 下生效）注入 `dw8_runtime`，彻底斩断向 `dw8recomp` 的宏污染。
2. **`build_apk.sh:87, 182`**：将单一 `ISA_FLAGS` 拆分为两个正交变量：
   ```bash
   ISA_BASE_FLAGS="-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 -gdwarf-4 -gline-tables-only -fno-omit-frame-pointer"
   ISA_X28_FLAGS="${ISA_BASE_FLAGS} -ffixed-x28 -DDW8_USE_FIXED_X28=1"
   ```
   `PGO_C_SRCS`（`build_apk.sh:182`）与 `PGO_CXX_SRCS` 中属于 `dw8_runtime` / `dw8_pgo_harness.c` 的 TU 用 `$ISA_X28_FLAGS`；若 Stage-1 PGO harness 链接 `dw8_crash_handler.c` 或 `dw8_ring_log.c`，必须放入独立的 `PGO_NO_X28_C_SRCS` 数组并使用 **`$ISA_BASE_FLAGS`**（另加 `-Wframe-larger-than=4096`）。
3. **`run_arm64_qemu_test.sh:6, 129-130, 178`**：同步将 `:129` `ISA_FLAGS` 拆分为 `ISA_BASE_FLAGS` / `ISA_X28_FLAGS`；`dw8_crash_handler.c` 与 `dw8_ring_log.c` 以 `ISA_BASE_FLAGS` 单独编译（严禁加 `-ffixed-x28`），其余 `runtime/` 对象与 `dispatch.c`（`:178`）统一对齐 `ISA_X28_FLAGS`。

#### 9.1.2 `tools/android/check_x28_abi.py` 二进制静态硬门禁（缺陷 `#5`）

在 `build_apk.sh`、`android/app/src/main/cpp/CMakeLists.txt` `POST_BUILD` 与 `run_arm64_qemu_test.sh` 中新增并强制执行 `tools/android/check_x28_abi.py`（依赖 NDK `llvm-objdump` / `llvm-nm`）：
- **门禁 A（`dw8_runtime` + `libdw8_lifted_arm64.a` 全部 `.o`）**：执行 `llvm-objdump -d --disassemble`，扫描所有目的操作数为 `x28` / `w28`（含 `mov`/`add`/`sub`/`ldr`/`ldp`/`adrp`/`str` 回写等）的指令。**除 `dispatch.c` 跳板白名单函数（`dw8_x28_enter_host`、`dw8_x28_exit_host`、`dw8_x28_reload_base`、`dw8_x28_ensure_base`、`dispatch` `:649-687`）外，任何写/破坏 `x28` 的指令直接判构建失败（`exit 1`）**。
- **门禁 B（无 `-ffixed-x28` 的 `dw8recomp` 目标文件）**：扫描 `jni_bridge.cpp.o`、`dw8_crash_handler.c.o`、`dw8_ring_log.c.o` 的符号表与反汇编，**断言零引用 `dw8_x28_base`**（且编译命令行不含 `-ffixed-x28` / `-DDW8_USE_FIXED_X28`）。
- **门禁 C（宏污染兜底）**：预处理测试 `clang -dM -E` 对 `dw8recomp` 目标断言未定义 `DW8_USE_FIXED_X28`。

#### 9.1.3 安全崩溃处理器（`runtime/debug/dw8_crash_handler.h/.c`）硬性契约

**必须满足的 6 条硬性实现约束**：
1. **编译隔离与栈帧上限**：`dw8_crash_handler.c` 与 `dw8_ring_log.c` 加入 `dw8recomp`（**非 `dw8_runtime`**），**不加 `-ffixed-x28`**，文件顶部显式 `#ifdef DW8_USE_FIXED_X28 #error "Must compile without -ffixed-x28" #endif`；`dw8_crash_handler.c` 强制加 **`-Wframe-larger-than=4096`**（保证所有信号路径及辅助函数单帧栈开销 **`< 4 KiB`**，严禁在处理器内定义大型局部数组）。
2. **禁止 `x28` 访存**：信号上下文中严禁触碰 `dw8_x28_base`、`DW8_PTR()`、`rd32()`、`wr32()`；仅从 `((const ucontext_t *)uctx)->uc_mcontext.regs[28]` 读取中断瞬间 `x28`，与普通 `_Atomic(uint8_t *)` 全局 `g_dw8_mem_base` 比对记录 `x28_is_guest_base=0|1`（并兼容 HWASan TBI：先剥离高位标签再比较 `si_addr ∈ [untag(base), untag(base) + DW8_HEAP_END)`）。
3. **无锁客体上下文与预捕获栈边界**：用 relaxed atomic `_Thread_local CPU *g_tls_active_cpu` 跟踪当前客体 `CPU*`；线程启动时**预先捕获**栈上下界 `[stack_lo, stack_hi]`，信号内严禁调 `pthread_getattr_np()`，仅沿 `-fno-omit-frame-pointer` FP 链表在 `[stack_lo, stack_hi]` 内做有界回溯（上限 `64` 帧）。
4. **`sigaltstack` 分层栈预算（缺陷 `#14`）**：
   - **第三方线程**（AAudio 回调、FFmpeg 内部工作线程、Adreno/EGL 驱动线程、ART/Binder 线程）：**严禁覆写其栈**，安全复用 Android Bionic 默认 `sigaltstack`（依赖 `-Wframe-larger-than=4096` 确保绝不爆栈）。
   - **自有线程**（`DW8_Main`、`DW8_LogPipe`、`DW8_StopEsc`、`DW8_Rumble`、`DW8_Telemetry`、`DW8_VkEnc`、`DW8_VCOMP_*`、`DW8_Aud*`、`DW8_FFmpeg*`、`DW8_Extract`、`DW8_Watchdog` 及全部 Win32 `CreateThread` 线程）：在线程入口显式安装/扩容 **`64 KiB`（`65536 B`，按页对齐 `mmap` + 保护页可选）** `sigaltstack`。
5. **运行时 `SIGRTMIN` 信号编号与 SEH 解耦（缺陷 `#14`）**：
   - 用 `sigaction(SA_SIGINFO | SA_ONSTACK)` 捕获致命信号 `SIGSEGV` / `SIGBUS` / `SIGILL` / `SIGFPE` / `SIGABRT` / `SIGTRAP`；
   - **看门狗信号严禁写死数字**，统一经由运行时函数取得：
     ```c
     int dw8_watchdog_signum(void) {
         int sig = SIGRTMIN + 2;
         if (sig > SIGRTMAX) return -1; /* 启动期断言并降级为仅记录状态 */
         return sig;
     }
     ```
     注：v2.0 文中曾临时写为 `SIGRTMIN+3`；v2.1 统一定版为运行时 `dw8_watchdog_signum()`（**`SIGRTMIN + 2` 且校验 `<= SIGRTMAX`**）。
   - **Phase A 绝不从信号处理器调 `dw8_seh_raise_exception()`**（硬件异常转客体 SEH 留 Phase C `GAP-P1-18`）。
6. **致命信号链式交还协议（兼容 `libsigchain` / `tombstoned`，缺陷 `#14`）**：
   安装前将旧处理器完整保存至 `static struct sigaction g_old_act[NSIG]`。无锁转储落盘（`write()` + `fsync` 尽力而为）完成后，严格按如下协议交还，绝不静默吞没或引发二次崩溃：
   ```c
   static void dw8_chain_or_reraise_fatal(int sig, siginfo_t *info, void *uctx) {
       const struct sigaction *old = (sig > 0 && sig < NSIG) ? &g_old_act[sig] : NULL;
       /* 若是可重入/同步致命信号，先恢复默认防无限自触发 */
       if (old && (old->sa_flags & SA_SIGINFO) &&
           old->sa_sigaction != NULL && old->sa_sigaction != dw8_fatal_sig_handler) {
           /* 兼容 Android ART libsigchain / tombstoned / HWASan 链式处理器 */
           old->sa_sigaction(sig, info, uctx);
           return;
       }
       if (old && !(old->sa_flags & SA_SIGINFO) &&
           old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN &&
           old->sa_handler != (void (*)(int))dw8_fatal_sig_handler) {
           old->sa_handler(sig);
           return;
       }
       struct sigaction dfl;
       memset(&dfl, 0, sizeof(dfl));
       dfl.sa_handler = SIG_DFL;
       sigaction(sig, &dfl, NULL);
       /* 使用 tgkill 精准投递回当前崩溃线程，供 debuggerd/tombstoned 捕获正确 TID 与寄存器 */
       long tid = syscall(SYS_gettid);
       syscall(SYS_tgkill, getpid(), tid, sig);
   }
   ```
   *(注：`dw8_fatal_sig_handler` 使用 `_Atomic int g_in_fatal_dump` 按线程防重入；若同一线程二次触发，直接走 `SIG_DFL` + `tgkill`。)*

**纯异步信号安全转储字段**（预开 FD + 静态全局缓冲，零 `malloc`、零锁、零 `stdio`，仅 `write()` + 手写 hex）：
- `build_id`（`NT_GNU_BUILD_ID`）、`sig` / `si_code` / `si_addr`、`tid` / `thread_name`、`x28_is_guest_base`（`0|1`）、`telemetry_source`；
- 主机寄存器（ARM64 `x0..x30/sp/pc/pstate` 或 x86_64 通用寄存器/`rip`/`rsp`/`rbp`）；
- `-fno-omit-frame-pointer` 原生调用栈（直调 `L_00XXXXXX` 即客体调用链）；
- 客体 `CPU*` 快照（`eax..edi/esp/ebp/eip/eflags` 与 x87 栈顶）；
- 游戏快照：帧号、`world_mgr` / `collision_mgr`、最近 **32 个** VFS/LINKDATA 打开 ID、最近 **64 次** D3D9/Vulkan 调用环、最近 GPU 面包屑槽位。

---

### 9.2 `8 MiB` `mmap(MAP_SHARED)` 持久化环形日志、记录帧头格式、看门狗豁免与异步 `hitches.jsonl`

#### 9.2.1 `8 MiB` 环形缓冲头与每条记录帧头格式（缺陷 `#12`）

```c
#define DW8_RING_LOG_BYTES   (8u * 1024u * 1024u) /* 8 MiB, files/diagnostics/dw8_ring.log */
#define DW8_RING_MAGIC       0x31474C52u          /* "RLG1" */
#define DW8_RING_REC_RESERVED  0u
#define DW8_RING_REC_COMMITTED 1u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity;          /* payload bytes = DW8_RING_LOG_BYTES - 64 */
    uint32_t reserved;
    _Atomic uint64_t write_off; /* monotonic CAS byte cursor */
    _Atomic uint32_t wrap_gen;
    uint8_t  pad[36];
} dw8_ring_header_t; /* 64 B cacheline-aligned */

/* 每条记录固定 20 B 紧凑帧头（无隐式填充），紧跟 (rec_len - 20) B payload */
typedef struct __attribute__((packed)) {
    uint16_t rec_len;        /* 本记录总字节数（含 20 B 帧头），按 4 B 对齐 */
    uint16_t state_flag;     /* 0 = RESERVED（正在写/崩溃截断）, 1 = COMMITTED（完整） */
    uint32_t seq_no;         /* 单调递增序号，用于识别回卷覆盖与乱序 */
    uint64_t ts_mono_ns;     /* CLOCK_MONOTONIC 纳秒时间戳 */
    uint32_t payload_crc32c; /* payload（rec_len - 20 B）的 CRC32C 校验和 */
} dw8_ring_rec_hdr_t;

_Static_assert(sizeof(dw8_ring_header_t) == 64u, "ring header must be 64 B");
_Static_assert(sizeof(dw8_ring_rec_hdr_t) == 20u, "record header must be 20 B");
```

- **两阶段无锁写入协议**：`ftruncate(8 MiB)` + `mmap(PROT_READ|PROT_WRITE, MAP_SHARED)`（**即使 `SIGKILL`/LMK 瞬间强杀，已写页仍留在内核页缓存中不丢失**）。写端：① CAS 预留 `rec_len`（4 B 对齐，单条上限 `4096 B`）并将 `state_flag` 置 **`0`（`RESERVED`）**；② 写入 `seq_no`、`ts_mono_ns`、拷贝 payload 并计算 `payload_crc32c`；③ 执行 `__atomic_store_n(&hdr->state_flag, 1u, __ATOMIC_RELEASE)` 原子提交为 **`1`（`COMMITTED`）**。
- **解析器崩溃半截记录容错规则（`symbolize_crash.py` 与诊断导出器）**：按游标遍历 payload，遇到以下任一情况均**绝不终止或乱码**：
  - `state_flag == 0`（崩溃时未完成提交）或 `payload_crc32c` 校验失败：若 `rec_len >= 20` 且按 4 B 对齐且不越过 `capacity`，则按 `rec_len` **安全跳过**并在输出流标记 `[truncated_record seq=<seq_no> len=<rec_len> flag=<flag>]`；
  - 若 `rec_len < 20`、未 4 B 对齐或越界（遭遇极端回卷覆盖）：步进 4 B 重新同步搜索下一合法已提交记录，同时累计 `truncated_count` 供报告审计。

#### 9.2.2 `DW8_Watchdog` 完整 7 类豁免位掩码（缺陷 `#14`）

`DW8_Watchdog` 独立线程每 **`250 ms`** 轮询 `DW8_Main` / `DW8_Render` / `DW8_VkEnc` 原子心跳；当任一受监控线程心跳停滞 **`> 2,000 ms`** 且当前有效豁免位掩码为 `0` 时，通过运行时 **`dw8_watchdog_signum()`**（`SIGRTMIN + 2`）向卡死线程投递信号，无锁采集栈与状态落盘至 `files/diagnostics/hang_<ts>.txt`；Kotlin `Looper` 同步以 **`2,500 ms`** 阈值监测主线程 UI 阻塞。

```c
/* 看门狗豁免位掩码（全部 7 类完整定义） */
typedef enum {
    DW8_WD_EXEMPT_NONE        = 0u,
    DW8_WD_EXEMPT_PAUSED      = 1u << 0, /* 应用退后台 / 用户暂停（无时长上限） */
    DW8_WD_EXEMPT_SURFACE_LOST= 1u << 1, /* ANativeWindow 销毁/重建期（无时长上限） */
    DW8_WD_EXEMPT_VFS_EXTRACT = 1u << 2, /* 预热资源/缓存首次解包期（无时长上限） */
    DW8_WD_EXEMPT_PSO_PREWARM = 1u << 3, /* PSO 预热编译（硬上限 <= 60 s） */
    DW8_WD_EXEMPT_FMV_PLAYING = 1u << 4, /* HD FMV 播片期（dw8_dshow_is_playing()==1） */
    DW8_WD_EXEMPT_SAVE_IO     = 1u << 5, /* 原子存档落盘与外部 10 槽备份（硬上限 <= 10 s） */
    DW8_WD_EXEMPT_DRS_RESIZE  = 1u << 6, /* DRS 切档重建 RT/排空在途帧（硬上限 <= 5 s） */
} dw8_wd_exempt_t;
```

| 豁免位掩码 | 触发入口 / 对应模块 | 超时上限 | 到期仍未清除行为 |
| :--- | :--- | :---: | :--- |
| `PAUSED` | `nativeSetAppPaused(true)` / `g_pause_reasons & APP` | 无 | 持续豁免直至恢复 |
| `SURFACE_LOST` | `nativeSetSurface(null)` 至重建租约就绪 | 无 | 持续豁免直至新表面绑定 |
| `VFS_EXTRACT` | 首次启动资源/预热包解包线程 | 无 | 持续豁免直至解包退出 |
| `PSO_PREWARM` | `prewarm_builtin_psos` / 管线预编译循环 | **`<= 60 s`** | 超时自动失效并触发 `hang_<ts>.txt`（防真死锁被掩盖） |
| `FMV_PLAYING` | `dw8_dshow_is_playing() == 1` | 无（按播片心跳） | 退出播片立即清除 |
| `SAVE_IO` | `dw8_atomic_write_file` 存档 / 10 槽备份镜像 | **`<= 10 s`** | 超时自动失效并触发卡死转储 |
| `DRS_RESIZE` | 第 5 章 `drs_changed` 重建 RT / `vkDeviceWaitIdle` | **`<= 5 s`** | 超时自动失效并触发卡死转储 |

*(注：带上限的 3 类豁免记录各自 `enter_ts_mono_ns`，`DW8_Watchdog` 每次轮询先核验是否超时，超时位视作无效，杜绝死锁永不告警。)*

#### 9.2.3 异步 `>50 ms` 卡顿帧取证（`hitches.jsonl`，缺陷 `#12`）

**严禁在渲染线程执行 `fopen`/`write`/`fflush` 同步写盘！** 采用生产者-消费者无锁分离设计：
```c
#define DW8_HITCH_RING_CAP 256u
typedef struct {
    uint64_t ts_ns;
    uint32_t frame;
    float    dt_ms;
    uint32_t world_va;
    uint32_t col_va;
    uint32_t fdraws;
    uint32_t pso_misses_delta;
    uint32_t vfs_bytes_delta;
    int32_t  drs_level;
    int32_t  gpu_temp_mc; /* 遥测源不可用时必须写 -1，严禁假 0 */
    int32_t  bat_temp_mc; /* 遥测源不可用时必须写 -1，严禁假 0 */
    uint8_t  telemetry_source; /* 对应 §9.3.2 枚举 */
    uint8_t  pad[3];
} dw8_hitch_event_t;
```
- **渲染线程（热路径）**：仅在 `dt_ms > 50.0f` 时向 `_Atomic uint32_t g_hitch_head` 对应的 `dw8_hitch_event_t[256]` 槽位执行无锁拷贝写入（满则丢弃最旧并递增 `dropped_hitches` 计数，耗费 `< 50 ns`）。
- **后台刷盘线程（`DW8_LogPipe` / 独立 flusher）**：每 **`250 ms`** 批量消费新槽位，格式化写入 `files/diagnostics/hitches.jsonl`，单行 JSON：
  `{"ts_ns":0,"frame":0,"dt_ms":0.0,"world_va":"0x0","col_va":"0x0","fdraws":0,"pso_misses_delta":0,"vfs_bytes_delta":0,"drs_level":0,"gpu_temp_mc":-1,"bat_temp_mc":-1,"telemetry_source":"DEGRADED"}`

---

### 9.3 纯 Vulkan 1.0 `vkCmdFillBuffer` GPU 面包屑合规化（严禁 `VK_AMD_buffer_marker`！）

> [!WARNING]
> **allowlist 核验与 Render Pass 禁令（缺陷 `#2`）**：经核对 [y700_sim.c:20-41](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/sim/y700_sim.c#L20-L41)（`k_builtin_allow_183`），Y700 **不包含任何 `VK_AMD_*` / `buffer_marker` 扩展**（`VK_AMD_*` 为 **`0`** 项），而 **`VK_EXT_device_fault` 在白名单第 `:41` 行**。任何 AMD 私有 buffer marker 调用均会直接触发 `y700_sim` 违规（`sim_viol > 0` / `SIGABRT`），**彻底禁用**。
> 同时，v2.0 原文提及在“关键 Draw 批”内调用 `vkCmdFillBuffer`，这在 Vulkan 规范下**严格非法**（违反 **`VUID-vkCmdFillBuffer-renderpass`**，且强行切碎 Adreno 840 TBDR GMEM tiling）。**严禁在 Render Pass 内（`b.rendering_active == 1`，参见 [vk_adreno_ops.cpp:1299, 1416-1433](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_ops.cpp#L1416-L1433)）或任何 Draw 批内调用 `vkCmdFillBuffer`！**

#### 9.3.1 Pass 边界 16 B 槽位设计与分级开关 `DW8_VK_BREADCRUMBS`

分配 **`64 KiB`（`4096` 槽 × `16 B`）** `HOST_VISIBLE | HOST_COHERENT` 环形缓冲（`VK_BUFFER_USAGE_TRANSFER_DST_BIT`）。**仅在 `vkCmdBeginRendering` 之前与 `vkCmdEndRendering` 之后**（严格确保 `b.rendering_active == 0`）写入一个 16 B 槽位：

```c
typedef struct {
    uint32_t frame_stage;            /* (frame & 0xFFFFu) << 16 | (pass_id & 0xFFu) << 8 | stage (0=PRE_BEGIN, 1=POST_END) */
    uint32_t pass_rt_mask;           /* color RT 槽位掩码 | (has_depth << 31) | (is_ui_pass << 30) */
    uint32_t last_vs_hash32;         /* 本 Pass 最近绑定的 VS 哈希（低 32 位） */
    uint32_t last_ps_hash32_or_draws;/* PRE_BEGIN: 0；POST_END: last_ps_hash32 或 (draw_cnt | 0x80000000u) */
} dw8_vk_breadcrumb_slot_t;          /* 16 B */
```

| 开关值 | 行为契约 | 性能与规范影响 |
| :--- | :--- | :--- |
| **`DW8_VK_BREADCRUMBS=0`** | 完全关闭 GPU 面包屑（仅保留 `VK_EXT_device_fault` 探测） | 零开销；紧急熔断回滚开关 |
| **`DW8_VK_BREADCRUMBS=1`**（**默认**） | **仅在 Pass 边界**（`vkCmdBeginRendering` 前 / `vkCmdEndRendering` 后）执行轻量 `vkCmdFillBuffer` 写入 16 B 槽位（4 × 4 B `uint32_t` 或单值打包），**不插入打断 Adreno TBDR tiling 的全局 `PIPELINE_STAGE_ALL_COMMANDS` 屏障** | 严格满足 `VUID-vkCmdFillBuffer-renderpass`；预期开销 **`< 0.05 ms/frame`** |
| **`DW8_VK_BREADCRUMBS=2`**（故障诊断） | 保留 Pass 边界轻量 GPU 写入，并**叠加 CPU 侧无锁 `dw8_vk_cpu_draw_ring[256]`**，记录每次 Draw 的 `(draw_idx, vs_hash32, ps_hash32)` 供崩溃/TDR 瞬间随 `dw8_crash_handler` 一并转储 | 不在 Render Pass 内发任何非法命令；仍严禁 `VK_AMD_*` |

- **`VK_EXT_device_fault` 探测**：该扩展**在** Y700 183 扩展白名单内（[y700_sim.c:41](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/sim/y700_sim.c#L41)、[vk_adreno_core.cpp:68](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L68)），但当前尚未加入 `candidate_exts`（[vk_adreno_core.cpp:1147-1157](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/vk_adreno/vk_adreno_core.cpp#L1147-L1157)）。Phase A 按能力探测加入并链入 `VkPhysicalDeviceFaultFeaturesEXT`，**在 Lavapipe/`dzn` 不支持时干净守卫跳过**；触发 `VK_ERROR_DEVICE_LOST` 时同步转储最后面包屑槽位、`dw8_vk_cpu_draw_ring`（若 `=2`）与 `vkGetDeviceFaultInfoEXT` 故障页信息。

#### 9.3.2 `dw8_telemetry.c` sysfs `EACCES` 诚实降级与归属界定（缺陷 `#19`）

> [!NOTE]
> **源码核验铁证**：[dw8_telemetry.c:29](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/sched/dw8_telemetry.c#L29) 默认将 `g_gov_state.level` 置为 `DW8_THERM_LEVEL_NORMAL`；[dw8_telemetry.c:50-93](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/sched/dw8_telemetry.c#L50-L93) 的 `read_direct_sysfs_str()` 在非仿真真机环境遇到 SELinux sysfs `EACCES` 时静默返回 `-1`，`read_tz_celsius()`（`:85-93`）随之返回 **`0.0f`**，导致 `battery_temp_c`/`skin_max_c`/`soc_ap_c`/`power_w` 全读作 `0.0f`（`:201-247`），使温控策略**永久卡死在虚假的 `NORMAL` 态**！

**Phase A / Phase B 精确归属边界（不打乱既有 50 个 GAP 编号）**：
- **纳入 Phase A `WP-A6`（`GAP-P0-09`）——诚实降级与基础推送**：
  1. 新增进程内遥测源标记枚举：`dw8_telemetry_source_t = { DW8_TEL_SRC_SIM, DW8_TEL_SRC_SYSFS, DW8_TEL_SRC_ANDROID_API, DW8_TEL_SRC_DEGRADED }`；
  2. `read_direct_sysfs_str()` 遇到 `EACCES` / `EPERM` 时使用 `_Atomic int` 控制**仅打印一次 `[DW8Telemetry] WARN: sysfs EACCES ... -> DEGRADED`** 告警，严禁刷屏；
  3. 温度字段不可用时：`hitches.jsonl` 的 `gpu_temp_mc`/`bat_temp_mc` **写 `-1` 而非假 `0`**；遥测快照置 `telemetry_valid = 0`，**温控状态不可知时严禁伪装报告 `NORMAL`**（日志/UI/诊断包统一显示 `DEGRADED / UNKNOWN`，且 `evaluate_governor_locked` 不得基于假 `0.0f` 误判“已冷却恢复”）；
  4. Kotlin 侧通过 `BatteryManager` 广播/轮询向原生层推送基础电池温度（`EXTRA_TEMPERATURE`，`0.1 °C`）与充电/旁路供电状态，使 `telemetry_source` 在 sysfs 被拒时可优雅切换为 `ANDROID_API`。
- **归入 Phase B `GAP-P1-12`**：完整 NDK `AThermal`（`AThermalManager_getCurrentThermalStatus` 等 `dlsym` 动态加载，API 30+）与真机双 USB-C 旁路电流校准。

---

### 9.4 `ApplicationExitInfo`（API 30 守卫 + Protobuf Tombstone）、一键诊断 ZIP 与 `debug-repro` HWASan 边界

#### 9.4.1 `ApplicationExitInfo` API 30 守卫、去重与 API 31+ Protobuf 解析（缺陷 `#13`）

- **`MainActivity.onCreate()` 守卫与去重**：因 [android/app/build.gradle.kts:17](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/build.gradle.kts#L17) 保持 `minSdk = 29`，所有 `ApplicationExitInfo` 调用**必须**包裹在 **`if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R)`**（API 30+）守卫内；查询 `ActivityManager.getHistoricalProcessExitReasons(packageName, 0, 5)`，区分 `REASON_CRASH_NATIVE`、`REASON_ANR`、`REASON_LOW_MEMORY`（LMK）、`REASON_CRASH`。
- **防重复弹窗去重**：持久化保存 **`last_handled_exit_ts`**（记录已提示/转存的最新 `info.timestamp`），仅处理 `info.timestamp > last_handled_exit_ts` 的退出事件，处理后立即原子更新，杜绝玩家每次冷启动重复弹窗。
- **二进制 Trace 转存与零依赖解析**：对 `REASON_CRASH_NATIVE`（API 31+ 返回 Protobuf 二进制 `traceInputStream`）原样流式转存为 `files/diagnostics/exit_<ts>.pb`（文本异常转存为 `exit_<ts>.txt`）并显示非阻塞提示条；`tools/debug/symbolize_crash.py` 内置**零第三方依赖的纯 Python Protobuf wire-format Tombstone 解析器**（支持 varint/length-delimited 字段解码提取 `build_id`、`signal`、`registers`、`backtrace` frame PCs）以及文本 `crash_<ts>.txt` / `hang_<ts>.txt` 解析器。
- **同时注册**：`Thread.setDefaultUncaughtExceptionHandler` 捕获未处理的 Kotlin/Java 异常并落盘。

#### 9.4.2 一键诊断 ZIP 与局内「标记问题」

- **一键导出诊断包**：启动器设置页 / 异常恢复条 / 局内快捷抽屉三处异步打包 `/sdcard/Download/DW8_Diag_<ts>_<buildid>.zip`（包含：崩溃/卡死转储、`dw8_ring.log`（含截断校验摘要）、`ApplicationExitInfo`/`.pb` trace、`hitches.jsonl`、遥测 CSV 与 `telemetry_source`、`dw8_config.ini`、驱动指纹与 `pipelineCacheUUID`、`build-id`、末帧 PNG、可选 `save.dat`）。
- **局内「标记问题」**：抽屉按钮或手柄 `Select+R3` 保存当前 PNG + 最近 30 s 日志切片 + 客体状态/shader 哈希至 `files/diagnostics/marks/`。

#### 9.4.3 单一权威出包流水线与 `build_apk.sh --variant debug-repro` HWASan 边界（缺陷 `#7`）

- **唯一权威出包流水线**：明确 **`tools/android/build_apk.sh` 为唯一权威 APK 打包流水线**；[android/app/build.gradle.kts](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/build.gradle.kts) 仅作 Android Studio / IDE 索引与代码同步用途（不得作为正式发包入口），由 `build_apk.sh` 静态校验两者 `versionName` 与签名配置一致。
- **`debug-repro` 变体通过 `build_apk.sh --variant debug-repro` 落地**（替代仅在 Gradle 声明的半成品 flavor），精确规格：
  1. **关闭 BOLT**（`ENABLE_BOLT=0`）；
  2. 编译期开启 **`-fsanitize=hwaddress -fno-omit-frame-pointer -O1 -gdwarf-4 -gline-tables-only`**（替代 Android ARM64 不可用的 TSan）；
  3. 在 `$APK_WORK/AndroidManifest.xml` 叠加注入 **`android:debuggable="true"`**（正式 `release` 变体保持关闭）；
  4. 打包 NDK 自带的 **`libclang_rt.hwasan-aarch64-android.so`** 至 `lib/arm64-v8a/`；
  5. 打包 **`lib/arm64-v8a/wrap.sh`**（权限严格设为 **`0755`**，配置 `LD_HWASAN=1` 与 `HWASAN_OPTIONS=halt_on_error=0:log_path=...`），并支持 `adb` 侧挂载 `libVkLayer_khronos_validation.so`。
- **HWASan TBI 与 32-bit 客体 VA 兼容性原理**：ARM64 HWASan 利用硬件 **TBI（Top Byte Ignore，bits `[63:56]`）** 给宿主指针打标签；客体地址空间为平坦 `4 GiB`，所有客体 VA 均为无标签 `uint32_t`，访存通过 `(uint8_t *)(base + (uint64_t)(uint32_t)va)` 运算——**`uint32_t` 零扩展绝对不触碰 `g_dw8_mem_base` 的 `[63:56]` 标签位**。唯一需防御的位置是崩溃处理器比较 `si_addr` 与 `[base, base + DW8_HEAP_END)`，须对两侧统一执行 `((uintptr_t)p & 0x00FFFFFFFFFFFFFFull)` 去标签后再做范围判断。
- **Phase A 验证边界**：Phase A 阶段**仅验证 `debug-repro` APK 的打包完整性**（`libclang_rt.hwasan-aarch64-android.so` 存在、`wrap.sh` 为 `0755`、`android:debuggable="true"`、符号表完整且未跑 BOLT）；**HWASan 真机实跑留待 `Gate-HW0`**。

---

### 9.5 `-Wl,--build-id=sha1`、`-gdwarf-4` 锁定、BOLT `--update-debug-sections` 与匹配率门禁

1. **构建标志补齐与 `-gdwarf-4` 显式锁定（缺陷 `#15`）**：
   - **`-Wl,--build-id=sha1`** → [android/app/src/main/cpp/CMakeLists.txt:234](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt#L234) 与 [build_apk.sh:286](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L286)（`CMAKE_SHARED_LINKER_FLAGS`）；
   - **`-gdwarf-4 -gline-tables-only -fno-omit-frame-pointer`**（**严禁使用 NDK 28 Clang 默认的 DWARF5，确保 `llvm-bolt --update-debug-sections` 稳定改写行表**）→ [build_android_arm64.sh:34](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_android_arm64.sh#L34)（`ARCH_FLAGS`）、[android/app/src/main/cpp/CMakeLists.txt:185](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt#L185)（`dw8_runtime`）、[android/app/src/main/cpp/CMakeLists.txt:225](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt#L225)（`dw8recomp`）、[build_apk.sh:87](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L87)（`ISA_BASE_FLAGS`）。
2. **BOLT 行表同步（CRITICAL）**：[build_apk.sh:320-328](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L320-L328) 的 `llvm-bolt` 调用**必须追加 `--update-debug-sections`**！否则 `.debug_line` 停留在 pre-BOLT VA，导致 `llvm-symbolizer` 对重排与 `.cold` 分片返回错误或缺失行号。
3. **PGO / `.fdata` 重采与匹配率门禁（缺陷 `#15`）**：
   - **`M1.8.2` 强制执行一次 `DW8_REGEN_PGO=1`**：因 Phase A 修改了 `runtime/` 热点代码、新增调试/崩溃边界及 `-gdwarf-4` 行表，不得继续复用旧陈旧 profile，必须在 `M1.8.2` 完整重采 `dw8_y700_sim.profdata` 与 `dw8_recomp.fdata`。
   - **`build_apk.sh` 自动解析 `llvm-bolt` 输出并门禁校验 profile 匹配率**：将 `llvm-bolt` stderr/stdout 保存至 `$CMAKE_DIR/bolt.log`，解析 `BOLT-INFO: ... out of ... functions in the binary (...) have non-empty execution profile` 及 `stale`/丢弃计数，**若匹配函数占比或指令覆盖率低于基线阈值（或出现 profile 格式错误/0 匹配），构建直接失败**。
4. **构建耗时、未剥离体积预算与 APK 零膨胀保证**：
   - `217 MB` 级 lifted chunk 在启用 `-gdwarf-4 -gline-tables-only -fno-omit-frame-pointer` 后，全量交叉编译耗时增量预估 **`+10%..+20%`**，**未剥离**归档文件 `build/symbols/<build-id>/libdw8recomp.so.bolt.unstripped` 体积预算约 **`+80..+180 MB`**（仅留存宿主机符号仓）；
   - 经 [build_apk.sh:470](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L470) `$STRIP_BIN --strip-unneeded` 剥离全部 `.debug_*` 后，**打包进 APK 的 `libdw8recomp.so` 调试信息零膨胀**（仅保留极小帧指针序言与 20 B `NT_GNU_BUILD_ID` note）。
5. **Pre-strip 自动归档（[build_apk.sh:470](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L470) `$STRIP_BIN --strip-unneeded` 之前）**：归档至 `build/symbols/<build-id>/`：`libdw8recomp.so.bolt.unstripped`、`.prebolt`、`dw8_recomp.fdata`、`bolt.log`、`meta.json`（Git commit、脏文件数、NDK、`.dw8spv`/`.dw8vk`/`.profdata` SHA-256、profile 匹配率）。
6. **双构建门禁**：
   - `llvm-readelf -n` 断言 `NT_GNU_BUILD_ID` 在 `.prebolt` → `.bolt` → stripped `$ABI_DIR/libdw8recomp.so` **三处完全一致**；
   - `llvm-symbolizer` 构建期冒烟检查：解析 1 个热函数与 1 个 `.cold` 拆分符号，均必须返回合法 `dw8_chunk_*.c:line`。
7. **`tools/debug/symbolize_crash.py`**：自动按 `build-id` 定位 `libdw8recomp.so.bolt.unstripped`；同时支持文本 `crash_<ts>.txt` / `hang_<ts>.txt` 与 **API 31+ Protobuf 二进制 `exit_<ts>.pb` Tombstone**（零依赖纯 Python wire-format 解码）；调用 `llvm-symbolizer --inlines --demangle`，**剥离 `*.cold.*` 后缀**还原 `L_00XXXXXX`，再回查 `dw8_chunk_*.c` 行号上方最近的 `/* 0x00XXXXXX */` 客体 x86 指令地址与 KTGL 符号字典；对 `dw8_ring.log` 严格执行 §9.2.1 帧头与 CRC32C 容错跳过 `[truncated_record]`。

---

### 9.6 100% 零真机 DoD（Host + ARM64 `qemu-aarch64` 双层验证）

**统一注入 CLI 参数（缺陷 `#28a`）**：[host_pc/main.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/host_pc/main.c) 统一支持 **`--inject-crash=segv|abrt|hang|x28_poison`**（并保留 **`abort` 作为 `abrt` 兼容别名**）。

**A. Host 单元测试门禁（`tests/host_crash_observability_test.c`）**：
1. `--inject-crash=segv` / `abrt`（含 `abort` 别名）/ `hang`：验证 `dw8_crash_handler` 写出完整转储（含 `x28_is_guest_base`、`si_addr`、FP 链、客体 `CPU*`）与 `hang_<ts>.txt`；验证看门狗豁免位掩码 7 类生效且 `PSO_PREWARM`/`SAVE_IO`/`DRS_RESIZE` 超时失效；
2. **`SIGKILL` 环形日志存活与半截记录容错**：写入完整标记行并刻意保留一条 `state_flag=0` 半截记录及一条 CRC32C 损坏记录后立即 `kill(pid, SIGKILL)`，父进程重新 `mmap` 读取 `dw8_ring.log`，断言完整标记行完好且解析器安全跳过损坏帧并标记 `[truncated_record]`；
3. **异步 `hitches.jsonl`**：模拟单帧 `dt_ms=75.0f` 且 `telemetry_source=DEGRADED`，断言渲染线程无文件 syscall、`250 ms` 内由后台线程落盘且温度字段为 **`-1`**（非假 `0`）；
4. **端到端 `symbolize_crash.py`**：同时校验文本转储解析（还原 `L_00XXXXXX`、`dw8_chunk_*.c:line`、`/* 0x00XXXXXX */`）与合成 API 31+ Protobuf Tombstone `.pb` 二进制样本解析；
5. **`vkCmdFillBuffer` 面包屑**：Lavapipe VVL 遍历 `DW8_VK_BREADCRUMBS=0/1/2` 跑通过 **`VUID == 0`**（严证零 `VUID-vkCmdFillBuffer-renderpass`）与 `sim_viol == 0`。

**B. ARM64 `qemu-aarch64` 三组用户态验证门禁（`M1.6.4b`，缺陷 `#4`）**：
依托 [tools/android/run_arm64_qemu_test.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/run_arm64_qemu_test.sh) 与 `build/android_arm64/qemu_test/`（前置执行 `check_arm64_isa.sh` 与 **`check_x28_abi.py`**），补齐三组 AArch64 真实指令集闭环用例：
1. **`-ffixed-x28` 客体 `SIGSEGV`**：客体路径触发 `--inject-crash=segv`，断言转储输出 **`x28_is_guest_base=1`**、`si_addr` 正确、FP 调用链非空且客体 `CPU*` 寄存器完整；
2. **非 `x28` 宿主污染 `x28`（`--inject-crash=x28_poison`）**：在无 `-ffixed-x28` 宿主函数内主动将 `x28` 污染为 **`0xDEADBEEF00000000ULL`** 后触发崩溃，断言崩溃处理器安全输出 **`x28_is_guest_base=0`**、**零二次崩溃**、零错误解引用 `dw8_x28_base` 并成功完成栈转储；
3. **BOLT 后热/`.cold` PC 端到端符号化**：用 `symbolize_crash.py` 对 BOLT（`--update-debug-sections` + `-gdwarf-4`）优化后的热函数 PC 与 `.cold` 拆分函数 PC 执行真实解析，断言均精确还原 **`L_00XXXXXX`**、**`dw8_chunk_*.c:line`** 与最近客体指令 **`/* 0x00XXXXXX */`**。

---

## 第 10 章：工作包 WP-A7 — 永久个人签名、单一权威流水线、版本统一与构建卫生门禁（`GAP-P2-14`, `D-05`）

| 整改项 | 精确位置与现状 | Phase A 定版硬修改 | 零真机静态门禁（DoD） |
| :--- | :--- | :--- | :--- |
| **单一权威出包流水线**（缺陷 `#7`） | `build_apk.sh` 与 `build.gradle.kts` 并存易产生签名/参数漂移 | 锁定 **`tools/android/build_apk.sh` 为唯一权威打包入口**（支持 `--variant release\|debug-repro`）；[build.gradle.kts](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/build.gradle.kts) 仅作 IDE 索引与同步，并由脚本校验参数一致性；同步清理 [build_apk.sh:17](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L17) 注释中的陈旧 `debug keystore` 描述 | `build_apk.sh` 静态断言与 `build.gradle.kts` 的 `versionName`、`minSdk=29`、`targetSdk=36`、`compileSdk=36`、`ndkVersion=28.2.13676358` 一致 |
| **强制永久个人签名** | [build_apk.sh:515-532](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L515-L532) & [build.gradle.kts:47-77](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/build.gradle.kts#L47-L77) 仍静默回退 `debug.keystore` / `"android"` / `"androiddebugkey"`，且缺少密钥库时自动 `keytool -genkeypair` | 默认读 `DW8_KEYSTORE_PATH`（默认 **`~/.dw8_y700_personal.jks`**）；**缺失、不可读或 `DW8_KEYSTORE_PASS`/`DW8_KEY_ALIAS` 未设时立即 `exit 1` 硬失败，彻底删除 `debug.keystore` 回退与自动生成分支** | (1) 缺 `.jks` 跑构建断言返回非 `0`；(2) 签后跑 [build_apk.sh:569](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L569) **`apksigner verify --verbose --print-certs "$OUT_APK"`** 断言 SHA-256 严格等于仓内 `expected_signing_cert_sha256.txt` |
| **指纹锚点与密钥初始化脚本**（缺陷 `#28d`） | 仓内无个人证书指纹基准文件与标准初始化脚本 | 新增仓内 **`tools/android/expected_signing_cert_sha256.txt`**（仅保存公开的证书 SHA-256 指纹，绝不提交 `.jks` 或口令）与 **`tools/android/init_personal_keystore.sh`**（引导一次性生成 RSA-2048/10000 天 `~/.dw8_y700_personal.jks`、设置 `chmod 600`、导出公开指纹写入锚点文件并提示离线备份） | `.gitignore` 核验忽略 `*.jks`/`keystore.properties`；运行 `build_apk.sh` 前校验指纹文件非空且格式合法（64 位 hex） |
| **版本号统一** | [build_apk.sh:404](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L404)（`:403-407`）= `"1.0.0-y700"`；[build.gradle.kts:20](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/build.gradle.kts#L20)（`:19-20`）= **`"0.3.0-y700"`** | 全部统一为 **`"1.0.0-y700"`**（`versionCode = 1`） | 构建脚本正则断言两处 `versionName` 完全一致 |
| **FFmpeg ISA 卫生** | [build_ffmpeg_arm64.sh:95](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_ffmpeg_arm64.sh#L95) 残留 `--cpu=armv8.2-a` | 移除 `--cpu=armv8.2-a`，统一对齐主库 `-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4` | `check_arm64_isa.sh` 全库 `SVE_TOTAL == 0`（`MOPS=0`, `CSSC=0`） |
| **默认资产目录修正** | [build_apk.sh:69-72](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh#L69-L72) 仍默认指向 `DW8_RP6_Test/DW8`（缺 47 `H*.bin`） | 默认 `DW8_GAME_DIR` 改为 **`DW8_Canonical`** | 静态扫描脚本与 `check_dw8_assets.py` preflight 校验均通过 |
| **陈旧 `.dw8vk` 复核** | `pso_manifest_0x06803003.dw8vk` | 审计确认已不存在 | `find` 断言 `0` 匹配 |
| **`-ffixed-x28` 与符号门禁串联**（缺陷 `#5`/`#15`） | `build_apk.sh` 原缺失 `x28` 与 DWARF4/BOLT 门禁 | 串联 `check_x28_abi.py`、`llvm-readelf -n` 三阶段 `NT_GNU_BUILD_ID`、`llvm-bolt` profile 匹配率门禁、`llvm-symbolizer` 热/`.cold` 冒烟 | 任一门禁失败立即 `exit 1`，零静默降级 |

### 10.1 个人密钥库初始化与指纹锚定流程（`init_personal_keystore.sh` + `expected_signing_cert_sha256.txt`）

1. **首次一次性初始化**（开发机 WSL2 执行，**严禁在 CI/构建脚本中自动回退生成**）：
   - 运行 `bash tools/android/init_personal_keystore.sh`；
   - 交互式或通过安全环境变量指定口令，生成 `~/.dw8_y700_personal.jks`（`alias=dw8_y700_personal`，RSA 2048，有效期 10000 天），立即 `chmod 600 ~/.dw8_y700_personal.jks`；
   - 使用 `keytool -list -v` 提取公开的证书 SHA-256 指纹（去除冒号并统一小写/大写规范），写入仓内 **`tools/android/expected_signing_cert_sha256.txt`**；
   - **人工离线双备份**：将 `~/.dw8_y700_personal.jks` 与口令离线备份至加密移动介质 / 密码管理器，确保未来多年原地升级不换签名、不丢档。
2. **日常构建强校验**：`build_apk.sh` 仅读取 `DW8_KEYSTORE_PATH`（默认 `~/.dw8_y700_personal.jks`）与对应 `DW8_KEYSTORE_PASS` / `DW8_KEY_ALIAS` / `DW8_KEY_PASS`（若存在未入仓 `android/keystore.properties` 亦可显式加载）；签后解析 `apksigner verify --verbose --print-certs "$OUT_APK"` 输出的 `Signer #1 certificate SHA-256 digest`，与 `tools/android/expected_signing_cert_sha256.txt` 逐字符比对，不匹配即删除未通过产物并 `exit 1`。

### 10.2 `Gate-HW0` 旧 `debug.keystore` 包迁移防丢档规程（缺陷 `#28e`）

> [!CAUTION]
> **防丢档硬性前置操作（`Gate-HW0` 首次接入 `TB323FU` 真机时必检）**：若目标 `TB323FU` 平板上已安装过去使用 `debug.keystore` 签名的 `com.dw8recomp` 旧包，由于 Android 禁止不同签名覆写安装，且本应用声明 **`android:allowBackup="false"`**（[AndroidManifest.xml:31](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/AndroidManifest.xml#L31)），**直接卸载将永久销毁应用私有目录内的全部存档与配置！**

**严格四步无损迁移规程**：
1. **检查现有包签名**：通过 `adb shell dumpsys package com.dw8recomp` / `apksigner` 核验机内已安装包证书 SHA-256 是否与 `tools/android/expected_signing_cert_sha256.txt` 一致；若未安装或已一致，跳过迁移直装新包。
2. **SAF 导出存档与 SHA-256 校验**：若检测到旧 `debug.keystore` 签名包，**严禁先执行 `adb uninstall`**！必须先启动旧包，通过 **SAF 导出功能**将 `save.dat`、`inputmap*.dat`、`dw8_achievements.ini` 及 `dw8_config.ini` 导出至外部可见目录（如 `/sdcard/DW8_Backups/migration_<ts>/`），并记录与核验每个文件的 **SHA-256**（同时拉取一份副本至 PC 留存）。
3. **卸载旧包并安装永久个人签名包**：确认外部导出与 PC 副本 SHA-256 100% 校验通过后，方可执行 `adb uninstall com.dw8recomp`，再安装经 `expected_signing_cert_sha256.txt` 门禁通过的新 `dw8-recomp-y700.apk`。
4. **恢复存档与二次校验**：启动新包授予存储权限，经 SAF 导入或从 `/sdcard/DW8_Backups/saves/` 恢复存档，再次比对 SHA-256 一致且进入游戏正常读档后，方可签核 `Gate-HW0` 迁移完成。

---

## 第 11 章：Phase A 里程碑（`M1.0`–`M1.8`）、排期与合并顺序、熔断开关与最终签核总表

### 11.1 现实排期、里程碑依赖拓扑、热文件防冲突与合并顺序（`#26`）

**现实工期评估**（修正 v2.0 过于乐观的 `~2 周` 估算）：
- **单人全职执行周期**：**`~3.5–4.5 周`**（含 `WP-A1..A7`、全部 C/Kotlin 模块化重构、ARM64 `qemu-aarch64` 用户态验证、`DW8_REGEN_PGO=1` 重采与联调门禁）。
- **多 Agent 并行流水线周期**：**`~2.5–3 周`**（`M1.0` 基线冻结后，无共享热文件的工作包并行推进）。

```mermaid
flowchart TD
    M10["M1.0: Git 基线冻结(y700-phase-a-base) / 夹具镜像 / perf_baseline / 7.60W 评估"]
    M17["M1.7: WP-A7 build_apk.sh 唯一流水线 / 永久 .jks / debug-repro"]
    M11["M1.1: WP-A1 D3D9 +0x1C O(1) 无锁侧表"]
    M14["M1.4: WP-A4 原子写 / 免.bak / 10槽备份(去重去抖)"]
    M13["M1.3: WP-A3 Surface 租约 / AudioFocus / appCategory=game / 动态 JNI+JVM"]
    M12["M1.2: WP-A2 Resolve / SGSR2封存 / DRS迟滞 / M1.2.5a+b"]
    M16["M1.6: WP-A6 x28安全崩溃 / 20B帧头日志 / Pass边界BCR / QEMU"]
    M15["M1.5: WP-A5 遥测硬门禁 / S5>=800 / nav_warnings / EBNF"]
    M18["M1.8: Phase A 联合回归 / 退化<=3%&2% / DW8_REGEN_PGO=1 / 放行 Phase B"]

    M10 --> M17
    M10 --> M11
    M10 --> M14
    M10 --> M13
    M10 --> M12
    M10 --> M16
    M11 --> M15
    M12 --> M15
    M17 --> M18
    M13 --> M18
    M14 --> M18
    M15 --> M18
    M16 --> M18
```

- **主关键路径**：**`M1.0 → M1.6 → M1.8`**（`WP-A6` 涉及 `-ffixed-x28` 编译边界拆解、20B 帧头环形日志、Pass 边界 GPU 面包屑、`dw8_telemetry.c` 降级、BOLT `-gdwarf-4 --update-debug-sections` 与 ARM64 `qemu-aarch64` 三组验证，研发与联调权重最高）。
- **`M1.1 / M1.2 → M1.5` 前置依赖原因**：`M1.5` 的 `S3`/`S3b` 实跑矩阵、`Wave 2 pso_misses==0` 与分级画质/性能不退化断言必须建立在 `M1.1`（消除 D3D9 `+0x1C` 纹理花屏误判）和 `M1.2`（消除 `resolve_scene_to_composite` 混白、`rt_count=0` 崩溃与 `DRS` 描述符失效）止血完成后，否则 `M1.5` 测出的日志和基线会被历史 P0 缺陷污染而失去可信度。
- **热文件防冲突模块化拆文件清单**：避免多个工作包同时大改 `jni_bridge.cpp`、`MainActivity.kt`、`vk_adreno_core.cpp`、`build_apk.sh`：
  - C/C++ 独立新模块：`dw8_surface_lease.h/.c`（`WP-A3a`）、`atomic_file.h/.c`（`WP-A4`）、`save_backup.h/.c`（`WP-A4`）、`dw8_ring_log.h/.c`（`WP-A6`）、`dw8_crash_handler.h/.c`（`WP-A6`）；
  - Kotlin 独立新模块：`AtomicFileUtil.kt`（`WP-A4`）、`SaveBackupManager.kt`（`WP-A4`）、`AudioFocusController.kt`（`WP-A3b`）、`DiagnosticsExporter.kt`（`WP-A6`）。
- **推荐合入主干顺序**（逐包独立 commit，零巨型冲突合并）：
  **`M1.0 → M1.7 → M1.1 / M1.4 → M1.3 → M1.2 → M1.6 → M1.5 → M1.8`**
  （先锁 `M1.0` 基线与 `M1.7` 构建/门禁骨架，再合独立低耦合的 `M1.1`/`M1.4`，继而 `M1.3`→`M1.2`→`M1.6` 依次落位核心渲染与可观测性，最后 `M1.5` 验收全栈遥测并用 `M1.8` 做总回归签核。）

### 11.2 完整回滚熔断开关清单与 Android 端下发机制（`#27`）

| 环境变量 / 编译开关 | 默认值 | 熔断回滚行为 | 所属里程碑 |
| :--- | :---: | :--- | :--- |
| `Y700_PRELOAD_DISABLE` | `0` | 设为 `1` 旁路 `liby700_preload.so` 全部拦截 | `M1.0` |
| `DW8_VK_ENABLE_DRS` | `0` | 显式设为 `0` 时锁死原生 `3040×1904`（温控 `CRITICAL` 亦不得强开） | `M1.2` |
| `DW8_VK_ALLOW_THERMAL_DRS` | `0` | 未显式设 `ENABLE_DRS` 且设为 `1` 时才允许温控紧急档切至 DRS `2` | `M1.2` |
| `DW8_VK_ASYNC_ENC` | `1` | 设为 `0` 切换直出路径（已统一着色器） | `M1.2` |
| `DW8_DRS_COOLDOWN_FRAMES` | `120` | 设为 `0` 仅限 `--drs-sweep` 测试模式旁路 2.0 s 冷却迟滞 | `M1.2` |
| `DW8_SURFACE_LEASE_LEGACY` | `0` | 仅应急回退调试用（默认 `0` 强制启用引用计数租约） | `M1.3` |
| `DW8_AUDIO_FOCUS_DISABLE` | `0` | 设为 `1` 仅豁免 `AudioFocus` 抢占响应（不豁免 `BECOMING_NOISY` 安全静音） | `M1.3` |
| `DW8_AUDIO_DUCK_DISABLE` | `0` | 设为 `1` 旁路 `-12 dB` 闪避增益曲线，保持 `0 dB` 调试 | `M1.3` |
| `DW8_ATOMIC_ENABLE_FAULTS` | 未定义 | 仅宿主机单测编译期开启 1..5 步故障注入 | `M1.4` |
| `DW8_ATOMIC_KEEP_BAK` | `1` | 设为 `0` 紧急跳过 `CRITICAL_DATA` 的 `.bak` 备份步骤（排查空间耗尽） | `M1.4` |
| `DW8_SAVE_BACKUP_DISABLE` | `0` | 设为 `1` 暂停 10 槽外部存档时光机镜像（不影响主存档原子写） | `M1.4` |
| `DW8_SAVE_BACKUP_DEBOUNCE_S` | `60` | 局内自动存档镜像最小间隔（秒）；退游/暂停/手动备份始终立即刷盘 | `M1.4` |
| `DW8_KTGL_FORCE_OMP` | `0` | 设为 `1` 仅对 `S3b` 执行虚表守卫 `+0x34 = 1` | `M1.5` |
| `DW8_CRASH_HANDLER_DISABLE` | `0` | 设为 `1` 不安装自定义 `sigaction`（完全交还 Bionic/`libsigchain`） | `M1.6` |
| `DW8_WATCHDOG_DISABLE` | `0` | 设为 `1` 关闭 `DW8_Watchdog` `2,000 ms` 停滞检测与 `SIGRTMIN+2` 抓栈 | `M1.6` |
| `DW8_RING_LOG_DISABLE` | `0` | 设为 `1` 关闭 `8 MiB` `mmap(MAP_SHARED)` 环形日志映射 | `M1.6` |
| `DW8_VK_BREADCRUMBS` | `1` | `0`=关闭；`1`=仅 Pass 边界轻量 16B `vkCmdFillBuffer`；`2`=叠加 CPU `dw8_vk_cpu_draw_ring[256]` | `M1.6` |
| `DW8_REGEN_PGO` | `0` | 设为 `1` 在 `M1.8.2` / 发行前强制重采 `profdata` + `fdata` 并校验 BOLT 匹配率 | `M1.8` |

**Android 端下发机制（免重编 APK 即时熔断）**：
1. **常驻配置文件通道**：`MainActivity.onCreate()` 在加载原生库前（**严格早于 `System.loadLibrary("dw8recomp")` 及 JNI 初始化**）读取 **`<internalDataDir>/dw8_docs/dw8_env_overrides.ini`**（纯 `KEY=VALUE` 行格式，支持 `#` 注释，仅接受上表白名单前缀 `DW8_` / `Y700_`），通过 JNI 极简入口在游戏引擎初始化前逐条调用 **`setenv(key, val, 1)`**，并把生效覆盖项打印至诊断日志与诊断 ZIP。
2. **临时调试 Intent 通道**（仅 `debug` / `debug-repro` 构建或 `adb shell am start` 调试期接受，正式个人包可选关闭）：支持 `--es dw8_env "DW8_VK_BREADCRUMBS=2;DW8_WATCHDOG_DISABLE=1"`，解析后同走白名单 `setenv(..., 1)`，优先级高于 `.ini` 文件。

### 11.3 逐项打勾进度确认表（Execution Progress Checklist，完整纳入 `#1`–`#28`）

#### `M1.0`：Git 基线冻结、夹具/模型/补丁仓内版本化、`model_version: 2` 校准与性能基线（`D-01`、`D-06`、`#16`、`#23`、`#24`）
- [x] **`M1.0.0`** 将当前工作区未提交的 RP6→Y700 迁移基线先独立提交并打标签 **`y700-phase-a-base`**（后续 `WP-A1..A7` 逐包独立 commit，严禁混提交）。
- [x] **`M1.0.1`** 核验 `DW8_Canonical/` 与 `check_dw8_assets.py`（已建成）退出 `0`（47 `H*.bin` = `5,582,332,871 B`，4 `.dpk` = `12,240,948,416 B`），复核 `pso_manifest_0x06803003.dw8vk` 零残留；将脱敏真实 Wave 1/2 参考日志（含 `342` misses / `208` prewarm）迁入 **`tests/fixtures/phase_a_logs/`**（附 **`SHA256SUMS`**）。
- [x] **`M1.0.2`** 在 `y700_preload.c`（`:1100,1117,1145,1164,1183,1221`）补齐 `pathname`/`symbol` NULL 守卫；在 `y700_parallel_runner.py` 强制接入 `check_dw8_assets.py`；导出最小改动至 **`tools/sim/patches/y700_sim_kit_phase_a.patch`** + 清单 JSON。
- [x] **`M1.0.3`** 将 `y700_calibrated_perf_model.json` v2（4 特征、`2128×1332`、MAPE **`5.3% / 6.18%`**）镜像入 **`tools/sim/models/y700_calibrated_perf_model_v2.json`**；在报告记录原生 `3040×1904` 预测 **`12.09 ms / 7.60 W`（> `7.0 W`）** 并关联 Phase B/E 降耗计划；冻结修正解析器后的性能/功耗基线 **`tests/fixtures/phase_a_perf_baseline.json`**。

#### `M1.1`：`WP-A1` — D3D9 `+0x1C` 碰撞根除与 O(1) 无锁直接查表（`GAP-P0-01`、`#3`、`#28c`）
- [x] **`M1.1.1`** 在 [d3d9_shim.c:1170-1220](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_shim.c#L1170-L1220) 后实现四层极速架构（`_Atomic g_glyph_tagged_count` 早退 + COM 头快速过滤 + `416 KiB` `g_com_glyph_lut[]` 无锁直接映射 + 带墓碑上限 64 探测的 `g_glyph_overflow[1024]`，彻底删除全表扫描）。
- [x] **`M1.1.2`** 按 §4.2 精确行号改造全部 **23 处** `+0x1C`（含 `vk_resolve_surface_id:870`、`recycle:909`、`tex_UnlockRect:1604` `g_vtbl_texture` 守卫、`dev_UpdateTexture:2767-2768`、`dev_SetTexture:3191`）。
- [x] **`M1.1.3`** 运行 `./build/host_pc_san/asan_ubsan/dw8_smoke_test --test d3d9_com_header_no_glyph_collision`（`5/5` 用例 + 溢出墓碑路径 + `1,000,000` 次未标记 `dev_SetTexture` 耗时增幅 **`< 5%` / `< 3 ns/call`**）并加跑 **Lavapipe `VUID == 0`**（`#28c`）。

#### `M1.2`：`WP-A2` — Vulkan Resolve、`SGSR2 rt_count=0` 封存、DRS 迟滞与分级门禁（`GAP-P0-02`、`RC-03`、`RC-07`、`#1`、`#17`、`#20`）
- [x] **`M1.2.1`** 实现纯 FP32 `DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS = 14`（`0xBEEF0004ULL`），摘除 `get_or_build_sgsr2_pso`（`:1017-1029` `rt_count=0`）预热。
- [x] **`M1.2.2`** 剥离 resolve 深度附件与计数误记、`depth_format=UNDEFINED`、统一双路径、设 `composite_touched_this_frame=1`（`internal.h:650`）、`active_depth_target` UI 守卫。
- [x] **`M1.2.3`** 修复 `drs_changed`（含失效旧描述符与重置 `depth_copy_w/h`、`>= 120` 帧冷却迟滞与 `DW8_WD_EXEMPT_DRS_RESIZE`，`#17`）、温控不覆写 `ENABLE_DRS=0`；**同步修改 `MainActivity.kt:111` 与 `:1930`**（去 `Hor+` 改为 `16:10 视口（待 Vert+）`，`#20`）并在 `build_apk.sh` 加 `Hor+` 零命中静态门禁。
- [x] **`M1.2.4`** **Lavapipe VVL**（`ASYNC_ENC=1/0` × `DRS 0..4..0` + `thermal=3`）→ **`vuid==0`、`sim_viol==0`、零 `OpTypeFloat 16`**。
- [x] **`M1.2.5a`** **离线超分黄金测试**（先 Lavapipe VVL 再 `dzn`）：固定版本化 `3040×1904` PNG 按 DRS `1..4` 确定性下采样过 `SPATIAL_CR_CAS`，过 **§5.5 分级 `SSIM/PSNR` 表**（`1`: `0.95/31.0 dB`、`2`: `0.92/28.5 dB`、`3`: `0.89/26.5 dB`、`4`: `0.85/24.5 dB`）、白像素 `< 0.1%`、`|ΔY| < 1.5/255` 及 `DRS 0` `CAS(0)` 逐位一致（`inf dB`）（`#1`）。
- [x] **`M1.2.5b`** **局内 `dzn` 动态切档门禁**：实跑 `DRS 0->1->2->3->4->0`，验收 `VUID == 0`（先过 Lavapipe）、零崩溃、白像素 `< 0.1%`、静态菜单相邻 `|ΔY| < 2.0/255`、零 NaN/Inf、UI 锁 `3040×1904`、静态暂停 `0->4->0` `PSNR >= 45.0 dB`（`#1`）。

#### `M1.3`：`WP-A3` — 跨平台 Surface 租约、音频焦点、Android 16 豁免与动态 JNI/JVM 门禁（`GAP-P0-03`、`GAP-P0-04`、`GAP-P0-08`、`D-07`、`#8`、`#9`、`#21`、`#22`）
- [x] **`M1.3.1`** 抽离跨平台 **`runtime/sched/dw8_surface_lease.h/.c`**，实现四态转换表、`b.surface_gen != active_bound_gen` 销毁守卫（修正反写谓词，`#8`）、RAII 外层守卫、去重 `:1167/:1174` 音频暂停并全部移出锁外（审查 `:1554` `nativeStopGame`）。
- [x] **`M1.3.2`** 抽离 **`AudioFocusController.kt`** 实现 5 类 `AudioFocus`/`BECOMING_NOISY` 事件映射表、`noisyResumeBanner`、**`_Atomic uint32_t g_pause_reasons`** 位掩码（`#9`）与 **`duck_pos = duck_target = duck_len`（`720`）显式初始化**。
- [x] **`M1.3.3`** 更新 `AndroidManifest.xml`：`<application android:appCategory="game">` + `<activity android:resizeableActivity="false">` + 固化 `D-07` X5 Lite 档案。
- [x] **`M1.3.4`** 零物理真机门禁全绿：`host_surface_lease_test`（TSan+ASan `1,000` 次，**Host `p99 < 2.0 ms`, `max <= 15.0 ms`**，`#8`）、`host_audio_focus_test`（启动 `0 dB` + `-12.0±0.15 dB / 15 ms`）、**`tools/android/check_jni_exports.py` 动态扫描全部 `*.kt` `external fun` 1:1 双向匹配**（`#21`）、**`tools/android/run_kotlin_jvm_tests.sh` 宿主机 JVM 单测全绿**（`#22`）、`aapt2 dump xmltree` 断言 `appCategory=0` / `resizeableActivity=0x0` / `screenOrientation=0x6`（可选 API 36 `sw>=600dp` AVD 复核）。

#### `M1.4`：`WP-A4` — 双写级原子落盘、FUSE 容错与强化版 10 槽备份时光机（`GAP-P0-07`、`GAP-P2-08`、`D-05`、`#10`、`#11`）
- [x] **`M1.4.1`** 实现 `atomic_file.h/.c`（`DW8_ATOMIC_CRITICAL_DATA` vs `DW8_ATOMIC_REGENERABLE_CACHE` **免 `.bak`**、互斥锁 `dw8_config_ini_write_atomic()`、FUSE `EINVAL/EROFS/EACCES/EBADF` 容错、启动 `dw8_atomic_cleanup_dir()`，`#10`）、`save_backup.h/.c`、`AtomicFileUtil.kt` 与 `SaveBackupManager.kt`（SHA-256 去重、`60 s` 去抖、`daily_snapshots <= 7`、`nativeIsGameRunning()` 硬锁 + `pre_rollback`、无全盘权限降级，`#11`），迁移 §7.1 全部 8 组写入点（含 **`vk_adreno_core.cpp:2884`**）。
- [x] **`M1.4.2`** 运行 `tests/host_atomic_file_test.c`（故障注入 `1..5` + `SIGKILL` + 8 线程并发 + 校验器自愈 + **去重/去抖/7 天上限/孤儿清扫/FUSE `EINVAL` 容错/免 `.bak` 缓存/运行期回滚硬锁**）→ **100% PASS、`0` 残留 `.tmp`**。

#### `M1.5`：`WP-A5` — 遥测硬门禁、`S5>=800`/`nav_warnings`、`S3b` 与安全探针 EBNF（`GAP-P0-05`、`GAP-P0-06a`、`GAP-P2-15`、`#6`、`#18`、`#24`）
- [x] **`M1.5.1`** 修复 `audit_sim_quality.py`（`premature_exit`/`d3d9_stats_seen`、`:711-717` docstring、`:792-793` 假 MAPE、`:832` `2128x1332`、`:783` DRS `mpix_3d`、`:804-810` `SHARD_MIN_PEAK_DRAWS`：**`S3>=1500`、`S5>=800`、`S1/S6>=15`、`S2/S4` 底线 `>=80` + `combat_target_draws=500` + `verdict.nav_warnings`**，`#6`）、`host_pc/main.c:214`、`run_y700_parallel_matrix.py`（`13/41`、`verdict`、`:1130-1133` Wave 2 args、`:1151` Wave 1 PNG）及 `y700_compare_and_calibrate.py` 组 `8..11`。
- [x] **`M1.5.2`** 落地 `S3b_XLCombat_ForceOMP1`、导出 `dw8_dshow_is_playing()`、在 `mem.h/.c` 暴露已提交区间查询、实现 **`dw8_probe_safe_rd32(va,&out)`**、5 状态定量判定式、放宽 `dinput8_shim.c:1180` 早退守卫并上线 **`--state-script` 完整 EBNF**（语法错 `exit(2)`，`#18`）。
- [x] **`M1.5.3`** 运行 `python3 -m unittest tools/sim/test_phase_a_gates.py -v` → **仓内夹具回放（`342` misses / `208` prewarm）、`S5>=800`、`nav_warnings` 解耦、EBNF/安全探针与变异硬失败单测 100% PASS**。

#### `M1.6`：`WP-A6` — `-ffixed-x28` 安全崩溃、20B 帧头日志、Pass 边界 GPU 面包屑、降级与 ARM64 QEMU（`GAP-P0-09`、`D-10`、`#2`、`#4`、`#5`、`#12`、`#13`、`#14`、`#15`、`#19`、`#28a`）
- [x] **`M1.6.1`** 拆分 `ISA_BASE_FLAGS`/`ISA_X28_FLAGS`（`DW8_USE_FIXED_X28=1` 降为 `dw8_runtime` `PRIVATE`）并新增 **`tools/android/check_x28_abi.py`**（`#5`）；实现 `dw8_crash_handler.h/.c`（无 `-ffixed-x28`、`#error` 守卫、`-Wframe-larger-than=4096`、第三方线程复用 Bionic `sigaltstack`、`libsigchain` 交还、`#14`）、**`dw8_ring_log.h/.c`**（`8 MiB` 20B 帧头+CRC32C，`#12`）、`DW8_Watchdog`（`dw8_watchdog_signum()` 取 `SIGRTMIN+2` + 7 类豁免位，`#14`）、异步 `hitches.jsonl`（后台 250ms 刷盘，`#12`）、`--inject-crash=segv|abrt|hang|x28_poison`（兼容 `abort`，`#28a`）。
- [x] **`M1.6.2`** 落地 **仅 Pass 边界** `vkCmdFillBuffer` 16B GPU 面包屑（`DW8_VK_BREADCRUMBS=0/1/2`，禁 `VK_AMD_*`，`#2`）+ 受守卫 `VK_EXT_device_fault` 探测；落地 **`dw8_telemetry.c` `EACCES` 诚实降级**（`telemetry_source` + 基础 `BatteryManager`，`#19`）；落地 `ApplicationExitInfo`（`SDK_INT>=R` 守卫 + `last_handled_exit_ts` 去重，`#13`）、`DiagnosticsExporter.kt` 与 Mark Issue。
- [x] **`M1.6.3`** 补齐 `-Wl,--build-id=sha1`、**`-gdwarf-4 -gline-tables-only -fno-omit-frame-pointer`**（`#15`）、BOLT `--update-debug-sections` + pre-strip `build/symbols/<build-id>/` 归档及 `tools/debug/symbolize_crash.py`（**纯 Python Protobuf Tombstone 解析器** + 文本解析器 + 剥 `*.cold.*` + 回查 `/* 0x00XXXXXX */`，`#13`）。
- [x] **`M1.6.4`** 宿主机零真机门禁全绿：`--inject-crash=segv|abrt|hang|x28_poison` + `SIGKILL` 环形日志截断容错 + `symbolize_crash.py` 端到端还原 + `check_x28_abi.py` PASS + `llvm-readelf -n` 三阶段 `build-id` 一致 + `llvm-symbolizer` 热/冷冒烟 PASS + Pass 边界 VVL `VUID==0`。
- [x] **`M1.6.4b`** **ARM64 `qemu-aarch64` 用户态验证**（`tools/android/run_arm64_qemu_test.sh`，`#4`）：三组全绿（`-ffixed-x28` 客体 `SIGSEGV`→`x28_is_guest_base=1`；污染 `x28=0xDEADBEEF00000000ULL` `--inject-crash=x28_poison`→`x28_is_guest_base=0` 无二次崩溃；BOLT 热/`.cold` PC 端到端符号化还原 `L_00XXXXXX`/`dw8_chunk_*.c:line`/`/* 0x00XXXXXX */`）。

#### `M1.7`：`WP-A7` — 唯一出包流水线、永久个人签名、`debug-repro` 与构建卫生（`GAP-P2-14`、`D-05`、`#7`、`#20`、`#28d`、`#28e`）
- [x] **`M1.7.1`** 锁定 **`tools/android/build_apk.sh` 为唯一权威出包流水线**并支持 **`--variant debug-repro`**（关 BOLT、开 HWASan + `android:debuggable="true"` + `libclang_rt.hwasan-aarch64-android.so` + `wrap.sh` `0755`，`#7`）；新增 **`tools/android/init_personal_keystore.sh`** 与 **`tools/android/expected_signing_cert_sha256.txt`**（`#28d`）；彻底删除 `debug.keystore` 回退、统一 `versionName = "1.0.0-y700"`、去 `build_ffmpeg_arm64.sh:95` `--cpu=armv8.2-a`、`build_apk.sh:69-72` 默认切 `DW8_Canonical`；记录 `Gate-HW0` 旧 `debug.keystore` 迁移防丢档规程（`#28e`）。
- [x] **`M1.7.2`** 静态门禁全绿：缺 `.jks` 构建必失败、`apksigner verify --verbose --print-certs` 匹配 `expected_signing_cert_sha256.txt`、`check_arm64_isa.sh` `SVE_TOTAL == 0`、`Hor+` 零命中、`--variant debug-repro` 打包与符号完整性通过。

#### `M1.8`：Phase A 联合门禁回归、性能不退化断言、`DW8_REGEN_PGO=1` 重采与放行 Phase B（零物理真机）
- [x] **`M1.8.1`** 用 `DW8_Canonical/` + `--state-script` 跑完双波次仿真矩阵及 **`tests/acceptance/run_acceptance.sh --phase-a`**（调用 `run_phase_a_all_gates.py`，`#25`）：全部必须分片无提前退出、`vuid==0`、`sim_viol==0`、W2 `pso_misses==0`、`wave2_peak >= 0.70 * wave1_peak`、`verdict.overall_pass == true`（诚实记录 `S2/S4` `nav_warnings`）；**性能与功耗不退化硬断言**（对比 `phase_a_perf_baseline.json`，`#16`）：`S3` `prod_cpu + enc_cpu` 退化 **`<= +3.0%`**、`pred_y700_gpu_ms` 与 `pred_y700_watts` 退化 **`<= +2.0%`**；生成 **`phase_a_gate_verdict.json`**；单独评估 `S3b` 实验数据。
- [x] **`M1.8.2`** 强制执行一次 **`DW8_REGEN_PGO=1`** 重采 `profdata`/`fdata`（`#15`），由 `build_apk.sh` 校验 `llvm-bolt` profile 匹配率并完成全量 Android ARM64 APK 交叉编译与 §11.4 全部静态门禁复核，签署放行 Phase B（仍保持 100% 零物理真机依赖直至 `Gate-HW0`）。

### 11.4 Phase A 整体验收签核总表（`GAP-P0-01..09` + `GAP-P2-08/14/15` + `#1..#28` 全覆盖）

| 签核项 | 对应 GAP / 决策 / 审计项 | 100% 零物理真机量化 DoD | 状态 |
| :--- | :--- | :--- | :---: |
| **`M1.0` 冻结 / 夹具 / 基线** | `D-01`, `D-06`, `#16`, `#23`, `#24` | `y700-phase-a-base` 标签存在；`47 H*` + `4 .dpk` exit `0`；`tests/fixtures/phase_a_logs/`+`SHA256SUMS`、模型镜像与补丁就位；`phase_a_perf_baseline.json` 冻结；`7.60 W` 风险登记 | `[x]` |
| **`M1.1` COM 头防撞 O(1)** | `GAP-P0-01`, `#3`, `#28c` | `smoke_test` `5/5` + 墓碑用例全绿；`1M` 未标记调用 `<5%` / `<3 ns/call`；23 处 `+0x1C` 收口；ASan/UBSan `0` 告警；**Lavapipe `VUID == 0`** | `[x]` |
| **`M1.2` Resolve / DRS 分级** | `GAP-P0-02`, `RC-03`, `RC-07`, `#1`, `#17`, `#20` | Lavapipe `VUID==0`；**`M1.2.5a`** 离线分级全绿 + **`M1.2.5b`** 动态切档全绿；描述符失效 + `>=120` 帧迟滞；`MainActivity.kt:111/:1930` 去 `Hor+` 零命中 | `[x]` |
| **`M1.3` 租约 / 音频 / 豁免** | `GAP-P0-03/04/08`, `D-07`, `#8`, `#9`, `#21`, `#22` | `dw8_surface_lease` TSan `1,000` 次 `0` 竞态/`p99<2ms, max<=15ms`；`_Atomic g_pause_reasons` + 启动 `0 dB` + `-12 dB`；`aapt2` `appCategory=game`；**`check_jni_exports.py`** 1:1 双向全绿；**`run_kotlin_jvm_tests.sh`** 全绿 | `[x]` |
| **`M1.4` 双级原子写 / 备份** | `GAP-P0-07`, `GAP-P2-08`, `D-05`, `#10`, `#11` | 故障 `1..5` + `SIGKILL` + 8 线程 + `:2884`（免 `.bak`）+ 双写者锁收口 + FUSE `EINVAL` + 孤儿清扫 + 10 槽去重/60s 去抖/7 天/回滚硬锁全绿 | `[x]` |
| **`M1.5` 遥测 / 解耦 / EBNF** | `GAP-P0-05/06a`, `GAP-P2-15`, `#6`, `#18`, `#24` | `test_phase_a_gates.py` 仓内夹具回放全绿；`S3>=1500`、`S5>=800`、`S1/S6>=15`、`S2/S4>=80+nav_warnings`；`dw8_probe_safe_rd32` + 5 状态 + EBNF `exit(2)`；Wave 1/2 隔离；`13/41` 单一 `verdict` | `[x]` |
| **`M1.6` 安全崩溃 / QEMU / 降级** | `GAP-P0-09`, `D-10`, `#2`, `#4`, `#5`, `#12`, `#13`, `#14`, `#15`, `#19`, `#28a` | `check_x28_abi.py` PASS；`-Wframe-larger-than=4096` + `SIGRTMIN+2` + 7 豁免；20B 帧头截断容错 + 异步 `hitches.jsonl`；Pass 边界 `vkCmdFillBuffer` `VUID==0`；`telemetry_source` 降级；Protobuf 解析；`--inject-crash=segv\|abrt\|hang\|x28_poison` + **`M1.6.4b` QEMU ARM64 三组全绿** | `[x]` |
| **`M1.7` 唯一流水线 / 永久签名** | `GAP-P2-14`, `D-05`, `#7`, `#20`, `#28d`, `#28e` | `build_apk.sh` 唯一出包 + `--variant debug-repro` HWASan/`wrap.sh`；`init_personal_keystore.sh` + `expected_signing_cert_sha256.txt`；缺 `.jks` 必失败；`apksigner` 指纹锁死；`1.0.0-y700` 统一；`SVE_TOTAL==0` | `[x]` |
| **`M1.8` 总回归 / PGO 重采放行** | `D-08`, `#15`, `#16`, `#25` | `run_acceptance.sh --phase-a` 与 `phase_a_gate_verdict.json` 全绿；`S3` `prod+enc <= +3.0%`、`gpu_ms/watts <= +2.0%`；**`DW8_REGEN_PGO=1`** 重采与 BOLT 匹配率通过 → **放行 Phase B（零物理真机至 `Gate-HW0`）** | `[x]` |

### 11.5 Phase A v2.1 实测交付签核记录

> **签核结论**：**PASS — 放行 Phase B**（独立 Wave 3 `final-verifier` 于分支 `y700-phase-a` / HEAD `60a0f58` 全量串行复核通过；基线标签 `y700-phase-a-base`；**100% 零物理 `TB323FU` 真机依赖，严格遵守 `D-08`**）。

#### 11.5.1 构建产物、`NT_GNU_BUILD_ID`、符号归档与签名锚点

| 产物 / 指标 | 值 / 路径 | 体积 / SHA-256 / 校验 |
| :--- | :--- | :--- |
| **Release `NT_GNU_BUILD_ID`（BOLT）** | `6f1cf51bf1122d78b49f2a58beb4c7699c32305f` | `prebolt=6f1cf51bf1122d78b49f2a58beb4c7699c32305e`（`(bolt ^ 1) == prebolt`，与 APK 内 `.so` 完全一致） |
| **`debug-repro` `NT_GNU_BUILD_ID`（HWASan）** | `983ac9e163ff9ddf0d2fe987c34c3087de2c6e5f` | `ENABLE_BOLT=0`，归档为 `libdw8recomp.so.unstripped`（不污染 `LATEST_RELEASE_BOLT_BUILD_ID`） |
| **Release 符号归档仓（5/5）** | `build/symbols/6f1cf51bf1122d78b49f2a58beb4c7699c32305f/` | `libdw8recomp.so.bolt.unstripped`（242,397,392 B）、`libdw8recomp.so.prebolt`（361,619,008 B）、`dw8_recomp.fdata`（142,639 B）、`bolt.log`（3,205 B）、`meta.json`（580 B） |
| **`DW8_REGEN_PGO=1` Profile & BOLT** | `build/pgo/dw8_y700_sim.profdata`（8,711,608 B） | `profdata` SHA-256: `5329ce2fdfb6eecfcfc789064abdc5c89358c3df146fde71c5208153ace6afe0`；BOLT 匹配率 **`785/33651 (2.3%)`**（1,089 hot / 2,015 cold stubs） |
| **Release APK** | `build/android_arm64/dw8-recomp-y700.apk` | `36,198,619 B`；SHA-256: `74176c685b8cdc3fba15a07506dec235a58053b04695fc6e88099047664ddbf2` |
| **`debug-repro` HWASan APK** | `build/android_arm64/dw8-recomp-y700-debug-repro.apk` | `106,846,591 B`；SHA-256: `2083d3675df274ac5c3d77a99c6d6a0515968accf2a74970a5313a97ce24a534`（`debuggable=true`、HWASan `.so`、`wrap.sh` `0o755`） |
| **永久个人签名指纹（双包一致）** | `tools/android/expected_signing_cert_sha256.txt` | `a7d0eb27d840e1508bbc9a3e112a9f71c1ef6e20814f5e6a2bc55df951f28674` |
| **静态与符号门禁** | `check_arm64_isa.sh` / `check_x28_abi.py` / `check_jni_exports.py` / `aapt2` / `llvm-symbolizer` | `SVE=0 MOPS=0 CSSC=0`；`x28` Gate A+B+C PASS；JNI **`34/34`** 双向精确匹配；`Hor+` **`0`** 命中；`appCategory=game`、`resizeableActivity=false`、`screenOrientation=sensorLandscape`；热 `L_00581A80 -> dw8_chunk_011.c:18618` / 冷 `L_0058D410.cold.0 -> dw8_chunk_220.c:3488` |

#### 11.5.2 `M1.0` vs `M1.8` `S3` 性能与功耗不退化对比（`measure_s3_perf_baseline.py`，`--workers 1` RTX 4090 `dzn` `Xvfb :99`）

| 指标 | `M1.0` 基线（`7a2208c`） | `M1.8` 实测（HEAD） | 相对变化（`%`） | Phase A 门禁上限 | 判定 |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **`prod_cpu + enc_cpu`** | `59.778 ms` | `57.750 ms` | **`-3.39%`** | `<= +3.0%` | **PASS** |
| **`pred_y700_gpu_ms`**（v2 模型） | `12.87 ms` | `12.96 ms` | **`+0.70%`** | `<= +2.0%` | **PASS** |
| **`pred_y700_watts`**（v2 模型） | `8.49 W` | `8.60 W` | **`+1.30%`** | `<= +2.0%` | **PASS** |
| **`peak_draws` / `vuid` / `sim_viol`** | `2201 / 0 / 0` | `2340 / 0 / 0` | — | `vuid==0, sim==0` | **PASS** |

#### 11.5.3 双波次校准仿真矩阵、`S3b` 与统一主门禁摘要

| 维度 | 实测结果 |
| :--- | :--- |
| **矩阵覆盖与合并** | `13` 大类 / `41` 子场景；Fast-track（`S0/S1/S3/S9/S11/S12`）全部 PASS；Merge **`unique_spv=509`, `corrupt_entries=0`**；旧 `pso_manifest_0x06803003.dw8vk` 全仓/全工作区 **`0`** 残留 |
| **Wave 1 / Wave 2 全分片** | **`VUID == 0`**、**`sim_viol == 0`**、`premature_exit == False`、`d3d9_stats_seen == True`；Wave 2 全部 7/7 分片 **`pso_misses == 0`**（`prewarm_pso=204`），`wave2/wave1` 峰值比：`0.940..1.000`（全部 `>= 0.70`） |
| **分片峰值 Draws（W1 / W2）** | `S1=61/61`（`>=15`）、`S2=91/91`（`>=80`）、`S3=2336/2254`（`>=1500`）、`S3b=2341/2201`（vs `S3`: `+0.21% / -2.35%`）、`S4=126/126`（`>=80`）、`S5=1070/1070`（`>=800`）、`S6=124/124`（`>=15`） |
| **`S3b_XLCombat_ForceOMP1` 实验** | W1: `_vcomp_fork=6502 (mt=6502) unique_tasks=3`；W2: `_vcomp_fork=5942 (mt=5942) unique_tasks=3` |
| **画质 / 音频 / 预算模型** | 30/30 `3040×1904` PNG PASS；4/4 WAV PASS（`0` clipped）；`RSS=1265.6 MB`（`<=4300`）；`Oryon CPU=6.64 ms`（`<13.33`）；`GPU=12.96 ms`（`<16.67`）；`p99=14.96 ms`（`<17.5`） |
| **诚实告警（`blocking_reasons: []`）** | `nav_warnings`: `S2` `peak_draws=91 < 500`、`S4` `peak_draws=126 < 500`（待 Phase C 导航钩子）；`power_warnings`: 原生 `3040×1904` `est_power_w=8.60W >= 7.00W`（`M1.0.3` 登记风险；相对 `M1.0` 基线 `8.49W` 仅 `+1.33% <= +2.0%` PASS；待 Phase B/E Eco 60Hz + DRS + Tile/FDM 压至 `< 7.0W`） |
| **主机与 Sanitizer 复核** | `build_host.sh`（5/5 强符号）；`build_y700_sanitizers.sh`（ASan+UBSan+TSan `0` 报错）；原生 `-O3` `smoke_test` PASS；`host_surface_lease_test`（ASan+TSan，`p99=0.23 ms, max=0.50 ms, uaf=0`）；`host_audio_focus_test`（ASan+TSan，`0.0/-12.0 dB / 15 ms`）；`host_atomic_file_test`（12/12 ASan+UBSan+LSan）；`host_crash_observability_test`（10/10 ASan+UBSan）；`run_kotlin_jvm_tests.sh` PASS；`test_phase_a_gates.py` 4/4 OK |
| **渲染分级与动态 DRS** | `M1.2.4` + `M1.2.5a`（LVP VVL `async=1/0, bcr=0/1/2` + RTX 4090 `dzn` 黄金表全部超额达标，`DRS 0` `inf dB`，`DRS 1..4` `SSIM 0.9983..0.9994` / `PSNR 48.66..52.89 dB`）；`M1.2.5b` 实机 `--drs-sweep`（LVP VVL + `dzn`，`sim_viol=0, vuid=0, white=0.000%`） |
| **ARM64 QEMU（`M1.6.4b`）** | `run_arm64_qemu_test.sh` `[1/7]..[7/7]` 全部退出 `0`：`smoke_test_arm64`（`DW8_QEMU_EMULATION=1`）、`y700_twin_selftest_arm64`、`dw8_host_arm64`、`M1.6.4b 1/3`（`x28_is_guest_base=1`）、`2/3`（`x28_is_guest_base=0` 无二次崩溃）、`3/3`（Release BOLT 热 `dw8_chunk_011.c:18618` / 冷 `dw8_chunk_220.c:3488`） |
| **统一主门禁裁决 JSON** | `build/host_pc/y700_matrix_out/phase_a_gate_verdict.json` — **`overall_pass: true`**，**`32/32` PASS（`0` 失败、`0` 跳过）**，`M1.0`–`M1.8` 全部 `PASS` |

#### 11.5.4 `D-08` 零物理真机依赖确认

Phase A 全部 9 个里程碑（`M1.0`–`M1.8`）、`32/32` 项自动化总门禁、双变体个人签名 APK（Release + `debug-repro` HWASan）与 AArch64 `qemu-aarch64` 三组真实崩溃/符号化验证均在 **无物理 `TB323FU` 真机** 的 WSL2 + Windows 环境下闭环通过。真机端到端热恢复（`< 20 ms`）、HWASan 真机实跑与旧 `debug.keystore` 包 SAF 无损迁移继续严格留待 `Gate-HW0` 执行。
