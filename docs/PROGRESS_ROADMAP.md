# DW8-Recomp 玩家总进度看板

> 更新于 `2026-12-31`（分支：`baseline-clean`）。现行精简计划见 [STAGE_PLAN.md](STAGE_PLAN.md)，工程红线见 [AGENTS.md](../AGENTS.md)。

## 总览

| 阶段 | 状态 | 核心交付与验收证据 |
| :--- | :--- | :--- |
| **静态重编译与运行时基础** | **完成** | `Launch.exe` 25,901 函数静态提升（`0 RECOMP_TODO`）、4 GiB 访客内存、SEH 跳板、`VCOMP100` OpenMP、SDL2/FAudio/FFmpeg 垫片 |
| **Y700 真机首轮点亮 (`2dc970a`)** | **完成** | 修复冷启动 `surface_gen` 失步黑屏、硬件 FP16 溢出黑块、`VkImageFormatListCreateInfo` sRGB 解码绕过 |
| **Stage 0：反熵清退与护栏收敛 (`d680133`)** | **完成** | 物理删除 `y700_sim`、`docs/archive/`、`docs/specs/` 与假契约测试（129 文件 `-43,491` 行）；落地精简 `AGENTS.md` / `STAGE_PLAN.md`（均 `<= 8 KB`） |
| **Stage 1a：纯净基线与双 APK 快出** | **完成** | 统一 Host/Android 纯 Core FP32（15 内置着色器零 `OpTypeFloat 16`）；全部优化/魔改/预热/PGO/BOLT 默认 OFF；收口 3 条架构接缝；修 `P1-4` 裁剪 PS、`uploaded_mip_mask` 连续钳制、同步绘制丢包及 `local_read=0` Set 2 绑定；8 项 Host/VVL 全绿（`vuid=0`）；双 APK 通过全门禁（`release` `19,327,027 B` / `6ecc93fb…`，`debug-repro` `60,971,223 B` / `c38ea3a8…`，零预热包，签名锚点一致） |
| **Stage 2a：真机微探针与逐 Pass 二分** | **完成** | `TB323FU`（Adreno 840 `0x8034a01f` / Vulkan `1.4.295`）实测：**5 秒微探针** `97.2 ms` 输出 `device_facts.json`（`x28` 不变、`cssc/mops` 真 `SIGILL`、`ROTATE_90` `preTransform` + `8.33 ms` 120Hz、`BGRA8` FormatList sRGB 失效 `0.50196` vs 无 list `0.21558`、`BC1-3` sRGB 正常、`P1-4` 裁剪 `rc=-13→0`）；**进程内 Khronos VVL `1.4.363.0`**（`vk_vvl_loader.cpp`，零全局设置污染、隔离 HWUI）捕获并清零 2 类真机 WSI VUID（`compositeAlpha-01280`、`semaphore-03868`）达 **320 帧 `VUID=0`**；`debug-repro` Intent 隔离 `repro_docs` 读档、手柄回放与 `--max-frames` 干净退出、`PASS[00..K]` 二分器（`f16=0 relaxed=0`）全绿；双 APK 全 9 门禁 PASS（`release` `19,998,771 B` / `4e6f7d8c…`，`debug-repro` `70,232,371 B` / `22fbaa93…`） |
| **Stage 1b：门禁与验证弹药包** | **待启动** | Win32/D3D9 高危桩 `0 命中` 计数门禁、散装+`.dpk` 大小写规范化扫描、10–15 个场景真实存档 + 1:1 PC/DXVK 黄金截图 + 确定性输入回放 |
| **Stage 2b：真机对标浸泡与签核** | **待启动** | 五类场景真机 DXVK 对标（`VUID == 0`）、20–30 分钟战斗 `VmRSS`/KGSL 浸泡、音频焦点与原子存盘实测 → **打标 `baseline-hw-correct`** |
| **Stage 3：单变量真机 A/B 优化** | **未开始** | 仅在 `baseline-hw-correct` 之后重烘离线缓存，逐项单独开启并真机度量性能/功耗/画质 |

## 关键参考（仅保留客观逆向事实）

- [pe_inventory.md](pe_inventory.md) — `Launch.exe` PE32 导出/段基线
- [vcomp_openmp_spec.md](vcomp_openmp_spec.md) — `VCOMP100` OpenMP 并发语义参考
- [config_registry_spec.md](config_registry_spec.md) — 原版画质/音频注册表极性（`0 = 最高/开`）
