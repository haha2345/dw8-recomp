# AGENTS.md — `dw8-recomp` 永久仿真环境与工程规范

本仓库后续所有 **Phase A / B / C / D / E** 移植、渲染修复、性能优化与回归验证工作，**强制固定使用已标定的 WSL2 Lenovo Legion Y700 Gen 5（`TB323FU` / Snapdragon 8 Elite Gen 5 `SM8850P` Oryon 2+6 / Adreno 840 Vulkan `1.4.295` / `3040×1904@120Hz` / Android 16 SDK 36）仿真环境**。

## 1. 权威路径（WSL2 `Ubuntu-24.04` 原生 `ext4`）

| 角色 | 路径 | 说明 |
| :--- | :--- | :--- |
| 统一仿真套件 | `~/workspace/y700-sim-kit` | `include/y700_sim.h`、`build/liby700_sim.a`、`build/liby700_preload.so`、`device_profile/y700_vk_allowlist.txt`、`device_profile/y700_calibrated_perf_model.json` |
| 主力编译/运行工作区 | `~/workspace/dw8-recomp` | 所有 Host 构建与矩阵跑分在 `ext4` 上执行，禁止直接把 6 并发 I/O 压在 `/mnt/d` |
| 权威游戏资产（`D-01 Option B`） | `~/workspace/DW8_Canonical` | 全量 `25.37 GiB`（含 47 个 `H*.bin` = `5,582,332,871 B` + 4 个 `DW8_DLC_00..03.dpk` = `12,240,948,416 B`），只读隔离 |
| Windows 源码同步镜像 | `D:\BaiduNetdiskDownload\wushuang7\dw8-recomp` | 持久化源码、脚本、文档与验收报告回写目录 |
| RTX 4090 Dozen ICD | `~/.local/y700_sim_dzn/dzn_icd.json` | Mesa Dozen `26.3.3`（回退 `~/.local/dw8_dzn_rtx4090/dzn_icd.json`） |

> **Windows `gta4-recomp` 目录红线**：严禁修改 `D:\BaiduNetdiskDownload\gta4-recomp`；`dw8-recomp` 自身严禁手改 `generated/chunks/*.c` 及 `build/android_arm64/prewarm/shaders_v1.dw8spv` 二进制格式。

## 2. 必须遵守的环境护栏

1. **工具链 `PATH` 保护**：在 WSL2 脚本开头必须前置：
   ```bash
   export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:$PATH"
   export CC=/usr/bin/clang CXX=/usr/bin/clang++
   ```
   防止 `/opt/android-ndk/...` 的 Clang 覆盖系统 Ubuntu Clang 18。
2. **强制 `Xvfb :99`（`3040x1904x24`）**：禁止在 WSLg `:0`（会钳位至 `1470×923`）上采集截图或跑分。
3. **Android ARM64 `-ffixed-x28` 隔离**：Linux/WSL2 x86_64 宿主构建自动链接 `~/workspace/y700-sim-kit/build/liby700_sim.a`；Android `arm64-v8a` 构建（`android/app/src/main/cpp/CMakeLists.txt`）保持编译 `runtime/sim/y700_sim.c`（`-ffixed-x28`），严禁把 x86_64 静态库混入 NDK 构建。
4. **PowerShell 5.1 -> WSL2 执行规范**：复杂 bash 逻辑必须写入 UTF-8（无 BOM, LF）`.sh` 脚本再通过 `wsl.exe -d Ubuntu-24.04 -- bash /mnt/c/.../script.sh` 执行；WSL2 内禁止外部 HTTPS 拉取。

## 3. 已标定性能/功耗模型（严禁退回旧静态公式）

- 唯一模型源：`~/workspace/y700-sim-kit/device_profile/y700_calibrated_perf_model.json`（环境变量 `Y700_PERF_MODEL_JSON`）。
- 回归公式（基于 `TB323FU` 真机标定）：
  - `gpu_ms = 6.20718 + 0.65431 * (fdraws / 1000) + 1.03254 * (active_ib / 1000)`（真机交叉验证 MAPE `5.61%` vs 旧静态公式 `52.79%`）
  - `watts  = 0.50733 + 0.94119 * (fdraws / 1000) + 0.99243 * (active_ib / 1000)`（真机交叉验证 MAPE `10.85%` vs 旧静态公式 `41.06%`）
- `dw8_host_y700` 启动时在 `[y700_host_metrics]` 末尾直接输出 `cal_gpu_ms=... cal_watts=...`，`tools/sim/audit_sim_quality.py` 自动加载同一 JSON 文件；当 `[vk_adreno]` 遥测缺失时必须 **硬失败并输出 `null`**，严禁伪造默认值。

## 4. 标准一键验证命令

```bash
# 仅跑资产预检 + 构建 + 核心契约门禁 + ARM64 ISA 审计
bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --sync-from-win --mode gates

# 快速单场景回归 (S3_XLCombat_VCOMP4 via y700_parallel_runner.py)
bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --mode quick

# 严格 Khronos VVL 零错误审计 (Lavapipe, LP_NUM_THREADS=8)
bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --mode vvl

# 完整 6+1 矩阵 (Wave1 冷采 -> 缓存合并 -> Wave2 零 miss 热跑 -> 独立 VVL -> 标定审计)
bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --mode full --workers 6 --sync-to-win
```

## 5. 不可妥协的退出门禁（Pass Criteria）

- `check_dw8_assets.py` 退出码 `0`（`hbin_count == 47` / `5,582,332,871 B`，`dlc_count == 4` / `12,240,948,416 B`）
- `y700_sim_selftest` 全部 PASS（含 8 线程并发 GIPA 包装、TB323FU `sysfs` 陷阱、`openat` 透传）
- `audit_sim_quality.py --self-test` PASS
- Lavapipe + `VK_LAYER_KHRONOS_validation` 严格审计：**`VUID == 0`**
- 全分片：`Y700_SIM VIOLATION == 0`、`premature_exit == false`、Wave 2 **`pso_misses == 0`** 且 `wave2_peak_draws >= 0.70 * wave1_peak_draws`
- 视觉审计：全部 `3040×1904` PNG 经过人工/工具逐张检查，无黑屏、全白、裁切或误退菜单画面
- 如产出 `arm64-v8a` `.so`：`~/workspace/y700-sim-kit/tools/check_y700_arm64_isa.sh` 必须确认 `SVE=0 MOPS=0 CSSC=0`
