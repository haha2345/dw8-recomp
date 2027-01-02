---
name: pull-blackbox
description: >-
  Use this skill whenever the user reports a game/runtime issue on Lenovo Legion Y700 Gen 5
  (TB323FU) or host tests—such as a crash, freeze, hang, hitch/stutter, visual artifact,
  audio desync, or an in-game L3+R3 BugBundle capture. Pulls and normalizes DW8 blackbox
  artifacts (bug_<ts>/ BugBundle, crash/hang logs, 8 MiB RLG1 dw8_ring.log / ring_tail.bin,
  API 31+ exit_*.pb, hitches.jsonl), symbolizes to exact L_00XXXXXX / host file:line via
  tools/debug/symbolize_crash.py, and applies a minimal-radius fix with regression verification.
  Do NOT use for planning stages (use plan-phase) or executing planned batch checklists
  without an active failure (use exec-phase).
---

# `pull-blackbox` — 一键黑匣子 / `L3+R3` `BugBundle` 取证、符号化与最小半径修复（`dw8-recomp`）

## 适用场景（用户只需说人话）

用户说“刚在平板按 `L3+R3` 抓了个包 / 玩着卡死了 / 闪退了 / 突然掉帧 / 画面贴图不对 / 声音不同步”，立即按以下顺序自动采集、归一化与定位，**不要反问用户底层命令或让用户手工解包**。

## 第 1 步：自动判定现场并采集证据（含 `BugBundle` 与崩溃回退）

先将本次排障原始产物暂存至系统临时目录或会话外置 `scratch/blackbox_<ts>/`（**禁止**把临时诊断文件写进 `dw8-recomp/` 仓库污染工作区）。

### 分支 A：游戏内 `L3+R3` 一键 `BugBundle` 或诊断 ZIP（`TB323FU` 真机 `com.dw8recomp`）
1. **已有本地包或 ZIP 优先**：若用户给出本地目录或 `/sdcard/Download/DW8_Diag_*.zip`，直接读取其中的 `bug_<ts>/`（由 `runtime/debug/dw8_bug_bundle.c` 生成的 `user_note.json`、`ring_tail.bin`、`input_trace_10s.bin`、`cpu_threads_snapshot.json`、`checkpoint_mirror/`、可选 `frame_bisect/`）或 `crash_*.txt`、`hang_*.txt`、`exit_*.pb`、`dw8_ring.log`、`hitches.jsonl`。
2. **ADB 自动拉取**（优先使用系统 `PATH` 或 `ANDROID_HOME/platform-tools` 中的 `adb`，确认 `TB323FU` 在线后）：
   - 扫描并拉取应用诊断目录 `files/diagnostics/bug_*` 或 `/sdcard/DW8/diag/bug_*` 最新快照包；
   - 若为崩溃/卡死现场，一并拉取 `files/diagnostics/` 下的 `crash_*.txt`、`hang_*.txt`、`exit_*.pb`、`dw8_ring.log`、`hitches.jsonl`；
   - 若存在外置调度器 `aot_harness.py`，执行 `--ingest-bug <bug_dir> --out fault_slice.json` 自动完成四技能分诊路由与 `OpKill` 静态判定。
3. **黑匣子缺失时的自动回退采集**（例如系统静默强杀）：
   - `adb logcat -d -t 2500`（重点提取 `DW8JNI|DW8Vk|DW8Sched|DW8Telemetry|DW8Diag|AndroidRuntime|DEBUG|FATAL|tombstoned`）；
   - `adb shell dumpsys activity exit-info com.dw8recomp`；
   - `adb shell dumpsys meminfo com.dw8recomp` 与 `adb shell dumpsys thermalservice`；
   - 若画面仍停在异常帧，抓一张当前截屏：`adb exec-out screencap -p > screen.png`。

### 分支 B：WSL2 宿主机单测 / 冒烟现场
- 检查宿主机测试输出目录（如 `/tmp/dw8_*` 或 WSL2 构建工作区 `~/workspace/dw8-recomp/build/`）下的 `bug_<ts>/`、`crash_*.txt`、`hang_*.txt`、`dw8_ring.log`、`hitches.jsonl` 与 CTest 失败日志。

## 第 2 步：自动符号化还原到精确代码行

调用仓内零依赖符号化器 `tools/debug/symbolize_crash.py` 与 Pass 二分分析器 `tools/debug/analyze_pass_bisect.py`：
- 将提取到的 `crash_*.txt`、`hang_*.txt`、`exit_*.pb`、`dw8_ring.log` 或 `ring_tail.bin`（`RLG1` CRC32C 格式）交由 `python3 tools/debug/symbolize_crash.py` 解析；
- 按 `build-id` 匹配 `build/symbols/<build-id>/` 下的未剥离符号文件，还原：
  1. 访客函数 `L_00XXXXXX`、`generated/chunks/dw8_chunk_*.c:line` 与原始 x86 `EIP/ESP`；
  2. 宿主 C/C++（`runtime/`、`android/app/src/main/cpp/jni_bridge.cpp`）精确 `file:line`；
  3. 关键分诊指纹：`x28_is_guest_base=0|1`、`telemetry_source`、GPU Pass 面包屑与最近 VFS / D3D9 / Vulkan 轨迹。

## 第 3 步：说人话汇报根因 + 最小半径修复

1. **先说人话结论**：用 3 句话讲清楚「表面症状 → 真正元凶（精确到文件与行号）→ 打算怎么小范围修」。
2. **最小半径修复红线**：
   - 严禁手改 `generated/chunks/*.c`（访客逻辑缺陷只能改 `runtime/`、`tools/lift/` 或 `patches/` 钩子层）；
   - 严禁破坏 `DW8_Canonical` 与受保护存档目录（`/sdcard/DW8_Backups/saves/`、`/sdcard/DW8/dw8_save/`）；
   - 严禁为了压过报错而关掉看门狗、删掉响亮 `abort()` 断言或回退静默 `S_OK`。
3. **验证与收口**：
   - 为本次故障补一个最小复现单测或故障注入回归校验（确认修复前必拦截、修复后变绿）；
   - 跑通对应静态与双端门禁（Host 单测 / `symbolize_crash.py` / 真机 `VUID == 0`）；
   - 在 `dw8-recomp/` 本地 `git commit`（**绝不 `git push`**），并告知用户复验方式。
