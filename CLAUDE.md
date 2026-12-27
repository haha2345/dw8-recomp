# CLAUDE.md — `dw8-recomp`

请参阅并严格遵守 [AGENTS.md](AGENTS.md) 与 [docs/y700_wsl2_calibrated_sim_workflow.md](docs/y700_wsl2_calibrated_sim_workflow.md)。

所有后续移植与回归验证工作固定运行在 **WSL2 `Ubuntu-24.04` + `~/workspace/y700-sim-kit` + `~/workspace/DW8_Canonical` + `y700_calibrated_perf_model.json`** 上：

```bash
bash ~/workspace/dw8-recomp/tools/sim/run_y700_calibrated_sim.sh --sync-from-win --mode full --workers 6 --sync-to-win
```
