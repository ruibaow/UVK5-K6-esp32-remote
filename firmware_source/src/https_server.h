#pragma once
#include <stdint.h>
#include <stddef.h>

// ---------------------------------------------------------------------------
// HTTPS/WSS 同步服务器 (mbedTLS 直出, 无自环 TCP)
//   背景: ESPAsyncWebServer 不支持 TLS; 之前的 "TLS 代理 → 本机:80" 方案依赖
//         lwIP 自环回, 实测 >5.7KB 传输必然卡死 (LOOPBACK_MAX_PBUFS=8 队列丢 ACK,
//         服务器 snd_buf 塞满后永不续传), 故改为成熟 HTTPS 项目的标准架构:
//         mbedTLS 直接终结 TLS 并同步提供 HTTP + WebSocket(RFC6455)。
//   用途: 浏览器以 https:// 打开 → 安全上下文 → getUserMedia(麦克风) 可用。
//   资源: 每连接约 50KB 堆; 并发上限 2 (1 个 WSS 常驻 + 1 个瞬时 HTTP),
//         堆不足时新连接的 ssl_setup 会失败并干净关闭, 不会拖垮 lwIP。
//   范围: 静态页面 + /api/state|scan|known|wifi|wifi_reset|forget + /ws。
//         OTA 与 /rec 录音回放仍走 :80 (异步服务器)。
// ---------------------------------------------------------------------------
bool https_server_begin(uint16_t port = 443);

// WS 缓冲池预分配 —— 必须在 main setup() 最先调用 (堆还是一整块时);
// 迟了 17KB 连续块拿不到, 且会挤碎后续 ssl_setup 的 16.7KB 连续分配
void https_ws_pool_init();

// TLS 握手保留区: 开机末尾(setup() 最后)预留 50K; 新连接在 try_spawn 开头释放
// (任务堆栈从该大块切 ~10K 后剩 ~40K, 供 ssl_setup 两块 ~17.4KB + ECDH 的 P-256
// 预计算表 ~4.7K 同块拿下), 连接收尾后回收。无保留区时 ssl_setup 后最大块仅
// ~4.8K, 握手必死于 -0x0010 (MBEDTLS_ERR_MPI_ALLOC_FAILED)
void https_tls_arena_hold();

// 由 app_core 广播路径调用 (web_server.cpp 的 ws_send_* 会转发到这里)
void tls_ws_send_text_all(const char *json);
void tls_ws_send_bin_all(const uint8_t *data, size_t len);
bool tls_ws_has_clients();
/* v1.144: WSS 音频回退 (WebRTC 归属会话跳过) 与是否存在回退会话 */
void tls_ws_send_audio_all(const uint8_t *data, size_t len);
bool tls_ws_has_audio_client(void);

// [v1.120] OTA 期间暂停 TLS 监听与 WSS 广播, 立即释放排队连接与 WSS 会话,
// 把紧张的 internal RAM 全部让给 Flash 擦写。
void https_server_set_paused(bool on);
