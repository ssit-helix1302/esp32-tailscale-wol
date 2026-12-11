#pragma once

/*
 * User configuration
 * Replace the WiFi and Tailscale defaults below before flashing,
 * or configure them via the Serial CLI when ENABLE_SERIAL_LOGS is set to 1.
 */

#define DEFAULT_WIFI_SSID         "YOUR_WIFI_SSID"
#define DEFAULT_WIFI_PASSWORD     "YOUR_WIFI_PASSWORD"

/*
 * Tailscale auth key (create a reusable key at https://login.tailscale.com/admin/settings/keys).
 * Consider disabling key expiry for this node in the Tailscale admin console.
 */
#define DEFAULT_TAILSCALE_KEY     "tskey-auth-YOUR_KEY_HERE"

/* Node hostname registered on your Tailscale tailnet */
#define DEFAULT_TAILSCALE_NAME    "esp32-wol"

/*
 * Quick wake target shown as a button on the web page and used when "wake"
 * is sent without a MAC argument. Leave DEFAULT_TARGET_MAC empty if you only
 * want to enter MAC addresses manually on the page or in your WoL app.
 */
#define DEFAULT_TARGET_NAME       "My PC"
#define DEFAULT_TARGET_MAC        "" // AA:BB:CC:DD:EE:FF

/* Network ports exposed on the Tailscale VPN IP */
#define WOL_STANDARD_PORT         9
#define WOL_COMMAND_PORT          9999
#define WOL_HTTP_PORT             80

/* Setup Access Point ("esp32-connect") opened on boot */
#define SETUP_AP_SSID             "esp32-connect"
#define SETUP_AP_PASSWORD         "Set-Password"   // Minimum 8 characters for WPA2
#define SETUP_AP_INITIAL_MS       60000           // 1-minute initial window on boot (ms)
#define SETUP_AP_EXTEND_MS        120000          // Extend once by 2 minutes when webpage is hit (ms)
#define WIFI_CONNECT_TIMEOUT_MS   30000           // STA connect timeout before re-entering setup AP
#define WIFI_TX_POWER_LEVEL       WIFI_POWER_17dBm // Lower peak TX current to prevent USB brownouts

/* Onboard status LED pin for ESP32 DOIT DevKit V1 */
#define STATUS_LED_PIN            2

/* Set to 1 to enable Serial logs and CLI at 115200 baud, or 0 for silent mode */
#define ENABLE_SERIAL_LOGS        0