/* ===========================================================================
 * WebRTC 桥接层实现 —— 见 webrtc_bridge.h
 * 基于乐鑫官方 esp_peer + esp_audio_codec (G711A), 与 webrtc_proto 原型同源.
 * 信令改为"轮询队列", 适配正式固件手写 mbedTLS 同步 server.
 * ========================================================================= */
#include "webrtc_bridge.h"
#include "task_psram.h"

#ifdef UVK5_WEBRTC

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_peer_default.h"
#include "esp_opus_enc.h"
#include "esp_opus_dec.h"
#include "cJSON.h"

static const char *TAG = "WEBRTC_BRIDGE";

static esp_peer_handle_t g_peer = NULL;
static volatile bool g_active = false;
static volatile bool g_connected = false;   /* peer CONNECTED 门控: 未建链不编码/发送音频 */
static volatile bool g_stopped = false;     /* 审计③(v1.82): 浏览器 BYE 主动停止, 抑制 disconnect 触发的重建 */
/* v1.114 连接看门狗: 记录最近一次"连接尝试/断开"的 tick。0 = 当前无需计时(已连通或会话结束)。
 * 目的: 根治"假连接"——会话在进行(g_active)却长时间连不上(CONNECTED 回调不来,
 * libpeer 卡 state=6), 设备停发音频, 前端 NetEq 用 PLC/舒适噪声填满 = 持续沙沙声。
 * 现象: 刷新浏览器(前端重连)无效、必须重启设备才好。看门狗让设备自行 close+open
 * 全新 agent 重连, 不再依赖前端 hello 或重启。正常握手 <几秒, 12s 阈值绝不误伤。 */
static volatile TickType_t g_conn_attempt_tick = 0;
static volatile bool g_offer_pending = false;
/* v1.80: 断链后请求"彻底重建 agent"(close+open)。
 * 回调 peer_state_cb 由 main_loop 内部同步调用, 绝不能在回调里 close/free
 * g_peer(会 use-after-free)。只置本标志, 由 peer_task 主循环在 main_loop
 * 返回后安全执行 close+open。根因: esp_peer_new_connection 复用旧 agent,
 * 残留上一轮 remote candidate(实测 .145:43909)被 ICE 优先选中, 真 answer
 * 晚到被 libpeer 判 "Ignore duplicated SDP while connecting", DTLS 永不完成。 */
static volatile bool g_restart_pending = false;
/* v1.84: 本次 WSS 会话已收到浏览器 hello 才允许把 peer 信令推给浏览器。
 * 根因(Edge 实测): 旧 agent 残留 offer 在 WSS 认证通过后、浏览器 hello 到达
 * 之前就被出站循环推下去, 浏览器用它建 PC, 随后 hello 重建的新 offer 被
 * "已有 PC" 忽略 -> ICE/DTLS 参数错配, 卡 state=6。必须闸住到 hello 为止。 */
static volatile bool g_sig_ready = false;
/* v1.144: 当前 WebRTC 媒体链路的归属 WSS 会话槽位 (https_server s_ws 下标, -1=无).
 * 用于识别"新页面/新客户端"的 hello: 已有 CONNECTED 媒体时, 其它槽位的 hello
 * 不再关闭重建 agent(原会话继续出音), 新页面改走 WSS 音频回退并排队等待。 */
static volatile int g_owner_sess = -1;
static volatile bool g_ota_quiet = false;     /* [v1.123] OTA 全局静默 */
static QueueHandle_t g_out_q = NULL;          /* char* -> 浏览器 (SSE 改为轮询拉取) */
static webrtc_play_cb_t g_play_cb = NULL;

/* ---- Opus 编解码器 (官方 esp_audio_codec) ----
 * v1.93: G711A -> Opus。源码依据:
 *  - esp_opus_enc.h:100 默认 sample_rate=8K, 明确支持 8000/12000/16000/24000/48000;
 *  - 官方 doorbell_demo/webrtc.c 开 Opus 时 audio_info.sample_rate=16000,ch=2,
 *    证明 audio_info 采样率与真实采集解耦, SDP 的 opus/48000/2 是 RTP 时钟率(RFC7587);
 *  - 官方 peer_ut.c:807 Opus 发送 pts=i*20(毫秒), 与本项目 pts+=20 一致;
 *  - libpeer 库按 codec=111(Opus) 自动把 RTP 时钟设为 48000, calc_timestamp=pts*clock/1000。
 * 全链 48kHz 零重采样改造: I2S/ES8388/Opus/WSS/APRS 统一 48kHz,
 * 设备 48k 直采(960 样本/20ms), Opus 以 48k mono 编码 (WebRTC/浏览器原生 48k,
 * 与 SDP 的 opus/48000/2 和 RTP 时钟 48000 完全一致), pts 每帧 +20。
 * 任何一层都不做重采样, 彻底消除历史上多次重采样造成的语音劣化。 */
/* Opus 单帧上限 1275 字节(RFC6716)。v1.93/94 写死 320 输出缓冲, 而官方
 * esp_audio_enc_out_frame_t.len 要求 >= get_frame_size 推荐输出大小, 320 偏小
 * 可能让库越界写 -> v1.94 LoadProhibited 堆破坏疑点之一。放宽到 1280 一次到位。 */
#define OPUS_TX_BUF_SIZE 1280

static void *g_enc_hd = NULL;   /* PCM16 -> Opus */
static void *g_dec_hd = NULL;   /* Opus -> PCM16 */

static int opus_init(void)
{
    esp_opus_enc_config_t enc_cfg = ESP_OPUS_ENC_CONFIG_DEFAULT();
    enc_cfg.sample_rate = 48000;
    enc_cfg.channel = ESP_AUDIO_MONO;
    enc_cfg.bits_per_sample = ESP_AUDIO_BIT16;
    /* v1.140: 48k 全链对齐官方 esp_opus_enc.h:84/99-110。
     * 32k+FEC 是 8kHz 时代遗留(当时 8k/20ms 范围 6000-128000); 48k/20ms 合法范围
     * 是 30000-510000, 32k 紧贴下限且被带内 FEC 再吃掉一部分, 实际语音码率过低
     * -> 低码率量化产生人声颤音/水声。恢复官方默认 bitrate=90000 (225B/帧,
     * 远小于 OPUS_TX_BUF_SIZE=1280, 局域网约 11.25KB/s)。 */
    enc_cfg.bitrate = 90000;
    enc_cfg.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_20_MS;
    enc_cfg.application_mode = ESP_OPUS_ENC_APPLICATION_VOIP;
    enc_cfg.complexity = 0;    /* 官方默认 0, 低复杂度省 CPU */
    /* 官方默认 enable_fec=false: 局域网实测丢包=0, FEC 无收益只占码率。
     * 不动 DTX(电台底噪会误判)/VBR(保持恒定码率便于带宽核算)/PLC(解码端保留兜底)。 */
    enc_cfg.enable_fec = false;
    enc_cfg.enable_dtx = false;
    enc_cfg.enable_vbr = false;
    int e = esp_opus_enc_open(&enc_cfg, sizeof(enc_cfg), &g_enc_hd);
    if (e != ESP_AUDIO_ERR_OK || !g_enc_hd) {
        ESP_LOGE(TAG, "opus enc open failed: %d", e); return -1;
    }
    esp_opus_dec_cfg_t dec_cfg = ESP_OPUS_DEC_CONFIG_DEFAULT();
    dec_cfg.sample_rate = 48000;
    dec_cfg.channel = ESP_AUDIO_MONO;
    dec_cfg.frame_duration = ESP_OPUS_DEC_FRAME_DURATION_20_MS;
    dec_cfg.self_delimited = false;
    dec_cfg.enable_plc = true;   /* Opus 相对 G711 的核心优势: 丢包隐藏 */
    e = esp_opus_dec_open(&dec_cfg, sizeof(dec_cfg), &g_dec_hd);
    if (e != ESP_AUDIO_ERR_OK || !g_dec_hd) {
        ESP_LOGE(TAG, "opus dec open failed: %d", e); return -1;
    }
    ESP_LOGI(TAG, "Opus codec ready 48k mono 20ms bitrate=%d fec=%d (Espressif esp_audio_codec)",
             enc_cfg.bitrate, (int)enc_cfg.enable_fec);
    return 0;
}

/* 专用 decode API 第4参数 dec_info 必须传真实结构(库内部写回采样率/声道),
 * 沿用 v1.89 修复。v1.96: 解码输出缓冲从 320 放大到 4096 字节(对齐官方
 * audio_decoder_test.c 的 max_out_size=4096)。官方 CHANGELOG v2.1.0 明确
 * "Fix a bug that opus decoder not check out buffer length" —— 历史版本解码器
 * 不校验输出缓冲长度, 320B 装不下异常帧时可能越界写。Opus 码流自描述采样率,
 * 浏览器可能发 48k 帧, 20ms 双声道可达 3840B, 320B 严重不足。
 * 调用方 pcm 缓冲同步放大(见 peer_audio_cb), 下游 feed_tx_pcm 按 320B 循环
 * 切片, 可接受任意样本数。 */
#define OPUS_RX_BUF_SIZE 4096
static int opus_decode(const uint8_t *opus, size_t n, int16_t *pcm)
{
    if (!g_dec_hd || n == 0) return -1;
    esp_audio_dec_in_raw_t raw = { .buffer = (uint8_t *)opus, .len = (uint32_t)n,
                                   .consumed = 0, .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE };
    esp_audio_dec_out_frame_t out = { .buffer = (uint8_t *)pcm, .len = OPUS_RX_BUF_SIZE,
                                      .needed_size = 0, .decoded_size = 0 };
    esp_audio_dec_info_t info = { 0 };
    esp_err_t e = esp_opus_dec_decode(g_dec_hd, &raw, &out, &info);
    if (e != ESP_AUDIO_ERR_OK) return -1;
    return (int)(out.decoded_size / sizeof(int16_t));
}

static int opus_encode(const int16_t *pcm, size_t n, uint8_t *opus)
{
    if (!g_enc_hd || n == 0) return -1;
    esp_audio_enc_in_frame_t in = { .buffer = (uint8_t *)pcm, .len = (uint32_t)(n * sizeof(int16_t)) };
    /* v1.95: 输出缓冲放宽到 1280(Opus 单帧上限 1275)。之前 320 偏小, 官方
     * esp_opus_enc_process 按 out.len 做容量判断, 缓冲不足时存在越界写风险。 */
    esp_audio_enc_out_frame_t out = { .buffer = opus, .len = OPUS_TX_BUF_SIZE,
                                      .encoded_bytes = 0, .pts = 0 };
    esp_err_t e = esp_opus_enc_process(g_enc_hd, &in, &out);
    if (e != ESP_AUDIO_ERR_OK && e != ESP_OK) return -1;
    return (int)out.encoded_bytes;
}

/* ---- 输出消息队列: esp_peer -> 浏览器轮询拉取 ---- */
static void queue_out_json(const char *key, const char *val, const char *cand)
{
    if (!g_out_q) return;
    cJSON *o = cJSON_CreateObject();
    /* WSS 长连接推送时, 前端 handleText 用 switch(msg.t) 分发;
     * 必须带 t 字段, 否则 offer/candidate 被当作未知消息静默丢弃,
     * 浏览器永远收不到 offer -> 不回 answer -> esp_peer 卡在 PAIRING->FAILED。 */
    cJSON_AddStringToObject(o, "t", "wr_sig");
    cJSON_AddStringToObject(o, "type", key);
    if (val)  cJSON_AddStringToObject(o, "sdp", val);
    if (cand) {
        cJSON_AddStringToObject(o, "candidate", cand);
        cJSON_AddStringToObject(o, "sdpMid", "0");
        cJSON_AddNumberToObject(o, "sdpMLineIndex", 0);
    }
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!s) return;
    if (xQueueSend(g_out_q, &s, pdMS_TO_TICKS(200)) != pdTRUE) free(s);
}

char *webrtc_bridge_pull_msg(void)
{
    if (!g_out_q) return NULL;
    char *s = NULL;
    if (xQueueReceive(g_out_q, &s, 0) == pdTRUE) return s;
    return NULL;
}

/* 审计修复②(v1.82): agent 重建时清空旧队列里残留的 offer/candidate。
 * 根因: 上电旧 agent 4s 就把 offer 塞进 g_out_q, 但会话 27s 才认证,
 * 认证后 WSS 循环先把这条陈旧 offer 推给浏览器 -> 浏览器用它建 PC, 随后
 * hello 触发重建的新 offer 又被"已有 PC"忽略 -> 首轮卡 state=6 无声。
 * 重建 = 旧 agent 的一切信令都作废, 队列必须一并清空。 */
static void flush_out_q(void)
{
    if (!g_out_q) return;
    char *s = NULL;
    while (xQueueReceive(g_out_q, &s, 0) == pdTRUE) free(s);
}

/* [审计修复] 多 WSS 会话共存: 已有活跃 WebRTC 媒体时, 新控制连接(新标签/新设备)
 * 不得清 g_sig_ready 或 flush_out_q —— 否则正在通话的页面从此收不到 ICE/信令。
 * 无活跃媒体时维持原行为(新会话开始即作废旧队列, 等 hello 重建);
 * 新页面要接管媒体须显式发 hello, 由 hello 分支统一 flush+重建 agent。 */
void webrtc_bridge_on_ws_open(void)
{
    if (g_connected) return;
    g_sig_ready = false;
    flush_out_q();
}

bool webrtc_bridge_sig_ready(void) { return g_sig_ready; }

/* v1.144: WSS 会话结束时调用; 若结束的是当前媒体归属会话, 释放归属,
 * 让排队中的其他页面(或刷新后的新页面)下一次 hello 可正常接管重建。 */
void webrtc_bridge_on_ws_close(int sess)
{
    if (sess >= 0 && sess == g_owner_sess) {
        g_owner_sess = -1;
        ESP_LOGI(TAG, "owner ws sess=%d closed -> owner cleared", sess);
    }
}

int webrtc_bridge_owner_session(void) { return g_owner_sess; }

/* ---- esp_peer 回调 ---- */
/* 连接生命周期(v1.81):
 * - 官方 no_auto_reconnect=true (webrtc.c:643), esp_peer 自身断链不重连,
 *   esp_webrtc_restart() 的 BYE 重连到 v1.6.0 仍是 TODO 未实现 (1139 行)。
 * - 实测 esp_peer_new_connection() 复用同一 agent 时, 残留的旧 remote
 *   candidate(.145:43909 / .145:49152)会被 ICE 优先选中 —— 设备 20ms 就用旧
 *   地址 Connection OK 进 DTLS, 浏览器真 answer 晚到被 libpeer 判
 *   "Ignore duplicated SDP while connecting" 丢弃, DTLS 永卡 state=6。
 * - 修复(v1.80): 断链回调置 g_restart_pending -> peer_task 主循环 close 旧
 *   agent + open 全新 agent(干净候选槽位)再发 offer。
 * - 修复(v1.81): v1.80 只覆盖 peer_state_cb 断链回调, 但手机 WSS 被 reset
 *   时浏览器 PC failed 走的是 hello 路径(设备侧无断链回调), restart 从不触发
 *   (5分钟 18 次复用同一残留端口、restart 0 次)。现把 hello 分支也统一改为
 *   置 g_restart_pending —— 首次/重连所有 offer 均由全新 agent 发出, 不再
 *   复用。restart 分支排在 offer 分支前且会清掉旧 offer, 不会重复发。 */
static int peer_state_cb(esp_peer_state_t state, void *ctx)
{
    /* v1.97 诊断: 所有连接态变化带 tick(ms), 与 RX 静音时刻对齐。
     * 1 tick = 1ms (configTICK_RATE_HZ=1000)。 */
    ESP_LOGI(TAG, "[diag] peer state=%d @%ums", state, (unsigned)xTaskGetTickCount());
    if (state == ESP_PEER_STATE_CONNECTED) {
        g_connected = true;
        g_conn_attempt_tick = 0;   /* v1.114: 已连通, 停止看门狗计时 */
        ESP_LOGI(TAG, "[diag] CONNECTED @%ums -> g_connected=1", (unsigned)xTaskGetTickCount());
    } else if (state == ESP_PEER_STATE_CLOSED || state == ESP_PEER_STATE_DISCONNECTED ||
               state == ESP_PEER_STATE_CONNECT_FAILED) {
        /* v1.80: 断链时请求彻底重建 agent。旧实现只清门控、等浏览器 hello
         * 后直接 new_connection 复用 agent —— 残留的旧 remote candidate 会被
         * ICE 优先选中(实测 .145:43909), 真 answer 晚到被判重复 SDP, DTLS
         * 永远握不上。现改为 close+open 全新 agent, 候选槽位干净。
         * 此处只置标志, 真正的 close/free 交给 peer_task 主循环(回调在
         * main_loop 栈内, 直接 close 会 use-after-free)。 */
        g_connected = false;
        /* v1.114: 断链后启动看门狗计时(仅会话仍活跃时; BYE 主动停止由 g_stopped 挡掉) */
        if (g_active && !g_stopped && g_conn_attempt_tick == 0)
            g_conn_attempt_tick = xTaskGetTickCount();
        /* v1.97 诊断: 断链时刻(ms), 对照 RX 静音是否恰在此时开始 */
        ESP_LOGI(TAG, "[diag] LINK DOWN state=%d @%ums -> g_connected=0",
                 state, (unsigned)xTaskGetTickCount());
        /* 审计③(v1.82): 浏览器 BYE 主动停止时, esp_peer_disconnect 会回调
         * DISCONNECTED 到这里。此时 g_stopped=true, 不再重建 —— 否则用户
         * 已停止却反复 close+open 发 offer。真正重连等下一次浏览器 hello。 */
        if (g_stopped) {
            ESP_LOGI(TAG, "peer link down (stopped by BYE), no restart");
        } else {
            g_restart_pending = true;
            ESP_LOGI(TAG, "peer link down, request agent restart (close+open)");
        }
    }
    return 0;
}

static int peer_msg_cb(esp_peer_msg_t *msg, void *ctx)
{
    if (msg->type == ESP_PEER_MSG_TYPE_SDP) {
        ESP_LOGI(TAG, "local SDP %d bytes -> queue", msg->size);
        char *s = malloc(msg->size + 1);
        if (s) { memcpy(s, msg->data, msg->size); s[msg->size] = 0;
                 queue_out_json("offer", s, NULL); free(s); }
    } else if (msg->type == ESP_PEER_MSG_TYPE_CANDIDATE) {
        ESP_LOGI(TAG, "local candidate %d bytes -> queue", msg->size);
        char *s = malloc(msg->size + 1);
        if (s) { memcpy(s, msg->data, msg->size); s[msg->size] = 0;
                 queue_out_json("candidate", NULL, s); free(s); }
    }
    return 0;
}

/* 浏览器/远端音频 -> 解码 -> 播放回调 (由 C++ 侧接 audioIO.feed_tx_pcm) */
static int peer_audio_cb(esp_peer_audio_frame_t *frame, void *ctx)
{
    /* v1.96: 输出缓冲 320 -> 4096 字节, 与 opus_decode 的 OPUS_RX_BUF_SIZE 对齐。
     * static 存于 .bss 不占任务栈; 避免浏览器 48k 帧解码越界写。 */
    static int16_t pcm[OPUS_RX_BUF_SIZE / sizeof(int16_t)];
    if (!frame || frame->size <= 0) return 0;
    /* Opus 帧是压缩字节流, 不同于 G711A 的 1B=1样本。
     * 输入缓冲钳制 1280B(Opus 单帧上限 1275)防异常超长帧。 */
    size_t n = (size_t)frame->size;
    if (n > OPUS_TX_BUF_SIZE) n = OPUS_TX_BUF_SIZE;
    int ns = opus_decode(frame->data, n, pcm);
    if (ns > 0) {
        if (g_play_cb) g_play_cb(pcm, (size_t)ns);
    }
    return 0;
}

/* ---- 音频发送流水线 (v1.101 对齐官方 esp_webrtc 双任务结构) ----
 *  v1.94/v1.95 的"跨任务 send 导致堆破坏"归因是错的: 真正崩溃原因是编码任务
 *  栈只有 10KB(Opus 内部 alloca 吃栈, v1.96 已由官方 40KB 结论纠正)。
 *  v1.101 实证: 把 send 放进 peer_task 的 main_loop 之后, 发送节奏被阻塞式
 *  esp_peer_main_loop(~450ms/轮) 拖慢 -> 每轮发空 8 帧队列 ≈ 18 帧/s
 *  (v1.100 抓包: sent=18/s, qfull=33/s, 浏览器收包 18/s、静音填充 70% -> 一顿一顿)。
 *  官方 esp-webrtc-solution/components/esp_webrtc/src/esp_webrtc.c 结构:
 *    pc_task:  while { esp_peer_main_loop(pc); sleep(10); }          只跑协议主循环
 *    pc_send:  while { 取空帧队列 + esp_peer_send_audio; sleep(20); } 独立发送任务
 *  官方 peer_demo.c 也在独立 esp_timer 回调里调 esp_peer_send_audio(与 main_loop
 *  不同任务上下文), 证明 send_audio 允许跨任务调用。
 *  本文件同构:
 *    audio_rx -> g_mic_enc_q -> mic_enc_task(encode, 40KB PSRAM栈)
 *             -> g_opus_q -> opus_send_task(独立 20ms 发送任务, 等价 pc_send)
 *  队列满直接丢帧(实时流语义)。g_peer 的发送与 close/open 由 g_peer_mtx 互斥。 */
#define MIC_ENC_Q_DEPTH 16
#define MIC_PCM_SAMPLES 960   /* 48kHz mono, 20ms = 960 样本 (零重采样) */
#define OPUS_TX_Q_DEPTH 8
typedef struct {
    int16_t pcm[MIC_PCM_SAMPLES];
} mic_enc_frame_t;

/* 编码后的 Opus 帧: data 直接充当 opus_encode 输出缓冲(1280B), 免二次拷贝 */
typedef struct {
    uint8_t  data[OPUS_TX_BUF_SIZE];
    size_t   size;
    uint32_t pts;
} opus_tx_frame_t;

static QueueHandle_t g_mic_enc_q = NULL;
static QueueHandle_t g_opus_q = NULL;       /* opus_tx_frame_t -> opus_send_task 发送 */
/* v1.101: 保护 g_peer 跨任务访问(发送任务 esp_peer_send_audio vs peer_task close/open) */
static SemaphoreHandle_t g_peer_mtx = NULL;

static void mic_enc_task(void *arg)
{
    (void)arg;
    mic_enc_frame_t fr;
    opus_tx_frame_t of;
    uint32_t pts = 0;
    /* v1.97 诊断: 每秒打印编码链各级计数, 定位 RX 静音卡在哪一环。
     *  await: 从 mic_q 取到的帧; disc: 断链丢弃; enc_ok/enc_fail: 编解码结果;
     *  qed: 成功入发送队列; qfull: 发送队列满丢弃; mic_q/opus_q: 队列积压深度。 */
    uint32_t await = 0, disc = 0, enc_ok = 0, enc_fail = 0, qed = 0, qfull = 0;
    TickType_t dbg_tick = xTaskGetTickCount();
    TickType_t alive_tick = dbg_tick;
    uint32_t loops = 0;

    /* v1.98 诊断: 任务入口立即打一行 —— 证明任务真的被调度起来。
     * v1.97 抓包 [diag] enc 0 行, 无法区分"任务没创建成功"还是"卡在 opus_encode"。
     * 有此行 = 任务起来了; 没有 = xTaskCreatePinnedToCore 失败或永久阻塞。 */
    ESP_LOGI(TAG, "[diag] enc TASK ENTER @%ums micQ=%p",
             (unsigned)xTaskGetTickCount(), (void *)g_mic_enc_q);

    while (1) {
        if (g_ota_quiet) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        loops++;
        /* v1.98: 无条件 ALIVE 心跳, 每秒一次, 与队列/编码完全无关。
         * 只要任务在调度就一定有此行; 没有 => 任务没起来/被永久阻塞/优先级饿死。 */
        TickType_t alive_now = xTaskGetTickCount();
        if ((alive_now - alive_tick) >= pdMS_TO_TICKS(1000)) {
            ESP_LOGI(TAG, "[diag] enc ALIVE @%ums loops=%u conn=%d micQ=%u opQ=%u",
                     (unsigned)alive_now, loops, (int)g_connected,
                     (unsigned)uxQueueMessagesWaiting(g_mic_enc_q),
                     (unsigned)uxQueueMessagesWaiting(g_opus_q));
            alive_tick = alive_now;
        }
        /* 1s 超时: 无帧时也走到诊断打印, 保证 RX 静音期间有连续计数可看 */
        if (xQueueReceive(g_mic_enc_q, &fr, pdMS_TO_TICKS(1000)) != pdTRUE) {
            TickType_t now = xTaskGetTickCount();
            if ((now - dbg_tick) >= pdMS_TO_TICKS(1000)) {
                ESP_LOGI(TAG, "[diag] enc await=%u disc=%u ok=%u fail=%u qed=%u qfull=%u micQ=%u opQ=%u conn=%d",
                         await, disc, enc_ok, enc_fail, qed, qfull,
                         (unsigned)uxQueueMessagesWaiting(g_mic_enc_q),
                         (unsigned)uxQueueMessagesWaiting(g_opus_q), (int)g_connected);
                await = disc = enc_ok = enc_fail = qed = qfull = 0;
                dbg_tick = now;
            }
            continue;
        }
        await++;
        /* 断链期间丢弃 PCM 帧, pts 归零; 重连后从新时间戳开始 */
        if (!g_connected) { pts = 0; disc++; }
        else {
            int nb = opus_encode(fr.pcm, MIC_PCM_SAMPLES, of.data);
            if (nb > 0) {
                enc_ok++;
                of.size = (size_t)nb;
                /* pts 单位=毫秒: 官方 peer_ut.c:807 Opus 发送用 `pts = i*20`, 与本项目
                 * +20 一致。libpeer 按 codec=111 取 RTP 时钟 48000,
                 * calc_timestamp = pts*48000/1000, 20ms 帧 → ts+=960, 自洽。 */
                of.pts = pts;
                pts += 20;
                if (xQueueSend(g_opus_q, &of, 0) == pdTRUE) qed++;
                else qfull++;
            } else enc_fail++;
        }
        TickType_t now = xTaskGetTickCount();
        if ((now - dbg_tick) >= pdMS_TO_TICKS(1000)) {
            ESP_LOGI(TAG, "[diag] enc await=%u disc=%u ok=%u fail=%u qed=%u qfull=%u micQ=%u opQ=%u conn=%d",
                     await, disc, enc_ok, enc_fail, qed, qfull,
                     (unsigned)uxQueueMessagesWaiting(g_mic_enc_q),
                     (unsigned)uxQueueMessagesWaiting(g_opus_q), (int)g_connected);
            await = disc = enc_ok = enc_fail = qed = qfull = 0;
            dbg_tick = now;
        }
    }
}

/* v1.101: 独立发送任务(等价官方 "pc_send" / media_send_task)。
 * 官方 esp_webrtc.c: while (send_going) { 取空队列+send_audio; sleep(20ms); }
 * 每轮把 g_opus_q 取空全部送出, 与 protocol 主循环(peer_task)完全解耦,
 * 不再被阻塞式 esp_peer_main_loop 的节拍拖慢(旧版 18 帧/s)。 */
static void opus_send_task(void *arg)
{
    (void)arg;
    opus_tx_frame_t of;
    uint32_t sent = 0, skip = 0;
    TickType_t dbg_tick = xTaskGetTickCount();
    while (1) {
        if (g_ota_quiet) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        while (g_opus_q && xQueueReceive(g_opus_q, &of, 0) == pdTRUE) {
            /* 先判 connected 再拿锁; 拿到锁后再判一次, 防 close/open 竞态 */
            if (g_connected && g_peer_mtx &&
                xSemaphoreTake(g_peer_mtx, pdMS_TO_TICKS(10)) == pdTRUE) {
                if (g_connected && g_peer) {
                    esp_peer_audio_frame_t f = { .data = of.data, .size = of.size, .pts = of.pts };
                    esp_peer_send_audio(g_peer, &f);
                    sent++;
                } else {
                    skip++;
                }
                xSemaphoreGive(g_peer_mtx);
            } else {
                skip++;
            }
        }
        TickType_t now = xTaskGetTickCount();
        if ((now - dbg_tick) >= pdMS_TO_TICKS(1000)) {
            ESP_LOGI(TAG, "[diag] sent=%u/s skip=%u/s peer=%p conn=%d",
                     sent, skip, g_peer, (int)g_connected);
            sent = skip = 0;
            dbg_tick = now;
        }
        vTaskDelay(pdMS_TO_TICKS(20));   /* 官方 AUDIO_FRAME_INTERVAL = 20ms */
    }
}

/* agent 重建时清空旧队列残留 Opus 帧, 防止新 agent 发出旧时间戳数据 */
static void flush_opus_q(void)
{
    if (!g_opus_q) return;
    opus_tx_frame_t of;
    while (xQueueReceive(g_opus_q, &of, 0) == pdTRUE) {}
}

void webrtc_bridge_on_mic_pcm(const int16_t *pcm, size_t n)
{
    if (g_ota_quiet) return;
    /* v1.97 诊断(audio_rx 任务内): 每秒统计采集端喂帧数, 与编码侧 await 对照。
     * 若采集端在涨而编码侧 await=0, 说明断链门控掐断(g_connected=0);
     * 若采集端本身=0, 则是 audio_rx 没喂帧(射频/静噪侧问题)。 */
    static uint32_t fed = 0, gated = 0, qfull = 0;
    static TickType_t dbg_tick = 0;
    TickType_t now = xTaskGetTickCount();
    if ((now - dbg_tick) >= pdMS_TO_TICKS(1000)) {
        ESP_LOGI(TAG, "[diag] mic feed=%u gated=%u qfull=%u n=%u conn=%d",
                 fed, gated, qfull, (unsigned)n, (int)g_connected);
        fed = gated = qfull = 0;
        dbg_tick = now;
    }
    /* 未建链(peer 非 CONNECTED)时直接丢弃: 不编码、不发送。 */
    if (!g_peer || !g_connected || n == 0 || !g_mic_enc_q) { gated++; return; }
    mic_enc_frame_t fr;
    size_t nn = n > MIC_PCM_SAMPLES ? MIC_PCM_SAMPLES : n;
    memcpy(fr.pcm, pcm, nn * sizeof(int16_t));
    if (nn < MIC_PCM_SAMPLES)
        memset(fr.pcm + nn, 0, (MIC_PCM_SAMPLES - nn) * sizeof(int16_t));
    if (xQueueSend(g_mic_enc_q, &fr, 0) == pdTRUE) fed++;
    else qfull++;   /* 队列满直接丢帧, 实时流语义 */
}

void webrtc_bridge_set_play_cb(webrtc_play_cb_t cb) { g_play_cb = cb; }

void webrtc_bridge_set_quiet(bool on) {
    g_ota_quiet = on;
    if (on) {
        if (g_mic_enc_q) xQueueReset(g_mic_enc_q);
        if (g_opus_q) xQueueReset(g_opus_q);
    }
}

/* 远端候选二次过滤: 只放行 UDP + 私有 IPv4。
 * 与前端 wrCandidateOk 同源 (官方 issue #119: esp_peer 只支持 UDP, remote 候选上限 10)。
 * 浏览器 TCP 候选端口固定为 9 (discard), 若透传给只认 UDP 的 esp_peer, 会挤占
 * 10 个槽位并让 ICE 选中不可达 pair -> 永远 CONNECT_FAILED。前端已过滤一次,
 * 这里是设备侧防线, 防止旧缓存页面/绕过前端的候选污染 checklist。
 * 返回 true 表示可送给 esp_peer。 */
static bool remote_candidate_ok(const char *cand)
{
    if (!cand) return false;
    char buf[192];
    size_t len = strlen(cand);
    if (len == 0 || len >= sizeof(buf)) return false;
    memcpy(buf, cand, len + 1);
    /* 格式: candidate:<foundation> <component> <transport> <priority> <ip> <port> typ <type> */
    char *tok[8] = { 0 };
    int n = 0;
    char *save = NULL;
    for (char *p = strtok_r(buf, " \t", &save); p && n < 8; p = strtok_r(NULL, " \t", &save))
        tok[n++] = p;
    if (n < 6) return false;
    if (strcmp(tok[2], "udp") != 0) return false;          /* 挡 TCP */
    const char *ip = tok[4];
    if (strchr(ip, ':') != NULL) return false;             /* 挡 IPv6 */
    unsigned a, b, c, d;
    if (sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255) return false;
    /* 只保留 RFC1918 私有段 + link-local */
    bool priv = (a == 10) ||
                (a == 172 && b >= 16 && b <= 31) ||
                (a == 192 && b == 168) ||
                (a == 169 && b == 254);
    return priv;
}

/* ---- 浏览器 -> esp_peer 信令 ---- */
int webrtc_bridge_on_signal_ex(const char *type, const char *payload, int size, int sess)
{
    if (!g_peer) return -1;
    g_active = true;
    esp_peer_msg_t m;
    memset(&m, 0, sizeof(m));
    if (strcmp(type, "answer") == 0 || strcmp(type, "offer") == 0) {
        m.type = ESP_PEER_MSG_TYPE_SDP;
        m.data = (uint8_t *)payload;
        m.size = size;
        ESP_LOGI(TAG, "remote SDP %d bytes -> peer", size);
    } else if (strcmp(type, "candidate") == 0) {
        if (!remote_candidate_ok(payload)) {
            ESP_LOGI(TAG, "remote candidate ignored (non-UDP/non-private): %.50s", payload);
            return 0;
        }
        m.type = ESP_PEER_MSG_TYPE_CANDIDATE;
        m.data = (uint8_t *)payload;
        m.size = size;
        ESP_LOGI(TAG, "remote candidate -> peer: %.50s", payload);
    } else if (strcmp(type, "bye") == 0) {
        /* 审计③(v1.82): 对齐官方 esp_webrtc.c:897 BYE -> esp_peer_disconnect。
         * 置 g_stopped 抑制随后的 DISCONNECTED 回调重建; 清 g_connected 停送音频。
         * 句柄保留(不 close), 下次 hello 走统一 close+open 重建。 */
        g_active = false;
        g_connected = false;
        g_stopped = true;
        g_sig_ready = false;   /* v1.84: 该会话结束, 停止向其推送 peer 信令 */
        g_owner_sess = -1;     /* v1.144: 主动停止, 释放媒体归属 */
        g_conn_attempt_tick = 0;   /* v1.114: 会话结束, 看门狗停止计时 */
        if (g_peer) esp_peer_disconnect(g_peer);
        ESP_LOGI(TAG, "BYE -> disconnect, stopped");
        return 0;
    } else if (strcmp(type, "hello") == 0) {
        /* 浏览器重连就绪 -> 必须彻底重建 agent 再发 offer, 不能复用旧 agent。
         * v1.81 根因(5分钟串口实证): 手机 WSS 被 ECONNRESET 后浏览器重发
         * hello, 旧实现只置 g_offer_pending -> new_connection() 复用 agent,
         * 残留旧 remote candidate(.145:49152)被 ICE 抢先配对进 DTLS, 真
         * answer 晚到被判 "Ignore duplicated SDP", 卡 state=6 永不 CONNECTED
         * (5分钟内 18 次 Connection OK 全是同一残留端口, restart 0 次)。
         * 改为置 g_restart_pending, 由 peer_task 主循环 close+open 全新 agent,
         * 候选槽位干净。重建分支末尾会自己发新 offer, 不依赖本条 hello 存活。 */
        g_active = true;
        g_stopped = false;   /* BYE 后重新进入: 解除停止态, 允许断链重建 */
        /* v1.144: 活跃会话保护。已有 CONNECTED 媒体链路(owner 会话在线)时,
         * 来自其他 WSS 槽位的 hello(新标签/第二台设备)不得杀原会话重建 agent;
         * 返回 1 由 https_server 回 busy, 新页面走 WSS 音频回退并定时重试排队。
         * 同一槽位/owner 失效(-1)/未连通时, 维持原逻辑 close+open 全新 agent。 */
        if (g_connected && sess >= 0 && g_owner_sess >= 0 && sess != g_owner_sess) {
            ESP_LOGI(TAG, "hello from sess=%d ignored (media active on sess=%d)",
                     sess, g_owner_sess);
            return 1;
        }
        g_owner_sess = sess;
        /* v1.84: 先清掉旧 agent 残留 offer, 再放行出站, 保证浏览器拿到的
         * 第一个 offer 必然来自本次 hello 之后新建的 agent(fresh ICE 参数)。 */
        flush_out_q();
        g_sig_ready = true;
        g_restart_pending = true;
        g_conn_attempt_tick = xTaskGetTickCount();   /* v1.114: 新握手开始计时 */
        ESP_LOGI(TAG, "hello -> restart agent (fresh candidates, sess=%d)", sess);
        return 0;
    } else {
        return 0;
    }
    return esp_peer_send_msg(g_peer, &m);
}

/* 兼容旧调用 (HTTP WS / OTA): 无会话槽位 */
int webrtc_bridge_on_signal(const char *type, const char *payload, int size)
{
    return webrtc_bridge_on_signal_ex(type, payload, size, -1);
}

bool webrtc_bridge_active(void) { return g_active; }

bool webrtc_bridge_connected(void) { return g_connected; }

void webrtc_bridge_trigger_offer(void)
{
    if (g_peer) {
        ESP_LOGI(TAG, "trigger new_connection (offer)");
        esp_peer_new_connection(g_peer);
    }
}

/* 打开一个全新的 esp_peer agent。首次启动与断链重建共用, 保证每次都是
 * 干净的候选槽位。cfg 全部为函数内局部(与官方 peer_demo 一致), 不跨重开复用。 */
static int peer_open_new(void)
{
    /* 缓冲配置: data_ch 维持 peer_demo 收窄值(1536 > 一个 MTU), RTP 侧按
     * 官方 peer_ut.c:2607-2613 已验证的中等档放开, 走 PSRAM(空闲约 8MB)。
     * 原先沿用 peer_demo 的 send_pool=1024 / send_queue_num=10 / jitter=1024,
     * 纯音频 48k mono 20ms 90000bps 约 225B/帧, 10 槽仅 200ms 重传窗口;
     * 而 esp_peer_default.h:43-45 明确: RTP 资源不足会禁用 NACK 重传与丢包
     * 报告, 偶发网络尖峰丢帧无法补回 -> 直接听感卡顿。
     * 现 32KB pool / 64 槽 / 16KB jitter 约 1.28s NACK 窗口, 足以覆盖
     * 局域网偶发 500ms 尖峰; cache_timeout 仍为默认 100ms, 不增加正常延迟。 */
    /* 审计修复①(v1.82): agent_recv_timeout 100 -> 500, 对齐官方 doorbell
     * webrtc.c:604。100ms 偏激进, 实测多次 "Detected DTLS connection close
     * ret -30848"(issue#205: agent_recv 读超时映射)误判断链 -> 立即重建。
     * 官方默认超时是给慢速 STUN/TURN 留余量, 500 更稳。 */
    esp_peer_default_cfg_t peer_cfg = {
        .agent_recv_timeout = 500,
        .data_ch_cfg = { .recv_cache_size = 1536, .send_cache_size = 1536 },
        .rtp_cfg = {
            .audio_recv_jitter = { .cache_size = 16 * 1024 },
            .send_pool_size = 32 * 1024,
            .send_queue_num = 64,
            .max_resend_count = 3,
        },
        /* v1.147: 设备侧 STUN binding 保活默认 5 次×6s=30s 无响应即判对端掉线
         * 并重建 agent。2027-01-01 实测 RX 期 115.7s 出现一次 "Peer not response
         * for binding after 30000", 而当时设备仍正常收发 RTP(sent=51/s, 浏览器侧
         * 无异常), 属误判断链。提高到 10 次(60s): 保留真失联兜底, 又避免短时
         * STUN 响应缺失就重建。0xFF 可完全禁用(交给对端 close_notify/浏览器
         * hello 主导重连), 但建议保留兜底。 */
        .alive_binding_retries = 10,
    };
    esp_peer_cfg_t cfg = {
        .audio_dir = ESP_PEER_MEDIA_DIR_SEND_RECV,
        /* v1.93: G711A -> Opus。audio_info.sample_rate 是协商声明的能力值,
         * 与真实采集采样率解耦(官方 doorbell 采集 8k 但 Opus 时设 16000)。
         * 设 48000/ch=2 对齐官方 peer_ut.c:785 已验证配置; SDP 里 Opus 固定
         * 声明 opus/48000/2(RTP 时钟率), 设备实际仍 8k mono 编码, 由 Opus
         * 自描述带宽。RTP ts 按 codec=111 的 48k 时钟算, pts+=20 自洽。 */
        .audio_info = { .codec = ESP_PEER_AUDIO_CODEC_OPUS,
                        .sample_rate = 48000, .channel = 2 },
        .role = ESP_PEER_ROLE_CONTROLLING,
        /* 审计修复①(v1.82): 显式关掉 libpeer 内部自动重连, 对齐官方 doorbell
         * webrtc.c:643。此前零初始化=false(自动重连开), 日志实证多份出现
         * "PEER_DEF: Try to rebuild connection" + 紧跟 state=2, 与我们
         * close+open 及浏览器 hello 三方争抢。重连职责统一收敛到浏览器 hello。 */
        .no_auto_reconnect = true,
        .on_state = peer_state_cb,
        .on_msg = peer_msg_cb,
        .on_audio_data = peer_audio_cb,
        .extra_cfg = &peer_cfg,
        .extra_size = sizeof(peer_cfg),
    };
    ESP_LOGI(TAG, "peer_open_new: before open int=%u psram=%u",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    int ret = esp_peer_open(&cfg, esp_peer_get_default_impl(), &g_peer);
    ESP_LOGI(TAG, "peer_open_new: ret=%d handle=%p int=%u psram=%u", ret, g_peer,
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return ret;
}

/* ---- peer 协议主循环任务 (v1.101: 等价官方 "pc_task", 只跑 main_loop) ---- */
static void peer_task(void *arg)
{
    (void)arg;
    int ret = peer_open_new();
    if (ret != 0 || !g_peer) { vTaskDelete(NULL); return; }
    /* 审计修复②(v1.82): 去掉上电主动 offer。官方上电不发 offer, 等浏览器
     * hello(等价 ACCEPT_CALL)才建连。此前上电 4s 就把 offer 塞进队列,
     * 会话 27s 才认证, 陈旧 offer 先被推给浏览器导致首轮协商错乱。
     * 现在唯一 offer 触发源 = 浏览器 hello -> g_restart_pending -> 重建 -> offer。 */
    uint32_t loops = 0;
    TickType_t dbg_tick = xTaskGetTickCount();

    while (1) {
        if (g_ota_quiet) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        esp_peer_main_loop(g_peer);
        /* v1.101 诊断: 实测 main_loop 循环频率(旧版把发送挂在它后面, 被拖到 ~18 帧/s) */
        loops++;
        TickType_t now = xTaskGetTickCount();
        if ((now - dbg_tick) >= pdMS_TO_TICKS(1000)) {
            ESP_LOGI(TAG, "[diag] peer_loop=%u/s", loops);
            loops = 0;
            dbg_tick = now;
        }

        /* v1.114 连接看门狗 —— 根治"假连接卡死, 必须重启设备"疑难症。
         * 触发条件(全部满足才动, 绝不误伤正常连接):
         *   1) g_active   : 浏览器在会话中(收到过 answer/candidate/hello)
         *   2) !g_stopped : 用户没主动 BYE 停止
         *   3) !g_connected: 没连上(CONNECTED 回调没来)
         *   4) g_conn_attempt_tick != 0 : 有正在进行的连接尝试(hello/断链已置起点)
         *   5) 超过 12s 仍未连上
         * 满足则清 g_conn_attempt_tick=0 并置重建标志, 复用下方 v1.80 的
         * close+open 全新 agent 路径重新发 offer, 让前端重新握手。重建分支末尾
         * 会重设计时起点, 若再次卡住则 12s 后再试 —— 形成自愈循环, 无需重启。
         * 正常握手 <3s 即 CONNECTED(回调里清零 tick), 绝不会触发此看门狗。
         * 前端主动 BYE 时 g_stopped=1 + tick=0, 也不会触发(不打扰已停止会话)。 */
        if (g_active && !g_stopped && !g_connected && g_conn_attempt_tick != 0 &&
            (now - g_conn_attempt_tick) >= pdMS_TO_TICKS(12000)) {
            ESP_LOGW(TAG, "[diag] WATCHDOG: no CONNECTED for 12s (active=%d stopped=%d) -> force agent restart",
                     (int)g_active, (int)g_stopped);
            g_conn_attempt_tick = 0;
            g_restart_pending = true;
        }

        /* v1.80: 断链后彻底重建 agent(close+open)。必须在 main_loop 返回后
         * 执行 —— peer_state_cb 在 main_loop 栈内置 g_restart_pending,
         * 此处已回到本任务栈, close/free g_peer 才安全。
         * 顺序: 清旧句柄 -> close(内部 free wrapper) -> 稍等释放 UDP/DTLS 资源
         * -> open 全新 agent -> 置 offer_pending 让浏览器重连。 */
        if (g_restart_pending) {
            g_restart_pending = false;
            g_connected = false;
            /* v1.101: 与 opus_send_task 的 esp_peer_send_audio 互斥, 防 use-after-free */
            if (g_peer_mtx) xSemaphoreTake(g_peer_mtx, portMAX_DELAY);
            esp_peer_handle_t old = g_peer;
            g_peer = NULL;                 /* 先摘句柄: 断链期间信号/音频回调不再触碰 */
            g_offer_pending = false;       /* 丢弃旧的 offer 请求, 重建后统一重发 */
            flush_out_q();                 /* 审计②: 清空旧 agent 残留的陈旧 offer/candidate */
            flush_opus_q();                /* v1.95: 丢弃旧 agent 残留 Opus 帧, 不送给新 agent */
            if (g_peer_mtx) xSemaphoreGive(g_peer_mtx);
            vTaskDelay(pdMS_TO_TICKS(100));
            if (old) esp_peer_close(old);  /* 内部 free(peer_wrapper_t), 句柄失效 */
            ESP_LOGI(TAG, "agent closed, reopening fresh one...");
            vTaskDelay(pdMS_TO_TICKS(200));/* 让旧 socket / 端口彻底释放 */
            int rr = peer_open_new();
            if (rr == 0 && g_peer) {
                /* v1.84: 只有本次 WSS 会话已 hello 才自动发 offer。
                 * 无 hello(浏览器未就绪/会话已换)时只重建、不产 offer, 等 hello 再发,
                 * 避免在队列里留下会被下一个浏览器误用的陈旧 offer。 */
                g_offer_pending = g_sig_ready;
                ESP_LOGI(TAG, "agent reopened OK, offer=%d (sig_ready=%d)",
                         (int)g_offer_pending, (int)g_sig_ready);
            } else {
                ESP_LOGE(TAG, "agent reopen FAILED ret=%d", rr);
            }
            /* v1.114: 重建后重设计时起点, 给新一轮握手 12s 窗口。
             * 仅会话仍活跃且未连上时才计时; 若此刻恰好已 CONNECTED 则 tick 保持 0。 */
            if (g_active && !g_stopped && !g_connected)
                g_conn_attempt_tick = xTaskGetTickCount();
            loops = 0;
            dbg_tick = xTaskGetTickCount();
            continue;
        }

        if (g_offer_pending) {
            g_offer_pending = false;
            vTaskDelay(pdMS_TO_TICKS(200));
            if (g_peer) esp_peer_new_connection(g_peer);
        }
        vTaskDelay(pdMS_TO_TICKS(10));   /* 官方 pc_task: media_lib_thread_sleep(10) */
    }
}

int webrtc_bridge_init(void)
{
    if (g_peer) return 0;   /* 已初始化 */
    if (!g_out_q) g_out_q = xQueueCreate(16, sizeof(char *));
    if (!g_out_q) return -1;
    if (opus_init() != 0) return -2;
    /* v1.101: g_peer 跨任务互斥(opus_send_task 发送 vs peer_task close/open) */
    if (!g_peer_mtx) g_peer_mtx = xSemaphoreCreateMutex();
    if (!g_peer_mtx) return -7;
    /* v1.94: Opus 编码专用队列 + 高栈任务 (audio_rx 4KB 栈装不下 Opus 编码器) */
    /* 48kHz 单帧 1920B, 16 帧 = 30KB: 放 PSRAM, 不挤占内部 RAM */
    if (!g_mic_enc_q) g_mic_enc_q = xQueueCreateWithCaps(MIC_ENC_Q_DEPTH, sizeof(mic_enc_frame_t), MALLOC_CAP_SPIRAM);
    if (!g_mic_enc_q) g_mic_enc_q = xQueueCreate(8, sizeof(mic_enc_frame_t));
    if (!g_mic_enc_q) return -3;
    /* v1.95: 编码帧 -> 发送队列; v1.101: 由独立 opus_send_task 消费(等价官方 pc_send) */
    if (!g_opus_q) g_opus_q = xQueueCreate(OPUS_TX_Q_DEPTH, sizeof(opus_tx_frame_t));
    if (!g_opus_q) return -4;

    /* v1.100 根因修复: Opus 编码任务 40KB 栈必须放 PSRAM(官方做法)。
     * v1.98/v1.99 抓包铁证: xTaskCreatePinnedToCore 从内部 RAM 分配 40KB,
     * 不论提前到 int=90679 还是原顺序 int=68303, 均返回 -1
     * (errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY) —— 内部 RAM 只剩 ~90KB 且被
     * WiFi/DMA/TLS 缓冲切碎, 凑不出连续 40KB 块; 调顺序治不了。
     * 官方依据:
     *  - esp-webrtc-solution/solutions/openai_demo/main/main.c:
     *      aenc_0(OPUS 编码) schedule_cfg->stack_size = 40*1024 (prio10, core1),
     *      capture_scheduler() 对全部音频线程置 stack_in_ext = true -> 栈放 PSRAM
     *  - ESP-IDF idf_additions.c xTaskCreatePinnedToCoreWithCaps():
     *      pxStack = heap_caps_malloc(usStackDepth * sizeof(StackType_t), uxMemoryCaps),
     *      随后 xTaskCreateStaticPinnedToCore(TCB 仍在内部 RAM)
     *  - xtensa portmacro.h: #define portSTACK_TYPE uint8_t -> StackType_t=1 字节,
     *      因此 usStackDepth 单位就是字节(40*1024 = 40KB, 无 x4 歧义)
     *  - heap_idf.c xPortcheckValidStackMem(): CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y
     *      时允许 byte-accessible 外部内存作栈, 断言可通过
     *  - 实际编译产物 .pio/build/esp32s3_n16r8/config/sdkconfig.h 已确认该配置=1
     *      (CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY 即其别名) */
    BaseType_t r_enc = xTaskCreatePinnedToCoreWithCaps(mic_enc_task, "webrtc_enc", 40 * 1024,
                                                      NULL, 5, NULL, 1, MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "[diag] task webrtc_enc create ret=%d int=%u psram=%u (pdPASS=1)",
             (int)r_enc, heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (r_enc != pdPASS) {
        /* v1.99: 创建失败必须让 init 失败, 不再静默返回 0 骗过调用方 */
        ESP_LOGE(TAG, "[diag] ENC TASK CREATE FAILED ret=%d -> no audio possible", (int)r_enc);
        return -5;
    }

    ESP_LOGI(TAG, "mem before cert: int=%u psram=%u",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    ESP_LOGI(TAG, "pre-generating DTLS cert...");
    esp_peer_pre_generate_cert();
    ESP_LOGI(TAG, "cert ready: int=%u psram=%u",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* v1.96 根因修复(官方源码实证): 乐鑫 esp_audio_codec/README.md
     *  - 第309行: "to support all encoders the running on stack size should about 40k"
     *  - 第330行: "the task running the decoder should have stack size of about 20K"
     *  - 官方 test_apps/audio_codec_test.c:591 编码链任务用 40*1024, :217 解码用 20*1024
     *  - GitHub 官方 esp-libopus: "Encoding and Decoding heavily utilize Stack via
     *    alloca. It is recommended to have at least 30kB of Stack reserved"
     * v1.93/94/95 连崩三次(4KB栈溢出 -> 10KB LoadProhibited -> 10KB InstrFetchProhibited),
     * 崩溃现场寄存器全是 16bit PCM 补码样本, 是 opus_encode 内部 alloca 吃栈
     * 溢出覆盖返回地址。10KB 远不够, 提到官方要求的 40KB。
     * peer_task 承载 esp_peer_main_loop + on_audio_data(Opus解码) + DTLS 握手,
     * 一并从 10KB 提到 20KB(官方解码要求)。内部 RAM 空闲约 72KB, 净增 40KB 后
     * 剩约 32KB, 静态占用 22%, 空间充足。栈放 PSRAM 见 v1.100 注释。 */
    /* v1.100: enc 栈已移入 PSRAM, 内部 RAM 只放 peer_task 20KB, 充裕。
     * 失败同样让 init 显式失败。 */
    BaseType_t r_peer = xTaskCreatePSRAM(peer_task, "webrtc_peer", 20 * 1024, NULL, 5, NULL);
    ESP_LOGI(TAG, "[diag] task webrtc_peer create ret=%d int=%u psram=%u",
             (int)r_peer, heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (r_peer != pdPASS) {
        ESP_LOGE(TAG, "[diag] PEER TASK CREATE FAILED ret=%d", (int)r_peer);
        return -6;
    }
    /* v1.101: 独立发送任务(等价官方 "pc_send", scheduler stack=4KB)。官方在
     * CONNECTED 时创建; 这里 init 创建, 内部 g_connected=false 时不发送, 等价。
     * 用 8KB 内部 RAM 给 esp_peer_send_audio 内部 SRTP 加密留余量。 */
    BaseType_t r_send = xTaskCreatePinnedPSRAM(opus_send_task, "webrtc_send",
                                               8 * 1024, NULL, 5, NULL, 1);
    ESP_LOGI(TAG, "[diag] task webrtc_send create ret=%d int=%u psram=%u",
             (int)r_send, heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (r_send != pdPASS) {
        ESP_LOGE(TAG, "[diag] SEND TASK CREATE FAILED ret=%d", (int)r_send);
        return -8;
    }
    /* 审计②(v1.82): 不再上电主动置 offer_pending。等浏览器 hello 驱动建连。 */
    ESP_LOGI(TAG, "WebRTC bridge started: int=%u psram=%u",
             heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

#endif /* UVK5_WEBRTC */
