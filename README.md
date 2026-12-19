# ESP32 RainMaker 4-Channel Switchboard Firmware

Production-oriented Arduino C++ firmware for an **ESP32 DevKit V1** smart switchboard using **PlatformIO** and **ESP RainMaker** as the sole cloud/device-management platform.

---

## 1. Repository Layout — Which File to Use

| Path | Purpose | Edit? |
|------|---------|-------|
| `src/main.cpp` | **Active firmware source** (use this file for all changes) | Yes |
| `platformio.ini` | PlatformIO config & pinned versions (`espressif32@8.0.0`, `esp32dev`, 4 MB flash) | Only when changing platform/build settings |
| `partitions.csv` | 4 MB flash partition table (`nvs`, `otadata`, `ota_0`, `fctry`, `coredump`) | Do not change without re-evaluating OTA/NVS |
| `README.md` | This guide (setup, commands, Wi-Fi change, troubleshooting) | Keep updated |
| `AGENTS.md` | Project working rules and confirmed hardware facts | Reference |
| `backup/original_firmware/Arun_19-04-2026-new-code.ino` | **Original user sketch** | **Never overwrite** |

---

## 2. Required Hardware & Tools

- **Board:** ESP32 DevKit V1 (`ESP32-D0WD-V3` revision 3.1, 4 MB SPI flash)
- **USB Adapter:** Silicon Labs CP210x USB-to-UART Bridge (uses a **data** Micro-USB/USB-C cable, not charge-only)
- **USB Driver (Windows):** Silicon Labs CP210x VCP driver (shows up as `COM3` or similar)
- **Build & Flash Tool:** PlatformIO Core 6.2.0 (per-user install on Windows):
  ```powershell
  & "$env:USERPROFILE\.platformio\penv\Scripts\platformio.exe"
  ```
- **Pinned Frameworks (auto-installed by PlatformIO):**
  - Platform: `espressif32@8.0.0`
  - Arduino-ESP32 / ESP RainMaker / WiFiProv / Preferences: `3.3.12`
  - Provisioning security: `NETWORK_PROV_SECURITY_1` (per-device random 16-hex-char PoP in NVS namespace `DeviceAuth`)
- **Mobile App:** **ESP RainMaker** app (Android / iOS)
- **No external Arduino libraries needed:** `PubSubClient`, `ArduinoJson`, `WebServer`, and `ESPmDNS` were removed. Command-Response uses the built-in `esp_rmaker_cmd_resp` and `cJSON` libraries included with Arduino-ESP32 `3.3.12`.

---

## 3. Hardware Pin & RainMaker Mapping

RainMaker node name: **`Bedroom`** (`fw_version`: `1.0.3`, `model`: `OurDeals-4CH`)

| # | RainMaker Device | Type | Relay GPIO (active-low) | Rocker GPIO (`INPUT_PULLUP`, 20 ms debounce) |
|---|------------------|------|-------------------------|----------------------------------------------|
| 1 | `Fan` | `esp.device.fan` (power on/off + `Factory Reset` toggle) | `23` | `13` |
| 2 | `Daylight` | `Switch` | `22` | `12` |
| 3 | `Star` | `Switch` | `21` | `14` |
| 4 | `Hall Light` | `Switch` | `19` | `27` |

- **Blue onboard LED (Wi-Fi status):** GPIO `2` (ON when connected to Wi-Fi, OFF when disconnected/rebooting)
- **`BOOT` / Reset button:** GPIO `0`
  - Hold **3–10 seconds** and release → `RMakerWiFiReset(2)` (clears saved Wi-Fi only; keeps RainMaker ownership)
  - Hold **>10 seconds** → one-shot `RMakerFactoryReset(2)` (clears RainMaker provisioning & association)

> **Important implementation note:** `Fan` is instantiated using `Device(deviceName_1, ESP_RMAKER_DEVICE_FAN, &RelayPin1)` instead of Arduino-ESP32 `3.3.12`'s `Fan` wrapper class because that wrapper omits `this->setPrivateData(priv_data)` and causes a crash (`LoadProhibited` / `IllegalInstruction`) when toggled from the app.

---

## 4. Command Reference (Which Command for Which Task)

Run all commands in **PowerShell** from the project folder:

```powershell
cd C:\Users\vaish\OneDrive\Desktop\esp32
```

### Find which COM port your ESP32 is on
```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\platformio.exe" device list
```
Use this before flashing/monitoring if `COM3` is not found or you changed USB ports.

### Build firmware only (does not touch the board)
```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\platformio.exe" run -e esp32dev
```
Use this to verify `src/main.cpp` compiles cleanly and check RAM/Flash usage.

### Build and flash firmware to the ESP32 (preserves NVS & RainMaker ownership)
```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\platformio.exe" run -e esp32dev -t upload --upload-port COM3
```
Use this for normal updates. It does **not** erase NVS or factory-reset the node. Replace `COM3` if `device list` shows a different port.
> **Important:** Close any open Serial Monitor (`Ctrl+C`) before running upload, otherwise you will get `Access is denied`.

### Open Serial Monitor **without** resetting the ESP32 (recommended)
```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\platformio.exe" device monitor --port COM3 --baud 115200 --dtr 0 --rts 0
```
Use this to watch live logs without pulsing the DevKit V1's auto-reset circuit. Press **`Ctrl+C`** to exit.

### Open Serial Monitor **with** reset on connect (captures boot logs from the start)
```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\platformio.exe" device monitor --port COM3 --baud 115200
```
Use this when you want to see the ESP32 reboot from line 1. *(Opening or closing this will briefly turn the blue LED off while the ESP32 restarts — that is normal DevKit V1 hardware behavior.)*

### Read-only chip & flash size check (no flash write / no erase)
```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\python.exe" "$env:USERPROFILE\.platformio\packages\tool-esptool\esptool.py" --port COM3 --baud 115200 flash_id
```
Use this only to verify chip model and SPI flash size.

### When NOT to run erase / factory reset
Do **not** run `erase_flash` or `RMakerFactoryReset` unless explicitly needed — they wipe saved Wi-Fi, RainMaker node credentials, and pairing state.

---

## 5. How to Enable or Disable Serial Debug Logs

In `src/main.cpp`:

```cpp
#define ENABLE_DEBUG_LOGS 0
```

- **`0` (default / installed use):** Disables `[RMAKER]`, `[RELAY]`, `[ROCKER]`, `[CMD]`, and boot channel-map serial logs.
- **`1` (troubleshooting):** Prints every RainMaker write, relay GPIO transition, physical rocker toggle, and Command-Response action.

After changing this flag, re-run the **Build and flash** command above.

---

## 6. How to Provision the Board (First-Time Setup)

1. Flash `src/main.cpp` to the ESP32.
2. Open the Serial Monitor at `115200` baud to see the BLE provisioning QR code (`PROV_ArunArudra`) printed on first creation of the per-device PoP (persisted in NVS `DeviceAuth`).
   - *Keep the QR/PoP private — do not post or share it.*
3. Open the **ESP RainMaker** app → **Add Device** → scan the QR code.
4. Select your **2.4 GHz** Wi-Fi network (classic ESP32 does not support 5 GHz).
5. Wait until the node **`Bedroom`** appears with `Fan`, `Daylight`, `Star`, and `Hall Light`.

---

## 7. How to Change Wi-Fi

### Method A — Online, **without BLE**: RainMaker Command `4098` (`0x1002`)

Use this when the ESP32 is **already online** and you want to switch Wi-Fi remotely.

- **Command ID:** `4098` (`0x1002`)
- **Required role:** Primary User or Super Admin
- **Payload (WPA2/WPA3):**
  ```json
  {"ssid":"NewWiFiName","password":"NewWiFiPassword"}
  ```
- **Payload (open network):**
  ```json
  {"ssid":"OpenWiFiName","password":""}
  ```
- **Limits:** `ssid` 1–32 chars; `password` 0–63 chars.
- **Immediate reply:**
  ```json
  {"status":"ok","action":"switching_wifi","timeout_s":20}
  ```
- **Automatic rollback:** The ESP32 backs up the previous Wi-Fi config to NVS (`WifiTxn`) before switching. If it cannot obtain an IP on the new network within **20 seconds** (wrong password / out of range), it **automatically restores** the previous Wi-Fi.
- **Error replies:** `missing_json_payload`, `invalid_json`, `missing_ssid`, `invalid_ssid_length`, `invalid_password_type`, `invalid_password_length`, `ble_provisioning_active`, `wifi_change_in_progress`.
- **Security note:** With Command `4098`, the Wi-Fi password transits through ESP RainMaker Cloud Command-Response APIs/history (over TLS/MQTT). Use Command `4097` if you prefer entering credentials locally over BLE.

### Method B — Online, **via BLE**: RainMaker Command `4097` (`0x1001`)

Use this when the ESP32 is **already online** and you want to enter the new Wi-Fi credentials **locally over BLE**.

- **Command ID:** `4097` (`0x1001`)
- **Required role:** Primary User or Super Admin
- **Payload:** `{}` (empty / ignored)
- **Immediate reply:**
  ```json
  {"status":"ok","action":"ble_provisioning_starting","service":"PROV_ArunArudra"}
  ```
- **Steps:**
  1. Send Command `4097` to the `Bedroom` node.
  2. Within ~2 seconds, the ESP32 backs up the old Wi-Fi config in `WifiTxn`, stops STA auto-reconnect, and opens a **60-second** BLE provisioning window as `PROV_ArunArudra`.
  3. Re-provision the new Wi-Fi network from the **ESP RainMaker** app using the device QR/PoP.
  4. If nobody provisions within 60 seconds (or provisioning fails), the ESP32 restores the previous Wi-Fi config.

### Method C — Offline, using the physical `BOOT` button (`GPIO0`)

1. Hold **`BOOT` (`GPIO0`)** for **3–10 seconds**, then release *(do not hold past 10 seconds — >10 s triggers Factory Reset)*.
2. Only the saved Wi-Fi credentials are cleared (`RMakerWiFiReset(2)`); RainMaker ownership is preserved.
3. Re-provision over BLE in the ESP RainMaker app.

### Method D — Offline, waiting for the interim BLE recovery window

If the old router/hotspot is powered off and Wi-Fi stays disconnected for **120 seconds**, the firmware opens a **60-second** BLE provisioning window as `PROV_ArunArudra` and prints the QR over serial.

---

## 8. Quick Troubleshooting

| Symptom | Likely Cause | Fix |
|---------|-------------|-----|
| `Could not open COM3: Access is denied` | Serial Monitor is still open | Press **`Ctrl+C`** in the monitor terminal, then retry upload |
| `Could not open COM3: FileNotFoundError` | Board unplugged or charge-only USB cable | Reconnect with a data cable and run `platformio device list` |
| Blue LED turns off and back on when opening/closing monitor | DevKit V1 CP210x DTR/RTS auto-reset | Normal hardware behavior; use `--dtr 0 --rts 0` with `device monitor` |
| `Wi-Fi Disconnected! Router Reason Code: 2` once on boot | Initial association before connecting | Normal if followed by `Wi-Fi Connected Successfully!` |
| `Reason Code: 201` repeating | Saved AP/hotspot not found (`WIFI_REASON_NO_AP_FOUND`) | Turn on the 2.4 GHz AP/hotspot or use Method C/D |
| Tapping `Fan` crashes the ESP32 (older builds) | Arduino-ESP32 `3.3.12` `Fan` wrapper bug | Fixed in current `src/main.cpp` using `Device(name, ESP_RMAKER_DEVICE_FAN, &RelayPin1)` |
| QR/PoP changes on every reboot (older builds) | `Preferences::getString()` returns `17` (includes `\0`), old check was `== 16` | Fixed in current `src/main.cpp` (`existingLength == 17 && pop[16] == '\0'`) |
