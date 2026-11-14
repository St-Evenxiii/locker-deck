# LOCKER // DECK — EN05 Bluetooth 4-Color E-Paper Locker Badge

Custom firmware and Web Bluetooth controller for the **Seeed Studio XIAO ePaper Display Board EN05 (V1.11, XIAO nRF52840 Plus)** paired with the **2.13" 4-Color (Black / White / Red / Yellow) E-Paper Display (250×122, JD79676)**.

## Features
- **3 Cyberdeck Display Modes (250×122 4-Color BWRY)**:
  1. **Mode 0 — Tactical Cyberdeck HUD**: Top telemetry header (Callsign, Location/ETA sub-tag, Live Battery %), diagonal hazard-striped 16×16 pixel-art icon pod, bold status banner (`IN OFFICE`, `IN A MEETING`, `OUT TO LUNCH`, etc.), and a tabbed **Note to Visitors** box with auto-scaling word-wrapped text.
  2. **Mode 1 — Big Sticky Note / Poster Mode**: Compact status header + hazard divider and a full-screen high-contrast bulletin area for longer or larger messages to anyone stopping by your locker.
  3. **Mode 2 — 4-Slot Locker Pinboard / Checklist**: Splits notes separated by `;` or newlines into 4 numbered, color-coded locker checklist items (`01`..`04`).
- **On-Device Physical Button Controls (EN05 Side Keys)**:
  - **`KEY1` (`D1`)**: Cycle through 6 built-in status presets (`IN OFFICE`, `IN A MEETING`, `OUT TO LUNCH`, `DEEP FOCUS`, `DO NOT DISTURB`, `GONE FOR DAY`) right at your locker without needing your phone.
  - **`KEY2` (`D2`)**: Switch between the 3 display layout modes (`Tactical HUD` → `Big Sticky Note` → `4-Slot Pinboard`).
  - **`KEY3` (`D9`)**:
    - **Short press**: Restart fast BLE advertising + force display refresh.
    - **Hold (>1 sec)**: Flip display orientation 180° (`Rotation 3` ↔ `Rotation 1`) so you can mount the locker board with buttons on either side.
- **Persistent Flash Storage (`InternalFS`)**: Saves your current status, note, callsign, layout mode, and orientation in onboard flash (`/locker5.dat`) so everything survives battery swaps or power-switch toggles.
- **Battery-Optimized for Locker Use**:
  - Cuts power to the ePaper panel rail (`D6`) and puts the JD79676 controller into deep sleep immediately after each refresh (0 mA panel draw when idle).
  - Keeps the battery voltage divider (`A5`) disabled except during the 4 ms ADC sample window on `A0`.
  - Disables the continuous Bluefruit connection LED and drops BLE advertising to a 500 ms low-power interval after 30 seconds.

---

## Using the Web Bluetooth / USB Controller

Open [web/index.html](file:///c:/Users/Sateven/Documents/Projects/newproject/web/index.html) in **Chrome** or **Edge** (on desktop or Android, or **Bluefy** on iOS):
- **Note on Web Bluetooth security**: Browsers require pages using `navigator.bluetooth` to be served over `http://localhost` or `https://` (or opened via a local server).
- To serve the controller locally on your PC:
  ```powershell
  python -m http.server 8080 --directory web
  ```
  Then open `http://localhost:8080` in Chrome or Edge.
- To use it from your **phone** at your locker anytime without a computer:
  - Host the single [web/index.html](file:///c:/Users/Sateven/Documents/Projects/newproject/web/index.html) file on GitHub Pages / Netlify / Cloudflare Pages (free static HTTPS hosting), or connect directly with any BLE UART app (such as **nRF Connect**) and send plain text commands:
    - `NOTE:Left the lab keys with Sarah at Desk 4!`
    - `STATUS:OUT TO LUNCH`
    - `PRESET:1`
    - `FLIP`
    - `GET`

---

## EN05 V1.11 Hardware Pin Map (XIAO nRF52840 Plus)

| Function | XIAO Pin | Description |
| :--- | :--- | :--- |
| `EPD_CS` | `D7` | ePaper SPI Chip Select |
| `EPD_DC` | `35` (`D16` / `P1.03`) | ePaper Data/Command |
| `EPD_RST` | `30` (`D11` / `P0.30`) | ePaper Hardware Reset |
| `EPD_BUSY` | `D3` | ePaper Busy Status Input |
| `EPD_ENABLE` | `D6` | ePaper Panel Power Switch (Active HIGH) |
| `EPD_MOSI` | `D10` | ePaper SPI MOSI |
| `EPD_SCLK` | `D8` | ePaper SPI Clock |
| `KEY1` | `D1` | Side User Button 1 (Active LOW) |
| `KEY2` | `D2` | Side User Button 2 (Active LOW) |
| `KEY3` | `D9` | Side User Button 3 (Active LOW) |
| `VOLTAGE_PIN` | `A0` (`D0`) | LiPo Battery Voltage Divider Input |
| `ADC_ENABLE_PIN` | `A5` (`D5`) | Battery Divider Enable (HIGH to read, LOW to sleep) |
