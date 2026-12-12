# 如何给电台固件加入 CAT 功能

"CAT"在这里指**用电脑/ESP32 通过串口控制电台**（按键、设频、抓屏等）。在 UV-K5 开源固件生态里，这个功能叫 **DOCK**（源自 nicsure/QuanshengDock）。给固件加 CAT = 编译时启用 `ENABLE_DOCK`（和基础 `ENABLE_UART`）。

> 📘 **想要代码级细节？** 本目录另有 **`CAT代码逐行解析.md`**，把所有涉及 CAT 的代码（ESP32 侧协议栈/驱动 + 经典固件侧 `app/uart.c` + V3 固件侧实证）逐行列出并对照，含混淆表、命令码、CRC、按键/抓屏实现，以及 V3 自建 CAT 的两条路径。本文是操作指南，那篇是源码实证。

---

## 前提

- **K5 / K6 / K1 三款都能用，但都要先刷带 CAT 的固件**——原厂固件没有 CAT，ESP32 控制不了。
- **UV-K5 / UV-K6 经典版**（DP32G030/STM32 生态）：刷经典 DOCK 固件（本仓库 `radio_firmware/LOSEHU132H_DOCK.bin`，已实机验证，即插即用）。
- **UV-K1 / K5 V3 / K6 V3**（PY32F071）：官方 / 现成固件不含经典 DOCK 命令，**不能直接刷现成固件用**；本项目已做好 Dondji v5.3.1 的 CAT 注入版 `radio_firmware/Dondji_K1_V3/Dondji-v5.3.1-CAT注入.bin`（已编译+静态验证，未实机验证），刷入后即可完整使用。原理与移植过程见 `CAT代码逐行解析.md` 第 3 节。
- 刷机前**务必先备份 EEPROM 配置与校准数据**（K5Web 首页有备份功能）。

---

## 方式一：直接用现成 DOCK 固件（最简单，推荐新手）

不需要自己编译：

1. 到 `github.com/nicsure/quansheng-dock-fw` 的 releases 下载 QuanshengDock 配套固件（本项目协议就是对齐它的）。
2. 用 K5Web（`https://k5.vicicode.com/`）→ 固件升级 → 协议选 **Official** → 刷入电台。
3. 刷完用本项目 WebUI 验证：能看到 `[radio] 固件: 经典 DOCK (nicsure/losehu/egzumer)` 且屏幕镜像有画面，即 CAT 已可用。

---

## 方式二：本地编译 losehu 固件，勾选 DOCK（可控性最高）

### 2.1 环境准备

需要一个类 Unix 编译环境（WSL / Linux / MSYS2，Windows 原生可用 MSYS2）：

```bash
git clone https://github.com/losehu/uv-k5-firmware-custom.git
cd uv-k5-firmware-custom
# 安装 arm-none-eabi-gcc 工具链（Ubuntu 示例）
sudo apt install gcc-arm-none-eabi binutils-arm-none-eabi make
```

### 2.2 打开 CAT/DOCK 编译选项

编辑仓库根目录 `Makefile`，找到编译选项区，确认/加入：

```makefile
ENABLE_UART = 1       # 串口基础，必须的（没它无法通过 PC 配置电台）
ENABLE_DOCK = 1       # 允许通过电脑控制手台（就是 CAT），来自 nicsure/QuanshengDock
```

> losehu README 编译选项表原文：`ENABLE_DOCK | 允许通过电脑控制手台，无屏幕显示!`；`ENABLE_UART | 串口，没有这个,你就不能通过PC配置无线电！`

**注意**：`ENABLE_DOCK` 源码注释说"无屏幕显示"——开启 DOCK 后电台屏幕行为会变化（进入 DOCK 控制模式），这正是本项目需要的（屏幕内容通过 0x0803 抓取在 WebUI 显示）。

### 2.3 选择固件版本

Makefile 里还要选版本（LOSEHUxxx / xxxK / xxxH / xxxE 等，见 README 版本表）：
- 基础版 `LOSEHUxxx`（无需 EEPROM 扩容）就够用；
- 需要中文/频谱/多普勒等再选扩容版（K/H，需 1Mib/2Mib EEPROM）。

**DOCK 与这些功能可共存**，但固件体积/EEPROM 需求会变，刷前确认机器 EEPROM 容量。

### 2.4 编译

```bash
make
```

编译成功会在目录生成 `.bin` 固件（如 `losehu-uv-k5.bin`，具体文件名看 Makefile）。

### 2.5 刷入电台

用 K5Web 固件升级（Official 协议）或官方 CPS 把 bin 刷入电台。刷前备份，刷后验证。

---

## 方式三：K5Web 在线编译（无需本地环境）

losehu README 首页写有「**支持在线固件功能编译，无需安装编译环境！**」。

- K5Web 仓库当前开源代码里，在线编译入口未在主界面源码中明确暴露；此类功能可能在其配套服务/创意工坊中提供。
- **本次核查未能确认在线编译页可直接勾选 `ENABLE_DOCK` 的具体路径**（K5Web 官网未给出该页面，仓库源码也未定位到）。
- 如需使用，请到 K5Web 官网/QQ群（957225277 K5Web、201308015 固件）确认当前在线编译功能的位置与选项。

> 结论：**方式一、方式二是确定可行的**；方式三存在但本次未核实到具体操作入口，如实标注。

---

## 如何确认 CAT 已经加成功？

1. **串口日志**：ESP32 启动后 `pio device monitor` 看到 `[radio] 固件: 经典 DOCK (nicsure/losehu/egzumer)`。
2. **WebUI 屏幕镜像**：能看到电台 128×64 屏幕的实时位图（说明 0x0803 抓屏命令有效——这是 DOCK 能力的直接证据）。
3. **功能实测**：WebUI 调频、按 PTT 能发射、RSSI/电池有数值。

只要屏幕镜像能显示，CAT 就是通的。

---

## 常见坑

| 问题 | 说明 |
|---|---|
| 编译报 `ENABLE_DOCK undefined` | 用的固件分支太旧或不是 losehu/egzumer 系；换 nicsure 或新版 losehu |
| 刷完电台屏幕异常/白屏 | `ENABLE_DOCK` 的"无屏幕显示"特性，属正常；功能由 WebUI 镜像替代 |
| 有串口但抓不到屏 / 屏幕乱码 | **最常见**：标准 DOCK 固件（nicsure/losehu 官方）的 `0x0803` 发的是 1024 字节**裸显存**，而本项目 `handle_screen_frame()` 期望的是 `[Diff]+[byte][col][line]` **增量格式**。必须用 PvtTony 改制固件/PvtTony 配套固件，字节流才兼容（见 `CAT代码逐行解析.md` 2.1⑥） |
| 频率能改、PTT 不发射 | 检查发射期间串口是否被抓屏占用；本项目 `app_core.cpp:289` 已做 `!trx_tx` 门控保护，自行移植时别漏 |
| K1 / K5 V3 刷了 F4HWN 想用本项目 | **现成固件不即插即用**——F4HWN 的 `App/app/uart.c` 完全没有 0x0801/0x0803 命令。但串口底座（混淆表/帧头/CRC）相同，可自行移植 CAT，详见 `CAT代码逐行解析.md` 第 3 节 |
