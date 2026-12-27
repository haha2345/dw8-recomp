# `dw8-recomp` 已标定 WSL2 Y700 Gen 5 仿真环境工作流

> 本环境由 `y700-sim-kit`（Lenovo Legion Y700 Gen 5 `TB323FU` / Snapdragon 8 Elite Gen 5 `SM8850P` Oryon 2+6 / Adreno 840 Vulkan `1.4.295` / `3040×1904@120Hz` / Android 16 SDK 36）与 `gta4-recomp` 真机四维对标标定结果共同固化。

## 架构总览

```text
Windows (源码镜像)                                 WSL2 Ubuntu-24.04 (ext4 高速执行)
D:\BaiduNetdiskDownload\wushuang7\dw8-recomp  <--> ~/workspace/dw8-recomp
D:\BaiduNetdiskDownload\y700_universal_sim_kit_bundle\y700-sim-kit
                                              <--> ~/workspace/y700-sim-kit
  (D-01 Option B: 47 H*.bin + 4 .dpk)              ~/workspace/DW8_Canonical (25.37 GiB)
```

- **Host/WSL2 x86_64 目标**：通过 `CMakeLists.txt` 与 `host_pc/build_host.sh` 自动检测并链接 `~/workspace/y700-sim-kit/build/liby700_sim.a`（`DW8_USE_Y700_SIM_KIT=1`），运行时自动注入 `LD_PRELOAD=~/workspace/y700-sim-kit/build/liby700_preload.so` 与 `Y700_PERF_MODEL_JSON`。
- **Android `arm64-v8a` 目标**：保持在 `android/app/src/main/cpp/CMakeLists.txt` 中使用 `-ffixed-x28` 直接编译 `runtime/sim/y700_sim.c`，确保零跨架构污染。
- **GPU 回读优化**：`vk_adreno_ops.cpp` 的 `--dump-frame` 回读优先申请 `HOST_VISIBLE | HOST_CACHED` 并先批量 `std::memcpy` 再做 BGRA->RGBA 转换，消除 WSL2 Dozen 上的 15–27s 标量 WC 读取卡顿。

## 常用命令

| 场景 | 命令 |
| :--- | :--- |
| 仅预检 + 构建 + 核心契约门禁 | `bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --sync-from-win --mode gates` |
| 单场景快速回归（`S3_XLCombat_VCOMP4`） | `bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --mode quick` |
| 严格 Lavapipe + Khronos VVL（`VUID == 0`） | `bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --mode vvl` |
| 完整双波次 + 独立 VVL + 标定审计 | `bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --mode full --workers 6 --sync-to-win` |
| 从 `y700-sim-kit` 调用 | `bash ~/workspace/y700-sim-kit/tools/run_dw8_wsl2_sim.sh --mode full` |
| `y700_parallel_runner.py` 直跑 | `python3 ~/workspace/y700-sim-kit/tools/y700_parallel_runner.py --profile ~/workspace/y700-sim-kit/profiles/dw8_y700_matrix.json` |

## 标定模型与旧公式对比

| 模型 | GPU 耗时 MAPE | 整机功耗 MAPE | 来源 |
| :--- | :---: | :---: | :--- |
| 旧版未标定静态公式 | `54.68%` | `42.22%` | 已废弃 |
| **新版 `TB323FU` 回归模型（`model_version: 2`，4 特征，`2128×1332` 标定基准）** | **`5.3%`（max `13.97%`）** | **`6.18%`（max `9.12%`）** | `~/workspace/y700-sim-kit/device_profile/y700_calibrated_perf_model.json` |

> **关键提示**：
> - **原生 `3040×1904` 功耗预警**：`dw8_3040x1904_sanity` 基准（`1070 draws, 823 IB, 5.788 MPix`）在 `model_version: 2` 下预测 **`12.09 ms / 7.60 W`**，**超出 `< 7.0 W` 整机功耗预算**；需结合 DRS、Eco 原生 `60 Hz`（`modeId=5`）或 Phase E Tile/FDM 优化压入甜点线。
> - **双后端执行纪律**：`dzn` 对外暴露 API 为 `1.2.363` 且管线编译存在已知缺陷，任何新着色器 / PSO 必须**先跑 `--mode vvl`（Lavapipe + Khronos VVL，`VUID == 0`）**，再上 `RTX 4090 dzn` 执行并行回归。

## 产物目录（物理隔离）

```text
build/host_pc/y700_matrix_out/
├── preflight_assets.json
├── matrix_summary.json
├── matrix_report.md
├── fast/                    # S0/S1/S3/S9(Lavapipe VVL)/S11/S12 日志与 vvl_menu660 截图
├── wave1_cold/<shard_id>/   # Wave 1 冷采日志与 3040x1904 PNG
└── wave2_warm/<shard_id>/   # Wave 2 热跑零 miss 日志与 3040x1904 PNG
```
