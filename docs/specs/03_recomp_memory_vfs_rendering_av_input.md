# 专项细则 03：重编译/内存/VFS/图形渲染/Heap[2]/PSO/音视频/输入/Android 16 深度剖析（原总方案第 3–5 章）

> 返回总控索引：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md) ｜ 玩家总进度看板：[PROGRESS_ROADMAP.md](../PROGRESS_ROADMAP.md)

---

## 第 3 章：静态重编译、IR/ABI、内存总预算、VFS / 存档 / DLC 与 `_vcomp_fork==0` 根因深度剖析

本章汇总 `tools/lift/`、`generated/chunks/`、`runtime/core/`、`runtime/win32/` 与 `runtime/vcomp/` 的实证统计，并新增面向 TB323FU 12 GB 机型的全进程 PSS/RSS 内存总预算。

### 3.1 静态重编译与优化 Pass 管线实证指标

全量 `generated/chunks/`（**`25,901`** 个重编译函数，**`217.69 MB`** C 源码）真实统计如下：

| 指标 | 当前实测精确值 | 预期/文档宣称 | 根因与影响 | 对应差距 |
| :--- | :---: | :---: | :--- | :--- |
| **`dw8_chunk_*.c` 文件数** | **`10,768`**（`9,503` 个单函数）+ `dw8_lifted_table.c` = **`10,769`** OBJ | `74 chunks + 1 = 75`（`build_android_arm64.sh:4`） | `cg_cluster.py:42-63` 每个连通分量清空 BFS `frontier` 即新建 chunk，未合并小分量至 `chunk_size=500`；`829 KB` `dw8_lifted_decls.h` 被重解析 10,768 次 | `GAP-P1-14` |
| **TBAA `stk` / `tls` 命中** | `rd*_stk=74,205`、`wr*_stk=54,763`、`rd*_tls=207`、`wr*_tls=556` | 全 5 域生效 | 栈域与 TLS 域正则可匹配简单表达式 | — |
| **TBAA `ro` / `heap` 命中** | **`rd*_ro=0`、`rd*_heap=0`、`wr*_heap=0`** | 覆盖全部 `38,591` 读 / `6,927` 写 `GVA(...)` | `tbaa_domains.py:24-25` 仅容许 1 层括号嵌套，匹配不到 3 层 `rd32((GVA(0x00A4C270)))` | `GAP-P1-15` |
| **`L_*_orig` 弱符号定义** | **`3,361`**（`3,358` 来自 `hot_abi` + `3` 个 CRT 覆写） | 热路径全覆盖且保留熔断 | `DW8_FORCE_ORIG=1` 熔断机制已具备 | — |
| **`static L_*_native` 定义** | **`3,358`**（占 **`12.96%`**）；`6,716` 总出现 = 定义 + 自包装调用 | 跨函数直调 | **`0` 个跨函数直接 `_native` 调用**；`static` 限制彻底阻断函数间直调与内联 | `GAP-P1-16` |
| **带原生参数 `_native`** | **`996`**（占 **`3.85%`**） | Top-500 热点高覆盖 | 签名恢复保守，大量热点仍走 `CPU*` | `GAP-P1-16` |
| **`_lslot_m` 栈槽局部化** | **`82`** 处，仅分布于 **`19`** 个 chunk | 非叶函数非逃逸槽局部化 | `hot_abi.py` 仅放行纯叶函数 | `GAP-P1-16` |
| **SSA / IC / SSE / Switch / TODO** | `_ssa_eax` **`94,615`**、`_ssa_*` **`294,313`**（5,245 chunks）；`dw8_ic2_call` **`21,291`**；SSE 比较融合 **`138`**；`switch (_jt)` **`892`**；`RECOMP_TODO` **`0`** | 正常 | `ic_try_fill`（`dispatch.c:725-746`）满 2 槽后永不淘汰 | `GAP-P2-07` |
| **`dw8_ir.py` IR 模型** | `IRInsn`/`IRFunction`/`IRModule`/`build_ir_module` **`0` 调用** | 结构化 IR 管线 | `dw8_lift.py:80` 仅导入 `parse_pgo_weights` 与 `parse_xref_report` | `GAP-P2-05` |

### 3.2 ISA、浮点精确度（x87 / MXCSR）、`difftest` 与 SEH 剖析

- **严格 128 位 x87 与 `stmxcsr`/`ldmxcsr` 缺口**：
  - `runtime/core/cpu_fpu_ext.h:17-155` 定义的严格 128 位 x87 接口在全部 `10,768` 个 chunk 中 **`0` 次调用**；全量走 64 位 `double`（`fpu_binop=44,393`、`fcompare_strict=7,153`、`rdf80=76`、`wrf80=21`），`op_fnsave`/`op_frstor`（8/8 处）未同步 `g_dw8_x87_ext[8]`。
  - `cpu.h:619` 与 `dw8_abi.h:264` 过时注释仍称“PE is never raised”，而 `cpu.h:654-662` 实际通过 128 位中间值置 `FPU_EXC_PE`。`fprem_op`（`cpu.h:983`）无条件清零 C2。
  - `third_party/pcrecomp/tools/lift/lift32_cpu.py:842-845` 处理 **`15` 处 `stmxcsr`** 硬编码返回 `0x00001F80u`、**`5` 处 `ldmxcsr`** 为空操作，丢失 FTZ/DAZ/舍入控制。
  - 同一上游文件 `:428-431` 仍保留反向 `lock cmpxchg8b` ZF 极性且缺 8 位 LOCK；`tools/lift/dw8_lift.py:1009-1014` 已覆写修复（产物共 `12` 处 `atomic*`），须隔离防误调。
- **`difftest.py` 覆盖严重不足**：默认 `--count 24`（`0.09%`）；矩阵 `S0_Arm64QemuDifftest200.log` 仅 **`200/25,901 = 0.77%`**（最新列表 `218` = `0.84%`），且旧日志 `build/difftest_run.log` 仍为重 lift 前的 `1 PASS / 7 FAIL`。v2.0 设定量化目标：**覆盖 PGO 热样本函数闭包的 `>= 95%`（或至少 `2,000` 个分桶代表函数）且 `0` FAIL**。
- **`.bind` 段文档冲突**：`docs/pe_inventory.md:27` 正确标注 `.bind`（`0x00D88000..0x00DAC000`，`0x24000 B`，熵 `7.96`）为未引用 SteamStub 残留段；`pe_loader.c:156-159` 跳过加载且 `10,768` chunk 中引用为 **`0`**。
- **SEH 展开器死链路**：`seh_unwinder.c:425-427` 启用 128 项 SafeSEH，但 `dw8_seh_push_frame()` **`0` 调用**（`g_tls_seh_top` 恒 `NULL`）；`CONTINUE_EXECUTION`（`:295-300`）不派发修改后的 `ctx.Eip`；`CONTEXT`（`:152-181`）遗漏 XMM/x87；需与第 6 章信号捕获器协同：开启 SEH 时客体 VA 访问违例先交 SEH，未处理才落崩。

### 3.3 `_vcomp_fork == 0` 零售版自写零根因证毕与双轨方案

经反编译源码逐行核对，长期困扰矩阵测试的 `S3_XLCombat_VCOMP4` **`omp_get_num_procs=3` 但 `_vcomp_fork=0`** 并非 shim 失效，而是**《真·三国无双 7》PC 零售版自身主动关闭了 OpenMP 碰撞并行**：

1. `_vcomp_fork`（`0x009D32B8`）全部 3 处调用点（见 [vcomp_openmp_spec.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/vcomp_openmp_spec.md) 与 [dw8_chunk_016.c:48558-50708](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_016.c#L48558-L50708)）均受 `broadphase + 0x408` 或 `*(uint8_t*)(g_ktgl_ctx + 0x34)` 门控。
2. `g_ktgl_ctx = *(uint32_t*)0x00AAF1D4`：[dw8_chunk_011.c:52102-52110](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_011.c#L52102-L52110) 的 `L_0049B130` 及 [dw8_chunk_016.c:48183-48234,53233-53240](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_016.c#L48183-L48234) 每帧都将 `*(uint8_t*)(g_ktgl_ctx + 0x34)` 覆写至 `broadphase + 0x408`。
3. **写零铁证**（[dw8_chunk_011.c:51314-51406](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_011.c#L51314-L51406)，由 [dw8_chunk_007.c:47322](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/chunks/dw8_chunk_007.c#L47322) 调用）：
   - `00499CFC`: `xor ebx, ebx`（`bl = 0`）
   - `00499DE3`: 写入虚表指针 **`0x00A1D5F0`**（`:51314`）
   - `00499E0B`: 乐观置 `*(eax + 0x34) = 1`
   - `00499E41`: 调用 `L_0049A620`（`:51351`，成功返回 `al = 1`）
   - `00499E48`: `jne L_00499E84`（初始化成功跳转）
   - **`00499E93`: `mov byte ptr [eax + 0x34], bl`**（`:51406`，**强制将 `g_ktgl_ctx->use_omp` 写回 `0`**！）

**双轨工程策略**：
- **默认基线 `S3`（`DW8_KTGL_FORCE_OMP=0`，零售忠实）**：不因 `_vcomp_fork==0` 判失败，诚实标注 `"vcomp_mode": "RETAIL_ST_COLLISION"`；新增独立日志 `[vcomp] KTGL: ktgl_ctx=0x%08X ktgl_use_omp=%d`。
- **实验分片 `S3b_XLCombat_ForceOMP1`（`DW8_KTGL_FORCE_OMP=1`）**：在虚表校验 `rd32(GVA(ctx)) == GVA(0x00A1D5F0u)` 通过后置 `wr8(GVA(ctx + 0x34u), 1u)`，验证 `_vcomp_fork > 0`、`mt > 0`、零死锁/崩溃且与零售版画音及行为等价后，才评估是否作为性能加速开关开放。

### 3.4 TB323FU 12 GB 机型全进程内存总预算（PSS/RSS）与 `onTrimMemory` 分级回收

对照 [MANIFEST_EXTRA.md](file:///d:/BaiduNetdiskDownload/wushuang7/y700_extra_dump/y700_extra_dump/MANIFEST_EXTRA.md) 实测基线（`MemTotal = 11,508,664 kB ≈ 10.98 GiB`、`MemAvailable ≈ 5.78 GiB`、`ZRAM = 12.00 GiB`、`page_size = 4096 B`、`THP = [always]`），建立全进程内存硬预算：

| 内存域 | 上限预算 | 回收 / 管理机制 | 当前已知风险 |
| :--- | :---: | :--- | :--- |
| 客体 TLSF 主堆（`< 0x80000000`） | `1,152 MiB` | `MADV_DONTNEED`（`>=256 KiB` 空闲块）+ 关切 `dw8_mem_on_level_transition()` | `dw8_mem_on_level_transition()` 目前 **`0` 调用**（`GAP-P1-19`） |
| 客体流式资源池 | `640 MiB` | 关切与 `RUNNING_LOW` 回收未引用块 | 需接入关卡切换钩子 |
| PE 镜像 / 静态段 / 栈 / TIB / COM 槽 | `~96 MiB` | `dw8_com_alloc` 改 slab 回收；freelist 动态扩容 | `dw8_com_alloc`（`6.5 MiB`）只增不减；`d3d9` 16,384 槽丢弃泄漏 |
| `libdw8recomp.so`（BOLT 后）+ 依赖库 | `~120 MiB` | 只读 `.text`/`.rodata` 文件页共享（压缩 `cg_cluster` 可减小） | 现 `.bolt` 为 `100.7 MB` |
| Vulkan 纹理 / RT / Staging / PSO 缓存 | `<= 1,100 MiB` | 原生 BC1-3/ATI1-2 直传（省 `>=50%` 贴图内存）+ Staging 环收缩 | 现 CPU 软解 BC 浪费 4× 内存（`GAP-P1-09`） |
| FAudio / FFmpeg / VFS 路径缓存 / 环形日志 | `~128 MiB` | `g_path_cache` `32,768` 槽（`~16 MiB`）+ `8 MiB` `mmap` 环形日志 + 解压缓冲释放 | 现 `g_path_cache` 超订 `2.81×`（`GAP-P1-20`） |
| **合计稳态 RSS 硬上限（峰值上限）** | **`<= 3.20 GiB`（峰值 `<= 3.60 GiB`）** | 远低于 12 GB 机型前台 `top-app` LMK 阈值 | 必须通过 10 连战 RSS 斜率 **`<= 0.5 MiB/场`** 验证 |

- **`ComponentCallbacks2.onTrimMemory(level)` 联动策略**：
  - `TRIM_MEMORY_UI_HIDDEN`：同步触发 `dw8_mem_on_level_transition(SOFT)`，回收 Vulkan 空闲 staging 块并刷盘 `mmap` 日志。
  - `TRIM_MEMORY_RUNNING_LOW` / `TRIM_MEMORY_RUNNING_CRITICAL`：释放 VFS 闲置解压缓冲、清扫 `d3d9` 未使用纹理缓存与 `MADV_DONTNEED` 回收 `<256 KiB` 空闲碎片（严禁触碰当前帧在用附件与存档缓冲）。

### 3.5 VFS、原子写入矩阵与 Steam 21-DLC 消费链

- **原子写入矩阵**：`save.dat`/`inputmap*.dat`（`kernel32_shim.c:1790-1925`）已有 4 步原子写，但 `open_win32_file`（`:2038`）固定 `%s.tmp` 易并发截断；`reg_save_config_ini`（`misc_win32_shim.c:217-240`）无 `fsync`/`.bak`/父目录同步；`steam_stats_save_locked`（`steam_api_shim.c:195-227`；`:206` `fflush` / `:207` `fsync` 已有）缺 `.bak`/父目录同步；**`vk_adreno_core.cpp:2884` `pipeline_cache_0x%08X.cache` 直接以裸 `std::ofstream` 写盘（缺 `.tmp`/`fsync`/`.bak`/错误检查）**；`TouchControlConfig.kt:346-357` `save()` 非原子；`MainActivity.kt:510` `stampFile.writeText` 非原子。Phase A 统一收口至 `runtime/win32/atomic_file.h/.c` + `AtomicFileUtil.kt`。
- **VFS 与缓存**：`archive_vfs.c:2024` 缺退出清理 `dw8_archive_extract_shutdown()`；`g_path_cache`（`kernel32_shim.c:112-113`）`8,192` 槽面对 `10,909 + 12,137 = 23,046` 文件超订 `2.81×`，需扩至 `32,768` 槽。确认全仓 **0 处 `io_uring`**（TB323FU 实测 `io_uring_setup` 返回 `errno=13`）。
- **Steam 21-DLC 消费链**：`L_009C9674` 从 `.rdata` 表 `0x00A03A40` 读取 `(edi=Steam AppID 349930..349941, esi=res_id)` 驱动槽 6/7；`kDw8DlcFallbackTable` 仅覆盖 `12/21`；`:521` 误写 `rid` 至 `p_appid`；`g_dyn_dlc_scanned` 首次永久锁存；`g_dlc_logged_mask` 32 位漏 `316869`（磁盘仅存 `316869E.bin`，须实测简中模式加载）；`steam_guest_readable` 每次调用新建 `pipe()`。个人版目标以**游戏内全部 21 个 DLC 资产可见可用**为第一准绳并补齐热扫失效接口。

---

## 第 4 章：图形渲染（`16:10 Vert+` + D3D9 `+0x1C` + 着色器/PSO `pipelineCacheUUID` + Adreno 840 `Heap[2]`/`Type[9]` 分层预算）深度剖析

### 4.1 生产链接链路与核心特性状态核验

`android/app/src/main/cpp/CMakeLists.txt:125-130` 引入 `cmake/m3_sources.cmake:4-29`，生产库 **`libdw8recomp.so`** 编译 `ktgl_hook.cpp`、`vk_adreno_core.cpp`、`vk_adreno_ops.cpp`、`sm3_ir.cpp`、`sm3_spv_emit.cpp`；**`dxvk_backend.cpp` 仅作为桌面 L1 确定性 `SSIM` Oracle（`DW8_ENABLE_DXVK_NATIVE`）保留**。

| 图形子特性 | 真实状态 | 核心根因与实证细节 | 对应差距 |
| :--- | :---: | :--- | :--- |
| **`16:10` 宽高比修正** | **默认关且方向错误** | `ktgl_hook.cpp:59,357` 默认 `0`；`:120,625` 乘 `m[0] *= 1.11345` 实为 **`Hor-` 裁视野**，且 `is_d3d9_persp_16x9`（`:131-180`）拒收预乘 `ViewProj`/`WVP` 与 `UNKNOWN` pass，`:665-673` PS 零 `InvViewProj` 修补 | `GAP-P1-05` |
| **HexDOF 替换** | 默认禁用 | `ktgl_hook.cpp:60,358` 默认 `0`；粗粒度 pass 标志误劫持 HDR Tone-Mapping | `GAP-P2-01` |
| **LOD 弹现解锁** | 参数死置 | `ktgl_hook.cpp:63,360` 解析 `lod_scale=1.65f` 后零引用（个人版默认关，抽屉可选） | `GAP-P2-02` |
| **`Heap[2]` Tile Memory (`14.24 MiB`)** | **假接线 / 标志位错** | `vk_adreno_core.cpp:1258` 查 `0x40`（`vk_adreno_internal.h:36`）而非堆标志 `0x8`（`Type[10]` 为 `0x11`），`mem_type_tile_qcom == -1`；`vkCmdBindTileMemoryQCOM` 0 调用；`3040×1904` 单 RT 对齐 `22.40 MiB` 超上限 | `GAP-P1-01` |
| **`VK_KHR_dynamic_rendering_local_read`** | **遥测假完成** | 零 `RENDERING_LOCAL_READ_KHR` / `SetRenderingAttachmentLocationsKHR` / `InputAttachmentIndicesKHR` | `GAP-P1-03` |
| **`VK_EXT_fragment_density_map` (`32×32`)** | **遥测假完成** | 零 `FeaturesEXT`、零 `AttachmentInfoEXT` 链入 | `GAP-P1-02` |
| **异步 DMA 队列 `QF[1]`** | **同步阻塞** | `vk_adreno_ops.cpp:2998,3187,3335` 提交后立即 `vkWaitSemaphores`；回退路径漏 QFOT acquire | `GAP-P1-04` |
| **DRS + SGSR2 超分** | **P0 损坏** | 挂错 `scene_depth.view`（VUID）；`get_or_build_sgsr2_pso`（`vk_adreno_ops.cpp:1017-1029`）留 `key.rt_count=0` 而 `build_fs_sgsr2_upscale`（`sm3_spv_emit.cpp:2704-2709`）声明 2 输出/3 采样器；`dummy_white_tex` + `0.85f` 混白；`composite_touched_this_frame`（`vk_adreno_internal.h:650`）未置位；`RC-03` 温控强开 | `GAP-P0-02` |
| **CAS 锐化 / 16× AF / Ultra** | **局部有效** | 1:1 路径 `CAS`（`0.25f`）、`16× AF`（`-0.35f` bias）、`DW8_ULTRA_QUALITY=1` 已生效；共享 `:1109` 深度挂接 bug | `GAP-P0-02` |

### 4.2 `d3d9_shim.c` 完整 `+0x1C` 字段碰撞清单（23 处全量核验，含 +12 行号校准）

| D3D9 对象类型 | `+0x1C` 实际用途 | 精确位置 / 状态（v2.1 源码实测行号） | 碰撞风险 |
| :--- | :--- | :--- | :--- |
| `IDirect3DTexture9` | `glyph_spr`（`-1` 或 `114..160`） | `d3d9_shim.c:765,1604,2767-2768,3191` | 源定义字段（`WP-A1` 迁出至侧表 `g_glyph_tags[4096]`） |
| **`IDirect3DVolumeTexture9`** | **`depth`（体积纹理深度）** | `d3d9_shim.c:1853,1866,1979,2021,2604` | **高危 P0 碰撞**：`depth ∈ [114..160]` 时被替换为 2D 按键图标 |
| `IDirect3DVolume9` | mip 调整后 `depth` | `d3d9_shim.c:1853,1866,1985` | 同源风险（须守卫 vtbl） |
| `IDirect3DCubeTexture9` | 未使用（`0xFFFFFFFFu`） | `alloc_d3d_res` `:746-767`（`:765`） | 避免复写 |
| `IDirect3DSurface9` | `parent` 客体 VA | `d3d9_shim.c:870,909,1368,1388,1512` | 隔离依赖 vtbl 校验 |
| `IDirect3DVertexBuffer9` / `IndexBuffer9` | 锁 `flags` | `d3d9_shim.c:2108,2126,2133` | 隔离依赖 vtbl 校验 |
| `IDirect3DStateBlock9` | `sb_idx + 1` | `d3d9_shim.c:2231,2276,3112,3154` | 隔离依赖 vtbl 校验 |

*(注：`dev_UpdateTexture` 实际位于 `d3d9_shim.c:2757-2781`，跨越两处 `+0x1C` 访问 `:2767-2768`，合计精确为 **23** 处。)*

### 4.3 着色器语料、`dw8spv` 与 `pso_manifest` 精确盘点（修正 `LINKDATA3` 双口径）

```mermaid
flowchart LR
    subgraph SRC["磁盘完整资产来源 (DW8_Canonical 25.37 GiB)"]
        L0["LINKDATA0.BIN<br/>(540 槽 / 371 非空)"]
        L1["LINKDATA1.BIN<br/>(14,529 槽 / 8,832 非空)"]
        L2["LINKDATA2.BIN<br/>(690 槽 / 686 非空)"]
        L3["LINKDATA3.BIN<br/>(25,068 总槽 [15759..40826]<br/>255 非空位于 [15759..31222])"]
        DPK["DW8_DLC_00..03.dpk<br/>(12,137 条 / 12.24 GB)"]
        EXE["Launch.exe (0 个有效 ps_3_0 头)"]
    end
    L0 -->|"806 shaders"| EXT["extract_dw8_shaders.py<br/>(仅 950 extracted)"]
    L1 -->|"144 shaders"| EXT
    L2 -.->|"4 条 ≥16MB 跳过"| SKIP["提取盲区<br/>(102 LINKDATA + 12,137 DPK)"]
    L3 -.->|"6 条 ≥16MB 跳过"| SKIP
    L0 -.->|"85 条 ≥16MB 跳过"| SKIP
    L1 -.->|"7 条 ≥16MB 跳过"| SKIP
    DPK -.->|"4 包全 >64MB 且无解析器"| SKIP
    EXT --> CLI["dw8_shader_lift_cli.cpp:486<br/>(opts{} 全零初始化)"]
    CLI --> SPV["shaders_v1.dw8spv (951 条)<br/>VS=354 PS=597 | cube=68 未保护<br/>options_hash32=0x0 (951/951)<br/>OpTypeFloat16=0"]
    SPV --> PSO["pso_manifest_0x8034A01F.dw8vk<br/>(29,988 B / 214 PSO)<br/>VS 71/354 (20.1%) | PS 111/597 (18.6%)<br/>缺 pipelineCacheUUID 校验"]
```

- **`build/extracted_shaders/manifest.json`**：精确 **`950`** 个着色器（`354 VS` + `596 PS`，`vs_3_0=330`、`ps_3_0=574`、`vs_2_0=24`、`ps_2_0=22`）；`LINKDATA0=806`、`LINKDATA1=144`、`LINKDATA2=0`、`LINKDATA3=0`、`DPK=0`。
- **提取盲区**：`max_entry_mb=16` 跳过 **`102`** 个 `LINKDATA` 大条目（`BIN0=85, BIN1=7, BIN2=4, BIN3=6`）；`64 MiB` 限制跳过全部 **`4`** 个 `DW8DPK01` 包（`12,137` 条目）。
- **`shaders_v1.dw8spv`**（`15.35 MB`）：`951` 条目（`VS=354, PS=597`, `cube_samplers=68`, `OpTypeFloat16=0`, **`options_hash32=0x0` 占 951/951**）。
- **`pso_manifest_0x8034A01F.dw8vk`**（`29,988 B`；旧 `pso_manifest_0x06803003.dw8vk` **已确认从 `dw8-recomp/` 清除**）：`214` 个扁平 `64 B` `PsoKey`（`VS 71/354 = 20.1%`, `PS 111/597 = 18.6%`, `0` depth-only shadow, `0` 3/4-RT MRT），**`283 VS (79.9%)` 与 `486 PS (81.4%)` 零 PSO 覆盖**。

### 4.4 Adreno 840 `Heap[2]` (`14.24 MiB` = `14,929,920 B`) 逐附件精确预算与 TBDR 分层绑定表

> [!WARNING]
> **纠偏说明（`ERR-04`）**：绝不可假设整套 G-Buffer MRT 能同时塞入 `Heap[2]`。以下为精确未压缩原始字节数与 Y700 驱动对齐实测参考：

| 分辨率档位 | 单张 `RGBA8` / `B10G11R11F` / `D24S8`（4 B/px） | 单张 `RGBA16F`（8 B/px） | 典型 3-RT G-Buffer + `D24S8` 合计 | 能否全塞进 `Heap[2]` (`14.24 MiB`) |
| :--- | :---: | :---: | :---: | :---: |
| **`1520×952`（DRS 甜点档）** | `5,788,160 B` (**`5.52 MiB`**) | `11,576,320 B` (**`11.04 MiB`**) | `22.08–27.60 MiB`（对齐后更高） | **否**（最多仅容 `1–2` 张 4B/px 附件） |
| **`1920×1200`（实机 probe 参考）** | `9,216,000 B`（`fmt=58` 驱动实测 `mr=9,256,960 B`, `tile_sz=9,338,880 B` = **`62.55%` Heap[2]**） | `18,432,000 B`（`17.58 MiB`） | `35.16–43.95 MiB` | **否**（仅容 **1 张**瞬态 GBR0） |
| **`3040×1904`（原生档）** | `23,152,640 B`（`22.08 MiB`；驱动对齐 **`mr=23,490,560 B = 22.40 MiB`**） | `46,305,280 B`（`44.16 MiB`） | `88.32–110.40 MiB` | **否**（单张即超 `1.57×`） |

**强制分层绑定规则（Phase E 实施）**：
1. **`Type[10]`（`Heap[2]`, `14.24 MiB`）**：严格遵守 `mr2.memoryTypeBits` 含 `Type[10]` 且禁止 `MUTABLE_FORMAT_BIT`，优先分配给 **DRS 分辨率（`<= 1920×1200`）下最高带宽的 1 张瞬态颜色 RT**（或留作 `VK_QCOM_tile_shading` 片上光照缓冲）。
2. **`Type[9]`（`Heap[0]`, `LAZILY_ALLOCATED`）**：承接其余瞬态 G-Buffer RT 与 `D24_UNORM_S8_UINT`（4 B/px，避免 8 B/px `D32S8`），全部配置 `STORE_OP_DONT_CARE` / `NONE` + `LOCAL_READ` 单通道融合，仅最终光照合成输出至 `Type[0]` `DEVICE_LOCAL`。

### 4.5 ZUI OTA 安全的 PSO / SPIR-V 多维缓存指纹与“边玩边攒”机制

Y700 驱动不可独立更新（仅随 ZUI 系统 OTA 变更），因此 `.dw8spv` 与 `.cache` 缓存头必须联合校验以下 **6 维指纹**：
`{vendorID=0x5143, deviceID=0x44050A31, driverVersion, pipelineCacheUUID[16], options_hash32, schema_version}`。
- 任一字段失配（例如 ZUI 升级更新了 Adreno 驱动 `pipelineCacheUUID`）：**绝不直接加载旧驱动二进制 `.cache`**（防崩溃或花屏），但**保留与驱动无关的 `.dw8vk` 配方清单**，自动启动 Oryon 8 核并行临时 `VkPipelineCache` 后台重编译（目标 `< 3.0 s`）并经五步原子写落盘。
- 游玩与机器人测试期间，每遭遇新 PSO 均异步追加记录到用户目录 `user_learned.dw8vk`，定期合并回预热配方库。

---

## 第 5 章：音频、FMV 视频、输入/图元（`GameSir X5 Lite` + 双震动域）与 Android 16 系统深度剖析

### 5.1 音频子系统（FAudio + SDL2 AAudio + Dolby Atmos `dap`）
- **防暴鸣与音频焦点（`GAP-P0-04`）**：`android/app/src/` 零 `AudioFocusRequest` 与 `ACTION_AUDIO_BECOMING_NOISY`。接入复合 `g_pause_reasons` 位掩码与 `15 ms` **`-12 dB`** 余弦闪避（不破坏用户手动暂停状态），拔耳机/断蓝牙立即静音停播并弹出恢复横幅。
- **Atmos `dap` 余量与 FastMixer 量子（`GAP-P1-22`）**：现 `ceiling=0.985f`（`-0.13 dBFS`）无前瞻，升级为 **`1.5 ms`（72 帧）环形前瞻 + 4× 多相 FIR（NEON）真峰值限幅，`ceiling = -1.0 dBTP`（`0.8913f`）**；生产构建默认 `SDL_AUDIO_SAMPLES=192`（匹配 TB323FU `AudioOut_D` 4 ms / 48 kHz FastMixer）；动态登记已打开 `SDL_AudioDeviceID` 废除 `dev_id <= 16` 上限；`#ifdef DEBUG_AAUDIO` 包裹 `SDL_aaudio.c:384` `LOGI` 消灭 ~250 行/s 刷屏。
- **XAPO 与 KOVS（`GAP-P2-11`）**：静态缓存 `GetRegistrationProperties` 的 `1060 B` 分配消除泄漏；补轻量 NEON Freeverb 兜底；离线工具校验 110 个 `B*.bin` 无缝循环点。

### 5.2 FMV 视频子系统（FFmpeg + DirectShow Shim）
- **色彩矩阵、比例与 HD 资产（`GAP-P1-23`）**：`dshow_shim.c:1179-1181` 缺失 `sws_setColorspaceDetails()`，`h >= 720`（全部 47 个 `H*.bin` HD FMV）误按 BT.601 有限范围转换。补全精确 BT.601/709 矩阵（门禁 **`ΔE2000 < 2.0`**）与 16:9→16:10 等比黑边；Phase E 可选升级 GPU 原生 YUV 直传（`VK_KHR_sampler_ycbcr_conversion`）+ `Catmull-Rom`（`VK_QCOM_filter_cubic_weights`）+ 三角 PDF IGN 去色带，省 ~4× CPU 带宽。
- **`mseek_SetRate` 与 `MovieMode`（`GAP-P2-12`）**：无环境变量时回退读 `dw8_config.ini` 的 `MovieMode`（0/1/2）；`mseek_SetRate` 补调 `graph_reset_clock_anchor_locked(g)`。

### 5.3 全模态输入、`GameSir X5 Lite` 图元与双域振感分离
- **静态触控、22px 圆角与双死区（`GAP-P1-24`）**：`TouchControlConfig.kt` 静态 14 键无场景切换与跳过键；未调 `WindowInsets.getRoundedCorner()` 避让 **`22 px` 圆角**；`TouchOverlayView.kt:349`（`0.04`）+ `sdl_input_backend.c:1287`（`0.08` 圆转方）叠加成 `~0.12` 有效死区。须做场景 morphing + 6 扇区护卫轮盘 + 四角 `>=22px` 内缩 + 触控源直通单层死区。
- **主手柄与图元统一（`GAP-P1-25`）**：锁定自持 **`GameSir X5 Lite`（`VID:PID = 0x3537:0x1116`）**（支持 Android HID / Switch / G-Touch 探测、霍尔摇杆、薄膜数字扳机与模拟变体、`M+A` 2 秒 ABXY 互换），统一 `dispatch.c` 与 `y700_glyphs.c` 到 `{TOUCH, XBOX, DUALSENSE, GAMESIR_X5L, ORIG}` 单一真值表，并补读 `0x00AAFA60`、`0x00ABBA78`。
- **双域震动分离（`GAP-P1-26`）**：为 `dw8_rumble_event_t` 增 `pad_idx` 与 `preset_id` 全链透传；**严格区分振动域**：外接手柄振动路由至 **`InputDevice.getVibratorManager()`**，机身内置 **`aw-haptic-hv`** 线性马达路由至系统 **`VibratorManager`**（`VibrationEffect.Composition` 7 类战斗波形；无外设震动时回退机身）。另拆分 `trig_z = lt - rt` 为独立双模拟轴（`GAP-P2-13`）。

### 5.4 Android 16 生命周期、大屏游戏豁免、显示刷新率双路径与固定个人签名
- **大屏游戏豁免（`GAP-P0-08`）**：`TB323FU` 横屏最短边 `≈ 747dp >= 600dp`，在 `targetSdk=36`（Android 16）下仅设已弃用的 `android:isGame="true"` **无效**，系统会忽略 `sensorLandscape` 与 `resizeableActivity="false"`。必须在 `<application>` 显式补充 **`android:appCategory="game"`**，并在 `<activity>` 显式写 `android:resizeableActivity="false"` 与 `sensorLandscape`。
- **`nativeSetSurface` 引用计数租约（`GAP-P0-03`）**：废弃 `wait_for(15ms)` 后强行 `ANativeWindow_release(old_win)` 的危险逻辑，引入 `surface_gen`/`surface_win_lease` + 延迟释放队列 + 有界 UI 等待，彻底杜绝切后台/锁屏 UAF 闪退。
- **TB323FU 面板刷新率双路径（`GAP-P1-12`）**：修正 `jni_bridge.cpp:684` `prefer_pe` 死开关；依据 `MANIFEST_EXTRA.md` 实测显示模式表：
  - **Eco 档**：通过 `ANativeWindow_setFrameRate(60.0f)` / 请求 `preferredDisplayModeId=5`（原生 **`60.00 Hz`**），减少一半显示链路扫描功耗。
  - **Balanced / Bypass 档**：运行于 `modeId=1`（**`120.00 Hz`**）配合 `VK_GOOGLE_display_timing` 精确 `2:1` 偶数刷新边沿锁帧（Phase D 与 `SwappyVk` 做真机功耗/抖动 A/B 对比）。
- **永久固定个人签名（`GAP-P2-14`）**：统一版本号 `1.0.0-y700`（现 `build_apk.sh:404`=`1.0.0-y700` vs `build.gradle.kts:20`=`0.3.0-y700`），**强制使用唯一永久保存的 `~/.dw8_y700_personal.jks`**（`build_apk.sh:515-528` 与 `build.gradle.kts:54-68` 目前仍静默回退 `debug.keystore`，必须改为缺失即硬报错，并在签名后执行 `$APKSIGNER verify --verbose --print-certs "$OUT_APK"` 校验固定 SHA-256 摘要），移除 `build_ffmpeg_arm64.sh:95` `--cpu=armv8.2-a`，修正 `build_apk.sh:69-72` 仍默认指向 `DW8_RP6_Test/DW8` 的 `DW8_GAME_DIR` 为 `DW8_Canonical`。

---
