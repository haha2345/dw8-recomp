# DW8-Recomp Y700 实证收敛计划（Stage 0–3）

> 本文档严格控制在 **2 页 / 8 KB 以内**，遵循反熵与实证护栏：先清创并冻结纯净 FP32 真机正确性基线 `baseline-hw-correct`，再做单变量真机 A/B 优化。

## 当前阶段判定

真机首测（`2dc970a`）暴露了 `surface_gen` 失步黑屏、硬件 FP16 `RelaxedPrecision` 溢出黑块与 `VkImageFormatListCreateInfo` 吞掉 sRGB 解码三类硅片/驱动问题，证实原 `D-08`（WSL2 `Dozen + y700_sim`）无法代理 Adreno 840 `0842.31`。本项目立即切回**纯净基线 → 真机微探针 → 黄金图对标 → 单变量 A/B** 实证闭环。

## 四阶段收敛路线

### Stage 0 & 1a — 反熵清退与纯净 Core FP32 基线（已完成）
- **物理清退**：删除 `runtime/sim/`、`tools/sim/`、`docs/archive/`、`docs/specs/`、超长旧 Phase 文档及假契约测试/旧仿真日志；将 `check_dw8_assets.py` 迁至 `tools/asset_check/`。
- **纯 FP32 默认值**：Host、Android、`dw8_shader_lift_cli` 与全部内置着色器默认 `disable_fp16 = 1`（`0 RelaxedPrecision`、`0 OpTypeFloat 16`）；`DW8_VK_ALLOW_FP16=1` 仅作后续显式 opt-in 实验开关。
- **三条架构接缝收口**：
  1. **3D RT / 2D UI 分离**：`active_color_target` 与 `StretchRect` 兜底识别无深度/非 sRGB 的 RHW 2D 绘制及已 Resolve 后的回写，默认关闭离屏全屏 RT 分辨率拔高（`DW8_VK_PROMOTE_FULLSCREEN_RT=1` 才开）。
  2. **单一 Surface 生命周期入口**：冷启动 `create_device` 与 `hot_recover_swapchain` 统一收敛到 `sync_surface_and_swapchain_locked`；`jni_bridge.cpp` 在销毁窗口前先挂起 watchdog 豁免并执行安全有界排空。
  3. **全部优化与魔改默认 OFF**：`DW8_VkEnc` 异步线程（`DW8_VK_ENABLE_ASYNC_ENC`）、双队列 DMA（`DW8_VK_ENABLE_ASYNC_DMA`）、原生 BC 直传（`DW8_VK_NATIVE_BC`）、负 Mip LOD 偏移、`16x` 强开各向异性、空间锐化、`DW8_KTGL_VERT_PLUS`、`DW8_ULTRA_QUALITY`、`lod_scale=1.0`、移动端扩展（`local_read`/`tile_heap`/`fdm`/`display_timing`）、`VkImageFormatListCreateInfo` 与离线 `.dw8spv/.dw8vk/.cache` 预热均改为 opt-in。
- **正确性 Bug 修复**：Gamma LUT 同步路径消除 `LOAD_OP_DONT_CARE`；`P1-4` 改为按 `ps_allowed_loc_mask = vs_avail_mask` 懒重编原 PS 并缓存（废除白块替代）；多级 Mip 贴图按连续 `uploaded_mip_mask` 钳制 `VkImageView::levelCount` 且上传前强制退出 RenderPass 并 flush 编码器。
- **快速纯净出包**：`build_apk.sh` 默认零 PGO、零 ThinLTO、零 BOLT、零预热打包；`release` 锁定 `DW8_TEST_AUTOMATION=0`，`debug-repro` 放开诊断自动化入口；修复 `deploy_and_verify_y700.sh` 误剔除 `H*.bin` 问题。

### Stage 2a — 5 秒真机微探针与 `debug-repro` 诊断闭环（已完成）
- **5 秒微探针输出 `device_facts.json`**：真机实测 `x28`/ISA 边界、竖屏原生面板 `preTransform`、`MUTABLE_FORMAT_BIT`（Color 与 BC1–BC3 sRGB 视图采样/Clear）、VS→PS 接口链接规则。
- **真机 VVL 与自动化**：仅在 `debug-repro` 打入 NDK `libVkLayer_khronos_validation.so`，通过 Intent 开放 `--auto-load-save` 与手柄回放流。
- **单帧逐 Pass RT 二分器**：导出指定帧 `PASS[00..K]` 的 Color/Depth RT 及 `(min, mean, max)` RGB 统计，定位首个异常跳变 Pass 并映射对应 SM3/SPIR-V 反汇编。

### Stage 1b — 确定性门禁与验证弹药包（下一步）
- **未实现 API 桩计数器**：为 Win32/D3D9 桩建立原子命中表与高危分级表，退出断言 `high_risk_hits == 0`。
- **全资产大小写规范化扫描**：扩展检查器扫描散装目录树与 `.dpk` TOC 重名/大小写冲突。
- **验证弹药包**：零内存作弊单会话闭环（冷启动 → FMV → 菜单 → UI 换装 → 多关卡 → 存盘 → 重启读档），在原生 Windows PC/DXVK 上采集 **10–15 个异构场景存档、1:1 DXVK 黄金截图与确定性手柄输入回放流**。

### Stage 2b — 真机对标浸泡与 `baseline-hw-correct` 冻结
- 真机跑通五类场景（暗室/室外/水面/过场/HUD）DXVK 对标（真机 `VUID == 0`）。
- 完成 20–30 分钟连续 3D 战斗浸泡（监控 `VmRSS` / KGSL 显存单调泄漏）、音频焦点抢占与原子存盘验证。
- **人工签核打标 `baseline-hw-correct`**，随后剥离临时诊断转储代码。

### Stage 3 — 单变量真机 A/B 优化（仅在 `baseline-hw-correct` 之后）
- 在已冻结基线上重烘 `.dw8spv`/`.dw8vk`，**一次只开一个环境变量**在 Y700 真机实测帧耗时、功耗与画质（逐项评估 `NATIVE_BC`、异步编码、PGO/ThinLTO/BOLT、FP16 白名单、各向异性/锐化、16:10 视角等）；无收益或退步项直接物理删除。
