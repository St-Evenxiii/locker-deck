# DOOR // NOTICE — Offline 4-Color E-Paper Door Display

Battery-optimized firmware and offline Web Bluetooth / Web Serial studio for:
- **MCU**: Seeed Studio **XIAO ESP32-S3 Plus**
- **Driver Board**: Seeed Studio **ePaper Driver Board for XIAO** (ON/OFF switch, JST battery connector, `BUSY = D2`)
- **Display**: **2.13" 4-Color (Black / White / Red / Yellow) e-Paper** (`122×250`, JD79676 / GDEY0213F51)

No WiFi is used anywhere in the firmware. Updates happen over **Bluetooth Low Energy (BLE)** from a phone/laptop or over **USB-C Serial**.

---

## How Deep Sleep & Waking Work (Small Battery Friendly)

Between updates, the firmware:
1. Never starts WiFi.
2. Puts the JD79676 e-paper controller into deep sleep (`0x02` Power Off + `0x07 0xA5` Deep Sleep) right after every screen refresh and tri-states all SPI pins.
3. Shuts down the BLE radio (`BLEDevice::deinit(true)`), turns off the onboard LED, and puts the XIAO ESP32-S3 Plus into true **deep sleep** (~30 µA).
4. **Does not needlessly redraw the screen on wake** — waking only starts BLE + USB listening so battery isn't wasted unless you actually send a new message or picture.

### Ways to Wake It Up to Send a New Message or Picture
Because deep sleep turns off the Bluetooth radio, wake the board right before connecting:
- **Board ON/OFF slide switch**: Flip OFF → ON.
- **XIAO onboard buttons**: Tap the tiny **`R` (Reset)** or **`B` (Boot / GPIO0)** button on the XIAO ESP32-S3 Plus.
- **Optional external door button (recommended if mounted in a case)**: Wire any simple momentary push-button between **`D4` (GPIO5)** and **`GND`** — pressing it wakes the board from deep sleep into the BLE update window!
- **USB-C**: Plugging into a computer wakes it up.

When awake, the small orange XIAO LED gives a gentle heartbeat blink (every 1.5s while waiting for BLE; double-blink when connected). After you send an update (or after the configurable 90-second inactivity window), it automatically goes right back to deep sleep.

---

## Updating Messages & Pictures (No WiFi)

### Option 1: Browser Studio (PC or Phone)
1. On your PC, double-click **`start-door-studio.bat`** (or run `python -m http.server 8090 --directory door-web` and open `http://localhost:8090` in Chrome or Edge).
   - For **phone use** at your door, host the single file `door-web/index.html` on any free static HTTPS host (GitHub Pages / Netlify / Cloudflare Pages) and open it in **Chrome on Android** or **Bluefy on iOS**.
2. Wake your door display (LED blinks).
3. Click **Connect Bluetooth** (`DOOR-DISPLAY`) or **Connect USB**.
4. Pick one of 3 tabs:
   - **1. Door Notice**: Quick presets (`COME ON IN`, `IN A MEETING`, `OUT RIGHT NOW`, `DEEP FOCUS`, `DO NOT DISTURB`, `SLEEPING`), custom title, subtag/ETA, color accent, pixel icon, and multi-line message.
   - **2. Small Picture + Message**: Upload any photo/icon or pick a built-in 4-color sticker (automatically dithered to 96×96 B/W/R/Y), or doodle on it, paired with your door status & message on the right.
   - **3. Full 4-Color Picture / Draw**: Full `250×122` 4-color photo dithering, freehand drawing, and text stamping.
5. Click **Send to Door & Deep Sleep** (or **Send & Stay Awake** if you want to keep tweaking).

### Option 2: Plain BLE UART Phone App (e.g. nRF Connect)
Connect to **`DOOR-DISPLAY`** (Nordic UART Service `6E400001-B5A3-F393-E0A9-E50E24DCCA9E`) and send newline-terminated commands:
- `STATUS:OUT FOR COFFEE`
- `SUBTAG:BACK AT 4 PM`
- `MSG:Leave parcels by the front door please!`
- `PRESET:4` (`0`..`5`)
- `FLIP` (rotate 180°)
- `SLEEP` (enter deep sleep immediately)
- `TIMEOUT:60` (change wake window in seconds, `20`..`600`)
- `WAKE:0` (optional periodic wake interval in minutes; `0` = manual wake only)

---

## Hardware Pinout (`Board_XIAO_ePaper_Driver`)

| Signal | XIAO ESP32-S3 Plus Pin | Notes |
| :--- | :--- | :--- |
| `EPD_RST` | `D0` (GPIO1) | ePaper Hardware Reset |
| `EPD_CS` | `D1` (GPIO2) | ePaper SPI Chip Select |
| `EPD_BUSY` | `D2` (GPIO3) | ePaper Busy Input |
| `EPD_DC` | `D3` (GPIO4) | ePaper Data/Command |
| `EPD_SCLK` | `D8` (GPIO7) | SPI Clock |
| `EPD_MISO` | `D9` (GPIO8) | SPI MISO |
| `EPD_MOSI` | `D10` (GPIO9) | SPI MOSI |
| `WAKE_EXT` | `D4` (GPIO5) | Optional external wake button to `GND` (Active LOW, RTC wakeup) |
| `WAKE_BOOT` | `GPIO0` | Onboard XIAO `B` button (Active LOW, RTC wakeup) |
| `STATUS_LED` | `GPIO21` (`LED_BUILTIN`) | Active LOW heartbeat while awake; OFF in deep sleep |
