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
            // 安全: 发射者客户端崩溃/断网时立即松开 PTT
            app_release_ptt("客户端断开", client->id());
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

// ---- OTA 固件升级 ----
static bool ota_bad_token = false;

static void handle_ota_finish(AsyncWebServerRequest *request) {
    if (ota_bad_token) {
        request->send(401, "text/plain", "bad token");
        return;
    }
    bool ok = !Update.hasError();
    AsyncWebServerResponse *res = request->beginResponse(200, "text/plain", ok ? "OK" : "FAIL");
    res->addHeader("Connection", "close");
    request->send(res);
    if (ok) {
        Serial.println("[ota] 升级成功, 重启中...");
        xTaskCreate(reboot_task, "uvk5_reboot", 3072, nullptr, 1, nullptr);
    } else {
        Serial.println("[ota] 升级失败, 恢复录音");
        recorder.pause(false);   // 失败则恢复, 设备继续运行
    }
}

static void handle_ota_upload(AsyncWebServerRequest *request, String filename,
                              size_t index, uint8_t *data, size_t len, bool final) {
    if (index == 0) {
        String tok = request->getParam("token") ? request->getParam("token")->value() : String("");
        if (tok != wifiPortal.get_token()) {
            ota_bad_token = true;
            Serial.println("[ota] 口令错误, 拒绝升级");
            return;
        }
        ota_bad_token = false;
        Serial.printf("[ota] 开始接收: %s\n", filename.c_str());
        recorder.pause(true);   // 升级期间暂停录音写盘, 避免与 Flash 擦写并发
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) Update.printError(Serial);
    }
    if (ota_bad_token) return;
    if (Update.isRunning() && len) {
        if (Update.write(data, len) != len) Update.printError(Serial);
    }
    if (final && !ota_bad_token) {
        if (Update.end(true)) Serial.printf("[ota] 接收完成: %u 字节\n", (unsigned)(index + len));
        else Update.printError(Serial);
    }
}

void web_init() {
    ws.onEvent(on_ws_event);
    // lcd 镜像帧 (~1.6KB @ ~1.4Hz) 短时积压会打满默认 8 条的发送队列,
    // 队列上限由编译期宏 WS_MAX_QUEUED_MESSAGES 控制 (见 platformio.ini)
    server.addHandler(&ws);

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
    server.on("/api/ota", HTTP_POST, handle_ota_finish, handle_ota_upload);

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
    // 状态广播: 队列满或拥塞时跳过, 避免触发库的 "Too many messages queued" 刷屏
    // (canSend() 只管 TCP 层, 必须叠加 queueIsFull() 管队列层)
    for (auto &c : ws.getClients()) {
        if (c.status() == WS_CONNECTED && client_authed(&c) &&
            !c.queueIsFull() && c.canSend()) c.text(json);
    }
    tls_ws_send_text_all(json);      // 同步转发给 TLS(WSS) 客户端
}

void ws_send_bin_all(const uint8_t *data, size_t len) {
    // 实时音频帧: 客户端队列满时直接丢帧, 不排队 (队列层守卫, 同上)
    for (auto &c : ws.getClients()) {
        if (c.status() == WS_CONNECTED && client_authed(&c) &&
            !c.queueIsFull() && c.canSend()) c.binary((uint8_t *)data, len);
    }
    tls_ws_send_bin_all(data, len);  // 同步转发给 TLS(WSS) 客户端
}

bool ws_has_clients() { return ws.count() > 0 || tls_ws_has_clients(); }
