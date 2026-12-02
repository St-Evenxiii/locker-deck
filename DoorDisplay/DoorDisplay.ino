/**
 * DOOR // NOTICE — Ultra-Low-Power 4-Color E-Paper Door Display (No WiFi)
 *
 * Hardware:
 *   - MCU     : Seeed Studio XIAO ESP32-S3 Plus
 *   - Carrier : Seeed Studio ePaper Driver Board for XIAO (ON/OFF switch, JST battery, BUSY=D2)
 *   - Display : 2.13" Quadruple Color (Black / White / Red / Yellow) 122x250 (JD79676 / GDEY0213F51)
 *
 * Pinout (Board_XIAO_ePaper_Driver):
 *   ePaper SPI : RST=D0, CS=D1, BUSY=D2, DC=D3, SCLK=D8, MISO=D9, MOSI=D10
 *   Wake Pins  : XIAO BOOT button (GPIO0) + optional external button on D4 (GPIO5) to GND
 *                (Power switch toggle or XIAO Reset button also wakes immediately)
 *   Status LED : LED_BUILTIN (GPIO21, active LOW on XIAO ESP32-S3) — OFF in deep sleep
 *
 * Connectivity (No WiFi):
 *   - Bluetooth Low Energy (Nordic UART Service, device name "DOOR-DISPLAY")
 *   - USB-C Serial (115200 baud, works with Web Serial in the same browser studio)
 *
 * Power Management:
 *   - WiFi is never initialized.
 *   - JD79676 e-paper stays in deep sleep except during an actual redraw.
 *   - After updating (or after wake timeout), BLE shuts down, ePaper enters deep sleep,
 *     SPI pins are tri-stated, LED turns off, and ESP32-S3 enters true deep sleep (~30 uA).
 */

#include <Arduino.h>
#include <BLE.h>
#include <LittleFS.h>
#include <esp_sleep.h>
#include <driver/rtc_io.h>

#include <Seeed_GFX.h>
#include "board/boards/XIAO_ePaper_Boards.h"
#include "panel/configs/Seeed_Panel_Configs.h"
#include "driver/epaper/Driver_JD79676.h"
#include "panel/Panel_EPaper.h"

// ============================================================================
// Hardware & Protocol Constants
// ============================================================================
#ifndef LED_BUILTIN
#define LED_BUILTIN 21
#endif

static const int PIN_STATUS_LED = LED_BUILTIN; // Active LOW on XIAO ESP32-S3
static const gpio_num_t PIN_WAKE_BOOT = GPIO_NUM_0; // Onboard XIAO "B" button
static const gpio_num_t PIN_WAKE_EXT  = GPIO_NUM_5; // Free XIAO pin D4 (wire optional button to GND)

// Display geometry (Landscape 250x122)
static const uint16_t DISP_W = 250;
static const uint16_t DISP_H = 122;

// Full 4-color canvas buffer (250x122, 2bpp: 0=White, 1=Black, 2=Yellow, 3=Red)
static const uint16_t CANVAS_ROW_BYTES = 63; // ceil(250 / 4.0)
static const uint16_t CANVAS_BYTES     = CANVAS_ROW_BYTES * DISP_H; // 7686 bytes
static uint8_t g_canvasBuf[CANVAS_BYTES];
static bool    g_hasCanvas = false;

// Small picture buffer for Picture + Message mode (96x96, 2bpp = 24 bytes/row)
static const uint16_t PIC_W         = 96;
static const uint16_t PIC_H         = 96;
static const uint16_t PIC_ROW_BYTES = PIC_W / 4; // 24 bytes
static const uint16_t PIC_BYTES     = PIC_ROW_BYTES * PIC_H; // 2304 bytes
static uint8_t g_picBuf[PIC_BYTES];
static bool    g_hasPic = false;

// Persistent files in LittleFS
static const uint32_t STATE_MAGIC = 0x444F5232; // "DOR2"
static const char*    STATE_FILE  = "/door_state.bin";
static const char*    PIC_FILE    = "/door_pic.bin";
static const char*    CANVAS_FILE = "/door_canvas.bin";

// ============================================================================
// Persistent Door Display State
// ============================================================================
struct DoorState {
    uint32_t magic;
    char     status[28];      // Main door status headline ("IN OFFICE", "OUT", "DO NOT DISTURB", ...)
    char     subtag[28];      // Subtitle / ETA ("BACK AT 3:30 PM", "KNOCK FIRST", ...)
    char     message[180];    // Multi-line door notice message
    uint8_t  accent;          // 0 = Yellow, 1 = Red, 2 = Black
    uint8_t  icon;            // 0..7 built-in 16x16 pixel icon
    uint8_t  mode;            // 0 = Status + Note, 1 = Big Door Notice, 2 = Small Picture + Message, 3 = Full Picture/Canvas
    uint8_t  rotation;        // 3 (default landscape) or 1 (flipped 180 deg)
    uint16_t wakeTimeoutSec;  // Inactivity timeout before deep sleep (default 90s)
    uint16_t wakeIntervalMin; // Optional periodic timer wake in minutes (0 = manual wake only)
    uint8_t  autoSleep;       // 1 = sleep automatically shortly after each display update
    uint8_t  renderedOnce;    // 0 = needs initial welcome render on first boot; 1 = already on screen
    uint16_t updateCount;
};

static DoorState g_state;
static bool      g_fsReady = false;

// ============================================================================
// Built-in Door Presets & 16x16 Pixel Icons
// ============================================================================
struct PresetDef {
    const char* status;
    const char* subtag;
    uint8_t     accent;
    uint8_t     icon;
};

static const PresetDef kPresets[] = {
    { "COME ON IN",     "DOOR IS OPEN",     0, 0 }, // Yellow + Home/Door
    { "IN A MEETING",   "PLEASE KNOCK",     1, 1 }, // Red + Alert
    { "OUT RIGHT NOW",  "BACK SOON",        0, 2 }, // Yellow + Coffee
    { "DEEP FOCUS",     "HEADPHONES ON",    2, 3 }, // Black + Laptop
    { "DO NOT DISTURB", "URGENT ONLY",      1, 4 }, // Red + Lock
    { "SLEEPING",       "SHHH / QUIET",     2, 7 }, // Black + Moon
};
static const uint8_t kNumPresets = sizeof(kPresets) / sizeof(kPresets[0]);

// 16x16 1-bit icons (MSB first, 2 bytes per row)
static const uint8_t kIcons16x16[8][32] = {
    // 0: House / Come In
    {
        0x01,0x80, 0x03,0xC0, 0x07,0xE0, 0x0F,0xF0,
        0x1F,0xF8, 0x3F,0xFC, 0x7F,0xFE, 0xFF,0xFF,
        0x3F,0xFC, 0x38,0x1C, 0x38,0x1C, 0x39,0x9C,
        0x39,0x9C, 0x39,0x9C, 0x39,0x9C, 0x3F,0xFC
    },
    // 1: Warning / Alert Triangle
    {
        0x01,0x80, 0x03,0xC0, 0x03,0xC0, 0x06,0x60,
        0x06,0x60, 0x0D,0xB0, 0x0D,0xB0, 0x19,0x98,
        0x19,0x98, 0x31,0x8C, 0x30,0x0C, 0x61,0x86,
        0x61,0x86, 0xC0,0x03, 0xFF,0xFF, 0x7F,0xFE
    },
    // 2: Coffee Mug (Out / Break)
    {
        0x04,0x40, 0x08,0x80, 0x04,0x40, 0x00,0x00,
        0x7F,0xF0, 0x40,0x1C, 0x40,0x14, 0x40,0x14,
        0x40,0x14, 0x40,0x1C, 0x40,0x10, 0x20,0x20,
        0x1F,0xC0, 0x00,0x00, 0xFF,0xFC, 0x00,0x00
    },
    // 3: Laptop / Focus
    {
        0x3F,0xFC, 0x40,0x02, 0x5F,0xFA, 0x50,0x0A,
        0x56,0x0A, 0x53,0x0A, 0x51,0x8A, 0x53,0x0A,
        0x56,0x7A, 0x50,0x0A, 0x5F,0xFA, 0x40,0x02,
        0x7F,0xFE, 0xFF,0xFF, 0x80,0x01, 0xFF,0xFF
    },
    // 4: Padlock / DND
    {
        0x07,0xE0, 0x0C,0x30, 0x18,0x18, 0x18,0x18,
        0x18,0x18, 0x18,0x18, 0x7F,0xFE, 0xFF,0xFF,
        0xFF,0xFF, 0xFE,0x7F, 0xFC,0x3F, 0xFE,0x7F,
        0xFE,0x7F, 0xFF,0xFF, 0xFF,0xFF, 0x7F,0xFE
    },
    // 5: Envelope / Notice
    {
        0x00,0x00, 0xFF,0xFF, 0xC0,0x03, 0xA0,0x05,
        0x90,0x09, 0x88,0x11, 0x84,0x21, 0x82,0x41,
        0x81,0x81, 0x88,0x11, 0x90,0x09, 0xA0,0x05,
        0xC0,0x03, 0xFF,0xFF, 0x00,0x00, 0x00,0x00
    },
    // 6: Heart / Friendly
    {
        0x00,0x00, 0x1C,0x38, 0x3E,0x7C, 0x7F,0xFE,
        0x7F,0xFE, 0xFF,0xFF, 0xFF,0xFF, 0xFF,0xFF,
        0x7F,0xFE, 0x3F,0xFC, 0x1F,0xF8, 0x0F,0xF0,
        0x07,0xE0, 0x03,0xC0, 0x01,0x80, 0x00,0x00
    },
    // 7: Crescent Moon / Sleeping
    {
        0x03,0xE0, 0x0F,0x84, 0x1E,0x0E, 0x3C,0x04,
        0x38,0x00, 0x78,0x20, 0x78,0x70, 0x78,0x20,
        0x78,0x00, 0x3C,0x00, 0x3E,0x00, 0x1F,0x06,
        0x0F,0xDE, 0x07,0xFC, 0x01,0xF0, 0x00,0x00
    }
};

// ============================================================================
// Runtime State & BLE Stream (Nordic UART Service via Arduino-ESP32 BLE.h)
// ============================================================================
static BLEStream     g_bleStream(8192);
static volatile bool g_bleConnected        = false;
static volatile bool g_bleJustConnected    = false;
static volatile bool g_bleJustDisconnected = false;

static char     g_cmdBuf[1024];
static size_t   g_cmdLen         = 0;
static uint32_t g_lastActivityMs = 0;
static uint32_t g_lastCmdCharMs  = 0;
static bool     g_needsRefresh   = false;
static bool     g_sendState      = false;
static bool     g_sleepRequested = false;
static bool     g_sleepAfterNext = false;
static bool     g_stayAwake      = false;
static uint32_t g_sleepAtMs      = 0;
static const char* g_wakeReasonStr = "BOOT";

// ============================================================================
// Status LED Helper (Active LOW on XIAO ESP32-S3)
// ============================================================================
static void setStatusLed(bool on) {
    digitalWrite(PIN_STATUS_LED, on ? LOW : HIGH);
}

static void updateHeartbeatLed() {
    uint32_t now = millis();
    if (g_bleConnected) {
        // Gentle double-blip every 2s when connected
        uint32_t phase = now % 2000;
        bool on = (phase < 40) || (phase >= 140 && phase < 180);
        setStatusLed(on);
    } else {
        // Single short blip every 1.5s while advertising / waiting
        uint32_t phase = now % 1500;
        setStatusLed(phase < 35);
    }
}

// ============================================================================
// Output Helper (Sends to both BLE Notify and USB Serial)
// ============================================================================
static void sendLine(const char* msg) {
    Serial.print(msg);
    if (g_bleStream.isConnected()) {
        g_bleStream.write((const uint8_t*)msg, strlen(msg));
    }
}

static void sendStateTelemetry() {
    uint32_t remainSec = 0;
    if (!g_stayAwake && g_state.wakeTimeoutSec > 0) {
        uint32_t elapsed = (millis() - g_lastActivityMs) / 1000;
        if (elapsed < g_state.wakeTimeoutSec) {
            remainSec = g_state.wakeTimeoutSec - elapsed;
        }
    }
    char resp[420];
    snprintf(resp, sizeof(resp),
             "STATE|%s|%s|%u|%u|%u|%u|%u|%u|%u|%u|%u|%u|%s|%lu|%s\n",
             g_state.status,
             g_state.subtag,
             g_state.accent,
             g_state.icon,
             g_state.mode,
             g_state.rotation,
             g_state.wakeTimeoutSec,
             g_state.autoSleep,
             g_state.wakeIntervalMin,
             g_state.updateCount,
             g_hasPic ? 1 : 0,
             g_hasCanvas ? 1 : 0,
             g_wakeReasonStr,
             (unsigned long)remainSec,
             g_state.message);
    sendLine(resp);
}

// ============================================================================
// LittleFS Persistence
// ============================================================================
static void setDefaultState() {
    memset(&g_state, 0, sizeof(g_state));
    g_state.magic           = STATE_MAGIC;
    strncpy(g_state.status,  "DOOR DISPLAY", sizeof(g_state.status) - 1);
    strncpy(g_state.subtag,  "BLE & USB READY", sizeof(g_state.subtag) - 1);
    strncpy(g_state.message, "Connect via Bluetooth (DOOR-DISPLAY) or USB to post messages and 4-color pictures!", sizeof(g_state.message) - 1);
    g_state.accent          = 0;   // Yellow
    g_state.icon            = 0;   // House
    g_state.mode            = 0;   // Status + Note
    g_state.rotation        = 3;   // Landscape
    g_state.wakeTimeoutSec  = 90;  // 90s listening window
    g_state.wakeIntervalMin = 0;   // Manual wake only for max battery life
    g_state.autoSleep       = 1;   // Auto-sleep after each update
    g_state.renderedOnce    = 0;
    g_state.updateCount     = 1;
}

static void saveState() {
    if (!g_fsReady) return;
    g_state.magic = STATE_MAGIC;
    File f = LittleFS.open(STATE_FILE, FILE_WRITE);
    if (f) {
        f.write((const uint8_t*)&g_state, sizeof(g_state));
        f.close();
    }
}

static void saveBinaryFile(const char* path, const uint8_t* data, size_t len) {
    if (!g_fsReady) return;
    File f = LittleFS.open(path, FILE_WRITE);
    if (f) {
        f.write(data, len);
        f.close();
    }
}

static void loadState() {
    g_fsReady = LittleFS.begin(true);
    if (!g_fsReady) {
        setDefaultState();
        return;
    }

    bool loaded = false;
    if (LittleFS.exists(STATE_FILE)) {
        File f = LittleFS.open(STATE_FILE, FILE_READ);
        if (f) {
            DoorState tmp;
            size_t n = f.read((uint8_t*)&tmp, sizeof(tmp));
            f.close();
            if (n == sizeof(tmp) && tmp.magic == STATE_MAGIC) {
                g_state = tmp;
                if (g_state.rotation != 1 && g_state.rotation != 3) g_state.rotation = 3;
                if (g_state.wakeTimeoutSec < 20 || g_state.wakeTimeoutSec > 600) g_state.wakeTimeoutSec = 90;
                loaded = true;
            }
        }
    }
    if (!loaded) {
        setDefaultState();
        saveState();
    }

    if (LittleFS.exists(PIC_FILE)) {
        File f = LittleFS.open(PIC_FILE, FILE_READ);
        if (f) {
            size_t n = f.read(g_picBuf, PIC_BYTES);
            f.close();
            if (n == PIC_BYTES) g_hasPic = true;
        }
    }

    if (LittleFS.exists(CANVAS_FILE)) {
        File f = LittleFS.open(CANVAS_FILE, FILE_READ);
        if (f) {
            size_t n = f.read(g_canvasBuf, CANVAS_BYTES);
            f.close();
            if (n == CANVAS_BYTES) g_hasCanvas = true;
        }
    }
}

// ============================================================================
// 4-Color E-Paper Drawing Helpers
// ============================================================================
static uint16_t accentBgColor(uint8_t accent) {
    if (accent == 1) return TFT_RED;
    if (accent == 2) return TFT_BLACK;
    return TFT_YELLOW;
}

static uint16_t accentFgColor(uint8_t accent) {
    if (accent == 1) return TFT_WHITE;
    if (accent == 2) return TFT_YELLOW;
    return TFT_BLACK;
}

static void drawIcon16(Seeed_GFX& disp, int16_t x, int16_t y, uint8_t idx,
                       uint16_t fg, uint16_t bg) {
    const uint8_t* bmp = kIcons16x16[idx % 8];
    for (int16_t r = 0; r < 16; r++) {
        uint16_t bits = ((uint16_t)bmp[r * 2] << 8) | bmp[r * 2 + 1];
        for (int16_t c = 0; c < 16; c++) {
            bool on = (bits & (0x8000 >> c)) != 0;
            disp.drawPixel(x + c, y + r, on ? fg : bg);
        }
    }
}

static void drawWrappedText(Seeed_GFX& disp, const char* text, int16_t x, int16_t y,
                            int16_t maxW, int16_t maxH,
                            uint8_t textSize, uint16_t fg, uint16_t bg) {
    disp.setTextSize(textSize);
    disp.setTextColor(fg, bg);

    int16_t charW    = 6 * textSize;
    int16_t lineH    = (textSize == 1) ? 10 : (textSize == 2 ? 18 : 26);
    int16_t maxCols  = maxW / charW;
    int16_t maxLines = maxH / lineH;
    if (maxCols < 1) maxCols = 1;
    if (maxLines < 1) maxLines = 1;

    char lineBuf[64];
    int16_t curLine = 0;
    const char* p = text;

    while (*p && curLine < maxLines) {
        while (*p == ' ') p++;
        if (!*p) break;

        int16_t len = 0;
        int16_t lastSpace = -1;
        while (p[len] && p[len] != '\n' && p[len] != '~' && len < maxCols) {
            if (p[len] == ' ') lastSpace = len;
            len++;
        }

        int16_t take = len;
        if (p[len] && p[len] != '\n' && p[len] != '~' && p[len] != ' ' && lastSpace > 0) {
            take = lastSpace;
        }
        if (take >= (int16_t)sizeof(lineBuf)) take = sizeof(lineBuf) - 1;
        memcpy(lineBuf, p, take);
        lineBuf[take] = '\0';

        disp.drawString(lineBuf, x, y + curLine * lineH, 1);

        p += take;
        if (*p == '\n' || *p == '~') p++;
        curLine++;
    }
}

static void draw2bppBuffer(Seeed_GFX& disp, const uint8_t* buf,
                           int16_t dstX, int16_t dstY,
                           uint16_t srcW, uint16_t srcH, uint16_t rowBytes) {
    static const uint16_t kColorMap[4] = {
        TFT_WHITE,  // 0
        TFT_BLACK,  // 1
        TFT_YELLOW, // 2
        TFT_RED     // 3
    };
    for (uint16_t y = 0; y < srcH; y++) {
        const uint8_t* rowPtr = &buf[y * rowBytes];
        for (uint16_t x = 0; x < srcW; x++) {
            uint8_t byteVal = rowPtr[x >> 2];
            uint8_t shift   = (3 - (x & 3)) * 2;
            uint8_t code    = (byteVal >> shift) & 0x03;
            disp.drawPixel(dstX + x, dstY + y, kColorMap[code]);
        }
    }
}

// Mode 0: Clean Door Status Card + Message Box
static void renderModeStatusCard(Seeed_GFX& disp) {
    uint16_t accBg = accentBgColor(g_state.accent);
    uint16_t accFg = accentFgColor(g_state.accent);

    disp.fillScreen(TFT_WHITE);

    // Top bold status banner
    disp.fillRect(0, 0, DISP_W, 44, accBg);
    disp.drawFastHLine(0, 44, DISP_W, TFT_BLACK);
    disp.drawFastHLine(0, 45, DISP_W, TFT_BLACK);

    // Icon badge on left
    disp.fillRect(6, 6, 32, 32, TFT_BLACK);
    disp.drawRect(6, 6, 32, 32, TFT_WHITE);
    drawIcon16(disp, 14, 14, g_state.icon, TFT_YELLOW, TFT_BLACK);

    // Status headline (auto-fit size 2 or size 1)
    size_t slen = strlen(g_state.status);
    disp.setTextColor(accFg, accBg);
    if (slen <= 15) {
        disp.setTextSize(2);
        disp.drawString(g_state.status, 46, 8, 1);
    } else {
        disp.setTextSize(1);
        disp.drawString(g_state.status, 46, 12, 1);
    }

    // Subtag pill inside banner
    disp.setTextSize(1);
    disp.drawString(g_state.subtag, 46, 30, 1);

    // Message frame
    disp.drawRect(4, 50, DISP_W - 8, 68, TFT_BLACK);
    disp.fillRect(10, 47, 56, 9, TFT_BLACK);
    disp.setTextSize(1);
    disp.setTextColor(TFT_YELLOW, TFT_BLACK);
    disp.drawString(" NOTICE ", 12, 48, 1);

    size_t mlen = strlen(g_state.message);
    uint8_t txtSize = (mlen <= 36 && strchr(g_state.message, '\n') == nullptr) ? 2 : 1;
    drawWrappedText(disp, g_state.message, 10, 60, DISP_W - 20, 54, txtSize, TFT_BLACK, TFT_WHITE);
}

// Mode 1: Big High-Contrast Door Notice
static void renderModeBigNotice(Seeed_GFX& disp) {
    uint16_t accBg = accentBgColor(g_state.accent);
    uint16_t accFg = accentFgColor(g_state.accent);

    disp.fillScreen(TFT_WHITE);

    // Compact top status header
    disp.fillRect(0, 0, DISP_W, 24, accBg);
    disp.drawFastHLine(0, 24, DISP_W, TFT_BLACK);
    disp.drawFastHLine(0, 25, DISP_W, TFT_BLACK);

    disp.setTextSize(1);
    disp.setTextColor(accFg, accBg);
    disp.drawString(g_state.status, 8, 8, 1);
    disp.drawRightString(g_state.subtag, DISP_W - 8, 8, 1);

    // Large message body
    size_t mlen = strlen(g_state.message);
    uint8_t txtSize = (mlen <= 54) ? 2 : 1;
    drawWrappedText(disp, g_state.message, 8, 32, DISP_W - 16, 84, txtSize, TFT_BLACK, TFT_WHITE);
}

// Mode 2: Small 96x96 4-Color Picture (Left) + Status & Message (Right)
static void renderModePicAndMessage(Seeed_GFX& disp) {
    uint16_t accBg = accentBgColor(g_state.accent);
    uint16_t accFg = accentFgColor(g_state.accent);

    disp.fillScreen(TFT_WHITE);

    // Left 96x96 picture frame
    disp.drawRect(5, 11, PIC_W + 2, PIC_H + 2, TFT_BLACK);
    if (g_hasPic) {
        draw2bppBuffer(disp, g_picBuf, 6, 12, PIC_W, PIC_H, PIC_ROW_BYTES);
    } else {
        disp.fillRect(6, 12, PIC_W, PIC_H, TFT_YELLOW);
        drawIcon16(disp, 46, 52, g_state.icon, TFT_BLACK, TFT_YELLOW);
    }

    // Right column: status bar + subtag + message
    int16_t rx = PIC_W + 14;
    int16_t rw = DISP_W - rx - 4;

    disp.fillRect(rx, 8, rw, 22, accBg);
    disp.drawRect(rx, 8, rw, 22, TFT_BLACK);
    disp.setTextSize(1);
    disp.setTextColor(accFg, accBg);
    disp.drawString(g_state.status, rx + 5, 15, 1);

    if (g_state.subtag[0]) {
        disp.setTextColor(TFT_RED, TFT_WHITE);
        disp.drawString(g_state.subtag, rx + 2, 34, 1);
        disp.drawFastHLine(rx, 45, rw, TFT_BLACK);
        drawWrappedText(disp, g_state.message, rx + 2, 50, rw - 4, 66, 1, TFT_BLACK, TFT_WHITE);
    } else {
        drawWrappedText(disp, g_state.message, rx + 2, 36, rw - 4, 80, 1, TFT_BLACK, TFT_WHITE);
    }
}

// Mode 3: Full 250x122 4-Color Picture / Studio Canvas
static void renderModeFullCanvas(Seeed_GFX& disp) {
    if (g_hasCanvas) {
        draw2bppBuffer(disp, g_canvasBuf, 0, 0, DISP_W, DISP_H, CANVAS_ROW_BYTES);
    } else {
        renderModeStatusCard(disp);
    }
}

// Tri-state ePaper pins after display.end() so zero leakage occurs during ESP32 deep sleep
static void isolateEPaperPinsForSleep() {
    const int epdPins[] = { D0, D1, D2, D3, D8, D9, D10 };
    for (size_t i = 0; i < sizeof(epdPins) / sizeof(epdPins[0]); i++) {
        pinMode(epdPins[i], INPUT);
    }
}

static bool refreshDisplayNow() {
    setStatusLed(true);
    sendLine("EVENT|REFRESHING\n");

    Seeed_GFX display;
    if (!display.begin<Board_XIAO_ePaper_Driver, Config_Seeed_ePaper_2inch13_BWRY_JD79676>()) {
        char err[128];
        snprintf(err, sizeof(err), "ERR|DISPLAY_INIT|%s\n", display.lastResult().message);
        sendLine(err);
        isolateEPaperPinsForSleep();
        setStatusLed(false);
        return false;
    }

    display.setRotation(g_state.rotation);

    switch (g_state.mode) {
        case 1:
            renderModeBigNotice(display);
            break;
        case 2:
            renderModePicAndMessage(display);
            break;
        case 3:
            renderModeFullCanvas(display);
            break;
        default:
            renderModeStatusCard(display);
            break;
    }

    display.refresh();
    // Immediately put JD79676 controller into deep sleep & release SPI
    display.end();
    isolateEPaperPinsForSleep();

    g_state.renderedOnce = 1;
    saveState();

    setStatusLed(false);
    sendLine("EVENT|UPDATED\n");
    return true;
}

// ============================================================================
// Base64 Decoder for Fast Picture Streaming
// ============================================================================
static int8_t b64Val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t decodeBase64(const char* src, uint8_t* dst, size_t maxDst) {
    size_t outIdx = 0;
    uint32_t buf = 0;
    int bits = 0;
    while (*src && *src != '=') {
        int8_t v = b64Val(*src++);
        if (v < 0) continue;
        buf = (buf << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (outIdx < maxDst) {
                dst[outIdx++] = (uint8_t)((buf >> bits) & 0xFF);
            }
        }
    }
    return outIdx;
}

static void copyField(char* dst, size_t dstSize, const char* src, size_t len) {
    if (len >= dstSize) len = dstSize - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

// ============================================================================
// Command Parser (Identical over BLE and USB Serial)
// ============================================================================
static void scheduleUpdate(bool allowAutoSleep) {
    g_state.updateCount++;
    saveState();
    g_needsRefresh = true;
    g_sendState    = true;
    if (allowAutoSleep && (g_state.autoSleep || g_sleepAfterNext) && !g_stayAwake) {
        g_sleepAfterNext = true;
    }
}

static void handleCommand(char* line) {
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' || line[len - 1] == ' ')) {
        line[--len] = '\0';
    }
    if (len == 0) return;

    g_lastActivityMs = millis();

    if (strcmp(line, "GET") == 0 || strcmp(line, "PING") == 0) {
        g_sendState = true;
        return;
    }

    if (strcmp(line, "SLEEP") == 0) {
        g_sleepRequested = true;
        return;
    }

    if (strcmp(line, "SLEEP_AFTER") == 0) {
        g_stayAwake = false;
        g_sleepAfterNext = true;
        return;
    }

    if (strcmp(line, "STAY") == 0) {
        g_stayAwake = true;
        g_sleepAfterNext = false;
        g_sleepAtMs = 0;
        sendLine("EVENT|STAY_AWAKE\n");
        return;
    }

    if (strcmp(line, "REFRESH") == 0) {
        g_needsRefresh = true;
        return;
    }

    if (strcmp(line, "FLIP") == 0) {
        g_state.rotation = (g_state.rotation == 3) ? 1 : 3;
        scheduleUpdate(true);
        return;
    }

    if (strncmp(line, "TIMEOUT:", 8) == 0) {
        int sec = atoi(line + 8);
        if (sec < 20) sec = 20;
        if (sec > 600) sec = 600;
        g_state.wakeTimeoutSec = (uint16_t)sec;
        saveState();
        g_sendState = true;
        return;
    }

    if (strncmp(line, "AUTOSLEEP:", 10) == 0) {
        g_state.autoSleep = (atoi(line + 10) != 0) ? 1 : 0;
        if (!g_state.autoSleep) g_sleepAfterNext = false;
        saveState();
        g_sendState = true;
        return;
    }

    if (strncmp(line, "WAKE:", 5) == 0) {
        int mins = atoi(line + 5);
        if (mins < 0) mins = 0;
        if (mins > 1440) mins = 1440;
        g_state.wakeIntervalMin = (uint16_t)mins;
        saveState();
        g_sendState = true;
        return;
    }

    // --- Quick text/preset commands (great for phone BLE UART apps too) ---
    if (strncmp(line, "PRESET:", 7) == 0) {
        int idx = atoi(line + 7);
        if (idx >= 0 && idx < (int)kNumPresets) {
            strncpy(g_state.status, kPresets[idx].status, sizeof(g_state.status) - 1);
            strncpy(g_state.subtag, kPresets[idx].subtag, sizeof(g_state.subtag) - 1);
            g_state.accent = kPresets[idx].accent;
            g_state.icon   = kPresets[idx].icon;
            if (g_state.mode == 3) g_state.mode = 0;
            scheduleUpdate(true);
        }
        return;
    }

    if (strncmp(line, "STATUS:", 7) == 0) {
        copyField(g_state.status, sizeof(g_state.status), line + 7, strlen(line + 7));
        if (g_state.mode == 3) g_state.mode = 0;
        scheduleUpdate(true);
        return;
    }

    if (strncmp(line, "SUBTAG:", 7) == 0) {
        copyField(g_state.subtag, sizeof(g_state.subtag), line + 7, strlen(line + 7));
        if (g_state.mode == 3) g_state.mode = 0;
        scheduleUpdate(true);
        return;
    }

    if (strncmp(line, "MSG:", 4) == 0 || strncmp(line, "NOTE:", 5) == 0) {
        const char* val = (line[0] == 'M') ? (line + 4) : (line + 5);
        copyField(g_state.message, sizeof(g_state.message), val, strlen(val));
        if (g_state.mode == 3) g_state.mode = 0;
        scheduleUpdate(true);
        return;
    }

    // Full structured notice: SET|status|subtag|accent|icon|mode|message
    if (strncmp(line, "SET|", 4) == 0) {
        const char* p = line + 4;
        const char* fields[6];
        size_t      lengths[6];
        for (int i = 0; i < 5; i++) {
            const char* sep = strchr(p, '|');
            if (!sep) return;
            fields[i]  = p;
            lengths[i] = (size_t)(sep - p);
            p = sep + 1;
        }
        fields[5]  = p;
        lengths[5] = strlen(p);

        if (lengths[0] > 0) copyField(g_state.status, sizeof(g_state.status), fields[0], lengths[0]);
        copyField(g_state.subtag, sizeof(g_state.subtag), fields[1], lengths[1]);
        g_state.accent = (uint8_t)(atoi(fields[2]) % 3);
        g_state.icon   = (uint8_t)(atoi(fields[3]) % 8);
        g_state.mode   = (uint8_t)(atoi(fields[4]) % 4);
        copyField(g_state.message, sizeof(g_state.message), fields[5], lengths[5]);

        scheduleUpdate(true);
        return;
    }

    // --- Small 96x96 4-Color Picture Streaming (for Mode 2: Picture + Message) ---
    if (strcmp(line, "PIC_START") == 0) {
        memset(g_picBuf, 0x00, sizeof(g_picBuf)); // White
        return;
    }

    // Batch rows: PB|<startRow>|<base64>
    if (strncmp(line, "PB|", 3) == 0) {
        const char* p = line + 3;
        const char* sep = strchr(p, '|');
        if (!sep) return;
        int startRow = atoi(p);
        if (startRow >= 0 && startRow < (int)PIC_H) {
            size_t offset = (size_t)startRow * PIC_ROW_BYTES;
            size_t avail  = PIC_BYTES - offset;
            decodeBase64(sep + 1, &g_picBuf[offset], avail);
        }
        return;
    }

    if (strcmp(line, "PIC_END") == 0 || strcmp(line, "PIC_END_RENDER") == 0) {
        g_hasPic = true;
        saveBinaryFile(PIC_FILE, g_picBuf, PIC_BYTES);
        if (strcmp(line, "PIC_END_RENDER") == 0) {
            g_state.mode = 2;
            scheduleUpdate(true);
        } else {
            sendLine("EVENT|PIC_SAVED\n");
        }
        return;
    }

    // --- Full 250x122 4-Color Canvas / Picture Streaming (Mode 3) ---
    if (strcmp(line, "IMG_START") == 0) {
        memset(g_canvasBuf, 0x00, sizeof(g_canvasBuf)); // White
        return;
    }

    // Single or multi-row batch: IB|<startRow>|<base64> or IR|<row>|<base64>
    if (strncmp(line, "IB|", 3) == 0 || strncmp(line, "IR|", 3) == 0) {
        const char* p = line + 3;
        const char* sep = strchr(p, '|');
        if (!sep) return;
        int startRow = atoi(p);
        if (startRow >= 0 && startRow < (int)DISP_H) {
            size_t offset = (size_t)startRow * CANVAS_ROW_BYTES;
            size_t avail  = CANVAS_BYTES - offset;
            decodeBase64(sep + 1, &g_canvasBuf[offset], avail);
        }
        return;
    }

    if (strcmp(line, "IMG_END") == 0) {
        g_hasCanvas = true;
        saveBinaryFile(CANVAS_FILE, g_canvasBuf, CANVAS_BYTES);
        g_state.mode = 3;
        scheduleUpdate(true);
        return;
    }
}

static void feedByte(uint8_t b) {
    char c = (char)b;
    g_lastCmdCharMs  = millis();
    g_lastActivityMs = g_lastCmdCharMs;
    if (c == '\n') {
        g_cmdBuf[g_cmdLen] = '\0';
        handleCommand(g_cmdBuf);
        g_cmdLen = 0;
    } else if (c != '\r' && g_cmdLen < sizeof(g_cmdBuf) - 1) {
        g_cmdBuf[g_cmdLen++] = c;
    }
}

static void pollIncomingStreams() {
    while (g_bleStream.available()) {
        int c = g_bleStream.read();
        if (c >= 0) feedByte((uint8_t)c);
    }
    while (Serial.available()) {
        feedByte((uint8_t)Serial.read());
    }
    if (g_cmdLen > 0 && (millis() - g_lastCmdCharMs > 3000)) {
        g_cmdBuf[g_cmdLen] = '\0';
        handleCommand(g_cmdBuf);
        g_cmdLen = 0;
    }
}

// ============================================================================
// BLE Setup (No WiFi!)
// ============================================================================
static void setupBle() {
    g_bleStream.onConnect([](const BLEConnInfo& /*info*/) {
        g_bleConnected = true;
        g_bleJustConnected = true;
    });
    g_bleStream.onDisconnect([](const BLEConnInfo& /*info*/, uint8_t /*reason*/) {
        g_bleConnected = g_bleStream.isConnected();
        g_bleJustDisconnected = true;
    });
    g_bleStream.begin("DOOR-DISPLAY");
}

// ============================================================================
// True Deep Sleep Shutdown (~30 uA on XIAO ESP32-S3 Plus)
// ============================================================================
static void enterDeepSleep() {
    sendLine("EVENT|SLEEPING\n");
    Serial.flush();
    delay(350); // Allow final BLE notification to transmit

    // Turn off status LED completely
    setStatusLed(false);
    pinMode(PIN_STATUS_LED, INPUT);

    // Shut down BLE radio completely
    g_bleStream.end();
    BLE.end(true);

    // Ensure ePaper pins are tri-stated (JD79676 is already in deep sleep)
    isolateEPaperPinsForSleep();

    // Configure RTC wake buttons: XIAO BOOT (GPIO0) + optional external button on D4 (GPIO5)
    pinMode((int)PIN_WAKE_BOOT, INPUT_PULLUP);
    pinMode((int)PIN_WAKE_EXT,  INPUT_PULLUP);

    // Wait briefly if a button is currently held down so we don't wake instantly
    uint32_t t0 = millis();
    while ((digitalRead((int)PIN_WAKE_BOOT) == LOW || digitalRead((int)PIN_WAKE_EXT) == LOW) &&
           (millis() - t0 < 3000)) {
        delay(20);
    }

    rtc_gpio_init(PIN_WAKE_BOOT);
    rtc_gpio_set_direction(PIN_WAKE_BOOT, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en(PIN_WAKE_BOOT);
    rtc_gpio_pulldown_dis(PIN_WAKE_BOOT);

    rtc_gpio_init(PIN_WAKE_EXT);
    rtc_gpio_set_direction(PIN_WAKE_EXT, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en(PIN_WAKE_EXT);
    rtc_gpio_pulldown_dis(PIN_WAKE_EXT);

    uint64_t ext1Mask = (1ULL << (uint64_t)PIN_WAKE_BOOT) | (1ULL << (uint64_t)PIN_WAKE_EXT);
    esp_sleep_enable_ext1_wakeup(ext1Mask, ESP_EXT1_WAKEUP_ANY_LOW);

    // Optional periodic timer wakeup (OFF by default: wakeIntervalMin == 0)
    if (g_state.wakeIntervalMin > 0) {
        uint64_t sleepUs = (uint64_t)g_state.wakeIntervalMin * 60ULL * 1000000ULL;
        esp_sleep_enable_timer_wakeup(sleepUs);
    }

    esp_deep_sleep_start();
}

static const char* detectWakeReason() {
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    switch (cause) {
        case ESP_SLEEP_WAKEUP_EXT0:  return "BUTTON";
        case ESP_SLEEP_WAKEUP_EXT1:  return "BUTTON";
        case ESP_SLEEP_WAKEUP_TIMER: return "TIMER";
        default:                     return "POWER_OR_RESET";
    }
}

// ============================================================================
// Setup & Loop
// ============================================================================
void setup() {
    // Release any RTC GPIO hold from previous sleep
    rtc_gpio_deinit(PIN_WAKE_BOOT);
    rtc_gpio_deinit(PIN_WAKE_EXT);

    pinMode(PIN_STATUS_LED, OUTPUT);
    setStatusLed(true); // Brief visual confirmation on wake

    Serial.begin(115200);
    delay(150);

    g_wakeReasonStr = detectWakeReason();
    loadState();

    // Start BLE immediately (WiFi is never started)
    setupBle();

    // Only draw to ePaper on very first boot; on subsequent wakes keep the existing image
    // untouched to save battery until the user actually sends a new message or picture.
    if (g_state.renderedOnce == 0) {
        refreshDisplayNow();
    } else {
        isolateEPaperPinsForSleep();
    }

    g_lastActivityMs = millis();
    setStatusLed(false);
    sendStateTelemetry();
}

void loop() {
    pollIncomingStreams();

    if (g_bleJustConnected) {
        g_bleJustConnected = false;
        g_lastActivityMs = millis();
        g_sleepAtMs = 0; // Cancel pending post-update sleep if user reconnected
        delay(200);
        g_sendState = true;
    }

    if (g_bleJustDisconnected) {
        g_bleJustDisconnected = false;
        g_lastActivityMs = millis();
        if (g_sleepAfterNext) {
            g_sleepRequested = true;
        }
    }

    if (g_sendState) {
        g_sendState = false;
        sendStateTelemetry();
    }

    if (g_needsRefresh) {
        g_needsRefresh = false;
        refreshDisplayNow();
        sendStateTelemetry();
        g_lastActivityMs = millis();
        if (g_sleepAfterNext && !g_stayAwake) {
            // Wait 3.5 seconds after refresh so the web app sees UPDATED + new STATE,
            // then go straight to deep sleep to protect the tiny battery.
            g_sleepAtMs = millis() + 3500;
        }
    }

    // Immediate sleep request
    if (g_sleepRequested) {
        enterDeepSleep();
    }

    // Scheduled post-update sleep
    if (g_sleepAtMs > 0 && millis() >= g_sleepAtMs) {
        enterDeepSleep();
    }

    // Inactivity wake-window timeout (only when not actively editing/staying awake)
    if (!g_stayAwake && g_state.wakeTimeoutSec > 0) {
        uint32_t timeoutMs = (uint32_t)g_state.wakeTimeoutSec * 1000UL;
        if (!g_bleConnected && (millis() - g_lastActivityMs >= timeoutMs)) {
            enterDeepSleep();
        }
        // Even if BLE stayed connected but completely idle for 3x timeout, sleep to protect battery
        if (g_bleConnected && (millis() - g_lastActivityMs >= timeoutMs * 3UL)) {
            enterDeepSleep();
        }
    }

    updateHeartbeatLed();
    delay(25);
}
