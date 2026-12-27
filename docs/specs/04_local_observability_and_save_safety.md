# 专项细则 04：本地全链路可观测性、崩溃符号化与个人数据安全架构（原总方案第 6 章）

> 返回总控索引：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md) ｜ 玩家总进度看板：[PROGRESS_ROADMAP.md](../PROGRESS_ROADMAP.md)

---

## 第 6 章：本地全链路可观测性、符号化崩溃取证与个人数据绝对安全架构（`GAP-P0-09` 专章）

> [!IMPORTANT]
> **设计原则**：个人独享工程不搭建云端崩溃收集后台，**100% 在本机（平板存储 + WSL2 宿主机）实现上线级诊断取证闭环**。即使进程遭遇 `SIGSEGV`、`SIGABRT`、`ANR`、系统 `LMK` 强杀或 `VK_ERROR_DEVICE_LOST`，也能在几秒内通过符号化工具精准还原至 **具体的客体反编译函数 `L_00XXXXXX`、`dw8_chunk_*.c:line` 与原始 x86 指令地址**。

### 6.1 原生信号崩溃捕获器（`runtime/debug/dw8_crash_handler.h/.c`）与 `-ffixed-x28` ABI 铁律

> [!CAUTION]
> **`-ffixed-x28` ABI 致命冲突与 SEH 不可重入约束（v2.2 源码级核验与门禁定版）**
> - 现构建体系：`android/app/src/main/cpp/CMakeLists.txt:57,190` 对 `dw8_runtime` 启用 `-ffixed-x28`，且 `cmake/m1_sources.cmake:10` 将 **`DW8_USE_FIXED_X28=1`** 加入 **`PUBLIC` `DW8_MOD_COMPILE_DEFS`**（`CMakeLists.txt:182`），传播至 `dw8recomp`；`build_apk.sh:87,182` 亦将 `-ffixed-x28 -DDW8_USE_FIXED_X28=1` 嵌入 `ISA_FLAGS`。
> - **异步信号风险**：当 `SIGSEGV`/`SIGBUS`/`SIGILL`/`SIGFPE`/`SIGABRT`/`SIGRTMIN+2` 在 `libc.so`、`vulkan.adreno.so`、`libSDL2.so`、ART 或 `jni_bridge.cpp` 中触发时，**`x28` 并非 `g_dw8_mem_base`**（持有任意宿主状态）！
> - **SEH 互调死锁风险**（`runtime/win32/seh_unwinder.c:28-31,88-107,110-120,295-301`）：`dw8_seh_is_valid_handler()` 持有 `pthread_mutex_lock(&g_safeseh_lock)`（非异步信号安全，可死锁）；`dw8_seh_raise_exception()` 调用 `fprintf()`/`dispatch()` 并修改客体栈；且 `dw8_seh_push_frame()` 全仓 **`0` 调用**（`g_tls_seh_top` 恒 `NULL`）。

- **全仓 `-ffixed-x28` 编译隔离与 `check_x28_abi.py` 静态门禁**：
  1. `cmake/m1_sources.cmake:10` 将 `DW8_USE_FIXED_X28=1` 降为 `dw8_runtime` **`PRIVATE`**；`build_apk.sh:87,182` 拆分为正交的 `ISA_BASE_FLAGS` 与 `ISA_X28_FLAGS`（`run_arm64_qemu_test.sh` 同步拆分）。
  2. `runtime/debug/dw8_crash_handler.c` 与 `dw8_ring_log.c`（以及 `jni_bridge.cpp`）**必须归入 `dw8recomp`（严禁归入 `dw8_runtime`）**，仅用 `ISA_BASE_FLAGS`（**不带 `-ffixed-x28`**）编译，文件顶部显式加 **`#ifdef DW8_USE_FIXED_X28 #error "Must compile without -ffixed-x28" #endif`** 守卫；`dw8_crash_handler.c` 强制加 **`-Wframe-larger-than=4096`**。
  3. 新增 **`tools/android/check_x28_abi.py`**：以 `llvm-objdump -d` 静态断言 `dw8_runtime` / `libdw8_lifted_arm64.a` 除 `dispatch.c` 跳板白名单外零越权写 `x28`，且 `dw8recomp` 无 `x28` 目标零引用 `dw8_x28_base`。
  4. 信号上下文内**严禁触碰 `dw8_x28_base` / `DW8_PTR()` / `rd32()` / `wr32()`**；被中断时的 `x28` 仅从 **`((ucontext_t*)uctx)->uc_mcontext.regs[28]`** 读取，并与普通原子全局 `g_dw8_mem_base` 比对用于分诊（输出 `x28_is_guest_base=0|1`）。
  5. 通过异步信号安全的 **`_Thread_local` relaxed atomic 指针**追踪当前线程活跃客体 `CPU*`；校验 `si_addr`（HWASan 下先去高位 TBI 标签）是否落于 `[untag(g_dw8_mem_base), untag(g_dw8_mem_base) + DW8_HEAP_END)`。
  6. **线程启动时预先捕获栈边界**（严禁在信号处理器内调用 `pthread_getattr_np`）后再做 FP 链回溯。
- **信号覆盖、`sigaltstack` 分层与链式交还协议**：使用 `sigaction`（`SA_SIGINFO | SA_ONSTACK`，严禁使用 `signal()`）捕获 `SIGSEGV`、`SIGBUS`、`SIGILL`、`SIGFPE`、`SIGABRT`、`SIGTRAP` 与运行时 `dw8_watchdog_signum()`（`SIGRTMIN+2`）。**自有线程**安装 `64 KiB` `sigaltstack`；**第三方线程**（AAudio/FFmpeg/Adreno/ART/Binder）**严禁覆写栈，安全复用 Bionic 默认 `sigaltstack`**（依赖 `-Wframe-larger-than=4096`）。保存旧处理器至 `g_old_act[NSIG]`，无锁转储后严格按 **`old_act[sig]` 链式调用（兼容 ART `libsigchain`/HWASan）或 `SIG_DFL + syscall(SYS_tgkill, pid, tid, sig)`** 交还 `tombstoned`。**Phase A 严禁在信号处理器内直接调用 `dw8_seh_raise_exception()`**（延至 Phase C `GAP-P1-18`）。
- **纯异步信号安全转储**：启动时预打开崩溃报告 FD 与预分配静态缓冲，信号处理器内**仅使用 async-signal-safe 函数**（`write()` / 手写十六进制格式化，零 `malloc` / `printf` / 锁），一次性落盘：
  1. `build-id`（ELF `NT_GNU_BUILD_ID`）、信号编号/code、`si_addr` 故障地址、`x28_is_guest_base=0|1`、`telemetry_source`、线程名与 TID；
  2. 主机寄存器（ARM64 `x0..x30/sp/pc/pstate` 或 x86_64 寄存器）；
  3. 基于 `-fno-omit-frame-pointer` 的主机栈回溯（以预捕获栈边界校验）—— **因静态重编译中 `L_xxx` 函数之间为原生直调，主机调用栈本身就是完整的客体调用链**；
  4. 当前线程绑定的客体 `CPU*` 快照（`eax..edi/esp/ebp/eip/eflags` 与 x87 栈顶）；
  5. 游戏上下文快照：当前帧号、`world_mgr`/`collision_mgr`、最近 **32 个** 打开的 VFS 文件/LINKDATA ID、最近 **64 次** D3D9/Vulkan 关键调用环形缓冲。
- **双端可测与 ARM64 用户态验证**：同时编译进宿主机 `dw8_host_y700` 与 Android `libdw8recomp.so`，统一测试参数为 **`--inject-crash=segv|abrt|hang|x28_poison`（兼容 `abort` 别名）**；除宿主机自动化外，新增 **`M1.6.4b` ARM64 `qemu-aarch64` 三组用户态验证**（`-ffixed-x28` 客体 `SIGSEGV` → `x28_is_guest_base=1`；宿主 `x28_poison` → `x28_is_guest_base=0` 无二次崩溃；BOLT 热/`.cold` PC 端到端符号化还原）。

### 6.2 Kotlin 进程退出取证（`ApplicationExitInfo`）与 Java 异常兜底

- **上次退出原因取证（API 30 守卫与去重）**：因 `minSdk=29`，`MainActivity.onCreate()` 内全部 `ApplicationExitInfo` 调用**必须包裹在 `if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R)` 守卫内**，查询 `ActivityManager.getHistoricalProcessExitReasons(packageName, 0, 5)`，精确区分 `REASON_CRASH_NATIVE`、`REASON_ANR`、**`REASON_LOW_MEMORY`（LMK 查杀 —— 原生信号处理器无法捕获）**、`REASON_CRASH` 与 `REASON_USER_REQUESTED`。持久化 **`last_handled_exit_ts`** 去重，仅处理新退出事件防止冷启动重复弹窗。API 31+ 二进制 Protobuf `traceInputStream` 原样流式转存至 `files/diagnostics/exit_<ts>.pb`（文本异常存 `exit_<ts>.txt`），并在启动界面弹出非阻塞提示条：“上次异常退出（原因：`X`），一键导出诊断包”。
- **Java/Kotlin 兜底**：注册 `Thread.setDefaultUncaughtExceptionHandler` 同步写入堆栈与设备指纹后再交还系统默认处理器。

### 6.3 卡死看门狗（`DW8_Watchdog`）、异步 `>50 ms` 卡顿取证与 Pass 边界 GPU 面包屑

1. **原生与 UI 双看门狗（运行时 `SIGRTMIN+2` + 7 类豁免位）**：
   - `DW8_Watchdog` 线程每 `250 ms` 轮询 `DW8_Main` / `DW8_Render` / `DW8_VkEnc` 原子心跳；任一线程停滞 **`> 2,000 ms`** 且有效豁免位掩码为 `0` 时，经运行时 **`dw8_watchdog_signum()`（取 `SIGRTMIN + 2` 并校验 `<= SIGRTMAX`）** 向卡死线程无锁采集原生栈并落盘 `hang_<ts>.txt`。完整 **7 类豁免位掩码**：`PAUSED`、`SURFACE_LOST`、`VFS_EXTRACT`、`PSO_PREWARM`（硬上限 `<= 60 s`）、`FMV_PLAYING`、`SAVE_IO`（硬上限 `<= 10 s`）、`DRS_RESIZE`（硬上限 `<= 5 s`）。
   - Kotlin 侧部署轻量 `Looper` 主线程 `2,500 ms` 监测，捕获 UI 线程阻塞。
2. **异步 `>50 ms` 卡顿帧自动取证（`hitches.jsonl`）**：严禁渲染线程同步写盘！渲染线程在 `dt_ms > 50.0f` 时无锁写入 `dw8_hitch_event_t[256]` 环形缓冲，由后台线程每 **`250 ms`** 批量刷盘 JSON 行：`{ts_ns, frame, dt_ms, world_va, col_va, fdraws, pso_misses_delta, vfs_bytes_delta, drs_level, gpu_temp_mc, bat_temp_mc, telemetry_source}`（遥测源不可用时温度字段**写 `-1`，严禁假 `0`**）。
3. **纯 Vulkan 1.0 Pass 边界 GPU 面包屑（`VK_ERROR_DEVICE_LOST`）**：分配 **`64 KiB`（`4096 × 16 B`）** `HOST_VISIBLE | HOST_COHERENT` 环形缓冲。**严禁在 Render Pass 内或 Draw 批内调用 `vkCmdFillBuffer`**（违反 `VUID-vkCmdFillBuffer-renderpass` 且打断 Adreno TBDR tiling）—— **仅在 `vkCmdBeginRendering` 前与 `vkCmdEndRendering` 后（`b.rendering_active == 0`）** 写入 16 B 槽位 `{frame_stage, pass_rt_mask, last_vs_hash32, last_ps_hash32_or_draws}`，并设分级开关 **`DW8_VK_BREADCRUMBS=0/1/2`**（`=0` 关闭；`=1` 默认仅 Pass 边界轻量写入；`=2` 叠加 CPU 侧无锁 `dw8_vk_cpu_draw_ring[256]`）。**严禁使用 `VK_AMD_buffer_marker`**（`y700_sim.c:20-203` 183 白名单内 `0` 条）。**`VK_EXT_device_fault`**（`y700_sim.c:41`、`vk_adreno_core.cpp:68`）加入 `candidate_exts` 按能力探测启用。同时，`dw8_telemetry.c` sysfs `EACCES` 诚实降级（`telemetry_source = {SIM, SYSFS, ANDROID_API, DEGRADED}` + 基础 `BatteryManager` 温度/供电推送）在 Phase A `WP-A6` 先行落地。

### 6.4 防强杀 `8 MiB` `mmap(MAP_SHARED)` 持久化环形日志（20 B 帧头 + 截断容错）

- 启动时创建 `files/diagnostics/dw8_ring.log` 并 `ftruncate` 为 **`8 MiB`**，`mmap(PROT_READ|PROT_WRITE, MAP_SHARED)` 映射。
- 头部（64 B）维护原子游标 `write_off` 与圈数 `wrap_gen`；**每条记录固定 20 B 紧凑帧头** `{rec_len, state_flag(0=RESERVED/1=COMMITTED), seq_no, ts_mono_ns, payload_crc32c}`，两阶段无锁提交（先 CAS 预留标 `0`，写完校验和后 `RELEASE` 标 `1`）。**即使遭遇 `kill -9` 或 LMK 强杀，已提交页仍留在内核页缓存不丢失**；解析器遇 `state_flag==0` 或 CRC32C 失败的半截记录时安全跳过并标记 **`[truncated_record]`**。

### 6.5 BOLT 符号自动归档与主机→客体 x86 指令级符号化工具（`tools/debug/symbolize_crash.py`）

- **构建参数锁死（当前均缺失，Phase A 必加）**：
  - 链接阶段强制添加 **`-Wl,--build-id=sha1`**：补入 `CMakeLists.txt:234` 与 `build_apk.sh:286`（`CMAKE_SHARED_LINKER_FLAGS`）；
  - 编译阶段显式锁定 **`-gdwarf-4 -gline-tables-only -fno-omit-frame-pointer`**（避免 NDK 28 默认 DWARF5 导致 BOLT 兼容风险）：补入 `build_android_arm64.sh:34`（`ARCH_FLAGS`）、`CMakeLists.txt:185`（`dw8_runtime`）、`CMakeLists.txt:225`（`dw8recomp`）与 `build_apk.sh:87`（`ISA_BASE_FLAGS`；`217 MB` chunk 未剥离归档预算 `+80..+180 MB`，APK 发布 `.so` 正常 `$STRIP_BIN --strip-unneeded`，调试信息零膨胀）；
  - **`llvm-bolt` 行表保真参数与匹配率门禁**：`build_apk.sh:320-328` 必须显式补加 **`--update-debug-sections`** 并校验 profile 匹配率；**`M1.8.2` 强制跑一次 `DW8_REGEN_PGO=1`** 重采 `profdata`/`fdata`。
- **自动归档与一致性门禁（`build_apk.sh:470` `$STRIP_BIN --strip-unneeded` 前执行）**：写入 `build/symbols/<build-id>/`：
  - `libdw8recomp.so.bolt.unstripped`、`libdw8recomp.so.prebolt`、`dw8_recomp.fdata`、`bolt.log`；
  - `meta.json`（Git commit、脏文件计数、NDK 版本、`.dw8spv`/`.dw8vk`/`.profdata` SHA-256、profile 匹配率、编译选项）；
  - **构建期硬门禁 1（`NT_GNU_BUILD_ID` 一致性）**：执行 **`llvm-readelf -n`** 断言 `.prebolt → .bolt → stripped $ABI_DIR/libdw8recomp.so` 三者 `build-id` 完全一致；
  - **构建期硬门禁 2（符号化冒烟）**：对 `libdw8recomp.so.bolt.unstripped` 中 **1 个热符号 + 1 个 `.cold` 冷代码片段符号** 实跑 `llvm-symbolizer` 断言返回有效 `file:line`。
- **符号化还原脚本（`tools/debug/symbolize_crash.py`）**：
  1. 同时支持文本 `crash_<ts>.txt` / `hang_<ts>.txt` 与 **API 31+ 二进制 Protobuf `exit_<ts>.pb` Tombstone**（内置**零依赖纯 Python Protobuf wire-format 解析器**），按 `build-id` 自动定位 `libdw8recomp.so.bolt.unstripped`；
  2. 批量调用 `llvm-symbolizer --inlines --demangle`（兼容 `.cold` 地址区间），**剥离 `*.cold.*` 后缀**还原 `L_00XXXXXX` 与 `dw8_chunk_*.c:line`；
  3. 回查 `dw8_chunk_*.c` 行号上方最近的 `/* 0x00XXXXXX */` 客体 x86 地址与已知 KTGL 符号字典；对 `dw8_ring.log` 严格执行 20 B 帧头 CRC32C 容错跳过 `[truncated_record]`。

### 6.6 一键导出诊断包、局内「标记问题」与 `build_apk.sh --variant debug-repro` HWASan 变体

- **一键导出诊断包**：在**启动器设置页**、**异常退出恢复条**、**局内侧滑快捷抽屉**三处均提供「导出诊断包」按钮，后台异步打包至 `/sdcard/Download/DW8_Diag_<ts>_<buildid>.zip`，内含：崩溃/卡死转储、`dw8_ring.log`、`ApplicationExitInfo`/`.pb` trace、`hitches.jsonl`、遥测 CSV 与 `telemetry_source`、`dw8_config.ini`、驱动指纹与 `pipelineCacheUUID`、构建 `build-id`、最后一帧 PNG 及可选 `save.dat`。
- **局内「标记问题」快捷键**：抽屉按钮或手柄组合键（如 `Select + R3`）触发零感快照：立即保存当前截图 PNG + 最近 30 秒日志切片 + 当前客体状态/绑定 shader 哈希至 `files/diagnostics/marks/`。
- **唯一权威出包流水线与 `debug-repro` 独立复现变体**：锁定 **`tools/android/build_apk.sh` 为唯一权威 APK 打包流水线**（`build.gradle.kts` 仅作 IDE 索引同步）。新增 **`build_apk.sh --variant debug-repro`**：关 BOLT、编译期开 **`-fsanitize=hwaddress -fno-omit-frame-pointer -O1 -gdwarf-4 -gline-tables-only`**（利用 ARM64 TBI，32-bit 客体 VA 零扩展不触碰 `[63:56]` 标签位；崩溃处理器比对 `si_addr` 前统一去标签）、注入 `android:debuggable="true"`、打包 `libclang_rt.hwasan-aarch64-android.so` 与 `wrap.sh`（权限 `0755`）。**Phase A 仅校验打包与符号完整性；HWASan 真机实跑留待 `Gate-HW0`**。

### 6.7 个人单机存档与更新绝对安全双保险

1. **永久固定个人签名证书与 `Gate-HW0` 迁移防丢档**：新增仓内 **`tools/android/init_personal_keystore.sh`** 与 **`tools/android/expected_signing_cert_sha256.txt`**，引导一次性生成 `~/.dw8_y700_personal.jks` 并锚定公开证书指纹。`build_apk.sh` 强制读取 `DW8_KEYSTORE_PATH`，缺失或 `apksigner` 指纹不匹配立即报错退出，**绝不允许回退 `debug.keystore`**。若 `Gate-HW0` 真机已装旧 `debug.keystore` 包（因 `allowBackup="false"`），**严禁直接卸载**，必须先经 SAF 导出存档并核验 SHA-256（留存 PC 副本）后再卸载重装恢复。
2. **外部存储 10 槽滚动存档时光机**：每次 `save.dat` / `inputmap*.dat` / `dw8_achievements.ini` 原子落盘后，经 **`SaveBackupManager.kt`** 异步镜像至 **`/sdcard/DW8_Backups/saves/<slot_ts>/`**（复合 **SHA-256 去重**、局内自动存档 **`60 s` 去抖** / 暂停退游手动立即刷盘、常规 `10` 槽 + **`daily_snapshots <= 7` 天（总 `<= 17` 槽）**、**`nativeIsGameRunning()==true` 硬锁禁回滚** + 自动拍 **`pre_rollback`** 快照；无全盘权限时降级 **`getExternalFilesDir("backups/saves")`** 并常驻黄条告警）。

---

