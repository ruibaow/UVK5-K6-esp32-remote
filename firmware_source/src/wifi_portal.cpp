#include "wifi_portal.h"
#include <WiFi.h>
#include <WiFiUdp.h>
#include <ESPmDNS.h>
#include <Preferences.h>

WifiPortal wifiPortal;

#define NVS_NAMESPACE "uvk5"

// SSID 里可能含引号/反斜杠, 做 JSON 转义
static String json_escape(const String &s) {
    String o;
    o.reserve(s.length() + 8);
    for (size_t i = 0; i < s.length(); i++) {
        char c = s[i];
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if ((uint8_t)c >= 0x20) o += c;   // 丢弃控制字符
    }
    return o;
}

// ---------------- NVS ----------------

void WifiPortal::load() {
    Preferences pref;
    pref.begin(NVS_NAMESPACE, true);
    _token = pref.getString("token", "uvk5admin");
    _hostname = pref.getString("hostname", "uvk5");

    _count = pref.getInt("wcount", 0);
    if (_count < 0) _count = 0;
    if (_count > MAX_WIFI) _count = MAX_WIFI;
    for (int i = 0; i < _count; i++) {
        char ks[8], kp[8];
        snprintf(ks, sizeof(ks), "w%ds", i);
        snprintf(kp, sizeof(kp), "w%dp", i);
        _nets[i].ssid = pref.getString(ks, "");
        _nets[i].pass = pref.getString(kp, "");
    }

    // 兼容旧版单一 "ssid"/"pass" 存储, 自动迁移成列表
    bool migrate = false;
    if (_count == 0) {
        String s = pref.getString("ssid", "");
        if (s.length()) {
            _nets[0].ssid = s;
            _nets[0].pass = pref.getString("pass", "");
            _count = 1;
            migrate = true;
        }
    }
    pref.end();

    if (_hostname.isEmpty()) _hostname = "uvk5";
    if (migrate) save_list();       // 写回新格式
    _ssid = _count > 0 ? _nets[0].ssid : String("");
}

void WifiPortal::save_list() {
    Preferences pref;
    pref.begin(NVS_NAMESPACE, false);
    pref.putInt("wcount", _count);
    for (int i = 0; i < MAX_WIFI; i++) {
        char ks[8], kp[8];
        snprintf(ks, sizeof(ks), "w%ds", i);
        snprintf(kp, sizeof(kp), "w%dp", i);
        if (i < _count) {
            pref.putString(ks, _nets[i].ssid);
            pref.putString(kp, _nets[i].pass);
        } else {
            pref.remove(ks);
            pref.remove(kp);
        }
    }
    pref.end();
}

bool WifiPortal::save_config(const String &ssid, const String &pass,
                             const String &token, const String &hostname) {
    if (ssid.isEmpty()) return false;

    // 已在列表中 -> 提到最前; 否则插到最前 (最近填写的优先尝试)
    int found = -1;
    for (int i = 0; i < _count; i++) {
        if (_nets[i].ssid == ssid) { found = i; break; }
    }
    if (found < 0) {
        if (_count < MAX_WIFI) _count++;
        found = _count - 1;
    }
    Cred c; c.ssid = ssid; c.pass = pass;
    for (int j = found; j > 0; j--) _nets[j] = _nets[j - 1];
    _nets[0] = c;

    Preferences pref;
    pref.begin(NVS_NAMESPACE, false);
    pref.putString("token", token.isEmpty() ? "uvk5admin" : token);
    pref.putString("hostname", hostname.isEmpty() ? "uvk5" : hostname);
    pref.end();
    _token = token.isEmpty() ? "uvk5admin" : token;
    _hostname = hostname.isEmpty() ? "uvk5" : hostname;

    save_list();
    _ssid = ssid;

    // 注意: 这里只写 NVS, 不立刻切换 WiFi.
    // 由调用方先把 HTTP 响应发回浏览器, 再重启设备去连接新 WiFi,
    // 否则关掉热点会切断正在等待响应的连接, 浏览器就会误报"请求失败".
    return true;
}

void WifiPortal::forget(const String &ssid) {
    int k = -1;
    for (int i = 0; i < _count; i++) {
        if (_nets[i].ssid == ssid) { k = i; break; }
    }
    if (k < 0) return;
    for (int j = k; j < _count - 1; j++) _nets[j] = _nets[j + 1];
    _count--;
    _nets[_count].ssid = "";
    _nets[_count].pass = "";
    save_list();
    _ssid = _count > 0 ? _nets[0].ssid : String("");
}

void WifiPortal::clear_config() {
    _count = 0;
    _ssid = "";
    Preferences pref;
    pref.begin(NVS_NAMESPACE, false);
    pref.putInt("wcount", 0);
    for (int i = 0; i < MAX_WIFI; i++) {
        char ks[8], kp[8];
        snprintf(ks, sizeof(ks), "w%ds", i);
        snprintf(kp, sizeof(kp), "w%dp", i);
        pref.remove(ks);
        pref.remove(kp);
    }
    pref.remove("ssid");
    pref.remove("pass");
    pref.remove("configured");
    pref.end();
}

// ---------------- 状态 ----------------

bool WifiPortal::is_configured() { return _count > 0; }
bool WifiPortal::is_sta_connected() { return WiFi.status() == WL_CONNECTED; }
bool WifiPortal::is_ap_active() { return WiFi.getMode() & WIFI_AP; }

String WifiPortal::get_ssid() { return _ssid; }
String WifiPortal::get_token() { return _token; }
String WifiPortal::get_hostname() { return _hostname; }
String WifiPortal::local_ip() { return is_sta_connected() ? WiFi.localIP().toString() : String(""); }

String WifiPortal::ap_ssid() {
    uint8_t mac[6];
    WiFi.macAddress(mac);
    char buf[16];
    snprintf(buf, sizeof(buf), "UVK5-%02X%02X", mac[4], mac[5]);
    return String(buf);
}

String WifiPortal::mode_desc() {
    if (is_sta_connected()) return "STA: " + WiFi.localIP().toString();
    if (is_ap_active()) return "AP: " + ap_ssid();
    return "无网络";
}

// ---------------- 扫描 ----------------

String WifiPortal::scan_networks_json() {
    // 扫描需要 STA 使能; AP 门户下切到 AP_STA (保持热点不掉线)
    if (!(WiFi.getMode() & WIFI_STA)) {
        WiFi.mode(WIFI_AP_STA);
    }
    int n = WiFi.scanNetworks(false, true);    // 同步扫描, 含隐藏网络
    String json = "[";
    bool first = true;
    for (int i = 0; i < n; i++) {
        String ssid = WiFi.SSID(i);
        if (ssid.isEmpty()) continue;          // 跳过隐藏 SSID
        if (!first) json += ",";
        first = false;
        json += "{\"ssid\":\"" + json_escape(ssid) + "\",\"rssi\":" + String(WiFi.RSSI(i)) +
                ",\"enc\":" + String(WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? 0 : 1) + "}";
    }
    json += "]";
    WiFi.scanDelete();                          // 释放扫描结果内存
    Serial.printf("[wifi] 扫描到 %d 个网络\n", n);
    return json;
}

String WifiPortal::cached_scan_json() { return _scan_json; }

String WifiPortal::known_json() {
    String cur = is_sta_connected() ? WiFi.SSID() : String("");
    String j = "[";
    for (int i = 0; i < _count; i++) {
        if (i) j += ",";
        j += "{\"ssid\":\"" + json_escape(_nets[i].ssid) + "\",\"active\":" +
             String(_nets[i].ssid == cur ? "true" : "false") + "}";
    }
    j += "]";
    return j;
}

// ---------------- 连接 ----------------

bool WifiPortal::connect_all(uint32_t per_timeout_ms) {
    for (int i = 0; i < _count; i++) {
        Serial.printf("[wifi] 尝试连接 (%d/%d): %s\n", i + 1, _count, _nets[i].ssid.c_str());
        WiFi.begin(_nets[i].ssid.c_str(), _nets[i].pass.c_str());
        uint32_t start = millis();
        while (WiFi.status() != WL_CONNECTED && millis() - start < per_timeout_ms) {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        if (WiFi.status() == WL_CONNECTED) {
            _ssid = _nets[i].ssid;
            return true;
        }
        WiFi.disconnect();
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    return false;
}

void WifiPortal::begin() {
    load();
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.setSleep(false);              // 关调制解调器省电: 重下行后数据通路假死的头号嫌疑

    bool ok = false;
    if (is_configured()) {
        ok = connect_all(10000);   // 逐个尝试已保存的 WiFi
    }
    if (!ok && !is_sta_connected()) {
        // 关键: 趁热点尚未开启、还没有客户端连接时先扫描并缓存.
        // 这样客户端点"扫描"只是读缓存, 射频不跳频, 手机不会掉线.
        _scan_json = scan_networks_json();
        start_ap();
    }

    if (is_sta_connected()) {
        MDNS.begin(_hostname.c_str());
        MDNS.addService("http", "tcp", 80);
        _mdns_ok = true;
        Serial.printf("[wifi] STA 已连接: %s\n", WiFi.localIP().toString().c_str());
    }
}

void WifiPortal::start_ap() {
    String ssid = ap_ssid();
    // AP_STA: 既能开热点, 又能扫描/连接家里 WiFi
    WiFi.mode(WIFI_AP_STA);
    WiFi.setSleep(false);
    WiFi.softAP(ssid.c_str());
    delay(200);
    Serial.printf("[wifi] AP 模式: %s  IP: %s\n",
                  ssid.c_str(), WiFi.softAPIP().toString().c_str());
    if (!_mdns_ok) {
        MDNS.begin(_hostname.c_str());
        MDNS.addService("http", "tcp", 80);
        _mdns_ok = true;
    }
}

void WifiPortal::loop() {
    // STA 掉线自动重连 (路由器重启后必须能自愈)
    // 分级策略: 前 3 次用轻量 reconnect(); 若 60 秒内仍连不上,
    // 说明 IDF 的 reconnect 在这轮失败状态下不生效 -> 用保存的凭据强制 begin()。
    static uint32_t last = 0;
    static uint32_t down_since = 0;
    static int retry = 0;
    if (!is_configured()) return;
    if (is_sta_connected()) {
        if (down_since) { down_since = 0; retry = 0; }   // 恢复, 复位计数
        return;
    }
    if (!down_since) down_since = millis();
    uint32_t down_ms = millis() - down_since;

    // v1.69: 运行中掉线兜底 —— 连续 90 秒仍连不上原 WiFi 且配网热点未开时,
    // 自动开启 UVK5-XXXX 配网热点, 让 WebUI/APK 重新能进入配网页重设 WiFi。
    // 不 clear_config(): 保留原凭据, STA 仍在后台继续重连; 路由器一旦恢复即可自愈。
    // 仅当 genuinely 长时间失联才开热点, 避开路由器重启的短暂波动。
    if (down_ms > 90000 && !is_ap_active()) {
        Serial.println("[wifi] 掉线超90秒, 自动开启配网热点 (原STA凭据保留, 后台继续重连)");
        start_ap();
    }

    if (millis() - last <= 20000) return;
    last = millis();
    retry++;
    if (retry >= 3 && down_ms > 60000 && _count > 0) {
        // 强制重连: reconnect() 在 WL_DISCONNECTED 卡死时不重新发起扫描
        Serial.printf("[wifi] 强制重连 begin(%s), 掉线 %lu ms\n",
                      _nets[0].ssid.c_str(), (unsigned long)down_ms);
        WiFi.disconnect();
        delay(100);
        WiFi.begin(_nets[0].ssid.c_str(), _nets[0].pass.c_str());
        retry = 0;
    } else {
        Serial.printf("[wifi] 掉线重连 #%d (%lu ms)\n", retry, (unsigned long)down_ms);
        WiFi.reconnect();
    }
}
