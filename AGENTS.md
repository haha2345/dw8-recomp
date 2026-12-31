# AGENTS.md — `dw8-recomp` 永久项目事实与工程红线

> 仅记录跨全周期的**永久不变量与红线**；严禁写入单阶段临时细节、僵尸归档或伪仿真流程。

## 1. 项目定位与唯一目标硬件

- **范围与合规**：个人独享《真·三国无双 7 with 猛将传 完全版》静态重编译移植（源 `DW8\Launch.exe` PE32 i386，25,901 函数，`0 RECOMP_TODO`）；**仅自用、不分发、不上架商店**，豁免多机型适配与商店合规。
- **唯一目标设备**：`Lenovo Legion Y700 Gen 5 (TB323FU)` — `SM8850P` Oryon 2+6 / Adreno 840 Vulkan `1.4.295`（driver `0x8034A01F` / `0842.31`） / `3040×1904@120Hz` / Android 16 (SDK 36) / `arm64-v8a` / 包名 `com.dw8recomp`。

## 2. 反熵与实证工程护栏（最高准则）

1. **Prune Immediately, Never Hoard**：已退役设备、失败实验、假工具链与过期测试/文档必须在同一变更中**物理删除**；仓库永久禁止 `docs/archive/`、`docs/specs/`、`tools/sim/`、`runtime/sim/` 等僵尸目录。
2. **No Fake Simulators or Self-Fulfilling Contract Tests**：禁止构造软件模拟器（如已删除的 `y700_sim` 或线性帧率猜测 JSON 模型）去猜真实硅片/驱动行为，禁止编写仅校验自撰 JSON Schema 的自证测试。一切结论必须由**真机执行、5 秒微探针（`device_facts.json`）、Khronos VVL 与 1:1 PC/DXVK 黄金截图差异**背书。
3. **Plain Correctness First, Single-Variable A/B Optimization**：在真机冻结 **`baseline-hw-correct`** 标签之前，默认必须为 **100% 纯 Core FP32（含内置 Shader 禁 `RelaxedPrecision`）、零引擎/视角/画质魔改、全部优化与离线预热缓存及 PGO/BOLT 默认 OFF**。后续每项优化必须独立环境变量门控、单变量真机 A/B 实测，退步或无收益者立即删除。
4. **Plan & Doc Budget**：现行计划与看板必须精简（`<= 2 pages` / `<= 8 KB`、3–5 个 Stage），严禁堆砌百 KB 仪式化规范文档。

## 3. 权威路径与受保护数据

- **现行计划与看板**（相对 `dw8-recomp/`）：`docs/STAGE_PLAN.md`（`<= 8 KB`）、`docs/PROGRESS_ROADMAP.md`（`<= 8 KB`）。
- **WSL2 编译工作区（`ext4`）**：`~/workspace/dw8-recomp` — 仅用于 NDK `arm64-v8a` 高速交叉编译与 Host 单元/VVL 测试；**严禁将 WSL2 `Mesa Dozen` 当作 Y700 硬件代理**。
- **权威资产（`D-01 Option B`，只读）**：`~/workspace/DW8_Canonical`（`25.37 GiB`，含全部 47 个 `H*.bin` 与 4 个 `.dpk`），`deploy_and_verify_y700.sh` 禁止剔除 `H*.bin`。
- **受保护数据/外部目录（严禁改删）**：`D:\BaiduNetdiskDownload\gta4-recomp`、`wushuang7\DW8`、`DW8_Canonical`、个人签名密钥 `~/.dw8_y700_personal.jks`、存档与备份（`/sdcard/DW8_Backups/saves/`、`/sdcard/DW8/dw8_save/`、`dw8_save/`、`save.dat`）、生成物 `generated/chunks/*.c`。

## 4. 构建、ABI 与 Vulkan 硬件红线

1. **Clang `PATH` 保护**：WSL2 脚本开头强制 `export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:$PATH"; export CC=/usr/bin/clang CXX=/usr/bin/clang++`；WSL2 禁外部 HTTPS 拉取。
2. **唯一出包流水线与个人签名 (`D-05`)**：`tools/android/build_apk.sh --variant release|debug-repro` 为唯一权威打包入口，锁定 `~/.dw8_y700_personal.jks` 与 `tools/android/expected_signing_cert_sha256.txt`，**绝不回退 `debug.keystore`**。`baseline-hw-correct` 冻结前默认零 PGO、零 ThinLTO、零 BOLT、零预热 `.dw8spv/.dw8vk`；`release` 强制 `DW8_TEST_AUTOMATION=0`，`debug-repro` 允许诊断自动化与真机 VVL。
3. **ARM64 ISA 与 `-ffixed-x28` 隔离**：全库 `-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4`（`SVE=0 MOPS=0 CSSC=0`），`-Wl,--build-id=sha1 -gdwarf-4 -gline-tables-only -fno-omit-frame-pointer`；`-ffixed-x28` 仅限 `dw8_runtime` 私有（`dw8_crash_handler.c`、`dw8_ring_log.c`、`jni_bridge.cpp` 禁带）。
4. **Vulkan 硬件红线**：禁 9 个 Y700 未支持扩展（`VK_EXT_shader_object`、`VK_KHR_swapchain_maintenance1`、`VK_EXT_present_timing`、`VK_KHR_present_wait`/`wait2`、`VK_EXT_extended_dynamic_state3`、`VK_KHR_maintenance8`、`VK_EXT_attachment_feedback_loop_layout`、`VK_KHR_unified_image_layouts`）与 `VK_AMD_buffer_marker`；禁 `MUTABLE_FORMAT_BIT + TILE_MEMORY_BIT_QCOM`；Adreno `0842.31` 默认禁挂 `VkImageFormatListCreateInfo`（防止 sRGB 解码被吞）；禁 `opendir(/sys/class/kgsl/kgsl-3d0)`；Surface 生命周期必须走单一入口并在销毁前安全排空在途 Present。
5. **PowerShell 5.1 → WSL2**：复杂 bash 写 UTF-8 无 BOM LF `.sh` 后经 `wsl.exe -d Ubuntu-24.04 -- bash ...` 执行；未经指示绝不执行 `git push`。

## 5. 标准验证命令

```bash
python3 tools/docs/check_docs_links.py --self-test && python3 tools/docs/check_docs_links.py
python3 tools/asset_check/check_dw8_assets.py ~/workspace/DW8_Canonical /tmp/preflight_assets.json
bash tools/android/build_apk.sh --variant release
bash tools/android/build_apk.sh --variant debug-repro
```
