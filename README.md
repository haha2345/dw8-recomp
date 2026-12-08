# dw8-recomp

《真·三国无双 7 with 猛将传》(Dynasty Warriors 8: Xtreme Legends Complete Edition) 的 **x86-32 静态重编译（Static Recompilation）** 安卓原生移植项目。

- **首发目标设备**：**Retroid Pocket 6**（高通骁龙 8 Gen 2 / Adreno 740 / ARM64-v8a / 原生实体手柄 + 主动散热）
- **合规原则（BYOG — Bring Your Own Game）**：本仓库**不包含任何原版游戏可执行文件、反编译/重编译生成的游戏代码或游戏美术/音视频资源**。用户需自备合法拥有的 PC 版游戏文件，在本地通过构建工具链生成可运行程序。

## 技术栈总览

| 模块 | 选型 | 说明 |
| :--- | :--- | :--- |
| 逆向分析与结构还原 | [`morluto/rea`](https://github.com/morluto/rea) + Ghidra（WSL2 Ubuntu 24.04） | 函数/跳转表测绘、OpenMP/DirectShow/XAudio2/配置结构逆向 |
| x86-32 静态重编译 | `pcrecomp` 路线（32 位扁平虚拟地址空间） | 将 `Launch.exe`（5.82 MB `.text`）静态提升为可移植 C/C++ |
| 图形翻译与驱动 | `dxvk-native` (D3D9 → Vulkan) + `libadrenotools` + Mesa Turnip | Adreno 740 免 Root 加载 Turnip（基线 `v25.3.0` / `v26.0.0-R6+`） |
| 音频 | `FAudio` → SDL2/SDL3 → AAudio | 原生接管 XAudio2 2.7，支持内置 `KOVS` Ogg / `ATSL` 语音 |
| 视频过场 | DirectShow COM 垫片（MVP 阶段跳过，后期接 FFmpeg） | 兼容约 7 GB ASF/WMV 过场动画 |
| 输入 | DirectInput 8 垫片 → SDL2/SDL3 GameController | 优先完美适配 Retroid Pocket 6 实体手柄，附带可选触控层 |

## 目录结构

```text
dw8-recomp/
├── docs/                   # 逆向文档、目标硬件画像、子系统契约
├── analysis/               # 基线元数据、Ghidra/rea 导出符号与跳转表清单
├── tools/
│   ├── lift/               # 静态重编译配置与脚本
│   └── asset_check/        # 原版资源校验与可选瘦身工具
├── runtime/
│   ├── core/               # 32 位 guest 内存池、间接调用分发器、SEH 桥
│   ├── win32/              # KERNEL32 / USER32 / ADVAPI32 / SHELL32 / WINMM / steam_api 垫片
│   ├── vcomp/              # VCOMP100.DLL OpenMP 垫片
│   ├── d3d9_bridge/        # D3D9 32↔64 COM Thunk + d3dx9_43 (7 函数) + dxvk-native
│   ├── audio/              # XAudio2 2.7 -> FAudio
│   ├── video/              # DirectShow / WMAsfReader 垫片
│   └── input/              # DirectInput 8 -> SDL2/SDL3
├── host_pc/                # PC 端调试宿主（先在桌面跑通再交叉编译安卓）
└── android/                # Android Studio / NDK 工程（含 libadrenotools 与 Turnip 配置）
```

## 当前阶段

- **Phase 1（进行中）**：环境初始化 + 使用 `rea` + Ghidra 深度测绘 `Launch.exe`（OpenMP / DirectShow / D3D9 / 配置表） + `pcrecomp` 静态提升 PoC。
- 详见 [docs/pe_inventory.md](docs/pe_inventory.md) 与 [docs/target_profile_rp6.md](docs/target_profile_rp6.md)。
