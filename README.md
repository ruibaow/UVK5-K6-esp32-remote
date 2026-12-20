# UV-K5 ESP32 远程控制器

> 用一块 ESP32-S3 + 一块 ES8388，把泉盛 UV-K5 / K6 对讲机变成可用手机或浏览器远程操作的网络电台。

**本次大更新：语音从 WSS 升级为 WebRTC/Opus 实时通话，并把 ES8388 模拟前端增益提到 +24dB，根治了对讲机声音发颤、电子音的问题。**

当前版本：固件 **v1.113**（`ESP32-ES8388-RADIO-v1.113-WebRTC-PGA24dB.bin`）、安卓客户端 **v1.12**（`apk/UVK5Remote-v1.12.apk`）。

---

## 能做什么

- 网页或 App 远程按键、PTT 发射、实时双向语音、电台屏幕镜像
- 语音走 WebRTC/Opus（低延迟），WSS 只做信令与控制，断线自动回退
- HTTPS + 访问口令（默认 `uvk5admin`）、一键配网、掉线自愈

> **前提**：电台必须先刷带 CAT/DOCK 的固件（原厂没有 CAT，ESP32 控制不了），ESP32 再烧本项目固件。两台设备、两套固件。

---

## 硬件接线（一步一步）

### 物料

| 物料 | 规格 | 说明 |
|---|---|---|
| ESP32-S3 开发板 | **N16R8**（16MB Flash + 8MB PSRAM） | 必须这个型号 |
| ES8388 音频模块 | 带 NS4150B 功放、I2S 引脚引出 | 实测 I2C 地址 0x10 |
| UV-K5 / K6 对讲机 | 已刷 CAT 固件 | 见下文 |
| K 头线 | 2.5mm 三芯 + 3.5mm 三芯，尾部散线 | 成品写频线引不出音频 |
| 电阻 / 电容 | 1kΩ ×1、1µF ×2 | 串口 RXD 保护、音频隔直 |

### 接线总图

![接线示意图](assets/接线示意图.svg)

> 三台设备、四组线：**CAT 串口（PTT 走 CAT 命令）+ I2S 音频 + I2C 控制 + 模拟音频**，外加**三者共地**。图中编号 ①~⑥ 对应下面每一步。

### 第 1 步：先接公共地（GND）

把 **ESP32 GND、ES8388 GND、电台 GND（2.5mm 底套）** 三者连到一起。

> 全系统 GND 只有这一根，从 2.5mm 底套引出。它同时给串口做电平参考、给音频做回流。**不要画成"串口地""音频地"两根，也不要给 GND 串电容。**

### 第 2 步：ESP32 ↔ ES8388（I2C 控制 + I2S 音频）

| ES8388 模块脚 | ESP32-S3 GPIO | 说明 |
|---|---|---|
| SDA / SCL | **14 / 13** | I2C 控制 |
| MCLK | **12** | 主时钟 |
| BCK | **11** | 位时钟 |
| WS | **9** | 字选择 |
| DIN（模块数据入） | **10** | S3 的 DOUT，**发送** |
| DOUT（模块数据出） | **46** | S3 的 DIN，**接收** |
| PA_EN（功放使能） | **3** | 高电平开启 |
| VCC / GND | **5V / GND** | 模块必须 5V 供电 |

> **收发方向别接反**：GPIO10 是 S3 发给 ES8388，GPIO46 是 S3 从 ES8388 收。接反会 RX 完全无声（源码里专门修过这个坑）。不同厂家模块丝印 DO/DI 方向不统一，认准收发方向即可。

### 第 3 步：ESP32 ↔ 电台（CAT 串口，PTT 走 CAT）

K 头是两个插头：**2.5mm（小）** 和 **3.5mm（大）**。记住一句话：**GND 只在 2.5mm 底套上，3.5mm 没有 GND。**

| 插头 | 触点 | 功能 | 接到哪里 |
|---|---|---|---|
| 2.5mm | 尖端 Tip | AF 音频输出（电台→） | 经 1µF → ES8388 **LIN2/RIN2** |
| 2.5mm | 中环 Ring | 电台 **TXD** | S3 **GPIO4** |
| 2.5mm | 底套 Sleeve | **GND** | 公共地（第 1 步） |
| 3.5mm | 尖端 Tip | MIC 偏置 +V | **悬空，千万别接** |
| 3.5mm | 中环 Ring | MIC 输入（→电台） | ES8388 **LOUT2/ROUT2** 经 1µF |
| 3.5mm | 底套 Sleeve | 电台 **RXD** | S3 **GPIO5**，建议串 1kΩ 保护 |

- 串口交叉接：**GPIO4 ← 电台 TXD，GPIO5 → 电台 RXD**。
- PTT 走串口 CAT 命令 `0x0801`，**不需要外接 PTT 线**；3.5mm 底套只接 RXD。
- 部分批次是单线串口：若串口无反应，把 GPIO5 从 3.5mm 底套改接 **2.5mm 中环**（与 GPIO4 同节点），固件两种都支持。

### 第 4 步：接音频（两条独立的路）

- **听电台**：电台 AF → 1µF → ES8388 **LIN2/RIN2** → I2S → S3 → WebRTC → 浏览器/App
- **对电台说话**：麦克风 → WebRTC → S3 → I2S → ES8388 **LOUT2/ROUT2** → 1µF → 电台 MIC
- 板载功放接在 LOUT2/ROUT2 上，只服务 TX 和本地喇叭，**不在 RX 链路上**

> 若 K 头直听很干净、但经 ES8388 采集有明显噪声：在 **RX 这一路**串一个 1:1 音频隔离变压器（如 ED8），噪声即可消除；TX 一路不用加。接法：次级出接 ES8388 LINE IN，初次级公共端短接后接唯一的 GND，1µF 隔直保留。

### 接线红线

1. ESP32 GPIO 只耐 3.3V：电台电池（7.4V）、3.5mm 尖端 +V、喇叭功放直出，**一律不接**。
2. 三者必须共地，否则串口乱码、音频无声。
3. 焊接 / 插拔都在**断电状态**下进行。

### 按顺序上电自检

1. 只接 GND + GPIO4 + GPIO5，串口应打印 `[radio] 固件: 经典 DOCK`，确认电台识别。
2. 再加 ES8388 的 I2C/I2S/5V，串口打印 `chip id=0x83 0x89`，确认 codec 识别。
3. 最后接音频线，进 WebUI 调接收增益（默认 0.8×，范围 0~2）、按 PTT 实测双向语音。

---

## 开始使用

### 1. 给电台刷 CAT 固件

原厂固件没有 CAT，必须刷：

| 机型 | 电台固件 | 状态 |
|---|---|---|
| UV-K5 / K6 经典版 | `radio_firmware/LOSEHU132H_DOCK.bin` | 已实机验证 |
| K5/K6 V3、K1（PY32F071） | `radio_firmware/Dondji_K1_V3/` 内 CAT 注入版 | 已编译 + 静态验证 |

刷机前**先备份自己的 EEPROM**（每台机器独有的校准数据），方法见 `radio_firmware/电台CAT固件说明.md`。

### 2. 给 ESP32 烧录

```bash
# 升级（保留 WiFi/NVS）：只写 app 分区
esptool.py --port COM9 --baud 921600 write_flash 0x10000 \
  firmware/ESP32-ES8388-RADIO-v1.113-WebRTC-PGA24dB.bin
```

全新板需先烧 bootloader + 分区表（factory 镜像），可用源码自行编译生成。

### 3. 配网

首次上电进 AP 热点 `UVK5-XXXXXX`（无密码）→ 浏览器打开 `http://192.168.4.1` → 设置 WiFi 和口令 → 之后访问 `https://<设备IP>`。自签证书告警选"高级 → 继续"。

### 4. 听语音

语音走 WebRTC，两种客户端任选：

- **浏览器**：打开设备 HTTPS 主页，允许麦克风权限即可通话。
- **安卓 App**：安装 `apk/UVK5Remote-v1.12.apk`，填入设备地址连接。App 连接时会读取设备当前增益，不会覆盖网页上已调好的值。

---

## 从源码编译

```bash
cd firmware_source
pio run -e esp32s3_n16r8
```

- 需要 PlatformIO + pioarduino 的 espressif32_idf5 平台（Arduino 3.x / IDF 5.5），首次编译需联网。
- `lib_deps`（ESPAsyncWebServer / AsyncTCP / ArduinoJson）编译时联网拉取。
- WebRTC 依赖的 `components/`（esp_peer / esp_audio_codec / esp_libsrtp）源码已随包提供，**已剔除预编译 `.a` 库**，首次编译会自动重建；`managed_components/` 由 ESP-IDF 组件管理器联网拉取（本包 `idf_component_manager.yml` 配了国内加速端点）。
- `scripts/gen_assets.py` 在构建前把 `data/web/*` 内联为 `src/generated/web_assets.h`。

产物在 `.pio/build/esp32s3_n16r8/firmware.bin`。

---

## 安全说明

1. HTTPS 证书自签名、私钥公开，**只保证局域网加密传输，不提供身份认证**，不要用于公网或生产环境。
2. 默认口令 `uvk5admin`，配网时请改掉。
3. 电台 EEPROM 备份因人而异，不要刷别人的。
4. 请遵守业余无线电法规：合法呼号、频段、功率。

---

## 目录

```
README.md          本文件
assets/            接线示意图、WebUI 截图、演示视频
firmware/          ESP32 固件 bin（当前推荐 v1.113）
apk/               安卓客户端 v1.12
firmware_source/   ESP32 完整 PlatformIO 工程（含 WebRTC 组件源码）
radio_firmware/    电台侧 CAT 固件 + 说明
docs/              接线 / 物料 / 烧录 / CAT 解析等详细文档
NOTICE.md          第三方组件来源与许可证
```

## 许可

本项目代码 MIT（见 `LICENSE`），第三方组件按各自许可证（见 `NOTICE.md` 与 `third_party_licenses/`）。
WebUI 署名：**Designed by BI4IXO**。
