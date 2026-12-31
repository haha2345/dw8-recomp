# CLAUDE.md — `dw8-recomp`

请参阅并严格遵守 [AGENTS.md](AGENTS.md)、现行 4 阶段计划 [docs/STAGE_PLAN.md](docs/STAGE_PLAN.md) 与总进度看板 [docs/PROGRESS_ROADMAP.md](docs/PROGRESS_ROADMAP.md)。

**反熵与实证铁律**：已废除 WSL2 `y700_sim` / `Mesa Dozen` 伪仿真；在真机冻结 `baseline-hw-correct` 之前保持 100% 纯 Core FP32 与全优化/魔改/预热默认 OFF，仅使用真机微探针、Khronos VVL 与 1:1 PC/DXVK 黄金截图验证。

```bash
python3 tools/docs/check_docs_links.py --self-test && python3 tools/docs/check_docs_links.py
bash tools/android/build_apk.sh --variant release
bash tools/android/build_apk.sh --variant debug-repro
```
