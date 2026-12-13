# UV-K5 ESP32 Remote Controller

> Designed by **BI4IXO**

用一块 **ESP32-S3** 开发板 + 一块 **ES8388 音频 CODEC**，把 **泉盛 UV-K5 / K6 / K1 / K10 Pro 对讲机**改造成可通过手机 / 浏览器远程操作的网络电台：远程调频、PTT 发射、实时双向语音、电台屏幕镜像。ESP32 独立运行，不需要电脑常开。

> [!IMPORTANT]
> **机型与刷机前提（务必先读）**：**UV-K5、UV-K6、UV-K1、UV-K10 Pro 都能用**，都支持本项目的完整远控功能。
> 但有一个硬性前提——**电台侧必须先刷入带 CAT/DOCK 的固件**，原厂固件没有 CAT，ESP32 无法控制；同时 **ESP32 侧也要烧入本项目固件**。
> 两台设备、两套固件，缺一不可。详见下方「给电台刷 CAT 固件」与「给 ESP32 烧录」。
> K5/K6 与 K1 的 CAT 固件已实机/静态验证；**K10 Pro 的 TonTo CAT 注入版仅编译 + 静态验证，未实机验证**。

本项目适合业余无线电（火腿）爱好者做远程电台 / 车内电台 / 山区中继的探索，请遵守当地无线电法规，使用合法呼号与频段。

---

## 功能

- 网页远程控制对讲机按键（数字键、F1/F2、菜单、上下、退出、扫描等）与 PTT 发射
- 电台屏幕实时镜像到网页
- 8 kHz 双向语音：浏览器麦克风 → ESP32 → 电台 MIC；电台音频 → ESP32 → 浏览器
- HTTPS 访问 + 访问口令（默认 `uvk5admin`，首次配置可改）
- Web Audio 播放，RX 固定增益 + 软限幅（默认 8×，AGC 默认关闭），WebUI 内可调接收增益 1~20
- 一键配网（AP 热点 `UVK5-XXXXXX`），WiFi 配置保存在 NVS
- 掉线重连、两级 PTT 模式（点动 / 自锁）、看门狗保护

## 效果展示

**浏览器 WebUI**（屏幕镜像 + 全键位 + PTT + 接收增益，手机实测）：

<img src="assets/webui-preview.jpg" width="360" alt="WebUI 界面截图">

**实物连接**（UV-K5 + ESP32-S3 + ES8388，尾部散线按触点焊接）：

<img src="assets/hardware-setup.jpg" width="360" alt="实物接线照片">

**运行演示视频**（点开观看，GitHub 会在文件页内播放）：

[▶ 点击观看演示视频 demo.mp4](assets/demo.mp4)

## 系统结构

```
[手机/浏览器] --HTTPS+WSS--> [ESP32-S3 + ES8388] --CAT串口(UART)--> [UV-K5/K6/K1/K10 Pro 电台]
                                    |                                    |
                                  I2S/LINE IN/OUT                  射频发射/接收
                                    |                                    |
                              麦克风 / 喇叭                         天线
```

- ESP32 通过 **CAT 串口** 发送 `0x0801` 按键、`0x0803` 抓屏等命令控制电台。
- 电台必须刷入 **支持 DOCK/CAT 的固件**（见下文"电台侧固件"），原厂固件没有 CAT。
- 音频：电台 SPK → ES8388 LINE IN → I2S → ESP32 → WSS → 浏览器；反向为浏览器 → ESP32 → ES8388 DAC → 电台 MIC。

---

## 目录结构

```
.
├── LICENSE                        MIT 许可证（本项目代码）
├── NOTICE.md                      版权与第三方组件声明（务必先读）
├── README.md                      本文件
├── .gitignore
├── assets/                        展示素材（WebUI 截图 / 实物接线照 / 演示视频）
├── firmware/                      编译好的 ESP32 固件（bin）
│   ├── ESP32-ES8388-RADIO-v1.67-JITTERGAIN.bin  ★ 当前推荐：根治接收顿挫 + 增益默认 8×/AGC 关闭
│   ├── ESP32-ES8388-RADIO-v1.66-SIGNED.bin      历史版本（含 Designed by BI4IXO 署名）
│   └── ESP32-ES8388-RADIO-v1.66-NFLOCK.bin      历史版本
├── firmware_source/               ESP32 完整 PlatformIO 工程（可直接编译）
│   ├── platformio.ini
│   ├── src/  data/web/  scripts/   （依赖库由 lib_deps 联网自动拉取，不含 lib/ 副本）
│   └── docs/                      工程内说明
├── radio_firmware/                电台侧 CAT 固件 + 注入脚本 + 说明（机型都需刷这里对应的固件）
│   ├── LOSEHU132H_DOCK.bin        经典 UV-K5 / UV-K6（DP32G030）用 · 已实机验证
│   ├── Dondji_K1_V3/              UV-K1 / K5 V3 / K6 V3（PY32F071）用 · 已编译+静态验证
│   ├── UV-K10-Pro_TonTo/          UV-K10 Pro（PY32F071）用 · TonTo CAT 注入版，未实机验证
│   └── 电台CAT固件说明.md
├── docs/                          接线 / 物料 / 烧录 / CAT 解析 / 新手教程等
└── third_party_licenses/          第三方开源许可证原文
```

---

## 快速开始

### 1. 硬件

核心物料（详见 `docs/硬件物料清单.md`、`docs/硬件接线图文指南.html`）：

- ESP32-S3 N16R8 开发板（16 MB Flash + 8 MB PSRAM）
- ES8388 音频模块（带 NS4150B 功放）
- 泉盛 **UV-K5 / UV-K6 / UV-K1 / UV-K10 Pro 任一对讲机**（都能用，但都要刷对应 CAT 固件，见下一步）
- 2.5 mm 三芯线 + 3.5 mm 三芯线各一根（尾部散线，串口与音频按触点焊接）
- 少量电阻（PTT 用 1 kΩ）与导线

#### 接线总览（三台设备、四组线）

ESP32-S3 是大脑（发 CAT 命令 + 跑 WebUI），ES8388 是耳朵和嘴（音频编解码），电台是被控对象。三者之间一共四组线：**CAT 串口 + I2S 音频 + 模拟音频 + PTT**，外加**三者共地**。

```mermaid
graph LR
    B[浏览器 / 手机<br/>HTTPS + WSS]
    S["ESP32-S3 N16R8<br/>CAT 主叫 + WebUI"]
    E["ES8388 音频模块<br/>I2C 配置 + I2S 音频"]
    R["UV-K5 / K6 / K1 / K10 Pro 电台<br/>刷 CAT/DOCK 固件"]

    B <-->|WiFi| S
    S -->|"I2C: SDA=14 SCL=13"| E
    S <-->|"I2S: MCK=12 BCK=11 WS=9<br/>DOUT=10 DIN=46"| E
    S <-->|"CAT 串口<br/>GPIO4←TXD GPIO5→RXD"| R
    S -->|"PTT: GPIO15→1kΩ"| R
    E <-->|"模拟音频经 K 头<br/>AF→LIN2 / LOUT2→MIC"| R
    S ---|GND| E
    S ---|GND| R
```

#### ① ESP32-S3 ↔ ES8388（I2C 控制 + I2S 音频）

| 功能 | ES8388 模块脚 | ESP32-S3 GPIO | 说明 |
|---|---|---|---|
| I2C 控制 | SDA / SCL | **14 / 13** | 模块 I2C 地址实测 0x10 |
| I2S 主时钟 | MCK | **12** | MCLK = 2.048 MHz（8 kHz × 256） |
| I2S 位时钟 | BCK | **11** | |
| I2S 字选择 | WS | **9** | |
| I2S **发送** | 模块数据**输入** DIN/DI | **10** | S3 DOUT → 模块输入 |
| I2S **接收** | 模块数据**输出** DOUT/DO | **46** | S3 DIN ← 模块输出 |
| 功放使能 | PEN（NS4150B） | **3** | 高电平开启 |
| 电源 | VCC / GND | **5V / GND** | 模块需 5V 供电 |

> **DO / DI 丝印歧义**：各厂家模块丝印方向不统一，认准**收发方向**即可——GPIO10 是 ESP32 发送脚接模块输入，GPIO46 是 ESP32 接收脚接模块输出（对应源码 `audio_io_s3.cpp` 的 `.dout=10 / .din=46`）。

#### ② ESP32-S3 ↔ 电台（K 头串口 + PTT）

K 头是两个插头：**2.5mm（小）** 和 **3.5mm（大）**。关键记忆点：**GND 只在 2.5mm 底套，3.5mm 上没有 GND。**

| 插头 | 触点 | 功能 | 接到哪里 |
|---|---|---|---|
| 2.5mm | 尖端 Tip | AF 音频输出（电台→S3） | 经 1µF 隔直电容 → ES8388 **LIN2/RIN2** |
| 2.5mm | 中环 Ring | 电台串口 **TXD** | S3 **GPIO4**（RX） |
| 2.5mm | 底套 Sleeve | **GND（公共地）** | S3 GND + ES8388 GND |
| 3.5mm | 尖端 Tip | MIC 偏置 +V | **悬空，千万别接** |
| 3.5mm | 中环 Ring | MIC 输入（S3→电台） | ES8388 **LOUT2/ROUT2** 经 1µF 隔直电容 |
| 3.5mm | 底套 Sleeve | 电台 **RXD**，兼作 **PTT** | S3 **GPIO5**（经 1kΩ）；PTT 用 GPIO15 经 1kΩ 接同节点 |

> 部分 UV-K5 批次是单线半双工串口：若串口无反应，把 GPIO5 从 3.5mm 底套改接 **2.5mm 中环**（与 GPIO4 同节点），固件两种都支持。

#### ③ 音频链路（两条独立的路）

- **RX 听电台**：电台 K 头 AF → 1µF 隔直 → ES8388 **LIN2/RIN2** → I2S → S3 → WSS → 浏览器 WebAudio
- **TX 对电台说话**：浏览器麦克风 → WSS → S3 → I2S → ES8388 **LOUT2/ROUT2** → 1µF 隔直 → K 头 MIC
- 板载 NS4150B 功放接在 LOUT2/ROUT2 上，只服务 TX / 本地喇叭，**不在 RX 链路上**

#### 接线红线（必读）

1. **ESP32 所有 GPIO 只耐 3.3V**：电台 BAT+（约 7.4V）、3.5mm 尖端 +V、喇叭功放直出**绝不接 ESP32 / CODEC**。
2. **必须共地**：S3 GND + ES8388 GND + 电台 GND 三者连通，否则串口乱码、音频无声。
3. **PTT 线不能直接接 GND**（等于一直发射），必须由 GPIO15 经 1kΩ 控制（低电平发射、高阻释放，不需要三极管）。
4. **断电操作**：所有焊接 / 插拔都在电台与 ESP32 断电状态下进行。

> 高清大图版（含 K 头引脚剖面图、音频链路流程图、故障排查表）见 **`docs/硬件接线图文指南.html`**（双击用浏览器打开）；纯文字版见 `docs/接线指南.md`。引脚定义以 `firmware_source/platformio.ini` 的 `[env:esp32s3_n16r8]` 为准。

### 2. 给电台刷 CAT 固件（硬性前提，K5/K6/K1 都要做）

**四款机型都能用，但原厂固件都不支持 CAT，ESP32 无法控制，必须先刷入对应固件。** 按机型选择：

| 你的机型 | 电台要刷的固件 | 适配状态 |
|---|---|---|
| **UV-K5 / UV-K6 经典版**（DP32G030） | `radio_firmware/LOSEHU132H_DOCK.bin` | ✅ 作者实机验证，完整可用（含屏幕镜像） |
| **UV-K1 / K5 V3 / K6 V3**（PY32F071） | `radio_firmware/Dondji_K1_V3/Dondji-v5.3.1-CAT注入.bin` | ✅ 已编译 + 静态验证，支持音频/PTT/屏幕镜像；尚未实机验证 |
| **UV-K10 Pro**（PY32F071） | `radio_firmware/UV-K10-Pro_TonTo/TonTo-v1.0.2-CAT注入.bin` | ⚠️ 已编译 + 静态验证，支持音频/PTT/屏幕镜像；**未实机验证** |

> 注：K1 走的是 Dondji v5.3.1 中文固件基础上注入经典 DOCK 命令（因为 K1 没有 losehu 移植）；K10 Pro 走 TonTo v1.0.2（基于 F4HWN Fusion v7）注入同样的命令。注入细节、刷机方法分别见 `radio_firmware/Dondji_K1_V3/说明.md`、`radio_firmware/UV-K10-Pro_TonTo/说明.md`；经典机型见 `radio_firmware/电台CAT固件说明.md`。

刷机前**务必先备份自己的 EEPROM**（内含每台机器独有的校准数据），方法见 `radio_firmware/电台CAT固件说明.md`。这些固件的来源与许可证见 `NOTICE.md`，请尊重原作者。

### 3. 给 ESP32 烧录

用 [esptool](https://github.com/espressif/esptool)：

```bash
# 全新板：烧完整镜像 @0x0（含 bootloader + 分区表 + app）
esptool.py --port COM9 --baud 921600 write_flash 0x0 firmware/firmware.factory.bin

# 已刷过升级：只写 app @0x10000，保留 WiFi/NVS
esptool.py --port COM9 --baud 921600 write_flash 0x10000 \
  firmware/ESP32-ES8388-RADIO-v1.67-JITTERGAIN.bin
```

> **v1.67 改动**（相对 v1.66）：给 WSS socket 开启 `TCP_NODELAY`，根治 RX 音频帧"成簇到达"造成的听感顿挫；RX 默认固定增益从 15× 降为 8×、AGC 默认关闭（接线改用隔直后底噪已很低，AGC 反而降信噪比）。WebUI / App 增益滑块上限从 50 收窄到 20，个位数可精调。需要时仍可通过运行时命令 `set_agc on:1` 开回 AGC、用 `set_rxgain` 调大增益，完全可回退。

`firmware.factory.bin` 未随仓库提供时，可用源码自行编译生成（见下）。Windows 用户也可以用发布包里的图形化工具箱。

### 4. 配网使用

首次上电进 AP 热点 `UVK5-XXXXXX`（无密码）→ 浏览器打开 `http://192.168.4.1` → 设置 WiFi 与访问口令 → 之后用 `https://<设备IP>` 访问。浏览器会提示自签证书告警，选"高级 → 继续"即可（详见"安全说明"）。

---

## 从源码编译

```bash
cd firmware_source
pio run -e esp32s3_n16r8
```

依赖：PlatformIO + **pioarduino 的 espressif32_idf5 平台**（Arduino 3.x / IDF 5.5）。

- 本仓库 `platformio.ini` 中 `platform` 一行用的是 pioarduino 的官方 GitHub 地址（`https://github.com/pioarduino/platform-espressif32.git`），**换机器无需改路径，但首次编译需联网**；若要离线编译，可改成你本机已装好的 IDF5 平台路径。
- **依赖库不随仓库分发**：`ESP32Async/ESPAsyncWebServer ^3.7.0`、`ESP32Async/AsyncTCP ^3.3.2`、`bblanchon/ArduinoJson ^6.21.5` 由 `lib_deps` 在编译时联网自动拉取，**首次编译请保持联网**（之后走缓存）。仓库里没有 `lib/` 本地副本，这是刻意精简，不是缺文件。
- `scripts/gen_assets.py` 在构建前自动把 `data/web/*` 内联为 `src/generated/web_assets.h`。

编译产物在 `.pio/build/esp32s3_n16r8/firmware.bin`。

---

## 安全说明（重要）

1. **HTTPS 证书是自签名的，私钥是公开的。** 仓库 `src/tls_cert.h` 里内联了一份演示用自签证书与私钥（域名 `uvk5.local`）。这份私钥随源码和固件公开，**只保证局域网"加密传输"，不提供任何身份认证，绝对不能用于公网或生产环境**。正式使用请自行生成并替换证书/私钥。
2. **默认访问口令是 `uvk5admin`**，请在配网时改成自己的口令；不要把设备直接暴露到公网。
3. **电台侧 EEPROM 备份因人而异**，不要拿别人的备份刷进自己的电台，会覆盖校准数据。
4. 请遵守业余无线电法规：合法呼号、合法频段、发射功率限制，避免干扰他人。

---

## 已知限制

- 屏幕镜像需要电台固件按经典 DOCK 增量格式回传显存（`[Diff]+[byte][col][line]`）：本仓库的 LOSEHU132H_DOCK.bin（经典 K5/K6）、Dondji CAT 注入版（K1/V3）、TonTo CAT 注入版（K10 Pro）都满足；直接用现成的 V3 / Fusion 原版固件则不支持。
- 发射期间固件暂停抓屏（把串口让给 PTT 保护），因此镜像不会显示发射横条，松手后恢复——设计取舍，非故障。
- 全程 8 kHz 语音，匹配对讲机 300–3400 Hz 话音带宽。
- 局域网 WSS 单连接（新连接接管旧连接）。

---

## 致谢与开源协议

本项目站在众多开源项目肩上，详见 **`NOTICE.md`**：ESPAsyncWebServer / AsyncTCP（LGPL-3.0）、ArduinoJson（MIT）、Speex / kissFFT（BSD）、esptool，以及 losehu、QuanshengDock、egzumer、Dondji、F4HWN / TonTo、K5Web、小智 AI 等社区项目。感谢各位原作者。

本项目自身代码采用 **MIT 许可证**（见 `LICENSE`）；第三方组件按各自许可证执行，随附原文于 `third_party_licenses/`。

WebUI 署名：**Designed by BI4IXO**。
