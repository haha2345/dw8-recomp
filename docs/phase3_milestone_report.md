# Phase 3 里程碑报告：标题画面主循环跑通 & Android ARM64 `libdw8recomp.so` 交叉编译闭环

## 1. 核心里程碑达成

### A. `host_pc` 实机推进至标题画面渲染主循环（零模拟器 / 零 Wine）
`./build/host_pc/dw8_host --max-frames 300 /mnt/d/BaiduNetdiskDownload/wushuang7/DW8` 已完整走通以下全链路并正常退出（exit code `0`）：
- **资源流式加载**：修复 `OVERLAPPED` 64 位偏移 `pread`/`pwrite` 文件 I/O 后，主线程与 14 个工作线程完整打开并读取全部 5 个核心归档（`LINKDATA.IDX` + `LINKDATA0..3.BIN`）；
- **真实 DX9 `CTAB` 着色器常量表解析**：新增 [d3d9_ctab.c](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/d3d9_bridge/d3d9_ctab.c)（完整 27 槽 `ID3DXConstantTable` + SM 3.0 VS/PS 常量寄存器文件），成功解析原版 `vs_3_0` / `ps_3_0` 字节码的 7 张常量表（`VS=1, PS=6`）；
- **音频 XAPO 与 Steamworks 回调打通**：补齐 `CLSID_AudioVolumeMeter` / `CLSID_AudioReverb` XAPO 与 `UserStatsReceived_t` 回调分发，消除 60 秒启动等待；
- **片头 WMV 动画无缝跳过**：DirectShow 状态机平滑跳过 `./RES/H00000.bin`、`H00001.bin`、`H00036.bin` 三段开场动画；
- **标题画面稳定渲染**：`--max-frames 300` 跑出 **300 帧、8,146 次 Draw Call（标题画面稳定 34 Draw/帧）、426 张纹理、3 VB、6 IB、3 RT、1 VS、6 PS、6 VertexDecl**，`smoke_test` 27/27 项全部通过。

### B. Retroid Pocket 6（骁龙 8 Gen 2 / Adreno 740）Android `arm64-v8a` 工具链与原生库闭环
- **Android NDK r27c**（Clang 18.0.3, `aarch64-linux-android29`）部署至 `/opt/android-ndk/current`；
- **`bylaws/libadrenotools`** 与两版 **Adreno 740 Mesa Turnip 驱动**已下载并完成 SHA-256 校验（见 [fetch_turnip_drivers.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/fetch_turnip_drivers.sh)）：
  - 稳定基线：`Turnip_v25.3.0_R11.zip`（Vulkan 1.4.328，`vulkan.ad07xx.so`）
  - 最新版：`Turnip_v26.0.0_R8.zip`（Vulkan 1.4.335，`vulkan.ad07xx.so`）
- **全部 31,709 个重编译函数原生交叉编译为 `AArch64`**：`build/android_arm64/libdw8_lifted_arm64.a`（75/75 `ELF64 AArch64` 目标文件，58.43 MiB，**0 错误 0 警告**）；
- **完整 Android JNI 共享库链接通过**：`build/android_arm64/cmake_arm64/libdw8recomp.so`（53 MiB `ELF64 DYN AArch64`，含全部 31,709 函数 + Phase 3 全量运行时含 `d3d9_ctab.c` + `libadrenotools` + `adreno_driver.cpp` + `jni_bridge.cpp`，**0 错误 0 警告**）；
- **Android Studio / Gradle / Kotlin 工程就绪**：见 [android/](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android) 与 [android_build_guide.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/android_build_guide.md)。

## 2. 下一阶段（Phase 4：接入真实图形、音频与手柄后端）

1. **接入 `dxvk-native`（D3D9 → Vulkan）**：把 `runtime/d3d9_bridge/d3d9_shim.c` 的 COM 32↔64 桥从当前统计/离屏 Stub 接到真实 `dxvk-native`，在桌面端（Linux Vulkan / WSLg）与 Android ARM64 上看到真实标题画面与 3D 场景渲染；
2. **接入 `FAudio`（XAudio2 2.7 → SDL2 / AAudio）**：让 `KOVS` BGM 与 `ATSL` 语音/战斗音效真实发声；
3. **接入 `SDL2` 窗口与手柄输入**：把 `DirectInput8` 垫片接到真实键盘/手柄，能在桌面端直接按键进主菜单、选武将进入真实战斗关卡并测试 OpenMP (`VCOMP100`) 3 处碰撞并行微任务！
