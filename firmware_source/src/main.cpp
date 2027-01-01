#include <Arduino.h>
#include <WiFi.h>
#include "wifi_portal.h"
#include "web_server.h"
#include "https_server.h"
#include "app_core.h"
#include "radio_driver.h"
#include "audio_io.h"
#include "recorder.h"
#include "aprs_vendor/net/aprs_is.h"

#ifndef RECOVER_BTN_GPIO
#define RECOVER_BTN_GPIO 0        // 板载 BOOT 按键 (低有效)
#endif
#define RECOVER_HOLD_MS 5000      // 长按 5 秒触发恢复

static uint32_t g_btnDown = 0;
static bool g_btnHeld = false;

void setup() {
    Serial.begin(115200);
    delay(300);
    Serial.println("\n=== UV-K5 ESP32 Remote ===");

    // WS 缓冲池: 必须最先分配 (堆还是一整块), 迟了会挤碎 TLS 的 16.7KB 连续分配
    https_ws_pool_init();

    // 恢复按键: 长按清除 WiFi 配置并重启进配置热点
    pinMode(RECOVER_BTN_GPIO, INPUT_PULLUP);

    // 存储与录音
    recorder.init();

    // 音频 (老ESP32: 内置 ADC/DAC; S3: ES8388 CODEC)
    if (audioIO.init()) {
#ifdef UVK5_S3
        Serial.println("[audio] ES8388 CODEC 初始化成功");
#else
        Serial.println("[audio] I2S ADC/DAC 初始化成功");
#endif
    } else {
        Serial.println("[audio] 音频初始化失败");
    }

    // 网络: STA 优先, 失败进 AP 配置门户
    wifiPortal.begin();

    // Web 服务
    web_init();

    // HTTPS/WSS 同步服务器 (:443, mbedTLS 直出): 页面走 https 属安全上下文,
    // 解锁麦克风 (getUserMedia); WS/音频/控制走同一条 TLS 连接 (WSS)
    https_server_begin();

    // 应用核心 (注册音频回调 + 状态轮询)
    app_init();

#ifdef UVK5_WEBRTC
    // [WebRTC] 叠加: 复用 audioIO, 启动 esp_peer (宏关闭即完全回退)
    webrtc_app_init();
#endif

    // 电台串口
    if (radio.begin()) {
        Serial.println("[radio] 串口已打开 (UART2, 38400)");
    }

    // [v1.128] 电台刷机透传: 若上次开启了持久化标志, 开机直接进入透传
    // (上位机打开 COM9 会触发 ESP32 复位, 不持久化则复位后透传丢失)
    app_boot_radio_bridge();

#ifndef UVK5_S3
    // TLS 握手保留区 (仅老 ESP32 内存碎片环境需要; S3 有 PSRAM 不需要)
    https_tls_arena_hold();
#endif
}

void loop() {
    // 长按 BOOT 键: 清除 WiFi 配置并重启, 回到配置热点
    if (digitalRead(RECOVER_BTN_GPIO) == LOW) {
        if (!g_btnHeld) { g_btnHeld = true; g_btnDown = millis(); }
        else if (millis() - g_btnDown >= RECOVER_HOLD_MS) {
            Serial.println("[btn] 长按 5 秒: 清除 WiFi 配置并重启...");
            wifiPortal.clear_config();
            delay(300);
            ESP.restart();
        }
    } else {
        g_btnHeld = false;
    }

    // WiFi 状态跳变监控 (诊断网络挂死: 曾出现 ping 不通/仅 ICMP 抖动)
    static int lastSt = -1;
    int st = (int)WiFi.status();
    if (st != lastSt) {
        Serial.printf("[wifi] status %d -> %d (rssi=%d, ip=%s)\n",
                      lastSt, st, WiFi.RSSI(),
                      WiFi.localIP().toString().c_str());
        lastSt = st;
    }

    wifiPortal.loop();
    web_ota_tick();   // [v1.135] OTA 上传中断看门狗
    if (!app_ota_quiet()) aprsIsLoop();   // [v1.139] platy-aprs APRS-IS 客户端
    vTaskDelay(pdMS_TO_TICKS(50));
}
