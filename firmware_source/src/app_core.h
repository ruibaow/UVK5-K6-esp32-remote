#pragma once
#include <Arduino.h>

// 电台状态快照
typedef struct {
    bool radio_connected = false;
    uint32_t freq_hz = 435000000;
    bool trx_tx = false;
    uint16_t rssi = 0;
    uint16_t battery_mv = 0;
    uint8_t squelch = 0;
    uint8_t volume = 32;
    bool filter_narrow = false;
    bool recording = false;
    uint32_t last_rx_ms = 0;
    uint32_t tx_owner = 0;       // 当前发射归属的 WS 客户端 id (0=无人)
    // VFO 状态 (经典固件只读)
    uint32_t freq_a = 0;         // VFO A 频率 (Hz)
    uint32_t freq_b = 0;         // VFO B 频率 (Hz)
    uint8_t  vfo = 0;            // 当前活动 VFO (0/1)
    uint8_t  duo = 0;            // 双守 dual watch: 0=off 1=A 2=B
    uint8_t  xband = 0;          // 交叉信道 cross band: 0=off 1=A 2=B
    bool     vfo_valid = false;  // VFO 状态是否读到
} radio_state_t;

extern radio_state_t radio_state;

// 初始化: 注册音频回调, 启动状态轮询任务
void app_init();

// [WebRTC] 初始化 WebRTC 桥接 (编译期 UVK5_WEBRTC 关闭时为空实现)
void webrtc_app_init();

// [WebRTC] v1.85: AGC 处理后的 RX PCM 投递给 WebRTC (与 WSS 同一份音频, 响度一致)
void webrtc_app_on_rx_pcm(const int16_t *pcm, size_t n);

// [v1.107] WebRTC 媒体面是否已建连。用于 RX 音频选路:
// 连上后只走 WebRTC, 停灌 WSS 音频队列(消除 4 槽队列背压 + WSS 音频抢占),
// 断链自动回退 WSS 双保险。编译期关闭 WebRTC 时恒 false -> 维持纯 WSS 路径。
bool webrtc_app_connected();

// WebSocket 文本命令入口
void app_on_ws_text(const char *json, uint32_t client_id);

// WebSocket 二进制音频入口 (TX 麦克风)
void app_on_ws_bin(const uint8_t *data, size_t len);

// [WebRTC] TX 音频帧到达时刷新 PTT 看门狗时间戳。
// WebRTC 接入后 TX 走 peer_audio_cb 不再经 app_on_ws_bin, 必须在这里喂狗,
// 否则 PTT 按下 3 秒后 "无音频帧" 看门狗会误强制释放。
void app_note_tx_frame();

// 广播状态 JSON 给所有客户端
void app_broadcast_state();

// 安全释放 PTT (客户端断开/心跳丢失时调用, 防止电台持续发射)
// client_id: 仅当该客户端是发射归属时才释放; 传 0xFFFFFFFF 表示强制释放
void app_release_ptt(const char *reason, uint32_t client_id = 0xFFFFFFFFUL);
