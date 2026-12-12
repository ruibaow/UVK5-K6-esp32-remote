#pragma once
#include <Arduino.h>

class WifiPortal {
public:
    // 从 NVS 读取配置, 逐个尝试已保存的 WiFi; 全部失败或未配置则开启 AP 配置门户
    void begin();

    // 保存一个 WiFi (仅写 NVS, 由调用方重启后生效). 已存在则提到最前并更新密码
    bool save_config(const String &ssid, const String &pass,
                     const String &token, const String &hostname);

    // 清除全部 WiFi 配置 (重启后回到配置热点)
    void clear_config();
    // 删除某个已保存的 WiFi
    void forget(const String &ssid);

    bool is_configured();
    bool is_sta_connected();
    bool is_ap_active();

    String get_ssid();
    String get_token();
    String get_hostname();
    String local_ip();
    String ap_ssid();
    String mode_desc();

    // 现场扫描附近 WiFi (约 2~3 秒, 期间热点可能短暂失联; 应尽量在开热点前调用)
    String scan_networks_json();
    // 开机缓存的扫描结果 (点扫描按钮时直接返回, 不占用射频, 不会让手机掉线)
    String cached_scan_json();
    // 已保存的 WiFi 列表 [{ssid, active}] (不含密码)
    String known_json();

    // 供 portal 页面调用
    void loop();

private:
    void load();
    void save_list();
    bool connect_all(uint32_t per_timeout_ms);
    void start_ap();

    static const int MAX_WIFI = 5;
    struct Cred { String ssid, pass; };
    Cred _nets[MAX_WIFI];
    int _count = 0;

    String _ssid, _token, _hostname, _scan_json;
    bool _mdns_ok = false;
};

extern WifiPortal wifiPortal;
