# Phase 2 里程碑报告：全量静态重编译、深度逆向与 `host_pc` 原生首启跑通

## 1. 里程碑结论

**已成功在 64 位 Linux（WSL2 Ubuntu 24.04）上，在零模拟器、零 Wine 的条件下，将静态重编译后的《真·三国无双 7》主程序 `Launch.exe` 原生启动并推进至图形引擎与音频引擎初始化完成！**

实测启动日志完整走通链路：
1. PE32 加载器映射 `Launch.exe` 至 4 GiB 扁平访客地址窗口（`0x00400000`），跳过死段 `.bind`，**12 个 DLL / 201 个导入函数 100% 解析（0 未解析）**；
2. 完整执行 MSVC 2010 CRT 初始化（`HeapCreate` → `TlsAlloc`/`FlsAlloc` → `MultiByteToWideChar`/`LCMapStringW` → `Interlocked*`/`CriticalSection`）与全局 C++ 静态构造函数表（`_initterm`）；
3. 进入游戏 `WinMain`：
   - `SteamAPI_Init()` → 成功
   - `RegisterClassExW(wndproc=0x009C8B40)` → `CreateWindowExW` → 成功创建主窗口
   - `Direct3DCreate9(0x20)` → `IDirect3D9::CreateDevice(1280x720)`（硬件探测）→ 成功
   - 完整读写 `HKCU\Software\TecmoKoei\Shin Sangokumusou 7 TC\Graphic Setting` 与 `Sound Setting` 全部配置项
   - `DirectInput8Create()` → 成功创建输入引擎
   - `ktgl` 渲染引擎正式执行 `Direct3DCreate9(0x20)` → `IDirect3D9::CreateDevice(1280x720)` → 成功
   - `CoCreateInstance(CLSID_XAudio2 2.7)` → 成功创建 XAudio2 音频引擎
   - 随后请求 `CLSID_AudioVolumeMeter` (`6a93130e-1d53-41d1-a9cf-e758800bb179`, XAudio2 音量计 XAPO)

## 2. 三路并行工程交付清单

### A. 静态重编译与闭环编译（`tools/lift/`）
- [cpu.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/core/cpu.h) 与 [cpu_fpu_ext.h](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/runtime/core/cpu_fpu_ext.h)：64 位可移植（Linux x86_64 + 未来 Retroid Pocket 6 Android ARM64）CPU 状态与 4 GiB 扁平内存窗口头文件，补齐 `pause`、`haddps`、`movlhps`、`pmaxsw`、`xlatb`、`cpuid`、`fxam`、`aaa`、`std`/`cld` 及 DF 感知字符串指令。
- [dw8_lift.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/lift/dw8_lift.py) 与 [build_lifted.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/lift/build_lifted.sh)：
  - 结合 Ghidra 函数表 + MSVC RTTI 虚函数种子 + `.rdata`/`.data` 重定位表 + `.text` `GVA()` 立即数回调扫描，经 12 轮不动点闭环共静态提升 **31,709 个函数**（74 个分片 C 文件，253 万行 C 代码）；
  - 全部 75 个目标文件由 Clang 18.1.3 `-O1` **零错误编译**并打包为 `build/lifted/libdw8_lifted.a`（65.5 MB）。

### B. 深度逆向契约文档（`docs/`）
- [vcomp_openmp_spec.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/vcomp_openmp_spec.md)：查明全程序仅 **3 处 `_vcomp_fork` 调用点**（全在 `ktgl` 碰撞广相/窄相分发器内，调用 `0x009ccff0`、`0x009cd310`、`0x009ccf80` 三个 `__cdecl` 微任务），并给出单线程与多线程线程池垫片必须遵守的 2 个关键内存不变量。
- [config_registry_spec.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/config_registry_spec.md)：完整还原 `Graphic Setting`（14 项 `REG_DWORD`）、`Sound Setting`（3 项 `REG_DWORD`）、11 档分辨率表、`save.dat` 与 `inputmap*.dat` 存档/键位文件路径，并确认 `LoadLibraryA` 零隐藏插件/DRM。

### C. 桌面宿主与全量运行时垫片（`runtime/` + `host_pc/`）
- 核心引擎：`runtime/core/`（`mem.c`、`pe_loader.c`、`dispatch.c`）
- 12 个 DLL / 201 个导入垫片全覆盖：`runtime/win32/`（`kernel32_shim.c` + `Fls*`、`user32_gdi32_shim.c`、`misc_win32_shim.c`、`steam_api_shim.c`）、`runtime/vcomp/vcomp_shim.c`、`runtime/d3d9_bridge/`、`runtime/audio/xaudio2_shim.c`、`runtime/video/dshow_shim.c`、`runtime/input/dinput8_shim.c`
- 构建与验证：`host_pc/main.c`、`host_pc/smoke_test.c`、`host_pc/build_host.sh`

## 3. 下一阶段（Phase 3：跑出首帧画面 & 交叉编译 Retroid Pocket 6 ARM64）

1. **推进 `host_pc` 至主循环与首帧 `Present()`**：
   - 补上 `CLSID_AudioVolumeMeter` / `CLSID_AudioReverb` XAPO Stub，修正 `MultiByteToWideChar` 窗口类名/标题编码；
   - 让 `Launch.exe` 在桌面端穿过音频与 `LINKDATA.IDX` 加载，进入 `IDirect3DDevice9::Present()` 渲染主循环。
2. **接入真实图形与音频后端（桌面 + Android ARM64 共用）**：
   - 将 `runtime/d3d9_bridge/d3d9_shim.c` 的 COM 垫片接到 **`dxvk-native` (D3D9 → Vulkan)**，补齐 `D3DXGetShaderConstantTable` 解析 `CTAB`；
   - 将 `runtime/audio/xaudio2_shim.c` 接到 **FAudio**，将 `runtime/input/dinput8_shim.c` 接到 **SDL2 GameController**。
3. **Retroid Pocket 6（骁龙 8 Gen 2 / Adreno 740）Android ARM64 APK 封装**：
   - 使用 Android NDK 交叉编译 `libdw8_lifted.a` + `libdw8_runtime.a` + `dxvk-native` + `FAudio` + **`libadrenotools`（注入 Turnip `v25.3.0` / `v26.0.0-R6+`）**；
   - 设备到货后直接 `adb install` 真机首帧联调。
