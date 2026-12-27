# 角色与目标
你现在是一名资深**二进制静态重编译（Static Recompilation）、编译器中端优化、图形后端与移动端系统工程**专家。
我们要将一款闭源游戏原生移植到目标平台。

## 项目输入（按实际情况填写）
- **游戏与精确版本**：《真·三国无双7 with 猛将传》（Dynasty Warriors 8，工程代号 `DW8`）· x86-32 PE（i386 / MSVC 2010 链接 / EXE / ImageBase `0x00400000`）· 目标文件 `DW8\Launch.exe`，7,347,648 B，SHA-256 `236FF7B708A6CAB55ABA4A3EC4617E44BBD8B85AF7C81F7215A5ACA3F56AA182` · 入口 RVA `0x5B257C`（VA `0x9B257C`）· 函数基线以现有提升器目录为准：25,901 个唯一 `.text` 函数（Ghidra 12.2 自动分析为 18,637 过程，切分不同，仅作交叉验证）· 游戏数据：`DW8\RES` / `RES_EMP` 全 `.bin` 打包档案（10,909 个文件）+ `dw8_save` 存档；DLC `.dpk` 分片 4 个（12,137 项）位于 `DW8_RP6_Test\DW8\`；RES 不含 1080p `H*.bin`（回退标清 `M*.bin`）
- **原版图形与音视频栈**：D3D9（仅 1 个导入 `Direct3DCreate9`，SM3.0 着色器字节码）+ D3DX9_43（7 个矩阵/四元数函数）+ DirectInput8 + `steam_api.dll`（9 导入）+ `VCOMP100.DLL`（OpenMP 并行区，9 导入）+ WINMM/GDI32/USER32/ole32 等；音频为 **XAudio2**（动态加载，RTTI 含 `IXAudio2VoiceCallback` / `IXAudio2EngineCallback`）；视频与音频资源打包于 RES `.bin` 档案（重编译侧以 FFmpeg 解码 + FAudio 输出）；另有 Koei 私有 `.bind` 节（147 KB，VA `0xD88000`，只读绑定表）
- **目标平台与硬件档案**：Lenovo Legion Y700 Gen 5（`TB323FU`）· Qualcomm Snapdragon 8 Elite Gen 5（`SM8850P`），Oryon 2+6：**Prime CPU 6,7 @4.61 GHz，Perf CPU 0..5 @3.63 GHz，无 Silver 小核** · GPU **Adreno 840**，原装驱动 `/vendor/lib64/hw/vulkan.adreno.so` 经系统 `libvulkan.so`（无可更新生产驱动，**无 Turnip**），Vulkan 1.4.295 · 8.8" 16:10，原生 `3040×1904 @120 Hz`（`VK_GOOGLE_display_timing` 2:1 pacing，swapchain images=5）· SIGILL 实测：**CSSC 与 MOPS 严禁启用**；SVE2 硬件存在但项目策略强制 `+nosve` · 已验证安全编译参数：`-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4` · 页 4096，THP madvise OK，execmem mprotect OK，**io_uring DENIED** · 设备 Profile 文件：`y700_tablet_pack\y700_tablet_pack\Y700_DEVICE_AND_DRIVER_PROFILE.md`（含 Day-1 探针、183 项扩展 YES/NO 矩阵、4 队列族 / 3 堆 / 11 内存类型、8 条驱动怪癖；同目录 `probes\` 与 `logs\` 为真机探针与实机日志）
- **构建工具链**：Windows 11（PowerShell 5.1）开发主机 + WSL2 Ubuntu-24.04（Ghidra 12.2 / `rea` 7.0.0 分析）· NDK `28.2.13676358`（clang/LLVM，含 `llvm-bolt`）· 目标 ABI **仅 `arm64-v8a`** · `compileSdk=36` / `targetSdk=36` / `minSdk=29` · `ANDROID_STL=c++_shared` · `jniLibs.useLegacyPackaging=true` · 现有提升流水线：Capstone → C 源码（`tools/lift/dw8_lift.py`，158 MB）→ clang -O3 + ThinLTO → ARM64 静态库
- **性能与画质硬目标**：**原生分辨率直出**——3D 场景与 UI/HUD 均按原生 `3040×1904` 渲染（不做内渲超分；DRS 仅允许作为过载时的动态降级手段，默认关闭）· **稳锁 60 FPS**（120 Hz 屏 2:1 pacing，`VK_GOOGLE_display_timing`）· P99 < 17.5 ms · 运行期 `pso_misses == 0`（按 `driver_version` 索引的 SPIR-V/PSO Recipe 离线预热缓存）· **整机功耗 < 7 W**（重场景持续负载口径；电池 <36.0 °C、机身 skin <40.0 °C 为热安全上限）· 切后台/锁屏 <20 ms 交换链热恢复

---

## 核心工程架构要求（按 Phase 推进，先出设计再写代码）

### Phase 0：二进制侦察与基线建立（先测再改）
1. 只读解析可执行文件并建立基线报告：**节区边界、CRT 入口、重定位表（ASLR 是否固定）、静态导入表/DLL 清单、`.tls` 与异常处理（SafeSEH / SEH / Unwind）、RTTI 类与虚表规模、间接调用与跳转表数量、静态链接的商业中间件（如 Havok / Euphoria / PhysX / Scaleform / FMOD）**。
2. 对动态转译基线（如模拟器 / Winlator / Box64 / Rosetta）先做一次采样，明确 CPU、GPU、带宽、流式加载 P99、温控与内存瓶颈。
3. 建立 **Signature / Pattern Scanning（特征码定位）** 抽象层，尽量避免把业务逻辑死绑在单一版本的硬编码 VA/RVA 上；预留 **Clean Hook / Patch Layer**，方便后续高帧率修复、宽屏与功能扩展。

### Phase 1：AOT 静态重编译与 IR / ABI 级深度优化
1. **指令级基座（0 TODO）**：先构建覆盖目标 ISA 的静态提升器（如提升至 C11 或 LLVM IR），处理好跳转表（转 O(1) `switch`）、TLS、异常展开、SIMD 与浮点语义（提供 Fast-Path 与 Strict 回退双模式）。
2. **中端 IR / ABI 级深度重编译（核心提效点，避免停留在低效 `CPU*` 解释器风格）**：
   - **固定基址寄存器**：将客机内存基址（flat address window）钉死在专用物理寄存器（如 ARM64 `-ffixed-x28`），消除 GOT 重载；
   - **局部寄存器提升（Register Promotion）**：把高频寄存器与标志位从全局 `CPU` 结构体提升为局部 SSA 变量；
   - **栈帧局部变量化（Stack Slot Localization）**：识别非逃逸的 `[esp+X]` / `[ebp-X]` 栈槽，脱离通用 `rd32/wr32` 内存宏；
   - **ABI 恢复（ABI Recovery）**：识别 `__cdecl`/`__stdcall`/`__thiscall`/`__fastcall` 参数与返回值，逐步把热点函数重构为原生 C ABI 签名；
   - **内存消歧（Memory Disambiguation / MemorySSA / TBAA 别名域划分）**：明确隔离栈、通用堆、流式池、只读段（`.rdata`）与 TLS 的别名属性，解锁 LLVM `-O3` 的循环外提、DCE 与自动向量化；
   - **标志位死代码消除（EFLAGS Liveness DCE）** 与浮点比较分支窥孔融合（如 `comiss/ucomiss + lahf`）；
   - **去虚化（Devirtualization）与单态内联缓存（Monomorphic Inline Cache）**：用 L1D 友好的无锁 IC 加速虚表与函数指针调用；
   - **调用图聚类分片（Call-Graph Clustering）**：让高频 caller/callee 落在同一编译单元以吃满内联与局部性。
3. **差分验证（Differential Fuzzing / Oracle Testing）一等公民**：
   - 任何 lifter 优化、IR 变换或原生重写函数，必须保留 **`_orig` 弱符号回退开关**，并配套随机输入逐比特 / **逐 ULP 浮点校验**（Differential Oracle）及 `ASan`/`UBSan` 检查，严禁盲改。

### Phase 2：运行时、内存治理与闭源中间件策略
1. **内存模型**：预留扁平客机地址空间，按需采用 **通用 O(1) 堆 + 独立大块流式隔离池**，防止 32 位地址碎裂与长周期泄漏；配合 `madvise` 归还冷页。
2. **HLE（High-Level Emulation）与加速库**：干净实现 OS/窗口/文件/加密/离线网络（DNS 秒拒防挂起）垫片；直接用现代硬件加速库替换通用底层（如 NEON/CRC32 `zlib-ng`、原生 CRT、OpenAL Soft/AAudio、FFmpeg 视频解码），并支持跨端便携存档与四步原子落盘（`.tmp -> fsync -> .bak -> rename`）。
3. **静态链接商业中间件 ROI 原则**：对 Euphoria/Havok 等闭源中间件，**默认保持 AOT 直通（Passthrough）**，绝不盲目全量重写；仅在火焰图证明 CPU 占比过高时，对热点数学/积分内层做带 `_orig` 回退和 ULP 校验的 SIMD 覆盖。

### Phase 3：高层渲染解耦与着色器重编译（Shader Lifting）
1. **先评估高层拦截（High-Level Graphics Hooking）**：优先调研能否直接劫持引擎自身渲染层（如 `grcDevice` / DrawList / RenderPass 层），而不是死磕底层 D3D9/OpenGL 兼容状态机——从而天然获取 3D/HUD 边界、阴影级联、真实运动矢量与宽屏/HDR 语义。
2. **独立着色器重编译流水线（Shader Lifting）**：将原版着色器字节码（如 DXBC SM3/4/5、Xenos 等）解析为共享 IR，执行 **FP16/Mediump 污点分析（深度/坐标/敏感精度项豁免 FP16）**，编译至目标后端（Vulkan SPIR-V / Metal MSL）。
3. **移动端 TBDR 硬件榨干（以实际设备 Profile 的 `YES/NO` 扩展为准）**：
   - **绝不使用设备明确标注 `NO` 的扩展**；
   - 合理利用 `dynamic_rendering_local_read`、Tile Memory Heap / `LAZILY_ALLOCATED` 实现 G-Buffer 瓦片融合（控制零 Tile Demote）、外圈 FDM 可变着色、持久化 Slab 子分配、独立 Async DMA 队列（Timeline Semaphore + QFOT）、**16 MiB 级无锁 SPSC 异步命令编码线程**；
   - 实现按 `driver_version` 索引的 **SPIR-V 与 PSO Recipe 离线/设备端预热缓存**，做到运行期 **`pso_misses == 0`**；
   - 接入现代超分（如 SGSR v2 / FSR / MetalFX）+ DRS，并拆分**原生分辨率独立 UI/HUD RenderPass**。

### Phase 4：异构调度、后端编译优化与移动端工程化
1. **大小核亲和力与 Frame Pacing**：动态探测 CPU 拓扑（含 2 丛集如 Oryon 2+6 与 3 丛集），严格隔离 `Main`/`Render`/`Encoder`/后台 Worker 与 ART 回调线程；接入 **ADPF `PerformanceHintSession`** 与 `VK_GOOGLE_display_timing`（如高刷屏 2:1 稳锁节拍）。
2. **ISA 地雷与后端编译门禁**：严格遵守目标设备实测安全的 `-march/-mtune`（禁止触发 SIGILL 的指令集），CI/构建脚本自动校验 `llvm-objdump`（如 `+nosve` / `SVE_TOTAL == 0`）与 `DT_NEEDED`。在稳定基线后按需启用 **ThinLTO + 多场景 LLVM IR PGO + `llvm-bolt`**（`ext-tsp` + `cdsort` + cold split）。
3. **稳定性与移动端体验**：有界 Fence 等待 + `device_lost` 恢复、多线程原子位/看门狗防御、`< 20 ms` 切后台/锁屏交换链热恢复、高帧率物理/QTE 时间步解耦（`dt` 归一化）、上下文感知触控 + 实体手柄自动识别与键位极性同步。

### Phase 5：性能剖析驱动的迭代纪律（Profile-Guided Surgery）
1. **先证据，后动刀**：任何性能优化或画质/卡顿修复前，必须先拆解帧时间预算（CPU 主线程 / 渲染线程 / 编码线程 / GPU Vertex / Fragment / Tile Load-Store / Fence 或 Futex 等待），使用 `simpleperf` / Perfetto / GPU Timestamp / Validation Layers 获取证据。
2. **优化优先级**：`砍无效工作（剔除/状态冗余/缓存/频率分级） > 改数据布局与并发批处理 > IR/ABI 提升 > SIMD/NEON 与 BOLT`。
3. **门禁验证**：每阶段给出量化退出门禁（洁净室审计、冒烟测试、差分精度、VUID=0、多场景 Avg/1% Low/P99、功耗与温控阈值）。

---

## 协作约束
- 第一步请**先不要写业务代码**，而是根据我提供的游戏与硬件档案，输出：
  1. 架构蓝图与模块拆分（包含哪些做 IR/ABI 深度优化、哪些走高层图形拦截、哪些保持 AOT 直通）；
  2. 分阶段里程碑与量化退出门禁；
  3. 需要我在本机/真机上先帮你采集的最小探测数据或样本（例如 `day1` 探针、PE/ELF 头信息、基准帧日志）。
