---
name: pull-blackbox
description: >-
  Use this skill whenever the user casually reports a game/emulator issue such as a crash,
  freeze, hang, hitch/stutter, FPS drop, visual glitch, audio crackle, or shares a diagnostic
  ZIP from Lenovo Y700 or WSL2 sim. Automatically collects DW8 blackbox dumps (crash/hang
  logs, 8 MiB dw8_ring.log, API 31+ Protobuf exit_*.pb, hitches.jsonl, marks/ screenshots,
  or fallback logcat/dumpsys), symbolizes to exact L_00XXXXXX / dw8_chunk_*.c:line and host
  source lines via tools/debug/symbolize_crash.py, and applies a minimal-radius fix with a
  regression check.
  Do NOT use for planning phases (use plan-phase) or executing planned feature checklists
  without an active failure (use exec-phase).
---

# `pull-blackbox` — 一键黑匣子取证、符号化定位与最小半径修复（`dw8-recomp`）

## 适用场景（用户只需说人话）

用户说“玩着卡死了 / 闪退了 / 突然掉帧 / 画面发白花屏 / 声音爆音 / 刚在平板点了导出诊断包 / 仿真跑挂了”，立即按以下顺序自动采集与定位，**不要反问用户底层命令或让用户手工解包**。

## 第 1 步：自动判定现场并采集证据（含基础日志回退）

先将本次排障原始产物暂存至当前会话的 `scratch/blackbox_<ts>/`（**禁止**把临时诊断文件写进 `dw8-recomp/` 仓库污染工作区）。

### 分支 A：用户提供了诊断 ZIP 或已连接 Y700 真机（`com.dw8recomp`）
1. **已有 ZIP 优先**：若用户给出本地路径（或 `/sdcard/Download/DW8_Diag_*.zip`），直接解压检查其中的 `crash_*.txt`、`hang_*.txt`、`exit_*.pb` / `exit_*.txt`、`dw8_ring.log`、`hitches.jsonl`、`marks/*.png`、遥测 CSV 与 `dw8_config.ini`。
2. **ADB 自动探测**：优先检测系统 `PATH` 的 `adb`，未命中时自动使用工作区内置的 `d:\BaiduNetdiskDownload\wushuang7\DW8_RP6_Test\platform-tools\adb.exe`。
3. **黑匣子拉取**（`adb devices` 确认设备在线后）：
   - 拉取最新 `/sdcard/Download/DW8_Diag_*.zip`（若有）；
   - 拉取 `com.dw8recomp` 应用目录 `files/diagnostics/`（含 `crash_*.txt`、`hang_*.txt`、`exit_*.pb`、`dw8_ring.log`、`hitches.jsonl`、`marks/`）。
4. **黑匣子缺失时的自动回退采集**（例如旧包未触发或系统静默强杀）：
   - `adb logcat -d -t 2500`（重点提取 `DW8JNI|DW8Vk|DW8Sched|DW8Telemetry|DW8Diag|AndroidRuntime|DEBUG|FATAL|tombstoned`）；
   - `adb shell dumpsys activity exit-info com.dw8recomp`；
   - `adb shell dumpsys meminfo com.dw8recomp` 与 `adb shell dumpsys thermalservice`；
   - 若画面仍停在异常帧，抓一张当前截屏：`adb exec-out screencap -p > screen.png`。

### 分支 B：本地 WSL2 仿真现场（Phase A–C 常见）
- 自动巡检 `dw8-recomp/build/host_pc/y700_matrix_out/`（及 WSL2 `~/workspace/dw8-recomp/build/host_pc/y700_matrix_out/`）：
  - `phase_*_gate_verdict.json`、`matrix_summary.json`、`matrix_report.md`；
  - 失败分片的 `fast/`、`wave1_cold/<shard>/`、`wave2_warm/<shard>/` 日志与 `3040x1904` 截屏 PNG；
  - 宿主机生成的 `crash_*.txt`、`hang_*.txt`、`dw8_ring.log`、`hitches.jsonl`。

## 第 2 步：自动符号化还原到精确代码行

在 WSL2 `Ubuntu-24.04` 中调用仓内零依赖符号化器 `tools/debug/symbolize_crash.py`：
- 将提取到的 `crash_*.txt`、`hang_*.txt`、`exit_*.pb`（API 31+ 二进制 Tombstone）与 `dw8_ring.log`（支持 `SIGKILL` 截断容错）交由 `python3 ~/workspace/dw8-recomp/tools/debug/symbolize_crash.py` 解析；
- 自动按 `build-id` 匹配 `build/symbols/<build-id>/libdw8recomp.so.bolt.unstripped`（剥离 `*.cold.*` 后缀），还原：
  1. 客体函数 `L_00XXXXXX`、`generated/chunks/dw8_chunk_*.c:line` 与最近 `/* 0x00XXXXXX */` 原始 x86 地址；
  2. 宿主 C/C++（`runtime/`、`jni_bridge.cpp`）或 Kotlin 精确 `file:line`；
  3. 关键分诊指纹：`x28_is_guest_base=0|1`、`telemetry_source`、GPU Pass 面包屑（`DW8_VK_BREADCRUMBS`）、最近 32 个 VFS 文件与 64 次 D3D9/Vulkan 调用。
- 若存在截图（`marks/*.png`、截屏或仿真 PNG），直接用 `read_file` 肉眼检视确认视觉症状（黑屏、白爆、裁切、文字错乱等）。

## 第 3 步：说人话汇报根因 + 最小半径修复

1. **先说人话结论**：用 3 句话讲清楚「表面症状 → 真正元凶（精确到文件与行号）→ 打算怎么小范围修」。
2. **最小半径修复红线**：
   - 严禁手改 `generated/chunks/*.c`（客体逻辑缺陷只能改 `runtime/`、`tools/lift/` 或合法 hook 层）；
   - 严禁破坏 `DW8` / `DW8_Canonical` / 存档与 `/sdcard/DW8_Backups/saves/`；
   - 严禁为了压过报错而关掉看门狗、删掉断言或伪造遥测。
3. **验证与收口**：
   - 为本次故障补一个最小复现单测或回归校验（先确认修复前能抓到、修复后变绿）；
   - 跑通相关门禁（Host Sanitizer / Lavapipe VVL `VUID==0` / `symbolize_crash.py`）；
   - 在 `dw8-recomp/` 本地 `git commit`（**绝不 `git push`**），并告知用户怎么在仿真或平板上复验。
