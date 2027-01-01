#pragma once
// Host adapter: maps our NVS-backed APRS-IS settings onto the config shape
// expected by oumike/platy-aprs src/net/aprs_is.cpp (GPL-3.0).
#include <Arduino.h>
#include <stdint.h>

struct Config {
    bool aprsIsEnabled = false;
    bool aprsIsIgate = true;    // RF -> APRS-IS
    bool aprsIsSelf = true;     // our own beacon -> APRS-IS (TCPIP*)
    String aprsIsServer = "asia.aprs2.net";
    uint16_t aprsIsPort = 14580;
    String aprsIsFilter = "";
    String callsign = "N0CALL";
    uint8_t ssid = 0;
    int passcode = -1;          // -1 = read-only until valid callsign/passcode set

    String fullCallsign() const {
        String c = callsign;
        c.toUpperCase();
        if (ssid) c += "-" + String(ssid);
        return c;
    }
    int effectivePasscode() const { return passcode; }
};

extern Config g_config;
