---
name: plan-phase
description: >-
  Use this skill when the user asks to plan, revise, red-team, or finalize a phase
  implementation specification and milestone checklist (e.g. Phase B, C, D, or E) for
  dw8-recomp. Runs a 4-step Gemini funnel (Helium Medium parallel read-only recon ->
  Carbon High draft -> Neon High blank-context red-team -> Carbon High finalization)
  with strict <=20 KB checklist budget and roadmap sync.
  Do NOT use for fixing single runtime bugs (use pull-blackbox), executing an already
  approved phase checklist (use exec-phase), or answering quick read-only questions.
---

# `plan-phase` — 四步漏斗阶段规划技能（`dw8-recomp`）

## 仓库路径锚点

- 所有路径以 **`dw8-recomp/`** 为 Git 仓库根（若当前工作区位于父目录 `wushuang7/`，所有文件操作与 `git` 命令均以 `dw8-recomp/` 为准）。
- 权威精简总控索引：`dw8-recomp/docs/Y700_商业上线差距审计与超越级全内容闭环实施方案.md`（`< 30 KB`）。
- 专题技术细则目录：`dw8-recomp/docs/specs/*.md`（每份 `< 45 KB`）。
- 玩家总进度看板：`dw8-recomp/docs/PROGRESS_ROADMAP.md`。
- **禁止**把 `dw8-recomp/docs/archive/` 下的历史快照或旧 RP6 文档当作现行规格。

## 强制四步漏斗流程

> [!IMPORTANT]
> **模型调用硬约束**：精确指定下方 Gemini 模型名时**必须使用 `invoke_subagent`**；严禁在 `run_workflow` 脚本中传入非标准模型名（`run_workflow` 仅支持 `flash_lite` / `flash` / `pro`）。

### Step 1：轻量并行只读侦察（`Gemini Helium (Medium)`）
1. 主控先读精简总控索引中的「阶段按需读取路由表」，只挑选与目标 Phase 直接相关的 **`1–2` 份 `docs/specs/*.md`**。
2. 按子系统拆出 `2–4` 个互不重叠的核查切片，通过 `invoke_subagent` 并行启动只读侦察子代理：
   - `TypeName`: `"research"`
   - `Model`: `"Gemini Helium (Medium)"`
   - 输入范围：仅传精简总控索引路由节 + 对应 `1–2` 份 `docs/specs/*.md` + 需核实源码文件列表；
   - 必须返回：当前 `HEAD` 的真实 `file:line`、与总方案的实测偏差、现有可复用门禁脚本与最小验证路径。

### Step 2：单脑起草初稿（`Gemini Carbon (High)`）
1. 汇总 Step 1 实证报告，使用 `Gemini Carbon (High)`（通过 `invoke_subagent` `TypeName: "self"`, `Model: "Gemini Carbon (High)"`，或当前主脑直接收敛）输出阶段规划初稿。
2. 初稿必须满足下方「轻量化交付标准」。若目标阶段已有未定稿初稿（例如现有 `Phase B v0.1`），先将其拆分为「轻量主清单 `< 20 KB` + 必要的 `docs/specs/` 附录」后再进入 Step 3。

### Step 3：全新空白上下文冷启动红队挑刺（`Gemini Neon (High)`）
1. 必须通过 `invoke_subagent` 新启一个**全新空白上下文**的独立审阅者：
   - `TypeName`: `"research"`
   - `Model`: `"Gemini Neon (High)"`
   - **严格信息隔离**：只给它「初稿文件路径 + `dw8-recomp/AGENTS.md` + 对应 `docs/specs/*.md` 路径 + 当前 `git rev-parse HEAD`」，**绝对禁止传入 Step 1/2 的推理过程或对话摘要**。
2. 红队审阅重点：
   - 有无违反 `AGENTS.md` 硬件/ABI/Vulkan/`D-08` 红线；
   - 有无假门禁、未实证前提、遗漏热文件并发冲突或 ROI 严重失衡的过度工程；
   - 里程碑是否控制在 `12–18` 个高价值项、清单是否 `< 20 KB`、重校验是否已外置为独立脚本。

### Step 4：合入定稿与看板同步（`Gemini Carbon (High)`）
1. 使用 `Gemini Carbon (High)` 逐条评估并合入红队有效意见（注明采纳/驳回理由），写出定稿清单与需要用户拍板的简短决策项（说人话，不堆术语）。
2. 自动同步更新 `dw8-recomp/docs/PROGRESS_ROADMAP.md` 中对应 Phase 的状态、里程碑总数与链接。
3. 运行文档门禁校验 0 断链与体积合规：
   - 检查所有新老链接与文件大小（`tools/docs/check_docs_links.py`），确保 0 断链。

## 轻量化交付硬标准

- **里程碑密度**：单阶段控制在 **`12–18`** 个高价值里程碑（按父里程碑分组，每项自带明确自动化退出门禁）。
- **清单体积上限**：主执行清单正文严格 **`< 20 KB`**；重型校验、对比与统计逻辑一律抽离为 `tools/sim/`、`tools/android/` 或 `tools/docs/` 下的独立脚本，严禁把大段脚本塞进 Markdown。
- **不改业务代码**：规划阶段只输出规划文档与更新看板，待用户确认后再转入 `exec-phase` 执行。
