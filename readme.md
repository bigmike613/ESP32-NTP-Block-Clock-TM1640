# ESP32 NTP Block Clock (TM1640)

Wi-Fi connected digital clock with **web-based configuration** - no hardcoded credentials needed. Syncs time via NTP and displays on TM1640 4-digit LED modules (common in block/cube clocks).

## Features
- **Captive portal setup** - configure Wi-Fi, timezone, NTP server, and brightness on first boot
- **Web interface** - manage settings at `http://ntp-clock-xxxx.local` or device IP
- **8 US timezones** with automatic DST transitions
- **OTA updates** via Arduino IDE or PlatformIO
- **Persistent storage** - settings survive reboots
- 12-hour display with AM/PM indicators and blinking colon
- Visual alarm when the time has not been confirmed by NTP
- Retries the saved Wi-Fi automatically after an outage

`XXXX` below stands for the last 4 characters of the clock's MAC address, so several clocks can share a network.

## Hardware
- **ESP32** (any Arduino-compatible variant)
- **TM1640 4-digit LED display** (works with many block clock modules like [this 2.5" cube](https://www.amazon.com/dp/B07PFGG8C9))

### Wiring
```
TM1640 DIO → ESP32 GPIO 12
TM1640 CLK → ESP32 GPIO 13
TM1640 STB → ESP32 GPIO 7
GPIO 14 → Optional power control
VCC/GND → Appropriate power rails
```
NOTE: Some TM1640 modules require 5V. Check your module's specs.

## Software Requirements
Install via Arduino Library Manager:
- **TM16xx LEDs and Buttons** by Maxint
- Built-in ESP32 libraries (WiFi, WebServer, DNSServer, Preferences, ESPmDNS, ArduinoOTA)

Time sync uses the ESP32's built-in SNTP client, so no NTP library is needed.

## Quick Start

### 1. Flash Firmware
Open `ESP_NTP_CLOCK_DST_GUI/ESP_NTP_CLOCK_DST_GUI.ino` and upload it to the ESP32 via USB. No configuration needed.

### 2. Initial Setup
- Connect to Wi-Fi network: **NTP-Clock-XXXX** (password: `clocksetup`)
- Captive portal opens automatically, or navigate to `http://192.168.4.1`
- Select your Wi-Fi network from the scanner
- Check the timezone (matched to your phone or computer when possible), NTP server (default: `pool.ntp.org`), and brightness (0-7)
- Save and restart

### 3. Access Web Interface
After connecting, access at:
- `http://ntp-clock-xxxx.local` (if mDNS works)
- `http://[IP_ADDRESS]` (check your router)

## Web Interface Pages
- **Status (/)** - WiFi info, current time, NTP sync status; updates live every 10 seconds
- **Identify Clock** (button on the status page) - shows the last 4 characters of the MAC address on the display for 10 seconds; B and D appear as lowercase b and d
- **Settings (/settings)** - Change timezone, NTP server, brightness
- **Reset (/reset)** - Factory reset to AP mode

## Supported Timezones
Eastern, Central, Mountain, Pacific, Alaska, Hawaii (no DST), Arizona (no DST), UTC

DST transitions: 2nd Sunday in March (spring forward), 1st Sunday in November (fall back)

## Display Info
- **Format:** 12-hour with blinking colon (updates every 500ms)
- **AM/PM indicators:** Separate segment indicators
- **NTP sync failure:** Alarm indicator illuminates until the first sync, and after 35 minutes without one
- **Time never set:** Shows dashes
- **Connection status:** Shows "CON" while connecting

## OTA Updates
- **Hostname:** `NTP-CLOCK-XXXX`
- **Default password:** `admin`

**Arduino IDE:** Tools → Port → Network Ports → the clock  
**PlatformIO:** Add `upload_protocol = espota` and `upload_port = ntp-clock-xxxx.local` to platformio.ini

## Troubleshooting

**Clock shows "CON" continuously**  
Wi-Fi connection failed. After about 15 seconds the clock opens its setup network. If nobody uses the setup page for 5 minutes, it restarts and tries the saved Wi-Fi again, so it recovers by itself after a router outage. To move it to a new network, join the setup network and enter the new details.

**NTP sync fails (alarm indicator on)**  
Check internet connectivity, verify NTP server is reachable, ensure firewall allows UDP port 123.

**Display blank**  
Check power/wiring, verify brightness isn't 0, power cycle the ESP32.

**Can't access web interface**  
Use IP address instead of .local, check router for device IP, access via http:// not https://.

**OTA fails**  
Verify password, confirm same LAN, check firewall port 3232, try USB upload.

## Configuration Notes
- **Settings storage:** ESP32 NVS (non-volatile storage)
- **NTP sync:** Every 10 minutes
- **Default passwords:** AP: `clocksetup`, OTA: `admin` - change both for production use
- **Wi-Fi password** stored in plaintext in NVS - no external data transmission except NTP queries


---
**Compatible with:** ESP32 Arduino Core 3.x (built with 3.3.5)
