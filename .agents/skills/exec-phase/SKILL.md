---
name: exec-phase
description: >-
  Use this skill when the user asks to execute, implement, verify, or close out batches or
  milestones from an approved stage checklist in dw8-recomp. Enforces per-batch file
  whitelists, single-writer live [x] checkoffs, WSL2 host unit tests, NDK arm64-v8a ABI/ISA
  gates, in-process Khronos VVL (DW8_VK_VALIDATION=1) + TB323FU 5-second hardware probes,
  and clean local git commits (never git push).
  Do NOT use for planning a new stage (use plan-phase), triaging ad-hoc player crashes or
  BugBundle dumps (use pull-blackbox), or pure read-only codebase Q&A.
---

# `exec-phase` — 阶段批次自动化执行技能（`dw8-recomp`）

## 仓库路径锚点与启动自检

1. 所有 `git`、构建与测试命令先锚定 **`dw8-recomp/`**（父目录打开时用 `git -C dw8-recomp` 或先切目录）。
2. 开工前核对：
   - 当前分支与 `git status -sb`（保护基线分支不动，避免把未确认草稿混入代码提交）；
   - 目标批次允许修改的文件白名单与当批必须物理删除的旧包袱；
   - 若涉及 C/C++/ARM64 交叉验证，确认 WSL2 编译环境与 Android NDK `28.2.13676358` 工具链就绪。

## 并发编排与模型分层红线

1. **优先依托原生 Orchestrator**：若当前会话已运行在原生 Orchestrator 上，直接利用原生调度，不额外套娃编排。
2. **显式模型分级（严禁默认高配空转）**：每个子代理工作单元按复杂度显式标明职责：
   - 只读查证 / 日志核对：轻量只读子代理
   - 独立单元测试 / 独立 Python 或 C 模块：常规实现子代理
   - 跨模块渲染 / `x28` ABI / Lifter / SPIR-V 底层攻坚：主控单写者串行落地
3. **并发窗口与热文件隔离**：
   - 并发 worker 严格限制在 **`2–4` 个互不冲突的文件集**内；
   - 以下**高频热文件禁止并发修改**，必须由单写者串行合入：
     - `android/app/src/main/java/com/dw8recomp/MainActivity.kt`
     - `android/app/src/main/cpp/jni_bridge.cpp`
     - `runtime/vk_adreno/vk_adreno_core.cpp` / `runtime/vk_adreno/vk_adreno_ops.cpp`
     - `runtime/d3d9_bridge/d3d9_shim.c`
     - `CMakeLists.txt` / `android/app/src/main/cpp/CMakeLists.txt` / `tools/android/build_apk.sh`

## 验证铁律与单写者实时打勾

1. **反作弊与真实硬件实证**：
   - 严禁硬编码 `PASS` / `return 0`、静默吞掉未实现高危导入/COM 槽位，或构造软件假模拟器；
   - 任何新增/修改的门禁脚本必须实测跑通「**故障注入（故意破坏必拦截）+ 正向对照（合法场景零误杀）**」；
   - 任何着色器 / PSO / Vulkan 改动必须通过静态 SPIR-V 扫描（不透明变体 `OpKill == 0`、阶段一 `FP16 == 0`）以及真机 `TB323FU` 进程内 Khronos VVL（`DW8_VK_VALIDATION=1`，`VUID == 0`）与 `tools/android/deploy_and_verify_y700.sh` 5 秒硬件探针背书。
2. **单写者实时勾选 `[x]`**：
   - 阶段清单文件仅由主控单写者修改；
   - 每完成一个批次并在实测拿到 `PASS` 证据后，**立即**记录实测指标；严禁未验先勾。

## 批次收口、提交与看板刷新

每完成一个提交批次（如 `Batch 0`、`Batch 1`）：
1. 跑通当批宿主机单测/静态审计门禁 + `tools/docs/check_docs_links.py`（`0` 断链）；
2. 若改动涉及 ARM64 `.o`/`.so`/APK，确认 `tools/android/check_x28_abi.py`、`tools/android/check_jni_exports.py` 与 `tools/android/check_arm64_isa.py`（`SVE=0 MOPS=0 CSSC=0`）全绿；
3. 按需刷新 `dw8-recomp/docs/PROGRESS_ROADMAP.md` 最新状态；
4. 在 `dw8-recomp/` 下创建一个清晰干净的**本地 `git commit`**；
5. **绝对禁止执行 `git push`**，除非用户在该轮明确下达推送指令。
