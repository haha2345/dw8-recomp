# dw8-recomp

> **《真·三国无双 7 with 猛将传》(Dynasty Warriors 8: Xtreme Legends Complete Edition)** 的 **x86-32 静态重编译（Static Recompilation）** Linux / Android ARM64 原生移植项目

![Platform](https://img.shields.io/badge/Platform-Android%20ARM64%20%7C%20Linux%20x86__64-0288D1)
![Target](https://img.shields.io/badge/Target-Retroid%20Pocket%206%20(Snapdragon%208%20Gen%202)-2E7D32)
![Graphics](https://img.shields.io/badge/Graphics-DXVK--Native%203.2.0%20%7C%20Mesa%20Turnip-EF6C00)
![Policy](https://img.shields.io/badge/Policy-BYOG%20Clean--Room-546E7A)

![故事模式《十常侍之乱》吕布 3D 实机近战 (1600x900 真高建模/贴图/阴影/16x过滤 · 53.4 FPS 均值)](docs/images/05_story_lubu_combat_60fps.png)

> [!IMPORTANT]
> **合规声明（BYOG — Bring Your Own Game）**：本仓库**不包含任何原版游戏可执行文件（`Launch.exe`）、游戏资产（`LINKDATA*.BIN` / `RES/`）、重编译生成的版权衍生 C 代码（`generated/`）或私有签名密钥（`*.jks`）**。用户需自备合法拥有的 PC 版游戏目录，在本地使用本仓库提供的静态提升工具链与构建脚本生成可执行程序与安装包。

---

## Retroid Pocket 6 真机实测图集

以下截图全部采集自 **Retroid Pocket 6（高通骁龙 8 Gen 2 / Adreno 740 / Android ARM64）** 实机运行现场（无外接电脑推流，本地原生 Vulkan 渲染）：

| 启动器与真高甜点预设 (`1600x900`) | 过场动画 FFmpeg 标清硬解 (`60 FPS`) |
| :---: | :---: |
| ![精简版 RP6 启动器](docs/images/01_rp6_launcher_sweetspot.png) | ![开局动画 FFmpeg 解码](docs/images/02_opening_cutscene_ffmpeg.png) |
| **真高甜点单行档位**：默认 `0: RP6 甜点高画质`（`1600×900` · 真高建模 `LOD=0`/全高清贴图 `Texture=0`/动态阴影/16x 过滤），自动识别 `[FW: Retro]` 并免 Root 加载 Turnip `v25.3.0-R11` | **标清过场无损回退**：`RES/H*.bin -> RES/M*.bin` + `J*.bin` 音频同步，节省 `5.20 GiB` 存储空间并满帧播放 |

| 主菜单 1:1 RP6 Retro 按键图标 | 战前地图播报 (`0` 黑色网格抖动) |
| :---: | :---: |
| ![主菜单 Retro 按键对齐](docs/images/03_main_menu_retro_glyphs.png) | ![战前播报零黑网格](docs/images/04_story_briefing_zero_flicker.png) |
| **程序化 Retro 图标替换**：运行时 FNV-1a 捕获 Pack-7 键位精灵，1:1 映射掌机物理 `B / A / Y / X` 决定与返回布局 | **修复过场黑网格抖动**：关闭 Turnip GPL 异步管线链接并补全 `SEL 暂停` / `START 跳过` 图标，流式加载全程 `0` 黑块 |

| 故事模式《十常侍之乱》(`44.8–60.2 FPS`, 均 `53.4`) | 自由模式 `.dpk` 分片 DLC (`12,137` 项全解锁) |
| :---: | :---: |
| ![故事模式吕布实战](docs/images/05_story_lubu_combat_60fps.png) | ![自由模式 DLC 列表](docs/images/06_freemode_dpk_dlc_list.png) |
| **真高人物建模与物理阴影**：修复 `0=高` 注册表极性后，30 敌兵同屏下五官、甲胄褶皱与石砖阴影纤毫毕现（`fdraws=2462..2899`） | **4 个 `< 3.8 GiB` 分片 DLC**：通过 `DW8_DLC_00..03.dpk` 虚拟文件系统 `O(log N)` 挂载全部 21 组 DLC |

| 自由模式 DLC《博望坡之战·曹操军》(原生 `1080p` 真高特写) | 将星模式 3D 据点与事件对话 |
| :---: | :---: |
| ![博望坡之战室外混战](docs/images/07_dlc_bowangpo_outdoor_battle.png) | ![将星模式 3D 据点](docs/images/08_ambition_mode_3d_camp.png) |
| **16x 各向异性 + 零景深模糊**：原生 `1920×1080` 下敌兵面部、长枪木纹、旗帜与岩石地貌清晰锐利；默认 `900p` 甜点档同场景实测 **`46.8–61.5 FPS`（均值 `57.1`）** | **多模式全链路验证**：将星模式 3D 据点建造、事件对话、小地图与物理阴影完整渲染 |

---

## 整体技术架构

```mermaid
flowchart TB
    subgraph Offline["离线静态重编译与打包工具链"]
        PE["Launch.exe (x86-32 PE)"] -->|"dw8_lift.py (25,901 函数, SSE->NEON, EFLAGS DCE)"| LIFTED["libdw8_lifted_arm64.a"]
        DLC_SRC["RES / RES_EMP (12,137 个散装 DLC 文件)"] -->|"tools/pack_dlc.py"| DPK["DW8_DLC_00..03.dpk (< 3.8 GiB 分片)"]
    end

    subgraph Runtime["libdw8recomp.so 原生运行时"]
        MEM["4 GiB 扁平客户机内存 & O(1) 双向合并堆"]
        VFS["Win32 / KERNEL32 / .dpk 二分查找虚拟文件系统"]
        OMP["VCOMP100 OpenMP 线程池"]
        D3D["D3D9 32<->64 COM 桥 + DirectXMath + Pack-7 掌机图标替换"]
        AUD["XAudio2 / DirectShow 垫片"]
        INP["DirectInput 8 手柄桥接"]
    end

    LIFTED --> MEM
    DPK --> VFS
    D3D -->|"dxvk-native 3.2.0 (GPL Off, Scene Mutex)"| TURNIP["libadrenotools + Mesa Turnip v25.3.0-R11 (Adreno 740)"]
    AUD --> FAUDIO["FAudio -> Android AAudio (48 kHz)"]
    AUD --> FFMPEG["FFmpeg 标清 M*.bin 过场解码"]
    INP --> PAD["RP6 霍尔摇杆 (死区+圆转方) & Retro/Xbox 键位映射"]

    subgraph Affinity["骁龙 8 Gen 2 三丛集调度 & ADPF"]
        PRIME["Cortex-X3 CPU 7 (3.19 GHz) <- DW8_Main + 12ms ADPF"]
        GOLD["Gold 核 (CPU 3-6) <- DXVK 编译/提交 & DW8_Win32_*"]
        SILVER["Silver 核 (CPU 0-2) <- DW8_Rumble 异步震动 & LogPipe"]
    end

    MEM -.-> PRIME
    INP -.-> SILVER
```

---

## 六大核心工程改造与难点突破

1. **x86-32 全量静态重编译（[tools/lift/dw8_lift.py](tools/lift/dw8_lift.py)）**
   - 完整提升 `Launch.exe` **25,901** 个唯一 `.text` 函数（`201/201` 导入符号全解析，`0 RECOMP_TODO`），无需任何运行时 JIT。
   - **GVA 常量折叠** + **128-bit `XMM` -> ARM64 NEON 向量化** + 两遍跨函数 **EFLAGS 死标志位消除**（裁剪约 `50.1%` 冗余标志计算），并对游戏内 `LZ77/RLE` 解压专用的前向重叠 `REP MOVS` 保留语义级快路径。

2. **Adreno 740 / Turnip Vulkan 渲染与「战前黑网格」根治（[runtime/d3d9_bridge/](runtime/d3d9_bridge/) & [android/app/src/main/cpp/jni_bridge.cpp](android/app/src/main/cpp/jni_bridge.cpp)）**
   - 集成 `dxvk-native 3.2.0` 与微软官方 `DirectXMath`（ARM64 NEON 加速 `d3dx9_43`），支持 CTAB 常量表批量转置与 UMA 显存预算限制（`dxvk.maxMemoryBudget=3072`, `d3d9.maxAvailableMemory=2048`）。
   - **彻底解决战前地图播报（`B00418.bin`）黑色 `4×4` 网格抖动**：实机二分定位确认 **Mesa Turnip v25.3.0-R11** 上默认开启的 `VK_EXT_graphics_pipeline_library`（GPL）会在后台编译下一关约 187 个 VS + 227 个 PS 着色器时丢失离屏场景像素块；通过设置 `dxvk.enableGraphicsPipelineLibrary = False`、保留 3 线程全管线并发编译、以 `std::recursive_timed_mutex` 替换 `D3D9VkInteropDevice::LockDevice()` 竞态、并在 `tools/android/apply_dxvk_android_patch.py`（历史 RP6 补丁，Y700 原生后端已移除）增加 Android KGSL Write-Combined 内存保护，实机连拍扫描黑网格块降至 **`0`**。

3. **骁龙 8 Gen 2 超大核 `CPU 7` 稳态锁定与 ADPF 调度（[runtime/vcomp/vcomp_shim.c](runtime/vcomp/vcomp_shim.c) & [jni_bridge.cpp](android/app/src/main/cpp/jni_bridge.cpp)）**
   - 定位并修复攻击震动触发时 `AndroidRumbleCallback` 在主线程同步调用 ART `AttachCurrentThread`/`DetachCurrentThread`，导致 ART 将主线程重命名为 `Thread-XXXX` 并重置 CPU 亲和掩码脱离 `CPU 7` 的隐蔽问题：将震动逻辑卸载至独立小核线程 **`DW8_Rumble`**（单次附着 ART）。
   - 结合 **10 帧级（约 `167 ms`）Prime 亲和校验回迁**、`12.00 ms` ADPF `PerformanceHintSession`、`Auto` 模式下同步激活 KGSL GPU Boost 以及 Win32 工作线程 `0-6` 核隔离，确保 `DW8_Main` 在整场战斗中稳定驻留 `CPU 7`（`3187 MHz`）。

4. **RP6 原生手感、固件自识别与 1:1 Retro 按键图标（[y700_glyphs.c](runtime/d3d9_bridge/y700_glyphs.c) & [sdl_input_backend.c](runtime/input/sdl_input_backend.c)）**
   - 自动读取 `persist.sys.gamepad.type` 区分设备 `[FW: Retro]` / `[FW: Xbox]`，结合 `userSwap xor hwRetroSwap` 避免底层与上层双重反转；在 Pack-7 纹理更新阶段基于 `FNV-1a` 哈希实时替换为高清 RGBA8888 掌机图标（含战前播报 `SEL 暂停` / `START 跳过` 与主菜单 `Ⓐ 决定` / `Ⓑ 返回`）。
   - 内置霍尔摇杆径向死区 + 圆转方满速映射、2P 蓝牙手柄热插拔、边缘防误触排除区以及 `onPause`/`surfaceDestroyed` 安全重建 Swapchain（约 `14 ms` 热恢复）。

5. **小于 `4 GiB` 分片 `.dpk` 虚拟 DLC 与标清过场回退（[tools/pack_dlc.py](tools/pack_dlc.py) & [runtime/win32/kernel32_shim.c](runtime/win32/kernel32_shim.c)）**
   - 将原版 **12,137 个散装 DLC 文件** 打包为 4 个严格小于 `3.8 GiB` 的 `DW8_DLC_00..03.dpk` 分片（兼容 FAT32/exFAT 与手机 MTP 秒传），运行时通过 `O(log N)` 二分查找直接流式读取，解锁全部 **21 组 DLC**。
   - 打通 `RES/H*.bin -> RES/M*.bin` 标清过场无损回退，在保留全部 47 段剧情过场动画与 `J*.bin` 双源语音的同时节省 **5.20 GiB** 掌机存储空间。

6. **画质注册表反向极性纠偏、甜点画质调优与 PC 存档互通（[MainActivity.kt](android/app/src/main/java/com/dw8recomp/MainActivity.kt) & [config_registry_spec.md](docs/config_registry_spec.md)）**
   - 反编译审计 `Launch.exe`（`0x009BD860` / `0x005CAFB1` / `0x0088972F` / `0x009BEB7D`）证实原版引擎遵循 **`0 = 最高画质 / 16x 各向异性 / 动态阴影开`、`2 = 最低画质 / 关`** 反向极性。完成全量注册表极性与 `dw8_reg_reload_config_ini()` 重载修复，将 `LOD=0`（真高精建模）、`Texture=0`（零跳级全高清贴图）、`Filter=0`（16x 各向异性）、`Shadow=0`（动态阴影）、`Shader=0`（高阶光照）与 `PostEffect=2`（剔除重负载主机端景深模糊与 RT Resolve 开销）组合为默认 **`0: RP6 甜点高画质`**，第 4 节保留极简单行切换与展开高级自定义。
   - 存档写入采用 `.tmp -> fsync -> .bak -> rename` 原子写盘，并在启动器内置「Import PC Save / Export Save」实现 PC 与 RP6 `save.dat` 双向互通。

---

## Retroid Pocket 6 实机性能基准

测试环境：Retroid Pocket 6（`QCS8550 / Adreno 740`，Android SDK 33，`1920×1080@60Hz`），驱动为包内默认 **Mesa Turnip `v25.3.0-R11`**，功耗策略 `0: Auto (ADPF Dynamic)`。

| 画面档位 | 分辨率与底层注册表参数 | 故事模式《十常侍之乱》30 敌兵近战 (`fdraws=2462..2899`) | 自由模式 `.dpk` DLC《博望坡之战·曹操军》(`fdraws=1916..2042`) | 进程与渲染状态 |
| :--- | :--- | :--- | :--- | :--- |
| **`0: RP6 甜点高画质` (默认推荐)** | **`1600×900`** · `LOD=0` / `Texture=0` / `Shadow=0` / `Shader=0` / `Filter=0(16x)` / `Char=1(100人)` / `Fog=1` / `PostEffect=2(无景深模糊)` | **`44.84 – 56.71 FPS`（均值 `53.36 FPS`）**，推进/过廊 **`59.76 – 60.18 FPS`** | **`46.77 – 61.54 FPS`（均值 `57.06 FPS`）** | 高精人脸甲胄 + 物理阴影 |
| **1080p 流畅高模对照 (`Shader=1`)** | **`1920×1080`** · `LOD=0` / `Texture=0` / `Shadow=0` / `Shader=1` / `Filter=0(16x)` / `Char=1` / `Fog=1` / `PostEffect=2` | — | **`44.58 – 58.25 FPS`（均值 `54.26 FPS`）** | 原生 1080p 高精建模 |
| **`2: 原生 1080p 极致画质`** | **`1920×1080`** · `Char=0(150人)` / `Fog=0(最远)` / `LOD=0` / `Texture=0` / `Shadow=0` / `Shader=0` / `Filter=0(16x)` / `PostEffect=2` | `30.09 – 30.23 FPS` | `28.75 – 35.23 FPS`（`fdraws=2202..2632`） | 截图/赏析全开极限 |
| **过场 / 菜单 / 战前播报** | 全分辨率 UI + 标清 `M*.bin` FFmpeg 解码 | **`59.7 – 60.0 FPS`** | **`59.7 – 60.0 FPS`** | 战前地图播报黑网格块 `4x4_all = 0` |

> [!TIP]
> 实机隔离对比显示，DW8 原版的 `PostEffect=0/1` 在移动端 Tile-Based GPU 上每帧额外触发多遍全屏 RenderTarget 景深解析，会造成约 **16–18 FPS** 的填充损耗且让中远景士兵发糊。默认 **`0: RP6 甜点高画质`** 通过 **`1600×900` + 全高 `LOD/贴图/动态阴影/着色器/16x过滤` + `PostEffect=2`**，在保持发丝级甲胄与人脸细节的同时达成 **均值 `57.06 FPS`（室外 DLC） / `53.36 FPS`（30 兵室内重混战）** 流畅稳态。

---

## 目录结构

```text
dw8-recomp/
├── analysis/               # Launch.exe 基线元数据、导出符号与 RTTI/跳转表清单
├── android/                # Retroid Pocket 6 Android 工程（Kotlin 启动器 + NDK CMake + Release 打包）
├── docs/                   # 逆向文档、RP6 硬件画像、配置注册表契约与实机验收截图（docs/images/）
├── host_pc/                # Linux/WSL2 桌面宿主入口、63 项单元冒烟测试 (smoke_test) 与无头基准套件
├── runtime/
│   ├── core/               # 4 GiB 32 位客户机地址空间、双向合并堆、指令分发器、PE 加载器
│   ├── win32/              # KERNEL32 (.dpk VFS) / USER32 / GDI32 / ADVAPI32 / steam_api 垫片
│   ├── vcomp/              # VCOMP100.DLL OpenMP 并行工作池与 Prime/Gold/Silver 拓扑亲和调度
│   ├── d3d9_bridge/        # D3D9 32↔64 COM 桥、CTAB、DirectXMath、dxvk-native 后端、RP6 Pack-7 图标替换
│   ├── audio/              # XAudio2 2.7 / XAPO -> FAudio 后端
│   ├── video/              # DirectShow / WMAsfReader -> FFmpeg 标清动画后端
│   └── input/              # DirectInput 8 -> SDL2 / RP6 原生手柄与异步震动通道
└── tools/
    ├── lift/               # x86-32 -> C 静态重编译器 (dw8_lift.py) 与并行编译脚本
    ├── pack_dlc.py         # < 4 GiB 分片虚拟 DLC 打包工具 (DW8_DLC_00..03.dpk)
    ├── asset_check/        # 游戏资产完整性体检脚本 (verify_dw8_assets.py)
    └── android/            # Android ARM64 第三方库交叉编译、QEMU 验证、APK 打包与 RP6 ADB 部署脚本
```

---

## 快速构建与掌机部署指南（WSL2 Ubuntu 24.04 / Linux）

### 1. 静态提升 `Launch.exe` 并构建桌面端 / 单元测试
```bash
# 自检静态重编译器并提升 Launch.exe 全部函数
./tools/lift/dw8_lift.py --selftest
./tools/lift/build_lifted.sh /path/to/DW8/Launch.exe

# 构建桌面宿主与单元测试，验证 201/201 导入解析与核心垫片
./host_pc/build_host.sh
./build/host_pc/smoke_test /path/to/DW8/Launch.exe
```

### 2. 交叉编译 Android `arm64-v8a`（Cortex-X3 优化）与签名 APK
```bash
# 仅首次需要：交叉编译 SDL2、FAudio、dxvk-native、FFmpeg 并拉取 Turnip 驱动包
./tools/android/build_sdl2_arm64.sh
./tools/android/build_faudio_arm64.sh
./tools/android/build_dxvk_arm64.sh
./tools/android/build_ffmpeg_arm64.sh
./tools/android/fetch_turnip_drivers.sh

# 编译提升库与原生共享库，运行 QEMU AArch64 冒烟测试并打包签名 APK
./tools/android/build_android_arm64.sh
./tools/android/run_arm64_qemu_test.sh /path/to/DW8
./tools/android/build_apk.sh
```
构建完成后，正式签名包输出在 `build/android_arm64/dw8-recomp-rp6.apk`（`Release` 模式下若 `android/keystore/dw8_rp6_release.jks` 不存在，脚本将自动生成本地测试签名密钥）。

### 3. 打包 `< 4 GiB` `.dpk` DLC 并部署到 Retroid Pocket 6
```bash
# 将 12,137 个 DLC 文件打包为 < 3.8 GiB 的 4 个 .dpk 分片并校验完整性
python3 ./tools/pack_dlc.py --src /path/to/DW8 --out /path/to/DW8_RP6_Deploy/DW8 --verify
python3 ./tools/asset_check/verify_dw8_assets.py --game-dir /path/to/DW8_RP6_Deploy/DW8 --strict
```
随后在 Windows 上通过 USB ADB 一键安装 APK 并推送游戏数据到掌机 `/storage/emulated/0/DW8`：
```powershell
.\tools\android\deploy_rp6.ps1 -GameDataDir "D:\path\to\DW8_RP6_Deploy\DW8"
```

---

## 相关工程文档

- [PE 逆向基线与导出表清单](docs/pe_inventory.md)
- [Retroid Pocket 6 目标硬件画像与调优契约](docs/archive/legacy_rp6/target_profile_rp6.md)
- [17 项画质与音频注册表 Schema 规范](docs/config_registry_spec.md)
- [Android ARM64 NDK 构建与免 Root Turnip 指南（RP6 历史归档）](docs/archive/legacy_rp6/android_build_guide.md)
- [Phase 1 ~ Phase 5 里程碑技术报告](docs/archive/legacy_rp6/phase5_milestone_report.md)
- [已标定 WSL2 Y700 Gen 5 仿真环境工作流（固定入口）](docs/y700_wsl2_calibrated_sim_workflow.md) · [AGENTS.md](AGENTS.md)

## Y700 Gen 5 已标定 WSL2 仿真环境（后续移植固定入口）

```bash
bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --sync-from-win --mode full --workers 6 --sync-to-win
```
详见 [AGENTS.md](AGENTS.md) 与 [docs/y700_wsl2_calibrated_sim_workflow.md](docs/y700_wsl2_calibrated_sim_workflow.md)。
