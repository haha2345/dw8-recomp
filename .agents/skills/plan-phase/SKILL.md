---
name: plan-phase
description: >-
  Use this skill when the user asks to plan, revise, red-team, or finalize a stage or
  batch implementation checklist for dw8-recomp. Runs a 4-step Gemini funnel (parallel
  read-only recon -> single-brain draft -> blank-context cold-start red-team -> finalization)
  with strict <= 8 KB stage plan budget, zero zombie directories, and roadmap sync.
  Do NOT use for fixing single runtime bugs (use pull-blackbox), executing an already
  approved batch checklist (use exec-phase), or answering quick read-only questions.
---

# `plan-phase` — 四步漏斗阶段规划技能（`dw8-recomp`）

## 仓库路径锚点

- 所有路径以 **`dw8-recomp/`** 为 Git 仓库根。
- 永久工程红线：`dw8-recomp/AGENTS.md`（`3 KB .. 6 KB`）。
- 现行阶段计划：`dw8-recomp/docs/STAGE_PLAN.md`（`<= 8 KB`）。
- 玩家总进度看板：`dw8-recomp/docs/PROGRESS_ROADMAP.md`（`<= 8 KB`）。
- 现行专题参考：`dw8-recomp/docs/pe_inventory.md`、`dw8-recomp/docs/config_registry_spec.md`、`dw8-recomp/docs/vcomp_openmp_spec.md`。
- **反熵硬禁令**：严禁创建已退役僵尸目录，一切过时方案在同一变更中物理删除。

## 强制四步漏斗流程

> [!IMPORTANT]
> **模型调用硬约束**：精确指定下方 Gemini 模型名时**必须使用 `invoke_subagent`**；严禁在外部脚本中传入非标准模型名。

### Step 1：轻量并行只读侦察（`Gemini Helium (Medium)`）
1. 主控先读 `docs/STAGE_PLAN.md` 与 `AGENTS.md`，明确目标阶段边界（例如阶段一锁定 100% 纯 `FP32` 原生渲染与四层 CMake 隔离）。
2. 按子系统拆出 `2–4` 个互不重叠的核查切片，通过 `invoke_subagent` 并行启动只读侦察子代理：
   - 输入范围：仅传 `docs/STAGE_PLAN.md` 相关章节与需核实的源码路径列表；
   - 必须返回：当前 `HEAD` 的真实 `file:line`、静态门禁违规项、现有可复用脚本（`tools/android/`、`tools/debug/`、`tools/docs/`）与最小验证路径。

### Step 2：单脑起草初稿（`Gemini Carbon (High)`）
1. 汇总 Step 1 实证报告，输出按提交批次拆解的施工初稿。
2. 每个提交批次必须明确「激活原子技能、允许修改文件白名单、当批物理删除清单、5 秒双端验收门禁」。

### Step 3：全新空白上下文冷启动红队挑刺（`Gemini Neon (High)`）
1. 必须通过 `invoke_subagent` 新启**全新空白上下文**的独立审阅者：
   - **严格信息隔离**：只给它「初稿文件路径 + `dw8-recomp/AGENTS.md` + `dw8-recomp/docs/STAGE_PLAN.md` + 当前 `git rev-parse HEAD`」，**绝对禁止传入 Step 1/2 的推理过程或对话摘要**。
2. 红队审阅重点：
   - 有无违反 `AGENTS.md` 硬件/ABI/Vulkan 红线或提前混入下一阶段优化特性；
   - 有无假门禁、未实证前提、跨层头文件反向包含、符号遮蔽失败或遗漏的消费者文件；
   - 清单体积是否符合 `<= 8 KB` 预算、重校验是否已外置为 `tools/android/`、`tools/debug/` 或 `tools/docs/` 下的独立脚本。

### Step 4：合入定稿与看板同步（`Gemini Carbon (High)`）
1. 逐条评估并合入红队有效挑刺项（注明采纳/修正点），输出防弹定稿清单与需用户拍板的简短决策项。
2. 同步刷新 `dw8-recomp/docs/PROGRESS_ROADMAP.md` 中对应阶段的状态与链接。
3. 运行文档门禁校验 0 断链与体积合规：
   - 执行 `python3 tools/docs/check_docs_links.py --self-test && python3 tools/docs/check_docs_links.py`，确保 0 断链、0 体积越界。

## 轻量化交付硬标准

- **批次颗粒度**：单阶段控制在 **`5–8`** 个原子提交批次（每批自带 5 秒自动化退出门禁）。
- **清单体积上限**：仓内 `docs/STAGE_PLAN.md` 与 `docs/PROGRESS_ROADMAP.md` 严格 **`<= 8 KB`**；重型校验一律放在 `tools/android/`、`tools/debug/`、`tools/docs/`、`tools/lift/` 或 `tools/shader_lift/` 独立脚本中。
- **不改业务代码**：规划阶段只输出规划文档与更新看板，待用户确认后再转入 `exec-phase` 执行。
