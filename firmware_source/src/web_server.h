#pragma once
#include <Arduino.h>

// 初始化 HTTP 服务器 + WebSocket (/ws)
void web_init();

// 向所有已连接客户端广播文本/二进制帧
void ws_send_text_all(const char *json);
void ws_send_bin_all(const uint8_t *data, size_t len);
/* v1.144: RX 音频广播 (WebRTC 归属会话走 RTP, 这里跳过) / 是否有 WSS 回退会话 */
void ws_send_audio_all(const uint8_t *data, size_t len);
bool ws_has_audio_clients(void);

bool ws_has_clients();

// [v1.135] OTA 上传看门狗 (主循环周期调用, 上传中断/半开连接时恢复全部服务)
void web_ota_tick();
