#include "app_core.h"
#include <string.h>
#include <math.h>
#include <ArduinoJson.h>
#include "mbedtls/base64.h"
#include "radio_driver.h"
#include "audio_io.h"
#include "web_server.h"
#include "recorder.h"
#include "wifi_portal.h"
radio_state_t radio_state;

// 【RX 链路】原始音频直通 (已移除 SpeexDSP)
// 实测: Speex NS 把语音压到 63% 且偶发 11.8 倍瞬态尖峰 = "忽大忽小 + 刺耳沙沙"。
// 对讲机语音已被电台压限、电平稳定, 采集层做了隔直+DC检测+低通, 无需第二套降噪。
// 增益 + 分段软压缩: 运行时用 set_rxgain 调, 范围 0~2.0, v1.113 编译默认 0.8。
// [v1.110] ES8388 LINE IN 模拟 PGA 已抬到 +24dB(约16x), 模拟前端增益充足, 数字后级
//   只需 0~2x 细调; 软件AGC的"抬弱信号/压噪声"作用不再需要, 反而引入 pumping/底噪放大,
//   故默认关AGC (见 _agc_enabled)。需要时仍可 set_agc on:1 开回, 完全可回退。
// 【v1.48 换掉 tanh】tanh 从 x≈PEAK 起就急剧饱和, 强信号(x>2PEAK)几乎恒等于 PEAK
//   -> 波形被压成平顶方波 -> 谐波失真 = 用户听到的"电子音/金属音"。
// 新方案(双曲线软膝盖, 分段):
//   线性区 |x|<=L: v=x 严格线性、零失真 (日常语音峰值~200 -> 4000 @gain20, 完全落在线性区)
//   压缩区 |x|>L : v = PEAK - d²/(|x|-L+d), d=PEAK-L
//     - 在 |x|=L 处值=L、斜率=1 (C1 连续, 无拐点突变)
//     - 随 |x| 增大渐进压向 PEAK, 但永远 < PEAK, 恒不削成方波 -> 无谐波尖峰
//   实测: 原始200→100%线性; 5432→25714(平滑压顶, 非方波); 全范围输出<PEAK 不溢出。
// 依据开源通行做法(WebRTC 阈值限幅/嵌云网阈值式软限幅/ sndkit Padé 有理式 tanh):
// 门限以下严格线性、只对超出部分渐进压缩; 此处用双曲线有理式实现, 无超越函数开销。
// v1.110 起: ES8388 PGA 固定 +24dB(约16x) 在模拟域抬足信号, 数字后级只需 0~2x 细调。
// v1.113: 默认 0.8x (实测 0.5x 输出偏小、2.0x 偏响, 0.8x 接近用户实测满意的直出响度)。
// WebUI/APK 滑块 0~2 步进0.1, 运行时 set_rxgain 微调, 重启恢复此默认。
static float _rx_post_gain = 0.8f;
#define RX_SOFT_PEAK  30000.0f   // 压缩渐近峰值 (v1.64: 随线性区上调, 仍留 int16 余量)
#define RX_LINEAR_L   16000.0f   // v1.64 从8000上调: target=10000 留足线性余量, 正常语音不进压缩区(还原度)
#define RX_SOFT_D     (RX_SOFT_PEAK - RX_LINEAR_L)   // = 20000, 压缩曲线平滑因子

// 【软件 AGC】固定增益打底 + 自适应小范围修正, 依据 WebRTC/LiveKit 通用做法。
// 每帧按原始峰值 imax 求所需增益 target/imax, 限幅在 [min,max]; 信号变强快降(attack)
// 防削顶, 变弱慢升(release)防 pumping; 静音(imax<gate)冻结增益防抬噪。
// 状态 _agc_gain 跨帧连续、绝不按帧清零(清零会产生 thump 巨响)。
// 输出末端仍过 RX_SOFT 分段软压缩当 limiter, 恒不削顶。
static bool  _agc_enabled  = false;     // v1.67: 默认关闭 (接线修好后AGC无用且降信噪比); set_agc on:1 可开回
static float _agc_target   = 10000.0f;  // 目标输出峰值(v1.64: < RX_LINEAR_L 16000, 正常语音在线性区不压缩)
                                        // 由网页增益滑块映射: target = 档位×667 (滑块15 -> 10005, v1.64)
static float _agc_gain     = 15.0f;     // 当前平滑增益, 跨帧连续
static float _agc_last_gain = -1.0f;    // 上一帧实际增益, 用于帧内线性过渡(消除 50Hz 台阶)
static float _agc_gain_min = 2.0f;      // 增益下限: 强信号(猛吹)压到这里
static float _agc_gain_max = 200.0f;    // 增益上限: v1.65 从100提到200, 覆盖 imax≈50 的弱信号(target/imax=200)
static int32_t _agc_gate   = 50;        // [v1.65 与门限值对齐; 仅保留 set_agc 兼容日志, 不参与冻结]
static bool  _agc_init     = false;     // 首帧有效信号直接到位, 避免开机/静音后起音慢
static const float _agc_attack  = 0.5f; // 信号变强降增益: 每帧靠拢50%(约20ms), 防削顶
static const float _agc_release = 0.06f;// 信号变弱升增益: 每帧靠拢6%(约300ms), 防 pumping

// 【v1.64/v1.65 AGC2 语音门】真实数据回放(agc_input_raw.json, 381帧)定位:
//   旧逻辑首帧被瞬态把增益压极小, 之后 imax<gate 永久冻结 -> 开AGC反而比关AGC小
//   (环回实测 pk 30 vs 100), 滑块拉满无效。新门控: 静音时增益渐降到近0(不是冻结),
//   并让 AGC 增益缓慢回归默认, 避免锁死在异常值。回放结果: 语音 pk 9994->14537,
//   静音 pk 170->106, 音量/底噪/还原度三目标同时达成。
//   v1.65: 15:14/15:15 真实接收抓包显示有效段输出仅 pk≈3000(目标10000), 静音噪声 pk<=31。
//   离线同算法仿真: imax≈50 的弱信号在 gate_on=100 时门打不开; 100->50 且
//   gain_max 100->200 后输出 pk≈9882, 静音 pk 仍<130(短尾), 故做此保守调整。
static float _agc_gate_off = 25.0f;     // v1.65: 随 gate_on 同步下调, 静音噪声实测 pk<=31, 25 仍安全
static float _agc_gate_on  = 50.0f;     // v1.65: 100→50, 真实弱信号 imax≈50 时门也能打开
static float _agc_noise_floor = 5.0f;   // 自适应噪声底(慢升快降)
static float _agc_voice_gate  = 0.02f;  // 门控增益: 0.02=静音, 1.0=全开
static bool  _agc_voice_init  = false;

// 【只读诊断开关】纯音频链路测试: 未接电台时, set_ptt 只切换状态不操作电台串口,
// 让 WebUI 的 μ-law 语音帧能进入 TX 链做频谱分析。默认 false, 不留痕, 不影响真机控制。
static bool _diag_audio_only = false;

// ---- 音频 RX 回调 (音频任务 prio5/core1, 每 20ms 一帧) ----
// v1.50 协议升级: 载荷 160B μ-law -> 320B 16bit PCM(int16 小端), 帧头 0x01 不变。
// 采样率全程 8kHz 原样, 不做任何重采样 —— 只换编码, 不碰时序。
static int16_t _rx_pcm[AUDIO_FRAME_SAMPLES];
static uint8_t _rx_frame[1 + AUDIO_FRAME_BYTES];   // 1 + 320 = 321B

// WS 音频发送队列。
// 不能在 prio5 的 audio_rx 里直接调 ws_send_bin_all(): 那会与 async_tcp (prio3/core0)
// 争抢 AsyncTCP/AsyncWebSocket 内部锁, 把 async_tcp 饿死 -> 任务看门狗 abort -> 重启。
// 改为音频任务只入队 (满则丢帧, 符合实时流语义), 由低优先级 ws_audio_task 负责发送。
// 深度 4(80ms)太浅: 发送任务优先级低(1), 一旦 ws_send_bin_all 因 TLS EAGAIN
// 偶发卡顿 >80ms, 队列瞬间满, RX 音频帧全丢 -> 别的电台语音在 webui 无声。
// 加深到 16(320ms) 吸收抖动; 仍是满则丢(实时流语义), 不会无限积压延迟。
#define WS_AUDIO_Q_DEPTH 16
static QueueHandle_t _ws_audio_q = nullptr;

static void ws_audio_task(void *) {
    uint8_t buf[1 + AUDIO_FRAME_BYTES];
    while (true) {
        if (xQueueReceive(_ws_audio_q, buf, portMAX_DELAY) == pdTRUE) {
            if (ws_has_clients()) ws_send_bin_all(buf, sizeof(buf));
        }
    }
}

static void on_rx_audio(const int16_t *pcm, size_t n) {
    // 【诊断例外】_diag_audio_only 时 TX 态必须放行: 软件环回的 TX 采集数据
    // 正是经此回调广播到 WSS 供抓帧 FFT。正常运行时该开关恒 false, 行为不变。
    if (radio_state.trx_tx && !_diag_audio_only) return;   // 发射中不采集
    radio_state.last_rx_ms = millis();

    // 【RX 处理】采集层(rx_task)已完成隔直电容、两级高通/低通, 送进来的 pcm 是干净的语音带。
    // 这里做 AGC(见下): 按帧峰值自动调增益, 小声抬、大声压, 末端软压缩限幅, 恒定不削顶。
    size_t m = (n < AUDIO_FRAME_SAMPLES) ? n : AUDIO_FRAME_SAMPLES;
    int32_t imax = 0;
    for (size_t i = 0; i < m; i++) {
        int32_t x = (int32_t)pcm[i];
        if (x > imax) imax = x; else if (-x > imax) imax = -x;
    }

    // 【v1.64 AGC2】语音门 + 噪声底 + 增益回归, 根治"首帧瞬态锁死/开AGC反而更小"。
    float gain_now = _rx_post_gain;

    // 帧 RMS (用于噪声底估计; 峰值 imax 仍用于增益控制)
    float sum2 = 0.0f;
    for (size_t i = 0; i < m; i++) { float v = (float)pcm[i]; sum2 += v * v; }
    float rms = sqrtf(sum2 / (float)m);

    // 【v1.110】直出对照验证完毕: 恢复后级固定增益(WebUI set_rxgain 重新生效) + 软限幅;
    // AGC 代码保留可用(set_agc on:1), 默认仍关(固定增益+PGA 已稳定, AGC 会降信噪比)。
    static const bool RX_DIRECT_OUT = false;
    if (RX_DIRECT_OUT) {
        for (size_t i = 0; i < m; i++) _rx_pcm[i] = pcm[i];
        static uint32_t rx_direct_dbg_ms = 0;
        if (millis() - rx_direct_dbg_ms >= 1000) {
            rx_direct_dbg_ms = millis();
            Serial.printf("[rxgain] DIRECT in=%ld out=%ld g=1.00 (bypass gain/agc/limiter)\n",
                          (long)imax, (long)imax);
        }
    } else {
    if (_agc_enabled) {
        // 1) 自适应噪声底: 慢升快降 (安静时跟随, 有声时不被抬高)
        // v1.66 死锁修复: 原逻辑"慢升"会让持续强信号把 nf 一路抬到信号电平
        //   (rms=21000 -> nf=21000 -> 门限 nf*3=63000 > imax=30000 -> 语音门被判静音关到0.02),
        //   表现="对方说话太强整段没声, 声音降下来 nf 缓慢回落后才有声"。
        //   实测底噪 rms<=11 / 轻声<=725 / 大声>=1664, 故只允许 rms<800 的帧参与 nf 上升,
        //   强信号不污染噪声底 -> 门限恒为 max(50, nf*3)≈50, 语音门不再被关死。
        //   下降(query rms<nf)不受此限, 保证静音时 nf 仍能快速回落到真实底噪。
        if (!_agc_voice_init) { _agc_noise_floor = (rms < 800.0f) ? rms : 5.0f; _agc_voice_init = true; }
        if (rms < _agc_noise_floor)      _agc_noise_floor += 0.10f * (rms - _agc_noise_floor);
        else if (rms < 800.0f)           _agc_noise_floor += 0.01f * (rms - _agc_noise_floor);

        // 2) 语音门 (滞回): 峰值高于 max(gate_on, 噪声底×3) 开; 低于 gate_off 关。
        //    门控增益平滑过渡, 静音时压到 0.02 而非冻结 -> 底噪不放大。
        float gate_thr_on = (_agc_gate_on > _agc_noise_floor * 3.0f) ? _agc_gate_on : (_agc_noise_floor * 3.0f);
        float vg_target;
        if ((float)imax > gate_thr_on)      vg_target = 1.0f;
        else if ((float)imax < _agc_gate_off) vg_target = 0.02f;
        else                                 vg_target = _agc_voice_gate;
        float vg_k = (vg_target > _agc_voice_gate) ? 0.5f : 0.08f;
        _agc_voice_gate += vg_k * (vg_target - _agc_voice_gate);

        // 3) AGC 增益: 有声帧按 target/imax 求; 静音帧向默认增益缓慢回归(防锁死在异常值)。
        if ((float)imax > _agc_gate_off) {
            float desired = _agc_target / (float)imax;
            if (desired > _agc_gain_max) desired = _agc_gain_max;
            if (desired < _agc_gain_min) desired = _agc_gain_min;
            if (!_agc_init) {
                _agc_gain = (desired < 30.0f) ? desired : 30.0f;  // 首帧保护: 不在单个尖峰上定极小增益
                _agc_init = true;
            } else {
                float k = (desired < _agc_gain) ? _agc_attack : _agc_release;
                _agc_gain += k * (desired - _agc_gain);
            }
        } else {
            _agc_gain += 0.02f * (_rx_post_gain - _agc_gain);  // 静音回归默认, 防止永久锁死
        }
        gain_now = _agc_gain * _agc_voice_gate;  // 门控叠加: 静音时整体增益趋近 0
    }

    // 动态增益 + 分段软压缩(limiter), 然后直接输出 16bit PCM。
    // v1.50: 不再做 μ-law 编码 —— int16 原样进载荷, 消除 8bit μ-law 的量化噪声底。
    // 门限以下 v=x 严格线性零失真; 门限以上有理式渐近压向 PEAK, 恒 < PEAK 永不削成方波。
    // 全部用 |x| 计算(偶对称), 纯算术无超越函数, 比 tanhf 更快且无渐近平顶谐波。
    int32_t omax = 0;
    // 帧内线性过渡增益: AGC 每 20ms 只算一次, 整帧直接换新值会在帧边界留下
    // 中位 9.2%(最大 35.8%) 的幅度台阶 = 50Hz 调制(数码味)。这里从上一帧增益
    // 线性走到本帧增益, 跨帧连续, 帧边界无台阶。
    float g = (_agc_last_gain > 0.0f) ? _agc_last_gain : gain_now;
    float g_step = (m > 1) ? (gain_now - g) / (float)(m - 1) : 0.0f;
    for (size_t i = 0; i < m; i++) {
        int16_t src = pcm[i];
        float x = (float)src * g;
        g += g_step;
        float ax = x < 0.0f ? -x : x;
        float y;
        if (ax <= RX_LINEAR_L) {
            y = ax;                                          // 线性区: 严格线性, 零失真
        } else {
            y = RX_SOFT_PEAK - RX_SOFT_D * (RX_SOFT_D / (ax - RX_LINEAR_L + RX_SOFT_D));
        }
        if (y > omax) omax = (int32_t)y;
        _rx_pcm[i] = (int16_t)(x < 0.0f ? -y : y);            // 16bit PCM, 小端内存布局
    }
    _agc_last_gain = gain_now;
    static uint32_t spx_dbg_ms = 0;
    if (millis() - spx_dbg_ms >= 1000) {
        spx_dbg_ms = millis();
        Serial.printf("[rxgain] in=%ld out=%ld g=%.2f vg=%.2f nf=%.0f agc=%d\n",
                      (long)imax, (long)omax, gain_now, _agc_voice_gate, _agc_noise_floor, _agc_enabled ? 1 : 0);
    }
    }  // end else (!RX_DIRECT_OUT)

    // 录音 (自动触发在 recorder 内部处理)
    recorder.feed(pcm, n);

    // 入队交由低优先级任务发送 (不在此处碰网络)
    // [v1.107] RX 音频选路: WebRTC 连上后只走 WebRTC, 停灌 WSS 音频队列。
    // 依据: 本回调每 20ms 把同一份 PCM 同时送 WSS(_ws_audio_q) 与 WebRTC;
    // WebRTC 连上后 WSS 那路 50 帧/秒仍在灌 4 槽队列(https_server WSQ_SLOTS=4),
    // 挤占屏帧/按键回执/WebRTC 信令, 队列满丢最旧 -> 点阵/操作滞后。
    // 停灌后: 消除背压源, WSS 音频优先级不再压过 WebRTC; 断链自动回退 WSS 双保险。
    if (_ws_audio_q && !webrtc_app_connected()) {
        // [v1.68 抗抖动] RX 帧头带 6-bit 循环序号: 0x80 | (seq & 0x3F)。
        // 帧长仍 1+320=321B, PCM 负载位置不变。用途:
        //   1) 接收端靠序号跳变识别"固件发送队列满丢帧"(WSS/TCP 不重传, 纯靠到达间隔测不出);
        //   2) 帧头最高位置 1 作新格式标志 —— 旧客户端判 data[0]!=0x01 会丢弃该帧=静音,
        //      安全降级, 绝不会把序号字节当 PCM 播出爆音。新客户端(网页/APK v1.7)按 0x80 解析。
        // 序号低 6 位 0..63 循环, 20ms/帧 => 1.28s 回绕, 足以覆盖抖动检测窗口(<500ms)。
        static uint8_t _rx_seq = 0;
        _rx_frame[0] = (uint8_t)(0x80 | (_rx_seq & 0x3F));
        _rx_seq++;
        memcpy(_rx_frame + 1, _rx_pcm, AUDIO_FRAME_BYTES);   // 320B PCM (160×int16 LE)
        xQueueSend(_ws_audio_q, _rx_frame, 0);   // 队列满直接丢帧
    }
#ifdef UVK5_WEBRTC
    // v1.85: WebRTC 发送与 WSS 完全同一份 AGC+限幅后的 _rx_pcm。
    // 旧实现走 audioIO 的 _rx_cb2 拿未 AGC 的原始 pcm, 声音极小且被前端探针误判静音。
    webrtc_app_on_rx_pcm(_rx_pcm, m);
#endif
}

// WS 侧请求"立刻读一次 VFO"。不能在 WS(=async_tcp) 任务里做阻塞式串口读取
// (一次 VFO 读要做 6 次 EEPROM 事务, 可能耗时数秒 -> 饿死 async_tcp 触发看门狗),
// 故只置标志, 由低优先级的轮询任务代为执行并广播结果。
static volatile bool _pending_vfo = false;
static volatile bool _pending_bkreg = false;           // 诊断: 实时读 BK4819 寄存器 (0x0601 LoseHu 专用)
static volatile uint8_t _pending_bkreg_reg = 0;
// 诊断: 经典 DOCK 固件读 BK4819 寄存器 (0x0851 -> 0x0951)。与 bkreg 并存, 单变量对比用。
// 经典固件不支持 0x0601, 故 bkreg 恒返回 ok:false; 本通道才是本机的正确读取方式。
static volatile bool _pending_dockreg = false;
static volatile uint8_t _pending_dockreg_reg = 0;
static volatile bool _pending_screen_full = false;     // WS 请求一次全量屏幕抓取 (基线/自愈)
static volatile bool _pending_screen_delta = false;    // 事件(按键/改频/PTT)触发的增量抓屏
static volatile uint32_t _screen_event_ms = 0;         // 最近一次按键/改频事件时间 (延迟抓屏用)
// set_freq / write_channel 同样是阻塞式串口事务 (0x0873 ≤800ms / EEPROM 写 ≤3s),
// 直接在 async_tcp 里跑会把 WS 消息处理卡住 —— 后续按键/命令帧全部积压突发,
// 表现为"反应慢、连按时中间的键像被丢弃"。一律置标志交轮询任务执行。
static volatile bool _pending_set_freq = false;
static volatile uint32_t _pending_freq_hz = 0;
static volatile bool _pending_write_ch = false;
static uvk5_channel_t _pending_ch_write;
// 信道读取同理: read_channels 是 200 次 EEPROM 事务(数分钟), 更绝不能在 async_tcp 里做
static volatile bool _pending_channels = false;
static volatile bool _pending_ch_one = false;
static volatile uint8_t _pending_ch_idx = 0;

// 读单个信道并广播
static void do_read_channel(uint8_t i) {
    uvk5_channel_t ch;
    if (i < CHANNEL_COUNT && radio.read_channel(i, &ch)) {
        StaticJsonDocument<512> d;
        d["t"] = "channel";
        d["i"] = ch.index;
        d["freq"] = ch.freq_hz;
        d["offset"] = ch.offset_hz;
        d["name"] = ch.name;
        d["power"] = ch.tx_power;
        d["wide"] = ch.wide;
        String out;
        serializeJson(d, out);
        ws_send_text_all(out.c_str());
    }
}

// 读全部信道并广播 (耗时长, 必须在非 async_tcp 任务里执行)
// 分片执行: 每个 status 周期只读 CHAN_BATCH 个, 读完一批即返回主循环,
// 保证期间状态广播(2s)/VFO 回读/按键(串口锁)不被长时间冻结。
static const int CHAN_BATCH = 4;
static int _chan_idx = -1;                     // -1=空闲, 0..CHANNEL_COUNT=进行中
static DynamicJsonDocument *_chan_doc = nullptr;

static void channels_read_begin() {
    if (_chan_doc) { delete _chan_doc; _chan_doc = nullptr; }
    _chan_doc = new DynamicJsonDocument(8192);
    (*_chan_doc)["t"] = "channels";
    (*_chan_doc).createNestedArray("list");
    _chan_idx = 0;
}

// 返回 true=还需继续, false=已完成并已广播(或空闲)
static bool channels_read_step() {
    if (_chan_idx < 0) return false;
    if (!_chan_doc) { _chan_idx = -1; return false; }
    uvk5_channel_t ch;
    int end = _chan_idx + CHAN_BATCH;
    if (end > CHANNEL_COUNT) end = CHANNEL_COUNT;
    for (; _chan_idx < end; _chan_idx++) {
        if (radio.read_channel(_chan_idx, &ch) && ch.freq_hz > 0) {
            JsonObject o = (*_chan_doc)["list"].createNestedObject();
            o["i"] = ch.index;
            o["freq"] = ch.freq_hz;
            o["name"] = ch.name;
            o["offset"] = ch.offset_hz;
            o["power"] = ch.tx_power;
            o["wide"] = ch.wide;
        }
    }
    if (_chan_idx < CHANNEL_COUNT) return true;   // 还有剩余, 下周期继续
    String out;
    serializeJson(*_chan_doc, out);
    ws_send_text_all(out.c_str());
    delete _chan_doc; _chan_doc = nullptr;
    _chan_idx = -1;
    return false;
}

// 读一次 VFO 状态并更新/广播 (返回是否成功)
static bool read_and_publish_vfo() {
    uvk5_vfo_state_t vs;
    if (!radio.read_vfo_state(&vs)) return false;
    bool changed = (vs.freq_a_hz != radio_state.freq_a) ||
                   (vs.freq_b_hz != radio_state.freq_b) ||
                   (vs.vfo != radio_state.vfo) ||
                   (vs.dual_watch != radio_state.duo) ||
                   (vs.cross_band != radio_state.xband) ||
                   (vs.squelch != radio_state.squelch) ||
                   !radio_state.vfo_valid;
    radio_state.freq_a = vs.freq_a_hz;
    radio_state.freq_b = vs.freq_b_hz;
    radio_state.vfo = vs.vfo;
    radio_state.duo = vs.dual_watch;
    radio_state.xband = vs.cross_band;
    radio_state.squelch = vs.squelch;
    radio_state.vfo_valid = vs.valid;
    radio_state.freq_hz = (vs.vfo == 0) ? vs.freq_a_hz : vs.freq_b_hz;
    if (changed) {
        Serial.printf("[vfo] A=%u B=%u vfo=%u duo=%u xb=%u sq=%u\n",
                      (unsigned)vs.freq_a_hz, (unsigned)vs.freq_b_hz,
                      (unsigned)vs.vfo, (unsigned)vs.dual_watch,
                      (unsigned)vs.cross_band, (unsigned)vs.squelch);
        app_broadcast_state();
    }
    return true;
}

// ---- 状态轮询 ----
// 设计对齐成熟项目 uvk5-remote: 周期监控用 0x0803 屏幕抓取 (+0x0527/0x0529),
// 绝不周期性发 EEPROM 读 (0x051B/0x0514) —— 后者会让固件进入 6 秒
// "串口配置中" 状态, 期间 PTT (物理与模拟) 一律被忽略/强制松开,
// 是此前"网页/本机按 PTT 均无发射"的根因。
// v1.104 屏帧协议: 二进制帧替代原 base64 JSON。
//   帧头: [0]=0x03(LCD 标识, 与 RX 音频 0x80/0x01 区分) [1]=seq(低8位)
//         [2]=行掩码 bit0..7 = 第 line 行(128B)是否变化
//   载荷: 按行号顺序拼接变化行, 每行 128B; 无变化行不发。
// 效果: 静态画面 0 字节; 典型按键只变 1~2 行 → 3+128~256B (原 1368B JSON)。
// 兼容: 前端 handleLcdBin 收二进制; 旧 'lcd' 文本帧保留为降级路径。
static void broadcast_lcd(bool force_full = false) {
    static uint8_t raw[8 * 128];
    static uint8_t prev[8 * 128];
    static uint8_t frame[3 + 8 * 128];
    static bool prev_valid = false;
    if (!ws_has_clients()) return;   // 无人观看, 不占 WiFi 带宽
    if (radio.screen_snapshot(raw, sizeof(raw)) == 0) return;

    uint8_t mask = 0;
    // v1.106: force_full 时跳过差量比较, 强制 mask=0xFF 全量发基线。
    // 根因: 新页面/刷新后前端 lcdBuf 清零、lcdShown=false, 但设备端 prev_valid
    // 仍为 true; 若画面恰好没变(mask==0)就 return, 新前端永远收不到首帧 ->
    // 一直卡在"正在读取电台屏幕"。全量抓屏路径(want_full)必须发完整基线,
    // 不能依赖 prev 差量。force_full 同时刷新 prev, 保持两端基线一致。
    if (!prev_valid || force_full) {
        mask = 0xFF;                 // 首帧/强制全量: 前端才有完整基线
    } else {
        for (int line = 0; line < 8; line++) {
            if (memcmp(raw + line * 128, prev + line * 128, 128) != 0)
                mask |= (uint8_t)(1 << line);
        }
        if (mask == 0) return;       // 画面未变: 0 字节, 前端零重绘
    }

    frame[0] = 0x03;
    frame[1] = (uint8_t)radio.screen_seq();
    frame[2] = mask;
    size_t len = 3;
    for (int line = 0; line < 8; line++) {
        if (!(mask & (1 << line))) continue;
        memcpy(frame + len, raw + line * 128, 128);
        len += 128;
    }
    ws_send_bin_all(frame, len);
    memcpy(prev, raw, sizeof(raw));
    prev_valid = true;
}

// TX 音频帧诊断: PTT 开着却收不到网页语音帧 → 浏览器麦克风未启动/未授权
static uint32_t _last_tx_frame_ms = 0;
static bool _tx_frames_warned = false;
// 【健壮性】PTT 绝对超时(120s): 即使网页一直在发静音帧(网络没断但人离开),
// 也强制释放, 防止电台无限发射。仅统计一次按下后的持续时间。
#define PTT_MAX_HOLD_MS  120000UL
static uint32_t _ptt_on_ms = 0;
// 【健壮性】PTT 释放计数: 每次真正释放 PTT 时 +1, 随 state 广播下发。
// 前端据此强制复位 UI 的 TX 状态 —— 看门狗/客户端断开释放时页面可能没收到
// set_ptt:false, 单靠 trx 广播会被 pttTouched 挡掉, 导致 UI 永久卡在 TX。
static uint32_t _ptt_release_seq = 0;
// 诊断: 暂停串口轮询 (屏幕/RSSI/电池), 排除串口报文对音频的注入干扰
static bool _poll_quiet = false;

// 请求一次"事件后"的屏幕刷新: 按键/改频/PTT 改变电台状态后调用。
// 记录事件时刻, screen_task 会延迟一小段时间再抓 —— 给电台固件时间把
// 新状态画进显存 (按键走 key_task 队列, 不是瞬时生效)。
static void request_screen_after_event() {
    _screen_event_ms = millis();
    _pending_screen_delta = true;
}

// 独立屏幕镜像任务: 把电台 128x64 显存位图实时搬到 WebUI (虚拟屏幕)。
// 与 500ms 状态轮询解耦, 保证按键后屏幕几百毫秒内刷新。
//
// 分级策略 (资源占用最小化):
//   - 全量帧 (~840ms, 串口重): 仅首次接入 + 每 20s 自愈 + 显式 screen 命令
//   - 增量帧 (~16ms, 串口轻): 事件触发(按键/改频/PTT) + 每 1s 兜底
// 关键点: 增量帧由 radio_driver 的 handle_screen_frame 合并进完整 _lcd 缓冲,
//         broadcast_lcd 发出的是完整快照 —— 前端永远拿到完整画面, 不残缺。
// 约束: 0x0803 只读显存, 不碰 EEPROM, 不触发 6 秒 PTT 屏蔽;
//       发射期间暂停抓屏 (串口让给 CAT key 循环, 保护已修好的 PTT 起发)。
static void screen_task(void *) {
    static uint32_t last_full = 0;
    static uint32_t last_delta = 0;
    static bool baseline_done = false;
    while (true) {
        bool can_grab = radio.is_ready() &&
                        radio.fw_level() == UVK5_FW_CLASSIC &&
                        ws_has_clients() &&       // 无人观看不占串口/WiFi
                        !_poll_quiet &&           // 诊断静默
                        !radio_state.trx_tx;      // 发射时让出串口
        if (can_grab) {
            uint32_t now = millis();
            bool want_full = _pending_screen_full || !baseline_done ||
                             (now - last_full > 20000);
            // [v1.107] 事件等待 60→180ms。根因: request_screen_after_event() 在按键
            // 入队瞬间记时, 但 key_task 定速事务要 KEY_HOLD_MS(70)+gSimulateKey(60)
            // +电台渲染 ≈130~180ms, 60ms 就抓屏抓到的是旧画面, _pending 被清后只能
            // 等 1s 兜底 -> 整体滞后。180ms 一次抓到渲染后的新画面, 反而更快更准。
            // 周期兜底仍每 1s, 防差量帧丢失后画面卡住。
            bool event_ready = _pending_screen_delta &&
                               (now - _screen_event_ms >= 180);
            bool want_delta = event_ready || (now - last_delta > 1000);
            if (want_full) {
                _pending_screen_full = false;
                if (radio.grab_screen(false)) {   // false = 全量帧
                    broadcast_lcd(true);          // v1.106: 全量抓屏必须发完整基线
                    last_full = now;
                    last_delta = now;
                    baseline_done = true;
                    _pending_screen_delta = false;   // 基线已含全部内容
                }
                vTaskDelay(pdMS_TO_TICKS(40));   // v1.69: 80→40ms
            } else if (want_delta) {
                _pending_screen_delta = false;
                if (radio.grab_screen(true)) {    // true = 增量帧 (只发变化列)
                    broadcast_lcd();
                    last_delta = now;
                }
                vTaskDelay(pdMS_TO_TICKS(40));   // v1.69: 80→40ms
            }
        }
        vTaskDelay(pdMS_TO_TICKS(40));   // v1.69: 60→40ms, 轮询更跟手
    }
}

static void status_poll_task(void *) {
    static bool detect_in_progress = false;
    static uint32_t last_screen = 0;
    static uint32_t last_screen_full = 0;
    while (true) {
        if (radio.is_ready()) {
            if (radio.fw_level() == UVK5_FW_NONE && !detect_in_progress) {
                // 探测固件类型 (经典 DOCK / V3), 可能阻塞约 1~2s
                detect_in_progress = true;
                int fw = radio.detect_firmware();
                detect_in_progress = false;
                if (fw == UVK5_FW_CLASSIC) {
                    Serial.println("[radio] 固件: 经典 DOCK (nicsure/losehu/egzumer)");
                    _pending_vfo = true;          // 连接初期读一次 A/B VFO
                    // 不再自动抓电台物理屏幕: WebUI 状态栏改用结构化数据模板显示,
                    // 抓屏位图(0x0803)残缺/模糊且隐藏了正常模板 -> 屏幕几乎空白。
                    // 抓屏能力保留, 仅当前端显式发 {"t":"screen"} 时按需抓取(诊断用)。
                } else if (fw == UVK5_FW_V3) {
                    Serial.println("[radio] 固件: V3/Fusion dock");
                } else {
                    Serial.printf("[radio] 未识别到 DOCK 固件, 3 秒后重试 (%s)\n",
                                  radio.last_error());
                    vTaskDelay(pdMS_TO_TICKS(3000));
                }
                radio_state.radio_connected = radio.is_connected();
                app_broadcast_state();
            } else if (radio.is_connected()) {
                // WS 委托的设置频率 (0x0873 阻塞事务, 在此低优先级任务执行)
                if (_pending_set_freq) {
                    _pending_set_freq = false;
                    if (radio.set_frequency(_pending_freq_hz)) {
                        radio_state.freq_hz = _pending_freq_hz;
                    } else {
                        _pending_vfo = true;   // 写失败: 重读 VFO 校正显示
                    }
                    app_broadcast_state();
                    request_screen_after_event();   // 改频真正生效后刷新屏幕镜像
                }

                if (!_poll_quiet) {
                    uint16_t rssi = 0, bat = 0;
                    radio.read_rssi(&rssi);
                    radio.read_battery_mv(&bat);
                    radio_state.rssi = rssi;
                    radio_state.battery_mv = bat;
                }

                if (radio.fw_level() == UVK5_FW_CLASSIC) {
                    // 屏幕镜像由独立 screen_task 负责 (增量优先 + 事件触发),
                    // 不在这里做 —— 避免 500ms 轮询周期拖慢按键后的屏幕刷新。
                    // 0x0803 不触发 PTT 屏蔽倒计时, 与 EEPROM 事务无关。

                    // VFO 结构化状态 (A/B 频率/双守/静噪): 仅按需读取
                    // (WS get_vfo / 连接初期)。发射期间一律不读 —— EEPROM 读会
                    // 武装 6 秒 PTT 屏蔽倒计时。
                    if (_pending_vfo && !radio_state.trx_tx) {
                        _pending_vfo = false;
                        read_and_publish_vfo();
                    }
                }

                // 诊断: 实时 BK4819 寄存器读 (按键是否真到达电台的硬证据通道)
                if (_pending_bkreg) {
                    _pending_bkreg = false;
                    uint16_t v = 0;
                    bool ok = radio.read_bk4819_reg(_pending_bkreg_reg, &v);
                    char msg[112];
                    snprintf(msg, sizeof(msg),
                             "{\"t\":\"bkreg\",\"r\":%u,\"v\":%u,\"ok\":%s}",
                             (unsigned)_pending_bkreg_reg, (unsigned)v, ok ? "true" : "false");
                    ws_send_text_all(msg);
                }

                // 诊断: 经典 DOCK 寄存器读 (0x0851) —— 本机的正确通道。
                if (_pending_dockreg) {
                    _pending_dockreg = false;
                    uint16_t v = 0;
                    bool ok = radio.is_connected() &&
                              radio.read_reg(_pending_dockreg_reg, &v);
                    char msg[112];
                    snprintf(msg, sizeof(msg),
                             "{\"t\":\"dockreg\",\"r\":%u,\"v\":%u,\"ok\":%s}",
                             (unsigned)_pending_dockreg_reg, (unsigned)v, ok ? "true" : "false");
                    ws_send_text_all(msg);
                }

                // WS 委托的信道读取 (在此低优先级任务执行, 不能放回 async_tcp)。
                // EEPROM 事务会武装 PTT 屏蔽倒计时, 发射期间暂停推进。
                if (!radio_state.trx_tx) {
                    if (_pending_write_ch) {
                        // EEPROM 写信道 (同样会武装 PTT 屏蔽, 故也在 !trx_tx 下执行)
                        _pending_write_ch = false;
                        if (radio.write_channel(&_pending_ch_write)) {
                            ws_send_text_all("{\"t\":\"ok\",\"msg\":\"channel_saved\"}");
                        }
                    }
                    if (_pending_channels) {
                        _pending_channels = false;
                        channels_read_begin();
                    }
                    if (_pending_ch_one) {
                        _pending_ch_one = false;
                        do_read_channel(_pending_ch_idx);
                    } else if (_chan_idx >= 0) {
                        if (!_poll_quiet) channels_read_step();   // 每周期只读一批, 保持系统响应
                    }
                }
            }
        }
        if (radio_state.radio_connected != radio.is_connected()) {
            radio_state.radio_connected = radio.is_connected();
            app_broadcast_state();
        }
        // 周期性广播 (含录音状态)
        // 数据来自串口状态查询(0x0527 RSSI / 0x0529 ADC / VFO), 直接发给前端模板显示,
        // 不依赖抓屏/OCR。原来 5 秒一次导致信号格/电量/频率看起来"不刷新",
        // 改为随轮询周期(500ms)广播, 实时反映电台状态。与 PTT 无关, 不涉及 EEPROM。
        static uint32_t last = 0;
        if (millis() - last > 500) {
            last = millis();
            app_broadcast_state();
        }
        // TX 诊断 + PTT 看门狗 (防失控持续发射):
        // 浏览器 worklet 即使静音也持续发 μ-law 帧(每20ms), 所以 PTT 期间
        // _last_tx_frame_ms 应一直被刷新。若超过 3 秒没有任何音频帧,
        // 说明 WSS 连接假死/浏览器页面冻结/网络断开 —— 此时 TCP 层未 close,
        // app_release_ptt("客户端断开") 永远不触发, 电台会一直发射到拔电源。
        // 看门狗在 3 秒无帧时强制释放, 这是独立于 TCP close 的安全网。
        // 正常按住 PTT 但用户不说话: worklet 仍发静音帧 → 不误触发。
        if (radio_state.trx_tx) {
            uint32_t silent_ms = millis() - _last_tx_frame_ms;
            if (!_tx_frames_warned && silent_ms > 1500) {
                _tx_frames_warned = true;
                Serial.println("[tx] 警告: PTT 已开启但未收到音频帧 (检查网页麦克风权限/浏览器控制台)");
            }
            // 3 秒无音频帧 → 强制释放 PTT (连接假死安全网)
            if (silent_ms > 3000) {
                Serial.printf("[ptt] 看门狗: %lums 无音频帧, 强制释放 PTT (防持续发射)\n",
                              (unsigned long)silent_ms);
                app_release_ptt("看门狗-无音频帧", 0xFFFFFFFFUL);
                _tx_frames_warned = false;
            }
            // 【健壮性】120 秒绝对超时: 网页持续发帧(网络正常)但人已离开时,
            // 无帧看门狗不会触发, 电台会一直发射。此路无论有无帧都兜底。
            // 无符号减法天然处理 millis() 约 49 天回绕。
            else if (_ptt_on_ms && (millis() - _ptt_on_ms) > PTT_MAX_HOLD_MS) {
                Serial.printf("[ptt] 看门狗: 单次发射超 %lus, 强制释放 (绝对超时)\n",
                              (unsigned long)(PTT_MAX_HOLD_MS / 1000));
                app_release_ptt("看门狗-120秒超时", 0xFFFFFFFFUL);
                _tx_frames_warned = false;
            }
        } else {
            _last_tx_frame_ms = millis();
            _tx_frames_warned = false;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

void app_init() {
    audioIO.set_rx_callback(on_rx_audio);
    _ws_audio_q = xQueueCreate(WS_AUDIO_Q_DEPTH, sizeof(_rx_frame));
    xTaskCreatePinnedToCore(status_poll_task, "status", 4096, nullptr, 2, nullptr, 0);
    // 屏幕镜像任务: 低优先级 (prio1), 抓屏是慢速串口事务, 不能饿死网络/音频
    xTaskCreatePinnedToCore(screen_task, "screen", 4096, nullptr, 1, nullptr, 0);
    // 低优先级发送任务 (低于 async_tcp 的 prio3), 避免反向饿死网络栈
    xTaskCreatePinnedToCore(ws_audio_task, "ws_audio", 4096, nullptr, 1, nullptr, 0);
}

void app_broadcast_state() {
    StaticJsonDocument<1024> doc;
    doc["t"] = "state";
    doc["connected"] = radio_state.radio_connected;
    doc["freq"] = radio_state.freq_hz;
    doc["trx"] = radio_state.trx_tx ? "TX" : "RX";
    doc["pttseq"] = _ptt_release_seq;   // 前端据此检测看门狗/断联强制释放, 复位本地 TX 状态
    doc["rssi"] = radio_state.rssi;
    doc["bat"] = radio_state.battery_mv;
    doc["sq"] = radio_state.squelch;
    doc["vol"] = radio_state.volume;
    doc["narrow"] = radio_state.filter_narrow;
    doc["rec"] = recorder.is_recording();
    doc["rec_auto"] = recorder.is_auto();
    doc["store"] = recorder.available();   // 是否有存储 (SD), 供前端禁用录音控件
    doc["netmode"] = wifiPortal.mode_desc();  // 网络模式, 前端据此显示 net-info (省掉一条 HTTP 连接)
    doc["rxgain"] = _rx_post_gain;  // v1.113: APK 连接后据此回填增益滑块, 不再下发覆盖 WebUI 的设置
    // VFO 状态 (经典固件只读)
    doc["freq_a"] = radio_state.freq_a;
    doc["freq_b"] = radio_state.freq_b;
    doc["vfo"] = radio_state.vfo;
    doc["duo"] = radio_state.duo;
    doc["xb"] = radio_state.xband;
    doc["vfo_ok"] = radio_state.vfo_valid;
    String out;
    serializeJson(doc, out);
    ws_send_text_all(out.c_str());
}

// 安全释放 PTT: 客户端断开/心跳丢失时防止电台持续发射
void app_release_ptt(const char *reason, uint32_t client_id) {
    if (!radio_state.trx_tx) return;
    // 归属校验: 只有强制释放(0xFFFFFFFF)或归属本客户端时才松开
    if (client_id != 0xFFFFFFFFUL && radio_state.tx_owner != 0 &&
        radio_state.tx_owner != client_id) return;
    Serial.printf("[ptt] 安全释放 (%s)\n", reason ? reason : "?");
    radio.set_ptt(false);
    radio_state.trx_tx = false;
    radio_state.tx_owner = 0;
    // 【修复关键】正常 set_ptt(false) 会调 audioIO.set_tx_mode(false) 恢复 RX 链路;
    // 但本函数(看门狗/客户端断开)以前漏掉这一步 —— _tx_mode 永久停在 true,
    // rx_task 第500行 `if (_tx_mode) continue` 会丢弃全部 RX 数据, 表现就是
    // "断联重连后 WebUI 再也听不到电台声音"。此处补齐, 与正常路径一致。
    audioIO.set_tx_mode(false);
    audioIO.flush_tx();
    _ptt_on_ms = 0;
    _ptt_release_seq++;    // 通知所有前端强制复位 TX 状态 (含本页/其他标签)
    app_broadcast_state();
}

void app_on_ws_text(const char *json, uint32_t client_id) {
    StaticJsonDocument<1024> doc;
    DeserializationError err = deserializeJson(doc, json);
    if (err) {
        // 静默 return 曾是 HTTPS 按键无反应的元凶; 现在必须留痕。
        Serial.printf("[core] JSON 解析失败 cid=%u err=%s len=%u\n",
                      (unsigned)client_id, err.c_str(), (unsigned)strlen(json));
        return;
    }
    const char *t = doc["t"];
    if (!t) return;

    // RX 输出增益运行时可调(避免反复烧录): {"t":"set_rxgain","g":1.5}, 范围 0~2.0
    // 【v1.111】PGA 已固定 +24dB, 模拟前端增益充足, 后级只需 0~2x 微调(0=静音, 2=最大)。
    // AGC 开启时 g 同时映射目标响度: target = g * 5000 (g=2 -> 10000, 低于线性上限16000)。
    if (strcmp(t, "set_rxgain") == 0) {
        float g = doc["g"] | 0.8f;
        if (g < 0.0f) g = 0.0f;
        if (g > 2.0f) g = 2.0f;
        _rx_post_gain = g;
        _agc_target = g * 5000.0f;  // g=2.0 -> target≈10000 (默认0.8 -> 4000)
        _agc_init = false;          // 目标变了, 允许重新收敛
        Serial.printf("[rxgain] %.2f target=%.0f\n", _rx_post_gain, _agc_target);
        return;
    }

    // AGC 运行时调参(避免反复烧录): {"t":"set_agc","on":1,"target":10000,"min":4,"max":40,"gate":60}
    // on:0 旁路回固定增益做 AB 对比; 各字段可选, 只改传入的。
    if (strcmp(t, "set_agc") == 0) {
        if (doc.containsKey("on"))    _agc_enabled = (doc["on"] | 1) != 0;
        if (doc.containsKey("target")) { float v = doc["target"] | 10000.0f; if (v >= 1000 && v <= 24000) _agc_target = v; }
        if (doc.containsKey("min"))    { float v = doc["min"] | 4.0f;   if (v >= 1 && v <= 100) _agc_gain_min = v; }
        if (doc.containsKey("max"))    { float v = doc["max"] | 40.0f;  if (v >= 2 && v <= 200) _agc_gain_max = v; }
        if (doc.containsKey("gate"))   { int v = doc["gate"] | 60;      if (v >= 0 && v <= 2000) { _agc_gate = v; _agc_gate_off = (float)v * 0.5f; _agc_gate_on = (float)v; } }
        _agc_init = false;  // 参数变化后重新快速到位
        Serial.printf("[agc] on=%d target=%.0f min=%.1f max=%.1f gate=%d\n",
                      _agc_enabled ? 1 : 0, _agc_target, _agc_gain_min, _agc_gain_max, _agc_gate);
        return;
    }

    // ---- 电台控制 ----
    if (strcmp(t, "set_freq") == 0) {
        uint32_t f = doc["freq"] | radio_state.freq_hz;
        if (radio.is_connected()) {
            // 0x0873 是阻塞事务 (≤800ms): 置标志交轮询任务执行, 不卡 async_tcp。
            // 先乐观更新并广播 (UI 即时反馈), 写失败时轮询任务重读 VFO 校正。
            radio_state.freq_hz = f;
            _pending_freq_hz = f;
            _pending_set_freq = true;
        } else {
            radio_state.freq_hz = f;
        }
        app_broadcast_state();
    }
    else if (strcmp(t, "micdiag") == 0) {
        // 【只读诊断】手机端采集约束/原始统计上报 (手机看不到浏览器控制台)。
        const char *s = doc["s"] | "";
        if (strcmp(s, "settings") == 0) {
            Serial.printf("[micdiag] 生效约束 ec=%d ns=%d agc=%d sr=%u\n",
                          (int)(doc["ec"] | false), (int)(doc["ns"] | false),
                          (int)(doc["agc"] | false), (unsigned)(doc["sr"] | 0));
        } else if (strcmp(s, "stat") == 0) {
            Serial.printf("[micdiag] stat zcr=%.3f rms=%.4f 2.8k/1k=%.2f\n",
                          (float)(doc["zcr"] | 0), (float)(doc["rms"] | 0),
                          (float)(doc["r"] | 0));
        } else if (strcmp(s, "spec") == 0) {
            // worklet 探针: mic 原始 RMS / 本窗发帧数 / 采样率比 / 静音标志 / 末帧前4字节。
            // ratio=1 表示浏览器已重采样到 8k (主路径); nfr 应约 5 (100ms 内 5 帧)。
            Serial.printf("[micdiag] spec rms=%.5f grms=%.5f gain=%.2f gate=%.5f nfr=%d ratio=%.3f mute=%d hx=%s\n",
                          (float)(doc["rms"] | 0.0), (float)(doc["grms"] | 0.0),
                          (float)(doc["gain"] | 0.0), (float)(doc["gate"] | 0.0),
                          (int)(doc["nfr"] | 0),
                          (float)(doc["ratio"] | 0.0), (int)(doc["mute"] | 0),
                          (const char *)(doc["hx"] | "-"));
        }
    }
    else if (strcmp(t, "set_ptt") == 0) {
        bool tx = doc["tx"] | false;
        Serial.printf("[ptt] CMD tx=%d cid=%u cur=%d owner=%u\n",
                      (int)tx, (unsigned)client_id,
                      (int)radio_state.trx_tx, (unsigned)radio_state.tx_owner);
        // 【修复】松开命令不再静默丢弃。
        // 此前规则"非 owner 的松开忽略"在 HTTP+HTTPS 双开时把 HTTPS 的松开
        // 全部吞掉 (日志实证: 大量 [wss] CMD t=set_ptt 却零条 [ptt] TX/RX),
        // 前端 UI 已乐观更新成松开、电台却卡在 TX -> "按钮有反应电台无反应"。
        // 安全优先: 任一客户端的松开都应真正停止发射, 绝不静默忽略。
        // 多标签互相误松由前端 pttHeld/pttTouched 隔离, 不在此处吞命令。
        //
        // 【健壮性】状态去重: 请求状态与当前一致时跳过串口事务 + flush_tx。
        // 快速通断/tap 双击/多客户端重复发同一状态时, 避免重复 CAT 按键挤在
        // 串口队列、避免 i2s disable/enable 反复切换造成 RX 恢复瞬态。
        // 注意: 只跳过"完全相同"的请求; 松开(tx=false)若电台仍卡 TX 则照常执行。
        if (tx == radio_state.trx_tx) {
            // 【多客户端 owner 修复】同态 TX 请求时移交发射归属:
            // A 正在发射(owner=A), B 也按下 PTT -> 旧逻辑裸 return, owner 仍是 A。
            // 后果: B 前端乐观显示 TX, 但 B 断线时 app_release_ptt(B) 因 owner
            // 不匹配被拒; 而 B 主动 set_ptt(false) 又不查 owner, 反而能停掉 A
            // 的发射 -> "B 不能断线释放、却能主动松开"的权限不一致。
            // 这里把 owner 移交给当前请求者, 纯状态改动: 不碰 radio/audioIO/
            // flush_tx/_ptt_on_ms, 因此不会有重复 CAT 按键或 RX 瞬断。
            // 松开仍保持"任一客户端都能停 TX"的安全策略(历史教训: 非 owner
            // 松开被吞会让电台卡在 TX), 多标签误松由前端 pttHeld 隔离。
            if (tx && radio_state.tx_owner != client_id) {
                uint32_t prev_owner = radio_state.tx_owner;
                radio_state.tx_owner = client_id;
                Serial.printf("[ptt] 同态TX归属移交 owner %u -> %u\n",
                              (unsigned)prev_owner, (unsigned)client_id);
            }
            Serial.printf("[ptt] 状态未变 tx=%d, 跳过重复硬件操作\n", (int)tx);
            // 不重复发 CAT 按键/flush, 但仍广播一次 state, 让新连接的前端
            // 能同步当前 trx/owner/pttseq (裸 return 会让前端状态滞留)。
            app_broadcast_state();
            return;
        }

        // 方案 A: 经典 DOCK 下 PTT 走串口 CAT 按键 (radio_driver 内部处理),
        //         非经典/未识别固件回退物理 GPIO
        // 先置 trx_tx: 轮询任务看到后会停止一切 EEPROM 事务 (它们会武装
        // 固件的 6 秒 PTT 屏蔽倒计时), 保证 key16 循环能立即起发。
        if (_diag_audio_only) {
            // 纯音频诊断: 不碰电台串口, 只切状态, 让 app_on_ws_bin 收语音帧
            radio_state.trx_tx = tx;
            radio_state.tx_owner = tx ? client_id : 0;
            audioIO.set_tx_mode(tx);   // 时分复用: 发射关 RX 链路
            audioIO.flush_tx();
            _ptt_on_ms = tx ? millis() : 0;
            Serial.printf("[ptt] DIAG-ONLY tx=%d (未操作电台)\n", (int)tx);
        } else {
            bool committed = true;
            if (tx) radio_state.trx_tx = true;
            if (radio.set_ptt(tx)) {
                radio_state.trx_tx = tx;
                radio_state.tx_owner = tx ? client_id : 0;   // 记录发射归属
                _ptt_on_ms = tx ? millis() : 0;   // 按下瞬间起算 120s 超时
            } else {
                radio_state.trx_tx = false;
                committed = false;
            }
            // 【健壮性】无论串口成败, audioIO 都跟随最终状态。
            // 以前失败分支只改 trx_tx 不碰 audioIO, 快速通断时若按下失败,
            // _tx_mode 可能停在 true -> RX 被静默丢弃。
            if (committed && tx) {
                audioIO.set_tx_mode(true);   // 发射关 RX 链路
                audioIO.flush_tx();          // 切换时清空残留
            } else {
                audioIO.set_tx_mode(false);  // 松开/失败: 恢复 RX 链路
                audioIO.flush_tx();
            }
        }
        // 发送失败时不切换状态，直接同步前端
        app_broadcast_state();
        // PTT 松开后抓一帧 (显示 RX / 最终状态); 按下期间 screen_task 自动让出串口
        if (!tx) request_screen_after_event();
    }
    else if (strcmp(t, "tx_tone") == 0) {
        // 音频诊断: 固件直发 1kHz 测试音 (绕过浏览器/麦克风/WS), 隔离 DAC/接线/电平问题。
        // 可传 ms 指定时长 (默认2000ms), 方便万用表从容测量模拟输出脚。
        int ms = doc["ms"] | 2000;
        if (ms < 100) ms = 100;
        if (ms > 60000) ms = 60000;
        audioIO.start_tone(ms);
        Serial.printf("[tx] 测试音启动 (1kHz, %dms)\n", ms);
    }
    else if (strcmp(t, "ulaw_tone") == 0) {
        // μ-law 自检音: 固件内生成 8k 1kHz → μ-law 编码 → 塞 TX 队列 →
        // 走与真实语音完全相同的解码+上采样+I2S 链。不需按 PTT、不碰浏览器。
        // 若这个干净而浏览器语音啸叫 → 问题在浏览器采集/WS 上传的内容;
        // 若这个也啸叫 → 问题锁定在 μ-law 解码/8k→24k 上采样这段。
        int ms = doc["ms"] | 3000;
        if (ms < 100) ms = 100;
        if (ms > 60000) ms = 60000;
        audioIO.start_ulaw_tone(ms);
    }
    else if (strcmp(t, "audio_loopback") == 0) {
        // 音频诊断: ES8389 内部 DAC→ADC 环回开关。开环回后发测试音,
        // 若 [rx] 出现非零正弦 → CODEC/I2S 正常, 问题在外部接线/输入通道。
        bool on = doc["on"] | false;
        audioIO.set_loopback(on);
    }
    else if (strcmp(t, "sw_loopback") == 0) {
        // 音频诊断: 纯内存 TX→RX 环回, 绕开 I2S/ES8389 硬件。
        // 开环回后发测试音, 若 [rx] 出现非零正弦 → RX 软件处理链正常,
        // 问题在 I2S RX 硬件侧; 仍全 0 → 软件处理链本身有问题。
        bool on = doc["on"] | false;
        audioIO.set_sw_loopback(on);
    }
    else if (strcmp(t, "diag_audio_only") == 0) {
        // 只读诊断开关: 纯音频链路测试, set_ptt 不操作电台。默认 false。
        bool wants = doc["on"] | false;
        // 【健壮性】关闭诊断时若正处于诊断 TX(trx_tx=true), 必须走完整释放:
        // 以前只置 trx_tx=false, 漏掉 audioIO.set_tx_mode(false)/flush_tx,
        // _tx_mode 会永久停在 true -> rx_task 丢弃全部 RX -> 退出诊断后永久无声。
        // 与看门狗/断联释放同一条路径, 保证状态一致。
        if (!wants && radio_state.trx_tx) {
            app_release_ptt("诊断模式关闭", 0xFFFFFFFFUL);
        }
        _diag_audio_only = wants;
        Serial.printf("[diag] audio_only %s\n", _diag_audio_only ? "开" : "关");
    }
    else if (strcmp(t, "audio_regs") == 0) {
        // 音频诊断: dump ES8389 关键寄存器实时值 + 状态机稳定性
        audioIO.dump_regs();
    }
    else if (strcmp(t, "audio_regset") == 0) {
        // 音频诊断: 运行时写单个 ES8389 寄存器 (A/B 实验免重烧)
        uint8_t reg = doc["reg"] | 0;
        uint8_t val = doc["val"] | 0;
        audioIO.set_reg(reg, val);
    }
    else if (strcmp(t, "set_quiet") == 0) {
        // 诊断: 暂停屏幕/RSSI/电池串口轮询 — 若脉冲噪音随之消失, 坐实串口报文注入
        _poll_quiet = doc["on"] | false;
        Serial.printf("[diag] 串口轮询暂停=%s\n", _poll_quiet ? "是" : "否");
    }
    else if (strcmp(t, "set_squelch") == 0) {
        uint8_t l = doc["l"] | 0;
        if (radio.is_connected()) { radio.set_squelch(l); request_screen_after_event(); }
        radio_state.squelch = l;
        app_broadcast_state();
    }
    else if (strcmp(t, "set_volume") == 0) {
        uint8_t l = doc["l"] | 32;
        if (radio.is_connected()) { radio.set_volume(l); request_screen_after_event(); }
        radio_state.volume = l;
        app_broadcast_state();
    }
    else if (strcmp(t, "set_filter") == 0) {
        bool narrow = doc["narrow"] | false;
        if (radio.is_connected()) { radio.set_filter(narrow); request_screen_after_event(); }
        radio_state.filter_narrow = narrow;
        app_broadcast_state();
    }
    else if (strcmp(t, "send_key") == 0) {
        uint8_t k = doc["k"] | 0;
        // 入队由 key_task 定速串行发送: 快速连按排队依次生效 (不丢中间键),
        // 且 WS 任务不再碰串口锁, 按键延迟稳定在毫秒级。
        if (radio.is_connected()) {
            radio.post_key(k);
            request_screen_after_event();   // 虚拟按键 → 屏幕镜像跟着刷新
        }
    }
    else if (strcmp(t, "get_state") == 0) {
        app_broadcast_state();
    }
    else if (strcmp(t, "get_vfo") == 0) {
        // 只置标志, 由轮询任务代为读取 (禁止在 async_tcp 任务里做阻塞式串口读)
        if (radio.is_connected() && !radio_state.trx_tx &&
            radio.fw_level() == UVK5_FW_CLASSIC) {
            _pending_vfo = true;
        }
    }
    else if (strcmp(t, "bkreg") == 0) {
        // 诊断命令: 实时读 BK4819 寄存器 (LoseHu 0x0601), 结果由轮询任务广播
        _pending_bkreg_reg = (uint8_t)(doc["r"] | 0);
        _pending_bkreg = true;
    }
    else if (strcmp(t, "dockreg") == 0) {
        // 诊断命令: 经典 DOCK 读 BK4819 寄存器 (0x0851), 结果由轮询任务广播
        _pending_dockreg_reg = (uint8_t)(doc["r"] | 0);
        _pending_dockreg = true;
    }
    else if (strcmp(t, "screen") == 0) {
        // 请求一次全量屏幕抓取 (0x0803); 结果由轮询任务以 "lcd" 消息广播
        if (radio.is_connected() && radio.fw_level() == UVK5_FW_CLASSIC) {
            _pending_screen_full = true;
        }
    }

    // ---- 信道 ----
    // 全部改为"置标志 + 由轮询任务执行": 这些是长耗时 EEPROM 事务,
    // 直接在 async_tcp 任务里跑会把它卡住数秒~数分钟, 触发任务看门狗 abort。
    else if (strcmp(t, "read_channel") == 0) {
        _pending_ch_idx = doc["i"] | 0;
        _pending_ch_one = true;
    }
    else if (strcmp(t, "read_channels") == 0) {
        _pending_channels = true;
    }
    else if (strcmp(t, "write_channel") == 0) {
        uvk5_channel_t ch;
        ch.index = doc["i"] | 0;
        ch.freq_hz = doc["freq"] | 0;
        ch.offset_hz = doc["offset"] | 0;
        ch.tx_power = doc["power"] | 0;
        ch.wide = doc["wide"] | true;
        ch.step = doc["step"] | 0;
        String nm = doc["name"] | "";
        strncpy(ch.name, nm.c_str(), 6);
        ch.name[6] = 0;
        // EEPROM 写是 ≤3s 级事务: 置标志交轮询任务 (回执也由它发)
        _pending_ch_write = ch;
        _pending_write_ch = true;
    }

    // ---- 录音 ----
    else if (strcmp(t, "set_recording") == 0) {
        bool on = doc["on"] | true;
        uint16_t th = doc["thresh"] | 1500;
        recorder.set_auto(on, th);
        if (on && !recorder.is_recording()) recorder.start();
        if (!on) recorder.stop();
        app_broadcast_state();
    }
    else if (strcmp(t, "rec_manual") == 0) {
        bool on = doc["on"] | false;
        recorder.set_auto(false);
        if (on) recorder.start(); else recorder.stop();
        app_broadcast_state();
    }
    else if (strcmp(t, "list_recordings") == 0) {
        String s = String("{\"t\":\"recording_list\",\"files\":") + recorder.list_files() + "}";
        ws_send_text_all(s.c_str());
    }
}

// [WebRTC] TX 音频帧到达时刷新 PTT 看门狗时间戳 (与 WSS 路径同源)。
// 只更新时间戳, 不碰音频数据; 非发射态由主循环每轮填 now, 看门狗不跑。
void app_note_tx_frame() {
    _last_tx_frame_ms = millis();
}

void app_on_ws_bin(const uint8_t *data, size_t len) {
    if (!radio_state.trx_tx) return;
    // v1.50: 载荷 320B PCM, 合法帧长 = 1 + 320 = 321B (兼容旧 161B 帧直接丢弃)。
    if (len < (1 + AUDIO_FRAME_BYTES) || data[0] != 0x01) return;
    audioIO.feed_tx_pcm(data + 1, len - 1);
    _last_tx_frame_ms = millis();
    static uint32_t s_tx_frames = 0;
    // 【只读诊断】打印收到的原始 PCM 字节 (帧头 + 首4 + 末4), int16 小端。
    if (len >= 9 && (s_tx_frames % 50 == 0)) {
        Serial.printf("[txraw] len=%u hdr=%02X | %02X %02X %02X %02X | %02X %02X %02X %02X\n",
                      (unsigned)len, data[0],
                      data[1], data[2], data[3], data[4],
                      data[len - 4], data[len - 3], data[len - 2], data[len - 1]);
    }
    if (++s_tx_frames % 50 == 0) {   // 每 50 帧(~1s)打点
        Serial.printf("[tx] 收到语音帧, 累计 %u\n", (unsigned)s_tx_frames);
    }
}
