# ESP32 AiDot Light Controller

A tiny standalone ESP32 firmware that controls **AiDot** Wi-Fi bulbs (on/off + brightness) from a simple web page. It's a stripped-down C++ port of Home Assistant's [`aidot` integration](https://github.com/home-assistant/core/tree/dev/homeassistant/components/aidot) and the [`python-aidot`](https://pypi.org/project/python-aidot/) library it uses. You don't need Home Assistant.

- **Setup:** join the ESP32's Wi-Fi, then type in your Wi-Fi details and your AiDot app login.
- **Control:** use the web page on your home network: on/off, a brightness slider per bulb, and All on / All off.
- **Local:** the AiDot cloud is used once to download each bulb's key. After that the ESP32 talks to the bulbs directly over your LAN, encrypted, so it keeps working even if the AiDot cloud is down.

Colour, colour temperature and effects are left out on purpose to keep it simple.

---

## 1. Flash it

**VS Code + PlatformIO** (recommended)
1. Install the *PlatformIO IDE* extension.
2. Open this folder, plug in the ESP32, and click **→ Upload** in the bottom status bar.
   - Default board is `esp32dev`. For an ESP32-S3 or C3, pick the `esp32-s3` / `esp32-c3` environment.
3. **Serial Monitor** (plug icon, 115200 baud) shows what's happening, including the IP address.

**Arduino IDE**
1. Install the *esp32* board package (Boards Manager) and the **ArduinoJson** library (v7).
2. Open `esp32_aidot/esp32_aidot.ino`, pick your board, then Upload.

## 2. Set it up (first boot)

1. On your phone or PC, join the Wi-Fi network **`ESP32`** (no password).
2. A setup page should pop up. If it doesn't, browse to **`http://192.168.4.1/`**.
3. Fill in:
   - your home **Wi-Fi name and password** (must be **2.4 GHz**; the ESP32 can't use 5 GHz)
   - your **AiDot app email and password**
   - your **country** (the same one you chose in the AiDot app)
4. Press **Save & connect**. The page shows the ESP32's new IP address. Write it down or bookmark it.

## 3. Use it

Reconnect your phone or PC to your normal Wi-Fi and open:

```
http://<ESP32's IP>/
```

For example `http://192.168.1.57/`. It's plain HTTP on **port 80**, so you don't add a port number. To find the IP, look at the setup page after saving, the serial monitor, or your router's device list. `http://aidot.local/` also works on most PCs and iPhones.

> Tip: give the ESP32 a fixed IP (a "DHCP reservation") in your router so the address never changes.

- **Re-sync bulbs from AiDot**: press this after adding or removing bulbs in the AiDot app.
- **Settings**: change your Wi-Fi or AiDot login, or **Erase everything**, which wipes all settings and goes back to the `ESP32` setup Wi-Fi.
- If the ESP32 can't join your Wi-Fi when it boots (for example, the router is down), it brings the `ESP32` setup network back. If nobody connects, it retries your Wi-Fi every 3 minutes.

### HTTP API (for scripts, buttons, other automations)

| Request | Does |
|---|---|
| `GET /api/state` | JSON list of bulbs: `name`, `online`, `on`, `bri` (1–100) |
| `GET/POST /api/set?i=0&on=1` | bulb 0 on (`on=0` = off) |
| `GET/POST /api/set?i=0&bri=40` | bulb 0 to 40 % (also turns it on) |
| `GET/POST /api/set?i=all&on=0` | every bulb off |
| `POST /api/refresh` | re-download the bulb list from the AiDot cloud |

`i` is the bulb's position in the list, starting at 0.

---

## How it works

| Step | Protocol (same as python-aidot 0.3.59) |
|---|---|
| Cloud login | `POST https://prod-{us,eu,jp}-api.arnoo.com/v35/users/loginWithFreeVerification`, with the password RSA-PKCS#1 v1.5-encrypted using AiDot's public key |
| Bulb list | `GET /houses`, then `GET /devices?houseId=…`. Keeps lights that have an `aesKey`. The list is saved in flash. |
| Find bulbs | AES-256-ECB JSON `devDiscoveryReq` broadcast to UDP port 6666. Bulbs reply with their device ID. |
| Control | TCP port 10000. Frame = `0x1EED`, int16 type, int32 length, then AES-128-ECB(JSON). `loginReq` first, then `setDevAttrReq {"OnOff":0/1,"Dimming":1–100}`. Pings every 30 s; reconnects automatically. |

Files in `esp32_aidot/`:

| File | Contents |
|---|---|
| `esp32_aidot.ino` | Wi-Fi, setup portal, settings storage, web server and API |
| `aidot_bulb.h` | LAN discovery and the TCP connection to each bulb |
| `aidot_cloud.h` | AiDot cloud login and bulb list |
| `aidot_crypto.h` | Self-contained AES-ECB and RSA-encrypt, so it builds on every ESP32 Arduino core (2.x–4.x) |
| `web_pages.h` | The web UI |
| `countries.h` | Country → cloud region table, generated from python-aidot |

`tools/test_crypto.py` builds the crypto code on a PC and checks it against python-aidot and the Python `cryptography` package: `pip install ziglang cryptography`, then `python tools/test_crypto.py`.

## Notes and limitations

- Up to 12 bulbs. Only bulbs in houses you **own** in the AiDot app are listed (same as Home Assistant).
- Your Wi-Fi and AiDot passwords are stored in the ESP32's flash so that "Re-sync" works. The control page has no login, so anyone on your Wi-Fi can switch your lights (same as the AiDot app on the LAN).
- HTTPS to the AiDot cloud doesn't verify the server certificate, to avoid bundling a CA store. The password is RSA-encrypted inside that connection anyway.
- The protocol was ported from python-aidot 0.3.59. The firmware compiles for ESP32, S3 and C3, and the crypto is tested against the Python library, but it hasn't been tested against every bulb model yet. If a bulb shows **Offline**, check the serial monitor output.

## Credits

Based on the Home Assistant `aidot` integration (Apache-2.0) and `python-aidot` (MIT). Not affiliated with AiDot.
