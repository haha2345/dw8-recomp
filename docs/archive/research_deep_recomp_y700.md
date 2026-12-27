# 调研报告：DW8 IR/ABI 级深度重编译 → Lenovo Legion Y700 Gen 5 (TB323FU)

> 调研日期：2026-12-25 · 调研范围：`dw8-recomp` 现有代码库 + 原版 `Launch.exe`（REA/Ghidra 12.2）+ Y700 Gen 5 设备指纹
> 结论先行：现有工程是 **C 源码级静态重编译**（x86-32 → C → clang → ARM64），语义覆盖已达标（0 RECOMP_TODO、25,901 函数），但 **IR 层缺失、ABI 契约未形式化、x87/SEH/lock 三处保真度有已知缺口**；Y700 Gen 5 的移植难点不在 CPU 侧，而在 **原装 Adreno 840 驱动（无 Turnip）、Oryon 2+6 拓扑、3040×1904@120Hz、armv9.2-a SIGILL 门禁、平板形态输入** 五处。

---

## 1. 现有基线：静态重编译架构与 ABI 边界

### 1.1 工具链流水线（已验证）

```
Launch.exe (x86-32 PE, MSVC 2010, 7,347,648 B, SHA-256 236F…A182)
  │  tools/lift/dw8_lift.py（基于 third_party/pcrecomp/tools/lift/lift32_cpu.py，Capstone 反汇编）
  ▼
C 源码（generated/dw8_lifted_poc.c 157.9 MB；分 56 个 chunk 编译）
  │  clang -O3（host: x86-64；android: arm64，THINLTO 默认开）
  ▼
libdw8_lifted.a（38.1 MB x64）/ libdw8_lifted_arm64.a（102.5 MB）
  │  链接进 libdw8recomp.so（APK 内 35.6 MB）
  ▼
运行时：4 GiB 扁平客户机内存 + Win32/D3D9/音频/视频/输入垫片 + dxvk-native 3.2.0
```

关键事实（带证据）：

| 项 | 值 | 证据 |
| :--- | :--- | :--- |
| 提升函数数 | 25,901 唯一 `.text` 函数，201/201 导入解析，0 RECOMP_TODO | `README.md` L82-84；`analysis/lift_poc_log.txt` 尾行（PoC 18,437 函数） |
| 提升产物 IR 形态 | **纯 C 源码**，每函数 `void L_XXXXXXXX(CPU * __restrict c)` | `dw8_lift.py:997-1028`（`emit_function_ir`） |
| 客户机 CPU 状态 | `CPU` 结构：GPR×8+eip、7 标志位+DF、x87 `st[8]`（**double**）+top+sw、`xmm[8]`（16 B union）、段寄存器、`fs_base` | `runtime/core/cpu.h:97-109` |
| 内存模型 | 4 GiB 扁平窗口 `g_dw8_mem_base`，非对齐安全 rd/wr，LOCK 前缀走 SEQ_CST 原子 | `cpu.h:33-43,139-169` |
| 间接调用 | `dispatch(c, va)`：Fibonacci 单乘哈希开放寻址表（31,709 VA，首槽命中 88.95%）+ 导入 thunk（2048）+ COM 方法 thunk（4096） | `runtime/core/dispatch.c:16-53` |
| 入口 | `dispatch(&cpu, pe.entry_point_va)`，CRT 入口 `0x001B257C` 也是被提升函数 | `host_pc/main.c:245-256`；`docs/pe_inventory.md` L12 |
| 已做优化 | GVA 常量折叠、SSE→NEON（GCC vector extensions）、函数内+跨函数 EFLAGS 死标志 DCE（裁 50.1%）、字面量 dispatch 去虚化直调、CRT memmove/memset 原生化 | `README.md` L82-84；`dispatch.c:62-83`；git `ac56963`/`a164a7d` |
| 构建标志（现） | `-O3 -march=armv8.5-a+crypto+fp16+dotprod -mtune=cortex-x3` + `-flto=thin` | `tools/android/build_android_arm64.sh:25-30` |

### 1.2 ABI 边界（提升代码 ↔ 原生运行时）

1. **函数边界**：`dw8_lifted_fn = void (*)(CPU *)`，全部直调；跨函数标志活性由 `solve_interproc_eflags` 两遍求解，call/ret/间接 jmp 处保守保留 `ALL_FLAGS`（`dw8_lift.py:1280`）。
2. **导入边界**：IAT 槽 → `dispatch` 路由到 shim（`dw8_shim_fn`），签名按 x86-32 cdecl/thiscall 从 `CPU` 取参（`DW8_ARG` 宏）。
3. **COM 边界**：D3D9 32↔64 桥（`d3d9_shim.c` 126 KB + `dxvk_backend.cpp` 138 KB）是**最大 ABI 面**：vtable CTAB 表 787 张、常量 6,285 个、绑定 127 万次/局（`docs/phase5_milestone_report.md`）。
4. **线程边界**：vcomp 工作线程各自持有 512 KiB 客户机栈 + 私有 TIB/SEH 链（`vcomp_shim.c:12`）；TLS 经 `fs_base` 模拟（`cpu.h:149-155`）。
5. **SEH 边界**：FS:[0] 链模拟；`k32_RaiseException`/`k32_RtlUnwind` 为**栈式**实现（RP6 计划文档明确列为缺陷）；SafeSEH 表 128 项（`pe_inventory.md` L14）。

---

## 2. REA / Ghidra 12.2 对原版 `Launch.exe` 的分析结论

- 会话：`rea_ghidra_wsl`（WSL Ubuntu-24.04，Ghidra 12.2），SHA-256 与基线一致。
- 自动分析产出 **18,637 个过程、2,729 条已定义字符串**；7 个节区全部识别（`.text` 6.10 MB、`.rdata` 487 KB、`.data` 3.03 MB、`.rsrc`、`.reloc`、`.bind` 147 KB）。
- 注意：提升器的函数集（25,901）≠ Ghidra 过程数（18,637）——提升器用自研函数恢复（`estimate_span` + reloc 种子 + RTTI 种子，`dw8_lift.py:1169-1680`），是**超集且切分不同**。深度重编译的函数边界应以提升器目录为准，Ghidra 用于交叉验证与反编译参照。
- `analysis/` 已有既往产物可复用：`pe_analysis.json`（节区/导入）、`rtti.json`+`rtti_seeds.json`（RTTI 类型种子）、`Launch_funcs.txt`（547 KB 函数清单）、`dw8_key_decompiled.txt`、`dw8_xref_report.txt`。
- `.bind` 节（`0xD88000`，147 KB，初始化数据/只读）为 Koei 启动器私有绑定表，与导入 thunk 路由相关，深度重编译时需纳入 GVA 常量折叠范围（已在 `parse_relocs_and_iat` 处理 reloc/IAT，`.bind` 未单独验证）。

---

## 3. ABI 保真度缺口清单（"深度"重编译要补什么）

按风险排序：

| # | 缺口 | 现状证据 | 影响 | 深度方案 |
| :--- | :--- | :--- | :--- | :--- |
| G1 | **x87 仅 double 模型** | `lift32_cpu.py:814-833`：`st[8]` 为 `double`；`fld/fstp tbyte` 已支持（rdf80/wrf80），但 `fbld/fbstp`（BCD）与 m28/m94/m108 操作数是 RECOMP_TODO | 80-bit 中间精度丢失；游戏代码若依赖 x87 扩展精度（如 `fld` 链式运算不回落）会有数值漂移 | 可选 80-bit 栈模式（`__float128` 或双 double 尾数/指数），仅对热点函数开启；difftest 验证 |
| G2 | **x87 异常标志未建模** | 仅 `fprem/fprem1` 清 C2（`lift32_cpu.py:914`）；IE/DE/ZE/OE/UE/PE 无状态 | 依赖 `fnstsw` 测试异常的游戏代码（较少）行为不对 | 在 `CPU.fpu_sw` 中补全 6 个异常位 + 舍入控制语义 |
| G3 | **SEH 栈式展开** | RP6 计划文档 §一 表格：`k32_RaiseException`/`k32_RtlUnwind` 为栈式；SafeSEH 128 项未做表驱动 | C++ 异常/`__finally` 路径展开不完整，崩溃时丢帧 | 表驱动 unwinder：按 `.text` 的 UNWIND INFO（Ghidra 可导出）+ SafeSEH 表校验 |
| G4 | **lock 前缀覆盖不全** | `lift32_cpu.py:416-447`：仅内存 RMW 的 add/xadd/inc/dec/cmpxchg/xchg/and/or/xor；`lock bts/btr/btc/neg/not` 等落 RECOMP_TODO | 多线程 vcomp 路径若出现未覆盖 lock 形态会运行时 abort | 补全 lock 形态 + 对 RECOMP_TODO 做静态扫描清零 |
| G5 | **跨函数标志保守** | call/ret/间接 jmp 处保留 ALL_FLAGS（`dw8_lift.py:22-23` 注释） | 约 50% DCE 收益已拿，剩余跨调用死标志仍计算 | IR 级精确活性：对已去虚化的直调边做过程间标志活性传播 |
| G6 | **调用约定未形式化** | thiscall/stdcall/cdecl 靠 `DW8_ARG` 宏约定俗成；COM 桥 32↔64 指针宽度转换分散在 264 KB 代码里 | 新后端（IR 级）易破坏约定 | 形式化 `dw8_abi.h` 契约 + 静态断言 + difftest 回归 |
| G7 | **`.bind` 节/GVA 折叠边界** | `.bind` 未单独验证 | 启动器绑定表若被当数据误提升会错 | 在函数恢复阶段把 `.bind` 标为纯数据 |

---

## 4. IR/ABI 级深度重编译技术方案

### 4.1 三个选项

| 选项 | 描述 | 优点 | 缺点 |
| :--- | :--- | :--- | :--- |
| A. 全量 LLVM IR 后端 | 提升器直接产 LLVM IR，走 LLVM O3 + 自定义 pass，AArch64 代码生成 | 优化器/寄存器分配/向量化全免费；跨函数内联 | 工程量大；`CPU` 结构内存语义（别名）限制优化；需处理 158 MB IR 的编译时间 |
| B. 自研类型化 IR | 自定义 IR 显式建模 x87 80-bit、标志值化、SEH 边 | 保真度天花板最高 | 从零写优化器/后端，风险最大 |
| C. **混合（推荐）** | 保留 C 提升器为语义前端；新增 **LLVM IR 中间层**：C → `clang -emit-llvm` → `opt`（O3 + 自定义 pass：标志活性、x87 收窄、dispatch 去虚化）→ 对象文件；热函数按 PGO 分层 | 复用现有 25,901 函数成果与 difftest 体系；LLVM 拿优化；PGO 数据已有（`host_pc` 遥测 CSV + 1 kHz SIGPROF profiler，git `1ec920f`） | 多一跳编译；IR 层与 C 层需保持语义一致（difftest 保证） |

### 4.2 推荐路线（选项 C）的分解

1. **ABI 形式化（先行，1 周）**：
   - 新建 `runtime/core/dw8_abi.h`：固化 `CPU` 布局（静态断言已有，`cpu.h:111-117`）、`dw8_lifted_fn` 签名、标志活性契约、x87 状态契约、dispatch 签名、导入/COM thunk 签名。
   - 版本化：`DW8_ABI_VERSION` 宏 + 编译期检查，防止运行时/提升器错配。
2. **difftest 回归体系（先行，与 1 并行）**：
   - 复用 `third_party/pcrecomp/tools/lift/difftest.py`（93 KB，已支持 16/32/64 位种子差分）：对同一输入序列分别跑原版 `Launch.exe`（Windows/QEMU-x86）与重编译产物，逐函数比对 `CPU` 终态。
   - 把 G1-G5 每个修复都挂一条 difftest 用例。
3. **IR 中间层（核心，2-3 周）**：
   - `tools/lift/dw8_ir.py`：读 chunk C → `clang -Xclang -emit-llvm -O0` → LLVM IR；自定义 pass：
     - 标志活性精确化（替代保守 ALL_FLAGS）；
     - x87 double→80-bit 可选展开（仅热点）；
     - dispatch 间接调用按剖面去虚化（已有字面量去虚化，扩展到剖面驱动）；
     - 客户机内存访问标注 `noalias`/`restrict`（`CPU * __restrict` 已部分覆盖）。
   - 输出 `.o` 直接替换 chunk 对象，链接进 `libdw8_lifted_arm64.a`。
4. **PGO 闭环**：`host_pc` 现有遥测 CSV（`build/host_pc/battle_*_frames.csv`）→ `-fprofile-instr-use`；Y700 上再加一轮设备侧剖面。

### 4.3 验收口径

- `llvm-objdump -d libdw8recomp.so | grep -cE '\bz[0-9]+\.'` == 0（SVE 门禁）；
- 追加 CSSC/MOPS 门禁：`grep -cE '\b(dctca|ddr|dr psb|movexc|cmpon|clren|dzcnt|lzcnt|cntb|cnth|clz|notr|comp|cmple|cmpmi|incb|decb|incd|decd)\b'` == 0（armv9 隐含扩展显式关闭后验证）；
- difftest 全绿 + `host_pc/smoke_test` 100% + RP6 旧 APK 回归不劣化（同一 chunk 集双后端产出）。

---

## 5. Y700 Gen 5 设备差异矩阵（RP6 → Y700）

| 维度 | RP6（现基线） | Y700 Gen 5（TB323FU） | 改造点 |
| :--- | :--- | :--- | :--- |
| SoC/CPU | 骁龙 8 Gen 2：1×X3 + 4 金 + 3 银 | SM8850P **Oryon 2+6**：prime CPU 6,7 @4.61 GHz；perf CPU 0..5 @3.63 GHz；**无银核** | `vcomp_shim.c:120-187` 频率分档探测可正确分类（prime={6,7}、gold={0..5}、silver=∅）；但 §`bg->Silver` 路径（L280）与 2 簇回退（L170-179）需对空 silver 加固；主线程钉 prime 逻辑（L246-269）直接可用 |
| GPU 驱动 | **Turnip** v25.3.0-R11/v26.0.0-R8 经 libadrenotools 免 Root 注入 | **原装** `/vendor/lib64/hw/vulkan.adreno.so` 经系统 `libvulkan.so`；无可升级生产驱动（无 Turnip） | `adreno_driver.cpp` 的 Turnip 路径降级为可选回退；默认走系统驱动；黑网格修复（关 GPL 异步管线）是 Turnip 特有，原装驱动需重新验证 |
| Vulkan 特性 | Turnip 1.3/1.4 完备 | Vulkan 1.4.295；**无** `VK_EXT_shader_object`/`VK_KHR_swapchain_maintenance1`/`present_wait*`/`extended_dynamic_state3`/`maintenance8`；4 队列族（QF[1] 仅 async DMA，QFOT release 无 graphics 位）；3 堆（Heap[2]=14.24 MiB QCOM tile memory）；11 内存类型 | dxvk-native 配置与 `dxvk_backend.cpp` 需按 quirks 裁剪；tile-memory 图像禁 MUTABLE_FORMAT；深度优先 D24_UNORM_S8_UINT；FDM 纹理块 32×32；NDK 头 VK 275 缺 `dynamic_rendering_local_read`/`tile_memory_heap`/`maintenance5` 需手动 define |
| 显示 | 1600×900 甜点档，60 Hz 锁帧 | **3040×1904 @120 Hz**，2:1 pacing 经 `VK_GOOGLE_display_timing`，swapchain images=5 | 新分辨率预设（**原生 3040×1904 直出**，不做内渲超分；DRS 仅作过载降级）；帧率策略为 120 Hz 2:1 稳锁 60；`misc_win32_shim.c:115` 默认 `Resolution=3`（1280×720）需重定 |
| 编译标志 | `-march=armv8.5-a+crypto+fp16+dotprod -mtune=cortex-x3` | **`-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4`**（已验证安全）；CSSC/MOPS 必须关；SVE2 存在但强制 `+nosve` | 全构建链换标志：`build_android_arm64.sh`、`meson_dxvk_arm64.txt:18-19`（现 armv8.2-a）、`build_sdl2_arm64.sh:579`、`build_ffmpeg_arm64.sh:94`、`build_faudio_arm64.sh:132`；NDK 28.2.13676358 |
| SDK/NDK | compileSdk 34 / targetSdk 34 / NDK 27.2 | **compileSdk 36 / targetSdk 36 / minSdk 29 / NDK 28.2.13676358**；`ANDROID_STL=c++_shared`；`jniLibs.useLegacyPackaging=true` | `android/app/build.gradle.kts:10-18` 升级；predictive back、ZUI Android 16 行为差异 |
| 系统约束 | — | 页 4096；THP madvise 可用；execmem mprotect 可用；**io_uring 被拒** | 4 GiB 客户机窗口可 `madvise(MADV_HUGEPAGE)`；确认 FAudio/SDL2/FFmpeg 无 io_uring 依赖（默认无） |
| 内存 | 8 GB UMA，DXVK 预算 3072 MiB | 12/16 GB LPDDR5X（待确认具体 SKU） | `dxvk.maxMemoryBudget`/`d3d9.maxAvailableMemory` 可上调；LMKD 压力减小 |
| 输入形态 | 实体双摇杆+ABXY+肩键（Retro 图标系统） | **平板：触控 + 蓝牙手柄**；无内置按键 | `rp6_glyphs.c`（33.7 KB）图标系统需重做为触控虚拟键 + 标准手柄映射；`MainActivity.kt` 触控层新增；震动改 `VibrationEffect` |
| 散热 | 内置风扇 | 被动散热平板 | 长时间割草降频策略：ADPF `APerformanceHintManager` + 温度节流档 |

---

## 6. 里程碑计划（建议）

| 阶段 | 内容 | 验收 |
| :--- | :--- | :--- |
| **M0 基线验证** | 现树用 NDK 28.2 + SDK 36 重构建；Y700 真机跑通现有 RP6 APK 逻辑（系统驱动路径）；记录 SIGILL/Vulkan/倍速差异 | 标题画面可进；`z` 寄存器门禁 == 0 |
| **M1 ABI 形式化 + difftest** | `dw8_abi.h` 契约；difftest 体系接 Launch.exe；G1-G5 缺口修复（x87 异常位、lock 补全、SEH 表驱动） | difftest 全绿；0 RECOMP_TODO 静态扫描 |
| **M2 IR 中间层** | `dw8_ir.py` + LLVM pass（标志活性/x87 展开/剖面去虚化）；PGO 闭环 | 热点函数指令数下降 ≥15%（遥测 CSV 对比）；smoke_test 100% |
| **M3 设备适配** | 原装 Adreno 840 驱动路径；Oryon 绑核加固；原生 3040×1904 直出预设 + 120 Hz 2:1 稳锁 60；全链 armv9.2-a 标志；SDK 36 | 实机 30 分钟 soak 无崩溃；重场景功耗 < 7 W；1% Low 达标 |
| **M4 输入/UX** | 触控虚拟键 + 蓝牙手柄映射；图标系统重做；震动 | 全模式可玩；2P 手柄不串键 |
| **M5 发布** | Release 签名；数据分片（.dpk）适配 Y700 存储；文档 | APK 产出 + SHA256SUMS |

---

## 7. 风险与待确认项

1. **原装 Adreno 840 驱动 × dxvk-native 3.2.0**：现验证矩阵全在 Turnip 上；tile memory / FDM / 队列族 quirks 可能需要 dxvk 补丁（`apply_dxvk_android_patch.py` 已有先例）。→ M0 真机第一时间验证。
2. **armv9.2-a 标志 × 第三方预编译库**：dxvk/SDL2/FAudio/FFmpeg 全部要按新标志重编；`-mtune=cortex-x4` 对 NDK 28 clang 的 Oryon 调优效果需实测。
3. **x87 double 模型的历史包袱**：25,901 函数都在 double 语义下验证过；切 80-bit 必须 difftest 全量回归，不能只测热点。
4. **102.5 MB 提升静态库 × IR 层**：编译时间预算（THINLTO 已开；IR 层建议按 chunk 并行）。
5. **待确认**：Y700 Gen 5 具体内存 SKU（12/16 GB）；ZUI 16 的 KGSL turbo/性能模式接口；`Config.exe` 配置格式逆向（现仅注册表极性修复，未做完整 schema）。
6. **数据**：Y700 部署需 `DW8_RP6_Test\DW8\` 的 4 个 `.dpk` DLC 分片（12,137 项）+ 标清 M*.bin 回退策略（省 5.2 GiB）。

---

*证据存档：REA 会话 `rea_ghidra_wsl` 已关闭（Evidence `ev_62e423b8…` 保留在会话内存）；既往分析产物见 `analysis/`；RP6 实施计划全文见 `DW8\RP6_计划…实施….md`（已转 UTF-8 副本至 `%TEMP%\opencode\rp6_plan_utf8.md`）。*
