#pragma once
#include <Arduino.h>

// 初始化 HTTP 服务器 + WebSocket (/ws)
void web_init();

// 向所有已连接客户端广播文本/二进制帧
void ws_send_text_all(const char *json);
void ws_send_bin_all(const uint8_t *data, size_t len);

bool ws_has_clients();
