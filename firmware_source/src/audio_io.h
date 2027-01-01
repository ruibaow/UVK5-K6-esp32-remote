#pragma once
#include <Arduino.h>

// 音频采样率与帧参数 (build_flags 可覆盖)
// 全链统一 48kHz 零重采样: I2S/ES8388、Opus(WebRTC)、WSS PCM 同频,
// 任何一层都不做 decimate/upsample。20ms 帧 = 960 样本 = 1920B PCM。
#ifndef AUDIO_SAMPLE_RATE
#define AUDIO_SAMPLE_RATE 48000u
#endif
#ifndef AUDIO_FRAME_MS
#define AUDIO_FRAME_MS 20u
#endif
#define AUDIO_FRAME_SAMPLES (AUDIO_SAMPLE_RATE * AUDIO_FRAME_MS / 1000)  // 960
#define AUDIO_FRAME_BYTES (AUDIO_FRAME_SAMPLES * 2)                      // 1920

// μ-law 编解码
uint8_t audio_ulaw_encode(int16_t pcm);
int16_t audio_ulaw_decode(uint8_t u);

class AudioIO {
public:
    // RX 音频回调: int16 PCM 样本, 帧大小为 AUDIO_FRAME_SAMPLES
    typedef void (*rx_cb_t)(const int16_t *samples, size_t n);

    AudioIO();

    // 初始化 I2S0(ADC GPIO36) + I2S1(DAC GPIO25), 启动采样任务
    bool init();

    // 注册 RX 回调 (在音频任务上下文中调用, 应尽快返回)
    void set_rx_callback(rx_cb_t cb);

#ifdef UVK5_WEBRTC
    // [WebRTC] 第二 RX 订阅者, 与 _rx_cb 收到同一帧 PCM (WSS 与 WebRTC 并存)
    void set_rx_callback2(rx_cb_t cb);
#endif

    // 从 WebSocket 喂入 TX 音频 (v1.50: 16bit PCM 字节, int16 小端), 放入发送队列
    bool feed_tx_pcm(const uint8_t *pcm, size_t n);

    // [v1.123] OTA 全局静默: 让 audio_rx / audio_tx 两个 I2S 任务空转,
    // 停止采集回调、滤波、日志与 DAC 输出, 不删任务以避免句柄/锁竞态。
    void set_quiet(bool on);

    // PTT 释放/切换时清空发送队列与 DAC 缓冲
    void flush_tx();

    // 时分复用: 进入/退出发射态。发射时关 ES8388 ADC 并让 rx_task 丢弃数据,
    // 接收时恢复 ADC。切断 DAC->ADC 内部串扰与 LINE IN 噪声进 RX 通路。
    void set_tx_mode(bool tx);

    bool is_tx_idle();

private:
    rx_cb_t _rx_cb;
#ifdef UVK5_WEBRTC
    rx_cb_t _rx_cb2;   // [WebRTC] 第二订阅者
#endif
    bool _inited;

    QueueHandle_t _tx_q;      // μ-law 帧队列
    TaskHandle_t _rx_task;
    TaskHandle_t _tx_task;

    volatile bool _ota_quiet;    // [v1.123] OTA 全局静默

    // TX-5DR VoiceTxOutputPipeline 状态 (只由 tx_task 访问)
    volatile bool _tx_session_active;  // PTT 会话是否活跃 (flush_tx 时置 false 开始新会话)
    uint32_t _tx_last_rx_ms;           // 最近一帧到达时刻 (判定首帧/会话启动)
    uint32_t _tx_first_rx_ms;          // 本会话首帧时刻 (启动缓冲计时)

    // v1.61 TX 起始软起: flush_tx() 置位, tx_task 消费后把起始渐入计数清零。
    // 数字静音期间电台 MIC AGC 会把增益顶到最大, 一有信号就是"开头一下"噪音;
    // 新会话前 60ms 精确 0 + 240ms 余弦渐入, 让 AGC 在低电平下先收敛。
    volatile bool _tx_start_req;

    static void rx_task_entry(void *arg);
    static void tx_task_entry(void *arg);
    void rx_task();
    void tx_task();
};

extern AudioIO audioIO;
