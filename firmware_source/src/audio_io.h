#pragma once
#include <Arduino.h>

// 音频采样率与帧参数 (build_flags 可覆盖)
#ifndef AUDIO_SAMPLE_RATE
#define AUDIO_SAMPLE_RATE 8000u
#endif
#ifndef AUDIO_FRAME_MS
#define AUDIO_FRAME_MS 20u
#endif
#define AUDIO_FRAME_SAMPLES (AUDIO_SAMPLE_RATE * AUDIO_FRAME_MS / 1000)  // 160
#define AUDIO_FRAME_BYTES (AUDIO_FRAME_SAMPLES * 2)                      // 320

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

    // TX 测试音 (1kHz 正弦, ms 毫秒): 固件直发绕过浏览器/WS — 隔离 DAC/接线/电平问题
    void start_tone(int ms);

    // μ-law 自检音 (1kHz, ms 毫秒): 固件内生成 8k 正弦 → μ-law 编码 → 塞进 TX 队列,
    // 之后完全走真实语音链 (队列→μ-law解码→8k→24k上采样→I2S)。
    // 与 tx_tone 的唯一差别: 多走 μ-law 编解码 + 上采样这一段。
    void start_ulaw_tone(int ms);

    // 诊断: ES8389 内部 DAC→ADC 环回 (ADC_RESET 0x31 bit7/6)。
    // 开启后发测试音, 若 RX 读到同一个正弦波 → 证明 CODEC+I2S 链路正常,
    // 无声问题在外部模拟接线/输入通道; 读不到 → CODEC 或时钟配置问题。
    void set_loopback(bool on);

    // 诊断: 软件环回 TX→RX (纯内存复制, 绕开 I2S 与 ES8389)。
    // 开启后发测试音, 若 [rx] 出现非零正弦 → rx_task 处理链/日志/回调正常,
    // 问题在 I2S RX 硬件侧 (ES8389 DOUT / 接线 / 引脚配置); 仍全 0 → 软件处理链问题。
    void set_sw_loopback(bool on);

    // 诊断: 打印 ES8389 所有关键寄存器的实时值 + 状态机稳定性
    void dump_regs();

    // 诊断: 写单个 ES8389 寄存器并回读 (运行时 A/B 实验, 无需重烧)
    void set_reg(uint8_t reg, uint8_t val);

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

    volatile int _tone_ms;    // 剩余测试音毫秒 (>0 时 tx_task 直发测试音)
    float _tone_phase;        // 测试音相位 (rad)
    volatile int _ulaw_tone_ms;  // 剩余 μ-law 自检音毫秒 (>0 时生成 μ-law 帧入队)
    float _ulaw_tone_phase;      // μ-law 自检音相位 (rad, 8k 域)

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
