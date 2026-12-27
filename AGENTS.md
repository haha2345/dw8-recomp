# AGENTS.md — `dw8-recomp` 永久项目事实与工程红线

> 仅记录跨全周期的**永久不变量与红线**；严禁写入单 Phase 临时升级路线或任务拆解。

## 1. 项目定位与唯一目标硬件

- **范围与合规**：个人独享《真·三国无双 7 with 猛将传 完全版》静态重编译移植（源 `DW8\Launch.exe` PE32 i386，25,901 函数）；**仅自用、不分发、不上架商店**，豁免多机型适配与商店合规。
- **唯一目标设备**：`Lenovo Legion Y700 Gen 5 (TB323FU)` — `SM8850P` Oryon 2+6 / Adreno 840 Vulkan `1.4.295` / `3040×1904@120Hz` / Android 16 (SDK 36) / `arm64-v8a` / 包名 `com.dw8recomp`。
- **仿真先行 (`D-08`)**：Phase A–C 100% 在本地 WSL2 标定仿真环境验收，`Gate-HW0`（Phase D 入口）才首次接真机。

## 2. 权威 SSOT 与看板路径（相对 `dw8-recomp/`）

- 玩家总进度看板：`docs/PROGRESS_ROADMAP.md`
- 总方案精简总控索引：`docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md`
- 分模块技术细则（每份 `<45 KB`）：`docs/specs/*.md`
- WSL2 标定仿真工作流：`docs/y700_wsl2_calibrated_sim_workflow.md`
- 历史/旧平台归档（勿作现行规格）：`docs/archive/`

## 3. 权威路径与用户数据隔离红线

| 角色 | 路径 | 约束 |
| :--- | :--- | :--- |
| 统一仿真套件（`ext4`） | `~/workspace/y700-sim-kit` | `liby700_sim.a` / `liby700_preload.so` / `y700_vk_allowlist.txt` / `y700_calibrated_perf_model.json` |
| 主力编译工作区（`ext4`） | `~/workspace/dw8-recomp` | 所有 Host 构建与 6 并发矩阵在 `ext4` 执行，禁压 `/mnt/d` |
| 权威资产（`D-01 Option B`） | `~/workspace/DW8_Canonical` | `25.37 GiB`（47 `H*.bin` = `5,582,332,871 B` + 4 `.dpk` = `12,240,948,416 B`），**只读** |
| Windows 源码镜像 | `D:\BaiduNetdiskDownload\wushuang7\dw8-recomp` | Git 仓库本体、文档与验收报告持久化目录 |
| RTX 4090 Dozen ICD | `~/.local/y700_sim_dzn/dzn_icd.json` | Mesa Dozen `26.3.3`（回退 `~/.local/dw8_dzn_rtx4090/dzn_icd.json`） |

- **受保护数据/外部目录（严禁改删）**：`D:\BaiduNetdiskDownload\gta4-recomp`、原版资产 `wushuang7\DW8` 与 `DW8_Canonical`、个人签名密钥 `~/.dw8_y700_personal.jks`、存档与 10 槽备份（`/sdcard/DW8_Backups/saves/`、`/sdcard/DW8/dw8_save/`、`dw8_save/`、`save.dat`）。
- **生成物护栏**：严禁手改 `generated/chunks/*.c` 及破坏 `build/android_arm64/prewarm/shaders_v1.dw8spv` 二进制格式。

## 4. 构建、ABI、Vulkan 与仿真红线

1. **Clang `PATH` 保护**：WSL2 脚本开头强制 `export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:$PATH"; export CC=/usr/bin/clang CXX=/usr/bin/clang++`，防止 NDK Clang 覆盖系统 Clang 18；WSL2 禁外部 HTTPS 拉取。
2. **强制 `Xvfb :99`（`3040x1904x24`）**：禁止在 WSLg `:0`（钳位 `1470×923`）采图或跑分。
3. **唯一出包流水线与个人签名 (`D-05`)**：`tools/android/build_apk.sh`（`--variant release|debug-repro`）为唯一权威打包入口，`build.gradle.kts` 仅作 IDE 同步；强制锁定 `~/.dw8_y700_personal.jks` 与 `tools/android/expected_signing_cert_sha256.txt`，**绝不回退 `debug.keystore`**。
4. **ARM64 ISA 与 `-ffixed-x28` 隔离**：全库 `-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4`（**`SVE=0 MOPS=0 CSSC=0`**），`-Wl,--build-id=sha1`、`-gdwarf-4 -gline-tables-only -fno-omit-frame-pointer`；`-ffixed-x28` 严格限定 `dw8_runtime` 私有（`dw8_crash_handler.c`/`dw8_ring_log.c`/`jni_bridge.cpp` 禁带）；Android 禁混入 x86_64 `liby700_sim.a`。
5. **Vulkan 硬件红线**：禁 9 个 Y700 未支持扩展（`VK_EXT_shader_object`、`VK_KHR_swapchain_maintenance1`、`VK_EXT_present_timing`、`VK_KHR_present_wait`/`wait2`、`VK_EXT_extended_dynamic_state3`、`VK_KHR_maintenance8`、`VK_EXT_attachment_feedback_loop_layout`、`VK_KHR_unified_image_layouts`）与 `VK_AMD_buffer_marker`；禁 `MUTABLE_FORMAT_BIT + TILE_MEMORY_BIT_QCOM`；`QF[1]→QF[0]` release 禁带 Graphics bits；禁 `opendir(/sys/class/kgsl/kgsl-3d0)`。
6. **标定性能模型（v2 唯一源）**：`y700_calibrated_perf_model.json`（仓内镜像 `tools/sim/models/y700_calibrated_perf_model_v2.json`，4 特征，MAPE `5.3% / 6.18%`），禁退回旧公式；`[vk_adreno]` 遥测缺失必须**硬失败并输出 `null`**。
7. **PowerShell 5.1 → WSL2**：复杂 bash 写 UTF-8 无 BOM LF `.sh` 后经 `wsl.exe -d Ubuntu-24.04 -- bash ...` 执行。

## 5. 标准验证命令与不可妥协退出门禁

```bash
bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --sync-from-win --mode gates
bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --mode vvl   # 新 shader/PSO 必先过 Lavapipe VVL
bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --mode quick
bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --mode full --workers 6 --sync-to-win
```

- `check_dw8_assets.py` 退出 `0`；`y700_sim_selftest`、`audit_sim_quality.py --self-test`、`test_phase_a_gates.py`、`tools/docs/check_docs_links.py` 全 PASS；
- Lavapipe VVL `VUID == 0`；全分片 `Y700_SIM VIOLATION == 0`、`premature_exit == false`、Wave 2 `pso_misses == 0` 且 `wave2_peak_draws >= 0.70 * wave1_peak_draws`；
- ARM64 产物：`check_x28_abi.py`、`check_jni_exports.py`、`check_arm64_isa.sh`（`SVE=0 MOPS=0 CSSC=0`）与 `apksigner` 证书指纹全 PASS。
