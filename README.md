# ESP32 AiDot Light Controller

A tiny standalone ESP32 firmware that controls **AiDot** Wi-Fi bulbs (on/off + brightness) from a simple web page. It's a stripped-down C++ port of Home Assistant's [`aidot` integration](https://github.com/home-assistant/core/tree/dev/homeassistant/components/aidot) and the [`python-aidot`](https://pypi.org/project/python-aidot/) library it uses. You don't need Home Assistant.

- **Setup:** join the ESP32's Wi-Fi, then type in your Wi-Fi details and your AiDot app login.
- **Control:** use the web page on your home network: on/off, a brightness slider per bulb, and All on / All off.
- **Knob:** an optional rotary encoder (KY-040 style). Turn it for brightness (slow turns make fine steps, fast spins make big jumps), click it to toggle, and set what a double click or hold does.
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

## 2. Wire the rotary knob (optional)

Your knob has 5 pins: **CLK, DT, SW, +, GND**. Connect them like this:

| Knob pin | ESP32 dev board (ESP32-WROOM "esp32dev") | ESP32-S3 / ESP32-C3 boards |
|---|---|---|
| **CLK** | **GPIO 32** (labelled `D32` / `32`) | GPIO 4 |
| **DT** | **GPIO 33** (`D33` / `33`) | GPIO 5 |
| **SW** (push button) | **GPIO 25** (`D25` / `25`) | GPIO 6 |
| **+** | **3V3** (3.3 V pin) | 3V3 |
| **GND** | **GND** | GND |

```
  Knob            ESP32 dev board
  ─────           ───────────────
  CLK  ─────────  GPIO 32
  DT   ─────────  GPIO 33
  SW   ─────────  GPIO 25
  +    ─────────  3V3      ← 3.3 V, NOT 5V/VIN
  GND  ─────────  GND
```

- Connect **+ to 3V3, not 5V or VIN**. The knob's pull-up resistors connect to `+`, so 5 V there would put 5 V on the ESP32's pins.
- These pins were picked because they're safe on every common dev board: they aren't boot or flash pins, and they have internal pull-ups.
- **Different pins:** edit `KNOB_DEFAULT_CLK` / `DT` / `SW` at the top of `esp32_aidot/knob.h`. Or, in PlatformIO, add `build_flags = -DKNOB_PIN_CLK=26 -DKNOB_PIN_DT=27 -DKNOB_PIN_SW=14` to `platformio.ini`. On the classic ESP32, avoid GPIO 0, 2, 5, 12, 15 and 6–11 (boot and flash pins). Avoid 34–39 for SW, because those pins have no pull-ups.
- **Test the wiring:** `tools/knob_test` is a small test program. Flash it with `python -m platformio run -d tools/knob_test -t upload`, open the serial monitor (`python -m platformio device monitor -b 115200`), and it walks you through turning, clicking and holding, printing the brightness % as you go. Re-flash the main firmware afterwards; your settings are kept.
- **Check the wiring:** open the **Knob** page (below). Its *Live* box shows each turn and click as it happens. If turning right makes the light dimmer, tick **Reverse direction**.

## 3. Set it up (first boot)

1. On your phone or PC, join the Wi-Fi network **`ESP32`** (no password).
2. A setup page should pop up. If it doesn't, browse to **`http://192.168.4.1/`**.
3. Fill in:
   - your home **Wi-Fi name and password** (must be **2.4 GHz**; the ESP32 can't use 5 GHz)
   - your **AiDot app email and password**
   - your **country** (the same one you chose in the AiDot app)
4. Press **Save & connect**. The page shows the ESP32's new IP address. Write it down or bookmark it.

## 4. Use it

Reconnect your phone or PC to your normal Wi-Fi and open:

```
http://<ESP32's IP>/
```

For example `http://192.168.1.57/`. It's plain HTTP on **port 80**, so you don't add a port number. To find the IP, look at the setup page after saving, the serial monitor, or your router's device list. `http://aidot.local/` also works on most PCs and iPhones.

> Tip: give the ESP32 a fixed IP (a "DHCP reservation") in your router so the address never changes.

- **Knob** (`http://<ESP32's IP>/knob`): the knob's settings page:
  - **Bulbs this knob controls:** choose **All my bulbs** (the default group, which includes any new bulbs automatically) or **Only these bulbs**, then tick the ones you want. The chosen bulbs act as one group: they turn on, off and dim together.
  - **Step when turning slowly / spinning fast:** for example, 2% per click when turning slowly, up to 10% per click when spinning fast. The step grows smoothly with speed. Set both the same to get fixed steps.
  - **Single click / double click / press & hold:** choose an action for each: toggle, full brightness, night light (a dim level you set), switch knob to next bulb, all lights on, all lights off, or do nothing. Defaults: click = toggle, hold = full brightness, double click = do nothing. With double click off, single clicks react instantly; with it on, the ESP32 waits about 0.3 s for a second click.
  - **Click guard** (default 250 ms): after a click fires, any extra press within this time is ignored, so an accidental double tap or a bouncy switch never toggles twice. Presses while you are turning the knob are ignored too. Every press also has to be held steady for 30 ms to count, which filters out switch bounce.
  - **Switch knob to next bulb:** each use moves the knob to the next ticked bulb on its own, then back to all of them. The selected bulb blinks so you can see which one it is. After 30 s without use, it goes back to controlling all ticked bulbs.
- **Re-sync bulbs from AiDot**: press this after adding or removing bulbs in the AiDot app.
- **Settings**: change your Wi-Fi or AiDot login, or **Erase everything**, which wipes all settings and goes back to the `ESP32` setup Wi-Fi.

### If something goes wrong (it fixes itself)

| Problem | What the ESP32 does |
|---|---|
| Can't join your Wi-Fi at boot (router down, password changed) | Brings the **`ESP32`** setup network back so you can fix it. If nobody connects, it retries your Wi-Fi every 3 minutes. |
| Wi-Fi drops while running | Retries every 15 s. If it's still down after 2 minutes, it restarts, which brings the `ESP32` setup network up (see above). |
| The program freezes | A watchdog restarts it after 90 s. |
| It crashes | It restarts automatically. After 3 crashes in a row it starts in **safe mode**: just the `ESP32` setup network, so you can change settings. |
| Memory runs low | It restarts. |
| AiDot cloud unreachable during setup | It keeps retrying the bulb download, every 5 minutes at first and backing off to once an hour. |
| A bulb goes offline | It reconnects automatically. |
| You want to start over | Hold the board's **BOOT** button for 5 seconds, or press **Erase everything** in Settings. Wi-Fi, login, bulbs and knob settings are all wiped and it restarts in setup mode. |

The board's blue LED is kept off. The red power LED is hard-wired, so it can't be turned off in software.

### HTTP API (for scripts, buttons, other automations)

| Request | Does |
|---|---|
| `GET /api/state` | JSON list of bulbs: `name`, `online`, `on`, `bri` (1–100) |
| `GET/POST /api/set?i=0&on=1` | bulb 0 on (`on=0` = off) |
| `GET/POST /api/set?i=0&bri=40` | bulb 0 to 40 % (also turns it on) |
| `GET/POST /api/set?i=all&on=0` | every bulb off |
| `POST /api/refresh` | re-download the bulb list from the AiDot cloud |
| `GET /api/knob` | what the knob currently controls, and its last input |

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
| `knob.h` | Rotary encoder: interrupt decoder, button click/double/hold, speed-based steps, knob settings |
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
