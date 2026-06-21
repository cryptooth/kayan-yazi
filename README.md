# Kayan Yazı — ESP32 WiFi Scrolling LED Matrix

<p align="center">
  <img src="images/IMG_0647.jpg" alt="Kayan Yazı — assembled scrolling LED matrix display" width="640">
</p>

A WiFi-controlled scrolling text display built on an **ESP32-C3** and **MAX7219** dot‑matrix panels. Configure everything from a phone or browser — no re‑flashing needed. Show your own messages, a live clock and date, headlines from any RSS feed, real‑time values from **Home Assistant / MQTT**, and even a little **PacMan** animation. Rows play in a playlist, and each row can be scheduled to appear only at certain times of day.

> The whole thing is a single Arduino sketch (`kayan_yazi.ino`) plus a self‑contained web interface served by the device.

---

## ✨ Features

- **Smart WiFi setup** — on first boot the device opens its own access point with a captive portal. Pick your network, type the password, done. Credentials are stored; it auto‑connects afterwards.
- **Web control panel** — responsive, mobile‑friendly UI served directly from the device. No app, no cloud.
- **Playlist engine** — add as many rows as you like; the display cycles through the enabled ones. Reorder, enable/disable, and choose how many times each row scrolls.
- **Row types**
  - **Text** — your own message. Supports live `{topic}` placeholders pulled from MQTT.
  - **Clock** — `14.30`, centered with a drop‑in animation (auto‑scrolls if it doesn't fit).
  - **Date** — `DD.MM.YY`.
  - **MQTT** — shows the latest message from a topic.
  - **PacMan** — animated PacMan eats a row of dots. 🟡
  - **RSS** — latest headlines from any RSS/Atom feed.
- **Time‑of‑day scheduling** — give any row a `HH:MM–HH:MM` active window (windows may wrap past midnight). Show "Good morning" only in the morning, news at commute time, a clock at night, etc.
- **MQTT / Home Assistant** — subscribe to topics and embed live values inside text. No port‑forwarding required.
- **RSS headlines** — paste a feed URL, choose how many headlines, refreshed automatically.
- **Time zone** — selectable UTC offset (default UTC+3).
- **Brightness & speed** — live sliders, persisted.
- **mDNS** — reach the device at `http://kayan-yazi.local` (name is configurable, so multiple units get unique names).
- **Password protection** — HTTP Basic Auth on the web UI and API.
- **Factory reset** — wipe everything back to defaults from the panel.
- **Persistent** — playlist and all settings survive power loss (stored in flash).

---

## 🧰 Hardware

| Part | Notes |
|------|-------|
| **ESP32‑C3** dev board | e.g. ESP32‑C3 SuperMini / DevKitM‑1 (any C3 board works) |
| **MAX7219 dot‑matrix module(s)** | 4‑in‑1 "FC‑16" type, 8×32 px each. One module = single screen, two daisy‑chained = double‑wide |
| **5 V power** | USB is fine for one module; use an external 5 V supply for two (see below) |
| **Jumper wires** | standard female‑female Dupont jumpers between the ESP and the matrix |
| **2.54 mm jumper caps (shunts)** | *dual‑screen build only* — the little black "shorting" jumpers from old hard‑drive / motherboard headers (a.k.a. *jumper caps / shunts / shorting blocks*). ~5 pcs, to bridge the two modules |
| **5‑pin 2.54 mm headers** | *dual‑screen build only* — soldered to module 1's output and module 2's input (see *Enclosure → Two‑screen build*) |
| **3D‑printed case** | two‑part snap‑fit enclosure, two sizes (see *Enclosure*) |

### Wiring (ESP32‑C3 → MAX7219)

The sketch uses **software SPI**, so the pins are freely chosen for C3 compatibility:

| MAX7219 pin | ESP32‑C3 pin |
|-------------|--------------|
| `VCC`       | `5V` (VIN/5V) |
| `GND`       | `GND` |
| `DIN`       | `GPIO6` |
| `CS` (LOAD) | `GPIO5` |
| `CLK`       | `GPIO4` |

> **Why these pins?** The ESP32‑C3 only has GPIO0–21. GPIO11–17 are reserved for internal flash, GPIO18/19 are native USB, GPIO20/21 are the serial port, and GPIO2/8/9 are strapping pins (GPIO9 is the BOOT button used for WiFi reset). Pins **6 / 5 / 4** are safe, free GPIOs.

### Two screens (daisy‑chain)

To make a double‑wide display, chain a second module:

- Module 1 `DOUT` → Module 2 `DIN`
- `CLK` and `CS` are shared (wired in parallel to both modules)
- `VCC` and `GND` shared

Then set the panel count in the sketch (see *Configuration*).

### Power note

Each 4‑panel module can draw up to ~0.5 A at full brightness, so two modules ≈ 1 A. Powering two panels from the ESP's 5 V pin can cause flicker/brown‑outs. Use a separate 5 V supply (common ground with the ESP), and/or keep the brightness moderate.

---

## 🖨️ Enclosure (3D printed)

The repository includes ready‑to‑print STL models for a custom case in **two sizes**. Each case is **two parts — a front and a back — that join with snap‑fit tabs** (no screws or glue needed). A separate **ESP cover** snaps on to enclose the ESP32‑C3 board. Inside, the ESP connects to the matrix with standard jumper wires.

All models are in the **`3D Models/`** folder:

| File | Part |
|------|------|
| `LED Matrix Single Screen Front.stl` | Single‑screen — front |
| `LED Matrix Single Screen Back.stl`  | Single‑screen — back |
| `LED Matrix Double Screen Front.stl` | Double‑screen — front |
| `LED Matrix Double Screen Back.stl`  | Double‑screen — back |
| `LED Matrix ESP Cover.stl`           | Cover for the ESP32‑C3 board (both sizes) |

**Assembly:** print the front and back that match your screen size plus the ESP cover. Seat the matrix module(s) in the front, run the jumper wires to the ESP, tuck the ESP under its cover, and press the back onto the front until the snap‑fit tabs click. No fasteners needed.

### Mounting the matrix with cable ties (recommended)

The MAX7219 module's mounting holes sit on the PCB **underneath the LED panels**, and the panels plug into sockets. Trying to screw the board down means popping out the end panels to reach the holes — and once the board is screwed in, getting the panels back out is awkward. A small **cable tie (zip tie)** makes this far easier:

1. Pull out the **leftmost and rightmost** 8×8 LED panels from their sockets (this exposes the PCB ends and the case's tie slots).
2. Secure the PCB to the front of the case with small cable ties through the slots.
3. Push the end panels back into their sockets.

To remove the module later, just **cut the cable ties from the back** of the case and lift the board out — no need to disturb the panels first.

### Making the pin header fit the case

The MAX7219 module usually ships with a **straight** pin header standing up off the board, which is too tall for the case. Desolder it and re‑solder the pins **flat against the back of the board at 90° (right‑angle)** so the whole assembly stays low‑profile and fits inside the enclosure.

### Two‑screen build: bridging the modules

For the double model I connected the two modules **directly, without loose wires**:

1. Solder a **5‑pin 2.54 mm header** to module 1's **output** and another to module 2's **input**.
2. Line the two headers up so each signal pin faces its counterpart.
3. Bridge each pin pair with a small **jumper cap** (the HDD‑style shorting block) — one per line: `DOUT→DIN` (data), `CLK`, `CS`, `VCC`, `GND`.

This keeps the two boards rigid and tidy next to each other. (Electrically it's the same daisy‑chain described in *Hardware → Two screens*: data flows module 1 `DOUT` → module 2 `DIN`, while `CLK`, `CS`, `VCC` and `GND` pass straight across.)

### Back‑panel reset holes

The back panel has two **1 mm holes** lined up with the ESP32‑C3's two buttons, so you can press them with a pin or paperclip **without opening the case**:

- **RESET** — reboots the device (hardware reset).
- **BOOT** — hold it down while powering on to force **WiFi setup mode** (forget the current network and re‑run the captive‑portal setup).

### Using a different ESP board

The ESP cover and mounts are sized for the ESP32‑C3 used here. If your board has a different footprint, you can simply stick it to the inside of the **back panel with double‑sided adhesive tape** instead of using the cover — try to keep its RESET/BOOT buttons near the reset holes if you want to use them. You'll also need to adjust the sketch (see *Software → Using a different ESP board*).

### Print settings

| | |
|---|---|
| **Printer** | BambuLab P2S |
| **Material** | Generic PETG |
| **Supports** | None needed |
| **Bed orientation** | The **double‑screen** case fits the build plate when placed **diagonally** |

No supports are required for any part. Lay the front and back flat; the double‑screen case is long, so rotate it diagonally on the plate to fit. Other printers/materials (e.g. PLA) should work fine too — these are just what this build was made with.

> *Tip:* assembly photos and screenshots can go in `docs/`.

---

## 💻 Software setup (Arduino IDE)

1. **Install the ESP32 board package** — in *Boards Manager*, install **esp32 by Espressif**. This provides WiFi, WebServer, DNSServer, Preferences, ESPmDNS, HTTPClient, WiFiClientSecure and `time`.
2. **Install libraries** (*Library Manager*):
   - **MD_Parola** (majicDesigns)
   - **MD_MAX72XX** (majicDesigns)
   - **PubSubClient** (Nick O'Leary) — for MQTT
3. **Select the board** — *Tools → Board →* **ESP32C3 Dev Module**.
4. *(Optional, for serial logs)* — *Tools →* **USB CDC On Boot: Enabled** so `Serial` prints over USB on the C3.
5. **Open `kayan_yazi.ino`**, set the panel count (below), and **Upload**.

### Configuration

A few `#define`s near the top of the sketch control the hardware:

| Define | Default | Meaning |
|--------|---------|---------|
| `MAX_DEVICES` | `4` | Number of 8×8 blocks. **`4` = single screen, `8` = two screens.** Must match your hardware exactly. |
| `HARDWARE_TYPE` | `FC16_HW` | Matrix module type. If text looks mirrored/scrambled, try `GENERIC_HW`, `PAROLA_HW` or `ICSTATION_HW`. |
| `DATA_PIN` / `CS_PIN` / `CLK_PIN` | `6 / 5 / 4` | DIN / CS / CLK pins. |
| `PAC_FROM_RIGHT` | `1` | PacMan direction. Set to `0` if it comes from the wrong side. |

A backup line for the dual‑screen panel count is kept commented in the sketch — switch the comment to flip between one and two screens.

> **⚠️ Single vs. dual screen:** always set **`MAX_DEVICES` to `4` for one screen or `8` for two**. This number must match the physical count of 8×8 blocks, or the text will be shifted/clipped.

### Using a different ESP board

This firmware is written for the **ESP32‑C3**. If you use a different ESP module, edit the relevant fields in the sketch before flashing:

- **Pins** — set `DATA_PIN` (DIN), `CS_PIN`, and `CLK_PIN` to free output GPIOs on your board, and `BOOT_BTN` to your board's BOOT button pin. The matrix driver uses **software SPI**, so any free output pins work — just avoid pins reserved for flash, USB, the serial port, or strapping.
- **Board selection** — pick the matching board in *Tools → Board*.
- **Buttons** — the RESET/BOOT button positions (and thus the back‑panel reset holes) may differ on another board.

---

## 🚀 First‑time setup

1. Power the device. With no saved network it starts in **setup mode** and the display scrolls instructions plus `192.168.4.1`.
2. On your phone, join the WiFi network **`KAYAN-YAZI-XXXX`** (the `XXXX` suffix is unique per device), password **`12345678`**.
3. A setup page should open automatically (captive portal). If not, open **`http://192.168.4.1`** in a browser.
4. Pick your home WiFi, enter its password, **Save & connect**.
5. The device reboots, connects, and scrolls **`Hello! <name>.local or IP: x.x.x.x`**. From now on it auto‑connects on every boot.

> **2.4 GHz only.** Like most IoT chips, the ESP32‑C3 connects to 2.4 GHz networks only. If your router broadcasts 2.4 and 5 GHz under the same name, make sure the 2.4 GHz band is enabled. On connection failure the display shows the reason (e.g. *wrong password*, *network not found*).

---

## 🎛️ Using the web interface

After connecting, open **`http://kayan-yazi.local`** (or the device IP) and log in:

- **Username:** `admin`
- **Password:** `12345678` (default — change it under *Security*)

<p align="center">
  <img src="images/webui.png" alt="Kayan Yazı web control panel" width="420">
</p>

The control panel lets you:

- **Build the playlist** — add rows, pick a type per row, set the scroll **Loops** (or **Headlines** for RSS), reorder with ▲/▼, toggle **On**, and delete.
- **Schedule rows** — untick **All day** to set an active `HH:MM–HH:MM` window per row.
- **Speed & Brightness** — global sliders.
- **Time zone** — for clock/date rows.
- **Device name** — sets the `name.local` address (give each unit a unique name).
- **MQTT** — connect to a broker / Home Assistant.
- **Security** — change the web password.
- **Forget WiFi** / **Factory reset**.

Press **Save & apply** to store and run your changes.

### Row types in detail

**Text** — type your message. You can embed live MQTT values with curly braces:

```
USD: {homeassistant/kapalicarsi/usd-satis} TL
```

Each `{topic}` is replaced with that topic's latest value (`...` until the first value arrives). A row may contain multiple placeholders.

**Clock / Date** — pulled from NTP using your time‑zone offset. Clock is `14.30`, date is `DD.MM.YY`. They display centered with a drop‑in effect when they fit, and scroll if they don't (e.g. the date on a single screen).

**MQTT** — put the topic in the text box (e.g. `home/livingroom/temp`); the row shows the latest message received on it.

**PacMan** — a self‑running animation; no text needed.

**RSS** — paste a feed URL and set **Headlines** (1–9). The device fetches the feed and scrolls the latest titles, refreshed every ~10 minutes.

---

## 🏠 MQTT / Home Assistant

Enable **MQTT** in the panel and fill in your broker details:

| Field | Example | Notes |
|-------|---------|-------|
| Broker address | `192.168.1.10` | your Home Assistant / Mosquitto IP |
| Port | `1883` | `8883` if using TLS |
| Username / Password | — | an MQTT user |
| TLS | off | enable for cloud brokers (cert validation is skipped) |

The panel shows a live **MQTT status** line and the list of subscribed **Topics** with their last values — handy for debugging. The device connects outbound to the broker and reconnects automatically, so no port‑forwarding is needed.

**Publishing a value from Home Assistant** (Developer Tools → Actions):

```yaml
action: mqtt.publish
data:
  topic: home/livingroom/temp
  payload: "21.4"
  retain: true
```

`retain: true` is recommended so the device shows the last value immediately on (re)connect.

---

## 📰 RSS feeds

Set a row's type to **RSS**, paste the feed URL, and choose how many headlines to show. The device follows redirects (http↔https), streams just the titles (so even feeds with huge article bodies work), decodes HTML entities, and normalizes smart quotes/dashes to plain ASCII for the matrix font.

Example feeds: `https://hnrss.org/frontpage`, `https://feeds.macrumors.com/MacRumors-All`.

---

## 🔌 API (curl)

The same endpoint the panel uses can be driven from scripts. All requests require the web credentials (`-u admin:password`).

Replace the playlist with a single text row:

```bash
curl -u admin:12345678 -X POST "http://kayan-yazi.local/playlist" \
  --data-binary "1|0|2|0|0|Hello from curl"
```

The line format is `on|type|turns|from|to|text`:

| Field | Meaning |
|-------|---------|
| `on` | `1` enabled, `0` disabled |
| `type` | `0` text, `1` clock, `2` date, `3` mqtt, `4` pacman, `5` rss |
| `turns` | scroll count (1–9), or headline count for RSS |
| `from` / `to` | active window in minutes from midnight (`0|0` = all day) |
| `text` | message / topic / feed URL |

Query parameters `speed`, `bright`, `tz`, `name`, `wpass`, and the `mq_*` MQTT fields can be appended to the URL.

---

## 🔁 Resetting

- **Forget WiFi** — clears the saved network and returns to setup mode (keeps playlist/settings). Also triggered by holding the **BOOT** button while powering on.
- **Factory reset** — erases *everything* (WiFi, playlist, settings, **password**). The web password returns to the default `12345678`.

---

## 🧭 Multiple devices

mDNS names must be unique on a network. If you run more than one unit, give each a different **Device name** in the panel (e.g. `living-room`, `kitchen`) and reach them at `living-room.local`, `kitchen.local`. The setup‑mode WiFi name is already made unique per device (`KAYAN-YAZI-XXXX`).

---

## 📸 Gallery

| | | |
|:---:|:---:|:---:|
| <img src="images/IMG_0648.jpg" width="240"> | <img src="images/IMG_0649.jpg" width="240"> | <img src="images/IMG_0650.jpg" width="240"> |

## 🗂️ Repository structure

```
kayan_yazi/
├── kayan_yazi.ino       ← the firmware (single sketch)
├── README.md
├── 3D Models/           ← printable STL files
│   ├── LED Matrix Single Screen Front.stl
│   ├── LED Matrix Single Screen Back.stl
│   ├── LED Matrix Double Screen Front.stl
│   ├── LED Matrix Double Screen Back.stl
│   └── LED Matrix ESP Cover.stl
└── images/              ← photos & screenshots
    ├── IMG_0647.jpg
    ├── IMG_0648.jpg
    ├── IMG_0649.jpg
    ├── IMG_0650.jpg
    └── webui.png
```

---

## 🛠️ Troubleshooting

| Symptom | Fix |
|---------|-----|
| Text mirrored or scrambled | Change `HARDWARE_TYPE` (try `FC16_HW`, `GENERIC_HW`, `PAROLA_HW`, `ICSTATION_HW`). |
| Half the display is blank / shifted | `MAX_DEVICES` doesn't match your panel count. |
| Can't connect to WiFi | Use a 2.4 GHz network; check the on‑screen error; re‑enter the password carefully. |
| `.local` address doesn't open | Some older Android devices lack mDNS — use the IP instead, or set a static IP in your router. |
| Clock shows `--.--` | NTP hasn't synced yet (needs internet); it updates within a few seconds. |
| RSS shows `(RSS http -11)` | Transient read timeout — it retries automatically; just wait for the next refresh or hit *Save & apply*. |
| No serial output on C3 | Enable *USB CDC On Boot* in the Arduino IDE. |

---

## 📦 Libraries & credits

- [MD_Parola](https://github.com/MajicDesigns/MD_Parola) and [MD_MAX72XX](https://github.com/MajicDesigns/MD_MAX72XX) by **MajicDesigns** — matrix text & effects.
- [PubSubClient](https://github.com/knolleary/pubsubclient) by **Nick O'Leary** — MQTT.
- [Arduino‑ESP32](https://github.com/espressif/arduino-esp32) by **Espressif** — core, WiFi, web server, mDNS, HTTP client, NTP.

---

## 📄 License

Released under the **MIT License** — free to use, modify and distribute, including the firmware, documentation and the 3D models. See [`LICENSE`](LICENSE). Attribution is appreciated but not required.
