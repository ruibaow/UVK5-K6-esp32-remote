# 电台侧 CAT 固件说明（本发布包的真实在用版本）

> 这份固件是**作者电台里实际在跑的、注入了 CAT 的版本**，不是网上随便下载的通用固件。
> 它和 `01_固件/` 里的 ESP32 固件是**两台设备、两份固件**，不要混。

> **机型与刷机前提**：**UV-K5 / UV-K6 / UV-K1 都能用**，但三款电台都要先刷入带 CAT 的固件（原厂固件没有 CAT）。本文件讲的是经典 UV-K5/K6（DP32G030）的 LOSEHU 固件。
> 如果你是 UV-K1 / K5 V3 / K6 V3（PY32F071），请看子目录 `Dondji_K1_V3/说明.md`——
> 那是基于 Dondji v5.3.1 中文固件的 CAT 注入版（K1 没有 losehu 移植；已编译+静态验证，未实机验证）。

---

## 1. 两种固件的分工（先厘清）

| 固件 | 跑在哪 | 角色 | 在哪 |
|---|---|---|---|
| ESP32 固件 v1.148 | ESP32-S3 N16R8 | CAT **主叫方**：发 `0x0801` 按键 / `0x0803` 抓屏 / `0x0527` RSSI 等命令 | `firmware/` |
| **本固件 LOSEHU132H_DOCK.bin** | UV-K5 电台（DP32G030） | CAT **被控方**：收命令、模拟按键、回屏幕/信号 | **本目录** |

两者必须**配对**才能工作：ESP32 发命令 + 电台识别并响应 = 完整的 CAT 远控。只刷 ESP32 不刷这个，电台不理它。

---

## 2. 这份固件是什么、怎么来的

- **来源**：基于 `losehu/uv-k5-firmware-custom 0.13.2` 源码，**编译时注入 CAT 能力**后打包而成。
- **注入方式**：不是手工改二进制，而是**改编译选项重新编译**——通过本目录的 `build_dock.py` 脚本：
  ```
  -DENABLE_DOCK              ← 启用 CAT/DOCK（0x0801 按键、0x0803 屏幕转储等）
  -DENABLE_UART              ← 启用串口（CAT 的通道）
  -DENABLE_UART_RW_BK_REGS   ← 启用读 BK4819 寄存器（0x0601，实时读频率）
  -DENABLE_CHINESE_FULL=4    ← 中文全字库
  -DENABLE_PINYIN / ENABLE_SPECTRUM / ENABLE_FMRADIO ...  ← 其他功能
  ```
- **版本标识**：`LOSEHU132H`（CHINESE_FULL=4 + PINYIN=1 的打包后缀），作者串 `LOSEHU`，版本串 `NOGIT`。
- **文件大小**：59,046 字节。
- **SHA-256**：`8f6bd485ae6e4132044ff6c91e4a632ad6020cc30843c96d568cf348478f378b`
- **生成时间**：2026-10-12 07:49（`build_dock.py` 07:46 编译，3 分钟后打包完成）。
- **本地同源副本**：`losehu_build/LOSEHU132H_pett.bin` 与本文件 hash 完全一致（同一份）。

### 为什么是它而不是标准 DOCK 固件

本项目 `radio_driver.cpp:448` 的 `handle_screen_frame()` 期望 `0x0803` 回包是 **`[Diff] + N×[byte][col][line]` 增量格式**，而 nicsure/losehu 官方 DOCK 固件的 `0x0803` 发的是 **1024 字节裸显存**，字节流对不上。这份 losehu 改编译版本经作者实机验证，屏幕镜像正常——**发布时请以这份为准**。

---

## 3. 刷入电台的方法

### ⚠️ 刷前必做：备份 EEPROM

本目录的 `电台原厂EEPROM备份_20261012.bin`（262,144 字节）是作者电台的原始 EEPROM 备份，**里面有校准数据**。你刷自己电台前，也要先备份自己的：

- 用 K5Web（`https://k5.vicicode.com/`）首页的备份功能，或
- 用 UVTools2 的 Dump Calibration Data 功能。

> 校准数据因机而异，**不要拿别人的备份刷进自己的电台**（会覆盖你的校准）。

### 刷机步骤

1. 准备 **K 头写频线**（USB-TTL，注意是 K 头/写频口，不是普通 Type-C 充电口）。
2. 打开 K5Web → 固件升级 → 协议选 **Official**（经典 UV-K5/K6 走这个）→ 选择本目录的 `LOSEHU132H_DOCK.bin`。
3. 让电台进入编程模式（关机状态下按特定键插线，具体看 K5Web 提示）。
4. 刷入，等待完成，重启电台。
5. 验证：ESP32 上电后串口日志出现 `[radio] 固件: 经典 DOCK`，WebUI 能看到电台屏幕镜像 → CAT 已通。

---

## 4. 怎么复现编译（可选，高级）

如果你要自己重新编译这份固件（比如换功能组合），本目录带了完整脚本：

- `build_dock.py` — 编译 + 打包脚本（Windows 下用 PlatformIO 的 arm-none-eabi 工具链，绕开 GNU make）
- `fw-pack.py` — losehu 固件的打包脚本（把 firmware.bin 加上作者/版本信息打包）

依赖：
- Python 3
- arm-none-eabi 工具链（arm-none-eabi-gcc / objcopy / size）：脚本会自动探测环境变量 `ARM_TOOLCHAIN_BIN`、
  PlatformIO 默认包目录 `~/.platformio/packages/toolchain-gccarmnoneeabi/bin`，以及系统 PATH；
  若都不在，请设置 `ARM_TOOLCHAIN_BIN` 指向工具链 bin 目录。
- losehu 0.13.2 完整源码：从 GitHub `losehu/uv-k5-firmware-custom` tag 0.13.2 获取，放到脚本同级目录。
  本仓库为控制体积只带注入脚本，不含上游完整源码（请遵守上游 GPL-3.0 许可证）。

运行：
```bash
python build_dock.py ship    # ship = DOCK + BKREGS + OZ 优化，产 LOSEHU132H.bin
```

脚本支持其他模式做 A/B 对比：`ref`（官方 H 版，无 DOCK）、`dock`（+DOCK）、`dockbk`（+DOCK+BKREGS）、`ship`（默认，最终发布版）。

---

## 5. 刷错固件的表现（排查用）

| 现象 | 原因 |
|---|---|
| ESP32 日志"无应答 / 固件 NONE" | 电台没刷 CAT 固件，或 K 头 TX/RX 接反 |
| 有 RSSI/电量但没屏幕镜像 | 电台固件开了 UART 但没开 DOCK，或 `0x0803` 是裸显存格式（非增量）→ 换本固件 |
| 屏幕镜像乱码/花屏 | 同上，`0x0803` 格式不匹配 |
| 按 PTT 不发射 | 发射期间串口被抓屏占用 → 检查 ESP32 侧 `app_core.cpp:289` 的 `!trx_tx` 门控是否还在 |
| 电台屏幕异常/白屏 | `ENABLE_DOCK` 的"无屏幕显示"特性，属正常，屏幕内容由 WebUI 镜像替代 |
