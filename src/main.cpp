/*
 * ESP32 Tailscale Wake on LAN Bridge (Arduino framework)
 *
 * Joins your home WiFi and Tailscale tailnet so you can wake LAN devices
 * over mobile data via browser UI (HTTP port 80) or UDP (ports 9 and 9999).
 */

#include <Arduino.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <WiFi.h>
#include <ctype.h>
#include <errno.h>
#include <esp_log.h>
#include <freertos/semphr.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>
#include <nvs_flash.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "ts.h"

#ifndef ENABLE_SERIAL_LOGS
#define ENABLE_SERIAL_LOGS 0
#endif

#if ENABLE_SERIAL_LOGS
#define SERIAL_PRINTLN(...)  Serial.println(__VA_ARGS__)
#define SERIAL_PRINTF(...)   Serial.printf(__VA_ARGS__)
#else
#define SERIAL_PRINTLN(...)  do {} while (0)
#define SERIAL_PRINTF(...)   do {} while (0)
#endif

// Give Arduino loopTask extra stack for mbedTLS / coordination handshakes
SET_LOOP_TASK_STACK_SIZE(12 * 1024);

static Preferences prefs;
static SemaphoreHandle_t g_prefs_mutex = nullptr;
static ts_t *g_ts = nullptr;
static TaskHandle_t g_wol_task = nullptr;

static String g_wifi_ssid;
static String g_wifi_pass;
static String g_ts_key;
static String g_ts_name;
static String g_target_name;
static String g_default_mac;
static bool g_wifi_from_nvs = false;

static volatile bool g_tailscale_connected = false;
static unsigned long g_last_led_ms = 0;
static bool g_led_state = false;
#if ENABLE_SERIAL_LOGS
static String g_serial_line;
#endif

static constexpr int MAX_WIFI_SCAN_RESULTS = 15;
struct WifiScanEntry {
    char ssid[33];
    int32_t rssi;
    bool encrypted;
};

static WifiScanEntry *g_scan_cache = nullptr;
static int g_scan_count = 0;
static bool g_scan_cache_ready = false;
static uint32_t g_ap_deadline_ms = 0;
static bool g_ap_extended = false;
static bool g_ap_skip_requested = false;

static void prefsLock() {
    if (g_prefs_mutex) xSemaphoreTake(g_prefs_mutex, portMAX_DELAY);
}

static void prefsUnlock() {
    if (g_prefs_mutex) xSemaphoreGive(g_prefs_mutex);
}

static void saveWifiCredentials(const String &ssid, const String &pass, bool set_skip_ap) {
    prefsLock();
    prefs.putString("ssid", ssid);
    prefs.putString("pass", pass);
    if (set_skip_ap) {
        prefs.putBool("skip_ap", true);
    }
    prefsUnlock();
}

static bool consumeSkipApFlag() {
    prefsLock();
    bool skip = prefs.getBool("skip_ap", false);
    if (skip) {
        prefs.putBool("skip_ap", false);
    }
    prefsUnlock();
    return skip;
}

/* MAC parsing and formatting */

static int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool parseMacAddress(const char *str, uint8_t mac[6]) {
    if (!str) return false;

    // Skip leading whitespace
    while (*str && isspace((unsigned char)*str)) str++;

    // Try colon or dash separated: AA:BB:CC:DD:EE:FF or AA-BB-CC-DD-EE-FF
    unsigned int b[6];
    if (sscanf(str, "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6 ||
        sscanf(str, "%2x-%2x-%2x-%2x-%2x-%2x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
        for (int i = 0; i < 6; i++) mac[i] = static_cast<uint8_t>(b[i]);
        return true;
    }

    // Try compact 12 hex char format: AABBCCDDEEFF
    int count = 0;
    uint8_t tmp[6] = {0};
    for (size_t i = 0; str[i] != '\0' && count < 12; i++) {
        if (isspace((unsigned char)str[i])) break;
        int v = hexVal(str[i]);
        if (v < 0) return false;
        if (count % 2 == 0) {
            tmp[count / 2] = static_cast<uint8_t>(v << 4);
        } else {
            tmp[count / 2] |= static_cast<uint8_t>(v);
        }
        count++;
    }
    if (count == 12) {
        memcpy(mac, tmp, 6);
        return true;
    }
    return false;
}

static void formatMac(const uint8_t mac[6], char out[18]) {
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void flashLed(int times, int on_ms = 60, int off_ms = 60) {
    for (int i = 0; i < times; i++) {
        digitalWrite(STATUS_LED_PIN, HIGH);
        delay(on_ms);
        digitalWrite(STATUS_LED_PIN, LOW);
        if (i + 1 < times) delay(off_ms);
    }
}

/* Wake on LAN UDP broadcaster (bound to WiFi STA interface) */

static bool sendWolMagicPacket(const uint8_t mac[6]) {
    if (WiFi.status() != WL_CONNECTED) {
        SERIAL_PRINTLN("[WoL] Cannot send magic packet: Wi-Fi is not connected.");
        return false;
    }

    uint8_t pkt[102];
    memset(pkt, 0xFF, 6);
    for (int i = 0; i < 16; i++) {
        memcpy(pkt + 6 + i * 6, mac, 6);
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        SERIAL_PRINTF("[WoL] socket() failed: errno=%d\n", errno);
        return false;
    }

    int bcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    // Bind explicitly to the home WiFi STA IP so lwIP sends the broadcast over
    // WiFi instead of routing out the WireGuard interface.
    IPAddress localIp = WiFi.localIP();
    struct sockaddr_in src = {};
    src.sin_family = AF_INET;
    src.sin_port = htons(0);
    src.sin_addr.s_addr = static_cast<uint32_t>(localIp);
    if (bind(sock, reinterpret_cast<struct sockaddr *>(&src), sizeof(src)) < 0) {
        SERIAL_PRINTF("[WoL] bind() warning: errno=%d\n", errno);
    }

    // Compute subnet broadcast (e.g., 192.168.1.255) alongside 255.255.255.255
    IPAddress mask = WiFi.subnetMask();
    uint32_t local_u32 = static_cast<uint32_t>(localIp);
    uint32_t mask_u32 = static_cast<uint32_t>(mask);
    uint32_t subnet_bcast = (local_u32 & mask_u32) | (~mask_u32);

    const uint32_t targets[2] = {subnet_bcast, INADDR_BROADCAST};
    bool any_sent = false;

    for (int i = 0; i < 2; i++) {
        if (i == 1 && targets[1] == targets[0]) continue;
        struct sockaddr_in dest = {};
        dest.sin_family = AF_INET;
        dest.sin_port = htons(WOL_STANDARD_PORT);
        dest.sin_addr.s_addr = targets[i];

        ssize_t sent = sendto(sock, pkt, sizeof(pkt), 0,
                              reinterpret_cast<struct sockaddr *>(&dest), sizeof(dest));
        if (sent == sizeof(pkt)) {
            any_sent = true;
        } else {
            SERIAL_PRINTF("[WoL] sendto failed (target=%d errno=%d)\n", i, errno);
        }
    }

    close(sock);

    if (any_sent) {
        char mac_str[18];
        formatMac(mac, mac_str);
        IPAddress bcast_ip(subnet_bcast);
        SERIAL_PRINTF("[WoL] Magic packet broadcast for %s (subnet=%s & 255.255.255.255, port %d)\n",
                      mac_str, bcast_ip.toString().c_str(), WOL_STANDARD_PORT);
        flashLed(3);
    }

    return any_sent;
}

/* Incoming UDP WoL and command parser */

static bool extractMagicPacketMac(const uint8_t *data, size_t len, uint8_t mac[6]) {
    if (len < 102) return false;
    for (int i = 0; i < 6; i++) {
        if (data[i] != 0xFF) return false;
    }
    // Verify at least 16 repetitions of the MAC address starting at byte 6
    const uint8_t *candidate = data + 6;
    for (int r = 1; r < 16; r++) {
        if (memcmp(candidate, data + 6 + r * 6, 6) != 0) {
            return false;
        }
    }
    memcpy(mac, candidate, 6);
    return true;
}

static void handleIncomingUdpPacket(ts_udp_socket_t *sock, uint32_t src_ip, uint16_t src_port,
                                    const uint8_t *data, size_t len) {
    char src_str[16];
    ts_vpn_ip_to_str(src_ip, src_str);

    // 1. Check if payload is a standard 102-byte WoL Magic Packet
    uint8_t mac[6];
    if (extractMagicPacketMac(data, len, mac)) {
        char mac_str[18];
        formatMac(mac, mac_str);
        SERIAL_PRINTF("[Tailscale] Received WoL magic packet from %s:%u for %s\n",
                      src_str, src_port, mac_str);
        bool ok = sendWolMagicPacket(mac);
        char reply[48];
        snprintf(reply, sizeof(reply), "%s %s", ok ? "OK WOL" : "ERR WOL", mac_str);
        ts_udp_send(sock, src_ip, src_port, reply, strlen(reply));
        return;
    }

    // 2. Otherwise parse as text command
    char text[128];
    size_t copy_len = (len < sizeof(text) - 1) ? len : (sizeof(text) - 1);
    memcpy(text, data, copy_len);
    text[copy_len] = '\0';

    // Trim trailing CR/LF/spaces
    while (copy_len > 0 && isspace((unsigned char)text[copy_len - 1])) {
        text[--copy_len] = '\0';
    }
    char *cmd = text;
    while (*cmd && isspace((unsigned char)*cmd)) cmd++;

    SERIAL_PRINTF("[Tailscale] Received command from %s:%u -> '%s'\n", src_str, src_port, cmd);

    if (strcasecmp(cmd, "ping") == 0) {
        const char pong[] = "pong";
        ts_udp_send(sock, src_ip, src_port, pong, sizeof(pong) - 1);
        return;
    }

    const char *mac_arg = cmd;
    if (strncasecmp(cmd, "wake", 4) == 0 && (cmd[4] == '\0' || isspace((unsigned char)cmd[4]))) {
        mac_arg = cmd + 4;
        while (*mac_arg && isspace((unsigned char)*mac_arg)) mac_arg++;
    } else if (strncasecmp(cmd, "wol", 3) == 0 && (cmd[3] == '\0' || isspace((unsigned char)cmd[3]))) {
        mac_arg = cmd + 3;
        while (*mac_arg && isspace((unsigned char)*mac_arg)) mac_arg++;
    }

    if (*mac_arg == '\0' && g_default_mac.length() > 0) {
        mac_arg = g_default_mac.c_str();
    }

    if (parseMacAddress(mac_arg, mac)) {
        char mac_str[18];
        formatMac(mac, mac_str);
        bool ok = sendWolMagicPacket(mac);
        char reply[48];
        snprintf(reply, sizeof(reply), "%s %s", ok ? "OK WOL" : "ERR WOL", mac_str);
        ts_udp_send(sock, src_ip, src_port, reply, strlen(reply));
    } else {
        const char err[] = "ERR invalid MAC. Send AA:BB:CC:DD:EE:FF, 'wake <MAC>', or a WoL magic packet.";
        ts_udp_send(sock, src_ip, src_port, err, sizeof(err) - 1);
    }
}

/* Browser HTTP server (TCP port 80 over Tailscale and LAN) */

static void escapeHtmlText(const char *src, char *dst, size_t dst_len) {
    if (!dst || dst_len == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 6 < dst_len; i++) {
        char c = src[i];
        if (c == '&') {
            memcpy(dst + j, "&amp;", 5); j += 5;
        } else if (c == '<') {
            memcpy(dst + j, "&lt;", 4); j += 4;
        } else if (c == '>') {
            memcpy(dst + j, "&gt;", 4); j += 4;
        } else if (c == '"') {
            memcpy(dst + j, "&quot;", 6); j += 6;
        } else if (c == '\'') {
            memcpy(dst + j, "&#39;", 5); j += 5;
        } else {
            dst[j++] = c;
        }
    }
    dst[j] = '\0';
}

static void urlDecodeInPlace(char *s) {
    char *dst = s;
    for (const char *src = s; *src != '\0'; src++) {
        if (*src == '+') {
            *dst++ = ' ';
        } else if (*src == '%' && src[1] != '\0' && src[2] != '\0') {
            int hi = hexVal(src[1]);
            int lo = hexVal(src[2]);
            if (hi >= 0 && lo >= 0) {
                *dst++ = static_cast<char>((hi << 4) | lo);
                src += 2;
                continue;
            }
            *dst++ = *src;
        } else {
            *dst++ = *src;
        }
    }
    *dst = '\0';
}

static bool extractQueryParam(const char *query, const char *key, char *out, size_t out_len) {
    if (!query || !key || !out || out_len == 0) return false;
    size_t key_len = strlen(key);
    const char *p = query;
    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? static_cast<size_t>(amp - p) : strlen(p);
        if (seg_len > key_len && strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            const char *val = p + key_len + 1;
            size_t val_len = seg_len - (key_len + 1);
            if (val_len >= out_len) val_len = out_len - 1;
            memcpy(out, val, val_len);
            out[val_len] = '\0';
            urlDecodeInPlace(out);
            return true;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

static void sendAllTcp(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

static void sendHttpPage(int client_fd, int status_code, const char *status_msg,
                         bool is_error, const char *prefill_mac) {
    static char body[1152];
    static char resp[1360];

    // Keep reflected MAC strictly safe for HTML attribute interpolation
    char safe_mac[32] = "";
    if (prefill_mac) {
        size_t j = 0;
        for (size_t i = 0; prefill_mac[i] != '\0' && j < sizeof(safe_mac) - 1; i++) {
            char c = prefill_mac[i];
            if (isxdigit(static_cast<unsigned char>(c)) || c == ':' || c == '-') {
                safe_mac[j++] = c;
            }
        }
        safe_mac[j] = '\0';
    }

    char safe_name[96] = "Default Device";
    if (g_target_name.length() > 0) {
        escapeHtmlText(g_target_name.c_str(), safe_name, sizeof(safe_name));
    }

    char banner_html[180] = "";
    if (status_msg && status_msg[0] != '\0') {
        char safe_msg[140];
        escapeHtmlText(status_msg, safe_msg, sizeof(safe_msg));
        snprintf(banner_html, sizeof(banner_html),
                 "<p class='m %s'>%s</p>",
                 is_error ? "e" : "o", safe_msg);
    }

    char quick_html[160] = "";
    if (g_default_mac.length() > 0) {
        snprintf(quick_html, sizeof(quick_html),
                 "<a class='b q' href='/wake'>Wake %s</a>", safe_name);
    }

    int body_len = snprintf(
        body, sizeof(body),
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>ESP32 WoL</title><style>"
        "body{font-family:sans-serif;max-width:400px;margin:24px auto;padding:0 16px;background:#111;color:#eee}"
        "input,.b{display:block;width:100%%;box-sizing:border-box;font-size:16px;padding:12px;"
        "border-radius:8px;margin:10px 0;text-align:center;text-decoration:none}"
        "input{background:#222;color:#fff;border:1px solid #444;text-align:left}"
        ".b{background:#2563eb;color:#fff;border:0;font-weight:600}"
        ".q{background:#16a34a}.s{background:#374151}.m{padding:10px;border-radius:8px}"
        ".o{background:#14532d;color:#bbf7d0}.e{background:#7f1d1d;color:#fecaca}"
        "</style></head><body><h3>ESP32 Tailscale WoL</h3>%s%s"
        "<form action='/wake' method='GET'>"
        "<input name='mac' value='%s' placeholder='AA:BB:CC:DD:EE:FF' required>"
        "<button class='b' type='submit'>Send Wake-on-LAN</button></form>"
        "<a class='b s' href='/wifi'>Wi-Fi Settings</a>"
        "<small>Enter any MAC address above to wake another device</small></body></html>",
        banner_html, quick_html, safe_mac);

    if (body_len < 0) return;
    if (body_len >= static_cast<int>(sizeof(body))) {
        body_len = static_cast<int>(sizeof(body) - 1);
    }

    // Send HTTP headers + HTML in ONE buffer so it fits in a single WireGuard/DERP packet
    int hdr_len = snprintf(
        resp, sizeof(resp),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %d\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        status_code, (status_code == 200) ? "OK" : "Bad Request", body_len);

    if (hdr_len > 0 && hdr_len + body_len < static_cast<int>(sizeof(resp))) {
        memcpy(resp + hdr_len, body, static_cast<size_t>(body_len));
        sendAllTcp(client_fd, resp, static_cast<size_t>(hdr_len + body_len));
    }
}

/* Wi-Fi scan and configuration web UI */

static void escapeJsonString(const char *src, char *dst, size_t dst_len) {
    if (!dst || dst_len == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 7 < dst_len; i++) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = static_cast<char>(c);
        } else if (c < 0x20) {
            snprintf(dst + j, dst_len - j, "\\u%04x", c);
            j += 6;
        } else {
            dst[j++] = static_cast<char>(c);
        }
    }
    dst[j] = '\0';
}

static int populateScanResults(int raw_count, WifiScanEntry *out, int max_entries) {
    int count = 0;
    if (raw_count <= 0 || !out || max_entries <= 0) {
        WiFi.scanDelete();
        return 0;
    }

    for (int i = 0; i < raw_count; i++) {
        String s = WiFi.SSID(i);
        if (s.length() == 0 || s.length() > 32) continue;

        int32_t rssi = WiFi.RSSI(i);
        bool enc = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);

        // Deduplicate mesh/multi-BSSID entries by keeping strongest RSSI
        int dup_idx = -1;
        for (int k = 0; k < count; k++) {
            if (strcmp(out[k].ssid, s.c_str()) == 0) {
                dup_idx = k;
                break;
            }
        }
        if (dup_idx >= 0) {
            if (rssi > out[dup_idx].rssi) {
                out[dup_idx].rssi = rssi;
                out[dup_idx].encrypted = enc;
            }
            continue;
        }

        if (count < max_entries) {
            snprintf(out[count].ssid, sizeof(out[count].ssid), "%s", s.c_str());
            out[count].rssi = rssi;
            out[count].encrypted = enc;
            count++;
        } else {
            // Replace weakest entry if stronger
            int min_idx = 0;
            for (int k = 1; k < count; k++) {
                if (out[k].rssi < out[min_idx].rssi) min_idx = k;
            }
            if (rssi > out[min_idx].rssi) {
                snprintf(out[min_idx].ssid, sizeof(out[min_idx].ssid), "%s", s.c_str());
                out[min_idx].rssi = rssi;
                out[min_idx].encrypted = enc;
            }
        }
    }

    // Sort descending by RSSI
    for (int i = 0; i < count - 1; i++) {
        for (int j = i + 1; j < count; j++) {
            if (out[j].rssi > out[i].rssi) {
                WifiScanEntry tmp = out[i];
                out[i] = out[j];
                out[j] = tmp;
            }
        }
    }

    WiFi.scanDelete();
    return count;
}

static void sendScanJsonResponse(int client_fd, const WifiScanEntry *entries, int count) {
    static constexpr size_t JSON_BUF_SIZE = 2048;
    char *buf = static_cast<char *>(malloc(JSON_BUF_SIZE));
    if (!buf) {
        const char err[] =
            "HTTP/1.1 500 Internal Server Error\r\n"
            "Content-Type: application/json\r\nContent-Length: 16\r\n"
            "Connection: close\r\n\r\n{\"networks\":[]}\n";
        sendAllTcp(client_fd, err, sizeof(err) - 1);
        return;
    }

    size_t pos = 0;
    pos += static_cast<size_t>(snprintf(buf + pos, JSON_BUF_SIZE - pos, "{\"networks\":["));
    for (int i = 0; i < count && pos + 128 < JSON_BUF_SIZE; i++) {
        char esc[70];
        escapeJsonString(entries[i].ssid, esc, sizeof(esc));
        int written = snprintf(buf + pos, JSON_BUF_SIZE - pos,
                               "%s{\"ssid\":\"%s\",\"rssi\":%ld,\"enc\":%s}",
                               (i > 0) ? "," : "",
                               esc,
                               static_cast<long>(entries[i].rssi),
                               entries[i].encrypted ? "true" : "false");
        if (written <= 0 || pos + static_cast<size_t>(written) >= JSON_BUF_SIZE - 4) break;
        pos += static_cast<size_t>(written);
    }
    pos += static_cast<size_t>(snprintf(buf + pos, JSON_BUF_SIZE - pos, "]}"));

    char hdr[160];
    int hdr_len = snprintf(hdr, sizeof(hdr),
                           "HTTP/1.1 200 OK\r\n"
                           "Content-Type: application/json\r\n"
                           "Content-Length: %u\r\n"
                           "Cache-Control: no-store\r\n"
                           "Connection: close\r\n\r\n",
                           static_cast<unsigned int>(pos));
    if (hdr_len > 0) {
        sendAllTcp(client_fd, hdr, static_cast<size_t>(hdr_len));
        sendAllTcp(client_fd, buf, pos);
    }
    free(buf);
}

static const char WIFI_PAGE_HEAD[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ESP32 Wi-Fi Setup</title><style>"
    "body{font-family:sans-serif;max-width:420px;margin:20px auto;padding:0 16px;background:#111;color:#eee}"
    "input,select,.b{display:block;width:100%;box-sizing:border-box;font-size:16px;padding:11px;"
    "border-radius:8px;margin:8px 0;text-decoration:none}"
    "input,select{background:#222;color:#fff;border:1px solid #444}"
    ".b{background:#2563eb;color:#fff;border:0;font-weight:600;text-align:center;cursor:pointer}"
    ".s{background:#374151}.g{background:#16a34a}"
    ".c{background:#1a1a1a;border:1px solid #333;border-radius:8px;padding:10px 12px;margin:10px 0;font-size:14px}"
    ".m{padding:10px;border-radius:8px}.o{background:#14532d;color:#bbf7d0}.e{background:#7f1d1d;color:#fecaca}"
    ".chk{display:flex;align-items:center;gap:8px;font-size:14px;margin:6px 0 12px;color:#ccc}"
    ".chk input{width:auto;margin:0}"
    "small{color:#9ca3af}"
    "</style></head><body>";

static const char WIFI_PAGE_TAIL[] =
    "<script>"
    "var tm=document.getElementById('tm');"
    "if(tm){var sec=parseInt(tm.getAttribute('data-s')||'0',10);"
    "setInterval(function(){if(sec>0)sec--;tm.textContent=sec+'s';},1000);}"
    "var nets=document.getElementById('nets'),ssidEl=document.getElementById('ssid');"
    "nets.addEventListener('change',function(){if(nets.value)ssidEl.value=nets.value;});"
    "document.getElementById('show').addEventListener('change',function(e){"
    "document.getElementById('pass').type=e.target.checked?'text':'password';});"
    "function renderNets(arr){nets.innerHTML='';"
    "var d=document.createElement('option');d.value='';"
    "d.textContent=arr.length?'-- Choose scanned 2.4 GHz Wi-Fi --':'No 2.4 GHz networks found';"
    "nets.appendChild(d);"
    "for(var i=0;i<arr.length;i++){var o=document.createElement('option');"
    "o.value=arr[i].ssid;"
    "o.textContent=arr[i].ssid+' ('+arr[i].rssi+' dBm, '+(arr[i].enc?'Secured':'Open')+')';"
    "nets.appendChild(o);}}"
    "var polls=0;"
    "function loadNets(rescan){nets.innerHTML='<option value=\"\">Scanning...</option>';"
    "fetch('/wifi/scan'+(rescan?'?rescan=1':'')).then(function(r){"
    "if(r.status===202){if(++polls<12)setTimeout(function(){loadNets(false);},700);"
    "else nets.innerHTML='<option value=\"\">Scan timed out; type SSID below</option>';return null;}"
    "return r.json();}).then(function(d){if(!d)return;if(d.scanning){if(++polls<12)setTimeout(function(){loadNets(false);},700);return;}"
    "polls=0;renderNets(d.networks||[]);}).catch(function(){"
    "nets.innerHTML='<option value=\"\">Scan unavailable; type SSID below</option>';});}"
    "document.getElementById('scanBtn').addEventListener('click',function(){polls=0;loadNets(true);});"
    "function confirmSave(){var s=ssidEl.value.trim(),p=document.getElementById('pass').value;"
    "if(!s){alert('Please choose or enter a Wi-Fi SSID.');return false;}"
    "if(p.length>0&&p.length<8){if(!confirm('WPA2 passwords are usually 8+ chars. Continue anyway?'))return false;}"
    "return confirm(\"Save Wi-Fi '\"+s+\"' and reboot ESP32 now?\");}"
    "loadNets(false);"
    "</script></body></html>";

static void sendWifiConfigPage(int client_fd, int status_code, bool setup_mode,
                               uint32_t remaining_ms, const char *status_msg,
                               bool is_error, const char *prefill_ssid) {
    char safe_cur_ssid[96] = "(none)";
    if (g_wifi_ssid.length() > 0) {
        escapeHtmlText(g_wifi_ssid.c_str(), safe_cur_ssid, sizeof(safe_cur_ssid));
    }

    char safe_prefill[96] = "";
    if (prefill_ssid && prefill_ssid[0] != '\0') {
        escapeHtmlText(prefill_ssid, safe_prefill, sizeof(safe_prefill));
    }

    char banner_html[200] = "";
    if (status_msg && status_msg[0] != '\0') {
        char safe_msg[150];
        escapeHtmlText(status_msg, safe_msg, sizeof(safe_msg));
        snprintf(banner_html, sizeof(banner_html), "<p class='m %s'>%s</p>",
                 is_error ? "e" : "o", safe_msg);
    }

    char status_line[160];
    if (setup_mode) {
        unsigned long rem_s = static_cast<unsigned long>((remaining_ms + 999) / 1000);
        snprintf(status_line, sizeof(status_line),
                 "Mode: Setup AP (<b>%s</b>)<br>Time left: <b id='tm' data-s='%lu'>%lus</b>",
                 SETUP_AP_SSID, rem_s, rem_s);
    } else if (WiFi.status() == WL_CONNECTED) {
        snprintf(status_line, sizeof(status_line),
                 "Status: Connected (<b>%s</b>, %d dBm)",
                 WiFi.localIP().toString().c_str(), WiFi.RSSI());
    } else {
        snprintf(status_line, sizeof(status_line), "Status: Disconnected");
    }

    char extra_btn[180] = "";
    if (setup_mode) {
        if (g_wifi_ssid.length() > 0) {
            snprintf(extra_btn, sizeof(extra_btn),
                     "<form action='/skip' method='POST'>"
                     "<button class='b s' type='submit'>Connect to Saved Wi-Fi Now</button></form>");
        }
    } else {
        snprintf(extra_btn, sizeof(extra_btn), "<a class='b s' href='/'>Back to WoL</a>");
    }

    char dyn[1024];
    int dyn_len = snprintf(
        dyn, sizeof(dyn),
        "<h3>%s</h3>"
        "<div class='c'>Current Wi-Fi: <b>%s</b> <small>(%s)</small><br>%s</div>"
        "%s"
        "<select id='nets'><option value=''>Loading nearby networks...</option></select>"
        "<button class='b s' id='scanBtn' type='button'>Rescan 2.4 GHz Networks</button>"
        "<form action='/wifi' method='POST' onsubmit='return confirmSave()'>"
        "<input id='ssid' name='ssid' maxlength='32' value='%s' placeholder='Choose above or write Wi-Fi SSID' required>"
        "<input id='pass' name='pass' type='password' maxlength='63' placeholder='Wi-Fi Password (blank if open)'>"
        "<label class='chk'><input type='checkbox' id='show'> Show password</label>"
        "<button class='b g' type='submit'>Confirm &amp; Reboot</button>"
        "</form>%s"
        "<small>ESP32 supports 2.4 GHz Wi-Fi only. Saved credentials persist in NVS across reboots.</small>",
        setup_mode ? "ESP32 Wi-Fi Setup" : "ESP32 Wi-Fi Settings",
        safe_cur_ssid,
        g_wifi_ssid.length() > 0 ? (g_wifi_from_nvs ? "NVS" : "config.h") : "unset",
        status_line,
        banner_html,
        safe_prefill,
        extra_btn);

    if (dyn_len < 0) return;
    if (dyn_len >= static_cast<int>(sizeof(dyn))) {
        dyn_len = static_cast<int>(sizeof(dyn) - 1);
    }

    size_t head_len = sizeof(WIFI_PAGE_HEAD) - 1;
    size_t tail_len = sizeof(WIFI_PAGE_TAIL) - 1;
    size_t total_len = head_len + static_cast<size_t>(dyn_len) + tail_len;

    char hdr[160];
    int hdr_len = snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %u\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        status_code, (status_code == 200) ? "OK" : "Bad Request",
        static_cast<unsigned int>(total_len));
    if (hdr_len <= 0) return;

    sendAllTcp(client_fd, hdr, static_cast<size_t>(hdr_len));
    sendAllTcp(client_fd, WIFI_PAGE_HEAD, head_len);
    sendAllTcp(client_fd, dyn, static_cast<size_t>(dyn_len));
    sendAllTcp(client_fd, WIFI_PAGE_TAIL, tail_len);
}

static void sendWifiSavedPageAndReboot(int client_fd, const char *new_ssid, bool setup_mode) {
    char safe_ssid[96];
    escapeHtmlText(new_ssid, safe_ssid, sizeof(safe_ssid));

    char body[640];
    int body_len = snprintf(
        body, sizeof(body),
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Rebooting...</title><style>"
        "body{font-family:sans-serif;max-width:400px;margin:24px auto;padding:0 16px;background:#111;color:#eee}"
        ".o{background:#14532d;color:#bbf7d0;padding:12px;border-radius:8px}"
        "small{color:#9ca3af;display:block;margin-top:12px}"
        "</style></head><body><h3>Wi-Fi Updated</h3>"
        "<p class='o'>Saved <b>%s</b>. Rebooting ESP32 now...</p>"
        "<p>It will connect to <b>%s</b> and rejoin Tailscale within ~15 seconds.</p>"
        "%s</body></html>",
        safe_ssid, safe_ssid,
        setup_mode ? "<small>Tip: Forget 'esp32-connect' on your phone so it does not auto-rejoin on future boots.</small>"
                   : "<small>Reconnect via Tailscale or your new Wi-Fi network.</small>");

    if (body_len > 0) {
        if (body_len >= static_cast<int>(sizeof(body))) {
            body_len = static_cast<int>(sizeof(body) - 1);
        }
        char hdr[160];
        int hdr_len = snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/html; charset=utf-8\r\n"
            "Content-Length: %d\r\n"
            "Cache-Control: no-store\r\n"
            "Connection: close\r\n\r\n",
            body_len);
        if (hdr_len > 0) {
            sendAllTcp(client_fd, hdr, static_cast<size_t>(hdr_len));
            sendAllTcp(client_fd, body, static_cast<size_t>(body_len));
        }
    }

    shutdown(client_fd, SHUT_WR);
    close(client_fd);
    SERIAL_PRINTF("[WiFi] Saved '%s' to NVS. Rebooting...\n", new_ssid);
    delay(1200);
    ESP.restart();
}

static bool isCaptivePortalProbe(const char *target) {
    return strcmp(target, "/generate_204") == 0 ||
           strcmp(target, "/gen_204") == 0 ||
           strcmp(target, "/hotspot-detect.html") == 0 ||
           strcmp(target, "/library/test/success.html") == 0 ||
           strcmp(target, "/connecttest.txt") == 0 ||
           strcmp(target, "/redirect") == 0 ||
           strcmp(target, "/ncsi.txt") == 0 ||
           strcmp(target, "/success.txt") == 0 ||
           strcmp(target, "/canonical.html") == 0;
}

static size_t parseContentLengthHeader(const char *hdr, const char *hdr_end) {
    const char *line = hdr;
    while (line < hdr_end) {
        const char *eol = strpbrk(line, "\r\n");
        if (!eol || eol > hdr_end) eol = hdr_end;
        size_t line_len = static_cast<size_t>(eol - line);
        if (line_len > 15 && strncasecmp(line, "Content-Length:", 15) == 0) {
            const char *val = line + 15;
            while (val < eol && (*val == ' ' || *val == '\t')) val++;
            return static_cast<size_t>(strtoul(val, nullptr, 10));
        }
        line = eol;
        while (line < hdr_end && (*line == '\r' || *line == '\n')) line++;
    }
    return 0;
}

static int createHttpServerSocket(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        SERIAL_PRINTF("[HTTP] socket() failed: errno=%d\n", errno);
        return -1;
    }

    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        SERIAL_PRINTF("[HTTP] bind(%u) failed: errno=%d\n", port, errno);
        close(fd);
        return -1;
    }

    if (listen(fd, 4) < 0) {
        SERIAL_PRINTF("[HTTP] listen() failed: errno=%d\n", errno);
        close(fd);
        return -1;
    }

    SERIAL_PRINTF("[HTTP] Listening on TCP port %u\n", port);
    return fd;
}

static void handleHttpClient(int client_fd, const struct sockaddr_in *cli_addr, bool setup_mode) {
    static char req[1536];
    static char post_body[513];

    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    int total = 0;
    char *hdr_end = nullptr;
    size_t sep_len = 0;
    while (total < static_cast<int>(sizeof(req) - 1)) {
        int n = recv(client_fd, req + total, sizeof(req) - 1 - total, 0);
        if (n <= 0) break;
        total += n;
        req[total] = '\0';
        hdr_end = strstr(req, "\r\n\r\n");
        if (hdr_end) {
            sep_len = 4;
            break;
        }
        hdr_end = strstr(req, "\n\n");
        if (hdr_end) {
            sep_len = 2;
            break;
        }
    }

    if (total <= 0) {
        close(client_fd);
        return;
    }
    req[total] = '\0';
    if (!hdr_end) hdr_end = req + total;

    bool is_head = (strncmp(req, "HEAD ", 5) == 0);
    bool is_post = (strncmp(req, "POST ", 5) == 0);

    size_t content_len = is_post ? parseContentLengthHeader(req, hdr_end) : 0;
    if (is_post && content_len > 512) {
        const char too_large[] =
            "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        sendAllTcp(client_fd, too_large, sizeof(too_large) - 1);
        close(client_fd);
        return;
    }

    post_body[0] = '\0';
    if (is_post && content_len > 0) {
        size_t hdr_total = static_cast<size_t>((hdr_end - req)) + sep_len;
        size_t already = (static_cast<size_t>(total) > hdr_total) ? (static_cast<size_t>(total) - hdr_total) : 0;
        if (already > content_len) already = content_len;
        if (already > 0) {
            memcpy(post_body, req + hdr_total, already);
        }
        size_t body_read = already;
        while (body_read < content_len) {
            int n = recv(client_fd, post_body + body_read, content_len - body_read, 0);
            if (n <= 0) break;
            body_read += static_cast<size_t>(n);
        }
        post_body[body_read] = '\0';
    }

    // Parse request target from first line: METHOD <target> HTTP/...
    char *sp1 = strchr(req, ' ');
    if (!sp1) {
        if (setup_mode) {
            sendWifiConfigPage(client_fd, 400, true, 0, "Malformed HTTP request", true, "");
        } else {
            sendHttpPage(client_fd, 400, "Malformed HTTP request", true, g_default_mac.c_str());
        }
        close(client_fd);
        return;
    }
    char *target = sp1 + 1;
    while (*target == ' ') target++;
    char *sp2 = strpbrk(target, " \r\n");
    if (sp2) *sp2 = '\0';

    char *qmark = strchr(target, '?');
    const char *query = "";
    if (qmark) {
        *qmark = '\0';
        query = qmark + 1;
    }

    SERIAL_PRINTF("[HTTP] %s -> %s%s%s\n",
                  inet_ntoa(cli_addr->sin_addr), target,
                  query[0] ? "?" : "", query);

    if (strcmp(target, "/favicon.ico") == 0) {
        const char no_content[] = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
        sendAllTcp(client_fd, no_content, sizeof(no_content) - 1);
        close(client_fd);
        return;
    }

    if (strcmp(target, "/ping") == 0) {
        const char pong[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
            "Content-Length: 4\r\nConnection: close\r\n\r\npong";
        sendAllTcp(client_fd, pong, sizeof(pong) - 1);
        close(client_fd);
        return;
    }

    if (setup_mode && isCaptivePortalProbe(target)) {
        const char redir[] =
            "HTTP/1.1 302 Found\r\nLocation: http://192.168.4.1/\r\n"
            "Cache-Control: no-store\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        sendAllTcp(client_fd, redir, sizeof(redir) - 1);
        close(client_fd);
        return;
    }

    if (strcmp(target, "/wifi/scan") == 0 && !is_head) {
        char rescan_val[8] = "";
        bool force_rescan = extractQueryParam(query, "rescan", rescan_val, sizeof(rescan_val)) &&
                            strcmp(rescan_val, "1") == 0;

        if (setup_mode && !force_rescan && g_scan_cache != nullptr && g_scan_cache_ready &&
            WiFi.scanComplete() == WIFI_SCAN_FAILED) {
            sendScanJsonResponse(client_fd, g_scan_cache, g_scan_count);
            close(client_fd);
            return;
        }

        int sc = WiFi.scanComplete();
        if (force_rescan && sc != WIFI_SCAN_RUNNING) {
            g_scan_cache_ready = false;
            WiFi.scanDelete();
            sc = WIFI_SCAN_FAILED;
        }
        if (sc == WIFI_SCAN_FAILED) {
            WiFi.scanNetworks(true, false, false, 80);
            const char scanning[] =
                "HTTP/1.1 202 Accepted\r\nContent-Type: application/json\r\n"
                "Content-Length: 17\r\nCache-Control: no-store\r\n"
                "Connection: close\r\n\r\n{\"scanning\":true}";
            sendAllTcp(client_fd, scanning, sizeof(scanning) - 1);
            close(client_fd);
            return;
        }
        if (sc == WIFI_SCAN_RUNNING) {
            const char scanning[] =
                "HTTP/1.1 202 Accepted\r\nContent-Type: application/json\r\n"
                "Content-Length: 17\r\nCache-Control: no-store\r\n"
                "Connection: close\r\n\r\n{\"scanning\":true}";
            sendAllTcp(client_fd, scanning, sizeof(scanning) - 1);
            close(client_fd);
            return;
        }

        if (setup_mode && g_scan_cache != nullptr) {
            g_scan_count = populateScanResults(sc, g_scan_cache, MAX_WIFI_SCAN_RESULTS);
            g_scan_cache_ready = true;
            sendScanJsonResponse(client_fd, g_scan_cache, g_scan_count);
        } else {
            WifiScanEntry *tmp = static_cast<WifiScanEntry *>(calloc(MAX_WIFI_SCAN_RESULTS, sizeof(WifiScanEntry)));
            int cnt = tmp ? populateScanResults(sc, tmp, MAX_WIFI_SCAN_RESULTS) : 0;
            sendScanJsonResponse(client_fd, tmp, cnt);
            free(tmp);
        }
        close(client_fd);
        return;
    }

    if (setup_mode && is_post && strcmp(target, "/skip") == 0) {
        g_ap_skip_requested = true;
        const char msg[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 31\r\n"
            "Connection: close\r\n\r\nConnecting to saved Wi-Fi now..";
        sendAllTcp(client_fd, msg, sizeof(msg) - 1);
        close(client_fd);
        return;
    }

    if (is_post && strcmp(target, "/wifi") == 0) {
        char ssid_param[128] = "";
        char pass_param[256] = "";
        extractQueryParam(post_body, "ssid", ssid_param, sizeof(ssid_param));
        extractQueryParam(post_body, "pass", pass_param, sizeof(pass_param));

        String new_ssid(ssid_param);
        new_ssid.trim();
        size_t ssid_len = new_ssid.length();
        size_t pass_len = strlen(pass_param);

        int32_t rem = setup_mode ? static_cast<int32_t>(g_ap_deadline_ms - millis()) : 0;
        uint32_t rem_ms = (rem > 0) ? static_cast<uint32_t>(rem) : 0;

        if (ssid_len == 0 || ssid_len > 32) {
            sendWifiConfigPage(client_fd, 400, setup_mode, rem_ms,
                               "SSID must be 1 to 32 characters.", true, new_ssid.c_str());
            close(client_fd);
            return;
        }
        if (pass_len > 63) {
            sendWifiConfigPage(client_fd, 400, setup_mode, rem_ms,
                               "Password must be 63 characters or fewer.", true, new_ssid.c_str());
            close(client_fd);
            return;
        }

        saveWifiCredentials(new_ssid, String(pass_param), true);
        sendWifiSavedPageAndReboot(client_fd, new_ssid.c_str(), setup_mode);
        return;
    }

    if (strcmp(target, "/wifi") == 0 || (setup_mode && strcmp(target, "/") == 0)) {
        if (setup_mode && !is_head && !g_ap_extended) {
            g_ap_extended = true;
            g_ap_deadline_ms += SETUP_AP_EXTEND_MS;
            SERIAL_PRINTLN("[SetupAP] Webpage hit -> extended timer by 2 minutes");
        }
        int32_t rem = setup_mode ? static_cast<int32_t>(g_ap_deadline_ms - millis()) : 0;
        uint32_t rem_ms = (rem > 0) ? static_cast<uint32_t>(rem) : 0;
        sendWifiConfigPage(client_fd, 200, setup_mode, rem_ms, nullptr, false, "");
        close(client_fd);
        return;
    }

    if (!setup_mode && strcmp(target, "/wake") == 0 && !is_head) {
        char mac_param[48] = "";
        bool has_explicit_mac = extractQueryParam(query, "mac", mac_param, sizeof(mac_param)) && mac_param[0] != '\0';
        if (!has_explicit_mac) {
            if (g_default_mac.length() == 0) {
                sendHttpPage(client_fd, 400, "No default MAC configured in config.h", true, "");
                close(client_fd);
                return;
            }
            snprintf(mac_param, sizeof(mac_param), "%s", g_default_mac.c_str());
        }

        uint8_t mac[6];
        if (parseMacAddress(mac_param, mac)) {
            char mac_str[18];
            formatMac(mac, mac_str);
            SERIAL_PRINTF("[HTTP] WoL request from %s for %s\n",
                          inet_ntoa(cli_addr->sin_addr), mac_str);
            bool ok = sendWolMagicPacket(mac);
            char banner[96];
            if (has_explicit_mac) {
                snprintf(banner, sizeof(banner),
                         ok ? "Magic packet sent to %s" : "WiFi offline; failed for %s",
                         mac_str);
            } else {
                const char *tname = (g_target_name.length() > 0) ? g_target_name.c_str() : "default device";
                snprintf(banner, sizeof(banner),
                         ok ? "Magic packet sent to %s" : "WiFi offline; wake failed",
                         tname);
            }
            sendHttpPage(client_fd, 200, banner, !ok, "");
        } else {
            SERIAL_PRINTF("[HTTP] Invalid MAC from %s: '%s'\n",
                          inet_ntoa(cli_addr->sin_addr), mac_param);
            sendHttpPage(client_fd, 400, "Invalid MAC. Use AA:BB:CC:DD:EE:FF",
                         true, mac_param);
        }
        close(client_fd);
        return;
    }

    if (setup_mode) {
        int32_t rem = static_cast<int32_t>(g_ap_deadline_ms - millis());
        uint32_t rem_ms = (rem > 0) ? static_cast<uint32_t>(rem) : 0;
        sendWifiConfigPage(client_fd, 200, true, rem_ms, nullptr, false, "");
    } else {
        sendHttpPage(client_fd, 200, nullptr, false, "");
    }
    close(client_fd);
}

/* Tailscale UDP and HTTP listener task */

static void wolListenerTask(void *arg) {
    ts_t *ml = static_cast<ts_t *>(arg);

    SERIAL_PRINTLN("[WoL] Waiting for Tailscale connection...");
    while (!ts_is_connected(ml)) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    int http_fd = createHttpServerSocket(WOL_HTTP_PORT);

    char vpn_ip[16];
    ts_vpn_ip_to_str(ts_get_vpn_ip(ml), vpn_ip);
    SERIAL_PRINTLN();
    SERIAL_PRINTLN("====================================================");
    SERIAL_PRINTLN("  ESP32 Tailscale Wake-on-LAN Bridge READY");
    SERIAL_PRINTF("  Home Wi-Fi IP : %s\n", WiFi.localIP().toString().c_str());
    SERIAL_PRINTF("  Tailscale IP  : %s\n", vpn_ip);
    SERIAL_PRINTF("  Device Name   : %s\n", g_ts_name.c_str());
    SERIAL_PRINTF("  UDP Ports     : %d (WoL App), %d (Text/WoL)\n",
                  WOL_STANDARD_PORT, WOL_COMMAND_PORT);
    SERIAL_PRINTF("  Browser UI    : http://%s/ (port %d)\n", vpn_ip, WOL_HTTP_PORT);
    if (g_default_mac.length() > 0) {
        SERIAL_PRINTF("  Quick Wake    : http://%s/wake?mac=%s\n",
                      vpn_ip, g_default_mac.c_str());
    }
    SERIAL_PRINTLN("  Usage from phone on mobile data (Tailscale ON):");
    SERIAL_PRINTF("    WoL App -> Host: %s, Port: %d, MAC: <any>\n", vpn_ip, WOL_STANDARD_PORT);
    SERIAL_PRINTF("    UDP cmd -> echo \"wake AA:BB:CC:DD:EE:FF\" | nc -u %s %d -w1\n",
                  vpn_ip, WOL_COMMAND_PORT);
    SERIAL_PRINTLN("====================================================");
    SERIAL_PRINTLN();

    ts_udp_socket_t *sock_wol = nullptr;
    ts_udp_socket_t *sock_cmd = nullptr;
    bool prev_connected = true;

    for (;;) {
        bool connected = ts_is_connected(ml);
        g_tailscale_connected = connected;

        if (connected && !prev_connected) {
            SERIAL_PRINTLN("[Tailscale] Reconnected, refreshing UDP sockets");
            if (sock_wol) { ts_udp_close(sock_wol); sock_wol = nullptr; }
            if (sock_cmd) { ts_udp_close(sock_cmd); sock_cmd = nullptr; }
        }
        prev_connected = connected;

        if (connected) {
            if (!sock_wol) {
                sock_wol = ts_udp_create(ml, WOL_STANDARD_PORT);
                if (sock_wol) {
                    SERIAL_PRINTF("[Tailscale] Listening on UDP port %d\n", WOL_STANDARD_PORT);
                }
            }
            if (!sock_cmd) {
                sock_cmd = ts_udp_create(ml, WOL_COMMAND_PORT);
                if (sock_cmd) {
                    SERIAL_PRINTF("[Tailscale] Listening on UDP port %d\n", WOL_COMMAND_PORT);
                }
            }
        }

        if (http_fd < 0) {
            http_fd = createHttpServerSocket(WOL_HTTP_PORT);
        }

        if (http_fd >= 0) {
            for (int accepted = 0; accepted < 4; accepted++) {
                fd_set rfds;
                struct timeval tv_zero = { .tv_sec = 0, .tv_usec = 0 };
                FD_ZERO(&rfds);
                FD_SET(http_fd, &rfds);
                if (select(http_fd + 1, &rfds, nullptr, nullptr, &tv_zero) <= 0) {
                    break;
                }
                struct sockaddr_in cli_addr = {};
                socklen_t cli_len = sizeof(cli_addr);
                int client_fd = accept(http_fd, reinterpret_cast<struct sockaddr *>(&cli_addr), &cli_len);
                if (client_fd < 0) break;
                handleHttpClient(client_fd, &cli_addr, false);
            }
        }

        if (!sock_wol && !sock_cmd) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        uint8_t buf[256];
        uint32_t src_ip = 0;
        uint16_t src_port = 0;

        if (sock_wol) {
            size_t len = sizeof(buf);
            esp_err_t err = ts_udp_recv(sock_wol, &src_ip, &src_port, buf, &len, 20);
            if (err == ESP_OK) {
                handleIncomingUdpPacket(sock_wol, src_ip, src_port, buf, len);
            } else if (err != ESP_ERR_TIMEOUT) {
                SERIAL_PRINTF("[Tailscale] Port %d recv error (%s), recreating...\n",
                              WOL_STANDARD_PORT, esp_err_to_name(err));
                ts_udp_close(sock_wol);
                sock_wol = nullptr;
            }
        }

        if (sock_cmd) {
            size_t len = sizeof(buf);
            esp_err_t err = ts_udp_recv(sock_cmd, &src_ip, &src_port, buf, &len, 20);
            if (err == ESP_OK) {
                handleIncomingUdpPacket(sock_cmd, src_ip, src_port, buf, len);
            } else if (err != ESP_ERR_TIMEOUT) {
                SERIAL_PRINTF("[Tailscale] Port %d recv error (%s), recreating...\n",
                              WOL_COMMAND_PORT, esp_err_to_name(err));
                ts_udp_close(sock_cmd);
                sock_cmd = nullptr;
            }
        }
    }
}

/* Tailscale callbacks */

static void onTailscaleConnected() {
    g_tailscale_connected = true;
    SERIAL_PRINTLN("[Tailscale] *** CONNECTED ***");
}

static void onTailscaleDisconnected() {
    g_tailscale_connected = false;
    SERIAL_PRINTLN("[Tailscale] Disconnected");
}

static void onTailscaleStateChange(ts_state_t old_s, ts_state_t new_s) {
    SERIAL_PRINTF("[Tailscale] State: %s -> %s\n",
                  ts_state_to_str(old_s), ts_state_to_str(new_s));
}

/* Configuration (config.h, NVS Preferences, and Serial CLI) */

static bool isPlaceholder(const String &val, const char *prefix) {
    return val.length() == 0 || val.startsWith(prefix);
}

static void loadConfig() {
    prefsLock();
    static bool prefs_opened = false;
    if (!prefs_opened) {
        prefs.begin("wol_cfg", false);
        prefs_opened = true;
    }

    String compiled_ssid = DEFAULT_WIFI_SSID;
    String compiled_pass = DEFAULT_WIFI_PASSWORD;
    String compiled_key = DEFAULT_TAILSCALE_KEY;
    String compiled_name = DEFAULT_TAILSCALE_NAME;
    String compiled_target = DEFAULT_TARGET_NAME;
    String compiled_mac = DEFAULT_TARGET_MAC;

    // NVS credentials always take priority over compiled defaults
    String nvs_ssid = prefs.isKey("ssid") ? prefs.getString("ssid", "") : "";
    if (nvs_ssid.length() > 0) {
        g_wifi_ssid = nvs_ssid;
        g_wifi_pass = prefs.isKey("pass") ? prefs.getString("pass", "") : "";
        g_wifi_from_nvs = true;
    } else {
        g_wifi_ssid = isPlaceholder(compiled_ssid, "YOUR_") ? "" : compiled_ssid;
        g_wifi_pass = isPlaceholder(compiled_pass, "YOUR_") ? "" : compiled_pass;
        g_wifi_from_nvs = false;
    }

    String nvs_key = prefs.isKey("tskey") ? prefs.getString("tskey", "") : "";
    if (nvs_key.length() > 0) {
        g_ts_key = nvs_key;
    } else {
        g_ts_key = isPlaceholder(compiled_key, "tskey-auth-YOUR_") ? "" : compiled_key;
    }

    g_ts_name = prefs.isKey("tsname") ? prefs.getString("tsname", compiled_name) : compiled_name;
    g_target_name = prefs.isKey("tname") ? prefs.getString("tname", compiled_target) : compiled_target;
    g_default_mac = compiled_mac.length() > 0 ? compiled_mac : (prefs.isKey("mac") ? prefs.getString("mac", "") : "");
    prefsUnlock();
}

#if ENABLE_SERIAL_LOGS
static void printStatus() {
    SERIAL_PRINTLN("--- Status ---");
    SERIAL_PRINTF("Wi-Fi SSID    : %s\n", g_wifi_ssid.c_str());
    SERIAL_PRINTF("Wi-Fi Status  : %s\n", WiFi.status() == WL_CONNECTED ? "CONNECTED" : "DISCONNECTED");
    if (WiFi.status() == WL_CONNECTED) {
        SERIAL_PRINTF("Home Wi-Fi IP : %s (RSSI: %d dBm)\n",
                      WiFi.localIP().toString().c_str(), WiFi.RSSI());
    }
    if (g_ts) {
        char vpn_ip[16] = "0.0.0.0";
        if (ts_get_vpn_ip(g_ts) != 0) {
            ts_vpn_ip_to_str(ts_get_vpn_ip(g_ts), vpn_ip);
        }
        SERIAL_PRINTF("Tailscale     : %s (VPN IP: %s, Peers: %d)\n",
                      ts_state_to_str(ts_get_state(g_ts)), vpn_ip, ts_get_peer_count(g_ts));
    } else {
        SERIAL_PRINTLN("Tailscale     : NOT STARTED");
    }
    SERIAL_PRINTF("Free Heap     : %u bytes\n", static_cast<unsigned int>(ESP.getFreeHeap()));
    SERIAL_PRINTLN("Commands: status | wol <MAC> | set ssid <v> | set pass <v> | set key <v> | set name <v> | set target <v> | reboot | clear");
}

static void handleSerialLine(const String &line) {
    String trimmed = line;
    trimmed.trim();
    if (trimmed.length() == 0) return;

    if (trimmed.equalsIgnoreCase("status") || trimmed.equalsIgnoreCase("help")) {
        printStatus();
    } else if (trimmed.equalsIgnoreCase("reboot")) {
        SERIAL_PRINTLN("Rebooting...");
        delay(200);
        ESP.restart();
    } else if (trimmed.equalsIgnoreCase("clear")) {
        prefsLock();
        prefs.clear();
        prefsUnlock();
        SERIAL_PRINTLN("Cleared saved NVS configuration. Rebooting...");
        delay(200);
        ESP.restart();
    } else if (trimmed.startsWith("wol ") || trimmed.startsWith("WOL ")) {
        String mac_str = trimmed.substring(4);
        mac_str.trim();
        uint8_t mac[6];
        if (parseMacAddress(mac_str.c_str(), mac)) {
            sendWolMagicPacket(mac);
        } else {
            SERIAL_PRINTLN("Invalid MAC format. Use AA:BB:CC:DD:EE:FF");
        }
    } else if (trimmed.startsWith("set ssid ")) {
        String v = trimmed.substring(9); v.trim();
        prefsLock();
        prefs.putString("ssid", v);
        prefsUnlock();
        SERIAL_PRINTF("Saved Wi-Fi SSID '%s'. Type 'reboot' when ready.\n", v.c_str());
    } else if (trimmed.startsWith("set pass ")) {
        String v = trimmed.substring(9); v.trim();
        prefsLock();
        prefs.putString("pass", v);
        prefsUnlock();
        SERIAL_PRINTLN("Saved Wi-Fi password. Type 'reboot' when ready.");
    } else if (trimmed.startsWith("set key ")) {
        String v = trimmed.substring(8); v.trim();
        prefsLock();
        prefs.putString("tskey", v);
        prefsUnlock();
        SERIAL_PRINTLN("Saved Tailscale auth key. Type 'reboot' when ready.");
    } else if (trimmed.startsWith("set name ")) {
        String v = trimmed.substring(9); v.trim();
        prefsLock();
        prefs.putString("tsname", v);
        prefsUnlock();
        SERIAL_PRINTF("Saved Tailscale device name '%s'. Type 'reboot' when ready.\n", v.c_str());
    } else if (trimmed.startsWith("set target ")) {
        String v = trimmed.substring(11); v.trim();
        prefsLock();
        prefs.putString("tname", v);
        prefsUnlock();
        SERIAL_PRINTF("Saved default target name '%s'. Type 'reboot' when ready.\n", v.c_str());
    } else {
        SERIAL_PRINTF("Unknown command: '%s' (type 'help')\n", trimmed.c_str());
    }
}

static void pollSerialCli() {
    while (Serial.available() > 0) {
        char c = static_cast<char>(Serial.read());
        if (c == '\r' || c == '\n') {
            if (g_serial_line.length() > 0) {
                handleSerialLine(g_serial_line);
                g_serial_line = "";
            }
        } else if (g_serial_line.length() < 256) {
            g_serial_line += c;
        }
    }
}
#endif  // ENABLE_SERIAL_LOGS

/* Setup Access Point ("esp32-connect") and Wi-Fi connection */

static void runSetupApWindow() {
    // Only disconnect STA if Wi-Fi is already initialized (avoids ESP_ERR_WIFI_NOT_INIT)
    if (WiFi.getMode() != WIFI_MODE_NULL) {
        WiFi.setAutoReconnect(false);
        WiFi.disconnect(false, false);
        delay(50);
    }

    // Stagger PHY init, TX power cap, and SoftAP startup to avoid 3.3V brownout spikes;
    // scanning runs asynchronously on demand when the user opens /wifi.
    WiFi.mode(WIFI_AP_STA);
    WiFi.setAutoReconnect(false);
    WiFi.setTxPower(WIFI_TX_POWER_LEVEL);
    delay(150);

    g_scan_cache = static_cast<WifiScanEntry *>(calloc(MAX_WIFI_SCAN_RESULTS, sizeof(WifiScanEntry)));
    g_scan_count = 0;
    g_scan_cache_ready = false;

    WiFi.softAP(SETUP_AP_SSID, SETUP_AP_PASSWORD);
    IPAddress ap_ip = WiFi.softAPIP();
    SERIAL_PRINTF("[SetupAP] Started AP '%s' at http://%s/ (window: %u ms)\n",
                  SETUP_AP_SSID, ap_ip.toString().c_str(), SETUP_AP_INITIAL_MS);

    {
        // Stack-scoped DNSServer so its sockets/buffers are freed immediately on exit
        DNSServer dns_server;
        dns_server.setErrorReplyCode(DNSReplyCode::NoError);
        dns_server.start(53, "*", ap_ip);

        int setup_http_fd = createHttpServerSocket(WOL_HTTP_PORT);
        g_ap_deadline_ms = millis() + SETUP_AP_INITIAL_MS;
        g_ap_extended = false;
        g_ap_skip_requested = false;

        unsigned long last_blink_ms = millis();
        bool led_on = false;

        while (!g_ap_skip_requested && static_cast<int32_t>(millis() - g_ap_deadline_ms) < 0) {
            dns_server.processNextRequest();
#if ENABLE_SERIAL_LOGS
            pollSerialCli();
#endif
            if (setup_http_fd >= 0) {
                for (int accepted = 0; accepted < 4; accepted++) {
                    fd_set rfds;
                    struct timeval tv_zero = { .tv_sec = 0, .tv_usec = 0 };
                    FD_ZERO(&rfds);
                    FD_SET(setup_http_fd, &rfds);
                    if (select(setup_http_fd + 1, &rfds, nullptr, nullptr, &tv_zero) <= 0) {
                        break;
                    }
                    struct sockaddr_in cli_addr = {};
                    socklen_t cli_len = sizeof(cli_addr);
                    int client_fd = accept(setup_http_fd, reinterpret_cast<struct sockaddr *>(&cli_addr), &cli_len);
                    if (client_fd < 0) break;
                    handleHttpClient(client_fd, &cli_addr, true);
                }
            }

            if (millis() - last_blink_ms >= 150) {
                last_blink_ms = millis();
                led_on = !led_on;
                digitalWrite(STATUS_LED_PIN, led_on ? HIGH : LOW);
            }
            delay(10);
        }

        if (setup_http_fd >= 0) {
            close(setup_http_fd);
        }
        dns_server.stop();
    }

    // Free all temporary setup memory before starting STA Wi-Fi and Tailscale
    WiFi.scanDelete();
    if (g_scan_cache) {
        free(g_scan_cache);
        g_scan_cache = nullptr;
        g_scan_count = 0;
    }
    g_scan_cache_ready = false;
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    digitalWrite(STATUS_LED_PIN, LOW);
    delay(100);
    SERIAL_PRINTF("[SetupAP] Closed. Free heap: %u B\n", static_cast<unsigned int>(ESP.getFreeHeap()));
}

static bool connectWiFiWithTimeout(uint32_t timeout_ms) {
    if (g_wifi_ssid.length() == 0) {
        return false;
    }

    WiFi.mode(WIFI_STA);
    WiFi.setTxPower(WIFI_TX_POWER_LEVEL);
    WiFi.setSleep(false);  // Keep radio awake for responsive WireGuard and DERP
    WiFi.setAutoReconnect(false);  // Pace retries below instead of rapid-fire 2.4s full scans
    WiFi.setHostname(g_ts_name.c_str());
    delay(100);

    SERIAL_PRINTF("[WiFi] Connecting to '%s'...\n", g_wifi_ssid.c_str());
    WiFi.begin(g_wifi_ssid.c_str(), g_wifi_pass.c_str());

    unsigned long start = millis();
    unsigned long last_retry_ms = start;
    while (WiFi.status() != WL_CONNECTED) {
#if ENABLE_SERIAL_LOGS
        pollSerialCli();
#endif
        digitalWrite(STATUS_LED_PIN, !digitalRead(STATUS_LED_PIN));
        delay(250);
        unsigned long now = millis();
        if (now - start >= timeout_ms) {
            SERIAL_PRINTF("[WiFi] Connection timeout (%u ms) for '%s'\n",
                          static_cast<unsigned int>(timeout_ms), g_wifi_ssid.c_str());
            WiFi.setAutoReconnect(false);
            WiFi.disconnect(false, false);
            return false;
        }
        if (now - last_retry_ms >= 6000) {
            last_retry_ms = now;
            WiFi.begin(g_wifi_ssid.c_str(), g_wifi_pass.c_str());
        }
    }

    WiFi.setAutoReconnect(true);
    SERIAL_PRINTF("[WiFi] Connected! Home IP: %s, Gateway: %s, Free heap: %u B\n",
                  WiFi.localIP().toString().c_str(),
                  WiFi.gatewayIP().toString().c_str(),
                  static_cast<unsigned int>(ESP.getFreeHeap()));
    return true;
}

void setup() {
    pinMode(STATUS_LED_PIN, OUTPUT);
    digitalWrite(STATUS_LED_PIN, LOW);

#if ENABLE_SERIAL_LOGS
    Serial.begin(115200);
    delay(400);
    esp_log_level_set("*", ESP_LOG_INFO);
#else
    esp_log_level_set("*", ESP_LOG_NONE);
#endif
    SERIAL_PRINTLN("\n=== ESP32 Tailscale Wake-on-LAN (Arduino) ===");

    // Initialize NVS (needed by Wi-Fi and Tailscale persistent keys)
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    g_prefs_mutex = xSemaphoreCreateMutex();
    loadConfig();

    bool skip_ap = consumeSkipApFlag();
    while (true) {
        if (!skip_ap) {
            runSetupApWindow();
            loadConfig();  // Reload in case Serial CLI updated NVS during setup window
        }
        skip_ap = false;

        if (connectWiFiWithTimeout(WIFI_CONNECT_TIMEOUT_MS)) {
            break;
        }
        SERIAL_PRINTLN("[WiFi] Re-opening esp32-connect setup AP...");
    }

    if (g_ts_key.length() == 0) {
        SERIAL_PRINTLN("[Config] Missing Tailscale auth key!");
        SERIAL_PRINTLN("Edit include/config.h and re-upload, OR enter via Serial:");
        SERIAL_PRINTLN("  set key tskey-auth-...");
        SERIAL_PRINTLN("  reboot");
        return;
    }

    ts_config_t cfg;
    ts_get_default_config(&cfg);
    cfg.auth_key = g_ts_key.c_str();
    cfg.device_name = g_ts_name.c_str();
    cfg.enable_derp = true;   // Required for cellular / NAT traversal
    cfg.enable_disco = true;
    cfg.enable_stun = true;
    cfg.max_peers = 4;        // Keep SRAM usage low on ESP32 DevKit V1 (no PSRAM)
    cfg.on_connected = onTailscaleConnected;
    cfg.on_disconnected = onTailscaleDisconnected;
    cfg.on_state_change = onTailscaleStateChange;

    g_ts = ts_init(&cfg);
    if (!g_ts) {
        SERIAL_PRINTF("[Tailscale] ts_init failed! Free heap: %u B\n",
                      static_cast<unsigned int>(ESP.getFreeHeap()));
        return;
    }

    if (ts_connect(g_ts) != ESP_OK) {
        SERIAL_PRINTLN("[Tailscale] ts_connect failed!");
        return;
    }

    xTaskCreate(wolListenerTask, "wol_listener", 8192, g_ts, 5, &g_wol_task);
    SERIAL_PRINTLN("[Setup] Tailscale state machine starting (type 'help' for commands)...");
}

void loop() {
#if ENABLE_SERIAL_LOGS
    pollSerialCli();
#endif

    if (!g_ts) {
        // Configuration missing or init failed: slow blink
        if (millis() - g_last_led_ms >= 800) {
            g_last_led_ms = millis();
            g_led_state = !g_led_state;
            digitalWrite(STATUS_LED_PIN, g_led_state ? HIGH : LOW);
        }
        delay(50);
        return;
    }

    // Keep home WiFi alive
    if (WiFi.status() != WL_CONNECTED) {
        g_tailscale_connected = false;
        SERIAL_PRINTLN("[WiFi] Connection lost, reconnecting...");
        WiFi.reconnect();
        delay(1000);
        return;
    }

    // Drive Tailscale state machine
    ts_update(g_ts);

    // Status LED: solid ON when Tailscale is connected, blinking while connecting
    if (g_tailscale_connected) {
        digitalWrite(STATUS_LED_PIN, HIGH);
    } else if (millis() - g_last_led_ms >= 250) {
        g_last_led_ms = millis();
        g_led_state = !g_led_state;
        digitalWrite(STATUS_LED_PIN, g_led_state ? HIGH : LOW);
    }

    delay(25);
}
