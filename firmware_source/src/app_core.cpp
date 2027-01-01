#include "app_core.h"
#include <WiFi.h>
#include <string.h>
#include <math.h>
#include <ArduinoJson.h>
#include "mbedtls/base64.h"
#include "radio_driver.h"
#include "audio_io.h"
#include "web_server.h"
#include "recorder.h"
#include "wifi_portal.h"
#include "aprs_vendor/net/aprs_is.h"
#include "aprs_vendor/config/config.h"
#include "aprs_vendor/aprs/passcode.h"
#include "task_psram.h"
#include <Preferences.h>
#ifdef UVK5_WEBRTC
#include "webrtc_bridge.h"
#endif
radio_state_t radio_state;

// ---- [v1.139] platy-aprs APRS-IS 客户端宿主机适配 (GPL-3.0) ----
Config g_config;

bool wifiStaConnected() { return WiFi.status() == WL_CONNECTED; }

void routerOnIsLine(const std::string &line) {
    if (app_ota_quiet() || line.empty() || line[0] == '#') return;
    Serial.printf("[aprs-is] RX %.*s\n", (int)min<size_t>(line.size(), 180), line.c_str());
}

// [v1.136] 同时兼容 JSON 布尔与 0/1 整数的开关解析。
// 根因(实测): ArduinoJson 6.21 的 operator| 用 `is<T>()` 做严格类型匹配,
//   doc["tx"] | 0  对布尔 true  -> is<int>()==false -> 取默认 0 -> PTT 永远"松开"
//   doc["on"] | 1  对布尔 false -> is<int>()==false -> 取默认 1 -> 开关关不掉
//   doc["tx"] | false 对整数 1 -> is<bool>()==false -> 取默认 false
// 所以不能靠 `|` 默认值, 统一走这里: 布尔按真值, 数字按非零, 其余取默认。
static inline bool jbool(JsonVariantConst v, bool def) {
    if (v.is<bool>()) return v.as<bool>();
    if (v.is<int>()) return v.as<int>() != 0;
    if (v.is<long>()) return v.as<long>() != 0;
    if (v.is<float>()) return v.as<float>() != 0.0f;
    if (v.is<double>()) return v.as<double>() != 0.0;
    return def;
}

// [v1.116] WSS {"t":"reboot"} 远端重启: 延迟 1.5s 让确认帧先送出, 避免客户端只见断线
static void app_reboot_task(void *) {
    vTaskDelay(pdMS_TO_TICKS(1500));
    Serial.println("[app] 收到 reboot 指令, 重启中...");
    ESP.restart();
    vTaskDelete(nullptr);
}

#define PTT_MAX_HOLD_MS  120000UL
static uint32_t _ptt_on_ms = 0;
// [v1.140] 释放确认补发: key19 可能撞进 0x0803 全量回包的关中断发送窗口被吞,
// 而 set_ptt(false) 是单点无确认的。释放后 180ms/380ms 两次复查电台 UI 上报的
// TX 状态, 若仍在 TX 且没有新的 PTT 按下则补发 key19, 让断联/看门狗安全网闭合。
static uint32_t _ptt_release_retry_ms = 0;
static uint8_t  _ptt_release_retries = 0;

// ---- APRS-IS 固定坐标上报 (纯 TCP, 不占用电台 RF/PTT/音频) ----
// 只把本机呼号与固定坐标以 <CALL>-<SSID>>APRS,TCPIP*:<beacon> 上报到
// 公共 APRS-IS 节点 (asia.aprs2.net:14580), aprs.fi / aprs.tv 即可显示。
static String _aprs_call = "N0CALL";
static uint8_t _aprs_ssid = 0;
static String _aprs_beacon_info = "";       // 完整定位信息: !DDMM.MM>N/DDDMM.MM>E<sym><comment>
static uint32_t _aprs_beacon_sec = 300;     // 自动上报间隔(秒), 0=关闭自动上报
static uint32_t _aprs_last_beacon_ms = 0;
static int _aprs_is_pass = -1;              // -1 = 按呼号自动计算 APRS-IS passcode
static volatile bool _aprs_report_pending = false;  // 手动"立即上报"待 APRS-IS 认证完成后发出
static volatile bool _aprs_cfg_dirty = false;       // [审计加固] NVS 写合并到低优先级轮询任务

// 把本项目 NVS 状态同步到 platy-aprs 的 g_config (aprs_is.cpp 每秒读取)
static void aprs_is_sync_config() {
    g_config.callsign = _aprs_call;
    g_config.ssid = _aprs_ssid;
    g_config.passcode = (_aprs_is_pass >= 0) ? _aprs_is_pass :
        ((g_config.callsign.length() && !g_config.callsign.equalsIgnoreCase("N0CALL")) ?
         aprsPasscode(g_config.callsign.c_str()) : -1);
    // 只上报本机定位帧: 不转发 RF 包, 不使用服务器过滤
    g_config.aprsIsIgate = false;
    g_config.aprsIsSelf = true;
    g_config.aprsIsFilter = "";
}

// 上报一次本机定位帧 (由 APRS-IS 认证态守卫, 不会影响电台与 PTT)
static bool aprs_is_report_once() {
    if (!g_config.aprsIsEnabled || !_aprs_beacon_info.length() || !aprsIsReady()) return false;
    String line = g_config.fullCallsign() + ">APRS,TCPIP*:" + _aprs_beacon_info;
    if (!aprsIsSend(std::string(line.c_str(), line.length()))) return false;
    Serial.printf("[aprs-is] report: %s\n", line.c_str());
    return true;
}

// [审计加固] 实际 NVS 刷盘 (仅在 status_poll_task 中调用): 8 次 Preferences
// 写入可能阻塞数十~数百 ms, 不能压在 WSS/async_tcp 回调任务上。
static void aprs_cfg_flush() {
    if (!_aprs_cfg_dirty) return;
    _aprs_cfg_dirty = false;
    Preferences pref;
    if (!pref.begin("aprs", false)) return;
    pref.putString("call", _aprs_call);
    pref.putUChar("ssid", _aprs_ssid);
    pref.putString("beacon", _aprs_beacon_info);
    pref.putUInt("interval", _aprs_beacon_sec);
    pref.putBool("ison", g_config.aprsIsEnabled);
    pref.putString("issrv", g_config.aprsIsServer);
    pref.putUShort("isport", g_config.aprsIsPort);
    pref.putInt("ispass", _aprs_is_pass);
    pref.end();
}

// 配置变更入口: 立即同步内存态给 APRS-IS 任务, 只置脏标志延后合并刷盘
static void aprs_cfg_save() {
    aprs_is_sync_config();
    _aprs_cfg_dirty = true;
}

static void aprs_cfg_load() {
    Preferences pref;
    if (!pref.begin("aprs", true)) return;
    _aprs_call = pref.getString("call", "N0CALL");
    _aprs_ssid = pref.getUChar("ssid", 0);
    _aprs_beacon_info = pref.getString("beacon", "");
    _aprs_beacon_sec = pref.getUInt("interval", 300);
    g_config.aprsIsEnabled = pref.getBool("ison", true);
    g_config.aprsIsServer = pref.getString("issrv", "asia.aprs2.net");
    g_config.aprsIsPort = pref.getUShort("isport", 14580);
    _aprs_is_pass = pref.getInt("ispass", -1);
    pref.end();
    aprs_is_sync_config();
}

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
// 2027-01-01: RX 直连后模拟输入电平比带隔直/变压器时高约 12dB, ES8388 PGA 从 +12dB(0x44)
// 降回 0dB(0x00) 防强语音 ADC 撞轨硬截断; 这里固定 ×4(12dB) 补回响度, 不占用户滑块量程
// (set_rxgain 仍是 0~2, 默认 0.8 → 实际数字增益 3.2, 与改前输出响度等价)。
#define RX_ANALOG_PGA_COMP 4.0f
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

// ---- 音频 RX 回调 (音频任务 prio5/core1, 每 20ms 一帧) ----
// v1.50 协议升级: 载荷由 μ-law 改为 16bit PCM(int16 小端), 帧头 0x01 不变。
// 当前全链 48kHz 零重采样: 960 样本/20ms = 1920B 载荷 + 1B 帧头 = 1921B。
static int16_t _rx_pcm[AUDIO_FRAME_SAMPLES];

// [v1.145] 静噪松门控参数与状态 (见 on_rx_audio 说明)
#define RX_GATE_HANG_MS      450      // 静噪位关后保持放行时长
#define RX_GATE_FADE_IN_MS   12       // 开门淡入
#define RX_GATE_FADE_OUT_MS  20       // 关门淡出
#define RX_GATE_SIG_FLOOR    80.0f    // 能量兜底门限下限 (raw 峰值, 静音实测约 10, 语音 >370)
static uint32_t _rx_gate_last_ms  = 0;     // 上次"允许或能量高于底噪"的时刻
static float    _rx_gate_env      = 0.0f;  // 当前门控包络 0..1
static float    _rx_gate_noise_pk = 20.0f; // 关门期间底噪峰值慢跟踪
static uint8_t _rx_frame[1 + AUDIO_FRAME_BYTES];   // 1 + 1920 = 1921B (48k/20ms mono PCM)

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
        if (app_ota_quiet()) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        if (xQueueReceive(_ws_audio_q, buf, portMAX_DELAY) == pdTRUE) {
            if (ws_has_clients()) ws_send_audio_all(buf, sizeof(buf));
        }
    }
}

static void on_rx_audio(const int16_t *pcm, size_t n) {
    if (radio_state.trx_tx) {   // 发射中不采集
#ifdef UVK5_WEBRTC
        // [v1.146] TX 保活: rx_task 送来的全 0 帧只转发给 WebRTC,
        // 让设备->对端的 RTP 媒体流在发射期间不断(见 audio_io_s3.cpp rx_task)
        webrtc_app_on_rx_pcm(pcm, n);
#endif
        return;
    }
    radio_state.last_rx_ms = millis();

    // 【RX 处理】采集层(rx_task)已完成隔直电容、两级高通/低通, 送进来的 pcm 是干净的语音带。
    // 这里做 AGC(见下): 按帧峰值自动调增益, 小声抬、大声压, 末端软压缩限幅, 恒定不削顶。
    size_t m = (n < AUDIO_FRAME_SAMPLES) ? n : AUDIO_FRAME_SAMPLES;
    int32_t imax = 0;
    for (size_t i = 0; i < m; i++) {
        int32_t x = (int32_t)pcm[i];
        if (x > imax) imax = x; else if (-x > imax) imax = -x;
    }

    // [v1.115 -> v1.145] 电台静噪松门控: 原硬门控在电台静噪位一关就整帧清零, 强信号时
    // 静噪位抖动(实测 9.3s 翻转 31 次)会把语音切成一段一段。改为:
    //   1) 静噪位开 / FM / MONITOR -> 立即放行(与原逻辑一致);
    //   2) 静噪位关后保持 RX_GATE_HANG_MS 不切; 保持期间输入信号峰值高于底噪门限
    //      (能量兜底)即刷新保持, 覆盖状态位迟到/早掉与<450ms 的闪断;
    //   3) 保持到期且持续无能量才关门, 开关做 12/20ms 淡入淡出, 消除硬切咔哒;
    //   4) 送静音帧而非停发 RTP, 避免前端 NetEq 用 PLC 填舒适噪声, 编码/滤波状态连续。
    const bool sq_allow = !radio_state.sq_gate || !radio_state.sq_state_ok ||
        (radio_state.sq_flags & (UVK5_SQ_SQUELCH_OPEN | UVK5_SQ_MONITOR | UVK5_SQ_FM));
    const uint32_t gate_now_ms = millis();
    float sig_floor = _rx_gate_noise_pk * 4.0f;
    if (sig_floor < RX_GATE_SIG_FLOOR) sig_floor = RX_GATE_SIG_FLOOR;
    if (sig_floor > 200.0f) sig_floor = 200.0f;
    const bool gate_energy = (float)imax >= sig_floor;
    // 静噪位开/FM/MONITOR 持续放行(与旧旁路一致); 位关时靠能量兜底刷新保持
    if (sq_allow || gate_energy) _rx_gate_last_ms = gate_now_ms;
    const uint32_t gate_hold_ms = gate_now_ms - _rx_gate_last_ms;
    const bool want_open = gate_hold_ms <= RX_GATE_HANG_MS;
    if (!want_open && _rx_gate_env <= 0.001f) {     // 关门静默期跟踪底噪峰值
        _rx_gate_noise_pk += 0.05f * ((float)imax - _rx_gate_noise_pk);
    }
    {
        static bool _rx_gate_prev = false;
        if (want_open != _rx_gate_prev) {
            _rx_gate_prev = want_open;
            Serial.printf("[sqgate] %s flags=0x%02x in=%ld floor=%.0f\n",
                          want_open ? "OPEN" : "CLOSE", radio_state.sq_flags,
                          (long)imax, sig_floor);
        }
    }

    // 【v1.64 AGC2】语音门 + 噪声底 + 增益回归, 根治"首帧瞬态锁死/开AGC反而更小"。
    float gain_now = _rx_post_gain * RX_ANALOG_PGA_COMP;

    // 帧 RMS (用于噪声底估计; 峰值 imax 仍用于增益控制)
    float sum2 = 0.0f;
    for (size_t i = 0; i < m; i++) { float v = (float)pcm[i]; sum2 += v * v; }
    float rms = sqrtf(sum2 / (float)m);

    // 【v1.110】直出对照验证完毕: 恢复后级固定增益(WebUI set_rxgain 重新生效) + 软限幅;
    // AGC 代码保留可用(set_agc on:1), 默认仍关(固定增益+PGA 已稳定, AGC 会降信噪比)。
    static const bool RX_DIRECT_OUT = false;
    static const int16_t _rx_silence[AUDIO_FRAME_SAMPLES] = {0};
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
            _agc_gain += 0.02f * (_rx_post_gain * RX_ANALOG_PGA_COMP - _agc_gain);  // 静音回归默认, 防止永久锁死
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

    // [v1.145] 松门控包络: 逐样本淡入/淡出, 电台静噪位抖一下不再硬切整帧。
    {
        const float fin  = 1.0f / (RX_GATE_FADE_IN_MS  * 0.001f * 48000.0f);
        const float fout = 1.0f / (RX_GATE_FADE_OUT_MS * 0.001f * 48000.0f);
        const float target = want_open ? 1.0f : 0.0f;
        for (size_t i = 0; i < m; i++) {
            if (_rx_gate_env < target) {
                _rx_gate_env += fin;
                if (_rx_gate_env > target) _rx_gate_env = target;
            } else if (_rx_gate_env > target) {
                _rx_gate_env -= fout;
                if (_rx_gate_env < target) _rx_gate_env = target;
            }
            _rx_pcm[i] = (int16_t)((float)_rx_pcm[i] * _rx_gate_env);
        }
        static uint32_t sq_dbg_ms = 0;
        if (millis() - sq_dbg_ms >= 1000) {
            sq_dbg_ms = millis();
            if (!want_open || _rx_gate_env < 0.999f) {
                Serial.printf("[sqgate] MUTE flags=0x%02x in=%ld env=%.2f hold=%ldms\n",
                              radio_state.sq_flags, (long)imax, _rx_gate_env,
                              (long)gate_hold_ms);
            }
        }
    }

    // 录音 (自动触发在 recorder 内部处理): 门控完全关机时喂静音, 自动录音不被底噪误触发
    recorder.feed((!want_open && _rx_gate_env <= 0.001f) ? _rx_silence : pcm, n);

    // 入队交由低优先级任务发送 (不在此处碰网络)
    // [v1.107] RX 音频选路: WebRTC 连上后只走 WebRTC, 停灌 WSS 音频队列。
    // 依据: 本回调每 20ms 把同一份 PCM 同时送 WSS(_ws_audio_q) 与 WebRTC;
    // WebRTC 连上后 WSS 那路 50 帧/秒仍在灌 4 槽队列(https_server WSQ_SLOTS=4),
    // 挤占屏帧/按键回执/WebRTC 信令, 队列满丢最旧 -> 点阵/操作滞后。
    // 停灌后: 消除背压源, WSS 音频优先级不再压过 WebRTC; 断链自动回退 WSS 双保险。
    /* v1.144: WebRTC 已连时仍给在线的新页面(被 hello 保护挡下的第二会话)灌 WSS 音频,
     * 什么时候都不漏音; 无回退会话时保持原选路, 不给 WSS 队列添额外负载。 */
    if (_ws_audio_q && (!webrtc_app_connected() || ws_has_audio_clients())) {
        // [v1.68 抗抖动] RX 帧头带 6-bit 循环序号: 0x80 | (seq & 0x3F)。
        // 帧长仍 1+320=321B, PCM 负载位置不变。用途:
        //   1) 接收端靠序号跳变识别"固件发送队列满丢帧"(WSS/TCP 不重传, 纯靠到达间隔测不出);
        //   2) 帧头最高位置 1 作新格式标志 —— 旧客户端判 data[0]!=0x01 会丢弃该帧=静音,
        //      安全降级, 绝不会把序号字节当 PCM 播出爆音。新客户端(网页/APK v1.7)按 0x80 解析。
        // 序号低 6 位 0..63 循环, 20ms/帧 => 1.28s 回绕, 足以覆盖抖动检测窗口(<500ms)。
        static uint8_t _rx_seq = 0;
        _rx_frame[0] = (uint8_t)(0x80 | (_rx_seq & 0x3F));
        _rx_seq++;
        memcpy(_rx_frame + 1, _rx_pcm, AUDIO_FRAME_BYTES);   // 1920B PCM (960×int16 LE)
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
// 屏幕镜像抓取请求:
//   _screen_due_ms  差分抓取到期时刻 (0=无请求; 多请求取最早到期)
//   _screen_full_req 请求一次 Diff=0 全量 (新页面/显式 screen/基线重建)
//   screen_task 到点抓取, 并在空闲期按 SCREEN_IDLE_POLL_MS 持续兜底重抓, 不依赖
//   用户"再按一次"来补回上一帧。
static portMUX_TYPE _screen_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t _screen_due_ms = 0;
static volatile bool _screen_full_req = false;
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
    if (!_chan_doc) {              // [v1.135] 分配失败不能直接解引用
        _chan_idx = -1;
        Serial.println("[chan] JSON 缓冲分配失败");
        return;
    }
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
    bool sparse = false;
    size_t sparse_n = 0;
    if (!prev_valid || force_full) {
        mask = 0xFF;                 // 首帧/强制全量: 前端才有完整基线
    } else {
        // v1.142: 先收集变化列三元组 [line, col, byte], 只有比行掩码更省才发稀疏格式。
        for (int line = 0; line < 8; line++) {
            const uint8_t *r = raw + line * 128;
            const uint8_t *p = prev + line * 128;
            bool row_diff = false;
            for (int col = 0; col < 128; col++) {
                if (r[col] != p[col]) {
                    row_diff = true;
                    if (sparse_n < 340) {   // 帧缓冲上限: 5 + 3*340 = 1025 <= 1027
                        size_t o = 5 + sparse_n * 3;
                        frame[o]     = (uint8_t)line;
                        frame[o + 1] = (uint8_t)col;
                        frame[o + 2] = r[col];
                    }
                    sparse_n++;
                }
            }
            if (row_diff) mask |= (uint8_t)(1 << line);
        }
        if (mask == 0) return;       // 画面未变: 0 字节, 前端零重绘
        size_t row_len = 3;
        for (int line = 0; line < 8; line++)
            if (mask & (1 << line)) row_len += 128;
        sparse = (sparse_n <= 340) && (5 + sparse_n * 3 < row_len);
    }

    if (sparse) {
        // 稀疏列差量: [0x03, seq, 0x00, n_hi, n_lo] + N×[line, col, byte]
        // 旧行掩码格式 mask 永不为 0 (mask==0 已 return), 故 0x00 作新格式标记;
        // 全量帧仍走下方行掩码路径 mask=0xFF, 旧前端完全兼容。
        frame[0] = 0x03;
        frame[1] = (uint8_t)radio.screen_seq();
        frame[2] = 0x00;
        frame[3] = (uint8_t)(sparse_n >> 8);
        frame[4] = (uint8_t)(sparse_n & 0xFF);
        ws_send_bin_all(frame, 5 + sparse_n * 3);
    } else {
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
    }
    memcpy(prev, raw, sizeof(raw));
    prev_valid = true;
}

// TX 音频帧诊断: PTT 开着却收不到网页语音帧 → 浏览器麦克风未启动/未授权
static uint32_t _last_tx_frame_ms = 0;
static bool _tx_frames_warned = false;
// 【健壮性】PTT 绝对超时(120s): 即使网页一直在发静音帧(网络没断但人离开),
// 也强制释放, 防止电台无限发射。仅统计一次按下后的持续时间。
// 【健壮性】PTT 释放计数: 每次真正释放 PTT 时 +1, 随 state 广播下发。
// 前端据此强制复位 UI 的 TX 状态 —— 看门狗/客户端断开释放时页面可能没收到
// set_ptt:false, 单靠 trx 广播会被 pttTouched 挡掉, 导致 UI 永久卡在 TX。
static uint32_t _ptt_release_seq = 0;
// 诊断: 暂停串口轮询 (屏幕/RSSI/电池), 排除串口报文对音频的注入干扰
static bool _poll_quiet = false;
// [v1.123] 全局 OTA 静默: 所有周期性任务循环顶部检查, 为真即空转;
// 由 app_set_ota_mode(true) 置位, OTA 失败恢复或重启清零。
static volatile bool _ota_quiet = false;
bool app_ota_quiet() { return _ota_quiet; }

// 请求一次差分抓屏: 在"动作真正发出之后"调用 (key_task 写完键帧 / PTT 19 写出 /
// 改频事务完成), delay_ms 给电台留出处理+重绘时间。多个请求取最早到期;
// 抓取进行中到来的请求只更新到期时刻, 等当前抓取完成后立刻补抓, 不丢刷新。
void app_screen_request_delta(uint32_t delay_ms) {
    uint32_t due = millis() + delay_ms;
    if (due == 0) due = 1;
    portENTER_CRITICAL(&_screen_mux);
    uint32_t cur = _screen_due_ms;
    if (cur == 0 || (int32_t)(due - cur) < 0)
        _screen_due_ms = due;
    portEXIT_CRITICAL(&_screen_mux);
}

// 请求一次全量抓屏 (Diff=0): 新页面接入 / 显式 {"t":"screen"} / 基线丢失自愈。
void app_screen_request_full() {
    portENTER_CRITICAL(&_screen_mux);
    _screen_full_req = true;
    portEXIT_CRITICAL(&_screen_mux);
}

// 屏幕镜像对齐 PvtTony/uvk5-remote: ESP32 按需被动拉取 0x0803, 每条 CAT 命令
// 之间保持 CAT_CMD_GAP_MS=100ms (comm.py:send_command 的 await sleep(0.1)):
//   - 首次接入 / 显式 {"t":"screen"} → Diff=0 全量基线
//   - 每个按键键帧写出后 → KEY_SCREEN_DELAY_MS 到点 Diff=1 差分 (对应
//     main.py button_pressed: KeyPress -> sleep(0.5) -> GetScreen(1))
//     PTT 松开(19 写出后) → 100ms 后 Diff=1 (对应 button_released: STOP -> 0.1 -> GetScreen(1))
//   - 不做"等用户停手 300ms 才抓、两次至少隔 600ms"的静默合并: 那会在连按时
//     把刷新全部饿死, 停手后还可能在最后一个排队键生效前抓走旧画面。
//   - 按键期间让路 (实测必须): 0x0803 占住 100ms CAT 节拍, 且固件在关中断里
//     阻塞发送回复 (app/uart.c SendReply), 期间新按键帧会被吞。若每个键后都
//     立刻插抓屏, 连按时按键与抓屏互相反压, [key] in → [key] tx 排队可达 ~1s,
//     表现为"点了没反应, 下次操作才一起变"。因此只在按键队列空、且距最近一次
//     按键入队/写出 >= SCREEN_KEY_QUIET_MS 时抓屏; 最后一个键发出后立刻补抓,
//     拿到的是全部按键生效后的最终画面 (参考 B 亦是先发键再 sleep 后抓屏)。
//   - 空闲期持续差分兜底 (解决 "当次抓早 → 必须等下次按键才补上"): B3 固件
//     10ms 时片顺序是 UART 命令 -> GUI_DisplayScreen -> UI_DisplayStatus ->
//     CheckKeys (app/app.c:1120/1141/1147/1255), 改频键在时片末尾同步写 EEPROM
//     (~200ms), 紧接着的 0x0803 会拿到重绘前的旧画面 (Diff=1 且 0 列)。
//     因此不把刷新绑死在"一次按键事件"上: key_quiet 时每 SCREEN_IDLE_POLL_MS
//     自动发一次 Diff=1, 画面静止时回包仅 8 字节 (~2ms 串口), 一旦电台重绘完成
//     下一次轮询立刻带上来, 绝不需要用户再按一次键。
//   - 0x0803 是被动应答, 回包不再反向触发"电台在推屏"; 录音/发射期间让出串口。
static const uint32_t SCREEN_KEY_QUIET_MS  = 140;  // KEY_MIN_GAP_MS(130)+10ms 抖动余量, 期间不抓屏
static const uint32_t SCREEN_IDLE_POLL_MS  = 120;  // 空闲期差分兜底周期 (空差分仅 8B, 约 67B/s)
static const uint32_t SCREEN_FAIL_RETRY_MS = 200;  // 抓取失败(超时)退避

static void screen_task(void *) {
    static bool baseline_done = false;
    static uint8_t fails = 0;         // 连续抓取失败计数 (超时: 最多自动重试 2 次)
    static uint32_t next_try_ms = 0;  // 失败退避时刻
    static uint32_t last_poll_ms = 0; // 上次抓屏时刻 (空闲兜底周期基准)
    while (true) {
        if (app_ota_quiet()) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        bool clients = ws_has_clients();
        if (!clients) {                      // 没人看: 清空请求, 重连后强制全量基线
            baseline_done = false;
            fails = 0;
            last_poll_ms = 0;
            portENTER_CRITICAL(&_screen_mux);
            _screen_full_req = false;
            _screen_due_ms = 0;
            portEXIT_CRITICAL(&_screen_mux);
        }
        // 连按期间让出串口, 保证按键以 KEY_MIN_GAP_MS 稳定发出 (不被抓屏反压)
        bool key_quiet = !radio.key_queue_busy() &&
                         (int32_t)(millis() - radio.last_key_activity_ms()) >= SCREEN_KEY_QUIET_MS;
        if (clients && radio.is_ready() &&
            radio.fw_level() == UVK5_FW_CLASSIC &&
            !_poll_quiet && !radio_state.trx_tx && key_quiet &&
            !radio.ptt_recent(600) &&
            (int32_t)(millis() - next_try_ms) >= 0) {
            uint32_t now = millis();
            bool want = false, full = false;
            // 一次临界区里读标志并消费: 全量请求/未建基线优先, 否则动作到期或空闲兜底
            portENTER_CRITICAL(&_screen_mux);
            if (_screen_full_req || !baseline_done) {
                want = full = true;
            } else if ((_screen_due_ms != 0 && (int32_t)(now - _screen_due_ms) >= 0) ||
                       (int32_t)(now - last_poll_ms) >= SCREEN_IDLE_POLL_MS) {
                want = true;
            }
            if (want) {
                _screen_full_req = false;
                _screen_due_ms = 0;
            }
            portEXIT_CRITICAL(&_screen_mux);
            // 固件差分基线被 0x0514 清空: 即便抓的是"差分", 也必须当成全量发出,
            // 否则固件回的是全 128 列(3077B)而前端按行掩码只覆盖部分行会花屏。
            if (!want && radio.screen_baseline_lost()) {
                want = full = true;
            }

            if (want) {
                last_poll_ms = millis();   // 即使收到空差分, 120ms 后也会自动再抓
                if (radio.grab_screen(!full)) {
                    broadcast_lcd(full);
                    baseline_done = true;
                    fails = 0;
                } else {
                    // 抓取失败 (超时/电台忙): 退避 200ms, 最多自动重试 2 次
                    next_try_ms = millis() + SCREEN_FAIL_RETRY_MS;
                    if (++fails <= 2) {
                        portENTER_CRITICAL(&_screen_mux);
                        if (full) {
                            _screen_full_req = true;
                        } else if (_screen_due_ms == 0 ||
                                   (int32_t)(next_try_ms - _screen_due_ms) < 0) {
                            _screen_due_ms = next_try_ms;
                        }
                        portEXIT_CRITICAL(&_screen_mux);
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

// 上游 QuanshengDock 0xB5 UI 元素事件帧 (电台状态变化时主动推, 无变化零字节)。
// 与 nicsure/quansheng-dock-fw app/uart.c:894 与 QuanshengDock/Comms.cs:253 对齐:
//   type 6 状态行: val1&7 = TX(1)/RX(2)/PS(4), val1&32 = FM;
//                  val2 bit6/bit7 为我们的保留位扩展 = g_SquelchLost / gRxReceptionMode;
//                  len = gBatteryVoltageAverage >> 2, 换算 mV = len * 40。
//   type 8 S表:    val1 = s_level。
// 注意: rx_task 栈仅 4096B, 绝不可在这里直接调 app_broadcast_state()
// (1536B StaticJsonDocument + TLS 发送链会爆栈破坏 UART2 rx_mux, 触发
// assert failed: xQueueSemaphoreTake queue.c:1713)。只更新字段并置标志,
// 由 8192B 栈的 status_poll_task 立即广播。音频门控读 radio_state 仍然即时生效。
static volatile bool _pending_state_broadcast = false;
static TaskHandle_t _status_task_handle = nullptr;  // 0xB5 事件即时唤醒 status_poll_task

void app_on_radio_ui_event(const uvk5_ui_frame_t &ui) {
    Serial.printf("[ui] type=%u v1=%02X v2=%02X v3=%02X len=%u\n",
                  ui.type, ui.val1, ui.val2, ui.val3, ui.len);
    if (ui.type == 6) {
        uint8_t flags = 0;
        if (ui.val2 & 0x40) flags |= UVK5_SQ_SQUELCH_OPEN;
        if (ui.val1 & 0x20) flags |= UVK5_SQ_FM;
        if (ui.val2 & 0x80) flags |= UVK5_SQ_RX_ACTIVE;
        radio_state.sq_flags = flags;
        radio_state.sq_state_ok = true;
        radio_state.battery_mv = (uint16_t)ui.len * 40;
        // 电台真实 TX 只读镜像: 1:1 反映 val1&7==1, 仅供 WebUI 显示,
        // 绝不参与 trx_tx / key19 / 120s 看门狗判定, 零串口/PTT 风险。
        radio_state.hw_tx = ((ui.val1 & 7) == 1);
        // [v1.140] 只允许 UI 事件把 trx_tx 抬为 true (电台真在 TX 而软件状态机
        // 漏记, 3s/120s 看门狗必须能接管); 绝不允许 UI 把 trx_tx 拉回 false ——
        // 软件已按下 PTT 但电台尚未起发/状态帧延迟时, 误清会命中 set_ptt() 的
        // "状态未变" 去重, 把真正的松开 key19 吞掉, 导致电台卡 TX。
        if (((ui.val1 & 7) == 1) && !radio_state.trx_tx) {
            radio_state.trx_tx = true;
            radio_state.tx_owner = 0;    // 电台侧发射, 任一客户端松开均允许
            _ptt_on_ms = millis();       // 120s 绝对超时也能覆盖
        }
        _pending_state_broadcast = true;
        if (_status_task_handle) xTaskNotifyGive(_status_task_handle);
    } else if (ui.type == 8) {
        radio_state.rssi = ui.val1;
        _pending_state_broadcast = true;
        if (_status_task_handle) xTaskNotifyGive(_status_task_handle);
    }
}

static void status_poll_task(void *) {
    static bool detect_in_progress = false;
    static uint32_t last_screen = 0;
    static uint32_t last_screen_full = 0;
    while (true) {
        if (app_ota_quiet()) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        // [审计加固] 合并刷盘 APRS 配置 (500ms 节拍 / 0xB5 唤醒时顺带执行)
        aprs_cfg_flush();
        // [v1.140] 释放确认补发 (非阻塞, 不占用 async_tcp/HTTPS 会话线程):
        // 不依赖 radio.ptt_recent(), 因为 set_ptt(false) 本身会刷新 _last_ptt_ms。
        if (_ptt_release_retries && (int32_t)(millis() - _ptt_release_retry_ms) >= 0) {
            _ptt_release_retries--;
            _ptt_release_retry_ms = millis() + 200;
            // [审计修复] app_release_ptt() 已把 trx_tx 清成 false; 实机验证又确认
            // 本机 TX 期间 0xB5 type6 的 hw_tx 也可能恒为 false —— 依赖 hw_tx||trx_tx
            // 恰在 "key19 被 0x0803 吞掉、电台卡 TX 且无状态边沿" 的场景永不触发。
            // 改为有限次数(2次)无条件补发 KEY_INVALID: RX 态下发清键帧幂等无害,
            // 仅刷新 _last_ptt_ms 让屏幕让路约 600ms, 换取卡 TX 时可自愈。
            if (radio.is_ready() && radio.fw_level() == UVK5_FW_CLASSIC &&
                !radio.ptt_on()) {
                Serial.printf("[ptt] 释放确认补发 key19 (hw=%d sw=%d, 剩%u次)\n",
                              (int)radio_state.hw_tx, (int)radio_state.trx_tx,
                              (unsigned)_ptt_release_retries);
                radio.set_ptt(false);
            }
        }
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
                    // 改频事务 (0x0873) 返回即电台已生效, 80ms 后抓一次差分刷新屏幕
                    app_screen_request_delta(80);
                }

                // RSSI/电量/静噪真值已由电台 0xB5 type 6/8 推包更新, 不再周期轮询。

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
            // APRS-IS 固定坐标上报: 纯 TCP, 不碰电台/PTT; 仅认证成功才推进计时
            if (!app_ota_quiet() && g_config.aprsIsEnabled && _aprs_beacon_info.length() &&
                (_aprs_report_pending ||
                 (_aprs_beacon_sec &&
                  (millis() - _aprs_last_beacon_ms >= _aprs_beacon_sec * 1000UL)))) {
                if (aprs_is_report_once()) {
                    _aprs_last_beacon_ms = millis();
                    _aprs_report_pending = false;
                }
            }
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
        if (_pending_state_broadcast) {
            _pending_state_broadcast = false;
            app_broadcast_state();
        }
        // 默认 500ms 周期; 0xB5 UI 事件(含真实 TX 状态)通过任务通知即时唤醒,
        // 避免 hw_tx 横条被状态广播周期拖慢 260~780ms, 且不增加串口轮询频率。
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
    }
}

void app_init() {
    audioIO.set_rx_callback(on_rx_audio);
    _ws_audio_q = xQueueCreate(WS_AUDIO_Q_DEPTH, sizeof(_rx_frame));
    // [v1.133] 任务栈统一放 PSRAM (XIP from PSRAM 保证 OTA 期安全),
    // 把 ~24KB 内部 RAM 还给 lwIP / mbedTLS esp-aes / OTA 中转块。
    // [v1.139] 状态广播新增 APRS-IS 字段后, StaticJsonDocument<1536> + 多个 String
    // 临时对象使 4096B 栈实测溢出 ("A stack overflow in task status")。
    // 栈在 PSRAM, 扩到 8192B 不占内部 RAM。
    xTaskCreatePinnedPSRAM(status_poll_task, "status", 8192, nullptr, 2, &_status_task_handle, 0);
    // 屏幕镜像任务: 低优先级 (prio1), 纯事件驱动, 只广播不抓屏
    xTaskCreatePinnedPSRAM(screen_task, "screen", 4096, nullptr, 1, nullptr, 0);
    // 低优先级发送任务 (低于 async_tcp 的 prio3), 避免反向饿死网络栈
    xTaskCreatePinnedPSRAM(ws_audio_task, "ws_audio", 4096, nullptr, 1, nullptr, 0);
    aprs_cfg_load();
}

// [v1.128] 电台刷机透传桥状态与转发计数 (state 诊断字段)
static volatile bool     _radio_bridge_on = false;
static volatile bool     _radio_bridge_persistent = false;
static TaskHandle_t      _radio_bridge_th = nullptr;
static volatile uint32_t _br_usb_to_uart = 0;   // USB CDC -> UART2 字节数
static volatile uint32_t _br_uart_to_usb = 0;   // UART2 -> USB CDC 字节数

void app_broadcast_state() {
    // [审计加固] 实测基线 714B; aprs_binfo<=255B + is_host<96B + is_err
    // ("connect to <host> failed"<=112B) 及转义最坏可逼近 1.4KB, 1536 余量偏紧,
    // 扩到 2048 (status_poll_task 栈 8192B, 无压力)。
    StaticJsonDocument<2048> doc;
    doc["t"] = "state";
    doc["connected"] = radio_state.radio_connected;
    doc["freq"] = radio_state.freq_hz;
    doc["trx"] = radio_state.trx_tx ? "TX" : "RX";
    doc["hw_tx"] = radio_state.hw_tx;   // 电台 0xB5 type6 真实发射状态, 与软件意图 trx 区分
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
    doc["sq_open"] = radio_state.sq_state_ok &&
        ((radio_state.sq_flags & (UVK5_SQ_SQUELCH_OPEN | UVK5_SQ_MONITOR | UVK5_SQ_FM)) != 0);
    doc["sq_state_ok"] = radio_state.sq_state_ok;
    doc["sq_gate"] = radio_state.sq_gate;
    // VFO 状态 (经典固件只读)
    doc["freq_a"] = radio_state.freq_a;
    doc["freq_b"] = radio_state.freq_b;
    doc["vfo"] = radio_state.vfo;
    doc["duo"] = radio_state.duo;
    doc["xb"] = radio_state.xband;
    doc["vfo_ok"] = radio_state.vfo_valid;
    doc["aprs_on"] = g_config.aprsIsEnabled;
    doc["aprs_beacon"] = _aprs_beacon_sec;
    doc["aprs_call"] = _aprs_call;
    doc["aprs_ssid"] = _aprs_ssid;
    doc["aprs_binfo"] = _aprs_beacon_info;
    // [v1.139] platy-aprs APRS-IS 客户端状态
    AprsIsStatus is_st = aprsIsStatus();
    doc["is_on"] = g_config.aprsIsEnabled;
    doc["is_igate"] = g_config.aprsIsIgate;
    doc["is_self"] = g_config.aprsIsSelf;
    doc["is_host"] = g_config.aprsIsServer;
    doc["is_port"] = g_config.aprsIsPort;
    doc["is_filter"] = g_config.aprsIsFilter;
    doc["is_pass"] = _aprs_is_pass;   // -1 = 表单留空, 自动按呼号算 passcode
    doc["is_conn"] = is_st.connected;
    doc["is_ver"] = is_st.verified;
    doc["is_srv"] = is_st.state;
    doc["is_err"] = is_st.lastError;
    doc["is_tx"] = is_st.txLines;
    doc["is_rx"] = is_st.rxLines;
    doc["is_gated"] = is_st.gatedRfToIs;
    doc["bridge"] = (bool)_radio_bridge_on;
    doc["br_u2u"] = (uint32_t)_br_usb_to_uart;
    doc["br_u2s"] = (uint32_t)_br_uart_to_usb;
    String out;
    serializeJson(doc, out);
    ws_send_text_all(out.c_str());
}

// 安全释放 PTT: 客户端断开/心跳丢失时防止电台持续发射
void app_release_ptt(const char *reason, uint32_t client_id) {
    // [v1.140] 待补发确认期间也允许再次执行, 防止软件状态已清但电台仍在 TX
    if (!radio_state.trx_tx && !_ptt_release_retries) return;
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
    // [v1.140] 启动 180ms/380ms 两次释放确认补发 (新 PTT 按下时清零取消)
    _ptt_release_retry_ms = millis() + 180;
    _ptt_release_retries = 2;
    app_broadcast_state();
}

// [v1.123] OTA 全局暂停/恢复: 一次置位全局静默标志, 所有周期性任务空转;
// 同时联动音频 I2S、电台串口、录音、WebRTC, 并释放 PTT。
// 运行流: 上传开始(index==0) -> app_set_ota_mode(true) 停全部服务;
//         OTA 失败 -> app_set_ota_mode(false) 恢复; 成功 -> 重启自然清零。
void app_set_ota_mode(bool on) {
    if (on) {
        aprs_cfg_flush();              // OTA 成功会重启: 先把待写 APRS 配置落盘
        radio.cancel_held_key();       // 静默前先清掉电台侧残留按键, 防 OTA 后卡键
    }
    _poll_quiet = on;
    _ota_quiet = on;
    audioIO.set_quiet(on);
    radio.set_quiet(on);
    recorder.pause(on);
#ifdef UVK5_WEBRTC
    webrtc_bridge_set_quiet(on);
#endif
    if (on) {
        app_release_ptt("OTA 升级", 0xFFFFFFFFUL);
        Serial.println("[ota] 全服务静默: 串口/音频/APRS/录音/WebRTC 已暂停, PTT 已释放");
    } else {
        Serial.println("[ota] 全服务恢复");
    }
}

// ---- [v1.128] 电台 Bootloader 刷机透传桥 ----
// UV-K5 的 K 头 UART 既是 DOCK CAT 口, 也是 bootloader 刷机口 (38400 8N1)。
// 开启后全服务静默, 由独立任务把 USB CDC(COM9) 与 UART2(电台) 双向裸转发,
// 上位机 K5TOOL / QSPSUpdater 即可直接经 ESP32 给电台刷固件, 免 CP2102 写频线。
static void radio_bridge_persist(bool on) {
    Preferences pref;
    if (pref.begin("radio_br", false)) {
        pref.putBool("boot", on);
        pref.end();
    }
}

static void radio_bridge_task(void *) {
    HardwareSerial *u = radio.uart();
    if (!u) {
        _radio_bridge_on = false;
        app_set_ota_mode(false);
        Serial.println("[bridge] UART2 未就绪, 退出");
        vTaskDelete(nullptr);
        return;
    }
    uint8_t buf[512];
    uint32_t last_activity = millis();
    // [v1.130] NVS 持久化透传(等待人工按 PTT 进 bootloader)不能 180s 就自动退出,
    // 否则用户还没把电台按进编程模式, COM9 已经切回 115200 并恢复业务静默。
    const uint32_t idle_limit = _radio_bridge_persistent ? 600000UL : 180000UL;
    while (_radio_bridge_on) {
        bool any = false;
        int n = Serial.available();
        if (n > 0) {
            if (n > (int)sizeof(buf)) n = (int)sizeof(buf);
            for (int i = 0; i < n; i++) buf[i] = (uint8_t)Serial.read();
            u->write(buf, n);
            u->flush();
            _br_usb_to_uart += n;
            any = true;
        }
        n = u->available();
        if (n > 0) {
            if (n > (int)sizeof(buf)) n = (int)sizeof(buf);
            for (int i = 0; i < n; i++) buf[i] = (uint8_t)u->read();
            Serial.write(buf, n);
            _br_uart_to_usb += n;
            any = true;
        }
        if (any) last_activity = millis();
        else if (millis() - last_activity > idle_limit) {
            Serial.printf("[bridge] %lus 无数据, 自动退出透传并恢复服务\n", idle_limit / 1000UL);
            break;
        }
        vTaskDelay(1);
    }
    _radio_bridge_on = false;
    _radio_bridge_th = nullptr;
    radio_bridge_persist(false);
    app_set_ota_mode(false);
    Serial.flush();
    Serial.updateBaudRate(115200);
    Serial.println("[bridge] 电台串口透传结束, COM9 恢复 115200, 服务已恢复");
    vTaskDelete(nullptr);
}

void app_start_radio_bridge(bool persist) {
    if (persist) radio_bridge_persist(true);
    _radio_bridge_persistent = persist;
    if (_radio_bridge_on) return;
    // [v1.129] COM9(UART0) 默认 115200, 电台 K 头 CAT/bootloader 固定 38400。
    // 先在 115200 下通知上位机切换波特率, 再把 UART0 动态切到 38400,
    // 保证 COM9 与 UART2 同波特率字节直通 (否则上位机 38400 的数据到 UART0 全是乱码)。
    Serial.println("[bridge] COM9(UART0) 切换 115200 -> 38400 (与电台对齐)");
    Serial.flush();
    Serial.updateBaudRate(38400);
    app_set_ota_mode(true);
    _radio_bridge_on = true;
    if (xTaskCreatePinnedPSRAM(radio_bridge_task, "radio_br", 4096,
                               nullptr, 4, &_radio_bridge_th, 0) != pdPASS) {
        _radio_bridge_on = false;
        app_set_ota_mode(false);
        Serial.flush();
        Serial.updateBaudRate(115200);
        Serial.println("[bridge] 任务创建失败, COM9 恢复 115200");
    } else {
        Serial.printf("[bridge] USB CDC <-> UART2 电台串口透传已开启 (COM9=38400, %lus 无数据自动退出)\n",
                      _radio_bridge_persistent ? 600UL : 180UL);
    }
}

void app_stop_radio_bridge() {
    radio_bridge_persist(false);
    if (_radio_bridge_on) {
        _radio_bridge_on = false;
        Serial.println("[bridge] 收到关闭透传指令");
    }
}

void app_boot_radio_bridge() {
    Preferences pref;
    if (!pref.begin("radio_br", true)) return;
    bool on = pref.getBool("boot", false);
    pref.end();
    if (on) {
        Serial.println("[bridge] NVS 标志为开: 开机自动进入电台刷机透传");
        app_start_radio_bridge(true);
    }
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
        // [审计修复] ArduinoJson 6 的 operator| 严格按类型匹配: 滑块整数刻度
        // (0/1/2) 是 VALUE_IS_UNSIGNED_INTEGER, 不匹配 float 默认值 0.8f 会被
        // 静默回退成 0.8; 统一用 as<float>() 兼容整数/浮点/数字字符串。
        float g = doc.containsKey("g") ? doc["g"].as<float>() : 0.8f;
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
        if (doc.containsKey("on"))    _agc_enabled = jbool(doc["on"], true);
        if (doc.containsKey("target")) { float v = doc["target"].as<float>(); if (v >= 1000 && v <= 24000) _agc_target = v; }
        if (doc.containsKey("min"))    { float v = doc["min"].as<float>();    if (v >= 1 && v <= 100) _agc_gain_min = v; }
        if (doc.containsKey("max"))    { float v = doc["max"].as<float>();    if (v >= 2 && v <= 200) _agc_gain_max = v; }
        if (doc.containsKey("gate"))   { int v = doc["gate"] | 60;      if (v >= 0 && v <= 2000) { _agc_gate = v; _agc_gate_off = (float)v * 0.5f; _agc_gate_on = (float)v; } }
        _agc_init = false;  // 参数变化后重新快速到位
        Serial.printf("[agc] on=%d target=%.0f min=%.1f max=%.1f gate=%d\n",
                      _agc_enabled ? 1 : 0, _agc_target, _agc_gain_min, _agc_gain_max, _agc_gate);
        return;
    }

    // [v1.115] 静噪源头门控开关: {"t":"set_sqgate","on":0/1} (默认开; 0=旁路回直通)
    if (strcmp(t, "set_sqgate") == 0) {
        radio_state.sq_gate = jbool(doc["on"], true);
        Serial.printf("[sqgate] %s (电台0xB5 type6=%s)\n",
                      radio_state.sq_gate ? "ON" : "OFF",
                      radio_state.sq_state_ok ? "OK" : "不支持/旁路");
        app_broadcast_state();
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
                          (int)(doc["ec"] | 0), (int)(doc["ns"] | 0),
                          (int)(doc["agc"] | 0), (unsigned)(doc["sr"] | 0));
        } else if (strcmp(s, "stat") == 0) {
            // [审计修复] 浮点诊断字段不能用 `| 0`(int 默认): JSON 浮点数
            // is<int>()==false, 会全部回退为 0, 导致排查误判 "zcr/rms 恒为 0"。
            Serial.printf("[micdiag] stat zcr=%.3f rms=%.4f 2.8k/1k=%.2f\n",
                          doc["zcr"].as<float>(), doc["rms"].as<float>(),
                          doc["r"].as<float>());
        } else if (strcmp(s, "spec") == 0) {
            // worklet 探针: mic 原始 RMS / 本窗发帧数 / 采样率比 / 静音标志 / 末帧前4字节。
            // ratio=1 表示浏览器按 48k 原样输出; nfr 应约 5 (100ms 内 5 帧)。
            Serial.printf("[micdiag] spec rms=%.5f grms=%.5f gain=%.2f gate=%.5f nfr=%d ratio=%.3f mute=%d hx=%s\n",
                          (float)(doc["rms"] | 0.0), (float)(doc["grms"] | 0.0),
                          (float)(doc["gain"] | 0.0), (float)(doc["gate"] | 0.0),
                          (int)(doc["nfr"] | 0),
                          (float)(doc["ratio"] | 0.0), (int)(doc["mute"] | 0),
                          (const char *)(doc["hx"] | "-"));
        }
    }
    else if (strcmp(t, "set_ptt") == 0) {
        bool tx = jbool(doc["tx"], false);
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
        bool committed = true;
        if (tx) radio_state.trx_tx = true;
        if (radio.set_ptt(tx)) {
            radio_state.trx_tx = tx;
            radio_state.tx_owner = tx ? client_id : 0;   // 记录发射归属
            _ptt_on_ms = tx ? millis() : 0;   // 按下瞬间起算 120s 超时
            if (tx) _ptt_release_retries = 0;  // 新一次按下: 取消旧的释放确认补发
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
        // 发送失败时不切换状态，直接同步前端
        app_broadcast_state();
        // PTT 松开 (19 已写出) 后 100ms 抓一帧差分, 对齐 PvtTony/uvk5-remote
        // main.py button_released: STOP_KEY -> sleep(0.1) -> GetScreen(1)。
        // 按下期间 screen_task 让出串口, 不打断 16 重发节拍。
        if (!tx) app_screen_request_delta(300);
    }
    else if (strcmp(t, "set_squelch") == 0) {
        uint8_t l = doc["l"] | 0;
        // set_squelch/set_volume/set_filter 在经典 DOCK 下恒返回 false (无对应 CAT 命令),
        // 电台画面不会变, 不再无谓触发抓屏 (旧版每次都会重置抓屏计时拖慢真刷新)。
        if (radio.is_connected()) radio.set_squelch(l);
        radio_state.squelch = l;
        app_broadcast_state();
    }
    else if (strcmp(t, "set_volume") == 0) {
        uint8_t l = doc["l"] | 32;
        if (radio.is_connected()) radio.set_volume(l);
        radio_state.volume = l;
        app_broadcast_state();
    }
    else if (strcmp(t, "set_filter") == 0) {
        bool narrow = jbool(doc["narrow"], false);
        if (radio.is_connected()) radio.set_filter(narrow);
        radio_state.filter_narrow = narrow;
        app_broadcast_state();
    }
    else if (strcmp(t, "send_key") == 0) {
        uint8_t k = doc["k"] | 0;
        // 入队由 key_task 定速串行发送: 快速连按排队依次生效 (不丢中间键),
        // 且 WS 任务不再碰串口锁, 按键延迟稳定在毫秒级。
        if (radio.is_connected()) {
            radio.post_key(k);
            // 抓屏请求由 key_task 在键帧真正写出成功后按 KEY_SCREEN_DELAY_MS 发起,
            // 这里不再请求 —— 入队时刻早于真正发送, 会把"更早到期"的旧请求提前触发。
        }
    }
    else if (strcmp(t, "get_state") == 0) {
        app_broadcast_state();
    }
    else if (strcmp(t, "aprs_cfg") == 0) {
        // APRS-IS 固定坐标上报配置 (纯内存赋值, 不碰串口/PTT/音频)
        if (doc.containsKey("on")) g_config.aprsIsEnabled = jbool(doc["on"], true);
        if (doc.containsKey("call")) {
            String s = doc["call"] | "N0CALL";
            s.trim();
            if (s.length() && s.length() < 16) _aprs_call = s;
        }
        if (doc.containsKey("ssid")) _aprs_ssid = (uint8_t)(doc["ssid"] | 0);
        if (doc.containsKey("beacon")) {
            String b = doc["beacon"] | "";
            if (b.length() < 256) _aprs_beacon_info = b;
        }
        if (doc.containsKey("interval")) {
            // [审计加固] 负值直接转 uint32_t 会变成约 49 天自动上报间隔
            int iv = doc["interval"] | 300;
            if (iv < 0) iv = 0;
            if (iv > 86400) iv = 86400;
            _aprs_beacon_sec = (uint32_t)iv;
            _aprs_last_beacon_ms = millis();
        }
        aprs_cfg_save();
        Serial.printf("[aprs-is] cfg on=%d call=%s-%u interval=%lu\n",
                      (int)g_config.aprsIsEnabled, _aprs_call.c_str(),
                      (unsigned)_aprs_ssid, (unsigned long)_aprs_beacon_sec);
        app_broadcast_state();
    }
    else if (strcmp(t, "aprs_is_cfg") == 0) {
        // APRS-IS 服务器/端口/passcode (兼容旧前端)
        if (doc.containsKey("on")) g_config.aprsIsEnabled = jbool(doc["on"], true);
        if (doc.containsKey("server")) {
            String s = doc["server"] | "asia.aprs2.net";
            s.trim();
            if (s.length() && s.length() < 96) g_config.aprsIsServer = s;
        }
        if (doc.containsKey("port")) {
            int p = doc["port"] | 14580;
            if (p > 0 && p <= 65535) g_config.aprsIsPort = (uint16_t)p;
        }
        if (doc.containsKey("pass")) _aprs_is_pass = doc["pass"] | -1;
        aprs_cfg_save();
        Serial.printf("[aprs-is] server cfg on=%d srv=%s:%u pass=%d\n",
                      (int)g_config.aprsIsEnabled, g_config.aprsIsServer.c_str(),
                      g_config.aprsIsPort, g_config.passcode);
        app_broadcast_state();
    }
    else if (strcmp(t, "aprs_beacon") == 0) {
        // 立即上报一次本机固定坐标 (未连上 APRS-IS 时排队, 认证通过后自动发出)
        const char *info = doc["info"] | "";
        if (info && info[0]) {
            String b = info;
            if (b.length() < 256) { _aprs_beacon_info = b; aprs_cfg_save(); }
        }
        _aprs_report_pending = true;
        // [审计加固] 立即唤醒轮询任务上报, 不必等最多 500ms 节拍
        if (_status_task_handle) xTaskNotifyGive(_status_task_handle);
    }
    else if (strcmp(t, "reboot") == 0) {
        // [v1.116] APK "重启设备" 按钮: 独立低优先级任务延迟重启, 不在 async_tcp 任务里阻塞
        xTaskCreate(app_reboot_task, "app_reboot", 2048, nullptr, 1, nullptr);
    }
    else if (strcmp(t, "radio_bridge") == 0) {
        // [v1.131] 电台刷机透传: {"t":"radio_bridge","on":1,"persist":1} 开启并持久化,
        // {"t":"radio_bridge","on":0} 关闭并清标志。
        // 【修复】ArduinoJson 的 operator| 要求类型匹配: 整数 0 不匹配 bool 默认值 true,
        // 导致 "on":0 取到默认 true 反而重复开桥, 永远关不掉。改用整数默认 1。
        bool on = jbool(doc["on"], true);
        bool persist = jbool(doc["persist"], on);
        if (on) app_start_radio_bridge(persist);
        else app_stop_radio_bridge();
    }
    else if (strcmp(t, "get_vfo") == 0) {
        // 只置标志, 由轮询任务代为读取 (禁止在 async_tcp 任务里做阻塞式串口读)
        // [审计加固] 6 次串行 EEPROM 事务、失败重试还会续 6s PTT 屏蔽;
        // 限制客户端连续请求间隔 >=3s, 避免反复占用串口/触发重试。
        static uint32_t last_get_vfo_ms = 0;
        if (radio.is_connected() && !radio_state.trx_tx &&
            radio.fw_level() == UVK5_FW_CLASSIC &&
            (millis() - last_get_vfo_ms) >= 3000) {
            last_get_vfo_ms = millis();
            _pending_vfo = true;
        }
    }
    else if (strcmp(t, "screen") == 0) {
        // 请求一次全量屏幕抓取 (0x0803); 结果由轮询任务以 "lcd" 消息广播
        if (radio.is_connected() && radio.fw_level() == UVK5_FW_CLASSIC) {
            app_screen_request_full();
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
        ch.wide = jbool(doc["wide"], true);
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
        bool on = jbool(doc["on"], true);
        uint16_t th = doc["thresh"] | 1500;
        recorder.set_auto(on, th);
        if (on && !recorder.is_recording()) recorder.start();
        if (!on) recorder.stop();
        app_broadcast_state();
    }
    else if (strcmp(t, "rec_manual") == 0) {
        bool on = jbool(doc["on"], false);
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
    // 48k 全链: 载荷 1920B PCM (960×int16), 合法帧长 = 1 + 1920 = 1921B。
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
