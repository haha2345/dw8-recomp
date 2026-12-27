# 专项细则 05：25.37 GiB 资产对账、WSL2 仿真基座与免手动确定性机器人闭环（原总方案第 7–8 章）

> 返回总控索引：[Y700_商业上线差距审计与超越级全内容闭环实施方案.md](../Y700_商业上线差距审计与超越级全内容闭环实施方案.md) ｜ 玩家总进度看板：[PROGRESS_ROADMAP.md](../PROGRESS_ROADMAP.md)

---

## 第 7 章：全量 `25.37 GiB` 资产对账、已建成 WSL2 标定仿真基座与当前测试矩阵诚实审计

### 7.1 已建成 WSL2 标定仿真工作流对接规范（Phase A–C 核心验证场）

依据 [y700_wsl2_calibrated_sim_workflow.md](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/docs/y700_wsl2_calibrated_sim_workflow.md) 与 Phase A 细化文档第 3 章，本地仿真环境已就绪，**Phase D 之前全部测试与退出门禁均在此环境中完成**：

```text
Windows (源码镜像)                                 WSL2 Ubuntu-24.04 (ext4 高速执行)
D:\BaiduNetdiskDownload\wushuang7\dw8-recomp  <--> ~/workspace/dw8-recomp
D:\BaiduNetdiskDownload\y700_universal_sim_kit_bundle\y700-sim-kit
                                              <--> ~/workspace/y700-sim-kit
  (D-01 全量: 47 H*.bin + 4 .dpk)                  ~/workspace/DW8_Canonical (25.37 GiB 零拷贝)
```

| 仿真能力层 | 实现组件与命令入口 | 关键约束与标定精度 |
| :--- | :--- | :--- |
| **系统契约与芯片仿真** | `CMakeLists.txt:46-66` 自动链接 `~/workspace/y700-sim-kit/build/liby700_sim.a`（定义 `DW8_USE_Y700_SIM_KIT=1`，已消除 Host 双白名单分叉）+ `LD_PRELOAD=liby700_preload.so` | **已就绪（`2026-12-27`）**：`y700_preload.c` `g_vk_wrap_mtx` 锁与自递归保护（`:903-1055,:1221-1228`）及 `y700_sim.c:1005-1035` TB323FU thermal 陷阱已落地。**剩余缺陷**：`y700_preload.c:1100,1117,1145,1164,1183` 缺 `if (!pathname)` 判空及 `:1221` 缺 `symbol` 判空；`y700_parallel_runner.py` 未调用 `check_dw8_assets.py`；`dw8_y700_matrix.json` 缺 Wave1→merge→Wave2 prewarm 变量/`S3b`/`--state-script` |
| **性能与功耗回归模型（v2）** | `device_profile/y700_calibrated_perf_model.json`（**`model_version: 2`，4 特征**，`gpu_features=["1.0","mpix_3d","fdraws_k","active_ib_k"]` 权重 `[1.5,1.55137,0.67301,1.08302]`；`watts_features=["1.0","mpix_3d","fdraws_k","pred_gpu_ms"]` 权重 `[1.75,0.25,0.57301,0.31361]`；`k_prod_cpu=0.9712`, `k_enc_cpu=0.9471`） | **标定基准：`2128×1332`（`2.834 MPix`）**；**GPU MAPE `5.3%`（max `13.97%`）、Watts MAPE `6.18%`（max `9.12%`）**（旧 static 估算 `54.68% / 42.22%`）。**预算预警：`dw8_3040x1904_sanity`（`1070 draws, 823 IB, 5.788 MPix`）预测 `12.09 ms / 7.60 W`（> `7.0 W` 红线！），证实原生 `3040×1904` 必超标，必须配合 DRS / Eco `60Hz` / Phase E Tile+FDM** |
| **双后端安全执行序** | **先** `--mode vvl`（`Lavapipe + Khronos VVL`，要求 `VUID == 0`），**再** `--mode full --workers 6`（`RTX 4090 dzn`, Vulkan `1.2.363` 高吞吐回归） | `dzn` API 仅 `1.2.363` 且管线编译存在已知缺陷（`gta4` 曾致 `libvulkan_dzn.so` `SIGSEGV`），新着色器/PSO 必先过 Lavapipe |
| **GPU 帧回读加速** | `vk_adreno_ops.cpp` `--dump-frame` 优先 `HOST_VISIBLE | HOST_CACHED` + 批量 `memcpy` 后转 RGBA | 消除 WSL2 Dozen 上 15–27 s 标量 WC 回读卡顿 |
| **资产预检硬门禁** | `tools/sim/check_dw8_assets.py`（**已存在**，已被 `run_y700_parallel_matrix.py:1098-1105` 与 `run_y700_calibrated_sim.sh:81-83` 调用；**待补入 `y700_parallel_runner.py`**） | 严禁静默回退 SD；`dw8_save/` 隔离至 `--writable-dir` |
| **核心常用命令** | 门禁：`run_y700_calibrated_sim.sh --sync-from-win --mode gates`<br/>快检：`--mode quick` / 校验：`--mode vvl`<br/>全量：`--mode full --workers 6 --sync-to-win` | **已实现隔离**（`matrix.py:1172-1208`）输出至 `fast/`、`wave1_cold/<shard>/`、`wave2_warm/<shard>/` |

### 7.2 完整磁盘资产精确对账（`DW8/` vs `DW8_RP6_Test/DW8/` vs `DW8_Canonical/`）

| 资产路径 / 分区 | 文件 / 条目数 | 精确字节数 / 容量 | 魔数 / 格式 | 对账与装配结论 |
| :--- | :---: | :---: | :--- | :--- |
| **`DW8/`（完整 PC 基线）** | **`12,401`** 文件 | **`27,241,084,898 B`**（`25.37 GiB`） | 混合 | 含完整 `H*.bin` 与松散 DLC；`dw8_save/` 空 |
| **`DW8_RP6_Test/DW8/`（旧测试包）** | **`286`** 文件 | **`21,621,222,996 B`**（`20.14 GiB`） | 混合 | 缺全部 `47` 个 `H*.bin`（**`DW8_Canonical` 已补齐**） |
| **`Launch.exe`** | `1` | `7,347,648 B` | PE32 i386 | 双侧 SHA-256 完全一致：`236FF7B7...AA182` |
| **`LINKDATA.IDX`** | **`40,827 × 32 B`** | **`1,306,464 B`** | `<off, uncomp, comp, flag>` | SHA-256 `5B08F8AD...DBF1`；非空 **`10,144`**（raw `2,089`, comp `8,055`）；空 `30,683`（`498` 个带 `flag=1`）；**`102`** 项 `≥16 MiB`（最大 `idx 15765`：`440.3 MB`） |
| `LINKDATA0.BIN` | `540` 槽 / `371` 非空（`[0..539]`） | `2,030,114,304 B` | `362 comp, 9 raw` | 提取器跳过 `85` 个 `≥16 MiB` |
| `LINKDATA1.BIN` | `14,529` 槽 / `8,832` 非空（`[540..15068]`） | `2,040,569,344 B` | `7,244 comp, 1,588 raw` | 提取器跳过 `7` 个 `≥16 MiB` |
| `LINKDATA2.BIN` | `690` 槽 / `686` 非空（`[15069..15758]`） | `1,823,848,192 B` | `399 comp, 287 raw` | 提取器跳过 `4` 个 `≥16 MiB` |
| **`LINKDATA3.BIN`** *(ERR-02 修正)* | **`25,068` 总槽（`[15759..40826]`）** / `255` 非空（`[15759..31222]`） | `1,243,733,760 B` | `174 GT1G, 50 comp, 31 raw` | `[31223..40826]` 共 `9,604` 尾部空槽；提取器跳过 `6` 个 `≥16 MiB` |
| **`RES/H*.bin`（HD FMV）** | **`47`**（`00000..00047` 缺 `00035`） | **`5,582,332,871 B`**（`5,323.73 MiB`） | **ASF**（v1+a1） | **个人版直接从 `DW8/RES/` 全量零拷贝装配至 `DW8_Canonical` 与平板** |
| `RES/M*.bin`（SD FMV） | `47`（与 `H*` 1:1 对齐） | `1,577.49 MiB` | ASF（v1+a1, `800×452`） | 双侧 0 差异 |
| `RES/J*.bin`（日配音轨） | `31` | `88.71 MiB` | ASF（v0+a1） | 双侧 0 差异 |
| `RES/B*.bin`（BGM 容器） | `110`（`B00000..B00423`） | `462.27 MiB` | `_L1G0000` | 双侧 0 差异 |
| `RES/3*.bin` + `RES/D*.bin` | `80` + `10,594` | `1.28 MiB` + `10,373.73 MiB` | 清单 + `_L1G0000` | `316821` 缺 `_S`；`316869` 仅 `_E` |
| `RES_EMP/` | `1,463` | `1,360,886,227 B` | 全部与 `RES/*T.bin` 重复 | `0` 独有文件，已全部打包进 `DW8_DLC_02/03.dpk` |
| **4 个 `.dpk` 合计** | **`12,137` 唯一条目** | **`12,240,948,416 B`** | `DW8DPK01` v1 | `00`:`3.77 GB`、`01`:`3.80 GB`、`02`:`3.80 GB`、`03`:`0.87 GB`（0 缺失） |

### 7.3 全部 12 张历史镜像 PNG 逐帧审计表（Wave 2，修复前基线）

**结论：`0/12` 为 3D 战斗画面；`11/12` 为 2D 菜单/Logo/地图旁白；仅 `1/12` 为被弹窗遮挡的 3D 营地；提示图标全为 PC 键盘（`J/M/C/N/MAP/PAU/F12`）。**

| 序号 | PNG 文件名 | 实际画面内容 | 是否 3D 战斗 | 关键异常 |
| :---: | :--- | :--- | :---: | :--- |
| 1 | `S1_FMV_BootSave_fmv_decode` | TECMO KOEI GAMES Logo | 否（2D） | 仅打开 `M00000/M00001.bin`（`2/47` SD） |
| 2 | `S1_FMV_BootSave_boot_menu` | 故事模式势力选择（吕布传） | 否（2D） | 按键时序偏移 |
| 3 | `S2_StoryFactions_Camp_main_menu` | 吕布传选单（含 IF 弹窗） | 否（2D） | 未覆盖其余 5 势力 |
| 4 | `S2_StoryFactions_Camp_officer_select` | 2D 中国地图开场旁白 | 否（2D） | 并非武将选择 |
| 5 | `S2_StoryFactions_Camp_3d_cutscene` | 2D 单色地图旁白 | 否（2D） | 并非 3D 过场 |
| 6 | `S3_XLCombat_VCOMP4_cutscene_pre` | 同 #5 2D 地图旁白 | 否（2D） | 盲定时未推进 |
| 7 | `S3_XLCombat_VCOMP4_xl_combat_peak` | 2D 战前准备界面（十常侍之乱） | 否（2D） | Wave 2 退化至 `peak=82` |
| 8 | `S4_FreeMode_WeatherStages_freemode_menu` | 自由模式准备界面（洛阳脱逃战） | 否（2D） | 停留菜单 |
| 9 | `S4_FreeMode_WeatherStages_freemode_stage` | 自由模式准备界面（寿春攻略战） | 否（2D） | 从未进战场 |
| 10 | `S5_Ambition_S7_Tempering_ambition_menu` | 将星选人界面（夏侯惇） | 否（2D） | 停留菜单 |
| 11 | `S5_Ambition_S7_Tempering_ambition_hub` | 唯一 3D 截图：夏侯惇初始营地（被弹窗遮挡） | 否（营地） | 未进铁匠/锻造 |
| 12 | `S6_Challenge5_S10_DLC_Gallery_challenge_menu` | TECMO KOEI GAMES Logo | 否（2D） | `f943` 误触 `ExitProcess(0)` |

### 7.4 全部 13 类 / 41 子场景（S0..S12）修复前诚实审计表

> [!WARNING]
> 旧报告中 `est_y700_p99_ms=11.45 ms`、`est_power_w=5.62 W` 系正则失效后的硬编码假常量；真实 Wave 1 隐藏了 **`342` 次 `pso_misses`**（`S1=6, S2=21, S3=178, S4=12, S5=120, S6=5`），Wave 2 `pso_misses=0` 仅来自 `208` 个小集合且 `S3` 未进战。

| 分类 ID（子场景数） | 旧报告结论 | 诚实实证状态 | 精确证据与未测盲区 |
| :--- | :---: | :---: | :--- |
| **S0_ARM64_Core (2)** | PASS | 极窄子集通过 | `difftest --count 200` 仅 **`0.77%`**（`218`=`0.84%`） |
| **S1_Boot_FMV_Save (4)** | 混合/失败 | 部分真实 | 仅 `2/47` SD FMV；`smoke_test` 唯一 FAIL 为 `16:10 Hor+`（实为 `Hor-`） |
| **S2_Story_Factions (4)** | PASS | 极浅 | 仅吕布传选单与 2D 旁白（`peak=82`）；其余 5 势力/3D 过场未执行 |
| **S3_XL_Combat_VCOMP (6)** | PASS | 严重失实 | 零售版写零致 `_vcomp_fork=0`；Wave 2 跑偏 `peak=82`，178 miss 未重验 |
| **S4_FreeMode_Weather (3)** | PASS | 未进战 | 停留准备菜单（`peak=126`），战场与天气未执行 |
| **S5_Ambition_Hub (3)** | PASS | 浅层部分 | 仅被遮挡初始营地，设施/羁绊/5 连战未执行 |
| **S6_Challenge_5 (2)** | PASS | 假通过 | 主菜单 `UP+RETURN` 循环至退出，`f943 ExitProcess(0)` |
| **S7_Tempering_Weapons (2)** | PASS | 未执行 | 从未打开铁匠铺/武器锻炼 |
| **S8_Cutscene_LipSync (2)** | PASS | 未执行 | 停留 2D 旁白 |
| **S9_Rendering_Adreno (3)** | FAIL | 部分+超时 | Lavapipe+VVL 480s 超时（`f708/720`）；`fdm=0` |
| **S10_DLC_Gallery (3)** | PASS | 部分+未执行 | 见 `12` 个 AppID 与 `20` 个清单查询（缺 `316869`）；鉴赏因 S6 退出未执行 |
| **S11_Input_Audio (2)** | PASS | 仅单元自测 | dummy 驱动自测，未测真实 AAudio/蓝牙/触控/马达 |
| **S12_Y700_Twin_Contract (5)** | PASS | 仅数字孪生 | `test_y700_contracts --gate1`（`70/70`）基于模拟白名单，待 Phase D 真机复核 |

### 7.5 《真·三国无双 7：猛将传 完全版》全量可玩内容验证总目录

1. **故事模式**：全部 **6 大势力**（魏/吴/蜀/晋/他 + XL 吕布传）、历史线与 IF 分支、3D 营地 NPC/铁匠/杂货、全部 **`47` 个 HD FMV（`H*`）** 与 **`31` 条日配（`J*`）**。
2. **自由模式**：全部本传 + XL + DLC 关卡、6 档难度（含究极）、战功/S 评价、5/6 星秘藏武器、6 类护卫技能。
3. **将星模式双循环**：铜雀台全部设施升级/羁绊/结局 + XL 地方压制战与 **5 连战**。
4. **挑战模式 5 课程**：暴风、彗星、迅雷、百花、烈火。
5. **全武将与战斗机制**：**`82` 名可玩武将** + **`82` 种武器模组**、易武/反击、暴风连击、EX1/EX2、三无双、觉醒/真觉醒。
6. **养成、坐骑与机关**：XL 武器锻炼、Lv.150、支援兽、攻城器械、游泳/爬梯/吊桥/落石。
7. **极端天气与重载基准**：赤壁/夷陵（火水夜）、樊城/下邳（暴雨）、潼关/街亭（暴风雪）、虎牢关吕布 **1,000 兵同屏**。
8. **外围与 Android 16 压测**：鉴赏室重播、百科、2P 分屏、存档迁移、30 分钟热浸泡、LMK/`trim-memory`、100 次切后台、断蓝牙、存档瞬间 `kill -9`。

---
## 第 8 章：免手动「全内容自动确定性机器人验证闭环」架构（Phase C 仿真全跑通 → Phase D 复用真机）

> [!IMPORTANT]
> **工程目标**：彻底告别人工反复通关测 Bug 与盲帧号按键脚本。**Phase C 在已建成的 WSL2 标定仿真环境（6 路并行）内 100% 跑通本套自动化体系**，Phase D 直接复用同一套场景脚本与预言机跑真机 ADB L3 验收。最终将你的日常人工检查压缩至 **“每晚扫一眼 HTML 报告中被标出的异常差异图（约 10 分钟）”**。

```mermaid
flowchart TB
    subgraph M1["8.1 离线全扫与权威清单"]
        O1["10,144 LINKDATA + 12,137 DPK<br/>47 H* + 47 M* + 31 J* + 110 B*"]
        O2["自动提取权威关卡/武将/武器/BGM ID<br/>+ 全量 SM1/2/3 与静态 PSO 配方"]
    end
    subgraph M2["8.2–8.5 确定性执行引擎 (WSL2 6路并行)"]
        D1["DW8_DETERMINISTIC=1<br/>虚拟时钟 + 固定 rand 种子 + 逐帧哈希"]
        D2["双层场景识别 (实时信号 + CE 表/扫描器)<br/>+ KTGL 文字渲染钩子菜单导航"]
        D3["100% 全解锁 save.dat 夹具<br/>+ 测试专用钩子 + 自动战斗机器人"]
    end
    subgraph M3["8.6–8.9 正交剪枝 / 预言机 / 覆盖率 / 报告"]
        R1["~280 场景 DSL<br/>(替代 6,724 穷举, 一晚跑完)"]
        R2["NAV_FAIL vs 产品 FAIL 分离<br/>+ DXVK 1:1 SSIM≥0.985 + 量化覆盖账本"]
        R3["Phase D: ADB L3 无人值守压测<br/>+ nightly_report.html 单页差异报告"]
    end
    M1 --> M2 --> M3
```

### 8.1 离线静态语料 100% 全量扫描与权威 ID 表自动抽取
- 解压校验全部 `10,144` 个 `LINKDATA` 非空项（含 `8,055` 个 `flag=1` 块）与 `12,137` 个 `.dpk` 条目；`check_dw8_assets.py` 硬门禁校验 `47` 个 `H*.bin` 与 `4` 个 `.dpk`。
- FFmpeg 逐一验证全部 **`47 H* + 47 M* + 31 J*`** ASF 流（首/中/尾帧、PTS 单调性、音频 RMS 与削顶），离线解析全部 **`110 B*`** BGM 循环点。
- 自动从 `LINKDATA` 静态数据表抽取权威 **关卡 / 武将 / 武器 / BGM / FMV ID 映射表**，作为场景脚本与覆盖率分母的唯一真值。

### 8.2 确定性运行模式（`DW8_DETERMINISTIC=1`，仅测试构建启用）
- **帧驱动虚拟时钟（完整 5 项）**：接管 `WINMM!timeGetTime`（`misc_win32_shim.c:441-447`）、`KERNEL32!QueryPerformanceCounter`（`kernel32_shim.c:3326-3335`, reg `:5107`）与 `GetTickCount`（`:3338-3346`, reg `:5077`），**并必须补加当前仍直读 `CLOCK_REALTIME` 的 `GetSystemTimeAsFileTime`（`:3348-3354`, reg `:5075`）与 `GetLocalTime`（`:3356`）**，严格返回由逻辑帧号推算的常量步进（`+16.6667 ms / frame`）。（经核验 `generated/chunks/*.c` 内 `rdtsc` 出现 `0` 次，无需处理 RDTSC。）
- **静态 CRT `rand`/`srand` 与自定义 RNG 种子确定性（v2.1 重大勘误）**：
  > [!WARNING]
  > **禁止误用 IAT Hook！** `docs/pe_inventory.md:31-45` 证实 `Launch.exe`（MSVC 2010 **`/MT` 静态链接 CRT**）**零 `msvcrt.dll`/`msvcr100.dll` 导入**；且 `dw8_hooks.c:140`（`dw8_resolve_hook`）仅在 `dispatch.c:557-558` 调用，**无法拦截静态生成的直接 C 调用**！
  - 源码实测 RNG 分布：`L_005B2268`（`dw8_chunk_016.c:3446-3462`）= 静态 CRT `srand`（调 `_getptd()` `L_005B9067` 写 `[eax+0x14]`）；`L_005B227A`（`dw8_chunk_016.c:8-30`）= 静态 CRT `rand`（读 `[ecx+0x14]`，`0x343FD/0x269EC3`，**63 处直接 C 调用**）；`L_00586B60`（`dw8_chunk_219.c:618-641`）= 自定义有界 RNG（**9 处调用**）；另有内联 `0x343FD` LCG（`dw8_chunk_005.c:66152,66261,66589`、`dw8_chunk_011.c:23802,23831,23858,28482`）及 **`422` 处** 游戏主 LCG **`0x41C64E6D`**（`dw8_chunk_000.c`/`004.c` 等）。
  - **正确实现路径**：在 `DW8_DETERMINISTIC=1` 初始化/每帧重置时，**按线程确定性播种 PTD `_holdrand`（`[ptd + 0x14]`）** 及游戏自定义 `0x41C64E6D`/`L_00586B60` RNG 全局状态，**或** 在 lifter 侧为 `L_005B2268`/`L_005B227A`/`L_00586B60` 生成弱符号钩子（多线程 `VCOMP` 场景须保证 per-thread + 顺序确定性，每场景支持 `--rng-seed`）。
- **逐帧状态哈希分叉检测**：每帧计算 `fnv1a64(核心客体状态, draw_count, vs_ps_seq_hash)`；双次运行比对不一致时立即输出精确分叉帧号与首个变异字段。

### 8.3 双层多信号场景识别器与 KTGL 文字渲染钩子导航
1. **第 1 层（零逆向实时信号 + 已证毕持久指针，Phase A 即可上线 MVP）**：
   - `dw8_d3d9_get_last_frame_draws()`（**已存在于 `d3d9_shim.c:477-479`**）、2D RHW 占比、KTGL Pass、当前绑定 Shader 哈希、`dw8_dshow_is_playing()`（待新增）、VFS 最近打开的 `LINKDATA`/`RES` 条目、当前播放 `B*.bin`；
   - **输入规则钩子接入点**：`dw8_input_script_tick(uint32_t frame)`（`dinput8_shim.c:1179-1220`，每帧 `dev_Present()` 于 `d3d9_shim.c:4099` 调用）—— **必须移除/旁路 `:1180` 在加载状态规则时的 `if (g_script_ev_count == 0) return;` 早退**，并在 `dw8_dinput8_shutdown()`（`:1222`）复位状态探针/规则全局状态。
   - **已验证持久态客体指针**：`0x00AAEEF4`（`world_mgr`）、`world_mgr + 0x08`（`collision_mgr`）、`0x00AAF1D4`（`g_ktgl_ctx`、`+0x34` 为 `use_omp`）、`0x00AAECE8`（`uint8_t[2]` P1/P2 激活态）。**严禁读取瞬态 `0x00AAEDFE`**（在 `dw8_chunk_075.c:3347-3377` 同函数内即置 `1` 清 `0`）。
2. **第 2 层（低成本补齐游戏语义字段，Phase C 落地）**：
   - **优先复用社区 PC 版 DW8XLCE Cheat Engine `.CT` 表** —— 因 `Launch.exe` 固定加载在 `0x00400000` 且无 ASLR，静态基址/指针链可直接迁入！
   - 对 `.CT` 缺失项，在宿主机 `dw8_host_y700` 内置轻量内存快照差分扫描器 **`dw8_mem_scan`**（支持 `eq`/`changed`/`increased`/`decreased`），半自动快速锁定：`game_mode`、`stage_id`、`officer_id`、`hp`、`musou`、`rage`、`ko_count`、`dialog_active`、`menu_cursor`。
3. **文字渲染钩子声明式菜单导航**：挂钩 KTGL 文本查找/字形绘制入口采集当屏可见菜单文本列表，脚本以 `find_text("自由模式") -> select() -> confirm()` 推进，彻底免疫帧号漂移与主菜单误按 `UP` 退出（根治 `S6`）。

### 8.4 100% 全解锁 `save.dat` 种子夹具与测试专用钩子（`#ifdef DW8_TEST_AUTOMATION`）
- 引入一份 100% 全解锁 `save.dat` 种子夹具（82 武将、全关卡、全 IF、全武器、全秘武与鉴赏直接开放），每个场景启动前拷贝至隔离 `--writable-dir`。
- 测试专用钩子（Release 彻底编出）：`invincible=1`（防暴毙中止场景）、`inf_musou_rage=1`、`one_hit_ko`、`force_victory()`（秒进战后结算/评价/秘武/战后剧情）及可选 `jump_to_stage(id, officer, diff)`。

### 8.5 自主战斗机器人（Combat Bot）
- 无敌状态下按确定性节拍循环驱动全套无双招式：`N1..N6`、`C1..C6 + EX1/EX2`、易武攻击/反击、暴风连击、地面无双/投技/空中无双、觉醒/真觉醒爆发与护卫指令；
- 配合小地图敌群方向或周期性圆周移动 + 360° 扫镜拉满同屏士兵、粒子与视角切换负载；每场景持续 `60–90 s` 后触发 `force_victory()` 验证结算与剧情衔接。

### 8.6 声明式场景 DSL 与正交组合剪枝（`~280` 场景替代 `6,724` 穷举）
“82 武将 × 82 武器 = `6,724` 组合”按每组 1.5 分钟需 `168 小时`，改用**正交组合覆盖策略**压至 **`~280` 个高价值场景**，WSL2 6 路并行 **1 晚即可全跑完**：

| 场景批次 | 场景数量 | 核心覆盖目标 |
| :--- | :---: | :--- |
| **82 名全武将巡检** | `82` | 每名武将配得意武器进战：覆盖全部 82 模型/语音/EX1/EX2/3 无双/觉醒 |
| **副武器易武与模组交叉** | `20` | 覆盖全部 82 种武器模组切换、天/地/人克制与易武反击 |
| **全关卡 × 极端天气** | `~130` | 本传 + XL + DLC 全地图，重点覆盖赤壁火水/樊城暴雨/潼关暴风雪/虎牢关千人 |
| **故事 6 势力（历史+IF）与 47 HD FMV** | `18` | 魏/吴/蜀/晋/他/吕布传、3D 营地与全部 `47` 个 `H*.bin` 回放抽检 |
| **将星双循环与武器锻炼** | `12` | 铜雀台全部设施、羁绊对话、铁匠铺锻炼、XL 地方压制 **5 连战连跑** |
| **挑战 5 课程 / 鉴赏 / 2P / `S3b`** | `18` | 暴风/彗星/迅雷/百花/烈火、鉴赏重播、百科、2P 分屏、**`S3b` `ForceOMP1`** |
| **合计** | **`~280`** | 全量高价值可玩内容覆盖，WSL2 6 路并行夜间全自动跑完 |

### 8.7 `NAV_FAIL` 与产品 `FAIL` 严格分离 + 多模态自动预言机
- **导航失败隔离**：若场景在超时内未到达预期目标状态（如 `COMBAT_PEAK`），强制记为 **`NAV_FAIL`** 并保留现场，绝不伪装成 `PASS`，也不混入产品 bug 计数。
- **产品 `FAIL` 硬判定**：
  1. 崩溃、信号转储、看门狗 `>2s` 卡死、非预期提前 `ExitProcess`；
  2. `VUID > 0`、`sim_viol > 0`、Wave 2 热态 `pso_misses > 0`；
  3. 骨骼/Havok 矩阵 `NaN/Inf > 0`；
  4. 连续黑屏/纯白屏帧；
  5. 音频 `clipped > 0`、`true-peak > -1.0 dBTP` 或非期望静音；
  6. 10 连战热身后 RSS 单调斜率 **`> 0.5 MiB/场`**；
  7. **视觉确定性对比**：`DW8_DETERMINISTIC=1` 同帧 1:1 对比 DXVK Oracle，**`SSIM < 0.985`（或 `PSNR < 35.0 dB`）** 才标为视觉差异并生成高亮差值图；**DRS `0..4` 空间超分对比原生 `0` 档采用物理合理分级阈值**（单帧空间超分在 4× 丢像素下不可能达平铺 35/30 dB）：

     | 对比档位 | 分辨率（缩放倍率） | `SSIM` 下限 | `PSNR` 下限 | 附加硬门禁 |
     | :--- | :---: | :---: | :---: | :--- |
     | **1:1 vs DXVK Oracle**（`DW8_DETERMINISTIC=1`） | `3040×1904`（`1.00×`） | **`>= 0.985`** | **`>= 35.0 dB`** | 高亮差值图留档 |
     | **DRS `0` 切回 `0`** | `3040×1904`（`1.00×`） | `1.000` | **`inf dB`（逐比特一致）** | 零漂移 |
     | **DRS `1`** | `2584×1618`（`0.85×`） | **`>= 0.95`** | **`>= 31.0 dB`** | 白像素增量 `< 0.1%`, `\|ΔY\| < 1.5/255` |
     | **DRS `2`** | `2280×1428`（`0.75×`） | **`>= 0.92`** | **`>= 28.5 dB`** | 白像素增量 `< 0.1%`, `\|ΔY\| < 1.5/255` |
     | **DRS `3`** | `2028×1270`（`0.67×`） | **`>= 0.89`** | **`>= 26.5 dB`** | 白像素增量 `< 0.1%`, `\|ΔY\| < 1.5/255` |
     | **DRS `4`** | `1520×952`（`0.50×`） | **`>= 0.85`** | **`>= 24.5 dB`** | 白像素增量 `< 0.1%`, `\|ΔY\| < 1.5/255`, UI 锁 `3040×1904` |

### 8.8 客观量化覆盖率账本
每次全矩阵跑完自动输出 `coverage_ledger.json` 并列出**未触达 ID 差集清单**供自动补充下一批脚本：
- 离线语料扫描：**`LINKDATA 100%`**、**`DPK 100%`**、**`HD FMV 47/47`**、**`J* 31/31`**、**`BGM 110/110`**、**`Shaders 提取与编译 100%`**；
- 运行时机器人触达门禁：**`Stages 100%`**、**`Officers 82/82`**、**`Weapons 82/82`**、**`LINKDATA` 与 `DPK` 运行时资产族 `>= 95%`**、**`Shaders` 绑定覆盖率**（附未绑定清单逐项归因）。

### 8.9 ADB 真机 L3 无人值守压测套件与每晚单页 HTML 报告
- **Phase D 专用 `tools/android/run_y700_l3_auto.py`**：通过 `adb` 全自动执行 `install -r`、推送夹具、Intent 直启场景、**100 次切后台/恢复（统计 `<20 ms` 热恢复）**、`am send-trim-memory RUNNING_CRITICAL`、存档钩子瞬间 `kill -9` 重启验证、`svc bluetooth disable/enable` 断连、**30 分钟热浸泡**（高频采样 `thermal_zone60/61/67`、`power_supply/battery` 与 `dumpsys thermalservice`）。对受系统保护的 `ACTION_AUDIO_BECOMING_NOISY` 广播与马达主观手感，采用单元测试 + 调用链日志断言，留最后 1 次 30 秒人工插拔/手感确认即可。
- **每晚单页 `nightly_report.html`**：自动对失败场景重跑 1 次（二次通过标 `FLAKY`）；汇总相对上一晚的退化项、**异常帧 SSIM 差异画廊**、量化覆盖率进度条与失败场景诊断 `.zip` 直链。

---

