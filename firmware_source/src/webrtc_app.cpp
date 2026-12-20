/* ===========================================================================
 * WebRTC 应用层粘合 (C++ <-> webrtc_bridge.c <-> 正式固件 audioIO/HTTPS)
 * 全部用 UVK5_WEBRTC 包裹, 关闭宏即完全回退.
 * ========================================================================= */
#include "app_core.h"
#include "audio_io.h"

#ifdef UVK5_WEBRTC

#include <Arduino.h>
#include "webrtc_bridge.h"

/* esp_peer 远端音频 (浏览器麦克风, G711A 解码后的 8k PCM) -> 电台 TX DAC。
 * v1.88: 与 WSS 路径 app_on_ws_bin() 完全同源 —— 只有 radio_state.trx_tx
 * 为真才入队并喂 PTT 看门狗。旧实现无 PTT 门控: 浏览器 track.enabled=false
 * 时仍持续发静音帧, 设备照单全收, 造成 TX 队列常驻静音、看门狗被假帧续命。 */
static void webrtc_play(const int16_t *pcm, size_t n)
{
    if (!radio_state.trx_tx) return;

    /* feed_tx_pcm 期望 8k mono int16 小端字节流, 内部按 320B 切片入队 */
    audioIO.feed_tx_pcm((const uint8_t *)pcm, n * sizeof(int16_t));
    /* TX 改走 WebRTC 后不再经过 app_on_ws_bin, 必须在这里喂 PTT 看门狗,
     * 否则 PTT 按下 3 秒无帧会被强制释放。收到一帧喂一次, 与 WSS 路径语义一致。 */
    app_note_tx_frame();

    /* 只读诊断: 每 100 帧(~2s)打印实际从 WebRTC 进入电台 TX 的帧数。 */
    static uint32_t s_frames = 0;
    if (++s_frames % 100 == 0) {
        Serial.printf("[webrtc] peer->TX 音频帧=%u (PTT on)\n", (unsigned)s_frames);
    }
}

/* v1.85: 正式固件 AGC 处理后的 RX PCM -> esp_peer。
 * 旧实现注册在 audioIO 的第二原始回调(_rx_cb2), 拿到的是未 AGC 的 ADC 原始 PCM
 * (实测幅度仅 ±100 左右, RMS≈0.0005); 而 WSS 那路是 AGC/限幅后的 _rx_pcm, 响度
 * 高 1~2 个数量级。结果: WebRTC 侧声音几乎听不见, 前端电平探针也把它判成静音。
 * 现由 app_core::on_rx_audio 在 AGC 之后直接调用本函数, 与 WSS 共用同一份 PCM。 */
void webrtc_app_on_rx_pcm(const int16_t *pcm, size_t n)
{
    if (!webrtc_bridge_connected()) return;
    webrtc_bridge_on_mic_pcm(pcm, n);
}

bool webrtc_app_connected(void)
{
    return webrtc_bridge_connected();
}

void webrtc_app_init(void)
{
    Serial.println("[webrtc] init bridge...");
    webrtc_bridge_set_play_cb(webrtc_play);
    int r = webrtc_bridge_init();
    Serial.printf("[webrtc] bridge init ret=%d\n", r);
}

#else /* !UVK5_WEBRTC */

void webrtc_app_init(void) { /* 编译期关闭: 空实现, 保证 main.cpp 无需 #ifdef */ }
bool webrtc_app_connected(void) { return false; }   // 纯 WSS 路径: 恒未连, 音频照常走 WSS

#endif
