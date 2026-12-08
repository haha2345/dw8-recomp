# dw8-recomp

《真·三国无双 7 with 猛将传》(Dynasty Warriors 8: Xtreme Legends Complete Edition) 的 **x86-32 静态重编译（Static Recompilation）** Linux / Android ARM64 原生移植项目。

- **首发目标设备**：**Retroid Pocket 6**（高通骁龙 8 Gen 2 / Adreno 740 / `arm64-v8a` / Android API 29+ / 原生实体手柄 + 主动散热）
- **合规原则（BYOG — Bring Your Own Game）**：本仓库**不包含任何原版游戏可执行文件、反编译/重编译生成的游戏代码（`generated/`）或任何美术/音视频资产**。用户需自备合法拥有的 PC 版游戏目录（`Launch.exe`、`LINKDATA.IDX`、`LINKDATA0..3.BIN`、`RES/`），在本地通过工具链生成可运行程序与 APK。

## 技术栈与核心优化架构

| 模块 | 选型与实现 | 核心优化特性 |
| :--- | :--- | :--- |
| x86-32 静态重编译器 | `tools/lift/dw8_lift.py` + `runtime/core/cpu.h` | 全量提升 **25,998** 个唯一 `.text` 函数（`0 RECOMP_TODO`）；`GVA` 零重定位常量折叠；16 字节对齐 `XMM` 原生 **128-bit SSE/ARM64 NEON** 向量化；全程序两遍跨函数 **EFLAGS 死代码消除**（消除 **50.1%** 死标志位计算）；保留 LZ77/RLE 前向重叠语义的原生块级 `REP MOVS/STOS` |
| D3D9 渲染与数学库 | `dxvk-native 3.2.0` + 微软官方 [`DirectXMath`](https://github.com/microsoft/DirectXMath) | 官方 `DirectXMath` SSE2/ARM64 NEON 硬件加速 `d3dx9_43` 矩阵/四元数/平面运算；CTAB 着色器常量表 SIMD 批量转置与单次上传；**1 MiB O(1) 无锁动态 VB/IB 槽表**；3.9 KiB L1D 冗余渲染状态过滤器 |
| 免 Root 驱动与掌机适配 | `bylaws/libadrenotools` + Mesa Turnip + JNI 桥 | 免 Root 加载 Turnip（`v25.3.0-R11` / `v26.0.0-R8+`）；`.extracted_stamp` 时间戳免重复解压；持久化 `MESA_SHADER_CACHE_DIR` 与 `DXVK_STATE_CACHE_PATH`；`ANativeWindow` 切后台渲染排空与阻塞保护 |
| 客户机内存与文件 I/O | 4 GiB 扁平地址空间 (`mem.c`) + `KERNEL32` (`kernel32_shim.c`) | O(1) 边界标记双向合并 32 位堆分配器 + `>= 256 KiB` 空闲块 `MADV_DONTNEED` 物理页回收；CS+0x10 无全局锁 O(1) `CRITICAL_SECTION`；2,048 槽二路组相联大小写路径缓存 + `LINKDATA0..3.BIN` `POSIX_FADV_RANDOM` |
| 音频 / OpenMP / 输入 | `FAudio` + `VCOMP100` 线程池 + `SDL2` / 原生手柄注入 | FAudio 1,024 槽 O(1) 语音标签快表（AAudio 低延迟后端）；4 线程 `VCOMP100` OpenMP 并行池；完整适配 Retroid Pocket 6 实体手柄与 17 项注册表画质/音量设置 |

## 目录结构

```text
dw8-recomp/
├── docs/                   # 逆向文档、Retroid Pocket 6 硬件画像、配置注册表契约
├── analysis/               # 基线元数据、导出符号与跳转表清单
├── third_party/            # FAudio、DirectXMath (MIT)、libadrenotools 等源码依赖
├── tools/
│   ├── lift/               # x86-32 -> C 静态重编译器 (dw8_lift.py) 与分块并行编译脚本
│   └── android/            # Android ARM64 NDK 构建、QEMU AArch64 验证与 APK 打包脚本
├── runtime/
│   ├── core/               # 4 GiB 32 位客户机地址空间、双向合并堆、指令分发器、PE 加载器
│   ├── win32/              # KERNEL32 / USER32 / GDI32 / ADVAPI32 / SHELL32 / WINMM / steam_api 垫片
│   ├── vcomp/              # VCOMP100.DLL OpenMP 多线程工作池垫片
│   ├── d3d9_bridge/        # D3D9 32↔64 COM 桥、CTAB 常量表、DirectXMath 加速 d3dx9_43、dxvk-native 后端
│   ├── audio/              # XAudio2 2.7 / XAPO -> FAudio 后端
│   ├── video/              # DirectShow / WMAsfReader COM 垫片
│   └── input/              # DirectInput 8 -> SDL2 / Android 原生手柄直通
├── host_pc/                # Linux/WSL2 桌面宿主、单元测试 (smoke_test) 与无头基准套件
└── android/                # Retroid Pocket 6 Android 工程（Kotlin 启动器 + CMake NDK arm64-v8a）
```

## 快速构建与验证（WSL2 Ubuntu 24.04 / Linux）

1. **静态提升原版 `Launch.exe` 并编译重编译库**：
   ```bash
   ./tools/lift/dw8_lift.py --selftest
   ./tools/lift/build_lifted.sh /path/to/DW8/Launch.exe
   ```
2. **构建桌面端宿主并运行单元测试 / 实机战斗验证**：
   ```bash
   ./host_pc/build_host.sh
   ./build/host_pc/smoke_test /path/to/DW8/Launch.exe
   ./host_pc/run_menu_battle_test.sh /path/to/DW8
   ```
3. **交叉编译 Android `arm64-v8a`（`-march=armv8.2-a+crypto+fp16+dotprod+rcpc`）、QEMU 验证并打包签名 APK**：
   ```bash
   ./tools/android/build_android_arm64.sh
   ./tools/android/run_arm64_qemu_test.sh /path/to/DW8
   ./tools/android/build_apk.sh
   ```
   生成的安装包位于 `build/android_arm64/dw8-recomp-rp6-debug.apk`。

## 当前状态

- **Phase 1–5 & Batch 1–4 性能优化全部完成**：`Launch.exe` 全量 25,998 个函数重编译零缺失；吕布传、魏传、吴传、蜀传、晋传五大势力多场景多武将实机 3D 战斗、音频、手柄输入及 Retroid Pocket 6 Android `arm64-v8a` APK 构建签名全链路通过。
- 详见 [docs/pe_inventory.md](docs/pe_inventory.md)、[docs/config_registry_spec.md](docs/config_registry_spec.md) 与 [docs/target_profile_rp6.md](docs/target_profile_rp6.md)。
