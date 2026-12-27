---
name: exec-phase
description: >-
  Use this skill when the user asks to execute, implement, verify, or close out milestones
  from an approved phase checklist in dw8-recomp. Coordinates with native Orchestrator or
  model-tiered subagents (2-4 non-conflicting file sets, never high-tier idling), enforces
  single-writer live [x] checkoffs, WSL2/VVL/dzn gates, per-parent-milestone local git commits
  (never git push), and automatic PROGRESS_ROADMAP.md refreshes.
  Do NOT use for planning a new phase (use plan-phase), triaging ad-hoc player crashes or
  blackbox dumps (use pull-blackbox), or pure read-only codebase Q&A.
---

# `exec-phase` — 阶段清单自动化执行技能（`dw8-recomp`）

## 仓库路径锚点与启动自检

1. 所有 `git`、构建与测试命令先锚定 **`dw8-recomp/`**（父目录打开时用 `git -C dw8-recomp` 或先切目录）。
2. 开工前核对：
   - 当前分支与 `git status -sb`（避免把未确认的草稿混入代码提交）；
   - 目标阶段清单路径与当前第一个未勾选 `[ ]` 里程碑；
   - 若涉及 C/C++/Kotlin/仿真验证，先确认 WSL2 `~/workspace/dw8-recomp` 与 Windows 源码镜像同步方向（`--sync-from-win` / `--sync-to-win`）。

## 并发编排与模型分层红线

1. **优先依托原生 Orchestrator**：若当前会话已运行在原生 Orchestrator 上，直接利用原生调度，不额外套娃编排。
2. **显式模型分级（严禁默认高配空转）**：无论使用 `invoke_subagent` 还是（仅在用户明确要求时）`/swarm`，每个工作单元必须按复杂度显式标明模型：
   - 只读查证 / 日志核对：`Gemini Helium (Medium)`
   - 独立单元测试 / 常规 Python/Shell/Kotlin 模块 / 独立 C 文件：`Gemini Helium (High)`
   - 跨模块渲染/ABI/Lifter/Pacer 底层攻坚：`Gemini Carbon (High)`
3. **并发窗口与热文件隔离**：
   - 并发 worker 严格限制在 **`2–4` 个互不冲突的文件集**内；
   - 以下**高频热文件禁止并发修改**，必须由单写者串行合入：
     - `android/app/src/main/java/com/dw8recomp/MainActivity.kt`
     - `android/app/src/main/cpp/jni_bridge.cpp`
     - `runtime/vk_adreno/vk_adreno_core.cpp` / `vk_adreno_ops.cpp`
     - `runtime/d3d9_bridge/d3d9_shim.c`
     - `CMakeLists.txt` / `tools/android/build_apk.sh`

## 验证铁律与单写者实时打勾

1. **反作弊与双盲校验**：
   - 严禁硬编码 `PASS` / `return 0` 或吞报错；
   - 任何新增/修改的门禁脚本必须实测跑通「**故障注入（故意破坏必拦截）+ 正向对照（合法场景零误杀）**」；
   - 任何着色器 / PSO / Vulkan 改动**必须先跑 WSL2 Lavapipe + Khronos VVL（`--mode vvl`，`VUID == 0`）**，再上 RTX 4090 `dzn` 跑回归。
2. **单写者实时勾选 `[x]`**：
   - 阶段清单文件仅由主控单写者修改；
   - 每完成一个子里程碑并在实测拿到 `PASS` 证据后，**立即**在清单里将其 `[ ]` 更新为 `[x]` 并记录实测关键指标；严禁攒到最后批量打勾或未验先勾。

## 父里程碑收口、提交与看板刷新

每完成一个父里程碑（如 `M2.1`、`M2.2`）：
1. 跑通对应单测/门禁 + `tools/docs/check_docs_links.py`（`0` 断链）；
2. 若改动涉及 ARM64 `.so`/APK，确认 `check_x28_abi.py`、`check_jni_exports.py` 与 `check_arm64_isa.sh`（`SVE=0 MOPS=0 CSSC=0`）全绿；
3. 同步刷新 `dw8-recomp/docs/PROGRESS_ROADMAP.md` 中该阶段的里程碑计数与最新状态；
4. 在 `dw8-recomp/` 下创建一个清晰干净的**本地 `git commit`**（如 `feat(phase-b): complete M2.1 ...`）；
5. **绝对禁止执行 `git push`**，除非用户在该轮明确下达推送指令。
