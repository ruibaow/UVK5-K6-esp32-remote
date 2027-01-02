# UV-K5 ESP32 远程控制器

ESP32-S3 + ES8388，把泉盛 UV-K5 / K6 变成手机或浏览器可远程操作的网络电台。

当前版本：固件 **v1.151**（`firmware/ESP32-ES8388-RADIO-v1.151-WebRTC.bin`）、安卓客户端 **v1.20**（`apk/UVK5Remote-v1.20.apk`）。

## 硬件接线已改（重要）

**从 v1.143 起，RX 音频改为直连。老接线必须改，否则声音破、失真或没声。**

| 链路 | 现在怎么接 | 以前怎么接 |
|---|---|---|
| RX（听电台） | K 头 2.5mm 尖端 AF **直连** ES8388 LIN2/RIN2 | 串 1µF 或隔离变压器 —— **全部拆除** |
| TX（对电台说） | ES8388 LOUT2/ROUT2 经 **1µF** 接 K 头 3.5mm 中环 MIC | 不变 |

原因：K 头 AF 带 3.9V 直流工作点。串电容或变压器会切断直流通路，导致波形不对称、电平骤降、破音。直连最干净。AF 线上可串 1k~2.2kΩ 限流电阻（不隔直）。

### 接线速查

| 电台 K 头 | 接到 |
|---|---|
| 2.5mm 尖端 AF | ES8388 LIN2/RIN2（直连，无电容/变压器） |
| 2.5mm 中环 TXD | S3 **GPIO4** |
| 2.5mm 底套 GND | 公共地 |
| 3.5mm 尖端 +V | **悬空，不接** |
| 3.5mm 中环 MIC | ES8388 LOUT2/ROUT2 经 **1µF** |
| 3.5mm 底套 RXD | S3 **GPIO5**（串 1kΩ） |

ESP32 ↔ ES8388：SDA **14**、SCL **13**、MCLK **12**、BCK **11**、WS **9**、DOUT **10**（S3 发）、DIN **46**（S3 收）、PA_EN **3**、VCC **5V**。

三者共地（S3 GND + ES8388 GND + K 头 2.5mm 底套）。PTT 走串口 CAT 命令，无需外接 PTT 线。

红线：GPIO 只耐 3.3V，禁止接 7.4V 电池、3.5mm +V、喇叭功放直出；断电焊接。

详细步骤和示意图见 `docs/接线指南.md`、`docs/硬件接线图文指南.html`、`assets/接线示意图.svg`，物料见 `docs/硬件物料清单.md`。

## 本次更新（v1.144 ~ v1.151）

- **APK v1.20**：WebRTC 连通时真正停止 WSS 播放通道，避免双路音频叠加产生强噪音。
- **APK v1.19**：修复静噪门控开关状态回填触发反馈环，导致开关自开合与音频卡顿。
- **v1.151**：ES8388 初始化检查 I2C 写结果并读回校验；TX 态巡检 DAC 状态，异常才幂等恢复，解决开机偶发 TX 无声。
- **v1.150**：RX 加 50Hz + 100Hz 双陷波，消除直连后的工频嗡声（语音带不变）。
- **v1.149**：RX 加 50Hz 陷波，定位工频来源。
- **v1.148**：发射 / 接收时活跃方向音频任务动态提级；CAT 任务提到最高。解决长发射后半段抖动、队列积压、命令延迟。
- **v1.147**：STUN 保活重试 5 → 10（60 秒），减少误判断链。
- **v1.146**：发射期间持续发静音 RTP 保活，解决长按 PTT 约 9 秒后 DTLS 断链。
- **v1.145**：电台静噪松门控（450ms 保持 + 能量兜底 + 淡入淡出），强台对讲不再断音。
- **v1.144**：活跃会话保护，新页面打开不再打断正在通话的会话。
- 音频：ES8388 模拟 PGA 由 +12dB 改 0dB，数字侧 ×4 补偿，消除直连后强语音削顶。
- WebUI 品牌与键位统一为 UV-K5。

## 快速开始

1. **电台刷 CAT 固件**：原厂无 CAT，不能直接用。UV-K5 / K6 经典版刷 `radio_firmware/LOSEHU132H_DOCK.bin`；刷前先备份 EEPROM（见 `radio_firmware/电台CAT固件说明.md`）。
2. **ESP32 烧固件**（升级只写 app 区，保留 WiFi 配置）：

```bash
esptool.py --port COM9 --baud 921600 write_flash 0x10000 \
  firmware/ESP32-ES8388-RADIO-v1.151-WebRTC.bin
```

3. **配网**：连热点 `UVK5-XXXXXX` → 打开 `http://192.168.4.1` → 设 WiFi 和口令 → 之后访问 `https://<设备IP>`（自签证书选继续）。
4. **通话**：浏览器打开设备主页并允许麦克风，或安装 `apk/UVK5Remote-v1.20.apk`。语音主路 WebRTC/Opus 48kHz，未连上时自动回退 WSS。

## 从源码编译

```bash
cd firmware_source
pio run -e esp32s3_n16r8
```

需要 PlatformIO + pioarduino espressif32_idf5（Arduino 3.x / IDF 5.5）。`scripts/gen_assets.py` 会在编译前把 `data/web/*` 内联为 `src/generated/web_assets.h`。产物在 `.pio/build/esp32s3_n16r8/firmware.bin`。

## 目录

```
firmware/          固件 bin（v1.151）
apk/               安卓客户端 v1.20
firmware_source/   ESP32 PlatformIO 工程
radio_firmware/    电台侧 CAT 固件与说明
docs/              接线、物料、教程
assets/            接线示意图
NOTICE.md          第三方组件来源与许可
```

## 安全

自签证书仅用于局域网加密，不作身份认证；默认口令 `uvk5admin`，配网时请修改。遵守业余无线电法规，合法呼号、频段、功率。

## 许可

GPL-3.0（见 `LICENSE`）；第三方组件见 `NOTICE.md` 与 `third_party_licenses/`。WebUI 署名：**Designed by BI4IXO**。
