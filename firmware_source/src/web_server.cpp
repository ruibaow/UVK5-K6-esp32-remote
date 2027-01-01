#include "web_server.h"
#include "https_server.h"
#include <ESPAsyncWebServer.h>
#include <AsyncTCP.h>
#include <ArduinoJson.h>
#include <Update.h>
#include "generated/web_assets.h"
#include "wifi_portal.h"
#include "recorder.h"
#include "app_core.h"
#include "radio_driver.h"
#include "webrtc_bridge.h"

static AsyncWebServer server(80);
static AsyncWebSocket ws("/ws");

typedef struct {
    bool authed;
} ws_client_t;

// ---- 静态资源查找 ----
static const web_asset_t *find_asset(const char *path) {
    if (!path || !path[0]) return nullptr;
    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0)
        path = "/index.html";
    for (size_t i = 0; i < web_assets_count; i++) {
        if (strcmp(web_assets[i].path, path) == 0) return &web_assets[i];
    }
    return nullptr;
}

static void send_asset(AsyncWebServerRequest *request, const char *path) {
    const web_asset_t *a = find_asset(path);
    if (!a) {
        request->send(404, "text/plain", "Not Found");
        return;
    }
    request->send_P(200, a->mime, (const uint8_t *)a->data, a->len);
}

static bool safe_filename(const String &s) {
    // [审计加固] 禁止 ".." 目录回溯 (允许 '/' 仅用于 "/rec/" 前缀),
    // 防止非 S3 + SD 构建下 /rec/../../ 路径穿越。
    if (s.indexOf("..") >= 0) return false;
    for (size_t i = 0; i < s.length(); i++) {
        char c = s[i];
        if (!(isalnum(c) || c == '.' || c == '-' || c == '_' || c == '/'))
            return false;
    }
    return true;
}

// ---- WebSocket 数据处理 ----
static void handle_ws_text(AsyncWebSocketClient *client, const char *msg) {
    ws_client_t *c = (ws_client_t *)client->_tempObject;
    if (!c) return;

    StaticJsonDocument<512> doc;
    DeserializationError err = deserializeJson(doc, msg);
    if (err) return;
    const char *t = doc["t"];

    // 心跳: 未认证也可用, 用于客户端探测僵尸连接
    if (t && strcmp(t, "ping") == 0) {
        client->text("{\"t\":\"pong\"}");
        return;
    }

    if (t && strcmp(t, "auth") == 0) {
        const char *token = doc["token"] | "";
        if (strcmp(token, wifiPortal.get_token().c_str()) == 0) {
            c->authed = true;
            client->text("{\"t\":\"auth_ok\"}");
            app_broadcast_state();
        } else {
            client->text("{\"t\":\"err\",\"msg\":\"auth_fail\"}");
            client->close();
        }
        return;
    }

    if (!c->authed) return;
    app_on_ws_text(msg, client->id());
}

static void handle_ws_binary(AsyncWebSocketClient *client, uint8_t *data, size_t len) {
    ws_client_t *c = (ws_client_t *)client->_tempObject;
    if (!c || !c->authed) return;
    app_on_ws_bin(data, len);
}

static void on_ws_event(AsyncWebSocket *server, AsyncWebSocketClient *client,
                        AwsEventType type, void *arg, uint8_t *data, size_t len) {
    switch (type) {
        case WS_EVT_CONNECT: {
            ws_client_t *c = new ws_client_t();
            if (!c) {
                Serial.printf("[ws] 客户端 #%u 内存不足, 拒绝连接\n", client->id());
                client->close();
                break;
            }
            c->authed = false;
            client->_tempObject = c;
            client->text("{\"t\":\"hello\",\"s\":\"uvk5\"}");
            Serial.printf("[ws] 客户端连接 #%u\n", client->id());
            break;
        }
        case WS_EVT_DATA: {
            AwsFrameInfo *info = (AwsFrameInfo *)arg;
            if (info->final && info->index == 0 && info->len == len) {
                if (info->opcode == WS_TEXT) {
                    char *buf = (char *)malloc(len + 1);
                    if (buf) {
                        memcpy(buf, data, len);
                        buf[len] = 0;
                        handle_ws_text(client, buf);
                        free(buf);
                    }
                } else if (info->opcode == WS_BINARY) {
                    handle_ws_binary(client, data, len);
                }
            }
            break;
        }
        case WS_EVT_DISCONNECT: {
            ws_client_t *c = (ws_client_t *)client->_tempObject;
            if (c) { delete c; client->_tempObject = nullptr; }
            Serial.printf("[ws] 客户端断开 #%u\n", client->id());
            // [审计修复] 与 WSS 端 (https_server.cpp:543-546) 对齐:
            // 只有最后一个控制连接断开时才释放 PTT, 避免任一 HTTP 客户端
            // 断开掐掉其他客户端或电台侧的发射 (tx_owner==0 不做归属拦截)。
            bool no_other_clients = (ws.count() == 0 && !tls_ws_has_clients());
            if (no_other_clients)
                app_release_ptt("客户端断开", client->id());
            // 会话边界清键: 最后一个控制连接断开时发 KEY_INVALID,
            // 对齐上游 Comms.cs OpenPortLoop / ExitAnalyzer 的断链释放。
            if (no_other_clients)
                radio.cancel_held_key();
            break;
        }
        default:
            break;
    }
}

// ---- HTTP 路由 ----
static void http_not_found(AsyncWebServerRequest *request) {
    String path = request->url();

    if (path.startsWith("/rec/")) {
        String full = "/rec/" + path.substring(5);
        if (safe_filename(full) && recorder.fs_exists(full.c_str())) {
            recorder.stream_file(request, full.c_str());
            return;
        }
        request->send(404, "text/plain", "Not Found");
        return;
    }

    if (path == "/") {
        // 已连接 STA 且已配置 → 主界面; 否则 → 配置门户
        if (wifiPortal.is_configured() && wifiPortal.is_sta_connected())
            send_asset(request, "/index.html");
        else
            send_asset(request, "/portal.html");
        return;
    }

    send_asset(request, path.c_str());
}

static void handle_api_state(AsyncWebServerRequest *request) {
    String json;
    StaticJsonDocument<512> doc;
    doc["configured"] = wifiPortal.is_configured();
    doc["sta"] = wifiPortal.is_sta_connected();
    doc["ap"] = wifiPortal.is_ap_active();
    doc["mode"] = wifiPortal.mode_desc();
    doc["ap_ssid"] = wifiPortal.ap_ssid();       // 配置热点名, 供保存弹窗提示
    doc["hostname"] = wifiPortal.get_hostname();  // mdns 名
    doc["sta_ip"] = wifiPortal.local_ip();        // 已连上时的局域网 IP
    serializeJson(doc, json);
    request->send(200, "application/json", json);
}

// 保存/重置配置后延迟重启: 先让 HTTP 响应发出去, 再重启生效
static void reboot_task(void *arg) {
    vTaskDelay(pdMS_TO_TICKS(1500));
    Serial.println("[wifi] 配置已更新, 重启中...");
    ESP.restart();
}

// [v1.140] WebUI「重启设备」按钮发相对路径 POST /api/reboot; HTTP 页面原先 404。
static void handle_api_reboot(AsyncWebServerRequest *request) {
    request->send(200, "application/json", "{\"ok\":true,\"msg\":\"rebooting\"}");
    xTaskCreate(reboot_task, "uvk5_reboot", 3072, nullptr, 1, nullptr);
}

static void handle_api_scan(AsyncWebServerRequest *request) {
    // 默认返回开机缓存: 不占射频、不会让已连接的手機掉线.
    // 传 ?live=1 才现场重扫(约 2~3 秒, 期间热点可能短暂失联).
    if (request->hasParam("live")) {
        request->send(200, "application/json", wifiPortal.scan_networks_json());
    } else {
        request->send(200, "application/json", wifiPortal.cached_scan_json());
    }
}

static void handle_api_wifi(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
    if (index != 0 || len != total) return;
    StaticJsonDocument<256> doc;
    String body((char *)data, len);
    DeserializationError err = deserializeJson(doc, body);
    if (err) {
        request->send(400, "application/json", "{\"ok\":false,\"msg\":\"bad json\"}");
        return;
    }
    String ssid = doc["ssid"] | "";
    String pass = doc["pass"] | "";
    String token = doc["token"] | "";
    String host = doc["hostname"] | "";

    bool ok = wifiPortal.save_config(ssid, pass, token, host);
    StaticJsonDocument<128> r;
    r["ok"] = ok;
    r["msg"] = ok ? "已保存, 设备将重启并连接" : "SSID 不能为空";
    String out;
    serializeJson(r, out);
    request->send(200, "application/json", out);   // 先回响应

    if (ok) {
        // 等响应发完再重启, 避免浏览器误报"请求失败"
        xTaskCreate(reboot_task, "uvk5_reboot", 3072, nullptr, 1, nullptr);
    }
}

// 清除 WiFi 配置并重启 -> 下次开机回到配置热点
static void handle_api_wifi_reset(AsyncWebServerRequest *request) {
    wifiPortal.clear_config();
    request->send(200, "application/json", "{\"ok\":true}");
    xTaskCreate(reboot_task, "uvk5_reboot", 3072, nullptr, 1, nullptr);
}

// 已保存的 WiFi 列表 (不含密码)
static void handle_api_known(AsyncWebServerRequest *request) {
    request->send(200, "application/json", wifiPortal.known_json());
}

// 删除某个已保存的 WiFi
static void handle_api_forget(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
    if (index != 0 || len != total) return;
    StaticJsonDocument<256> doc;
    String body((char *)data, len);
    if (deserializeJson(doc, body)) {
        request->send(400, "application/json", "{\"ok\":false}");
        return;
    }
    String ssid = doc["ssid"] | "";
    wifiPortal.forget(ssid);
    request->send(200, "application/json", "{\"ok\":true}");
}

// ---- [v1.120] OTA 固件升级 (重构) ----
// 旧实现在 AsyncTCP 网络回调里同步 Update.write() 擦写 Flash: 每个 TCP 分块
// (~1.4KB) 阻塞网络任务, 接收窗口不更新 -> 客户端超时; 且 OTA 期间 WebRTC/WSS/
// 100ms 静噪 CAT 轮询仍在跑, internal RAM 与 CPU 被打满, 两次 OTA 均失联。
// 新实现分两阶段:
//   1) 上传回调只往 PSRAM 增量缓冲做 memcpy, 绝不碰 Flash / 不阻塞 TCP 任务;
//   2) 完整收到并回 200 OK 后, 由独立任务暂停高负载模块, 用已知大小预擦除,
//      经内部 RAM 块缓冲写入 Flash, 失败自动恢复, 成功才重启。
// [v1.127] XIP from PSRAM 后 4MB 连续 PSRAM 块分配会失败 (2MB→4MB 翻倍扩容
// 实测在 len=2096472 处 ps_malloc 失败 -> OTA 400)。改为按 Content-Length
// 一次性精确预分配, 且兜底扩容改为 256KB 线性增长, 避免 2MB+4MB 峰值。
#define OTA_BUF_MAX  (3 * 1024 * 1024)
#define OTA_MIN_SIZE (64 * 1024)
static bool      ota_bad_token = false;
static bool      ota_err       = false;
static volatile bool ota_busy  = false;   // 广播守卫: 上传/写入期间不再推 WS 帧
// [v1.135] OTA 阶段状态机: 上传中断(客户端断开/半开连接无后续帧)必须能恢复全部服务,
// 否则会永久停在 OTA 静默(HTTPS/WS 关闭、音频/串口中止), 只能断电重启。
enum OtaState : uint8_t { OTA_ST_IDLE = 0, OTA_ST_UPLOAD = 1, OTA_ST_APPLY = 2 };
static volatile OtaState ota_state = OTA_ST_IDLE;
static volatile uint32_t ota_last_rx_ms = 0;
static uint8_t  *ota_buf       = nullptr; // PSRAM 缓冲
static size_t    ota_cap       = 0;
static size_t    ota_len       = 0;
// Flash 擦写期间 cache 被禁用, 无法从 PSRAM 读源数据 -> 必须用内部 RAM 中转。
// [v1.121] 不能在开机静态占用 16KB 内部 RAM: 实测会把 WebRTC 启动后的
// internal heap 从 36703 压到 20295, 导致 lwIP/WiFi 数据面无法分配缓冲,
// 设备虽关联 WiFi 并拿到 IP 却收不到任何包。改为 OTA 写入阶段按需动态申请,
// 此时已释放 WebRTC, 用完立即归还。
static uint8_t  *s_ota_chunk    = nullptr;
static size_t    s_ota_chunk_sz = 0;

static void ota_chunk_free() {
    if (s_ota_chunk) { free(s_ota_chunk); s_ota_chunk = nullptr; }
    s_ota_chunk_sz = 0;
}

static void ota_buf_free() {
    if (ota_buf) { free(ota_buf); ota_buf = nullptr; }
    ota_cap = ota_len = 0;
}

static bool ota_buf_reserve(size_t want) {
    if (want > OTA_BUF_MAX) return false;
    if (ota_buf && ota_cap >= want) return true;
    uint8_t *nb = (uint8_t *)ps_malloc(want);
    if (!nb) return false;
    ota_buf_free();
    ota_buf = nb;
    ota_cap = want;
    return true;
}

static bool ota_buf_append(const uint8_t *data, size_t len) {
    if (ota_len + len > OTA_BUF_MAX) return false;
    if (ota_len + len > ota_cap) {
        size_t ncap = ota_cap ? ota_cap + 256 * 1024 : (256 * 1024);
        while (ncap < ota_len + len) ncap += 256 * 1024;
        if (ncap > OTA_BUF_MAX) ncap = OTA_BUF_MAX;
        uint8_t *nb = (uint8_t *)ps_malloc(ncap);
        if (!nb) return false;
        if (ota_buf) { memcpy(nb, ota_buf, ota_len); free(ota_buf); }
        ota_buf = nb;
        ota_cap = ncap;
    }
    memcpy(ota_buf + ota_len, data, len);
    ota_len += len;
    return true;
}

// [v1.123] 统一 OTA 全服务暂停/恢复 (运行流唯一入口):
// 上传开始 -> ota_pause_all(): 停 443 TLS 监听与 WSS、停 80 WS、置全局静默
//   (状态/静噪/抓屏/WS音频/APRS/音频I2S/电台串口/WebRTC/录音全部空转)、释放 PTT;
//   仅保留 HTTP:80 的 OTA 上传通道, 保证响应能正常发出。
// 失败路径 -> ota_restore(): 一次性恢复上述全部服务; 成功 -> ESP.restart() 自然清零。
static void ota_pause_all() {
    https_server_set_paused(true);
    ws.closeAll();
    ws.enable(false);
    app_set_ota_mode(true);          // 内含 audioIO/radio/recorder/webrtc 联动与 PTT 释放
#ifdef UVK5_WEBRTC
    webrtc_bridge_on_signal("bye", "", 0);
#endif
}

static void ota_resume_all() {
    ws.enable(true);
    https_server_set_paused(false);
    app_set_ota_mode(false);
}

static void ota_restore() {
    if (ota_state == OTA_ST_IDLE && !ota_busy) return;   // 幂等: 断开回调/看门狗可能重复触发
    ota_state = OTA_ST_IDLE;
    ota_resume_all();
    ota_busy = false;
    ota_chunk_free();
    ota_buf_free();
}

static void ota_apply_task(void *) {
    // 等 HTTP 200 响应与最后一个 TCP ACK 真正发出, 再开始 Flash 擦写
    vTaskDelay(pdMS_TO_TICKS(1500));
    size_t size = ota_len;
    if (!ota_buf || size < OTA_MIN_SIZE) {
        Serial.println("[ota] 固件缓冲无效, 中止写入");
        ota_restore();
        vTaskDelete(nullptr);
        return;
    }
    // 此时全部服务已在上传开始时静默; 按需申请内部 RAM 中转块, 失败可降级到 4KB
    s_ota_chunk_sz = 16384;
    s_ota_chunk = (uint8_t *)heap_caps_malloc(s_ota_chunk_sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_ota_chunk) {
        s_ota_chunk_sz = 4096;
        s_ota_chunk = (uint8_t *)heap_caps_malloc(s_ota_chunk_sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!s_ota_chunk) {
        Serial.println("[ota] 内部 RAM 不足, 无法分配 Flash 中转块");
        ota_restore();
        vTaskDelete(nullptr);
        return;
    }
    Serial.printf("[ota] 开始写 Flash: %u 字节, 中转块=%u, heap=%u, 最大块=%u\n",
                  (unsigned)size, (unsigned)s_ota_chunk_sz, (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    bool ok = Update.begin(size);     // 已知大小 -> 分区校验与预擦除
    if (ok) {
        size_t off = 0;
        uint32_t next_log = 512 * 1024;
        while (off < size) {
            size_t n = size - off;
            if (n > s_ota_chunk_sz) n = s_ota_chunk_sz;
            memcpy(s_ota_chunk, ota_buf + off, n);   // PSRAM -> 内部 RAM
            if (Update.write(s_ota_chunk, n) != n) { ok = false; break; }
            off += n;
            if (off >= next_log) {
                Serial.printf("[ota] 写入进度 %u/%u (%.0f%%)\n",
                              (unsigned)off, (unsigned)size, 100.0f * off / size);
                next_log += 512 * 1024;
            }
            vTaskDelay(1);            // 让出 CPU, 喂任务看门狗 / 维持 Wi-Fi 任务
        }
        if (ok) ok = Update.end(true);
    }
    ota_chunk_free();
    if (!ok) {
        Update.printError(Serial);
        Serial.println("[ota] Flash 写入失败, 恢复设备运行");
        ota_restore();
        vTaskDelete(nullptr);
        return;
    }
    Serial.println("[ota] Flash 写入成功, 重启中...");
    ota_buf_free();
    ESP.restart();
}

static void handle_ota_finish(AsyncWebServerRequest *request) {
    if (ota_bad_token) {
        ota_bad_token = false;
        ota_restore();
        request->send(401, "text/plain", "bad token");
        return;
    }
    bool ok = !ota_err && ota_buf && ota_len >= OTA_MIN_SIZE;
    if (!ok) {
        Serial.printf("[ota] 上传校验失败: err=%d len=%u, 未写 Flash\n",
                      (int)ota_err, (unsigned)ota_len);
        AsyncWebServerResponse *res = request->beginResponse(400, "text/plain", "FAIL");
        res->addHeader("Connection", "close");
        request->send(res);
        ota_restore();
        return;
    }
    // 先切 APPLY 再建任务: 之后连接关闭触发的 onDisconnect 不得把正在写 Flash 的服务恢复。
    ota_state = OTA_ST_APPLY;
    ota_busy = true;
    if (xTaskCreate(ota_apply_task, "uvk5_ota", 8192, nullptr, 1, nullptr) != pdPASS) {
        Serial.println("[ota] 写入任务创建失败(内部 RAM 不足), 恢复服务");
        ota_restore();
        AsyncWebServerResponse *res = request->beginResponse(500, "text/plain", "NO_MEM");
        res->addHeader("Connection", "close");
        request->send(res);
        return;
    }
    AsyncWebServerResponse *res = request->beginResponse(200, "text/plain", "OK");
    res->addHeader("Connection", "close");
    request->send(res);
}

static void handle_ota_upload(AsyncWebServerRequest *request, String filename,
                              size_t index, uint8_t *data, size_t len, bool final) {
    ota_last_rx_ms = millis();   // 看门狗: 每收到一个分块都续期
    if (index == 0) {
        ota_buf_free();
        ota_bad_token = false;
        ota_err = false;
        ota_busy = true;
        ota_state = OTA_ST_UPLOAD;
        ota_last_rx_ms = millis();
        String tok = request->getParam("token") ? request->getParam("token")->value() : String("");
        if (tok != wifiPortal.get_token()) {
            ota_bad_token = true;
            Serial.println("[ota] 口令错误, 拒绝升级");
            return;
        }
        Serial.printf("[ota] 开始接收: %s (Content-Length=%u)\n",
                      filename.c_str(), (unsigned)request->contentLength());
        size_t cl = request->contentLength();
        if (cl > 0 && !ota_buf_reserve(cl > OTA_BUF_MAX ? OTA_BUF_MAX : cl)) {
            ota_err = true;
            Serial.printf("[ota] PSRAM 预分配失败: %u 字节\n", (unsigned)cl);
        }
        ota_pause_all();
    }
    if (ota_bad_token || ota_err) return;
    if (len && !ota_buf_append(data, len)) {
        ota_err = true;
        Serial.println("[ota] PSRAM 缓冲不足, 中止接收");
    }
    if (final) {
        Serial.printf("[ota] 接收结束: %u 字节, 错误=%d\n",
                      (unsigned)ota_len, (int)ota_err);
    }
}

// [v1.135] OTA 上传看门狗 (主循环调用): 半开连接(客户端消失但 TCP 未断)也能恢复全部服务。
void web_ota_tick() {
    if (ota_state == OTA_ST_UPLOAD && ota_busy &&
        (uint32_t)(millis() - ota_last_rx_ms) > 20000UL) {
        Serial.println("[ota] 上传 20s 无数据, 中止升级并恢复全部服务");
        ota_restore();
    }
}

void web_init() {
    ws.onEvent(on_ws_event);
    // lcd 镜像帧 (~1.6KB @ ~1.4Hz) 短时积压会打满默认 8 条的发送队列,
    // 队列上限由编译期宏 WS_MAX_QUEUED_MESSAGES 控制 (见 platformio.ini)
    server.addHandler(&ws);

    server.on("/api/reboot", HTTP_POST, handle_api_reboot);
    server.on("/api/state", HTTP_GET, handle_api_state);
    server.on("/api/scan", HTTP_GET, handle_api_scan);
    server.on("/api/known", HTTP_GET, handle_api_known);
    server.on("/api/wifi_reset", HTTP_POST, handle_api_wifi_reset);
    server.on("/api/wifi", HTTP_POST,
              [](AsyncWebServerRequest *req) {},
              nullptr,
              [](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t idx, size_t tot) {
                  handle_api_wifi(req, data, len, idx, tot);
              });
    server.on("/api/forget", HTTP_POST,
              [](AsyncWebServerRequest *req) {},
              nullptr,
              [](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t idx, size_t tot) {
                  handle_api_forget(req, data, len, idx, tot);
              });
    server.on("/api/ota", HTTP_POST,
              [](AsyncWebServerRequest *req) {
                  // [v1.135] 上传中途客户端断开: 必须恢复 OTA 暂停的全部服务,
                  // 否则永久卡在静默状态 (HTTPS/WS 关、音频/串口中止)。
                  req->onDisconnect([]() {
                      if (ota_state == OTA_ST_UPLOAD) {
                          Serial.println("[ota] 客户端中断上传, 恢复全部服务");
                          ota_restore();
                      }
                  });
                  handle_ota_finish(req);
              },
              handle_ota_upload);

    server.onNotFound(http_not_found);
    server.begin();
    Serial.println("[web] HTTP:80 + WS:/ws 已启动");
}

// 仅向已认证客户端广播; 未认证(停留在登录页)的客户端不接收音频/状态,
// 否则队列很快溢出导致 AsyncWebSocket 主动断开该客户端 (浏览器侧仍显示已连接 -> 僵尸连接)
static bool client_authed(AsyncWebSocketClient *c) {
    ws_client_t *w = (ws_client_t *)c->_tempObject;
    return w && w->authed;
}

void ws_send_text_all(const char *json) {
    if (ota_busy) return;   // [v1.120] OTA 期间不推送状态/屏幕帧
    // 状态广播: 队列满或拥塞时跳过, 避免触发库的 "Too many messages queued" 刷屏
    // (canSend() 只管 TCP 层, 必须叠加 queueIsFull() 管队列层)
    for (auto &c : ws.getClients()) {
        if (c.status() == WS_CONNECTED && client_authed(&c) &&
            !c.queueIsFull() && c.canSend()) c.text(json);
    }
    tls_ws_send_text_all(json);      // 同步转发给 TLS(WSS) 客户端
}

void ws_send_bin_all(const uint8_t *data, size_t len) {
    if (ota_busy) return;   // [v1.120] OTA 期间不推送实时音频
    // 实时音频帧: 客户端队列满时直接丢帧, 不排队 (队列层守卫, 同上)
    for (auto &c : ws.getClients()) {
        if (c.status() == WS_CONNECTED && client_authed(&c) &&
            !c.queueIsFull() && c.canSend()) c.binary((uint8_t *)data, len);
    }
    tls_ws_send_bin_all(data, len);  // 同步转发给 TLS(WSS) 客户端
}

bool ws_has_clients() { return ws.count() > 0 || tls_ws_has_clients(); }

void ws_send_audio_all(const uint8_t *data, size_t len) {
    if (ota_busy) return;
    for (auto &c : ws.getClients()) {
        if (c.status() == WS_CONNECTED && client_authed(&c) &&
            !c.queueIsFull() && c.canSend()) c.binary((uint8_t *)data, len);
    }
    tls_ws_send_audio_all(data, len);   // TLS 侧按归属会话过滤
}

bool ws_has_audio_clients() { return ws.count() > 0 || tls_ws_has_audio_client(); }
