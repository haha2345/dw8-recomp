# Phase 5 里程碑报告：3D 实战可玩（《十常侍之乱》）与 Retroid Pocket 6 全栈 `arm64-v8a` APK 产出

## 1. 桌面端 3D 实战通关验证（`host_pc/run_menu_battle_test.sh`）

- **1280×720 默认宽屏 & 输入/同步核心修复**：
  - `misc_win32_shim.c` + `dxvk_backend.cpp`：默认 16:9 `1280×720` 配置与完整 11 档标准分辨率列表；
  - `user32_gdi32_shim.c` + `dinput8_shim.c`：`WM_ACTIVATE` 焦点派发、`IDirectInputDevice8A::GetDeviceData` 缓冲事件队列与 `EnumObjects` 轴范围 `[-255, +255]`；
  - `kernel32_shim.c` + `mem.c` + `d3d9_ctab.c`：`PulseEvent` 与 `ExitThread` 同步广播、自动创建存档父目录、扩大栈池至 24 MiB / COM 区至 6.5 MiB / 句柄与 CTAB 表上限至 8,192；
  - `vcomp_shim.c`：修正 `_vcomp_for_static_init` MSVC 2010 ABI 并实测验证原版 `Launch.exe` 在 `0x00499E93` 显式采用内置单线程碰撞路径。
- **2,450 帧端到端实机验证通过**（主菜单 → 故事模式《十常侍之乱》整备 → 实时引擎 3D 过场 → 吕布 3D 战场冲锋与 Boss 曹节白刃战）：
  - D3D9/Vulkan：`1,031,727` 次 Draw Call（峰值 `2,342` Draw/帧）、`4,484` 纹理、`310` VS 3.0、`477` PS 3.0；
  - CTAB：`787` 张表、`6,285` 常量、`1,279,667` 次绑定；
  - FAudio：`2,395` 源声道、`3,612` 缓冲、`83.0 MB` 实时音频流、`10,210` 回调；
  - `smoke_test` 100% 通过，编译 0 警告。

## 2. Retroid Pocket 6（骁龙 8 Gen 2 / Adreno 740）全栈 `arm64-v8a` APK

- **三大真后端全部交叉编译为 Android `arm64-v8a` (API 29)**：
  - `libSDL2.so` (`2.30.11`, 5.60 MiB, `AAudio` + `OpenSLES` + `Vulkan` + `GameController`)
  - `libFAudio.a` (1.36 MiB, `HAVE_NEON_INTRINSICS=1` AArch64 NEON SIMD)
  - `libdxvk_d3d9.so` (6.25 MiB, 通过 [apply_dxvk_android_patch.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/apply_dxvk_android_patch.py) 直连 `libadrenotools` Turnip `vkGetInstanceProcAddr` 与 `ANativeWindow`)
- **全真后端 `libdw8recomp.so`（54.03 MiB `AArch64`）与签名 APK**：
  - 通过 [build_apk.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/build_apk.sh) 一键打包出 `build/android_arm64/dw8-recomp-rp6-debug.apk`（23.48 MiB），含全部 8 个 `arm64-v8a` `.so`，`apksigner verify` v3 签名校验通过。
  - 详细部署与真机排障指南见 [android_build_guide.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/android_build_guide.md)。
