# 版权与第三方组件声明（NOTICE）

本项目（UV-K5 ESP32 Remote Controller，Designed by BI4IXO）自身代码采用 **GNU GPL-3.0 许可证**（见 `LICENSE`）。
项目中包含 / 参考了下列第三方开源组件与项目，其版权归各自作者所有，并按各自许可证执行。
请在使用、修改、再分发本项目时同时遵守这些条款；再分发本项目二进制时须按 GPL-3.0 同时提供完整对应源代码。

---

## 1. 编译期依赖的第三方库

| 组件 | 版本 | 许可证 | 版权 / 来源 | 许可证原文 |
|---|---|---|---|---|
| ESPAsyncWebServer | ^3.7（实际 3.12.1） | **LGPL-3.0** | esp32async/ESPAsyncWebServer | `third_party_licenses/ESPAsyncWebServer-LICENSE` |
| AsyncTCP | ^3.3（实际 3.6.1） | **LGPL-3.0** | esp32async/AsyncTCP | `third_party_licenses/AsyncTCP-LICENSE` |
| ArduinoJson | ^6.21（实际 6.21.6） | **MIT** | © 2014-2026 Benoit BLANCHON | `third_party_licenses/ArduinoJson-LICENSE.txt` |

> 说明：以上库通过 S3 环境 `platformio.ini` 的 `lib_deps` 由 PlatformIO 在编译时**联网自动拉取**，源码不随本仓库分发；编译时需保持联网（首次拉库）。许可证原文随附于 `third_party_licenses/`。
> LGPL 组件的使用以其原始许可证为准；本项目的源代码可自由使用不改变这些库的许可性质。

### 1.1 已随源码引入的 GPL-3.0 协议模块

本项目自 v1.118 起采用 GPL-3.0，并直接引入以下上游纯 C++ 协议模块（保持原文件、原版权与 GPL-3.0 许可，见 `firmware_source/src/aprs_vendor/LICENSE`）：

| 上游项目 | 引入模块 | 用途 | 许可证 | 链接 |
|---|---|---|---|---|
| oumike/platy-aprs | `src/ax25/*`、`src/aprs/*`、`src/kiss/*`、`src/util/geo.*` | AX.25 UI 帧与 TNC2 编解码、APRS 信息字段解析/编码、门控规则、SmartBeaconing、APRS-IS passcode、KISS 帧、地理计算 | **GPL-3.0** | https://github.com/oumike/platy-aprs |

本项目仅引入与硬件无关的协议层；其 LoRa / BLE / 显示屏 / GPS 硬件层未引入。Bell 202 AFSK 8kHz PCM 调制解调仍由本项目 `src/aprs_modem.cpp` 实现，以适配 ES8388 I2S 与 UV-K5 CAT 链路。

## 2. 曾参考但已从项目中移除的第三方代码

> 本项目早期实验过 SpeexDSP 降噪 / kissFFT，但实测 Speex NS 会把语音压到 63% 且带来瞬态尖峰，**已从音频链移除**，相关源码也不再随本仓库分发。此处保留致谢与许可证信息以尊重原作者。

| 组件 | 曾用于 | 许可证 | 版权 / 来源 |
|---|---|---|---|
| SpeexDSP 预处理器（preprocess.c / mdf 等） | 早期 RX 降噪实验，已移除 | **BSD-3-Clause** | © 2003-2006 Epic Games / Jean-Marc Valin（Speex 项目） |
| kissFFT（fftwrap / kiss_fft.c 等） | 早期音频 FFT 实验，已移除 | **BSD-3-Clause** | © 2003-2004 Mark Borgerding；© 2005-2007 Jean-Marc Valin |

> 原始许可证：https://github.com/xiph/speex （BSD-3-Clause）、https://github.com/eeeeeee/kissfft （BSD-3-Clause）

## 3. 构建与工具链

| 组件 | 用途 | 许可证 | 来源 |
|---|---|---|---|
| PlatformIO Core / espressif32 平台 | 编译框架 | Apache-2.0 / 平台各部分按其许可 | https://platformio.org / https://github.com/pioarduino/platform-espressif32 |
| Arduino-ESP32（3.x, IDF 5.5） | 嵌入式框架 | LGPL-2.1 / 各组件按其许可 | https://github.com/espressif/arduino-esp32 |
| ESP-IDF | 底层 SDK | Apache-2.0 | https://github.com/espressif/esp-idf |
| esptool | 固件烧录工具 | GPL-3.0 | https://github.com/espressif/esptool |

## 4. 电台侧 CAT 固件（radio_firmware/）

电台固件与 ESP32 固件是**两台设备、两套代码**，电台固件的版权与许可证归其原作者，本项目仅提供编译产物与注入脚本，并注明来源：

| 固件 | 适用机型 | 来源项目 | 许可证 | 链接 |
|---|---|---|---|---|
| LOSEHU132H_DOCK.bin | 经典 UV-K5/K6（DP32G030） | losehu/uv-k5-firmware-custom 0.13.2 | **GPL-3.0**（以原仓库为准） | https://github.com/losehu/uv-k5-firmware-custom |
| Dondji v5.3.1 CAT 注入版 | K1 / K5 V3（PY32F071） | EthanYan6/Dondji | **Apache-2.0**（仓库 LICENSE） | https://github.com/EthanYan6/Dondji ；文档站 https://ethanyan6.github.io/Dondji/ |

> `build_dock.py` / `fw-pack.py` 与 Dondji 的 `一键编译/` 脚本为对上游源码的编译 / 打包辅助脚本，请一并按上游许可证使用。
> 若再分发这些二进制固件，请确保满足其上游许可证（尤其 GPL 的源码提供义务）。

## 5. 本项目参考 / 致谢的社区项目

本项目在开发过程中参考了以下开源项目与资料的思想、协议定义或实现（未直接复制其代码库的，在此致谢；若有代码引用，已在源文件注释中标注）：

| 项目 | 参考内容 | 链接 | 许可证（以原仓库为准） |
|---|---|---|---|
| 小智 AI（xiaozhi-esp32） | ESP32-S3 + ES8388 的 I2S / I2C 驱动思路、引脚配置（MCLK/BCLK/WS/DOUT/DIN）与 V2.2.6 验证栈 | https://github.com/78/xiaozhi-esp32 | MIT |
| nicsure/QuanshengDock 及其固件 | CAT / DOCK 命令协议（0x0801 按键、0x0803 抓屏等）参考 | https://github.com/nicsure/QuanshengDock 、 https://github.com/nicsure/quansheng-dock-fw | 以原仓库为准 |
| egzumer/uv-k5-firmware | UV-K5 固件与 CAT / DOCK 行为参考 | https://github.com/egzumer/uv-k5-firmware | GPL-3.0 |
| losehu/uv-k5-firmware-custom | DOCK 固件、中文字库、CAT 命令行为参考 | https://github.com/losehu/uv-k5-firmware-custom | GPL-3.0 |
| EthanYan6/Dondji | K1 / V3 中文固件与 CAT 注入参考 | https://github.com/EthanYan6/Dondji | 以原仓库为准 |
| F4HWN 固件系列 | V3/Fusion 机型 DOCK 兼容性参考 | https://github.com/armel/uv-k5-firmware-custom-f4 | GPL-3.0 |
| K5Web（silenty4ng/k5web） | 电台刷机 / 备份流程参考（https://k5.vicicode.com/） | https://github.com/silenty4ng/k5web | 以原仓库为准 |
| DualTachyon | UV-K5 固件逆向 / 社区基础 | https://github.com/DualTachyon | 以原仓库为准 |
| esptool | 固件烧录与校验工具 | https://github.com/espressif/esptool | GPL-3.0 |
| Speex / kissFFT | 早期音频降噪与 FFT 实验，已移除（见第 2 节） | https://github.com/xiph/speex 、 https://github.com/eeeeeee/kissfft | BSD-3-Clause |

> 上表中"许可证"一栏为撰写时的常见许可，仅为提示；**实际以各项目仓库 LICENSE 文件为准**。如你发现任何标注不准确，欢迎提 Issue / PR 指正。

---

## 6. 自签证书说明

`firmware_source/src/tls_cert.h` 内含一份演示用自签名证书与私钥（域名 `uvk5.local`，由本地脚本生成）。
该私钥随源码公开，**仅用于局域网加密演示，不具备身份认证能力**。请勿用于公网或任何需要真实安全的场景，正式部署请自行生成替换。

---

如对许可证有任何疑问或发现遗漏，请联系项目作者（BI4IXO）或通过 GitHub Issue 反馈。
