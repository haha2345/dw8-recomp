# 专项细则 06：「超越 PC 原版」五大技术突破与 16:10 Vert+ 推导（原总方案第 9 章）

> 返回总控索引：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md) ｜ 玩家总进度看板：[PROGRESS_ROADMAP.md](../PROGRESS_ROADMAP.md)

---

## 第 9 章：「超越 PC 原版」五大技术突破实施方案（含 `16:10 Vert+` 修正推导）

> [!IMPORTANT]
> **硬件红线复申**：禁用 9 个未支持 Vulkan 扩展（`VK_EXT_shader_object`、`VK_KHR_swapchain_maintenance1`、`VK_EXT_present_timing`、`VK_KHR_present_wait`、`VK_KHR_present_wait2`、`VK_EXT_extended_dynamic_state3`、`VK_KHR_maintenance8`、`VK_EXT_attachment_feedback_loop_layout`、`VK_KHR_unified_image_layouts`）；禁用 `MUTABLE_FORMAT_BIT + TILE_MEMORY_BIT_QCOM`；`QF[1]→QF[0]` release 禁带 Graphics bits；禁 `opendir(/sys/class/kgsl/kgsl-3d0)`；全库统一 `-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4`（`SVE_TOTAL == 0`）。
> **原版保真原则**：所有会改变原版引擎上限或显著拉高功耗的特性（`1.25×/1.5×` 兵力、`lod_scale`、HDR10 `750 nits`、`120 FPS` 插帧）一律设为**默认关闭、局内抽屉可选开启**。

### 9.1 支柱一：画质超越 PC 原版（修正 `16:10 Vert+` D3D9 行向量公式）
1. **真 `3040×1904` 16:10 `Vert+` 与像素精确延迟光照（`ERR-01` 正解）**：
   - 因 `TB323FU` `16:10`（$A_{\text{cur}} = \frac{3040}{1904} \approx 1.59664$）**窄于** `16:9`（$A_{\text{ref}} = \frac{16}{9} \approx 1.77778$），欲**保持水平视场角完全不变、垂直上下多看 `+11.35%` 视野（`Vert+`）**，定义：
     $$s_y = \frac{A_{\text{cur}}}{A_{\text{ref}}} = \frac{1.59664}{1.77778} \approx 0.89811, \qquad s_{y,\text{inv}} = \frac{1}{s_y} \approx 1.11345$$
   - 按 **D3D9 行向量约定**（$v_{\text{clip}} = v_{\text{view}} \cdot P$，即矩阵第 0 列缩放 $x$、第 1 列缩放 $y$）：
     $$P' = P \cdot \operatorname{diag}(1, s_y, 1, 1), \qquad (V P')^{-1} = \big(V P \cdot \operatorname{diag}(1, s_y, 1, 1)\big)^{-1} = \operatorname{diag}(1, s_{y,\text{inv}}, 1, 1) \cdot (V P)^{-1}$$
   - 在 `ktgl_hook.cpp` 中：对 VS 16:9 透视矩阵执行 **`m[5] *= 0.89811f`**（列主序则同步按转置位置乘 $y$ 轴焦距项，**严禁再乘 `m[0]`**）；在 PS 中检测 `InvViewProj`（$\|M \cdot VP_{\text{orig}} - I\|_\infty < 2\times 10^{-3}$）时，**行主序将其第 1 行乘 `1.11345f`；列主序则将其第 1 列（`m[1], m[5], m[9], m[13]`）乘 `1.11345f`**。
   - **激活前提陷阱与工程推荐方案（v2.1 核验）**：现 `dw8_vk_set_transform`（`vk_adreno_ops.cpp:2619-2624`）仅在 `bound_vs == 0u`（FFP）覆写 `c0..c3`；SM3.0 绘制全部走 `dw8_vk_set_shader_const_f`（`:3680-3683`）→ `dw8_ktgl_const_set_vs_f`（`ktgl_hook.cpp:648`）→ `dw8_ktgl_adjust_vs_proj_constants`（`:601`）。而 `is_d3d9_persp_16x9`（`:131-180`）**100% 拒绝 CPU 预乘 `ViewProj`/`WVP`** 且跳过 `DW8_KTGL_PASS_UNKNOWN`（`:611-612,655-656`），同时 `dw8_vk_push_constants_t`（`sm3_spv_emit.h:57-72`, `vk_adreno_core.cpp:674,683,1700`）已 **64 B 满载**（`static_assert == 64`）。**必须先抓运行日志确认 DW8 上传独立 `Proj` 还是预乘 `VP`/`WVP`**，再二选一实施：
     1. **首选**：在乘 `V*P` 之前直接**挂接 KTGL 相机投影构建器**（VS/PS `InvViewProj`/视锥裁剪天然同步一致）；
     2. **备选**：裁剪空间执行 `gl_Position.y *= 0.89811f` + 将 `dw8_vk_push_constants_t` 扩至 **`72/80 B`**（Vulkan 保证 `>=128 B`）下发 `ndc_scale` 并在延迟重建处执行 `ndc.y *= 1.11345f`（**严格对 UI、Shadow Map 与非 16:9 离屏 RT 关闭**）。同步重命名/废弃误导性 `hor_plus_enabled` / `get_hor_plus_ratio`（`ktgl_hook.cpp:59,120,594,626`）。
   - **UI 与 `22 px` 圆角**：UI 保持 `3040×1904` 均匀缩放 `min(3040/1920, 1904/1080) = 1.5833×`，四角锚定并统一内缩 `max(22px, RoundedCorner)`。设置保留 **`16:9` 上下黑边（letterbox：`3040×1710`，上下各 `97 px`；`3040×1904` 窄于 `16:9`，绝非左右 pillarbox）** 切换开关。
2. **`2048/4096` 阴影 + 旋转泊松 PCF + `16× AF`**：电池默认 `2048`（`D24S8`），Bypass 插电自动升 `4096`；`4-tap`（Eco）/ `8-tap`（Quality）黄金角旋转泊松 PCF。
3. **分层 `Heap[2]`/`Type[9]` + `local_read` 融合**：严格遵循 §4.4 逐附件预算（1 张 DRS 主瞬态 RT 尝试 `Type[10]`，其余瞬态 RT 与 `D24S8` 落 `Type[9]` `LAZILY_ALLOCATED`）。
4. **空间超分/CAS、双 RT SGSR2（Phase E）与可选 HDR10**：Phase A 止血版采用 `SPATIAL_CR_CAS`；Phase E 可补全真双 RT 时域 SGSR2（历史 `B10G11R11F` + MV + 深度）；**HDR10（`750 nits`）仅限 AC-Bypass 可选开启**，配 Reinhard 逆色调映射（UI 限亮 `203 nits`）。FMV 可选升级 GPU YUV 直传 + `Catmull-Rom` + 三角 PDF IGN 去色带。

### 9.2 支柱二：音频与双域 HD 线性马达振感
- **`1.5 ms` 前瞻 4× 多相 FIR NEON 真峰值限幅（`-1.0 dBTP`）** + `AAudio MMAP` `192` 帧 + 动态设备列表 + `AudioFocus`/`BECOMING_NOISY`。
- 7 类分级战斗触觉波形（N1–N6 点击、C1–C6/易武反击重击、暴风连击升频脉冲、无双双包络、觉醒心跳+终结、战马疾驰双击、战象/攻城阻尼轰鸣），外设与机身 `aw-haptic-hv` 严格分离路由。

### 9.3 支柱三：物理、双路径刷新率节奏与旁路供电温控
- 可选固定 `1/60s` 物理累加器（`max_substeps=2`）与 `150 ms` 三次缓动慢动作；
- **刷新率双路径**：Eco 档 **`modeId=5` 原生 `60 Hz`** 降低面板功耗；Balanced/Bypass 档 **`modeId=1` `120 Hz 2:1`**（`VK_GOOGLE_display_timing` 对齐偶数刷新边沿，与 `SwappyVk` 做真机对照）；AC-Bypass 实验开关下可选 `120 FPS` 相机插帧（逻辑仍锁 `60 Hz`）。
- **旁路供电、温控与 SELinux 权限安全架构（v2.1 核验修正）**：
  - **证据事实**（`MANIFEST_EXTRA.md` §4 & `y700_extra_dump/sys/thermal_power_kgsl.txt:320-455`）：现有 sysfs 探测采样自 **`uid=2000(shell)`**（非 `untrusted_app`）；即便 `shell` 亦对 `/sys/class/power_supply/{usb,wireless}/*` 及 `/sys/class/kgsl/kgsl-3d0/{gpu_available_frequencies,gpu_busy_percentage,temp,clock_mhz,gpuclk,max_gpuclk,num_pwrlevels,default_pwrlevel,thermal_pwrlevel}` 报 **`Permission denied`**（`devfreq/*` 不存在）。Android 16 上 `untrusted_app` 通常亦无权直读 `battery/*`、`thermal_zone*`、`gpubusy`。现 `runtime/sched/dw8_telemetry.c:93,226-257` 遇 `EACCES` 全读 `0.0f` 并**静默卡死在 `DW8_THERM_LEVEL_NORMAL`**！
  - **APK 进程内主通道（PRIMARY）**：① **`BatteryManager`**（`ACTION_BATTERY_CHANGED` `EXTRA_STATUS`/`EXTRA_PLUGGED`/`EXTRA_VOLTAGE`/`EXTRA_TEMPERATURE` + `BATTERY_PROPERTY_CURRENT_NOW`，于 `Gate-HW0` 校准符号与单位），旁路判定 = `BATTERY_STATUS_NOT_CHARGING` + `EXTRA_PLUGGED != 0`；② **`dlsym("libandroid.so")`** 动态加载 **`AThermalManager_acquireManager` / `AThermal_getThermalHeadroom` / `AThermal_getCurrentThermalStatus`**（兼容 `minSdk=29`）。
  - **sysfs 降级为备选兜底 + 诚实来源标记**：仅作 best-effort fallback（不作目录枚举），`EACCES` 仅记一次日志，并显式暴露 **`telemetry_source = {SIM, SYSFS, ANDROID_API, DEGRADED}`**（**严禁在读失败时静默伪装 `NORMAL`**）。*（进度分工：`dw8_telemetry.c` 的 `telemetry_source` 诚实降级、未知温度写 `-1` 及基础 `BatteryManager` 温度/供电推送已在 **Phase A `WP-A6`（`GAP-P0-09`）** 先行落地；完整 `dlsym("libandroid.so")` `AThermal` 动态加载与旁路供电电流校准仍于 Phase B `GAP-P1-12` / `Gate-HW0` 完成。）* `power_supply/battery/power_now` 与 `thermal_zone60/61/65/67` 仅保留作 **Phase D 外部 `adb shell` (`uid=2000`)** 实测命令；电池放电态才采燃料计 `power_now`。
- **动态外圈 `32×32` FDM**：GPU 帧耗 `>12.5 ms` 时中心 80% 与 UI 维持 `1:1`，外圈降采样 `2×2`（四角 `2×4`）。
- **8 核并行预编译**：`< 3.0 s` 首启全量编译，`< 150 ms` 热启。

### 9.4 支柱四：个人单机旗舰平板 UX
- `/sdcard/DW8` 全量 `25.37 GiB` 启动前一键体检（红/黄/绿列出核心/4 `.dpk`/47 `H*.bin`）；10 槽外部存储存档时光机（含 SHA-256 校验与 PC `save.dat` 一键导入导出）；
- 场景感知毛玻璃自适应触控 HUD（`22 px` 圆角避让 + 6 扇区护卫轮盘 + 跳过键 + 物理手柄 1 帧隐退）；
- `GameSir X5 Lite` / Xbox / DualSense / 触控统一 Pack-7 SDF 图元；
- 局内侧滑快捷抽屉（画质/阴影/DRS/兵力/LOD/电源档/振感/图元/实时遥测胶囊 + **「标记问题」** + **「导出诊断包」**）。

### 9.5 支柱五：实测瓶颈驱动的 AOT 编译器与 Oryon 2+6 BOLT 布局
- **按需触发**：仅当 Phase D 真机复杂场景 CPU 帧耗偏高时启动：真机多场景 `simpleperf` → `dw8_y700_hw.profdata` + `dw8_recomp.fdata` → 5 域 TBAA（`GAP-P1-15`）+ 非 `static` Top-500 热点直调 Hot-ABI（`GAP-P1-16`）+ 单态 IC 守卫（`GAP-P2-07`）+ `llvm-bolt`（`--icf=safe --jump-tables=aggressive`）。
- 强制门禁：BOLT 后必须保留 `NT_GNU_BUILD_ID` 供 §6.5 符号化，且 `llvm-objdump -d` 确认 **`SVE/CSSC/MOPS == 0`**。

---

