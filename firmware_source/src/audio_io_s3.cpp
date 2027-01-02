// ===========================================================================
// ES8388 音频驱动 (ESP32-S3 N16R8) — IDF5 i2s_std 版
//   - I2S 底层改用 ESP-IDF 5.x i2s_std 新驱动 (对齐小智 AI / 验证项目)
//     legacy i2s_driver_install 在 8kHz 下 fixed_mclk 不生效、数据格式不符,
//     导致 ES8388 ADC/DAC 数字接口不工作 (模拟旁路能出声但数字路全断)。
//   - I2S 硬件跑 48kHz (mclk_multiple=256, left_align=true), 与上层/Opus/APRS 全链同频
//   - 全链零重采样: 不存在 decimate/upsample, 48kHz 20ms = 960 样本 = 1920B PCM
//   - 参照 dkaukov/esp32-afsk (48000Hz AFSK1200) + ES8388 单速 256*fs (MCLK 12.288MHz)
//   - I2S0 全双工: MCLK=12 BCLK=11 WS=9 DIN(模块DO)=10 DOUT(模块DI)=46
//   - I2C 配置 ES8388 寄存器 (7 位地址 0x11)
// ===========================================================================
#include "audio_io.h"
#include "task_psram.h"
#include <driver/i2s_std.h>
#include <Wire.h>

// [v1.148] 音频任务动态优先级(均绑 core1, 均低于 WiFi/lwIP 内部任务 18~23):
//   RX 态: audio_rx=9(活跃), audio_tx=4(空闲写静音)
//   TX 态: audio_tx=9(活跃), audio_rx=6(保持改动前原级: 20ms 喂静音保活帧,
//          高于 webrtc 编解码 5 但远低于 audio_tx 9, 不会抢活跃播放方向)
#define AUDIO_PRIO_ACTIVE        9
#define AUDIO_PRIO_RX_DURING_TX  6
#define AUDIO_PRIO_IDLE          4

// ---- 引脚 (build_flags 注入, 与硬件接线完全一致; 用户已确认 DO=GPIO10 DI=GPIO46) ----
#ifndef ES8389_SDA
#define ES8389_SDA 14
#endif
#ifndef ES8389_SCL
#define ES8389_SCL 13
#endif
#ifndef ES8389_MCLK
#define ES8389_MCLK 12
#endif
#ifndef ES8389_BCLK
#define ES8389_BCLK 11
#endif
#ifndef ES8389_WS
#define ES8389_WS 9
#endif
#ifndef ES8389_DOUT
#define ES8389_DOUT 10    // 模块 DO -> S3 I2S DIN (接收)
#endif
#ifndef ES8389_DIN
#define ES8389_DIN 46     // 模块 DI <- S3 I2S DOUT (发送)
#endif
#ifndef ES8389_PA_EN
#define ES8389_PA_EN 3    // 功放使能 (本板只用 3.5mm LINE OUT, 保留拉高无害)
#endif

// I2S 硬件采样率: 与上层 AUDIO_SAMPLE_RATE=48000 全链同频, 零重采样。
// ES8388 单速模式 256*fs -> MCLK = 12.288MHz (48kHz 标准速率), 不再有
// 2.048MHz MCLK 的 70/71 次谐波 (143.36/145.41MHz) 落入 2m APRS 频点。
// 静态断言: 硬件与上层必须严格同频, 防止将来误配重采样。
#define I2S_HW_RATE     48000u
#define RESAMPLE_RATIO  1
static_assert(AUDIO_SAMPLE_RATE == 48000u, "48kHz plan requires AUDIO_SAMPLE_RATE=48000");

static uint8_t es8388_addr = 0x11;  // ES8388 7 位地址 (运行时探测)

// i2s_std 通道句柄 (新驱动)
static i2s_chan_handle_t tx_handle = nullptr;
static i2s_chan_handle_t rx_handle = nullptr;

// ---- ES8388 寄存器 ----
enum {
    ES_CONTROL1      = 0x00, ES_CONTROL2      = 0x01, ES_CHIPPOWER    = 0x02,
    ES_ADCPOWER      = 0x03, ES_DACPOWER      = 0x04,
    ES_MASTERMODE    = 0x08,
    ES_ADCCONTROL1   = 0x09, ES_ADCCONTROL2   = 0x0A, ES_ADCCONTROL3  = 0x0B,
    ES_ADCCONTROL4   = 0x0C, ES_ADCCONTROL5   = 0x0D, ES_ADCCONTROL6  = 0x0E,
    ES_ADCCONTROL7   = 0x0F, ES_ADCCONTROL8   = 0x10, ES_ADCCONTROL9  = 0x11,
    ES_ADCCONTROL10  = 0x12, ES_ADCCONTROL11  = 0x13, ES_ADCCONTROL12 = 0x14,
    ES_ADCCONTROL13  = 0x15, ES_ADCCONTROL14  = 0x16,
    ES_DACCONTROL1   = 0x17, ES_DACCONTROL2   = 0x18, ES_DACCONTROL3  = 0x19,
    ES_DACCONTROL4   = 0x1A, ES_DACCONTROL5   = 0x1B,
    ES_DACCONTROL16  = 0x26, ES_DACCONTROL17  = 0x27,
    ES_DACCONTROL20  = 0x2A, ES_DACCONTROL21  = 0x2B, ES_DACCONTROL23 = 0x2D,
    ES_LOUT1_VOL     = 0x2E, ES_ROUT1_VOL     = 0x2F,
    ES_LOUT2_VOL     = 0x30, ES_ROUT2_VOL     = 0x31,
};

// ---- 增益/路由配置 ----
#define ES_ADC_PGA_ECHO        0x88   // 高增益档(+24dB)
#define ES_ADC_PGA_RECORD      0xAA
// v1.110: LINE IN 模拟 PGA 由 0x00(0dB) 改为 0x88(+24dB, L/R 各 +24dB)。
// 实测 0dB 时 ADC 原始语音峰值仅 17~44(满量程 32768), 数字后级被迫放大 30x,
// 同时把 ADC 后固定的 +708 脉冲/量化噪声一起放大 -> 嗤嗤拉拉/破音; 提到 +24dB 后
// 语音先被模拟前端抬足 16 倍, 固定数字干扰相对低 24dB, 用户实测破音明显消失。
// 2026-12-31: RX 次级串入 1uF 隔直电容后偏磁解除、真实信号幅度增大, 0x88 导致正半周
// 顶死 +32767 (3435 样本削顶); 运行时降到 0x44(+12dB) 后削顶 3435->61 且末段归零,
// 底噪 (-30,23) 干净, 故将默认固化为 0x44, 留足模拟余量。
// 2027-01-01: RX 改成 K 头 AF 直连(无隔直/无变压器)后输入电平又高约 12dB, +12dB 下强语音
// 每秒上千样本撞满 ±32767 (ADC 硬截断, 数字限幅器救不回)。PGA 降到 0dB(0x00) 拿满模拟
// 余量, 响度由数字侧固定 ×4 补回(见 app_core.cpp RX_ANALOG_PGA_COMP)。
#define ES_ADC_PGA_LINEIN      0x00
#define ES_ADC_INPUT_ROUTE     0x50   // LIN2+RIN2 (3.5mm LINE IN)
#define ES_ADCPOWER_VAL        0x08
#define ES_OUT_VOL_VAL         0x24

// TX-5DR VoiceTxOutputPipeline: 帧带本地接收时间戳, 供 stale-frame dropping 用。
// 16bit PCM (int16 小端), 48kHz 20ms: WSS 载荷 1920B, 帧总长 1921B。
// rx_ms 只是固件队列元数据, 不上 WSS。
typedef struct {
    int16_t data[AUDIO_FRAME_SAMPLES];
    uint32_t rx_ms;
} pcm_frame_t;

AudioIO audioIO;

// ---- RX(接收)链路: 时分复用, 不做全双工同时工作 ----
// 用户明确: 接收时 TX 音频链路可不工作; 发射时 RX 链路必须关闭。
// _rx_enabled: RX 功能是否存在 (常驻 true, 需要接收能力)
// _tx_mode:    当前是否处于发射态 -> v1.21 起 ADC 常通不再断电, 仅让 rx_task 丢弃数据。
//              发射时 TX 不读 rx_handle, RX 数据在软件层切断, 不进 WSS/播放。
static volatile bool _rx_enabled = true;
static volatile bool _tx_mode = false;

AudioIO::AudioIO()
    : _rx_cb(nullptr),
#ifdef UVK5_WEBRTC
      _rx_cb2(nullptr),
#endif
      _inited(false), _tx_q(nullptr),
      _rx_task(nullptr), _tx_task(nullptr),
      _tx_session_active(false), _tx_last_rx_ms(0), _tx_first_rx_ms(0),
      _tx_start_req(true), _ota_quiet(false) {}

void AudioIO::set_quiet(bool on) {
    _ota_quiet = on;
    if (on) flush_tx();
}

// ---- μ-law 编解码 (标准 G.711) ----
uint8_t audio_ulaw_encode(int16_t pcm) {
    int sign = 0x00, mask = 0x4000;
    if (pcm < 0) { pcm = -pcm; sign = 0x80; }
    if (pcm > 32635) pcm = 32635;
    pcm += 0x84;
    int exponent = 7;
    while ((pcm & mask) == 0 && exponent > 0) { mask >>= 1; exponent--; }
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

// ---- I2C 寄存器读写 ----
static bool es_write(uint8_t reg, uint8_t val) {
    Wire.beginTransmission(es8388_addr);
    Wire.write(reg);
    Wire.write(val);
    return Wire.endTransmission() == 0;
}

static uint8_t es_read(uint8_t reg) {
    Wire.beginTransmission(es8388_addr);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return 0xFF;
    Wire.requestFrom((uint8_t)es8388_addr, (uint8_t)1);
    return Wire.available() ? Wire.read() : 0xFF;
}

// [v1.151] I2C 写失败重试: ES8388 上电初期偶发 NACK, 一次失败不应让 DAC 静默失配。
static bool es_write_retry(uint8_t reg, uint8_t val, int tries = 2) {
    for (int i = 0; i < tries; i++) {
        if (es_write(reg, val)) return true;
        delayMicroseconds(200);
    }
    return false;
}

static void es_update(uint8_t reg, uint8_t mask, uint8_t val) {
    uint8_t v = es_read(reg);
    if (v == 0xFF) return;
    es_write_retry(reg, (uint8_t)((v & ~mask) | (val & mask)));
}

static void i2c_scan() {
    int n = 0;
    Serial.print("[es8388] I2C 扫描: ");
    for (uint8_t a = 1; a < 127; a++) {
        Wire.beginTransmission(a);
        if (Wire.endTransmission() == 0) { Serial.printf("0x%02X ", a); n++; }
    }
    Serial.printf("(共%d个)\n", n);
    if (n == 0) Serial.println("[es8388] 总线无设备 -> 检查 SDA/SCL + 3.3V + 共地");
}

// ES8388 初始化: 48kHz 标准配置 (对齐 esp_codec_dev es8388.c 单速 256*fs)
static bool es8388_init() {
    Wire.begin(ES8389_SDA, ES8389_SCL, 100000);
    delay(300);

    i2c_scan();
    const uint8_t addrs[] = {0x11, 0x10};
    bool found = false;
    for (uint8_t a : addrs) {
        Wire.beginTransmission(a);
        if (Wire.endTransmission() == 0) { es8388_addr = a; found = true; break; }
    }
    Serial.printf("[es8388] 探测地址=0x%02X (%s)\n", es8388_addr, found ? "found" : "NOT FOUND");
    if (!found) return false;

    // [v1.151] 初始化加固: 所有 es_write 检查返回值并重试, 不再静默忽略 I2C 失败。
    // 历史故障: 开机偶发一笔 I2C NACK 落在 CHIPPOWER/DACPOWER/DACCONTROL3 上,
    // 数字侧 [txdiag] 照常有 RMS 但 DAC 一直静音, 只有重启重新初始化才恢复。
    int wfail = 0;
#define ESW(reg, val) do { \
    if (!es_write_retry((uint8_t)(reg), (uint8_t)(val), 2)) { \
        wfail++; \
        Serial.printf("[es8388] I2C 写失败 reg=0x%02X val=0x%02X\n", \
                      (uint8_t)(reg), (uint8_t)(val)); \
    } \
} while (0)

    // ---- DAC 路径: 完整照搬小智 es8388_open (esp_codec_dev/device/es8388/es8388.c) ----
    ESW(ES_DACCONTROL3, 0x04);   // 0x04 mute / 0x00 unmute&ramp
    ESW(ES_CONTROL2,    0x50);
    ESW(ES_CHIPPOWER,   0x00);   // normal all and power up all
    // 【小智 es8388.c 配置】Disable the internal DLL (MCLK=256*fs 直接驱动)
    ESW(0x35, 0xA0);
    ESW(0x37, 0xD0);
    ESW(0x39, 0xD0);
    ESW(ES_MASTERMODE,  0x00);   // CODEC IN I2S SLAVE MODE
    ESW(ES_DACPOWER,    0xC0);   // disable DAC and disable Lout/Rout/1/2
    ESW(ES_CONTROL1,    0x12);   // Enfr=0, Play&Record Mode
    ESW(ES_DACCONTROL1, 0x18);   // 0x18:16bit iis
    ESW(ES_DACCONTROL2, 0x02);   // DACFsMode SINGLE SPEED; DACFsRatio 256
    ESW(ES_DACCONTROL16, 0x00);  // 0x00 audio on LIN1&RIN1 (数字DAC路径, 非旁路)
    ESW(ES_DACCONTROL17, 0x90);  // only left DAC to left mixer enable 0db
    ESW(ES_DACCONTROL20, 0x90);  // only right DAC to right mixer enable 0db
    ESW(ES_DACCONTROL21, 0x80);  // ADC/DAC 共用 LRCK
    ESW(ES_DACCONTROL23, 0x00);  // vroi=0
    ESW(ES_DACCONTROL5,  0x00);  // DAC 数字音量 0dB (小智: 0=0dB, 0xC0=-96dB)
    ESW(ES_DACCONTROL4,  0x00);
    // 四路输出驱动全部 0x1E(0dB): 游戏机的 3.5mm LINE OUT 实际取哪一路不确定,
    // 上轮把 OUT2 归零导致 TX 电平掉到接近静音 -> 信噪比崩坏、失真。回退四路全开。
    // (小智底层 es8388_open 虽写 26/27=0, 但上层 es8388_apply_output_driver_volumes
    //  会把 0x2E~0x31 四路统一覆盖为 0x24; 说明这块板 OUT2 同样是有效输出。)
    ESW(ES_LOUT1_VOL, 0x1E);
    ESW(ES_ROUT1_VOL, 0x1E);
    ESW(ES_LOUT2_VOL, 0x1E);
    ESW(ES_ROUT2_VOL, 0x1E);
    ESW(ES_DACPOWER,    0x3C);   // 0x3c Enable DAC and Lout/Rout/1/2

    // ---- ADC 输入路由 (LIN2+RIN2, 3.5mm LINE IN) ----
    // v1.21 根治: ADC 始终常通, 不随 PTT 关/开, 避免上电直流瞬态。
    // RX 数据在软件层 if(_tx_mode) continue 丢弃, TX 不读 rx_handle,
    // 两条链独立, 无需断电防串扰。
    ESW(ES_ADCPOWER,    0xFF);   // 先关 ADC (初始化瞬间, 随后立即上电)
    if (_rx_enabled) {
        ESW(ES_ADCCONTROL1, ES_ADC_PGA_LINEIN);  // LINE IN PGA 0dB(0x00), 直连信号留足模拟余量防撞轨
        ESW(ES_ADCCONTROL2, ES_ADC_INPUT_ROUTE);
        ESW(ES_ADCCONTROL3, 0x02);   // stereo
        ESW(ES_ADCCONTROL4, 0x0C);   // 16bit I2S
        ESW(ES_ADCCONTROL5, 0x02);   // single speed, ratio 256
        ESW(ES_ADCCONTROL7, 0x00);
        ESW(ES_ADCCONTROL8, 0x00);   // LADC 0dB
        ESW(ES_ADCCONTROL9, 0x00);   // RADC 0dB
        ESW(ES_ADCCONTROL10, 0x00);
        ESW(ES_ADCCONTROL11, 0x00);
        ESW(ES_ADCCONTROL12, 0x00);
        ESW(ES_ADCCONTROL13, 0x00);
        ESW(ES_ADCCONTROL14, 0x00);
        ESW(ES_ADCPOWER, ES_ADCPOWER_VAL);  // ADC 常通: 上电后不再随 PTT 关闭
    }

    // 【小智 es8388_start·关键】启动 DAC 内部状态机:
    // 小智在每次开始播放时, 若 DACCONTROL21 变化会执行 CHIPPOWER 0xF0 -> 0x00
    // 来 "start state machine"。原代码从未执行, DAC 可能一直未真正启动 -> 无声。
    ESW(ES_CHIPPOWER, 0xF0);
    ESW(ES_CHIPPOWER, 0x00);
    ESW(ES_DACPOWER,  0x3C);   // power up dac and line out
    ESW(ES_DACCONTROL3, 0x00); // unmute DAC (bit2=0), 显式写替代 es_update:
                               // 原 es_update 读回 0xFF 时直接 return, 会漏掉 unmute
    delay(50);

    // 读回校验 TX 输出必需的三寄存器, 异常补写一次; 仍异常则 init 失败(不再假装成功)
    uint8_t r_d3 = es_read(ES_DACCONTROL3);
    uint8_t r_dp = es_read(ES_DACPOWER);
    uint8_t r_l2 = es_read(ES_LOUT2_VOL);
    if ((r_d3 == 0xFF) || (r_d3 & 0x04) || (r_dp != 0x3C) || (r_l2 != 0x1E)) {
        Serial.printf("[es8388] DAC 校验异常 d3=0x%02X dp=0x%02X l2=0x%02X -> 补写\n",
                      r_d3, r_dp, r_l2);
        ESW(ES_CHIPPOWER, 0xF0);
        ESW(ES_CHIPPOWER, 0x00);
        ESW(ES_DACPOWER,  0x3C);
        ESW(ES_DACCONTROL3, 0x00);
        ESW(ES_LOUT2_VOL, 0x1E);
        delay(20);
        r_d3 = es_read(ES_DACCONTROL3);
        r_dp = es_read(ES_DACPOWER);
        r_l2 = es_read(ES_LOUT2_VOL);
    }
#undef ESW

    // PA_EN 恢复 HIGH: 与所有历史版本/参考项目一致。
    // 之前拉低仅为"判别实验"遗留的脏状态, 现恢复默认。3.5mm LINE OUT 直出不受影响。
    pinMode(ES8389_PA_EN, OUTPUT);
    digitalWrite(ES8389_PA_EN, HIGH);

    Serial.printf("[es8388] 初始化完成(wfail=%d), 关键寄存器:\n", wfail);
    Serial.printf("  CTRL1=0x%02X ADCPWR=0x%02X ADC1=0x%02X ADC2=0x%02X "
                  "ADC4=0x%02X DACPWR=0x%02X LOUT1=0x%02X "
                  "DAC3=0x%02X LOUT2=0x%02X\n",
                  es_read(ES_CONTROL1), es_read(ES_ADCPOWER), es_read(ES_ADCCONTROL1),
                  es_read(ES_ADCCONTROL2), es_read(ES_ADCCONTROL4),
                  es_read(ES_DACPOWER), es_read(ES_LOUT1_VOL),
                  r_d3, r_l2);
    if ((r_d3 == 0xFF) || (r_d3 & 0x04) || (r_dp != 0x3C) || (r_l2 != 0x1E)) {
        Serial.println("[es8388] DAC 关键寄存器校验失败 -> 初始化失败");
        return false;
    }
    return true;
}

// ---- I2S 初始化: i2s_std 新驱动 (小智/验证项目逐项一致) ----
static bool i2s_std_init() {
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 256;
    chan_cfg.auto_clear = true;

    esp_err_t e = i2s_new_channel(&chan_cfg, &tx_handle, &rx_handle);
    if (e != ESP_OK) {
        Serial.printf("[audio] i2s_new_channel 失败: %d\n", e);
        return false;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = I2S_HW_RATE,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = (gpio_num_t)ES8389_MCLK,
            .bclk = (gpio_num_t)ES8389_BCLK,
            .ws   = (gpio_num_t)ES8389_WS,
            // 与验证项目(小智 echo/LIN2) 逐项一致: gpio_cfg.dout=GPIO10, din=GPIO46。
            // 之前交叉映射(dout=46/din=10)导致 RX 读到悬空 0xFFFF 全 -1。
            .dout = (gpio_num_t)ES8389_DOUT,  // S3 发送 -> GPIO10 (验证项目 AUDIO_I2S_GPIO_DOUT)
            .din  = (gpio_num_t)ES8389_DIN,   // S3 接收 <- GPIO46 (验证项目 AUDIO_I2S_GPIO_DIN)
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    // 小智/验证项目用 left_align=true (左对齐), 显式设置
    std_cfg.slot_cfg.left_align = true;

    e = i2s_channel_init_std_mode(tx_handle, &std_cfg);
    if (e != ESP_OK) { Serial.printf("[audio] TX init 失败: %d\n", e); return false; }
    e = i2s_channel_init_std_mode(rx_handle, &std_cfg);
    if (e != ESP_OK) { Serial.printf("[audio] RX init 失败: %d\n", e); return false; }
    e = i2s_channel_enable(tx_handle);
    if (e != ESP_OK) { Serial.printf("[audio] TX enable 失败: %d\n", e); return false; }
    if (_rx_enabled) {
        e = i2s_channel_enable(rx_handle);
        if (e != ESP_OK) { Serial.printf("[audio] RX enable 失败: %d\n", e); return false; }
    }
    Serial.printf("[audio] i2s_std 就绪: %dHz MCLK256 left_align DOUT=%d DIN=%d\n",
                  I2S_HW_RATE, ES8389_DOUT, ES8389_DIN);
    return true;
}

bool AudioIO::init() {
    if (_inited) return true;

    // [v1.148] 音频任务动态优先级(均绑 core1):
    //   活跃方向(接收时 audio_rx / 发射时 audio_tx) = 9: 压过 webrtc_enc/send/peer(5)。
    //   实测(TX 段): audio_tx 原 prio4 被 Opus 解码(prio5)抢占 -> txwrite avg_dt=24ms,
    //   max_dt 100~260ms, _tx_q 常驻 4~6 帧(80~120ms), 每秒丢 ~9 帧; 提级后应回到 50帧/s。
    //   非活跃方向: 发射时 audio_rx 仍要 20ms 喂静音保活帧(v1.146), 保持原级 6
    //   (高于 webrtc 5 但低于 audio_tx 9, 不抢活跃播放方向);
    //   接收时 audio_tx 只写静音, 给 4。
    //   上限 9 < WiFi/lwIP/esp_timer 内部任务(18~23), 不会饿死网络栈。

    // 先起 I2S/MCLK, 等稳定后再初始化 ES8388 (从模式依赖外部 MCLK)
    if (!i2s_std_init()) return false;
    delay(50);
    if (!es8388_init()) {
        Serial.println("[audio] ES8388 初始化失败");
        return false;
    }

    if (!_tx_q) _tx_q = xQueueCreate(16, sizeof(pcm_frame_t));
    else xQueueReset(_tx_q);

    _inited = true;
    if (_rx_enabled) {
        // 48kHz 全链后每帧 960 样本, I2S 采集必须硬实时: 优先级高于 webrtc_enc/webrtc_send/
    // webrtc_peer (均 prio5/core1), 避免 Opus 48k 编码把 rx_task 挤到 >20ms/帧导致
    // 稳态只跑 43 帧/秒 (缺 7 帧/秒 -> 卡顿/颤音)。官方 esp-webrtc-solution 音频任务
    // 优先级 10 同样高于控制面。
    // [v1.148] 按方向动态提级: 接收态 audio_rx=9 最高, audio_tx 空闲 4;
    // 发射态 audio_tx=9 最高, audio_rx 降到 5(仍需 20ms 喂静音保活 v1.146)。
    xTaskCreatePinnedPSRAM(rx_task_entry, "audio_rx", 6144, this, AUDIO_PRIO_ACTIVE, &_rx_task, 1);
    } else {
        Serial.println("[audio] RX 已禁用 (只发射, 不开ADC/不跑rx_task)");
    }
    xTaskCreatePinnedPSRAM(tx_task_entry, "audio_tx", 6144, this, AUDIO_PRIO_IDLE, &_tx_task, 1);
    // 若 init 前已被置成发射态, 按当前方向补一次提级
    if (_tx_task) vTaskPrioritySet(_tx_task, _tx_mode ? AUDIO_PRIO_ACTIVE : AUDIO_PRIO_IDLE);
    if (_rx_task) vTaskPrioritySet(_rx_task, _tx_mode ? AUDIO_PRIO_RX_DURING_TX : AUDIO_PRIO_ACTIVE);
    Serial.println("[audio] ES8388 I2S 就绪 (全链 48kHz 零重采样, MCLK 12.288MHz)");
    return true;
}

void AudioIO::set_rx_callback(rx_cb_t cb) { _rx_cb = cb; }

// [WebRTC] 第二个 RX 订阅者: app_core 的 WSS 回调占用 _rx_cb, WebRTC 需要
// 同时拿到同一份麦克风 PCM。用独立槽位追加, 不影响原 WSS 链路 (可回退)。
#ifdef UVK5_WEBRTC
void AudioIO::set_rx_callback2(rx_cb_t cb) { _rx_cb2 = cb; }
#endif

bool AudioIO::feed_tx_pcm(const uint8_t *pcm, size_t n) {
    if (!_inited || !_tx_q) return false;
    pcm_frame_t frame;
    size_t written = 0;
    // 载荷按 1920B (960×int16 LE) 切片; 48kHz 1:1, 无重采样。
    while (written + AUDIO_FRAME_BYTES <= n) {
        memcpy(frame.data, pcm + written, AUDIO_FRAME_BYTES);
        frame.rx_ms = millis();   // 本地到达时刻, 供 VoiceTxOutputPipeline 判 stale
        // 【卡顿修复】入队时限深 6 帧(120ms): 一旦积压超过 3 帧就丢最旧帧,
        // 让队列深度恒定 <=6, 帧龄 < 200ms 的 stale 阈值, 同时避免队列空 underrun。
        // 原逻辑只在队列满(16帧=320ms)时才丢, 稳态积压 5~7 帧(100~140ms)
        // 已超阈值 -> 消费端持续 stale 丢弃 -> 每秒只播 22~34 帧 -> 断续。
        // TX-5DR 原则 "prefer dropping late frames": 宁可入队时丢旧帧, 不播迟到音频。
        while (uxQueueMessagesWaiting(_tx_q) >= 6) {
            pcm_frame_t drop;
            if (xQueueReceive(_tx_q, &drop, 0) != pdTRUE) break;
        }
        xQueueSend(_tx_q, &frame, 0);
        written += AUDIO_FRAME_BYTES;
    }
    return true;
}

// 时分复用(根治版 v1.21): ADC 始终常通, 不再随 PTT 关/开。
// 旧版 TX 时写 0xFF 彻底断 ADC 模拟电路, 松开时写 0x08 重新上电 →
// 模拟工作点重建产生 ~1s 满幅负直流瞬态(巨响根源) + I2S read bad 暴增。
// 根治: ADC 常通(初始化已是 0x08), PTT 切换只置 _tx_mode 标志,
// rx_task 里 if(_tx_mode) continue 已在软件层彻底切断 RX 进 WSS/播放。
// 安全性: TX 音频来自 _tx_q(WebUI μ-law帧), 不读 rx_handle, 两条链完全独立,
// ADC 常通不会把 LINE IN 串进发射。这样零延迟、零上电瞬态。
void AudioIO::set_tx_mode(bool tx) {
    if (_tx_mode == tx) return;
    _tx_mode = tx;
    // [v1.148] 发射/接收切换时动态提级活跃方向音频任务, 降低非活跃方向:
    // TX: audio_tx=9 最高(压过 Opus 编解码 5); audio_rx=6 仍按 20ms 喂静音保活。
    // RX: audio_rx=9 最高; audio_tx=4 只写静音。
    if (tx) {
        if (_tx_task) vTaskPrioritySet(_tx_task, AUDIO_PRIO_ACTIVE);
        if (_rx_task) vTaskPrioritySet(_rx_task, AUDIO_PRIO_RX_DURING_TX);
    } else {
        if (_rx_task) vTaskPrioritySet(_rx_task, AUDIO_PRIO_ACTIVE);
        if (_tx_task) vTaskPrioritySet(_tx_task, AUDIO_PRIO_IDLE);
    }
    if (!_inited) return;
    if (tx) {
        // [v1.151] TX 态 DAC 只读巡检: 正常时完全不碰硬件(不重启动状态机, 无 pop);
        // 仅当 mute 位被置起 / DAC 掉电 / OUT2 归零 / I2C 读回 0xFF 时才幂等补写恢复。
        // 用于覆盖长时间运行后 ES8388 状态机失锁或偶发寄存器异常导致的"TX 无声,
        // 重启 ESP32 才有语音"故障, 并把寄存器值打进日志以便下次现场直接定性。
        uint8_t d3 = es_read(ES_DACCONTROL3);
        uint8_t dp = es_read(ES_DACPOWER);
        uint8_t l2 = es_read(ES_LOUT2_VOL);
        if ((d3 == 0xFF) || (d3 & 0x04) || (dp != 0x3C) || (l2 != 0x1E)) {
            Serial.printf("[txdiag] DAC 异常 d3=0x%02X dp=0x%02X l2=0x%02X -> 幂等恢复\n",
                          d3, dp, l2);
            es_write_retry(ES_CHIPPOWER, 0xF0, 2);
            es_write_retry(ES_CHIPPOWER, 0x00, 2);
            es_write_retry(ES_DACPOWER,  0x3C, 2);
            es_write_retry(ES_DACCONTROL3, 0x00, 2);
            es_write_retry(ES_LOUT2_VOL, 0x1E, 2);
            delay(20);
            d3 = es_read(ES_DACCONTROL3);
            dp = es_read(ES_DACPOWER);
            l2 = es_read(ES_LOUT2_VOL);
            Serial.printf("[txdiag] DAC 恢复后 d3=0x%02X dp=0x%02X l2=0x%02X %s\n",
                          d3, dp, l2,
                          ((d3 != 0xFF) && !(d3 & 0x04) && (dp == 0x3C) && (l2 == 0x1E))
                              ? "OK" : "仍异常");
        } else {
            Serial.printf("[txdiag] DAC 正常 d3=0x%02X dp=0x%02X l2=0x%02X\n", d3, dp, l2);
        }
        Serial.println("[audio] TX 态: RX 数据软件丢弃 (ADC 常通) [prio tx=9 rx=6]");
    } else {
        Serial.println("[audio] RX 态: RX 链路恢复 (ADC 常通, 无上电瞬态) [prio rx=9 tx=4]");
    }
}

void AudioIO::flush_tx() {
    if (_tx_q) xQueueReset(_tx_q);
    // TX-5DR: 新 PTT 会话 -> 置 inactive, tx_task 重新进入 startup gating,
    // 攒够小启动缓冲才开播, 不把旧帧 late-flush 出来。
    _tx_session_active = false;
    // v1.61: 新 PTT 会话 -> 起始软起重新计时 (前 60ms 静音 + 240ms 余弦渐入)。
    _tx_start_req = true;
    // 不再 disable/enable TX I2S 通道: 停 BCLK/LRCK 会让从模式 ES8388 DAC
    // 重新锁定, 模拟工作点重建产生 <1s 直流瞬态 -> 经 1µF 进 K 头 MIC,
    // 远端听到"按下 PTT 头一下"的电流声(pop)。该瞬态在 DAC 之后的模拟域,
    // 数字探针(txdiag/grms)看不到, 与抓包"数字流干净但远端响"完全吻合。
    // tx_task 每 20ms 无条件 i2s_channel_write 覆盖整个 dac[], 队列空则填
    // 静音, 通道常通即可自然冲掉旧帧残留, 无需停时钟。RX 侧早已用同样的
    // "常通 + 软件 gating"方案根治上电瞬态(set_tx_mode 注释)。
}

bool AudioIO::is_tx_idle() {
    if (!_tx_q) return true;
    return uxQueueMessagesWaiting(_tx_q) == 0;
}

void AudioIO::rx_task_entry(void *arg) { static_cast<AudioIO *>(arg)->rx_task(); }
void AudioIO::tx_task_entry(void *arg) { static_cast<AudioIO *>(arg)->tx_task(); }

void AudioIO::rx_task() {
    // I2S 硬件 48kHz 立体声: 每 20ms = 960 帧 * 2ch, 与上层严格 1:1, 零重采样
    const int HW_FRAMES = AUDIO_FRAME_SAMPLES;  // 960
    static int16_t raw[HW_FRAMES * 2];          // 3840B
    // 48kHz 单帧 1920B PCM 放静态区, 不占任务栈: rx_task 栈帧与 8kHz 基线一致,
    // 避免 i2s_channel_read / Serial.printf 嵌套调用时撑爆 4096B PSRAM 任务栈。
    static int16_t pcm[AUDIO_FRAME_SAMPLES];
    size_t read_bytes = 0;
    // 语音带通 (fs=48kHz): 按时间常数换算, 保持与原 8kHz 基线 300-3400Hz 幅频等价
    // (离线验证 tools/_verify_48k_plan.py: 带内最大偏差 0.837dB)
    float hp1_x1=0,hp1_y1=0,hp2_x1=0,hp2_y1=0;
    float lp1_y1=0, lp2_y1=0;
    const float kHP = 0.989842f; // 两级 DC blocker, 单级 -3dB@~76Hz (原 8k kHP=0.95 对应 ~64Hz)
    const bool  HP_BYPASS = false;
    const bool  RX_DIRECT_OUT = false;
    const float kLP = 0.4100f;   // 两级低通 y=(1-k)y1+k·x, 单级 -3dB@~4.5kHz;
                                 // 4kHz 以上带外噪声抑制比原 8k 更干净, 语音带内等价
    // [v1.149→v1.150] 工频双陷波 (RBJ notch 级联, fs=48kHz, f0=50/100Hz, Q=10):
    //   K 头 AF 直连后地环路/电源 50.00Hz 及其二次谐波 100Hz 进入 ADC
    //   (实测 50Hz≈453/100Hz≈145; 50Hz 陷波后 50Hz≈0.9 但 100Hz≈49 仍可闻)。
    //   两级窄陷波只压 45~55Hz / 90~110Hz, 300~3400Hz 语音带增益 0dB;
    //   Q=10 极点半径≈0.99984/0.99967, float 稳定。进 rx_task 算一次系数。
    const float NF[2] = { 50.0f, 100.0f };
    float nb0[2], nb1[2], nb2[2], na1[2], na2[2];
    float nx1[2]={0,0}, nx2[2]={0,0}, ny1[2]={0,0}, ny2[2]={0,0};
    for (int k = 0; k < 2; k++) {
        const float w0n = 2.0f * 3.14159265f * NF[k] / (float)I2S_HW_RATE;
        const float cn  = cosf(w0n);
        const float an  = sinf(w0n) / (2.0f * 10.0f);
        nb0[k] = 1.0f / (1.0f + an);
        nb1[k] = (-2.0f * cn) / (1.0f + an);
        nb2[k] = nb0[k];
        na1[k] = nb1[k];
        na2[k] = (1.0f - an) / (1.0f + an);
    }
    int64_t d_sum=0; uint32_t d_cnt=0,d_clipLo=0,d_clipHi=0,d_last_ms=millis();
    int32_t d_min=32767, d_max=-32768;
    int32_t r_min=32767, r_max=-32768;
    uint32_t reads_ok=0, reads_bad=0;
    while (_inited) {
        if (_ota_quiet) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        {
            esp_err_t e = i2s_channel_read(rx_handle, raw, sizeof(raw), &read_bytes, pdMS_TO_TICKS(200));
            if (e != ESP_OK || read_bytes != sizeof(raw)) { reads_bad++; vTaskDelay(pdMS_TO_TICKS(5)); continue; }
        }
        reads_ok++;
        // 发射态: 只消费 DMA 防止溢出, 不处理 RX 语音。
        // [v1.146] 但仍给上层送一帧全 0 PCM: 发射期间按 20ms 节拍向 WebRTC 喂
        // 静音帧, 保持设备->对端的 RTP 媒体流(否则 sent=0/s, 对端约 9s 判定断链
        // 并 close DTLS(ret -30848) -> 重建 agent 重连空窗 -> TX 队列 underrun
        // 断续; 2027-01-01 长发声实测每段 PTT 9.0~9.6s 必断)。app_core::on_rx_audio
        // 在 trx_tx 分支只把该帧转给 webrtc_app_on_rx_pcm, 不进 WSS/录音/AGC。
        if (_tx_mode) {
            memset(pcm, 0, sizeof(pcm));
            if (_rx_cb) _rx_cb(pcm, AUDIO_FRAME_SAMPLES);
            continue;
        }
        // 去直流由下面两级 DC blocker 逐样本完成(HP_BYPASS=false), 不丢帧、无静默期。
        for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
            int32_t a = raw[2 * i];
            int32_t b = a;
            if (b < r_min) r_min = b;
            if (b > r_max) r_max = b;
            d_sum += a; d_cnt++;
            if (a < d_min) d_min = a;
            if (a > d_max) d_max = a;
            if (a <= -32000) d_clipLo++;
            if (a >= 32000) d_clipHi++;
            if (RX_DIRECT_OUT) {
                // ADC 原始 PCM 直出: 不滤波/不加增益/不限幅, 与 TX 原声直出对齐。
                pcm[i] = (int16_t)a;
                continue;
            }
            float x = (float)a;
            float y;
            if (HP_BYPASS) {
                y = x;              // 旁路软件高通, 只保留低通
            } else {
                y = kHP * (hp1_y1 + x - hp1_x1);
                hp1_x1 = x; hp1_y1 = y; x = y;
                y = kHP * (hp2_y1 + x - hp2_x1);
                hp2_x1 = x; hp2_y1 = y;
            }
            y = lp1_y1 + kLP * (y - lp1_y1); lp1_y1 = y;
            y = lp2_y1 + kLP * (y - lp2_y1); lp2_y1 = y;
            // [v1.150] 50/100Hz 双陷波级联
            for (int k = 0; k < 2; k++) {
                float yn = nb0[k] * y + nb1[k] * nx1[k] + nb2[k] * nx2[k]
                         - na1[k] * ny1[k] - na2[k] * ny2[k];
                nx2[k] = nx1[k]; nx1[k] = y;
                ny2[k] = ny1[k]; ny1[k] = yn;
                y = yn;
            }
            int32_t s = (int32_t)(y);
            if (s > 32767) s = 32767; else if (s < -32768) s = -32768;
            pcm[i] = (int16_t)s;
        }
        uint32_t d_now = millis();
        if (d_now - d_last_ms >= 1000) {
            Serial.printf("[rx] L[%ld,%ld] R[%ld,%ld] avg=%lld 削顶:%u/%u read ok/bad=%u/%u\n",
                          (long)d_min, (long)d_max, (long)r_min, (long)r_max,
                          (long long)(d_cnt ? d_sum/d_cnt : 0),
                          (unsigned)d_clipLo, (unsigned)d_clipHi,
                          (unsigned)reads_ok, (unsigned)reads_bad);
            d_sum=0; d_cnt=d_clipLo=d_clipHi=0;
            d_min=32767; d_max=-32768; r_min=32767; r_max=-32768;
            reads_ok=reads_bad=0;
            d_last_ms=d_now;
        }
        if (_rx_cb) _rx_cb(pcm, AUDIO_FRAME_SAMPLES);
#ifdef UVK5_WEBRTC
        if (_rx_cb2) _rx_cb2(pcm, AUDIO_FRAME_SAMPLES);
#endif
    }
    vTaskDelete(nullptr);
}

void AudioIO::tx_task() {
    static pcm_frame_t frame;   // 1924B 放静态区, 与 rx_task 对称, 降低 PSRAM 栈压力
    // 48kHz 960 样本 -> 硬件帧 1:1, 立体声
    const int HW_FRAMES = AUDIO_FRAME_SAMPLES;
    static int16_t dac[HW_FRAMES * 2];
    // 【原声直出基线】TX 链上不做任何幅度/滤波/限幅处理: μ-law 解码后直接上采样送 DAC。
    // 目的: 先建立干净基线, 听测后再逐项加回处理(一次一个), 定位失真来源。

    // 【只读诊断】TX 收到的 μ-law 帧统计: RMS/峰值/过零率(过零率高=尖锐高频噪声)。
    // 不改变任何音频数据, 仅统计 + 镜像到软件环回缓冲供 WSS 抓帧做 FFT。
    int64_t d_tx_sum = 0, d_tx_sum2 = 0;
    uint32_t d_tx_cnt = 0, d_tx_zc = 0, d_tx_frames = 0, d_tx_last = millis();
    int32_t d_tx_min = 32767, d_tx_max = -32768;
    int16_t d_tx_prev = 0;

    // TX-5DR VoiceTxOutputPipeline 本地状态
    int startup_frames = 0;                  // 本会话已收帧数 (启动缓冲)
    uint32_t pipe_stale = 0, pipe_underrun = 0, pipe_last = millis();

    // v1.61 TX 起始软起: 本会话已输出样本数 (到 SOFT_TOTAL 后不再衰减)
    const uint32_t SOFT_SIL   = AUDIO_SAMPLE_RATE * 60u / 1000u;    // 60ms 精确 0
    const uint32_t SOFT_RAMP  = AUDIO_SAMPLE_RATE * 240u / 1000u;   // 240ms 余弦渐入
    const uint32_t SOFT_TOTAL = SOFT_SIL + SOFT_RAMP;
    uint32_t soft_n = SOFT_TOTAL;   // 上电默认视为已软起过, 等首个会话置 0

    // 48kHz 单声道 src[] 铺成立体声 dac[], 1:1 拷贝, 零重采样
    auto to_stereo = [&](const int16_t *src) {
        for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
            dac[2 * i] = dac[2 * i + 1] = src[i];
        }
    };

    while (_inited) {
        if (_ota_quiet) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        // v1.61: 新 PTT 会话(flush_tx 置位) -> 起始软起重新计时
        if (_tx_start_req) { _tx_start_req = false; soft_n = 0; }

        // ---- TX-5DR VoiceTxOutputPipeline ----
        // 策略(严格对齐 tx5dr_realtime_audio.md:360-381):
        //  · 非阻塞取帧; 固定 20ms 播放节拍, 不受浏览器生产节奏驱动
        //  · 帧到达超过 100ms 未播 -> stale, 直接丢弃(宁可丢帧不播旧音频)
        //  · PTT 启动攒 2 帧小缓冲才开播; 首帧/长间隔后不预填大缓冲
        //  · 欠载 -> 短静音后凭 fresh 帧恢复
        // 【断续修复】队列空时阻塞等待一帧(最多20ms), 不再非阻塞轮询。
        // 原写法 timeout=0: 队列一空就全速 memset(dac,0) 灌静音,
        // 直到填满 DMA 8*256=2048帧=42.7ms@48k, 随后新到帧必须排完这段静音
        // 才能写进 DMA -> 帧龄>100ms 被判 stale 丢弃 -> 每秒只播22~44帧(断续)。
        // 改为阻塞后队列空时任务挂起, DMA 内积压始终<=1帧, 帧龄稳定<20ms。
        BaseType_t got = xQueueReceive(_tx_q, &frame, pdMS_TO_TICKS(AUDIO_FRAME_MS));
        bool play = false;
        if (got == pdTRUE) {
            uint32_t age = millis() - frame.rx_ms;
            if (age > 200) {   // 兜底: 正常由入队限深保证帧龄<60ms, 这里只挡异常迟到帧
                // stale frame: 迟到, 丢弃 (line 378: dropping late frames)
                pipe_stale++;
            } else if (!_tx_session_active) {
                // 新会话首帧: 直接播放, 不再攒 2 帧 gating (避免人为丢一帧)
                _tx_session_active = true;
                _tx_first_rx_ms = frame.rx_ms;
                startup_frames = 1;
                play = true;
            } else {
                startup_frames++;
                play = true;   // 不再要求 >=2, 每帧都播
            }
            _tx_last_rx_ms = frame.rx_ms;
        } else {
            // 队列空: 会话超时则重置, 下次首帧重新 gating (line 381: 不 prefill)
            if (_tx_session_active && (millis() - _tx_last_rx_ms) > 60) {
                _tx_session_active = false;
                startup_frames = 0;
                pipe_underrun++;
            }
        }
        // 流水线只读诊断 (每秒)
        if (millis() - pipe_last >= 1000) {
            Serial.printf("[vtxpipe] stale=%u underrun=%u\n",
                          (unsigned)pipe_stale, (unsigned)pipe_underrun);
            pipe_stale = pipe_underrun = 0; pipe_last = millis();
        }

        if (play) {
            int16_t src[AUDIO_FRAME_SAMPLES];
            // v1.50 原声直出: 载荷已是 16bit PCM, 直接拷贝(不衰减/不噪声门/不滤波/不软限幅)
            memcpy(src, frame.data, AUDIO_FRAME_BYTES);
            // ---- v1.61 TX 起始软起 (仅新 PTT 会话前 300ms) ----
            // 原因: 数字静音期间电台 MIC AGC 会把增益顶到最大, 一有信号就先"响一下"
            // (远端听感=开头一点点电流声/沙沙, 说话后被掩蔽)。这里让 TX 先从精确 0
            // 开始, 再用 240ms 余弦渐入, AGC 在低电平下完成收敛后再到满幅。
            for (int i = 0; i < AUDIO_FRAME_SAMPLES && soft_n < SOFT_TOTAL; i++, soft_n++) {
                float g;
                if (soft_n < SOFT_SIL) {
                    g = 0.0f;
                } else {
                    float t = (float)(soft_n - SOFT_SIL) / (float)SOFT_RAMP;
                    g = 0.5f - 0.5f * cosf(3.14159265f * t);
                }
                src[i] = (int16_t)((float)src[i] * g);
            }
            // 【只读诊断】统计解码后的原始幅度, 不改动 src[]
            for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
                int32_t v = src[i];
                d_tx_sum += v;
                d_tx_sum2 += (int64_t)v * v;
                d_tx_cnt++;
                if (v < d_tx_min) d_tx_min = v;
                if (v > d_tx_max) d_tx_max = v;
                if ((v >= 0) != (d_tx_prev >= 0)) d_tx_zc++;
                d_tx_prev = (int16_t)v;
            }
            d_tx_frames++;
            uint32_t d_tx_now = millis();
            if (d_tx_now - d_tx_last >= 1000) {
                float mean = d_tx_cnt ? (float)d_tx_sum / d_tx_cnt : 0;
                float rms  = d_tx_cnt ? sqrtf((float)d_tx_sum2 / d_tx_cnt) : 0;
                float zcr  = d_tx_cnt ? (float)d_tx_zc / d_tx_cnt : 0;
                Serial.printf("[txdiag] frames=%u n=%u mean=%.1f rms=%.1f min=%ld max=%ld ZCR=%.3f\n",
                              (unsigned)d_tx_frames, (unsigned)d_tx_cnt,
                              mean, rms, (long)d_tx_min, (long)d_tx_max, zcr);
                d_tx_sum=d_tx_sum2=0; d_tx_cnt=d_tx_zc=d_tx_frames=0;
                d_tx_min=32767; d_tx_max=-32768; d_tx_last=d_tx_now;
            }
            to_stereo(src);
        } else {
            memset(dac, 0, sizeof(dac));
        }
        // 【只读诊断】测 i2s_channel_write 真实耗时/写入量/循环周期, 定位消费慢的根因
        {
            static uint32_t loops=0, wsum=0, wshort=0, t0=0, tsum=0;
            static int32_t maxdt=0;
            uint32_t t1 = millis();
            size_t w = 0;
            esp_err_t we = i2s_channel_write(tx_handle, dac, sizeof(dac), &w, pdMS_TO_TICKS(40));
            uint32_t dt = t1 - t0; t0 = t1; tsum += dt;
            loops++; wsum += (uint32_t)w;
            if (w < sizeof(dac)) wshort++;
            if ((int32_t)dt > maxdt) maxdt = (int32_t)dt;
            if (loops >= 50) {
                Serial.printf("[txwrite] loops=%u avg_dt=%lu ms max_dt=%ld avg_w=%lu/%u short=%u err=%d q=%u\n",
                              (unsigned)loops, (unsigned long)(tsum/loops), (long)maxdt,
                              (unsigned long)(wsum/loops), (unsigned)sizeof(dac),
                              (unsigned)wshort, (int)we,
                              (unsigned)(_tx_q ? uxQueueMessagesWaiting(_tx_q) : 0));
                // 单独打平均周期(用 millis 差值累计)
                loops=wsum=wshort=tsum=0; maxdt=0;
            }
        }
    }
    vTaskDelete(nullptr);
}
