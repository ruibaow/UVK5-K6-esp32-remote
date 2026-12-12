# 电台 CAT 固件与 K5Web 机型确认

> 本文结论基于 2026-12-10 联网核查：K5Web 官网 (k5.vicicode.com)、其开源仓库 (github.com/silenty4ng/k5web) 源码、losehu 固件仓库 README、QuanshengDock 仓库 README，以及 K5Web 固件市场 API 实际拉取的 139 个固件条目。凡"未确认"处均如实标注。
>
> **2026-12-12 更新**：本项目已完成 K1 / K5 V3 / K6 V3 的 Dondji CAT 注入固件，`radio_firmware/Dondji_K1_V3/` 提供产物。因此本文早前"K1 不适用于本项目"的结论**已作废**——现结论是 **K5 / K6 / K1 三款都能用，但都要先刷对应 CAT 固件**（下文第三、五节已同步更新）。

## 一、两个概念先分清（最容易混淆）

| | 本项目（ESP32 远程控制器） | K5Web / k5.vicicode.com |
|---|---|---|
| 是什么 | 给 **ESP32-S3** 烧的固件 + WebUI | 给**对讲机**刷固件/写频的**网页工具** |
| 烧到哪 | ESP32-S3 开发板 | 对讲机（UV-K5/K6/K1 等） |
| 关系 | **依赖**电台里先有 CAT/DOCK 固件 | 用来把 CAT/DOCK 固件刷进电台 |

**要跑通本项目，两件事都要做**：① 用电台能用的方式（如 K5Web）给**电台**刷一个带 CAT/DOCK 的固件；② 给 **ESP32** 烧本项目固件。

---

## 二、本项目支持哪些电台固件？（源码实证）

从 `02_源码工程/src/radio_driver.cpp` 的 `detect_firmware()` 与 `uvk5_proto.h` 可确认，本项目识别两类电台固件：

| 类型 | 名称 | 典型固件 | 支持功能 |
|---|---|---|---|
| **UVK5_FW_CLASSIC** | 经典 DOCK | **nicsure / losehu / egzumer** 的 ENABLE_DOCK 固件（UV-K5/K6 V1，STM32 平台） | 完整：CAT 按键 0x0801、屏幕镜像 0x0803、VFO 读取、RSSI/ADC 等 |
| **UVK5_FW_V3** | V3 / Fusion dock | 部分 V3 固件 | 部分命令（0x0873 设频等），**不支持屏幕镜像**（源码明确 `0x0803 仅经典 DOCK`） |

**结论：三款机型（K5 / K6 / K1）都能用，但电台必须先刷带经典 DOCK CAT 命令的固件。** 经典 UV-K5/K6 用 losehu DOCK 版；K1 / K5 V3 / K6 V3 用本项目提供的 Dondji CAT 注入版——它注入后会被 ESP32 识别为经典 DOCK，因此同样支持完整功能（含屏幕镜像）。直接用现成的 V3/Fusion 原版固件则不满足此条件。

源码原文佐证：
- `radio_driver.cpp:270`：「经典 DOCK: 0x0514 -> 0x0515 会话初始化; nicsure / losehu / egzumer 的 ENABLE_DOCK 都支持」
- `radio_driver.cpp:465`：「屏幕转储仅支持经典 DOCK 固件」
- `radio_driver.cpp:333`：「[radio] 固件: 经典 DOCK (nicsure/losehu/egzumer)」

---

## 三、K5Web 支持哪些机型？刷机协议有几个？（源码实证）

K5Web 是开源项目 `silenty4ng/k5web`。其刷机页 `src/views/list/flash/index.vue` 源码中，刷机协议**只有三个单选项**：

```html
<a-radio value="Official">Official</a-radio>
<a-radio value="K1">K1</a-radio>
<a-radio value="UVE5">UVE5</a-radio>
```

对应逻辑：

| 协议 | 波特率 | 适用机型（依据源码与固件市场条目） |
|---|---|---|
| **Official** | 38400 | 泉盛 **UV-K5 / UV-K6** 经典版（原厂及第三方固件） |
| **K1** | 38400 | 泉盛 **UV-K1 / K5 V3 / K6 V3**（PY32F071 MCU 的新版机型） |
| **UVE5** | 115200 | 标识以 `UVE` 开头的固件版本（源码 `isUve5()` 判定 firmwareVersion 前缀），属较新的 UVE5 平台 |

### 关于 K10 —— 明确结论

**K5Web 不支持 K10，也没有任何 K10 机型/固件。** 核查过程：
- 刷机协议只有 Official/K1/UVE5 三项，无 K10；
- 固件市场 API 拉取全部 **139 个固件**，标题/描述中唯一含 "K10" 字串的是 `SI4732-A10` 芯片型号的一部分，**不是机型**。

> 如果用户手上是 K10，本项目与 K5Web 均无对应支持，无法确认可用。请勿凭"K1/K10 长得像"推断。

### 关于 K1 —— 明确结论（已更新）

**K1 能用，但必须刷本项目提供的 CAT 注入固件；K5Web 固件市场里的现成 K1 固件不能直接用。**
- K1 / K5 V3 / K6 V3 使用 **PY32F071** MCU，跑 F4HWN / Dondji 系列固件；这些**现成固件的 CAT 命令集与经典 DOCK 不同**（缺 `0x0801` 模拟按键、`0x0803` 抓屏），所以固件市场里那 23 个含 "K1" 的固件（F4HWN 5.x/6.0、原厂 7.02/7.03、GOGuFW 等）**不能直接用在本项目上**。
- 但 K1 的串口协议底座（混淆表 / 帧头 / CRC）与经典完全一致，缺的只是 DOCK 命令处理函数。**本项目已在 Dondji v5.3.1 中文固件基础上注入经典 DOCK 命令**，产物在 `radio_firmware/Dondji_K1_V3/Dondji-v5.3.1-CAT注入.bin`：已编译通过 + 静态验证，支持音频 / PTT / 屏幕镜像，ESP32 侧固件无需改动即可识别为经典 DOCK。
- 状态如实标注：该注入版**尚未实机验证**（作者手头无 K1 真机）；经典 UV-K5/K6 + LOSEHU132H_DOCK.bin 则是实机验证过的即插即用组合。详见 `radio_firmware/Dondji_K1_V3/说明.md` 与 `CAT代码逐行解析.md` 第 3 节。
- 一句话：**K5 / K6 / K1 都能用，前提都是先给电台刷入对应的 CAT 固件（见第五节）。**

---

## 四、K5Web 固件市场里的固件，能直接用于本项目吗？

固件市场（API：`k5ws.vicicode.cn/api/firmware/index`）共 139 个固件，主要是 LOSEHU、F4HWN、CEC、官方固件等。**判断能否用于本项目的唯一标准：是否是"经典 DOCK 固件"（带 ENABLE_DOCK 的 nicsure/losehu/egzumer 系）。**

| 固件类别 | 数量级 | 能否用于本项目 |
|---|---|---|
| LOSEHU 系列（132/132H/132E/118K 等，基于经典 DOCK） | 约 35 个 | ✅ 若编译时启用 DOCK/串口，可用于本项目 |
| F4HWN 系列（多为 K1/K5 V3 平台） | 约 32 个 | ❌ 平台/协议不同 |
| 官方固件（K5/K6/K1 原厂） | 若干 | ❌ 无 CAT/DOCK 能力 |
| CEC / TrueMDC / 其他衍生 | 若干 | ⚠️ 视底层是否经典 DOCK + 是否保留 DOCK 命令，**需逐个核实，不能一概而论** |

> **重要提醒**：固件市场里搜 "CAT"/"DOCK" 关键词命中数为 0——这些是给终端用户刷机用的成品固件，描述里通常不写 CAT/DOCK 字样。**"能不能用于本项目"取决于固件内部是否编译了 DOCK 命令处理，而非市场描述**。最稳妥做法见下一节。

---

## 五、推荐做法：给电台刷一个确定可用 CAT 的固件

> 先按机型选，再按下面方案刷。**K5 / K6 / K1 都能用，关键都在于电台里得有 CAT 固件。**

**经典 UV-K5 / UV-K6（DP32G030）**：

- **方案 A（最稳，已实机验证）**：用本仓库 `radio_firmware/LOSEHU132H_DOCK.bin`（losehu 0.13.2 + DOCK 注入编译），或用 **nicsure 官方 QuanshengDock 固件**（仓库 `github.com/nicsure/quansheng-dock-fw`，本项目协议就是对齐它的 0x0801 按键 / 0x0803 抓屏）。用 K5Web 的 **Official** 协议刷入。
- **方案 B**：用 **losehu 固件并确保启用 DOCK**（`github.com/losehu/uv-k5-firmware-custom`，编译时打开 `ENABLE_DOCK` + `ENABLE_UART`，见 `如何给固件加入CAT功能.md`）。官方预编译版是否默认带 DOCK 未明确标注，建议按方案 A 或用方案 C 确认。
- **方案 C**：自行编译，明确勾选 DOCK（见专门教程）。

**UV-K1 / K5 V3 / K6 V3（PY32F071）**：

- **方案 D（本项目提供）**：用 `radio_firmware/Dondji_K1_V3/Dondji-v5.3.1-CAT注入.bin`，在 Dondji v5.3.1 中文固件基础上注入经典 DOCK 命令。用 Dondji 官方刷机站或 K5Web 的 **K1** 协议刷入。已编译 + 静态验证，支持音频 / PTT / 屏幕镜像；**尚未实机验证**，刷前备份 EEPROM，详见 `radio_firmware/Dondji_K1_V3/说明.md`。现成 F4HWN / 原厂 K1 固件不能直接用。

---

## 六、刷机操作要点（K5Web）

1. 打开 `https://k5.vicicode.com/` → 先点「备份」保存配置与校准数据（**务必先备份**）。
2. 数据线连接电台与电脑，装好驱动，确认 COM 口。
3. 进入「固件升级」功能：电台需处于**升级模式**（一般关机状态下按特定键，屏幕熄灭、LED 常亮）；其他功能在正常模式连接。
4. 选择固件文件，右上角选对协议：UV-K5/K6 经典版选 **Official**，K1/V3 选 **K1**。
5. 点更新，等待完成，重启电台。
6.  Homepage 提示「当前在售两个硬件版本，第三方固件请先与商家确认可升级」——**刷前确认你的机器硬件版本**。

## 七、核查来源（可自行复核）

- K5Web 官网：https://k5.vicicode.com/
- K5Web 开源仓库：https://github.com/silenty4ng/k5web （刷机协议见 `src/views/list/flash/index.vue`）
- K5Web 固件市场 API：https://k5ws.vicicode.cn/api/firmware/index?server=1&limit=20&page=1
- LOSEHU 固件仓库：https://github.com/losehu/uv-k5-firmware-custom （编译选项表）
- QuanshengDock：https://github.com/nicsure/QuanshengDock 、固件 https://github.com/nicsure/quansheng-dock-fw
- UV-K1 拆机与刷机资料：https://www.mydigit.cn/thread-593573-1-1.html

> 说明：第三方站点内容可能变化，本文档记录的是 2026-12-10 的核查结果。K5Web 官网自述"至少维护至 2026-11-21"，实际仍在访问，但长期可用性请自行确认。
