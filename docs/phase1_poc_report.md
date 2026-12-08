# Phase 1 PoC 验证报告（环境、Ghidra/`rea` 测绘与 `pcrecomp` 全量静态提升）

## 1. 工具链验收结果（WSL2 Ubuntu 24.04）

| 组件 | 版本 / 状态 | 说明 |
| :--- | :--- | :--- |
| **WSL2 环境** | Ubuntu 24.04 (Linux 6.18) | OpenJDK 25.0.5.1, Node.js 22.23.5, Clang, CMake, Ninja, Python venv (`capstone 5.0.7`, `pefile 2024.8.26`) |
| **`morluto/rea`** | **`rea-agents 7.0.0`** | `rea doctor` 针对 Ghidra 12.2 后端 **8/8 项检查全部 `healthy`**（`configured: true`, `available: true`） |
| **Ghidra** | **12.2 PUBLIC** (`/opt/ghidra/current`) | Headless 全量分析 + `GhidraExportDW8.java` 自动导出跑通 |
| **`pcrecomp`** | `sp00nznet/pcrecomp` (`lift32_cpu.py`) | 采用可重入 `CPU *c` + `.reloc` 驱动 `GVA()` + `fs:` SEH 模拟 |

## 2. `Launch.exe` 深度静态分析实测结论

1. **`.bind` 段确认完全失活（0 处代码引用）**：
   - Ghidra 全图交叉引用核查显示，外部对 `.bind` 段仅有 1 处 PE 节表头自身引用，**代码段零调用**。确认当前目标基线 `Launch.exe` 完全未加密、无自修改壳代码。
2. **完整 MSVC RTTI 资产大发现**：
   - `pcrecomp/tools/cpp/rtti.py` 自动恢复出 **1,261 个 C++ 类、1,413 张虚表、6,596 个确凿虚函数入口**（引擎命名空间为光荣自研 `ktgl::*`）。
3. **全图函数与跳转表规模**：
   - Ghidra 12.2 识别 **18,437 个内部函数**，自动解析 **913 张跳转表（Switch Tables）**。
4. **零隐藏动态 DLL 依赖**：
   - `LoadLibraryA` 全程序仅 1 处调用（`0x005abb80`），`LoadLibraryW` 仅 MSVC CRT 的 `___crtMessageBoxW`，`GetProcAddress` 仅 CRT 与 2 个极小辅助函数（`0x5ae710` / `0x5ae7f0`）。
5. **关键子系统高度收敛（极利于垫片化）**：
   - **D3D9 图形**：`Direct3DCreate9(0x20)` 仅 2 处调用（`0x004d8340`, `0x009bd310`）；`D3DXGetShaderConstantTable` 仅 2 处调用（`0x004da260` 顶点着色器 / `0x004da3a0` 像素着色器）。
   - **XAudio2 2.7 音频**：`0x00576660` 封装标准 `XAudio2Create` + `Initialize`；`0x005795d0` 创建 48 kHz Mastering/Submix 声道及可选 XAPO；`0x00589410` 创建 1–8 声道 SourceVoice。与开源 **FAudio** 100% 契合。
   - **DirectShow 过场动画**：`0x009c4130` 单一函数完成建图（`IGraphBuilder` + 游戏自定义滤镜 `VideoTextureRenderer` (`0x009bea20`) + `WMAsfReader` `SOURCE`，默认 1280×720），`0x009bcae0` 负责 `AUDIOSOURCE`。前期极易 Stub 跳过，后期可直接将 FFmpeg 解码帧送入 `VideoTextureRenderer` 纹理。
   - **DirectInput 8 输入**：仅 1 处入口（`0x009bee20`）。
   - **注册表配置**：读取仅 1 处（`0x009c3df0`，从 `HKCU` 读 4 字节 `DWORD`），写入仅 1 处（`0x009c3e90`）。
   - **OpenMP (`VCOMP100.DLL`)**：`omp_set_num_threads` 在 `0x004a0780`，`omp_get_num_procs` 在 `0x0049b130` / `0x0049d700`（下一步用 `rea` 定位全部 `_vcomp_fork` 间接调用点与微任务原型）。

## 3. `pcrecomp` 全量静态提升 PoC 结果（核心里程碑达成）

使用 `pcrecomp/tools/lift/lift32_cpu.py` 对 Ghidra 导出的 **全部 18,437 个函数**执行首轮机械静态提升：
- **成功提升函数**：**18,437 / 18,437（100%）**
- **生成 C 代码规模**：**1,812,282 行**（`generated/dw8_lifted_poc.c`，已 gitignore）
- **未支持指令（`RECOMP_TODO`）统计**：全程序仅 **90 处**，覆盖率 **99.995%**，且仅涉及 **8 种极简指令**：

| 缺失指令 | 出现次数 | 补齐难度与实现方案 |
| :--- | :---: | :--- |
| `pause` | 50 | 极简（自旋等待提示，ARM64 映射为 `__asm__("yield")` 或空操作） |
| `haddps` | 17 | 极简（SSE3 浮点水平加，4 行标量 C） |
| `movlhps` | 13 | 极简（1 行：`dst.u64[1] = src.u64[0]`） |
| `fpu` (边缘形式) | 3 | 极简（逐条补齐 x87 指令） |
| `xlatb` | 3 | 极简（1 行：`al = MEM8(ebx + al)`） |
| `cpuid` | 1 | 极简（MSVC CRT 特性探测，返回固定 SSE2/SSE3 标志） |
| `pmaxsw` | 1 | 极简（SSE2 8×int16 取最大值，4 行 C） |
| `std` (DF=1) | 1 | 极简（CRT 反向拷贝，或直接映射为原生 `memmove`） |
| `aaa` | 1 | 核查是否属于数据误识别/死代码 |

## 4. 下一步建议（Phase 2 启动）

1. **补齐上述 8 条指令并验证 Clang 编译通过**：给 `lift32_cpu.py` 加上这 ~30 行指令支持 + 按模块切分 `.c` 文件（避免单个 180 万行文件吃爆编译内存），实测在 WSL2 用 `clang`（以及 Android NDK ARM64）零错误编译为静态库。
2. **用 `rea` 深入补完 2 份关键契约文档**：
   - `VCOMP100.DLL` 全部 `_vcomp_fork` 调用点与微任务签名；
   - `0x009c3df0` / `0x009c3e90` 全部注册表配置键名与默认值（用于彻底替代 `Config.exe`）。
3. **搭建 PC 桌面调试宿主（`host_pc/`）**：复用 `pcrecomp/runtime/recomp32_cpu` + `win32hle` 骨架，优先在桌面端把 `Launch.exe` 跑进 CRT → `WinMain` → `Direct3DCreate9` 初始化！
