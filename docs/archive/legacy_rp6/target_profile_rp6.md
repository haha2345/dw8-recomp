# 首发目标设备画像：Retroid Pocket 6（骁龙 8 Gen 2）

## 1. 硬件规格与适配优势

| 项目 | 规格 | 对本移植项目的利好 |
| :--- | :--- | :--- |
| **SoC / CPU** | Qualcomm Snapdragon 8 Gen 2 (ARM64-v8a: 1×X3 + 4×大核 + 3×能效核) | 强单核 + 充足大核，静态重编译后可直接把 OpenMP 线程池绑在大核群（建议 4 线程），彻底解决无双同屏百人 CPU 瓶颈 |
| **GPU** | **Adreno 740** | Mesa Turnip 生态支持度第一梯队，Vulkan 1.3/1.4 完备，运行 `dxvk-native` (D3D9) 非常成熟 |
| **散热** | 掌机内置主动散热风扇 | 长时间割草不降频，性能调优基线稳定 |
| **输入形态** | 原生实体双摇杆 + 十字键 + ABXY + L1/L2/R1/R2 + L3/R3 + Start/Select | **原生完美匹配《无双 7》手柄操作**，无需在首版花大量精力打磨复杂触控手势（触控仅作可选辅助） |
| **系统** | 类原生 Android（非三星 One UI） | 默认无三星 One UI 的 UBWC 驱动 quirk，但仍在设置里保留容错开关以兼容其他 8 Gen 2 设备 |

## 2. Adreno 740 Vulkan 驱动策略（`libadrenotools` + Turnip）

### 2.1 免 Root 加载
在 APK 启动阶段、调用任何 Vulkan / `dxvk-native` 初始化之前，集成 [`bylaws/libadrenotools`](https://github.com/bylaws/libadrenotools)，通过 `adrenotools_open_libvulkan(...)` 将 Turnip 的 `libvulkan_freedreno.so` 注入当前进程。

### 2.2 推荐驱动基线（待真机到货后 A/B 实测）
1. **稳定基线（默认内置候选）**：[`K11MCH1/AdrenoToolsDrivers`](https://github.com/K11MCH1/AdrenoToolsDrivers/releases) — **Mesa Turnip `v25.1.0-R2` / `v25.3.0`**
   - Adreno 740 上大量 D3D9/DXVK 游戏验证最稳的版本线，老 autotuner 极少出现管线回归。
2. **新版性能候选**：[`K11MCH1/AdrenoToolsDrivers`](https://github.com/K11MCH1/AdrenoToolsDrivers/releases) — **Mesa Turnip `v26.0.0-R6+`**
   - Vulkan 1.4 完整特性 + 更新的内存与管线编译优化。
3. **热切换机制**：APK 内预留驱动管理器，允许用户导入任意 `.adrenotools.zip`（如 Mr Purple / StevenMXZ / 最新 K11MCH1 Release）即时对比。

### 2.3 内置驱动与 DXVK 调试开关
| 环境变量 | 默认值（RP6） | 用途 |
| :--- | :--- | :--- |
| `TU_DEBUG` | 空（默认 `gmem`） | 出现渲染花屏/阴影异常时可切换为 `sysmem` 排障 |
| `FD_DEV_FEATURES` | 空 | 兼容三星 8 Gen 2 设备时可启用 `enable_tp_ubwc_flag_hint=1` |
| `DXVK_DISABLE_TIMELINE_SEMAPHORES` | `0`（提供开关） | 若某版 Turnip 出现同步卡顿/死锁时改为 `1` |
| `DXVK_HUD` | `0`（调试期 `fps,devinfo,drawcalls,memory`） | 真机性能分析 |
| `DXVK_STATE_CACHE_PATH` | 应用内部缓存目录 | 持久化着色器管线缓存，二次进图零卡顿 |

## 3. Retroid Pocket 6 实体手柄默认键位映射（对照《无双 7》官方键位）

| 游戏动作 | 手柄按键（标准 Xbox/XInput 布局） | 对应原版键盘默认键 |
| :--- | :--- | :--- |
| 角色移动 | 左摇杆 (LS) | W / A / S / D |
| 镜头旋转 | 右摇杆 (RS) | T / F / G / H |
| 普通攻击 | X（或按日式布局可切换） | J |
| 蓄力攻击 | Y | I |
| 无雙乱舞 / 确定 | B | L |
| 跳跃 / 取消 | A | M |
| 防御 / 视角回正 | L1 / LB | 左 Shift |
| 易武攻击 | R1 / RB | O |
| 召唤马匹 | L2 / LT | / |
| 觉醒 | R3（或 R2/RT 可自定义） | R |
| 切换小地图 | R2 / RT（或 Back/Select） | . |
| 暂停 / 菜单 | Start | , |
| 情报画面 | Select / Back | F1 |
| 方向键菜单 / 快捷 | D-Pad | 1 / 2 / 3 / Q |
