# `Launch.exe` 二进制与子系统基线清单

## 1. 目标二进制指纹

- **游戏**：《真·三国无双 7 with 猛将传》(Dynasty Warriors 8: Xtreme Legends Complete Edition, Steam AppID `278080`)
- **主程序**：`Launch.exe`
  - Size: `7,347,648` bytes (`7.01 MiB`)
  - SHA-256: `236FF7B708A6CAB55ABA4A3EC4617E44BBD8B85AF7C81F7215A5ACA3F56AA182`
  - Arch: **x86 32-bit (`IMAGE_FILE_MACHINE_I386`, PE32)**
  - Compiler/Linker: **MSVC 2010 (`Linker 10.0`)**, Timestamp `2019-02-27 10:09:26 UTC`
  - ImageBase: `0x00400000`
  - EntryPoint RVA: `0x001B257C` (`0x005B257C`, 标准 MSVC CRT 入口 `E8 .. E9 ..`)
  - Flags: `LargeAddressAware=False`, `RelocsStripped=False`, `ASLR=True`, `NX=True`
  - LoadConfig / SafeSEH: `SEHandlerTable=0x00A464C0`, `SEHandlerCount=128`
- **配置启动器（不移植，仅逆向配置格式）**：`Config.exe`
  - Size: `2,874,808` bytes
  - SHA-256: `A0372D7B464674B12AF41D0CB8ACF9576C8451DFF0062430DF466DE3B70C4C67`

## 2. 节区（Sections）

| 节区 | VA | VSize | RawOff | RawSize | 权限 | 熵值 | 备注 |
| :--- | :--- | :--- | :--- | :--- | :---: | :---: | :--- |
| `.text` | `0x00001000` | `0x005D2000` | `0x00000400` | `0x005D1400` | `XR-` | 6.64 | ~5.82 MB 未加密代码，约 7,177 标准栈帧函数 |
| `.rdata` | `0x005D3000` | `0x00077000` | `0x005D1800` | `0x00076C00` | `-R-` | 5.68 | 常量、虚表、IAT、COM GUID、LoadConfig |
| `.data` | `0x0064A000` | `0x002E3000` | `0x00648400` | `0x0003A200` | `-RW` | 6.01 | 全局静态区（含大量 `.bss` 零初始化区） |
| `.rsrc` | `0x0092D000` | `0x00006000` | `0x00682600` | `0x00005E00` | `-R-` | 5.10 | 图标/版本资源 |
| `.reloc` | `0x00933000` | `0x00055000` | `0x00688400` | `0x00054200` | `-R-` | 6.40 | 完整重定位表（辅助静态分析恢复函数指针/跳转表） |
| `.bind` | `0x00988000` | `0x00024000` | `0x006DC600` | `0x00024000` | `XR-` | 7.96 | SteamStub 残留段（需用 `rea`/Ghidra 最终确认无活跃调用） |

## 3. 静态导入表汇总（12 DLL / 201 函数）

| DLL | 函数数 | 关键函数 | Phase 1 逆向优先级 |
| :--- | :---: | :--- | :---: |
| `KERNEL32.dll` | 122 | 文件 I/O、堆、线程、同步、TLS、QPC、多字节转换 | 中（通用 Win32 Shim） |
| `USER32.dll` | 33 | 窗口创建、消息循环、光标、窗体属性 | 低 |
| `steam_api.dll` | 9 | `SteamAPI_Init/Shutdown/RunCallbacks`, `SteamApps/User/UserStats/Utils` | 低（全 Stub） |
| `VCOMP100.DLL` | 9 | `_vcomp_fork`, `_vcomp_barrier`, `_vcomp_for_static_*`, `_vcomp_for_dynamic_*`, `omp_*` | **极高（`rea` 首要目标）** |
| `d3dx9_43.dll` | 7 | 6 个矩阵/四元数/平面函数 + `D3DXGetShaderConstantTable` | **高** |
| `ole32.dll` | 7 | `CoInitialize/Ex`, `CoCreateInstance`, `CoTaskMemAlloc/Free` | **极高（XAudio2 + DirectShow 入口）** |
| `WINMM.dll` | 5 | `timeGetTime`, `timeBeginPeriod/EndPeriod`, `timeSetEvent/KillEvent` | 低 |
| `ADVAPI32.dll` | 4 | `RegOpenKeyExA`, `RegCreateKeyExA`, `RegQueryValueExA`, `RegSetValueExA` | **高（配置 Schema）** |
| `SHELL32.dll` | 2 | `SHGetSpecialFolderPathA`, `SHCreateDirectoryExA` | 低（存档目录） |
| `d3d9.dll` | 1 | `Direct3DCreate9` | **极高** |
| `DINPUT8.dll` | 1 | `DirectInput8Create` | **高** |
| `GDI32.dll` | 1 | `GetStockObject` | 极低 |

## 4. 已识别 COM GUID（`.rdata` 实测）

- **XAudio2 2.7**：
  - `CLSID_XAudio2`: `5a508685-a254-4fba-9b82-9a24b00306af`
  - `IID_IXAudio2`: `8bcf1f58-9fe7-4583-8ac6-e2adc465c8bb`
- **DirectShow / WMV 动画播放**：
  - `CLSID_FilterGraph`: `e436ebb3-524f-11ce-9f53-0020af0ba770`
  - `IID_IGraphBuilder`: `56a868a9-0ad4-11ce-b03a-0020af0ba770`
  - `IID_IMediaControl`: `56a868b1-0ad4-11ce-b03a-0020af0ba770`
  - `CLSID_WMAsfReader`: `187463a0-5bb7-11d3-acbe-0080c75e246e`
- **DirectInput 8**：
  - `IID_IDirectInput8A`: `bf798030-483a-4da2-aa99-5d64ed369700`

## 5. `rea` + Ghidra 首批逆向任务清单

- [ ] **T1**：确认 `.bind` 段无活跃引用，并导出完整函数表与跳转表清单。
- [ ] **T2**：追踪所有对 `_vcomp_fork` 的交叉引用，列出全部 OpenMP microtask 地址与参数个数。
- [ ] **T3**：追踪 `CLSID_FilterGraph` / `CLSID_WMAsfReader` 所在类，还原视频播放状态机与 D3D9 渲染回调（确认安全 Stub 点）。
- [ ] **T4**：追踪 `CLSID_XAudio2` 所在音频管理器，确认实际使用的 `IXAudio2` / `IXAudio2SourceVoice` 方法子集。
- [ ] **T5**：追踪 `ADVAPI32.dll` 注册表读写和 `LINKDATA.IDX` / `RES` 读取函数，文档化完整配置项与文件路径规则。
- [ ] **T6**：追踪 `Direct3DCreate9` 与 `D3DXGetShaderConstantTable`，梳理 D3D9 设备创建参数、渲染目标格式与着色器常量绑定方式。
