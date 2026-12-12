#include "audio_io.h"
#include <driver/i2s.h>
#include <driver/adc.h>

#define I2S_ADC_NUM I2S_NUM_0
#define ADC_GPIO_NUM GPIO_NUM_36
#define ADC1_CH (ADC1_CHANNEL_0)

// TX 队列: 每个元素 160 字节 μ-law (20ms)
typedef struct {
    uint8_t data[AUDIO_FRAME_SAMPLES];
} ulaw_frame_t;

AudioIO audioIO;

AudioIO::AudioIO()
    : _rx_cb(nullptr), _inited(false), _tx_q(nullptr),
      _rx_task(nullptr), _tx_task(nullptr),
      _tone_ms(0), _tone_phase(0.0f) {}

// ---- μ-law 编解码 (标准 G.711) ----
uint8_t audio_ulaw_encode(int16_t pcm) {
    int sign = 0x00;
    int mask = 0x4000;
    if (pcm < 0) {
        pcm = -pcm;
        sign = 0x80;
    }
    if (pcm > 32635) pcm = 32635;
    pcm += 0x84;  // bias
    int exponent = 7;
    while ((pcm & mask) == 0 && exponent > 0) {
        mask >>= 1;
        exponent--;
    }
    int mantissa = (pcm >> (exponent + 3)) & 0x0F;
    return (uint8_t)(~(sign | (exponent << 4) | mantissa));
}

int16_t audio_ulaw_decode(uint8_t u) {
    u = (uint8_t)~u;
    int sign = (u & 0x80) ? -1 : 1;
    int exponent = (u >> 4) & 0x07;
    int mantissa = u & 0x0F;
    int t = (mantissa << 3) + 0x84;
    if (exponent > 0) t <<= exponent;
    return (int16_t)(sign * (t - 0x84));
}

bool AudioIO::init() {
    if (_inited) return true;

    // ---- ESP32 内置 ADC(RX, GPIO36) + 内置 DAC(TX, GPIO25) 只能挂在 I2S0 ----
    // 用一套 I2S0 全双工配置同时启用两者
    i2s_config_t cfg = {};
    cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_TX
                            | I2S_MODE_ADC_BUILT_IN | I2S_MODE_DAC_BUILT_IN);
    cfg.sample_rate = AUDIO_SAMPLE_RATE;
    cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
    // 官方 i2s_adc_dac 例程 (IDF v4.4 examples/peripherals/i2s/i2s_adc_dac) 同款: 双槽格式。
    // ESP32 内置 DAC 路由: DAC1(GPIO25)=右槽, DAC2(GPIO26)=左槽。旧配置 ONLY_LEFT 使样本只进
    // 左槽(→DAC2, 且 DAC2 未使能), DAC1(GPIO25→MIC) 槽位为空 → TX 根本没有音频(纯噪音根因之一)。
    // 双槽 + tx_task 把同一份样本复制进 L/R 两槽后, GPIO25 必然有音频。
    cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
    cfg.communication_format = I2S_COMM_FORMAT_STAND_MSB;
    cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
    cfg.dma_buf_count = 8;
    cfg.dma_buf_len = AUDIO_FRAME_SAMPLES;
    cfg.use_apll = true;   // APLL 提供精确时钟: 内置ADC+DAC共用I2S0时, 关APLL实测约44kHz(标称8k), 导致音调偏低5.5倍
    cfg.tx_desc_auto_clear = true;
    cfg.fixed_mclk = 0;

    adc1_config_width(ADC_WIDTH_BIT_12);
    adc1_config_channel_atten(ADC1_CH, ADC_ATTEN_DB_12);

    esp_err_t e = i2s_driver_install(I2S_ADC_NUM, &cfg, 0, nullptr);
    if (e != ESP_OK) {
        Serial.printf("[audio] I2S 安装失败: %d\n", e);
        return false;
    }
    i2s_set_adc_mode(ADC_UNIT_1, ADC1_CH);
    i2s_adc_enable(I2S_ADC_NUM);
    // RIGHT_EN=DAC1(GPIO25), LEFT_EN=DAC2(GPIO26); 官方例程用 BOTH_EN, GPIO26 悬空无害
    i2s_set_dac_mode(I2S_DAC_CHANNEL_BOTH_EN);
    i2s_zero_dma_buffer(I2S_ADC_NUM);

    if (!_tx_q) {
        _tx_q = xQueueCreate(16, sizeof(ulaw_frame_t));
    } else {
        xQueueReset(_tx_q);
    }

    _inited = true;

    xTaskCreatePinnedToCore(rx_task_entry, "audio_rx", 4096, this, 5, &_rx_task, 1);
    xTaskCreatePinnedToCore(tx_task_entry, "audio_tx", 4096, this, 4, &_tx_task, 1);
    return true;
}

void AudioIO::set_rx_callback(rx_cb_t cb) { _rx_cb = cb; }

bool AudioIO::feed_tx_ulaw(const uint8_t *ulaw, size_t n) {
    if (!_inited || !_tx_q) return false;
    // 切分为 160 字节帧
    ulaw_frame_t frame;
    size_t written = 0;
    while (written + AUDIO_FRAME_SAMPLES <= n) {
        memcpy(frame.data, ulaw + written, AUDIO_FRAME_SAMPLES);
        if (xQueueSend(_tx_q, &frame, 0) != pdTRUE) {
            // 队列满: 丢弃最旧帧, 保证实时
            ulaw_frame_t drop;
            xQueueReceive(_tx_q, &drop, 0);
            xQueueSend(_tx_q, &frame, 0);
        }
        written += AUDIO_FRAME_SAMPLES;
    }
    return true;
}

void AudioIO::flush_tx() {
    if (_tx_q) xQueueReset(_tx_q);
    if (_inited) i2s_zero_dma_buffer(I2S_ADC_NUM);
}

void AudioIO::start_tone(int ms) {
    if (_tx_q) xQueueReset(_tx_q);   // 清掉残留语音帧
    _tone_phase = 0.0f;
    _tone_ms = ms;
}

bool AudioIO::is_tx_idle() {
    if (!_tx_q) return true;
    UBaseType_t left = uxQueueMessagesWaiting(_tx_q);
    return left == 0;
}

void AudioIO::rx_task_entry(void *arg) { static_cast<AudioIO *>(arg)->rx_task(); }
void AudioIO::tx_task_entry(void *arg) { static_cast<AudioIO *>(arg)->tx_task(); }

void AudioIO::rx_task() {
    // 双槽格式: 每 20ms 共 2×160 个 16bit 字 (L/R 槽各 160, 都是 ADC 采样)
    int16_t raw[AUDIO_FRAME_SAMPLES * 2];
    int16_t pcm[AUDIO_FRAME_SAMPLES];
    size_t read_bytes = 0;
    // 语音带通 (fs=8kHz): 2极高通 fc≈300Hz (去直流/哼声/电源嗡声) + 2极低通 fc≈3kHz (砍带外噪声)
    float hp1_x1 = 0.0f, hp1_y1 = 0.0f, hp2_x1 = 0.0f, hp2_y1 = 0.0f;
    float lp1_y1 = 0.0f, lp2_y1 = 0.0f;
    const float kHP = 0.790f;   // exp(-2*pi*300/8000)
    const float kLP = 0.905f;   // 1 - exp(-2*pi*3000/8000)
    // RX 电平诊断: 每秒打印 ADC 原始 min/max/avg 与削顶计数 (验证 AF 直流偏置/是否过载削顶)
    uint32_t d_sum = 0, d_cnt = 0, d_clipLo = 0, d_clipHi = 0, d_last_ms = millis();
    uint16_t d_min = 4095, d_max = 0;
    while (_inited) {
        // 阻塞直到双槽 320 字 (20ms)
        esp_err_t e = i2s_read(I2S_ADC_NUM, raw, sizeof(raw), &read_bytes, pdMS_TO_TICKS(200));
        if (e != ESP_OK || read_bytes != sizeof(raw)) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        // ADC 12bit -> 语音带通 -> 放大
        // K 头 AF 带约 3.9V 直流偏置, 高通同时去直流与低频哼声。
        for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
            // 官方提取方式 (HiFreq_ADC/i2s_adc_dac 例程): 16bit 字的低 12 位是 ADC 数据,
            // 高 4 位是槽位号。旧代码 >>4 取错位段 → RX 全是量化垃圾 (RX 噪音根因)。
            // 相邻 L/R 两槽样本取平均 = 2:1 抽取到 8kHz。
            uint16_t a = ((uint16_t)raw[2 * i]) & 0x0FFF;
            uint16_t b = ((uint16_t)raw[2 * i + 1]) & 0x0FFF;
            uint16_t av = (a + b) >> 1;
            d_sum += av; d_cnt++;
            if (av < d_min) d_min = av;
            if (av > d_max) d_max = av;
            if (av <= 1) d_clipLo++;
            if (av >= 4094) d_clipHi++;
            float x = (float)((int32_t)av - 2048);
            float y = kHP * (hp1_y1 + x - hp1_x1);  // 高通 1 级
            hp1_x1 = x; hp1_y1 = y;
            x = y;
            y = kHP * (hp2_y1 + x - hp2_x1);        // 高通 2 级
            hp2_x1 = x; hp2_y1 = y;
            y = lp1_y1 + kLP * (y - lp1_y1);        // 低通 1 级
            lp1_y1 = y;
            y = lp2_y1 + kLP * (y - lp2_y1);        // 低通 2 级
            lp2_y1 = y;
            int32_t s = (int32_t)(y * 8.0f);
            if (s > 32767) s = 32767;
            else if (s < -32768) s = -32768;
            pcm[i] = (int16_t)s;
        }
        // RX 电平诊断 (每秒): 量程 0-4095 ≈ 0-3.3V, 中点 2048 ≈ 1.65V。
        // 削顶计数 >0 → AF 过载, 需按 nicsure 原理图加串联隔直电容/加大分压。
        uint32_t d_now = millis();
        if (d_now - d_last_ms >= 1000) {
            Serial.printf("[rx] adc min=%u max=%u avg=%u 削顶:低=%u 高=%u\n",
                          d_min, d_max, (unsigned)(d_cnt ? d_sum / d_cnt : 0),
                          (unsigned)d_clipLo, (unsigned)d_clipHi);
            d_sum = d_cnt = d_clipLo = d_clipHi = 0;
            d_min = 4095; d_max = 0;
            d_last_ms = d_now;
        }
        if (_rx_cb) _rx_cb(pcm, AUDIO_FRAME_SAMPLES);
    }
    vTaskDelete(nullptr);
}

void AudioIO::tx_task() {
    ulaw_frame_t frame;
    // ESP32 内置 DAC 把 16bit 样本的高 8 位当作"无符号"码(0x00=0V .. 0xFF=3.3V),
    // 而 μ-law 解码出的是带符号 PCM(0=静音)。直接写入会导致:
    //   静音 0x0000 → 0V(应为中点 1.65V), 负半周 0x8000..0xFFFF → 反相折到上半区
    // 即波形"折叠"成锯齿 → 听感为纯噪音。故写入前 XOR 0x8000 转无符号偏移码。
    // TX_DAC_SHIFT: DAC 满幅 3.3Vpp。÷4(shift=2): 语音典型≈0.1Vpp/峰值≈0.4Vpp —— 手台
    // MIC 输入的常见目标电平。仍破音/糊 → 改 3 (÷8); 音量太小连测试音都听不清 → 改 1 (÷2)。
    constexpr int TX_DAC_SHIFT = 2;
    // 双槽格式: 同一样本复制进 L/R 两槽, 保证 DAC1(GPIO25) 槽位有数据
    uint16_t dac[AUDIO_FRAME_SAMPLES * 2];
    while (_inited) {
        if (_tone_ms > 0) {
            // 1kHz 测试音, 幅度±30000, 走与语音相同的衰减/DAC 路径 (诊断用)
            for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
                float s = sinf(_tone_phase) * 30000.0f;
                _tone_phase += 6.2831853f / 8000.0f;   // 1kHz @ 8kHz
                if (_tone_phase > 6.2831853f) _tone_phase -= 6.2831853f;
                uint16_t v = (uint16_t)(((int32_t)s >> TX_DAC_SHIFT) ^ 0x8000);
                dac[2 * i] = v;
                dac[2 * i + 1] = v;
            }
            size_t written = 0;
            i2s_write(I2S_ADC_NUM, dac, sizeof(dac), &written, pdMS_TO_TICKS(40));
            _tone_ms -= 20;
            continue;
        }
        if (xQueueReceive(_tx_q, &frame, pdMS_TO_TICKS(50)) == pdTRUE) {
            for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
                uint16_t v = (uint16_t)(((int32_t)audio_ulaw_decode(frame.data[i]) >> TX_DAC_SHIFT) ^ 0x8000);
                dac[2 * i] = v;
                dac[2 * i + 1] = v;
            }
            size_t written = 0;
            i2s_write(I2S_ADC_NUM, dac, sizeof(dac), &written, pdMS_TO_TICKS(40));
        } else {
            // 静音填充: 0x8000 = DAC 中点 1.65V (0x0000 是 0V, 会从中间跳变产生爆音)
            for (int i = 0; i < AUDIO_FRAME_SAMPLES * 2; i++) dac[i] = 0x8000;
            size_t written = 0;
            i2s_write(I2S_ADC_NUM, dac, sizeof(dac), &written, pdMS_TO_TICKS(40));
        }
    }
    vTaskDelete(nullptr);
}
