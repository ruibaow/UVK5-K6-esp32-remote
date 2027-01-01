#include "https_server.h"
#include "tls_cert.h"          // 自签证书 (tools/gen_cert.py 生成, 勿手改)
#include "app_core.h"          // [WebRTC] webrtc_app_init 声明所在头
#include "web_server.h"        // [v1.140] ws_has_clients(): 断链清键前检查 HTTP WS
#include "radio_driver.h"      // WSS 断链清电台卡键
#include "task_psram.h"
#ifdef UVK5_WEBRTC
#include "webrtc_bridge.h"     // [WebRTC] 信令桥接
#endif

#include <WiFi.h>
#include <lwip/sockets.h>
#include <esp_heap_caps.h>
#include <fcntl.h>
#include <errno.h>
#include <strings.h>
#include <ArduinoJson.h>

#include <mbedtls/ssl.h>
#include <mbedtls/error.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/pk.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/sha1.h>
#include <mbedtls/base64.h>

// RSA-2048 私钥运算(mbedTLS mpi 模幂)需约 40KB 连续内部 RAM, 两条连接同时做到
// SERVER_KEY_EXCHANGE 时会 -0x4300 "private key operation failed". 用互斥锁把
// 握手串行化: 一次只推进一条连接的握手, 数据传输阶段(serve_conn/ws_session)
// 不持锁, 故已建立的 WSS 不受影响。
static SemaphoreHandle_t s_hs_lock = nullptr;

#include "generated/web_assets.h"
#include "app_core.h"
#include "wifi_portal.h"

// ======================= 全局 TLS 上下文 =======================
static mbedtls_entropy_context  s_entropy;
static mbedtls_ctr_drbg_context s_ctr_drbg;
static mbedtls_x509_crt         s_cert;
static mbedtls_pk_context       s_key;
static mbedtls_ssl_config       s_conf;
static bool                     s_inited = false;
static volatile int             s_active = 0;
static volatile bool            s_ota_paused = false; // [v1.120] OTA 期间暂停 TLS 监听与 WSS 广播
static uint32_t                 s_last_close = 0;   // 上一条 TLS 连接关闭时刻 (碎片静置用)
// TLS 保留区 = 开机一次性保险 (连接到来时释放, 不再空闲重锚 —— 实测关连后自然
// 大块仅 51188, 放不回 51200; 阶梯降级总有能放下的)。真正维持大块的是
// "spawn 归还 WS 池" 循环: 待机 42996 -> 归还池 9200 -> 51188 供握手
#define ARENA_TRY_1 47104
#define ARENA_TRY_2 46080
#define ARENA_TRY_3 45056
#define ARENA_TRY_4 44032
// (44032 仍不行则放弃保留区: spawn 门限已按 ssl-only 校准, 降级不卡死)
static uint8_t                 *s_tls_arena = nullptr; // TLS 握手保留区 (见 https_tls_arena_hold)
static volatile bool            s_ws_release = false; // 要求 ws_session 主动退出 (让位排队连接)
static volatile uint32_t        s_ws_last_tr = 0;   // WSS 最近一次收/发时刻
static uint32_t                 s_last_kick  = 0;   // 上次踢 WSS 时刻 (防两页互踢)
// WS 缓冲: 多客户端共存时每个 WSS 会话独立分配 (避免互踢/共享环形槽踩踏)。
// S3 栈与缓冲均走 PSRAM, 内部 RAM 全留给 mbedTLS/lwIP。
#ifdef UVK5_S3
#define MAX_WS_CLI 3
#define WS_MEM_ALLOC(sz) ps_malloc(sz)
#else
#define MAX_WS_CLI 1
#define WS_MEM_ALLOC(sz) malloc(sz)
#endif
// 连接任务静态栈: 开机从整块预分配, 不再于 spawn 时从大块切 10K —— 大块完整
// 留给 ssl_setup, 握手后残留 ~9.5K (ECDH 表 T-guard 另有专洞, 不受咬噬)
// [v1.140] get_state 命令实测触发 "A stack overflow in task https_c":
// ws_handle_text(StaticJsonDocument<1024>) -> app_on_ws_text(1024) ->
// app_broadcast_state(1536) 三层栈上 JSON 文档叠加 mbedTLS 握手/调用帧 > 12288B,
// 每收到 webui 的 auth_ok 后 get_state 就重启一次 (= WebUI 极卡/屏幕数秒刷新/
// 音频一小股即断的真因)。S3 栈在 PSRAM, 扩到 24576B 不占内部 RAM; 非 S3 保持原值。
#ifdef UVK5_S3
#define CONN_STK_SZ 24576
#else
#define CONN_STK_SZ 12288
#endif
// 连接任务静态栈/TCB: 由开机堆预分配, 全程复用, 不在连接到来时动态切 12KB。
#ifdef UVK5_S3
// S3: [v1.126] TLS 栈放 PSRAM (xTaskCreatePinnedToCoreWithCaps), 由 sdkconfig
// CONFIG_SPIRAM_XIP_FROM_PSRAM=y 保证 OTA Flash 擦写期间 cache 不禁用、PSRAM
// 可访问 (见 spi_flash_os_func_app.c: spi1_start/end 的 OP_TYPE_MMAP_LOCK 路径)。
// 本板 flash 0x1c7018 不在 IDF auto-suspend 白名单, 故不能开 AUTO_SUSPEND。
// CSS/JS 内联单页需 HTML + WSS + 浏览器并发短连接(如 WebRTC 诊断/favicon),
// 上限设 3, 避免普通短连接把 WSS 控制面挤掉。
static const int MAX_TLS_CONNS = 3;
#else
// ECDH 表保险块 (实测表尺寸 ≤4852): spawn 时从大块先切 5600 出来占位,
// state=4 释放 -> 表必落入这个新鲜专洞, 与 WiFi/lwIP 碎片窗口彻底隔离
#define T_GUARD_SZ 5600
static uint8_t                 *s_tg = nullptr;
static void                     https_spawn_prep(); // 归还池 + 预留 T-guard (定义在池函数旁)
static const int                MAX_TLS_CONNS = 1;   // 单静态栈: 1 条 TLS 连接 (排队机制伺候第二条)
static StackType_t             *s_conn_stk = nullptr;
static StaticTask_t            *s_conn_tcb = nullptr;
// 静态任务 = 堆预分配的栈+TCB (非 BSS): 早期试过 BSS 大栈会挤碎 DRAM 连续块;
// 现方案开机整块期切 10K+TCB, 归任务生命周期常驻复用 (FreeRTOS 静态任务删除不回收)
#endif // !UVK5_S3

// ======================= 非阻塞 bio =======================
// 握手期收发日志开关 (conn 任务在握手前后置位; 排查 -0x7D00 用)
static volatile bool s_bio_log = false;
static int s_curr_fd = -1;   // 当前 SSL 连接的 fd (mbedTLS 3.x 移除了 ssl->p_bio, 诊断用)
static uint32_t s_egT = 0; static int s_egN = 0;   // send EAGAIN 打点节流 (诊断 SKE 卡死)
static int s_wtN = 0;                              // 本连接写超时次数 (风暴自愈分级)
static int s_pend_n = 0;                           // 排队数 (提前声明: conn 任务收尾要用)
static uint32_t s_last_heal = 0;                   // 最近风暴自愈时刻 (重关联后数据通路 ~3s 未稳)
static uint32_t s_okT = 0; static uint32_t s_okB = 0; // serve 期发送进度 (诊断写方向死)

// 排队连接 ClientHello 暂存: 排队等待时其 rx 数据滞留 lwIP rcv pbuf, 占住空闲
// 大块 ~5.7K -> span 永远到不了 spawn 门槛 (实测卡 32756-34804 < 37000) ->
// 排队升级必死锁。排队时读出暂存 (pbuf 即刻归还), spawn 后经 bio_recv 回放。
static uint8_t  s_stg_buf[1024];
static uint16_t s_stg_n = 0, s_stg_off = 0;

static int bio_recv(void *ctx, unsigned char *buf, size_t len) {
    if (s_stg_off < s_stg_n) {                 // 1) 优先回放排队时暂存的字节
        size_t c = s_stg_n - s_stg_off;
        if (c > len) c = len;
        memcpy(buf, s_stg_buf + s_stg_off, c);
        s_stg_off = (uint16_t)(s_stg_off + c);
        if (s_stg_off >= s_stg_n) { s_stg_n = s_stg_off = 0; }  // 放完回归正常
        if (s_bio_log) {
            char hex[30] = {0};
            int h = c > 8 ? 8 : (int)c;
            for (int i = 0; i < h; i++) sprintf(hex + i * 3, "%02X ", buf[i]);
            Serial.printf("[bio] recv(暂存) n=%u [%s]\n", (unsigned)c, hex);
        }
        return (int)c;
    }
    int fd = (int)(intptr_t)ctx;
    int n = (int)recv(fd, buf, len, 0);
    if (n < 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) return MBEDTLS_ERR_SSL_WANT_READ;
        if (errno == EINTR) return 0;
        Serial.printf("[bio] recv硬错误 errno=%d fd=%d\n", errno, fd);
        return MBEDTLS_ERR_NET_RECV_FAILED;
    }
    if (n == 0) return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;
    if (s_bio_log) {
        char hex[30] = {0};
        int h = n > 8 ? 8 : n;
        for (int i = 0; i < h; i++) sprintf(hex + i * 3, "%02X ", buf[i]);
        Serial.printf("[bio] recv n=%d [%s]\n", n, hex);
    }
    return n;
}

static int bio_send(void *ctx, const unsigned char *buf, size_t len) {
    int fd = (int)(intptr_t)ctx;
    int n = (int)send(fd, buf, len, 0);
    if (n < 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            s_egN++;                          // 诊断: 全程计数 (含非握手期)
            if (s_egN <= 5 || millis() - s_egT > 2000) {
                s_egT = millis();
                Serial.printf("[bio] send EAGAIN len=%u (第%d次)\n", (unsigned)len, s_egN);
            }
            return MBEDTLS_ERR_SSL_WANT_WRITE;
        }
        if (errno == EINTR) return 0;
        Serial.printf("[bio] send硬错误 errno=%d fd=%d\n", errno, fd);
        return MBEDTLS_ERR_NET_SEND_FAILED;
    }
    s_okB += n;
    if (s_bio_log) Serial.printf("[bio] send n=%d\n", n);
    else if (millis() - s_okT > 2000) {       // serve 期: 每 2s 报一次发送进度
        s_okT = millis();
        Serial.printf("[bio] send成功 累计%uB (EAGAIN %d次)\n", s_okB, s_egN);
    }
    return n;
}

// 写完 len 字节 (带 WANT_* 重试, 5 秒预算)
static bool ssl_write_all(mbedtls_ssl_context *ssl, const uint8_t *p, size_t len) {
    size_t off = 0;
    uint32_t t0 = millis();
    while (off < len) {
        int w = mbedtls_ssl_write(ssl, p + off, len - off);
        if (w > 0) { off += w; continue; }
        if (w == MBEDTLS_ERR_SSL_WANT_WRITE || w == MBEDTLS_ERR_SSL_WANT_READ) {
            if (millis() - t0 > 5000) {
                int fd = s_curr_fd;
                int sb = 0; socklen_t sl = sizeof(sb);
                int sberr = getsockopt(fd, SOL_SOCKET, SO_SNDBUF, (void *)&sb, &sl) < 0 ? errno : -1;
                int probe = send(fd, "X", 1, MSG_DONTWAIT);
                int perr = errno;
                uint8_t *pb = (uint8_t *)malloc(17000);   // 勿用 BSS 静态缓冲 (吃 17K DRAM!)
                int p1460 = -999, p16k = -999, perr2 = 0, perr3 = 0;
                if (pb) {
                    memset(pb, 'P', 17000);
                    p1460 = send(fd, pb, 1460, MSG_DONTWAIT);
                    perr2 = errno;
                    p16k  = send(fd, pb, 16413, MSG_DONTWAIT);
                    perr3 = errno;
                    free(pb);
                }
                Serial.printf("[https] 写超时 len=%u off=%u %ums rc=-0x%04x "
                              "sndbuf=%d/%d probe1=%d/%d p1460=%d/%d p16k=%d/%d "
                              "wifi=%d rssi=%d egN=%d okB=%u\n",
                              (unsigned)len, (unsigned)off, (unsigned)(millis() - t0), w,
                              sb, sberr, probe, perr, p1460, perr2, p16k, perr3,
                              (int)WiFi.status(), WiFi.RSSI(),
                              s_egN, s_okB);
                // 风暴自愈: 连续第 2 次写超时 (5s/10s 无一字节进展) 且 EAGAIN 风暴
                // -> WiFi 数据通路正走向整体假死 (status 谎报 3, 后续 SYN 全丢)
                // -> 强制重关联。单次超时可自愈的慢连接 (实测有) 不触发。
                s_wtN++;
                if (s_wtN >= 2 && s_egN > 1000 && millis() - s_last_heal > 20000) {
                    s_last_heal = millis();
                    Serial.println("[https] 风暴自愈: WiFi.reconnect()");
                    WiFi.reconnect();
                }
                return false;
            }
            vTaskDelay(1);
            continue;
        }
        Serial.printf("[https] 写失败 len=%u off=%u rc=-0x%04x errno=%d\n",
                      (unsigned)len, (unsigned)off, w, errno);
        return false;
    }
    return true;
}

// ======================= WebSocket 客户端 (单个) =======================
#define WSQ_SLOTS    4
#define WSQ_SLOT_SZ  2048            // [审计修复] 覆盖 1921B(1+1920) 48k WSS 备用音频帧 + 1.6KB 屏幕帧 + SDP 信令
// [v1.135] 入站缓冲放大到与帧上限一致: 原 1200B 但解析器允许 plen<=4096,
// 大帧(长 JSON/SDP)永远收不全 -> 连接卡死; 且对齐到 1200 时 fs[fslen]=0 越界 1 字节。
#define WS_FB_SZ     4352            // 入站累积 (覆盖 4~8B 头 + 4096B 载荷)
#define WS_FS_SZ     4096            // 分片暂存 (尾字节保留给 NUL)
#define TLS_WS_ID    9001            // 避开 AsyncWebSocket 的小 id

struct WsCli {
    volatile bool active;
    volatile bool authed;
    volatile bool release;            // 本会话应退出 (OTA/空闲让位)
    SemaphoreHandle_t mux;
    uint8_t *qbuf;                    // WSQ_SLOTS * WSQ_SLOT_SZ 连续内存
    uint8_t *tx;                      // 锁外发送拷出缓冲 (防并发覆盖环形槽)
    uint8_t *fb;                      // 入站原始字节累积 WS_FB_SZ
    uint8_t *fs;                      // 分片暂存 WS_FS_SZ
    uint16_t qlen[WSQ_SLOTS];
    uint8_t  qop[WSQ_SLOTS];
    uint8_t qh, qt, qc;
};
// 多 WSS 客户端共存: 手机/电脑同时打开 WebUI 不再互相踢掉控制面。
// 实测单会话独占时, 另一设备每 ~3s 重连就会把正在操作的页面踢掉, 3s 重连
// 窗口内按键全丢 ("按了没动作")。所有会话独立队列/缓冲, 广播发给全部已认证客户端,
// 任一客户端的 send_key 都直接生效。
static WsCli s_ws[MAX_WS_CLI] = {};

// 出站入队: 广播给所有已认证客户端, 队列满丢最旧 (音频语义)
// skip_slot>=0 时跳过该槽位 (v1.144: WebRTC 归属会话已走 RTP, 不再灌 WSS 音频)
static void ws_enqueue_ex(const uint8_t *data, size_t len, uint8_t op, int skip_slot) {
    if (s_ota_paused || len > WSQ_SLOT_SZ) return;
    for (int i = 0; i < MAX_WS_CLI; i++) {
        if (i == skip_slot) continue;
        WsCli &c = s_ws[i];
        if (!c.active || !c.authed || !c.qbuf || !c.mux) continue;
        if (xSemaphoreTake(c.mux, 0) != pdTRUE) continue;
        if (c.qc == WSQ_SLOTS) { c.qh = (uint8_t)((c.qh + 1) % WSQ_SLOTS); c.qc--; }
        memcpy(c.qbuf + (size_t)c.qt * WSQ_SLOT_SZ, data, len);
        c.qlen[c.qt] = (uint16_t)len;
        c.qop[c.qt]  = op;
        c.qt = (uint8_t)((c.qt + 1) % WSQ_SLOTS);
        c.qc++;
        xSemaphoreGive(c.mux);
    }
}

static void ws_enqueue(const uint8_t *data, size_t len, uint8_t op) {
    ws_enqueue_ex(data, len, op, -1);
}

void tls_ws_send_text_all(const char *json) {
    if (!json) return;
    ws_enqueue((const uint8_t *)json, strlen(json), 0x1);
}

void tls_ws_send_bin_all(const uint8_t *data, size_t len) {
    if (!data || !len) return;
    ws_enqueue(data, len, 0x2);
}

/* v1.144: WSS 音频帧专用广播 —— WebRTC 已连上时跳过归属会话(它走 RTP),
 * 只发给其它在线页面(新标签/第二设备)做音频回退, 避免把 50 帧/s PCM 再塞给
 * 正在听 WebRTC 的页面挤占其屏帧/按键队列。 */
void tls_ws_send_audio_all(const uint8_t *data, size_t len) {
    if (!data || !len) return;
    int skip = -1;
#ifdef UVK5_WEBRTC
    if (webrtc_bridge_connected()) skip = webrtc_bridge_owner_session();
#endif
    ws_enqueue_ex(data, len, 0x2, skip);
}

/* v1.144: 是否存在需要 WSS 音频回退的已认证会话(非 WebRTC 归属) */
bool tls_ws_has_audio_client(void) {
    int skip = -1;
#ifdef UVK5_WEBRTC
    if (webrtc_bridge_connected()) skip = webrtc_bridge_owner_session();
#endif
    for (int i = 0; i < MAX_WS_CLI; i++) {
        if (i == skip) continue;
        if (s_ws[i].active && s_ws[i].authed) return true;
    }
    return false;
}

bool tls_ws_has_clients() {
    for (int i = 0; i < MAX_WS_CLI; i++)
        if (s_ws[i].active) return true;
    return false;
}

// 服务器帧: 未掩码, opcode|FIN
static bool ws_send_frame(mbedtls_ssl_context *ssl, uint8_t op, const uint8_t *p, size_t len) {
    uint8_t hdr[4];
    size_t hl;
    if (len < 126) {
        hdr[0] = (uint8_t)(0x80 | op); hdr[1] = (uint8_t)len; hl = 2;
    } else if (len < 65536) {
        hdr[0] = (uint8_t)(0x80 | op); hdr[1] = 126;
        hdr[2] = (uint8_t)(len >> 8);  hdr[3] = (uint8_t)(len & 0xFF); hl = 4;
    } else {
        return false;                  // 超大帧不发
    }
    if (!ssl_write_all(ssl, hdr, hl)) return false;
    if (len && p && !ssl_write_all(ssl, p, len)) return false;
    return true;
}

// 文本消息分发 (与 web_server.cpp handle_ws_text 逻辑一致)
// 【关键修复】msg 必须声明为 const char*: ArduinoJson 对 char* 输入会"原地解码",
// 把 JSON 字符串值的结束引号替换成 '\\0' 破坏缓冲。本函数在 deserializeJson 之后
// 还要把同一个缓冲交给 app_on_ws_text 再解析一次; 若用 char*, 第二次必然解析失败
// (IncompleteInput) 被静默 return -> 表现就是 "[wss] CMD t=set_ptt authed=1" 有,
// 但 [ptt] CMD / [ptt] TX 全无, HTTPS 按键电台无反应, 而 HTTP (const char*) 正常。
static void ws_handle_text(mbedtls_ssl_context *ssl, WsCli *cli, const char *msg) {
    // [WebRTC] answer SDP 约 603~632 字节, JSON 包装后 ~700B, 512 装不下会
    // deserializeJson 返回 NoMemory 而静默丢弃 -> esp_peer 永远收不到 answer。
    // 加大到 1024 覆盖 SDP; 静态分配在 conn 任务栈(12288)内, +512B 安全。
    StaticJsonDocument<1024> doc;
    if (deserializeJson(doc, msg)) {
        Serial.println("[wss] JSON 解析失败(超长? SDP 需 doc>=1024)");
        return;
    }
    const char *t = doc["t"];

    static const char PONG[] = "{\"t\":\"pong\"}";
    static const char AOK[]  = "{\"t\":\"auth_ok\"}";
    static const char AF[]   = "{\"t\":\"err\",\"msg\":\"auth_fail\"}";

    if (t && strcmp(t, "ping") == 0) {
        ws_send_frame(ssl, 0x1, (const uint8_t *)PONG, strlen(PONG));
        return;
    }
    if (t && strcmp(t, "auth") == 0) {
        const char *token = doc["token"] | "";
        if (strcmp(token, wifiPortal.get_token().c_str()) == 0) {
            cli->authed = true;
            ws_send_frame(ssl, 0x1, (const uint8_t *)AOK, strlen(AOK));
            app_broadcast_state();
            Serial.println("[wss] 认证通过");
        } else {
            ws_send_frame(ssl, 0x1, (const uint8_t *)AF, strlen(AF));
            ws_send_frame(ssl, 0x8, nullptr, 0);
            Serial.println("[wss] 认证失败");
        }
        return;
    }
    if (!cli->authed) {
        // 会话被刷新/接管重置后, 前端 authed 标志可能仍为 true。若静默丢弃命令,
        // 表现为"刷新后按键经常无反应"。明确回执让前端用本地 token 自动重新认证。
        static const char REQAUTH[] = "{\"t\":\"auth_required\"}";
        ws_send_frame(ssl, 0x1, (const uint8_t *)REQAUTH, strlen(REQAUTH));
        return;
    }
    // v1.89 诊断回传: WebUI 把 RX/TX 诊断行经本 WSS 送来, 直接打串口。
    // 独立消息类型, 不进 webrtc_bridge_on_signal, 不影响 ICE/DTLS/音频链路。
    if (t && strcmp(t, "wr_diag") == 0) {
        const char *v = doc["v"] | "";
        Serial.printf("[wrdiag] %s\n", v);
        return;
    }

    Serial.printf("[wss] CMD t=%s authed=%d\n", t ? t : "(null)", (int)cli->authed);

#ifdef UVK5_WEBRTC
    // [WebRTC 信令并入 WSS] 浏览器把 offer/answer/candidate/hello/bye 作为
    // {"t":"wr_signal","type":...,"sdp"/"candidate":...} 从这条 WSS 长连接送来。
    // 设备强制单 TLS 连接, 信令若走 HTTPS 短连接会踢掉本 WSS(实测按键/屏幕丢失根因)。
    // 这里直接把 payload 转交通道无关的 webrtc_bridge_on_signal(), esp_peer 与音频栈不动。
    if (t && strcmp(t, "wr_signal") == 0) {
        const char *type = doc["type"] | "";
        int sess = (int)(cli - s_ws);   /* v1.144: 当前 WSS 会话槽位, 用于媒体归属判断 */
        if (strcmp(type, "answer") == 0 || strcmp(type, "offer") == 0) {
            const char *sdp = doc["sdp"] | "";
            webrtc_bridge_on_signal_ex(type, sdp, strlen(sdp), sess);
        } else if (strcmp(type, "candidate") == 0) {
            const char *cand = doc["candidate"] | "";
            webrtc_bridge_on_signal_ex(type, cand, strlen(cand), sess);
        } else if (strcmp(type, "hello") == 0) {
            const char *sid = doc["sid"] | "";
            int r = webrtc_bridge_on_signal_ex(type, sid, strlen(sid), sess);
            /* v1.144: 已有活跃媒体在播放原会话 -> 不杀原会话, 回 busy 让新页面
             * 走 WSS 音频回退并定时重试 hello 排队接管 */
            if (r > 0) {
                static const char BUSY[] = "{\"t\":\"wr_sig\",\"type\":\"busy\"}";
                ws_send_frame(ssl, 0x1, (const uint8_t *)BUSY, sizeof(BUSY) - 1);
            }
        } else if (strcmp(type, "bye") == 0) {
            webrtc_bridge_on_signal_ex(type, NULL, 0, sess);
        }
        return;
    }
#endif

    app_on_ws_text(msg, TLS_WS_ID);
}

// WS 主循环: 出站队列排空 + 入站帧解析 (多客户端共存, 每会话独立缓冲)
static void ws_session(mbedtls_ssl_context *ssl) {
    int slot = -1;
    for (int i = 0; i < MAX_WS_CLI; i++) {
        if (!s_ws[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        Serial.println("[wss] 客户端槽已满, 拒绝新会话");
        ws_send_frame(ssl, 0x8, nullptr, 0);
        return;
    }
    WsCli &cli = s_ws[slot];
    cli.qbuf = (uint8_t *)WS_MEM_ALLOC(WSQ_SLOTS * WSQ_SLOT_SZ);
    cli.tx   = (uint8_t *)WS_MEM_ALLOC(WSQ_SLOT_SZ);
    cli.fb   = (uint8_t *)WS_MEM_ALLOC(WS_FB_SZ);
    cli.fs   = (uint8_t *)WS_MEM_ALLOC(WS_FS_SZ);
    cli.mux  = xSemaphoreCreateMutex();
    if (!cli.qbuf || !cli.tx || !cli.fb || !cli.fs || !cli.mux) {
        Serial.println("[wss] 会话缓冲分配失败, 拒绝");
        if (cli.mux) { vSemaphoreDelete(cli.mux); cli.mux = nullptr; }
        free(cli.qbuf); free(cli.tx); free(cli.fb); free(cli.fs);
        cli.qbuf = cli.tx = cli.fb = cli.fs = nullptr;
        return;
    }
    cli.qh = cli.qt = cli.qc = 0;
    cli.authed = false;
    cli.release = false;
    cli.active = true;
    s_ws_last_tr = millis();

#ifdef UVK5_WEBRTC
    webrtc_bridge_on_ws_open();
#endif

    static const char HELLO[] = "{\"t\":\"hello\",\"s\":\"uvk5\"}";
    ws_send_frame(ssl, 0x1, (const uint8_t *)HELLO, strlen(HELLO));
    Serial.printf("[wss] 会话开始 (slot=%d)\n", slot);

    uint8_t *fb = cli.fb;                       // 原始字节累积 (本会话独立)
    uint8_t *fs = cli.fs;                       // 分片暂存 (本会话独立)
    size_t fl = 0, fslen = 0;
    uint8_t fsop = 0;
    uint32_t lastAct = millis();
    bool run = (fb && fs);

    while (run) {
        // ---- 出站: 排空本会话队列 ----
        for (;;) {
            uint8_t *qslot; uint16_t len; uint8_t op;
            xSemaphoreTake(cli.mux, portMAX_DELAY);
            if (cli.qc == 0) { xSemaphoreGive(cli.mux); break; }
            qslot = cli.qbuf + (size_t)cli.qh * WSQ_SLOT_SZ;
            len  = cli.qlen[cli.qh];
            op   = cli.qop[cli.qh];
            cli.qh = (uint8_t)((cli.qh + 1) % WSQ_SLOTS);
            cli.qc--;
            /* 槽位内容在持锁期间拷到独立发送缓冲, 再释放锁去写 TLS。 */
            if (cli.tx && len <= WSQ_SLOT_SZ) memcpy(cli.tx, qslot, len);
            xSemaphoreGive(cli.mux);
            if (!cli.tx || len > WSQ_SLOT_SZ) continue;
            if (!ws_send_frame(ssl, op, cli.tx, len)) { run = false; break; }
            lastAct = millis(); s_ws_last_tr = millis();
        }
        if (!run) break;

#ifdef UVK5_WEBRTC
        // [WebRTC 信令并入 WSS] 取出桥接信令并广播给所有已认证客户端
        if (cli.authed && webrtc_bridge_sig_ready()) {
            int wrGuard = 0;
            char *wrMsg;
            while (wrGuard++ < 8 && (wrMsg = webrtc_bridge_pull_msg()) != NULL) {
                if (strlen(wrMsg) > WSQ_SLOT_SZ) {
                    free(wrMsg);
                    continue;
                }
                bool okBefore = cli.active && cli.authed;
                tls_ws_send_text_all(wrMsg);
                free(wrMsg);
                if (!okBefore || !cli.active) break;
            }
        }
#endif

        // ---- 入站 ----
        int n = mbedtls_ssl_read(ssl, fb + fl, WS_FB_SZ - fl);
        if (n > 0) {
            fl += n;
            lastAct = millis(); s_ws_last_tr = millis();
            for (;;) {                       // 解析所有完整帧
                if (fl < 2) break;
                uint8_t b0 = fb[0], b1 = fb[1];
                bool fin    = (b0 & 0x80) != 0;
                uint8_t op  = b0 & 0x0F;
                bool masked = (b1 & 0x80) != 0;
                uint32_t plen = b1 & 0x7F;
                size_t hdrsz = 2;
                if (plen == 126) {
                    if (fl < 4) break;
                    plen = ((uint32_t)fb[2] << 8) | fb[3];
                    hdrsz = 4;
                } else if (plen == 127) {
                    run = false; break;      // 不支持超大帧
                }
                if (masked) hdrsz += 4;
                if (plen > 4096) { run = false; break; }
                size_t total = hdrsz + (size_t)plen;
                if (total > WS_FB_SZ) { run = false; break; }   // [v1.135] 不可能装下的帧直接断开
                if (fl < total) break;
                uint8_t *mk  = fb + hdrsz - 4;   // 掩码键紧跟头部
                uint8_t *pay = fb + hdrsz;
                if (masked) {
                    for (uint32_t i = 0; i < plen; i++) pay[i] ^= mk[i % 4];
                }
                if (op == 0x8) {                // close
                    ws_send_frame(ssl, 0x8, pay, plen > 2 ? 2 : plen);
                    run = false;
                } else if (op == 0x9) {         // ping → pong
                    ws_send_frame(ssl, 0xA, pay, plen);
                } else if (op == 0xA) {         // pong 忽略
                } else if (op == 0x1 || op == 0x2 || op == 0x0) {
                    if (op != 0x0) { fsop = op; fslen = 0; }
                    // [v1.135] >= 而非 >: 必须给末尾 NUL 留 1 字节, 否则 fs[fslen]=0 越界
                    if (fslen + plen >= WS_FS_SZ) { run = false; break; }
                    memcpy(fs + fslen, pay, plen);
                    fslen += plen;
                    if (fin) {
                        fs[fslen] = 0;
                        if (fsop == 0x1)      ws_handle_text(ssl, &cli, (const char *)fs);
                        else if (fsop == 0x2 && cli.authed) app_on_ws_bin(fs, fslen);
                        fslen = 0;
                    }
                }
                memmove(fb, fb + total, fl - total);
                fl -= total;
            }
        } else if (n == 0 || n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            break;
        } else if (n != MBEDTLS_ERR_SSL_WANT_READ && n != MBEDTLS_ERR_SSL_WANT_WRITE) {
            break;
        }

        if (cli.release || s_ws_release) { s_ws_release = false; break; }  // OTA/空闲让位
        if (millis() - lastAct > 600000) break;   // 10 分钟无活动回收
        vTaskDelay(1);
    }

    // ---- 清理: 只释放本会话缓冲, 不影响其他客户端 ----
    cli.active = false;
    cli.authed = false;
#ifdef UVK5_WEBRTC
    webrtc_bridge_on_ws_close(slot);   /* v1.144: 归属会话结束则释放归属 */
#endif
    if (cli.mux) { vSemaphoreDelete(cli.mux); cli.mux = nullptr; }
    free(cli.qbuf); free(cli.tx); free(cli.fb); free(cli.fs);
    cli.qbuf = cli.tx = cli.fb = cli.fs = nullptr;

    // 仅当最后一个客户端也断开时才释放 PTT / 清键, 避免误伤另一设备正在进行的发射。
    // [v1.140] 同时检查 HTTP WS: 此时本 TLS 会话已 inactive, ws_has_clients() 为 true
    // 只可能是 HTTP 侧仍在线, 修复 HTTPS 断开误清 HTTP 侧正在进行的发射。
    bool others = ws_has_clients();
    for (int i = 0; i < MAX_WS_CLI; i++) if (s_ws[i].active) { others = true; break; }
    if (!others) {
        app_release_ptt("客户端断开", TLS_WS_ID);   // PTT 安全兜底
        radio.cancel_held_key();                    // 断链清电台侧 gSimulateHold, 防按键卡住/频率乱扫
    }
    Serial.printf("[wss] 会话结束 (slot=%d, others=%d)\n", slot, (int)others);
}

// ======================= HTTP 层 =======================
static const web_asset_t *find_asset(const char *path) {
    if (!path || !path[0]) return nullptr;
    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)
        path = "/index.html";
    for (size_t i = 0; i < web_assets_count; i++) {
        if (strcmp(web_assets[i].path, path) == 0) return &web_assets[i];
    }
    return nullptr;
}

// 请求头查找 (大小写不敏感, 值拷贝到 out)
static bool hdr_copy(const char *head, const char *name, char *out, size_t outsz) {
    size_t nl = strlen(name);
    const char *p = head;
    while (*p) {
        const char *e = strstr(p, "\r\n");
        if (!e) break;
        if ((size_t)(e - p) > nl && strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ') v++;
            size_t l = (size_t)(e - v);
            if (l >= outsz) l = outsz - 1;
            memcpy(out, v, l);
            out[l] = 0;
            return true;
        }
        p = e + 2;
    }
    return false;
}

static bool http_respond(mbedtls_ssl_context *ssl, int code, const char *ctype,
                         const void *body, size_t blen) {
    const char *st = (code == 200) ? "OK" :
                     (code == 400) ? "Bad Request" :
                     (code == 401) ? "Unauthorized" :
                     (code == 404) ? "Not Found" :
                     (code == 500) ? "Internal Server Error" : "OK";
    char hdr[200];
    int hl = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %u\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n\r\n",
        code, st, ctype, (unsigned)blen);
    if (!ssl_write_all(ssl, (const uint8_t *)hdr, (size_t)hl)) return false;
    if (blen && body) {
        if (!ssl_write_all(ssl, (const uint8_t *)body, blen)) return false;
    }
    return true;
}

static void http_json(mbedtls_ssl_context *ssl, int code, const String &s) {
    http_respond(ssl, code, "application/json", s.c_str(), s.length());
}

// 大响应: 只发头, 正文由调用方分片写 (合并首页 ~54KB 不能进静态缓冲)
static bool http_header_ok(mbedtls_ssl_context *ssl, const char *ctype, size_t clen) {
    char hdr[200];
    int hl = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %u\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n\r\n",
        ctype, (unsigned)clen);
    return ssl_write_all(ssl, (const uint8_t *)hdr, (size_t)hl);
}

// 单文档合并首页: css/js 内联流式输出。443 下每条 TLS 连接要一次 ~2s 的
// 握手, 原先 index+css+js+favicon 需 4 条串行连接 (每条还要排队+碎片静置),
// 合并后页面只用 1 条 -> 打开速度数倍提升。
static void serve_home(mbedtls_ssl_context *ssl) {
    static const char LINK_TAG[]   = "<link rel=\"stylesheet\" href=\"/style.css\">";
    static const char SCRIPT_TAG[] = "<script src=\"/app.js\"></script>";
    static const char STYLE_O[]    = "<style>\n";
    static const char STYLE_C[]    = "\n</style>\n";
    static const char SCRIPT_O[]   = "<script>\n";
    static const char SCRIPT_C[]   = "\n</script>\n";
    const char *idx = index_html;                       // ESP32 PROGMEM 即普通内存
    const char *p1  = strstr(idx, LINK_TAG);
    const char *p2  = p1 ? strstr(p1 + strlen(LINK_TAG), SCRIPT_TAG) : nullptr;
    if (!p1 || !p2) {                                   // 页面结构变化 -> 退回分体服务
        http_respond(ssl, 200, "text/html; charset=utf-8", index_html, sizeof(index_html) - 1);
        return;
    }
    size_t idx_len  = sizeof(index_html) - 1;
    size_t css_len  = sizeof(style_css) - 1;
    size_t js_len   = sizeof(app_js) - 1;
    size_t part1    = (size_t)(p1 - idx);
    size_t mid_off  = part1 + strlen(LINK_TAG);
    size_t mid_len  = (size_t)(p2 - idx) - mid_off;
    size_t tail_off = (size_t)(p2 - idx) + strlen(SCRIPT_TAG);
    size_t tail_len = idx_len - tail_off;
    size_t total = part1
        + (sizeof(STYLE_O) - 1) + css_len + (sizeof(STYLE_C) - 1)
        + mid_len
        + (sizeof(SCRIPT_O) - 1) + js_len + (sizeof(SCRIPT_C) - 1)
        + tail_len;
    Serial.printf("[https] serve_home 开始 (total=%u, heap=%u)\n",
                  (unsigned)total, ESP.getFreeHeap());
    if (!http_header_ok(ssl, "text/html; charset=utf-8", total)) return;
    ssl_write_all(ssl, (const uint8_t *)idx, part1);
    ssl_write_all(ssl, (const uint8_t *)STYLE_O, sizeof(STYLE_O) - 1);
    ssl_write_all(ssl, (const uint8_t *)style_css, css_len);
    ssl_write_all(ssl, (const uint8_t *)STYLE_C, sizeof(STYLE_C) - 1);
    ssl_write_all(ssl, (const uint8_t *)(idx + mid_off), mid_len);
    ssl_write_all(ssl, (const uint8_t *)SCRIPT_O, sizeof(SCRIPT_O) - 1);
    ssl_write_all(ssl, (const uint8_t *)app_js, js_len);
    ssl_write_all(ssl, (const uint8_t *)SCRIPT_C, sizeof(SCRIPT_C) - 1);
    ssl_write_all(ssl, (const uint8_t *)(idx + tail_off), tail_len);
    Serial.printf("[https] serve_home 完成 (heap=%u)\n", ESP.getFreeHeap());
}

// 极简轻量首页：无外部 CSS/JS，体积 < 6KB，弱网下秒开
static void serve_light(mbedtls_ssl_context *ssl) {
    const char *html = R"UVK5(
<!DOCTYPE html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>UV-K5 Remote</title><style>
body{font:14px sans-serif;background:#0f172a;color:#e2e8f0;padding:12px}
.c{background:#1e293b;border-radius:10px;padding:12px;margin-bottom:10px}
.r{display:flex;justify-content:space-between;margin:4px 0}
.b{color:#22d3ee;font-weight:bold}button{border:0;border-radius:8px;padding:12px;font-size:15px;width:100%;cursor:pointer;background:#334155;color:#e2e8f0;margin-top:6px}
#ptt{background:#ef4444;color:#fff;font-weight:bold;font-size:18px;padding:16px}#ptt.on{background:#b91c1c}
input{width:100%;box-sizing:border-box;padding:8px;margin:4px 0;background:#0b1220;color:#e2e8f0;border:1px solid #334155;border-radius:6px}
small{color:#94a3b8}#mic{display:block;margin-top:6px}
</style></head><body>
<h3>UV-K5 Remote · HTTPS</h3>
<div class="c"><div class="r"><span>状态</span><span id="st" class="b">--</span></div>
<div class="r"><span>频率</span><span id="freq" class="b">--</span></div>
<div class="r"><span>RSSI</span><span id="rssi" class="b">--</span></div>
<div class="r"><span>电量</span><span id="bat" class="b">--</span></div></div>
<div class="c"><input id="tok" placeholder="访问口令" value="uvk5admin"><button id="login">连接</button><small id="mic">麦克风: 待连接</small></div>
<button id="ptt">按住发射 PTT</button><small>完整控制面板：<a href="http://" id="full">HTTP 版页面</a>（HTTP 页面无麦克风权限）</small>
<script>
var ws,actx,next=0,mic=null,acc=[],tx=false,authed=false;
function $(i){return document.getElementById(i)}
function audio(){if(actx)return;actx=new (window.AudioContext||window.webkitAudioContext)({sampleRate:8000})}
function play(b){audio();if(actx.state==='suspended')actx.resume();var n=b.length/2,dv=new DataView(b.buffer,b.byteOffset,b.byteLength),f=new Float32Array(n);for(var i=0;i<n;i++)f[i]=dv.getInt16(i*2,true)/32768;var q=actx.createBuffer(1,n,8000);q.getChannelData(0).set(f);var s=actx.createBufferSource();s.buffer=q;var t=Math.max(actx.currentTime,next);s.start(t);next=t+n/8000}
function startMic(){if(mic||!navigator.mediaDevices)return;audio();if(actx.state==='suspended')actx.resume();navigator.mediaDevices.getUserMedia({audio:true}).then(function(st){
 var src=actx.createMediaStreamSource(st),sp=actx.createScriptProcessor(256,1,1),step=Math.max(1,Math.round(actx.sampleRate/8000));
 sp.onaudioprocess=function(e){var d=e.inputBuffer.getChannelData(0);if(!tx){acc=[];return}for(var i=0;i<d.length;i++)acc.push(d[i]);while(acc.length>=160*step){var p=new Uint8Array(321),dv=new DataView(p.buffer);p[0]=1;for(var j=0;j<160;j++){var a=0;for(var k=0;k<step;k++)a+=acc[j*step+k];var v=((a/step)*32768)|0;if(v>32767)v=32767;else if(v<-32768)v=-32768;dv.setInt16(1+j*2,v,true)}acc.splice(0,160*step);if(ws&&ws.readyState===1)ws.send(p.buffer)}};
 src.connect(sp);sp.connect(actx.destination);mic=sp;$('mic').textContent='麦克风: 工作中';
}).catch(function(e){$('mic').textContent='麦克风: '+e.message})}
function conn(){var p=location.protocol==='https:'?'wss':'ws';ws=new WebSocket(p+'//'+location.host+'/ws');ws.binaryType='arraybuffer';
 ws.onopen=function(){$('st').textContent='已连接';ws.send(JSON.stringify({t:'auth',token:$('tok').value.trim()||'uvk5admin'}))};
 ws.onclose=function(){authed=false;$('st').textContent='断开';setTimeout(conn,2000)};
 ws.onmessage=function(e){if(typeof e.data==='string'){var m;try{m=JSON.parse(e.data)}catch(x){return}
   if(m.t==='auth_ok'){authed=true;ws.send(JSON.stringify({t:'get_state'}))}
   else if(m.t==='err'&&m.msg==='auth_fail'){$('st').textContent='口令错误'}
   else if(m.t==='state'){$('freq').textContent=(m.freq/1e6).toFixed(3)+' MHz';$('rssi').textContent=m.rssi+' dBm';$('bat').textContent=m.bat+' mV'}
 }else{var u=new Uint8Array(e.data);if(u[0]===1&&u.length>1&&!tx)play(u.subarray(1))}}}
$('login').onclick=function(){localStorage.setItem('uvk5_token',$('tok').value.trim()||'uvk5admin');if(ws)ws.close();conn()};
$('tok').value=localStorage.getItem('uvk5_token')||'uvk5admin';
$('full').href='http://'+location.hostname+'/';
function ptt(v){if(!authed||!ws||ws.readyState!==1)return;tx=v;ws.send(JSON.stringify({t:'set_ptt',tx:v}));if(v)startMic()}
$('ptt').addEventListener('pointerdown',function(e){e.preventDefault();this.classList.add('on');ptt(true)});
['pointerup','pointercancel','pointerleave'].forEach(function(ev){$('ptt').addEventListener(ev,function(){this.classList.remove('on');ptt(false)})});
conn();
</script></body></html>
)UVK5";
    size_t len = strlen(html);
    char hdr[160];
    int hl = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %u\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n\r\n", (unsigned)len);
    if (!ssl_write_all(ssl, (const uint8_t *)hdr, (size_t)hl)) return;
    ssl_write_all(ssl, (const uint8_t *)html, len);
}

static void reboot_task(void *) { vTaskDelay(pdMS_TO_TICKS(1500)); ESP.restart(); }

// 路由 (镜像 web_server.cpp 的接口面)
// [WebRTC] 信令已全部并入 WSS 长连接(ws_handle_text / ws_session), 旧 HTTPS
// 短连接信令路由 /webrtc/signal 与 /webrtc/signal/post 已删除 —— 短连接会占用
// 第 3 条 TLS 连接踢掉 WSS 控制面(按键/屏幕丢失根因), 且前端早已不再调用。

static void route_http(mbedtls_ssl_context *ssl, const char *method,
                       const char *path, const char *body, size_t blen) {
    if (strcmp(method, "GET") == 0) {
        if (strcmp(path, "/api/state") == 0) {
            StaticJsonDocument<256> doc;
            doc["configured"] = wifiPortal.is_configured();
            doc["sta"]        = wifiPortal.is_sta_connected();
            doc["ap"]         = wifiPortal.is_ap_active();
            doc["mode"]       = wifiPortal.mode_desc();
            // [v1.135] 原 get_ssid().c_str() 指向临时 String, 析构后悬垂 (实测返回 \0 垃圾)
            String ap_ssid = wifiPortal.get_ssid();
            doc["ap_ssid"]    = ap_ssid.c_str();
            doc["hostname"]   = "uvk5";
            String sta_ip = (WiFi.localIP() != IPAddress(0,0,0,0))
                                ? WiFi.localIP().toString() : String("-");
            doc["sta_ip"] = sta_ip.c_str();
            String out; serializeJson(doc, out);
            http_json(ssl, 200, out);
            return;
        }
        if (strncmp(path, "/api/scan", 9) == 0) {
            // 与 :80 一致: 默认开机缓存, ?live=1 现场重扫 (2~3 秒)
            String s = strstr(path, "live=1") ? wifiPortal.scan_networks_json()
                                              : wifiPortal.cached_scan_json();
            http_json(ssl, 200, s);
            return;
        }
        if (strcmp(path, "/api/known") == 0) {
            http_json(ssl, 200, wifiPortal.known_json());
            return;
        }
        // 静态资源
        const char *ap = path;
#ifdef UVK5_S3
        // S3/PSRAM: HTTPS 直接提供完整功能页 (内联 CSS/JS 单连接, 含麦克风/PTT)
        if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
            serve_home(ssl);
            return;
        }
        if (strcmp(path, "/light") == 0) {   // 紧凑页保留为弱网备选
            serve_light(ssl);
            return;
        }
#else
        if (strcmp(path, "/") == 0 || strcmp(path, "/light") == 0) {
            serve_light(ssl);
            return;
        }
#endif
        if (strcmp(path, "/favicon.ico") == 0) {
            const char *resp = "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n";
            ssl_write_all(ssl, (const uint8_t *)resp, strlen(resp));
            return;
        }
        const web_asset_t *a = find_asset(ap);
        if (a) {
#ifndef UVK5_S3
            // 老 ESP32: 54KB 内联首页会打满 lwIP 缓冲, 强制走紧凑页
            if (strcmp(ap, "/index.html") == 0) serve_light(ssl);
            else
#endif
            http_respond(ssl, 200, a->mime, a->data, a->len);
        } else {
            http_respond(ssl, 404, "text/plain", "Not Found", 10);
        }
        return;
    }
    if (strcmp(method, "POST") == 0) {
        if (strcmp(path, "/api/reboot") == 0) {
            // WebUI 重启: 先回 JSON 让前端显示"正在重启", 延时 1.5s 由独立任务重启
            // (不能在 TCP 任务里直接 ESP.restart, 否则回包发不出去、前端一直转圈)。
            http_json(ssl, 200, "{\"ok\":true,\"msg\":\"rebooting\"}");
            xTaskCreate(reboot_task, "rbt", 2048, nullptr, 1, nullptr);
            return;
        }
        if (strcmp(path, "/api/wifi") == 0) {
            StaticJsonDocument<256> doc;
            if (deserializeJson(doc, body ? body : "", blen)) {
                http_json(ssl, 400, "{\"ok\":false,\"msg\":\"bad json\"}");
                return;
            }
            String ssid = doc["ssid"] | "";
            String pass = doc["pass"] | "";
            String token = doc["token"] | "";
            String host = doc["host"] | "";
            bool ok = wifiPortal.save_config(ssid, pass, token, host);
            http_json(ssl, ok ? 200 : 400,
                      ok ? "{\"ok\":true,\"msg\":\"save ok, rebooting\"}"
                         : "{\"ok\":false,\"msg\":\"save fail\"}");
            if (ok) xTaskCreate(reboot_task, "rbt", 2048, nullptr, 1, nullptr);
            return;
        }
        if (strcmp(path, "/api/wifi_reset") == 0) {
            wifiPortal.clear_config();
            http_json(ssl, 200, "{\"ok\":true,\"msg\":\"reset ok, rebooting\"}");
            xTaskCreate(reboot_task, "rbt", 2048, nullptr, 1, nullptr);
            return;
        }
        if (strcmp(path, "/api/forget") == 0) {
            StaticJsonDocument<128> doc;
            if (deserializeJson(doc, body ? body : "", blen)) {
                http_json(ssl, 400, "{\"ok\":false}");
                return;
            }
            String ssid = doc["ssid"] | "";
            wifiPortal.forget(ssid);
            http_json(ssl, 200, "{\"ok\":true}");
            return;
        }
    }
    http_respond(ssl, 404, "text/plain", "Not Found", 10);
}

// 读请求头 + 路由 + 可选 WS 升级
static void serve_conn(mbedtls_ssl_context *ssl) {
    char head[3072];
    size_t hl = 0;
    uint32_t t0 = millis();
    while (hl < sizeof(head) - 1) {
        int n = mbedtls_ssl_read(ssl, (unsigned char *)head + hl, sizeof(head) - 1 - hl);
        if (n > 0) {
            hl += n;
            head[hl] = 0;
            if (strstr(head, "\r\n\r\n")) break;
        } else if (n == 0 || n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            return;
        } else if (n != MBEDTLS_ERR_SSL_WANT_READ && n != MBEDTLS_ERR_SSL_WANT_WRITE) {
            return;
        }
        // 3 秒内未发请求 = 证书警告页挂着的连接, 尽快释放堆给真正的请求
        if (millis() - t0 > 3000) { Serial.println("[https] 无请求超时, 关闭"); return; }
        vTaskDelay(1);
    }
    if (!strstr(head, "\r\n\r\n")) return;
    char *body0   = strstr(head, "\r\n\r\n") + 4;
    size_t headn  = (size_t)(body0 - head);
    size_t have   = hl - headn;

    char method[8] = {0}, path[140] = {0};
    if (sscanf(head, "%7s %139s", method, path) != 2) {
        http_respond(ssl, 400, "text/plain", "Bad Request", 11);
        return;
    }
    // 剥离 URL query (?xxx=1): 路由用 strcmp 精确匹配, 带 ? 会全部 404。
    // 例: /?mutemic=1 -> /   ; /api/scan?live=1 -> /api/scan (query 仍留在原 path 供 scan 判断)
    char query[96] = {0};
    char *qmark = strchr(path, '?');
    if (qmark) {
        snprintf(query, sizeof(query), "%s", qmark + 1);
        *qmark = '\0';
    }
    Serial.printf("[https] %s %s%s%s (head=%u, heap=%u)\n",
                  method, path, query[0] ? "?" : "", query,
                  (unsigned)hl, ESP.getFreeHeap());

    char hkey[80] = {0}, hupg[16] = {0}, hclen[16] = {0};
    bool has_key = hdr_copy(head, "sec-websocket-key", hkey, sizeof(hkey));
    hdr_copy(head, "upgrade", hupg, sizeof(hupg));
    hdr_copy(head, "content-length", hclen, sizeof(hclen));
    size_t content_len = hclen[0] ? (size_t)atoi(hclen) : 0;

    // ---- WS 升级 ----
    if (strcmp(path, "/ws") == 0 && has_key &&
        hupg[0] && strcasecmp(hupg, "websocket") == 0) {
        char input[140];
        snprintf(input, sizeof(input), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", hkey);
        unsigned char sha[20];
        mbedtls_sha1((const unsigned char *)input, strlen(input), sha);
        char b64[40]; size_t olen = 0;
        mbedtls_base64_encode((unsigned char *)b64, sizeof(b64), &olen, sha, 20);
        b64[olen] = 0;
        char resp[240];
        int rl = snprintf(resp, sizeof(resp),
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: %s\r\n\r\n", b64);
        if (!ssl_write_all(ssl, (const uint8_t *)resp, (size_t)rl)) return;
        ws_session(ssl);
        return;
    }

    // ---- POST body ----
    // [v1.135] 每连接独立堆缓冲: MAX_TLS_CONNS=2 时两条连接同时 POST 会互相踩踏
    // 原来的 static body[4200], 导致 /api/wifi、/api/forget 的 JSON 被破坏。
    char *body = nullptr;
    size_t blen = 0;
    if (content_len >= 4200) {
        http_respond(ssl, 400, "text/plain", "body too large", 14);
        return;
    }
    if (content_len > 0) {
        body = (char *)malloc(content_len + 1);
        if (!body) {
            http_respond(ssl, 500, "text/plain", "oom", 3);
            return;
        }
        blen = have < content_len ? have : content_len;
        memcpy(body, body0, blen);
        t0 = millis();
        while (blen < content_len) {
            int n = mbedtls_ssl_read(ssl, (unsigned char *)body + blen, content_len - blen);
            if (n > 0) blen += n;
            else if (n == 0 || n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) break;
            else if (n != MBEDTLS_ERR_SSL_WANT_READ && n != MBEDTLS_ERR_SSL_WANT_WRITE) break;
            if (millis() - t0 > 15000) break;
            vTaskDelay(1);
        }
        body[blen] = 0;
        if (blen < content_len) { free(body); return; }   // 未读满就超时/断开: 不路由
    }

    route_http(ssl, method, path, body, blen);
    if (body) free(body);
}

// ======================= 每连接任务 =======================
static void https_conn_task(void *pv) {
    int fd = (int)(intptr_t)pv;
    uint32_t t_ent = millis();
    mbedtls_ssl_context ssl;
    bool hs_locked = false;   // 握手串行锁持有标记 (done 路径要释放)
    mbedtls_ssl_init(&ssl);
    do {
        {   // accept 后立刻窥探 (MSG_PEEK 不取走字节); 路由级错误 = 重关联后路径
            // 未稳而 status 谎报 3 (实测 peek/send errno=113) -> 快速中止, 干净
            // 关闭让客户端 ~3s 自动重试, 省掉注定失败的 3-4s 握手
            unsigned char pb[64];
            int n = recv(fd, pb, sizeof(pb), MSG_PEEK | MSG_DONTWAIT);
            int e = (n < 0) ? errno : 0;
            char hex[20] = {0};
            if (n > 0) {
                int h = n > 6 ? 6 : n;
                for (int i = 0; i < h; i++) sprintf(hex + i * 3, "%02X ", pb[i]);
            }
            Serial.printf("[https] accept早探测: fd=%d peek=%d errno=%d [%s]\n", fd, n, e, hex);
            if (n < 0 && (e == EHOSTUNREACH || e == ENETUNREACH)) {
                Serial.println("[https] 路由未稳, 快速中止 (客户端会自动重试)");
                break;
            }
        }
        // ssl_setup 需要两块 16.7KB 连续内存; 上一条连接刚关时 lwIP 延迟释放
        // 未回堆, 瞬时碎片可能失败 -> 重试 3 次 (浏览器只感觉握手慢 0.3s)
        int sret = -1;
        for (int att = 0; att < 3; att++) {
            if (att) { mbedtls_ssl_free(&ssl); vTaskDelay(300); mbedtls_ssl_init(&ssl); }
            if ((sret = mbedtls_ssl_setup(&ssl, &s_conf)) == 0) break;
            Serial.printf("[https] ssl_setup 失败 -0x%04x (堆=%u, 最大块=%u), 重试\n",
                          -sret, ESP.getFreeHeap(),
                          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        }
        if (sret != 0) {
            void *pz = calloc(1, 17000);       // 诊断: 17K 连续块此刻能否拿到
            Serial.printf("[https] ssl_setup 彻底失败 (17K探针:%s), 丢弃连接\n",
                          pz ? "ok" : "FAIL");
            free(pz);
            break;
        }
        Serial.printf("[https] ssl_setup ok (堆=%u, 最大块=%u)\n", ESP.getFreeHeap(),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        mbedtls_ssl_set_bio(&ssl, (void *)(intptr_t)fd, bio_send, bio_recv, nullptr);
        s_curr_fd = fd;                       // 供 ssl_write_all 超时诊断使用
        s_bio_log = true;                     // 握手期记录收发字节 (诊断)
        s_egN = 0; s_egT = 0; s_wtN = 0;         // EAGAIN/写超时计数复位
        uint32_t t0 = millis();
        int rc = 0;
        bool probed = false;
        uint32_t wl = 0;                         // WANT 状态打点节流
        int steps = 0;
        // 握手串行化: RSA 私钥运算需 ~40KB 连续内部 RAM, 并发会 -0x4300 失败
        if (s_hs_lock) {
            xSemaphoreTake(s_hs_lock, portMAX_DELAY);
            hs_locked = true;
        }
        // 逐步推进 (mbedTLS 3.x: ssl.state 已私有, 改用 is_handshake_over)
        while (!mbedtls_ssl_is_handshake_over(&ssl)) {
            steps++;
            rc = mbedtls_ssl_handshake_step(&ssl);
            if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if (!probed && millis() - t0 > 3000) {   // 诊断: 3 秒无进展 -> 窥探(不取字节)
                    probed = true;
                    unsigned char pb[96];
                    int n = recv(fd, pb, sizeof(pb), MSG_PEEK | MSG_DONTWAIT);
                    int e = (n < 0) ? errno : 0;
                    char hex[40] = {0};
                    if (n > 0) {
                        int h = n > 12 ? 12 : n;
                        for (int i = 0; i < h; i++) sprintf(hex + i * 3, "%02X ", pb[i]);
                    }
                    Serial.printf("[https] 握手3s探测: fd=%d recv=%d errno=%d [%s]\n",
                                  fd, n, e, hex);
                }
                if (millis() - wl > 2000) {       // 诊断: 每 2s 打 WANT 状态 (定位卡在哪)
                    wl = millis();
                    Serial.printf("[https] WANT step=%d rc=-0x%04x avail=%u errno=%d\n",
                                  steps, (unsigned)(-rc), (unsigned)mbedtls_ssl_get_bytes_avail(&ssl), errno);
                }
                if (millis() - t0 > 15000) {
                    s_bio_log = false;
                    Serial.printf("[https] 握手超时 step=%d avail=%u rc=-0x%04x\n",
                                  steps, (unsigned)mbedtls_ssl_get_bytes_avail(&ssl), (unsigned)(-rc));
                    goto done;
                }
                vTaskDelay(1);
                continue;
            }
            if (rc != 0) {
                s_bio_log = false;
                char es[160];
                mbedtls_strerror(rc, es, sizeof(es));
                Serial.printf("[https] 握手失败 -0x%04x (%s, errno=%d, step=%d)\n",
                              -rc, es, errno, steps);
                goto done;
            }
        }
        s_bio_log = false;                    // 握手完成, 停止记录 (HTTP 读写不刷屏)
        // 握手完成即释放串行锁, 让下一条连接开始握手; serve_conn/ws_session 数据传输不持锁
        if (hs_locked) { xSemaphoreGive(s_hs_lock); hs_locked = false; }
        // 池不在握手期复位: 实测池常驻期间下行 send EAGAIN 风暴概率显著升高,
        // HTTP 连接全程无需池; WSS 会话在 ws_session 入口惰性建池
        serve_conn(&ssl);
    } while (0);
done:
    if (hs_locked) { xSemaphoreGive(s_hs_lock); hs_locked = false; }  // 握手失败路径也要释放
#ifndef UVK5_S3
    if (s_tg) { free(s_tg); s_tg = nullptr; }  // 握手未成 -> 归还 T-guard 防漏
#endif
    mbedtls_ssl_close_notify(&ssl);
    mbedtls_ssl_free(&ssl);
    close(fd);
    s_active--;
    s_last_close = millis();
    // 不再在每条 HTTP 连接收尾时重建 WS 缓冲: 那会把刚释放的大块切碎,
    // 下一条握手所需的 ECDH 连续表就容易分配失败。缓冲只由 WSS 会话按需建。
    Serial.printf("[https] 连接结束 fd=%d (s_active=%d, heap=%u, 最大块=%u, 栈余=%u, 用时=%ums)\n",
                  fd, s_active, ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                  (unsigned)uxTaskGetStackHighWaterMark(nullptr),
                  (unsigned)(millis() - t_ent));
    // S3: 栈在 PSRAM, 随任务删除释放; 非 S3: 栈/TCB 为开机预分配静态区,
    // 不随任务删除释放 (留作下一条连接复用), spawn 有 s_last_close 500ms 门闩。
    vTaskDelete(nullptr);
}

// ---------------- 连接排队: 堆只够一条 TLS 连接 (~50KB), 浏览器并行开的
// 连接先暂存, 待堆释放后自动升级 —— 浏览器只感觉握手慢几秒, 不报 RESET ----------------
#define PEND_MAX     3
#define PEND_WAIT_MS 22000   // 覆盖最坏时序: 活动连接风暴卡死 13-15s 才让位 (自愈), 排队连接须活过这个窗口
static struct { int fd; uint32_t t; uint16_t n; uint8_t *buf; } s_pend[PEND_MAX];

// ---------------- TLS 握手保留区 ----------------
// 开机末尾预留, 连接到来时释放 —— 纯一次性保险 (spawn 后不再重锚: 实测关连后
// 自然大块仅 51188, 51200 永远放不回 -> 无限 FAIL 刷屏)。阶梯降级总有放得下的;
// 即便全失败, spawn 的 "归还 WS 池" 循环 + T-guard 也能独立保证拓扑。
void https_tls_arena_hold() {
    if (s_tls_arena) return;
    uint32_t pre = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    const uint32_t trySz[] = { ARENA_TRY_1, ARENA_TRY_2, ARENA_TRY_3, ARENA_TRY_4 };
    for (unsigned i = 0; i < sizeof(trySz) / sizeof(trySz[0]) && !s_tls_arena; i++)
        s_tls_arena = (uint8_t *)malloc(trySz[i]);
    Serial.printf("[https] TLS 保留区: %s (开机前最大块=%u, 堆=%u, 持有后最大块=%u)\n",
                  s_tls_arena ? "ok" : "FAIL", pre, ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

#ifdef UVK5_S3
// ---- S3 简洁版: PSRAM 充裕, 每条连接独立动态栈, 无内存门槛/排队/暂存 ----
static bool try_spawn(int cfd, const uint8_t *staged, int slen) {
    (void)staged; (void)slen;                 // S3 无排队, 不需要暂存回放
    // [v1.135] 有空槽 (MAX_TLS_CONNS=2) 时直接并行建连, 不再无条件踢掉活动 WSS。
    // 根因: 原"强制单连接"是内部 RAM 只剩 ~19KB 时代的策略; 现在任务栈已迁 PSRAM、
    // 内部空闲 ~94KB, 同网段任何普通 HTTPS 请求都会把正在使用的 WSS 踢掉; 两个客户端
    // 会互相踢 -> "连上几秒就断 / WebUI 打不开"。只有两条槽都占满时才让位旧 WSS。
    // 控制面优先: 槽满时绝不因普通 HTTPS 短连接踢掉活动 WSS。
    // 实测每 ~5s 一次的 GET / 曾触发 "槽已满, 踢掉旧WSS 让位", 前端 3s 重连
    // 窗口内所有 send_key 直接被 keyReady() 丢弃 —— "按键有时完全没动作"的根因。
    // 真正需要新 WSS 时由 accept 循环的空闲踢出逻辑(>12s 无活动)让位。
    if (s_active >= MAX_TLS_CONNS) {
        uint32_t tw = millis();
        while (s_active >= MAX_TLS_CONNS && millis() - tw < 1200) vTaskDelay(2);
    }
    if (s_active >= MAX_TLS_CONNS) return false;   // 仍满, 交给 accept 排队重试
    int fl2 = fcntl(cfd, F_GETFL, 0);
    fcntl(cfd, F_SETFL, fl2 | O_NONBLOCK);
    // [v1.67 顿挫根治] 关 Nagle: RX 音频每帧被 ws_send_frame 拆成 4B头+321B负载两次 write,
    // 默认 Nagle 会把这些小 record 攒到对端 ACK(实测 2-4 帧挤一起 + 50-70ms 空档) -> 听感顿挫。
    // TCP_NODELAY 让每个 record 立即发出, 帧按 20ms 准点到达, 客户端抖动缓冲不再忽满忽空。
    { int nd = 1; setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, (const void *)&nd, sizeof(nd)); }
    s_stg_n = s_stg_off = 0;                  // 从头读 ClientHello

    // [v1.126] TLS 任务栈放 PSRAM: 内部 RAM 已被 WebRTC 常驻栈与 APRS 占满,
    // 连接时凑不出连续 12KB; CONFIG_SPIRAM_XIP_FROM_PSRAM=y 保证 OTA Flash
    // 擦写期间 cache 不禁用、PSRAM 可访问, PSRAM 栈在 cache 恢复窗口安全。
    auto spawn_task = [&]() -> bool {
        s_active++;
        TaskHandle_t th = nullptr;
        if (xTaskCreatePinnedToCoreWithCaps(https_conn_task, "https_c", CONN_STK_SZ,
                                            (void *)(intptr_t)cfd, 2, &th, 0,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            s_active--;
            return false;
        }
        return true;
    };
    if (!spawn_task()) {
        Serial.printf("[https] 任务创建失败 (heap=%u)\n", ESP.getFreeHeap());
        return false;
    }
    Serial.printf("[https] 新连接 %d/%d fd=%d (heap=%u)\n",
                  s_active, MAX_TLS_CONNS, cfd, ESP.getFreeHeap());
    return true;
}
#else
static bool try_spawn(int cfd, const uint8_t *staged, int slen) {
    if (s_active >= MAX_TLS_CONNS) return false;   // 单静态栈: 必须串行
    // 释放 TLS 保留区 (开机一次性, 之后 s_tls_arena 恒空)
    if (s_tls_arena) {
        free(s_tls_arena);
        s_tls_arena = nullptr;
        Serial.printf("[https] 保留区已释放 (堆=%u, 最大块=%u)\n", ESP.getFreeHeap(),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
    // 归还 WS 池 (9200 并回大块)
    https_spawn_prep();
    // 上一条连接刚关 (~500ms 内): lwIP 延迟释放未回堆, 立即握手易碎片失败 -> 再等等
    if (s_last_close && millis() - s_last_close < 500) return false;
    if (ESP.getFreeHeap() < 55000) return false;    // 一条 TLS 连接约 40KB (栈已预分配)
    // 刚风暴自愈 (重关联): 数据通路 ~3s 内不稳, 此时跑握手必死 (实测 send errno=113)
    if (s_last_heal && millis() - s_last_heal < 3000) return false;
    // WiFi 状态稳定门: 状态刚变化过 (重关联进行中/刚完成, lwIP 路由未稳, 实测
    // 刚回 status=3 时 send 仍 errno=113) -> 稳定 1.5s 才放行。开机首调回拨计时
    // (否则首连被白罚一整个窗口, 实测浏览器首批连接全因此排队)
    static int  s_st_last = -1;
    static uint32_t s_st_chg = 0;
    int wst = WiFi.status();
    if (s_st_last == -1) { s_st_last = wst; s_st_chg = millis() - 3000; }
    if (wst != s_st_last) { s_st_last = wst; s_st_chg = millis(); }
    if (wst != WL_CONNECTED || millis() - s_st_chg < 1500) return false;
    // 门槛 = 切 guard 之前的完整大块 (实测 ssl 峰值 2×~17K 缓冲, 需 span≥~33500)
    uint32_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (largest < 36000) return false;
    // T-guard 仅在充裕时切 (≥39000): 从 span 切走 5600 后剩 ~31K 装不下 ssl 双缓冲
    // (实测 -0x7f00)。span 紧张时 (排队升级常见 36852) 不切, ssl 用整块, ECDH 表
    // 落自然残留洞 (该阶段实测残留 5.3-6.6K ≥ 4852)
    if (!s_tg && largest >= 39000) {
        s_tg = (uint8_t *)malloc(T_GUARD_SZ);
        uint32_t post = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        if (s_tg && post < 34000) {          // guard first-fit 恰好撕裂主 span -> 回滚
            free(s_tg);
            s_tg = nullptr;
            Serial.printf("[https] T-guard 撕裂主块 (post=%u), 回滚让 ssl 用整块\n", post);
        } else {
            Serial.printf("[https] T-guard %s (堆=%u, 最大块=%u)\n",
                          s_tg ? "ok" : "FAIL", ESP.getFreeHeap(), post);
        }
    }
    int fl2 = fcntl(cfd, F_GETFL, 0);
    fcntl(cfd, F_SETFL, fl2 | O_NONBLOCK);
    // [v1.67 顿挫根治] 关 Nagle, 同上: 音频小帧不被攒批, 按 20ms 准点到达。
    { int nd = 1; setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, (const void *)&nd, sizeof(nd)); }
    s_active++;
    Serial.printf("[https] 新连接 (%d/%d, heap=%u, 最大块=%u)\n", s_active, MAX_TLS_CONNS,
                  ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    // 静态任务: 栈/TCB 开机预分配, 不再从大块切 10K (ssl_setup 残留因此翻倍到 ~9.5K)
    if (!s_conn_stk || !s_conn_tcb) {
        Serial.println("[https] 静态栈未预分配, 交回排队");
        s_active--;
        return false;
    }
    // 排队暂存交接: 拷入单槽 (单活动连接保证无竞态), 必须在任务启动前完成
    if (staged && slen > 0 && slen <= (int)sizeof(s_stg_buf)) {
        memcpy(s_stg_buf, staged, slen);
        s_stg_n = (uint16_t)slen;
        Serial.printf("[https] 暂存回放 %dB\n", slen);
    } else {
        s_stg_n = 0;
    }
    s_stg_off = 0;
    if (xTaskCreateStaticPinnedToCore(https_conn_task, "https_c", CONN_STK_SZ,
                                      (void *)(intptr_t)cfd, 2,
                                      s_conn_stk, s_conn_tcb, 0) == nullptr) {
        Serial.println("[https] 任务创建失败, 交回排队");
        s_active--;
        return false;                     // 调用方会入队, 下一轮重试
    }
    return true;
}
#endif // UVK5_S3

#ifdef UVK5_S3
// ---- S3 简洁 accept 循环: 直接建连, 无排队/超时/风暴自愈 ----
static void https_accept_task(void *) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { vTaskDelete(nullptr); return; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(443);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (sockaddr *)&addr, sizeof(addr)) != 0 || listen(s, 8) != 0) {
        Serial.println("[https] bind/listen 失败");
        close(s); vTaskDelete(nullptr); return;
    }
    int lfl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, lfl | O_NONBLOCK);
    Serial.println("[https] :443 已启动 (S3/PSRAM, 全功能, 多连接)");
    for (;;) {
        sockaddr_in ca; socklen_t calen = sizeof(ca);
        int cfd = accept(s, (sockaddr *)&ca, &calen);
        if (cfd >= 0) {
            if (s_ota_paused) { close(cfd); vTaskDelay(10); continue; } // OTA 期间不建 TLS
            // 满连接时不硬关 (会让浏览器疯狂重试). 短等几轮让已有连接释放,
            // 仍拿不到槽才关闭 —— 内联单页只需 2 条连接, 通常很快有空位。
            int waited = 0;
            while (s_active >= MAX_TLS_CONNS && waited < 40) {
                vTaskDelay(50);           // 共最多等 2s
                waited += 50;
            }
            if (!try_spawn(cfd, nullptr, 0)) close(cfd);
        }
        vTaskDelay(2);
    }
}
#else
static void https_accept_task(void *) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { vTaskDelete(nullptr); return; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(443);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(s, 3) != 0) {
        Serial.println("[https] bind/listen 失败");
        close(s);
        vTaskDelete(nullptr);
        return;
    }
    // 监听套接字非阻塞 + 轮询, 以便同时照看排队连接
    int lfl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, lfl | O_NONBLOCK);
    Serial.println("[https] :443 已启动 (自签证书, 首次访问点'高级→继续')");

    for (;;) {
        // 刷新死锁破解: 新页面连接排队等不到槽 (旧页 WSS 占着唯一 TLS 位),
        // 且 WSS 已空闲 -> 主动断开 WSS 让位 (app.js 3 秒自动重连);
        // 10 秒内只踢一次, 防两个页面互踢乒乓
        // 空闲阈值必须 > 网页心跳周期(5s), 否则心跳间隙(两次 ping 之间)就把活跃
        // WSS 误踢, JS 3s 重连窗口内按键/CAT 全丢 -> "按键经常无反应"。12s 给足余量。
        if (s_pend_n && !s_ws_release &&
            millis() - s_pend[0].t > 2000 &&
            millis() - s_ws_last_tr > 12000 &&
            millis() - s_last_kick > 15000) {
            for (int i = 0; i < MAX_WS_CLI; i++) {
                if (s_ws[i].active) { s_ws[i].release = true; break; }
            }
            s_last_kick = millis();
            Serial.println("[https] 排队连接等待中, 踢出一个空闲 WSS 让位");
        }
        // 空闲内务: 排队连接曾触发 guard 切取却未启动 -> guard 常驻撕裂大块
        // (40948-5600=35348 永远不过门槛)。空闲 3s 后回收悬挂 guard 复原大块
        if (s_active == 0 && s_pend_n == 0 && s_tg &&
            (!s_last_close || millis() - s_last_close > 3000)) {
            free(s_tg);
            s_tg = nullptr;
            Serial.printf("[https] 空闲回收 T-guard (最大块=%u)\n",
                          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        }
        // 0) 陈旧排队连接回收: 客户端已放弃 (peek=0) -> 立即释放, 不占槽到超时
        for (int i = 0; i < s_pend_n; ) {
            unsigned char tb[4];
            int pn = recv(s_pend[i].fd, tb, sizeof(tb), MSG_PEEK | MSG_DONTWAIT);
            if (pn == 0) {
                Serial.println("[https] 排队连接客户端已断开, 立即回收");
                close(s_pend[i].fd);
                free(s_pend[i].buf);
                s_pend[i] = s_pend[--s_pend_n];
                continue;
            }
            i++;
        }
        // 1) 尝试升级排队连接 (先到先服务)
        for (int i = 0; i < s_pend_n && !s_ota_paused; ) {
            if (millis() - s_pend[i].t > PEND_WAIT_MS) {
                Serial.println("[https] 排队超时, 丢弃");
                close(s_pend[i].fd);
                free(s_pend[i].buf);
                s_pend[i] = s_pend[--s_pend_n];
                continue;
            }
            if (try_spawn(s_pend[i].fd, s_pend[i].buf, s_pend[i].n)) {
                Serial.printf("[https] 排队升级成功 (fd=%d, 等待=%ums)\n",
                              s_pend[i].fd, (unsigned)(millis() - s_pend[i].t));
                free(s_pend[i].buf);           // 已拷入 s_stg_buf, 归还暂存
                s_pend[i] = s_pend[--s_pend_n];
                continue;
            }
            i++;
        }
        // 2) 收新连接: 能直接升级就升级, 否则排队
        sockaddr_in ca; socklen_t calen = sizeof(ca);
        int cfd = accept(s, (sockaddr *)&ca, &calen);
        if (cfd >= 0) {
            if (s_ota_paused) { close(cfd); vTaskDelay(10); continue; } // OTA 期间不建 TLS
            Serial.printf("[https] accept fd=%d peer=%u.%u.%u.%u:%u\n", cfd,
                          (unsigned)(ca.sin_addr.s_addr & 0xFF),
                          (unsigned)((ca.sin_addr.s_addr >> 8) & 0xFF),
                          (unsigned)((ca.sin_addr.s_addr >> 16) & 0xFF),
                          (unsigned)((ca.sin_addr.s_addr >> 24) & 0xFF),
                          (unsigned)ntohs(ca.sin_port));
            if (!try_spawn(cfd, nullptr, 0)) {
                if (s_pend_n < PEND_MAX) {
                    // 读出已到达的字节 (ClientHello) 暂存 (堆上 1K, 勿加 BSS):
                    // 释放 lwIP rcv pbuf, 否则它占住空闲大块 ~5.7K, 升级门槛
                    // 永远达不到 (排队升级死锁根因)
                    uint8_t *pb = (uint8_t *)malloc(1024);
                    uint16_t n = 0;
                    while (pb && n < 1024) {
                        int r = recv(cfd, pb + n, 1024 - n, MSG_DONTWAIT);
                        if (r <= 0) break;
                        n = (uint16_t)(n + r);
                    }
                    if (!pb) n = 0;
                    s_pend[s_pend_n].n   = n;
                    s_pend[s_pend_n].buf = pb;
                    s_pend[s_pend_n].fd  = cfd;
                    s_pend[s_pend_n].t   = millis();
                    s_pend_n++;
                    Serial.printf("[https] 堆不足/忙 (%u, 最大块=%u), 连接排队 (%d, 暂存%uB)\n",
                                  ESP.getFreeHeap(),
                                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                                  s_pend_n, n);
                } else {
                    close(cfd);    // 排队也满了, 只能丢
                }
            }
        }
        vTaskDelay(2);              // 20ms 轮询
    }
}
#endif // UVK5_S3

// 连接任务静态栈: 必须在 main setup() 最先调用 (堆还是一整块时)
void https_ws_pool_init() {
#ifdef UVK5_S3
    // S3: 每 WSS 会话独立从 PSRAM 分配缓冲, 内部 RAM 全留给 mbedTLS/lwIP。
    return;
#else
    if (!s_conn_stk) {
        s_conn_stk = (StackType_t *)malloc(CONN_STK_SZ);
        s_conn_tcb = (StaticTask_t *)malloc(sizeof(StaticTask_t));
        Serial.printf("[https] 连接静态栈: %s (%u+%u 字节)\n",
                      (s_conn_stk && s_conn_tcb) ? "ok" : "FAIL",
                      (unsigned)CONN_STK_SZ, (unsigned)sizeof(StaticTask_t));
    }
#endif // UVK5_S3
}

static void https_spawn_prep() {
    for (int i = 0; i < MAX_WS_CLI; i++)
        if (s_ws[i].active) return;
}

// [v1.120] OTA 期间暂停 TLS: 释放排队连接与所有 WSS 会话, 停下全部广播,
// 把 internal RAM 让给 Flash 擦写。重启后状态自然清零。
void https_server_set_paused(bool on) {
    s_ota_paused = on;
    if (on) {
        for (int i = 0; i < MAX_WS_CLI; i++)
            if (s_ws[i].active) s_ws[i].release = true;
        for (int i = 0; i < s_pend_n; i++) {
            close(s_pend[i].fd);
            free(s_pend[i].buf);
        }
        s_pend_n = 0;
        Serial.printf("[https] OTA 模式: TLS 已暂停, 排队与 WSS 已释放 (heap=%u)\n",
                      (unsigned)ESP.getFreeHeap());
    }
}

bool https_server_begin(uint16_t port) {
    (void)port;                              // 固定 443
    if (s_inited) return true;

    if (!s_hs_lock) s_hs_lock = xSemaphoreCreateMutex();
    mbedtls_entropy_init(&s_entropy);
    mbedtls_ctr_drbg_init(&s_ctr_drbg);
    mbedtls_x509_crt_init(&s_cert);
    mbedtls_pk_init(&s_key);
    mbedtls_ssl_config_init(&s_conf);

    if (mbedtls_ctr_drbg_seed(&s_ctr_drbg, mbedtls_entropy_func, &s_entropy,
                              (const unsigned char *)"uvk5", 4) != 0) {
        Serial.println("[https] DRBG 失败");
        return false;
    }
    if (mbedtls_x509_crt_parse(&s_cert, (const unsigned char *)TLS_CERT_PEM,
                               strlen(TLS_CERT_PEM) + 1) != 0) {
        Serial.println("[https] 证书解析失败");
        return false;
    }
    // mbedTLS 3.x: pk_parse_key 为 7 参 (需 RNG 回调)
    if (mbedtls_pk_parse_key(&s_key, (const unsigned char *)TLS_KEY_PEM,
                             strlen(TLS_KEY_PEM) + 1,
                             nullptr, 0,
                             mbedtls_ctr_drbg_random, &s_ctr_drbg) != 0) {
        Serial.println("[https] 私钥解析失败");
        return false;
    }
    if (mbedtls_ssl_config_defaults(&s_conf, MBEDTLS_SSL_IS_SERVER,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        return false;
    }
    mbedtls_ssl_conf_rng(&s_conf, mbedtls_ctr_drbg_random, &s_ctr_drbg);
    mbedtls_ssl_conf_ca_chain(&s_conf, s_cert.next, nullptr);
    if (mbedtls_ssl_conf_own_cert(&s_conf, &s_cert, &s_key) != 0) {
        Serial.println("[https] 证书挂载失败");
        return false;
    }
    mbedtls_ssl_conf_min_tls_version(&s_conf, MBEDTLS_SSL_VERSION_TLS1_2);   // TLS1.2 (mbedTLS 3.x API)

    s_inited = true;
    xTaskCreatePinnedPSRAM(https_accept_task, "https_a", 6144, nullptr, 2, nullptr, 0);
    return true;
}
