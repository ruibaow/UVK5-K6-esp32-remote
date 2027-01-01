#pragma once
/* ===========================================================================
 * WebRTC 桥接层 (esp_peer <-> 正式固件)
 *   - 复用正式固件 audioIO 的麦克风 RX 回调与 TX PCM 注入, 不重复初始化 I2S/ES8388
 *   - 信令走"队列 + WSS 长连接": esp_peer 产生的 offer/candidate 入队, 由 https_server
 *     的 ws_session 从本队列取出经 WSS 推送给浏览器; 浏览器的 answer/candidate/hello/bye
 *     也经 WSS ({"t":"wr_signal"}) 送回 esp_peer。不再用 HTTPS GET/POST —— 设备强制单
 *     TLS 连接, 信令短连接会踢掉 WSS 长连接(实测按键/屏幕帧丢失根因)。
 *     HTTPS 路由仍保留作旧客户端回退, 但新前端不再调用。
 *   - 全部用 UVK5_WEBRTC 宏包裹, 关闭宏即可完全回退到原 WSS 固件.
 * ========================================================================= */
#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* 初始化 esp_peer + G711 编解码器 + DTLS 证书 (在 WiFi 连上后调用一次).
 * 返回 0 成功. 非阻塞: peer 主循环在独立任务里跑. */
int  webrtc_bridge_init(void);

/* 是否已有浏览器在会话中 (收到过 POST 消息). */
bool webrtc_bridge_active(void);

/* esp_peer 是否处于 CONNECTED (DTLS/SRTP 真正建链成功).
 * 音频 RX 回调用它在未建链时跳过 G711 编码/发送, 消除集成回归. */
bool webrtc_bridge_connected(void);

/* ---- 信令: esp_peer -> 浏览器 (供 HTTPS GET 轮询拉取) ---- */
/* 取出下一条待发送给浏览器的 JSON 消息 (完整 JSON 字符串), 调用者负责 free().
 * 无消息返回 NULL. */
char *webrtc_bridge_pull_msg(void);

/* ---- 信令: 浏览器 -> esp_peer (供 HTTPS POST 调用) ---- */
/* type: "answer" | "candidate" | "bye"; sdp/candidate 为对应文本; size 为长度.
 * 返回 0 成功. */
int  webrtc_bridge_on_signal(const char *type, const char *payload, int size);
/* v1.144: 带 WSS 会话槽位的信令入口 (sess: https_server s_ws 下标, -1=无).
 * hello 返回 1 表示当前已有活跃媒体链路, 本次新会话 hello 被忽略(回 busy);
 * 其它类型返回 0/-1 同旧语义。 */
int  webrtc_bridge_on_signal_ex(const char *type, const char *payload, int size, int sess);
/* v1.144: 当前媒体归属会话槽位 (-1=无); 以及 WSS 会话结束通知. */
int  webrtc_bridge_owner_session(void);
void webrtc_bridge_on_ws_close(int sess);

/* 触发重新协商 (浏览器接入后发 offer). */
void webrtc_bridge_trigger_offer(void);

/* v1.84: WSS 会话生命周期钩子.
 * on_ws_open: 新 WSS 会话建立时调用, 清空旧 agent 残留信令并暂停向浏览器推送,
 *             直到本会话收到 hello 才放行 (sig_ready), 避免陈旧 offer 先于 hello
 *             到达浏览器导致 PC 用错 ICE 参数卡 state=6。 */
void webrtc_bridge_on_ws_open(void);
bool webrtc_bridge_sig_ready(void);

/* ---- 音频桥接 (由 app_core 的第二 RX 回调 / TX 注入调用) ---- */
/* 麦克风 PCM (8k mono int16, n 样本) -> G711A -> esp_peer 发送. */
void webrtc_bridge_on_mic_pcm(const int16_t *pcm, size_t n);

/* esp_peer 收到远端 A-law -> 解码 PCM -> 交给注册的播放回调 (由 C++ 侧设置). */
typedef void (*webrtc_play_cb_t)(const int16_t *pcm, size_t n);
void webrtc_bridge_set_play_cb(webrtc_play_cb_t cb);

/* [v1.123] OTA 全局静默: 让 enc / peer / send 三个 WebRTC 任务空转并停诊断刷屏,
 * 把 CPU 与内部 RAM 全部让给 Flash 擦写; on=false 恢复。 */
void webrtc_bridge_set_quiet(bool on);

#ifdef __cplusplus
}
#endif
