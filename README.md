# ESP32 Tailscale Wake-on-LAN Bridge

An Arduino-framework PlatformIO project for the **ESP32 WROOM** (`esp32doit-devkit-v1`) that joins your home WiFi network and connects directly to your **Tailscale** tailnet (via WireGuard + DERP relay). Once online, you can wake any computer or LAN device by MAC address from anywhere over mobile data using your phone's web browser, a Wake-on-LAN app, or a UDP command.

```
[Phone on Mobile Data + Tailscale]
        |  (WireGuard / DERP)
        v
[ESP32 on Home WiFi (100.x.y.z)]
        |  (UDP Broadcast, Port 9)
        v
[Target PC / LAN Devices (WOL Magic Packet)]
```

---

## Features

- **Direct Tailscale Integration:** Runs an embedded Tailscale client (`ts2021` coordination, WireGuard, DISCO, STUN, and DERP fallback) directly on a standard ESP32 DevKit V1 without PSRAM. No port forwarding or dynamic DNS is needed on your home router.
- **Mobile Browser Web UI (TCP Port `80`):**
  - Visit `http://<ESP32_TAILSCALE_IP>/` from any device on your tailnet.
  - One-tap **Wake** button using your configured `DEFAULT_TARGET_NAME` (without exposing its MAC address on the web page).
  - Manual MAC address input form to wake any other device on your LAN.
  - Direct endpoint `http://<ESP32_TAILSCALE_IP>/wake` (default target) and `http://<ESP32_TAILSCALE_IP>/wake?mac=AA:BB:CC:DD:EE:FF`.
  - **Wi-Fi Settings (`/wifi`):** Scan and choose nearby 2.4 GHz networks or type any SSID and password manually, confirm, save to NVS, and reboot directly onto the new Wi-Fi and Tailscale.
- **`esp32-connect` Setup AP (Away-from-Home Wi-Fi Provisioning):**
  - On boot, the ESP32 opens a password-protected Wi-Fi hotspot (`esp32-connect`, password `Set-Password`) for **1 minute** (`http://192.168.4.1/` with captive portal).
  - If the setup webpage is opened during that 1-minute window, the timer extends once by **2 minutes** so you can choose or write new Wi-Fi credentials, save to NVS, and reboot immediately into the new Wi-Fi and Tailscale.
  - If nothing is submitted before the timer expires, it closes `esp32-connect` and falls back to the saved Wi-Fi and Tailscale as usual.
- **Standard WoL & Command UDP Listeners:**
  - **UDP Port `9`:** Accepts standard 102-byte Wake-on-LAN magic packets from mobile WoL apps.
  - **UDP Port `9999`:** Accepts text commands (`wake <MAC>`, `wol <MAC>`, `<MAC>`, or `ping` -> `pong`).
- **Silent Production Toggle:** Single macro `ENABLE_SERIAL_LOGS` in `include/config.h` compiles out all `Serial`, `printf`, and ESP-IDF UART logs when set to `0`.
- **Optional NVS Storage & Serial CLI:** Save or update WiFi, Tailscale, and target settings over USB Serial (`115200` baud) when `ENABLE_SERIAL_LOGS` is `1`.

---

## Requirements

- **Hardware:**
  - ESP32 WROOM (`esp32doit-devkit-v1`, 4 MB Flash, no PSRAM required)
  - USB data cable (and Silicon Labs CP210x or CH340 USB-to-UART driver installed on your computer)
  - Target PC connected via **wired Ethernet** to the same home router (recommended, as most motherboards only support WoL over Ethernet)
- **Software:**
  - [VS Code](https://code.visualstudio.com/) with the [PlatformIO IDE extension](https://platformio.org/platformio-ide), or pioarduino CLI (`pio`)
  - A [Tailscale](https://tailscale.com/) account installed on your phone / remote device

---

## Flashing & Setup Guide

### Step 1: Create a Tailscale Auth Key

1. Open [Tailscale Admin Console -> Keys](https://login.tailscale.com/admin/settings/keys).
2. Click **Generate auth key...**.
3. Enable **Reusable** (recommended if you re-flash or reset the device) and generate the key (`tskey-auth-...`).
4. Copy the key immediately; it is only shown once.

### Step 2: Configure `include/config.h`

Open `include/config.h` and update the settings for your network:

```c
#define DEFAULT_WIFI_SSID         "YOUR_WIFI_SSID"
#define DEFAULT_WIFI_PASSWORD     "YOUR_WIFI_PASSWORD"
#define DEFAULT_TAILSCALE_KEY     "tskey-auth-YOUR_KEY_HERE"
#define DEFAULT_TAILSCALE_NAME    "esp32-wol"

#define DEFAULT_TARGET_NAME       "My PC"
#define DEFAULT_TARGET_MAC        ""

#define ENABLE_SERIAL_LOGS        1
```

| Macro | Description |
| :--- | :--- |
| `DEFAULT_WIFI_SSID` / `DEFAULT_WIFI_PASSWORD` | Your 2.4 GHz home WiFi credentials (ESP32 does not support 5 GHz WiFi). |
| `DEFAULT_TAILSCALE_KEY` | The `tskey-auth-...` key generated in Step 1. |
| `DEFAULT_TAILSCALE_NAME` | Hostname shown in your Tailscale admin console. |
| `DEFAULT_TARGET_NAME` | Label shown on the quick-wake button on the web page (e.g., `My PC`). |
| `DEFAULT_TARGET_MAC` | MAC address used when tapping the quick-wake button (e.g., `"AA:BB:CC:DD:EE:FF"`). Leave `""` to hide the quick-wake button and use the manual input box only. |
| `ENABLE_SERIAL_LOGS` | Set to `1` during first flash so you can read the assigned `100.x.y.z` Tailscale IP in the Serial Monitor. Set to `0` afterwards for silent operation. |
| `SETUP_AP_SSID` / `SETUP_AP_PASSWORD` | Temporary setup hotspot credentials (`esp32-connect` / `Set-Password`) opened on boot for changing Wi-Fi without reflashing. |
| `SETUP_AP_INITIAL_MS` / `SETUP_AP_EXTEND_MS` | Initial setup AP boot window (`60000` ms = 1 min) and one-time extension (`120000` ms = 2 min) when the setup webpage is opened. |
| `WIFI_CONNECT_TIMEOUT_MS` | How long (`30000` ms) to wait for saved Wi-Fi before re-opening `esp32-connect`. |

> **Before pushing to GitHub:** Do not commit real WiFi passwords, auth keys, or MAC addresses in `include/config.h`. Keep placeholders in your repository or revert `include/config.h` before committing.

### Step 3: Build and Flash to the ESP32

1. Plug the ESP32 DevKit V1 into your PC via USB.
2. **Using VS Code + PlatformIO:**
   - Open the project folder in VS Code.
   - Wait for PlatformIO to finish indexing dependencies.
   - Click **Upload** (right arrow icon in the bottom status bar) to compile and flash `COMx`.
   - Click **Serial Monitor** (plug icon, `115200` baud) to inspect the startup logs.
3. **Using PlatformIO CLI:**
   ```bash
   pio run --target upload
   pio device monitor -b 115200
   ```
   *(If your board has multiple COM ports, pass `--upload-port COM3` or `/dev/ttyUSB0`.)*

### Step 4: Note Your Tailscale IP & Disable Serial Logs

1. Watch the Serial Monitor output after boot. Within ~10 to 15 seconds, the ESP32 will print:
   ```
   Tailscale IP  : 100.x.y.z
   Browser UI    : http://100.x.y.z/ (port 80)
   ```
2. In the [Tailscale Admin Console](https://login.tailscale.com/admin/machines), find your ESP32 node (`esp32-wol`), click `...` -> **Disable key expiry** so it stays authenticated permanently.
3. Change `#define ENABLE_SERIAL_LOGS 1` back to `0` in `include/config.h` and upload once more so UART logging and Serial polling are completely compiled out.

### Step 5: Enable Wake-on-LAN on Your Target PC

1. **Find your PC's Ethernet MAC address:**
   - Windows: Run `ipconfig /all` or `getmac /v` and copy the Physical Address of your Ethernet adapter.
   - Linux: Run `ip link` and copy the `link/ether` MAC address.
2. **BIOS / UEFI Settings:**
   - Enable **Wake on LAN** / **Power On By PCI-E Device**.
   - Disable **ErP Ready** / **Deep Sleep** if present (ErP cuts standby power to the NIC).
3. **Windows Adapter & Power Settings:**
   - Open **Device Manager** -> **Network adapters** -> your Ethernet adapter -> **Properties**:
     - Under **Power Management**, enable *Allow this device to wake the computer* and *Only allow a magic packet to wake the computer*.
     - Under **Advanced**, enable *Wake on Magic Packet*.
   - Under **Control Panel -> Power Options -> Choose what the power buttons do**, uncheck **Turn on fast startup** if you want WoL to work from full shutdown (`S5`), not only Sleep (`S3`).

---

## Usage from Mobile Data

Ensure **Tailscale is ON** on your phone (with mobile data active , **does not work when connected `DEFAULT_WIFI_SSID`, will work on every other WIFI (2.4ghz only)**).

1. **Browser Web Page (Easiest):**
   - Open `http://<ESP32_TAILSCALE_IP>/` (or `http://esp32-wol/` if MagicDNS is enabled).
   - Tap **Wake \<Target Name\>** for your default PC, or enter any device's MAC address (`AA:BB:CC:DD:EE:FF`, `AA-BB-CC-DD-EE-FF`, or `AABBCCDDEEFF`) and press **Send Wake-on-LAN**.
   - You can bookmark `http://<ESP32_TAILSCALE_IP>/` or add it to your phone's home screen.
2. **Mobile WoL Apps:**
   - Host / IP: `<ESP32_TAILSCALE_IP>`
   - Port: `9`
   - MAC: target PC MAC address
3. **UDP Command (Termux / Linux / macOS):**
   ```bash
   echo "ping" | nc -u -w 2 <ESP32_TAILSCALE_IP> 9999
   echo "wake AA:BB:CC:DD:EE:FF" | nc -u -w 2 <ESP32_TAILSCALE_IP> 9999
   ```

---

## Changing Wi-Fi Away from Home (`esp32-connect`)

If you take the ESP32 somewhere your saved home Wi-Fi is out of range (or want to switch networks before connecting):

1. Power on the ESP32. It opens the **`esp32-connect`** Wi-Fi hotspot for **1 minute** (faster `150 ms` LED blink).
2. Connect your phone or laptop to **`esp32-connect`** using password **`Set-Password`**, and open `http://192.168.4.1/` (or tap the captive-portal prompt).
3. Opening the page extends the setup window once by **2 minutes**. Choose a scanned 2.4 GHz network or type an SSID manually, enter the password, and click **Confirm & Reboot**.
4. The ESP32 saves the new credentials to NVS (overriding `include/config.h` defaults) and reboots straight onto the new Wi-Fi and Tailscale. *(Tip: forget `esp32-connect` on your phone afterwards so it does not auto-rejoin on future boots.)*

---

## Status LED Behavior (GPIO 2)

| Pattern | Meaning |
| :--- | :--- |
| Very fast blink (`150 ms`) | `esp32-connect` setup AP active (1 min, +2 min if page opened) |
| Fast blink (`250 ms`) | Connecting to WiFi or Tailscale |
| Solid ON | Connected to WiFi and Tailscale |
| 3 quick flashes | WoL magic packet broadcast sent |
| Slow blink (`800 ms`) | Missing Tailscale config or initialization failed |

---

## Serial CLI Commands (`ENABLE_SERIAL_LOGS 1`)

Type any command in the `115200` baud Serial Monitor:

- `status` / `help` : Show WiFi IP, Tailscale IP, peer count, and free heap
- `wol <MAC>` : Test sending a WoL magic packet directly from Serial
- `set ssid <value>` : Save WiFi SSID to NVS
- `set pass <value>` : Save WiFi password to NVS
- `set key <value>` : Save Tailscale auth key to NVS
- `set name <value>` : Save Tailscale hostname to NVS
- `set target <value>` : Save web page quick-wake button name to NVS
- `reboot` : Restart the ESP32
- `clear` : Erase saved NVS settings and reboot

---

## Security Notes

- **Access Scope:** HTTP port `80` and UDP ports `9`/`9999` listen on all interfaces (`INADDR_ANY`), meaning any device on your home LAN or any peer allowed by your Tailscale ACLs can trigger WoL packets. Use [Tailscale ACLs](https://tailscale.com/kb/1018/acls) to restrict which tailnet devices can reach `esp32-wol` on ports `80`, `9`, and `9999`.
- **Credential Handling:** `include/config.h` stores WiFi and Tailscale credentials in plain source prior to compilation. Never push your filled-in `include/config.h` to a public repository.
- **DERP TLS:** Because standard ESP32 hardware lacks PSRAM and stores full WireGuard + HTTP2 state in limited internal DRAM, the vendored DERP TLS client configures `MBEDTLS_SSL_VERIFY_NONE` on the outer HTTPS relay socket (inner WireGuard and DISCO frames remain end-to-end authenticated and encrypted with peer keys, and `ts2021` coordination uses pinned Noise server keys).

---

## Credits

This project builds on and vendors code from the following open-source repositories:

- **[medinajaime/esp32-wakeonlan](https://github.com/medinajaime/esp32-wakeonlan):** Tailscale C component and non-PSRAM ESP32 Wake-on-LAN architecture.
- **[CamM2325/microlink](https://github.com/CamM2325/microlink):** MicroLink ESP32 Tailscale client implementation (`ts2021` Noise coordination, DISCO, STUN, and DERP).
- **[smartalock/wireguard-lwip](https://github.com/smartalock/wireguard-lwip):** WireGuard network interface for lwIP (Daniel Hope / Floorsense Ltd).
- **[pioarduino/platform-espressif32](https://github.com/pioarduino/platform-espressif32):** ESP32 Arduino framework platform for PlatformIO.
- **Cryptography Research (`x25519`):** Reference Curve25519 implementation included under `lib/wireguard_lwip/src/crypto/refc`.
