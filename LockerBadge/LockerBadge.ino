/**
 * LOCKER // DECK — Cyberdeck 4-Color E-Paper Locker Status & Visitor Note System
 * Hardware: Seeed Studio XIAO ePaper Display Board EN05 (V1.11, XIAO nRF52840 Plus)
 * Display : 2.13" Quadruple Color (Black / White / Red / Yellow) 122x250 (JD79676 / GDEY0213F51)
 *
 * Pinout on EN05 V1.11:
 *   ePaper SPI : CS=D7, DC=35(D16), RST=30(D11), MOSI=D10, SCLK=D8, BUSY=D3, ENABLE=D6
 *   User Keys  : KEY1=D1 (Preset Cycle), KEY2=D2 (Layout View Mode), KEY3=D9 (Refresh / Hold=Flip 180)
 *   Battery ADC: VOLTAGE_PIN=A0 (D0), ADC_ENABLE_PIN=A5 (D5, HIGH to sample, LOW to save battery)
 */

#include <Arduino.h>
#include <Adafruit_TinyUSB.h>
#include <bluefruit.h>
#include <InternalFileSystem.h>

#include <Seeed_GFX.h>
#include "board/boards/XIAO_ePaper_Boards.h"
#include "panel/configs/Seeed_Panel_Configs.h"
#include "driver/epaper/Driver_JD79676.h"
#include "panel/Panel_EPaper.h"

using namespace Adafruit_LittleFS_Namespace;

// --- Hardware Pin Definitions (EN05 V1.11) ---
static const int PIN_KEY1       = D1;
static const int PIN_KEY2       = D2;
static const int PIN_KEY3       = D9;
static const int PIN_VBAT_ADC   = A0;
static const int PIN_VBAT_EN    = A5;

// --- Display Instance ---
Seeed_GFX display;
static bool g_displayReady = false;

// --- BLE UART Service ---
BLEUart bleuart;
BLEDfu  bledfu;

// --- Persistent State Structure ---
static const uint32_t STATE_MAGIC = 0x4C4B5235; // "LKR5"
static const char*    STATE_FILE  = "/locker5.dat";

struct LockerState {
    uint32_t magic;
    char     status[28];
    char     subtag[24];
    char     owner[22];
    char     note[160];
    uint8_t  accent;      // 0 = Cyber Yellow, 1 = Hazard Red, 2 = Stealth Black
    uint8_t  icon;        // 0..7 pixel-art icon index
    uint8_t  mode;        // 0 = Tactical HUD, 1 = Big Bulletin Note, 2 = Checklist Pinboard
    uint8_t  rotation;    // 3 (default landscape) or 1 (flipped 180 deg)
    uint16_t updateCount;
    uint8_t  presetIndex;
};

static LockerState g_state;
static File g_file(InternalFS);

// --- Runtime Flags ---
static volatile bool g_needsRefresh    = false;
static volatile bool g_sendStateToBle  = false;
static char          g_cmdBuf[320];
static size_t        g_cmdLen          = 0;
static uint32_t      g_lastCmdCharMs   = 0;

// --- Built-in Quick Status Presets (for KEY1 at the locker) ---
struct PresetDef {
    const char* status;
    const char* subtag;
    uint8_t     accent;
    uint8_t     icon;
};

static const PresetDef kPresets[] = {
    { "IN OFFICE",      "@ DESK / AVAIL", 0, 0 }, // Yellow + Target
    { "IN A MEETING",   "BACK SOON",      1, 1 }, // Red + Alert
    { "OUT TO LUNCH",   "BACK ~30 MIN",   0, 2 }, // Yellow + Coffee
    { "DEEP FOCUS",     "PING ON SLACK",  2, 3 }, // Black + Terminal
    { "DO NOT DISTURB", "URGENT ONLY",    1, 4 }, // Red + Shield/Lock
    { "GONE FOR DAY",   "SEE YOU TMRW",   2, 7 }, // Black + Moon
};
static const uint8_t kNumPresets = sizeof(kPresets) / sizeof(kPresets[0]);

// --- 16x16 1-bit Pixel Art Icons (MSB first, 2 bytes per row) ---
static const uint8_t PROGMEM kIcons16x16[8][32] = {
    // 0: Target / Crosshair
    {
        0x01,0x80, 0x01,0x80, 0x0F,0xF0, 0x1C,0x38,
        0x30,0x0C, 0x23,0xC4, 0x66,0x66, 0xFD,0xBF,
        0xFD,0xBF, 0x66,0x66, 0x23,0xC4, 0x30,0x0C,
        0x1C,0x38, 0x0F,0xF0, 0x01,0x80, 0x01,0x80
    },
    // 1: Warning / Alert Triangle
    {
        0x01,0x80, 0x03,0xC0, 0x03,0xC0, 0x06,0x60,
        0x06,0x60, 0x0D,0xB0, 0x0D,0xB0, 0x19,0x98,
        0x19,0x98, 0x31,0x8C, 0x30,0x0C, 0x61,0x86,
        0x61,0x86, 0xC0,0x03, 0xFF,0xFF, 0x7F,0xFE
    },
    // 2: Coffee Mug (Break / Lunch)
    {
        0x04,0x40, 0x08,0x80, 0x04,0x40, 0x00,0x00,
        0x7F,0xF0, 0x40,0x1C, 0x40,0x14, 0x40,0x14,
        0x40,0x14, 0x40,0x1C, 0x40,0x10, 0x20,0x20,
        0x1F,0xC0, 0x00,0x00, 0xFF,0xFC, 0x00,0x00
    },
    // 3: Cyber Terminal / Laptop
    {
        0x3F,0xFC, 0x40,0x02, 0x5F,0xFA, 0x50,0x0A,
        0x56,0x0A, 0x53,0x0A, 0x51,0x8A, 0x53,0x0A,
        0x56,0x7A, 0x50,0x0A, 0x5F,0xFA, 0x40,0x02,
        0x7F,0xFE, 0xFF,0xFF, 0x80,0x01, 0xFF,0xFF
    },
    // 4: Security Lock / Shield
    {
        0x07,0xE0, 0x0C,0x30, 0x18,0x18, 0x18,0x18,
        0x18,0x18, 0x18,0x18, 0x7F,0xFE, 0xFF,0xFF,
        0xFF,0xFF, 0xFE,0x7F, 0xFC,0x3F, 0xFE,0x7F,
        0xFE,0x7F, 0xFF,0xFF, 0xFF,0xFF, 0x7F,0xFE
    },
    // 5: Message Envelope / Note
    {
        0x00,0x00, 0xFF,0xFF, 0xC0,0x03, 0xA0,0x05,
        0x90,0x09, 0x88,0x11, 0x84,0x21, 0x82,0x41,
        0x81,0x81, 0x88,0x11, 0x90,0x09, 0xA0,0x05,
        0xC0,0x03, 0xFF,0xFF, 0x00,0x00, 0x00,0x00
    },
    // 6: High Voltage / Bolt
    {
        0x00,0x60, 0x00,0xE0, 0x01,0xC0, 0x03,0x80,
        0x07,0x00, 0x0F,0xFC, 0x1F,0xFC, 0x00,0x78,
        0x00,0xF0, 0x3F,0xE0, 0x3F,0xC0, 0x03,0x80,
        0x07,0x00, 0x0E,0x00, 0x1C,0x00, 0x18,0x00
    },
    // 7: Away / Crescent Moon + Stars
    {
        0x03,0xE0, 0x0F,0x84, 0x1E,0x0E, 0x3C,0x04,
        0x38,0x00, 0x78,0x20, 0x78,0x70, 0x78,0x20,
        0x78,0x00, 0x3C,0x00, 0x3E,0x00, 0x1F,0x06,
        0x0F,0xDE, 0x07,0xFC, 0x01,0xF0, 0x00,0x00
    }
};

// ============================================================================
// Battery Monitoring (EN05 V1.11: A0 = divider input, A5 = divider enable)
// ============================================================================
static uint16_t readBatteryMv() {
    pinMode(PIN_VBAT_EN, OUTPUT);
    digitalWrite(PIN_VBAT_EN, HIGH);
    delay(4);
    analogReadResolution(12);
    uint32_t sum = 0;
    for (int i = 0; i < 8; i++) {
        sum += analogRead(PIN_VBAT_ADC);
    }
    digitalWrite(PIN_VBAT_EN, LOW); // Save power immediately
    float avg = sum / 8.0f;
    float volts = (avg / 4096.0f) * 7.16f;
    if (volts < 2.5f) {
        // Fallback check on internal nRF52840 VBAT pin if running off USB only
        return 4200;
    }
    return (uint16_t)(volts * 1000.0f);
}

static uint8_t batteryPercentFromMv(uint16_t mv) {
    if (mv >= 4150) return 100;
    if (mv <= 3300) return 0;
    return (uint8_t)(((uint32_t)(mv - 3300) * 100) / (4150 - 3300));
}

// ============================================================================
// Flash Persistence (InternalFS)
// ============================================================================
static void setDefaultState() {
    memset(&g_state, 0, sizeof(g_state));
    g_state.magic       = STATE_MAGIC;
    strncpy(g_state.status, "IN OFFICE", sizeof(g_state.status) - 1);
    strncpy(g_state.subtag, "@ DESK // AVAIL", sizeof(g_state.subtag) - 1);
    strncpy(g_state.owner,  "LCKR // EN05", sizeof(g_state.owner) - 1);
    strncpy(g_state.note,   "Drop packages or notes here! Ping me on chat if urgent.", sizeof(g_state.note) - 1);
    g_state.accent      = 0; // Cyber Yellow
    g_state.icon        = 0; // Target
    g_state.mode        = 0; // Tactical HUD
    g_state.rotation    = 3; // Landscape 250x122
    g_state.updateCount = 1;
    g_state.presetIndex = 0;
}

static void saveState() {
    g_state.magic = STATE_MAGIC;
    InternalFS.remove(STATE_FILE);
    if (g_file.open(STATE_FILE, FILE_O_WRITE)) {
        g_file.write((const uint8_t*)&g_state, sizeof(g_state));
        g_file.close();
    }
}

static void loadState() {
    if (g_file.open(STATE_FILE, FILE_O_READ)) {
        LockerState tmp;
        int n = g_file.read((uint8_t*)&tmp, sizeof(tmp));
        g_file.close();
        if (n == sizeof(tmp) && tmp.magic == STATE_MAGIC) {
            g_state = tmp;
            if (g_state.rotation != 1 && g_state.rotation != 3) {
                g_state.rotation = 3;
            }
            return;
        }
    }
    setDefaultState();
    saveState();
}

// ============================================================================
// Graphics Helpers for 4-Color 250x122 E-Paper
// ============================================================================
static void drawHazardRect(int16_t x, int16_t y, int16_t w, int16_t h,
                           uint16_t c1, uint16_t c2, int16_t stripeW) {
    display.fillRect(x, y, w, h, c2);
    for (int16_t i = -h; i < w; i += stripeW * 2) {
        for (int16_t s = 0; s < stripeW; s++) {
            int16_t x0 = x + i + s;
            int16_t y0 = y;
            int16_t x1 = x + i + h + s;
            int16_t y1 = y + h - 1;
            // Clip line to [x, x+w-1]
            for (int16_t row = 0; row < h; row++) {
                int16_t px = x + i + s + row;
                if (px >= x && px < x + w) {
                    display.drawPixel(px, y + row, c1);
                }
            }
        }
    }
}

static void drawIcon16(int16_t x, int16_t y, uint8_t iconIdx, uint16_t fg, uint16_t bg) {
    const uint8_t* bmp = kIcons16x16[iconIdx % 8];
    for (int16_t r = 0; r < 16; r++) {
        uint8_t b0 = pgm_read_byte(&bmp[r * 2]);
        uint8_t b1 = pgm_read_byte(&bmp[r * 2 + 1]);
        uint16_t bits = ((uint16_t)b0 << 8) | b1;
        for (int16_t c = 0; c < 16; c++) {
            bool on = (bits & (0x8000 >> c)) != 0;
            display.drawPixel(x + c, y + r, on ? fg : bg);
        }
    }
}

static void drawBatteryWidget(int16_t x, int16_t y, uint8_t pct) {
    // Draws battery icon + percentage inside the top black bar
    uint16_t fillCol = (pct <= 20) ? TFT_RED : TFT_YELLOW;
    display.drawRect(x, y, 18, 9, TFT_WHITE);
    display.fillRect(x + 18, y + 2, 2, 5, TFT_WHITE);
    int16_t bars = (int16_t)((pct * 14) / 100);
    if (bars < 2 && pct > 0) bars = 2;
    if (bars > 0) {
        display.fillRect(x + 2, y + 2, bars, 5, fillCol);
    }
    char buf[8];
    snprintf(buf, sizeof(buf), "%u%%", pct);
    display.setTextColor(fillCol, TFT_BLACK);
    display.setTextSize(1);
    display.drawRightString(buf, x - 3, y + 1, 1);
}

// Word-wrapped multi-line text renderer (`~` or `\n` forces a newline)
static void drawWrappedText(const char* text, int16_t x, int16_t y,
                            int16_t maxW, int16_t maxH,
                            uint8_t textSize, uint16_t fg, uint16_t bg) {
    display.setTextSize(textSize);
    display.setTextColor(fg, bg);

    int16_t charW = 6 * textSize;
    int16_t lineH = (textSize == 1) ? 10 : (textSize == 2 ? 18 : 26);
    int16_t maxCols = maxW / charW;
    if (maxCols < 1) maxCols = 1;
    int16_t maxLines = maxH / lineH;
    if (maxLines < 1) maxLines = 1;

    char lineBuf[48];
    int16_t curLine = 0;
    const char* p = text;

    while (*p && curLine < maxLines) {
        while (*p == ' ') p++;
        if (!*p) break;

        int16_t len = 0;
        int16_t lastSpace = -1;
        const char* scan = p;

        while (scan[len] && scan[len] != '\n' && scan[len] != '~' && len < maxCols) {
            if (scan[len] == ' ') lastSpace = len;
            len++;
        }

        int16_t take = len;
        bool hitBreak = (scan[len] == '\n' || scan[len] == '~');
        if (!hitBreak && scan[len] != '\0' && scan[len] != ' ' && lastSpace > 0) {
            take = lastSpace;
        }

        if (take > (int16_t)sizeof(lineBuf) - 1) {
            take = sizeof(lineBuf) - 1;
        }
        memcpy(lineBuf, p, take);
        lineBuf[take] = '\0';

        display.drawString(lineBuf, x, y + curLine * lineH, 1);
        curLine++;

        p += take;
        if (*p == '\n' || *p == '~' || *p == ' ') p++;
    }
}

// ============================================================================
// Screen Layout Modes (250 x 122 Landscape)
// ============================================================================

// Mode 0: Cyberdeck Tactical HUD
static void renderModeTacticalHud(uint8_t batPct) {
    const int16_t W = 250;
    const int16_t H = 122;

    display.fillScreen(TFT_WHITE);

    // 1. Top Telemetry Header Bar (0..16)
    display.fillRect(0, 0, W, 17, TFT_BLACK);
    // Yellow callsign tag on left
    display.fillRect(2, 2, 78, 13, TFT_YELLOW);
    display.setTextColor(TFT_BLACK, TFT_YELLOW);
    display.setTextSize(1);
    display.drawString(g_state.owner, 5, 4, 1);

    // Subtag / Location in header center
    if (g_state.subtag[0]) {
        display.setTextColor(TFT_WHITE, TFT_BLACK);
        display.drawString(g_state.subtag, 86, 4, 1);
    }

    // Battery on right
    drawBatteryWidget(W - 23, 4, batPct);

    // 2. Main Status Banner (y = 19..49, height = 30)
    uint16_t bannerBg = TFT_YELLOW;
    uint16_t bannerFg = TFT_BLACK;
    uint16_t badgeCol = TFT_RED;
    if (g_state.accent == 1) {
        bannerBg = TFT_RED;
        bannerFg = TFT_WHITE;
        badgeCol = TFT_YELLOW;
    } else if (g_state.accent == 2) {
        bannerBg = TFT_BLACK;
        bannerFg = TFT_YELLOW;
        badgeCol = TFT_RED;
    }

    // Left Hazard + Icon Pod (x = 3..35, y = 20..47)
    drawHazardRect(3, 20, 32, 28, TFT_RED, TFT_BLACK, 4);
    display.fillRect(7, 22, 24, 24, TFT_BLACK);
    drawIcon16(11, 26, g_state.icon, TFT_YELLOW, TFT_BLACK);

    // Main Status Box (x = 37..246, y = 20..47)
    display.fillRect(37, 20, 209, 28, bannerBg);
    display.drawRect(37, 20, 209, 28, TFT_BLACK);
    display.drawRect(38, 21, 207, 26, TFT_BLACK);

    // Corner cyber notches on status box
    display.fillTriangle(238, 20, 246, 20, 246, 28, badgeCol);

    // Status Text (auto-fit size 2 if <= 15 chars, else size 1)
    size_t statLen = strlen(g_state.status);
    display.setTextColor(bannerFg, bannerBg);
    if (statLen <= 15) {
        display.setTextSize(2);
        display.drawString(g_state.status, 45, 26, 1);
    } else {
        display.setTextSize(1);
        display.drawString(g_state.status, 45, 30, 1);
    }

    // 3. Visitor Note Section (y = 51..107)
    // Folder Tab Header
    display.fillRect(3, 51, 114, 11, TFT_BLACK);
    display.fillTriangle(117, 51, 117, 61, 127, 61, TFT_BLACK);
    display.fillRect(5, 53, 4, 7, TFT_RED);
    display.setTextColor(TFT_YELLOW, TFT_BLACK);
    display.setTextSize(1);
    display.drawString("NOTE TO VISITORS", 13, 53, 1);

    // Decorative technical ticks to the right of the tab
    for (int16_t tx = 134; tx < 244; tx += 8) {
        display.fillRect(tx, 56, 4, 3, (tx % 16 == 0) ? TFT_RED : TFT_BLACK);
    }

    // Note Frame Box (x = 3..246, y = 61..107, height = 47)
    display.drawRect(3, 61, 244, 47, TFT_BLACK);
    display.fillRect(3, 61, 5, 47, (g_state.accent == 1) ? TFT_RED : TFT_YELLOW);
    display.drawFastVLine(8, 61, 47, TFT_BLACK);

    // Auto-size note font: if short (<= 34 chars and no more than 1manual break), use size 2!
    size_t noteLen = strlen(g_state.note);
    uint8_t noteSize = (noteLen <= 34) ? 2 : 1;
    drawWrappedText(g_state.note, 13, 65, 229, 39, noteSize, TFT_BLACK, TFT_WHITE);

    // 4. Bottom Cyberdeck Footer Bar (y = 110..121)
    display.fillRect(0, 110, W, 12, TFT_BLACK);
    display.setTextSize(1);
    display.setTextColor(TFT_YELLOW, TFT_BLACK);
    display.drawString("BLE:LOCKER-EN05", 4, 112, 1);

    char updStr[24];
    snprintf(updStr, sizeof(updStr), "[K1]STAT [K2]MODE #%u", g_state.updateCount);
    display.setTextColor(TFT_WHITE, TFT_BLACK);
    display.drawRightString(updStr, W - 4, 112, 1);
}

// Mode 1: Big Bulletin / Sticky Note Poster Mode (Max readability for messages)
static void renderModeBigNote(uint8_t batPct) {
    const int16_t W = 250;
    const int16_t H = 122;

    display.fillScreen(TFT_WHITE);

    // Compact Top Status Bar (0..19)
    display.fillRect(0, 0, W, 20, TFT_BLACK);
    uint16_t pillCol = (g_state.accent == 1) ? TFT_RED : TFT_YELLOW;
    uint16_t pillTxt = (g_state.accent == 1) ? TFT_WHITE : TFT_BLACK;
    display.fillRect(2, 2, 118, 16, pillCol);
    display.setTextColor(pillTxt, pillCol);
    display.setTextSize(1);
    display.drawString(g_state.status, 6, 6, 1);

    display.setTextColor(TFT_WHITE, TFT_BLACK);
    display.drawString(g_state.owner, 126, 6, 1);
    drawBatteryWidget(W - 23, 6, batPct);

    // Hazard Stripe Divider (y = 20..24)
    drawHazardRect(0, 20, W, 5, TFT_RED, TFT_YELLOW, 6);
    display.drawFastHLine(0, 25, W, TFT_BLACK);

    // Giant Note Area (y = 27..118)
    display.drawRect(2, 27, W - 4, H - 29, TFT_BLACK);
    display.drawRect(4, 29, W - 8, H - 33, TFT_BLACK);

    // Corner brackets in Red
    display.fillRect(2, 27, 8, 3, TFT_RED);
    display.fillRect(2, 27, 3, 8, TFT_RED);
    display.fillRect(W - 10, 27, 8, 3, TFT_RED);
    display.fillRect(W - 5, 27, 3, 8, TFT_RED);

    size_t noteLen = strlen(g_state.note);
    uint8_t noteSize = (noteLen <= 54) ? 2 : 1;
    drawWrappedText(g_state.note, 10, 34, W - 20, 72, noteSize, TFT_BLACK, TFT_WHITE);

    // Subtag pill in bottom-right corner
    if (g_state.subtag[0]) {
        int16_t tw = strlen(g_state.subtag) * 6 + 10;
        display.fillRect(W - tw - 6, H - 17, tw, 12, TFT_YELLOW);
        display.drawRect(W - tw - 6, H - 17, tw, 12, TFT_BLACK);
        display.setTextColor(TFT_BLACK, TFT_YELLOW);
        display.setTextSize(1);
        display.drawString(g_state.subtag, W - tw - 1, H - 15, 1);
    }
}

// Mode 2: Locker Ops Pinboard / Multi-Item Checklist (splits note by `;` or `~`)
static void renderModePinboard(uint8_t batPct) {
    const int16_t W = 250;
    const int16_t H = 122;

    display.fillScreen(TFT_WHITE);

    // Header
    display.fillRect(0, 0, W, 18, TFT_BLACK);
    display.fillRect(2, 2, 18, 14, TFT_RED);
    display.setTextColor(TFT_WHITE, TFT_RED);
    display.setTextSize(1);
    display.drawCentreString("!", 11, 5, 1);

    display.setTextColor(TFT_YELLOW, TFT_BLACK);
    display.drawString(g_state.status, 24, 5, 1);
    drawBatteryWidget(W - 23, 5, batPct);

    // Split g_state.note by ';' or '~' or '\n' into up to 4 pinboard rows
    const char* p = g_state.note;
    for (int row = 0; row < 4; row++) {
        int16_t ry = 21 + row * 22;
        display.drawRect(4, ry, W - 8, 20, TFT_BLACK);
        uint16_t tagCol = (row == 0) ? TFT_RED : ((row % 2 == 1) ? TFT_YELLOW : TFT_BLACK);
        uint16_t tagFg  = (tagCol == TFT_YELLOW) ? TFT_BLACK : TFT_WHITE;
        display.fillRect(4, ry, 20, 20, tagCol);
        char numBuf[4];
        snprintf(numBuf, sizeof(numBuf), "0%d", row + 1);
        display.setTextColor(tagFg, tagCol);
        display.setTextSize(1);
        display.drawString(numBuf, 8, ry + 6, 1);

        // Extract next item
        while (*p == ' ' || *p == ';' || *p == '~' || *p == '\n') p++;
        char item[40];
        size_t i = 0;
        while (*p && *p != ';' && *p != '~' && *p != '\n' && i < sizeof(item) - 1) {
            item[i++] = *p++;
        }
        item[i] = '\0';
        while (*p && *p != ';' && *p != '~' && *p != '\n') p++;

        display.setTextColor(TFT_BLACK, TFT_WHITE);
        if (item[0]) {
            display.drawString(item, 29, ry + 6, 1);
        } else {
            display.drawString("---", 29, ry + 6, 1);
        }
    }

    // Footer
    display.fillRect(0, 110, W, 12, TFT_BLACK);
    display.setTextColor(TFT_YELLOW, TFT_BLACK);
    display.drawString(g_state.owner, 4, 112, 1);
    display.setTextColor(TFT_WHITE, TFT_BLACK);
    display.drawRightString(g_state.subtag, W - 4, 112, 1);
}

static void refreshDisplay() {
    if (!g_displayReady) return;

    uint16_t mv  = readBatteryMv();
    uint8_t  pct = batteryPercentFromMv(mv);

    if (display.boardPtr()) {
        display.boardPtr()->powerOn();
        delay(10);
    }

    display.setRotation(g_state.rotation);

    if (g_state.mode == 1) {
        renderModeBigNote(pct);
    } else if (g_state.mode == 2) {
        renderModePinboard(pct);
    } else {
        renderModeTacticalHud(pct);
    }

    display.refresh();

    if (display.boardPtr()) {
        display.boardPtr()->powerOff();
    }
}

// ============================================================================
// BLE Telemetry & Command Parser
// ============================================================================
static void sendStateOverBle() {
    uint16_t mv  = readBatteryMv();
    uint8_t  pct = batteryPercentFromMv(mv);
    char resp[340];
    snprintf(resp, sizeof(resp),
             "STATE|%s|%s|%s|%u|%u|%u|%u|%u|%u|%u|%s\n",
             g_state.status,
             g_state.subtag,
             g_state.owner,
             g_state.accent,
             g_state.icon,
             g_state.mode,
             g_state.rotation,
             mv,
             pct,
             g_state.updateCount,
             g_state.note);
    if (Bluefruit.connected()) {
        bleuart.write(resp, strlen(resp));
    }
    Serial.print(resp);
}

static void copyField(char* dst, size_t dstSize, const char* src, size_t len) {
    if (len >= dstSize) len = dstSize - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void handleCommand(char* line) {
    // Trim trailing \r or spaces
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' || line[len - 1] == ' ')) {
        line[--len] = '\0';
    }
    if (len == 0) return;

    Serial.print("CMD: ");
    Serial.println(line);

    if (strcmp(line, "GET") == 0 || strcmp(line, "PING") == 0) {
        g_sendStateToBle = true;
        return;
    }

    if (strcmp(line, "FLIP") == 0) {
        g_state.rotation = (g_state.rotation == 3) ? 1 : 3;
        g_state.updateCount++;
        saveState();
        g_needsRefresh   = true;
        g_sendStateToBle = true;
        return;
    }

    if (strncmp(line, "PRESET:", 7) == 0) {
        int idx = atoi(line + 7);
        if (idx >= 0 && idx < (int)kNumPresets) {
            g_state.presetIndex = idx;
            strncpy(g_state.status, kPresets[idx].status, sizeof(g_state.status) - 1);
            strncpy(g_state.subtag, kPresets[idx].subtag, sizeof(g_state.subtag) - 1);
            g_state.accent = kPresets[idx].accent;
            g_state.icon   = kPresets[idx].icon;
            g_state.updateCount++;
            saveState();
            g_needsRefresh   = true;
            g_sendStateToBle = true;
        }
        return;
    }

    if (strncmp(line, "NOTE:", 5) == 0) {
        strncpy(g_state.note, line + 5, sizeof(g_state.note) - 1);
        g_state.note[sizeof(g_state.note) - 1] = '\0';
        g_state.updateCount++;
        saveState();
        g_needsRefresh   = true;
        g_sendStateToBle = true;
        return;
    }

    if (strncmp(line, "STATUS:", 7) == 0) {
        strncpy(g_state.status, line + 7, sizeof(g_state.status) - 1);
        g_state.status[sizeof(g_state.status) - 1] = '\0';
        g_state.updateCount++;
        saveState();
        g_needsRefresh   = true;
        g_sendStateToBle = true;
        return;
    }

    // Full structured update: SET|status|subtag|owner|accent|icon|mode|note
    if (strncmp(line, "SET|", 4) == 0) {
        const char* p = line + 4;
        const char* fields[7];
        size_t      lengths[7];

        for (int i = 0; i < 6; i++) {
            const char* sep = strchr(p, '|');
            if (!sep) return; // Malformed packet
            fields[i]  = p;
            lengths[i] = (size_t)(sep - p);
            p = sep + 1;
        }
        fields[6]  = p;
        lengths[6] = strlen(p);

        if (lengths[0] > 0) copyField(g_state.status, sizeof(g_state.status), fields[0], lengths[0]);
        copyField(g_state.subtag, sizeof(g_state.subtag), fields[1], lengths[1]);
        if (lengths[2] > 0) copyField(g_state.owner,  sizeof(g_state.owner),  fields[2], lengths[2]);
        g_state.accent = (uint8_t)(atoi(fields[3]) % 3);
        g_state.icon   = (uint8_t)(atoi(fields[4]) % 8);
        g_state.mode   = (uint8_t)(atoi(fields[5]) % 3);
        copyField(g_state.note, sizeof(g_state.note), fields[6], lengths[6]);

        g_state.updateCount++;
        saveState();
        g_needsRefresh   = true;
        g_sendStateToBle = true;
        return;
    }
}

static void pollIncomingStreams() {
    while (bleuart.available()) {
        char c = (char)bleuart.read();
        g_lastCmdCharMs = millis();
        if (c == '\n') {
            g_cmdBuf[g_cmdLen] = '\0';
            handleCommand(g_cmdBuf);
            g_cmdLen = 0;
        } else if (g_cmdLen < sizeof(g_cmdBuf) - 1) {
            g_cmdBuf[g_cmdLen++] = c;
        }
    }

    while (Serial.available()) {
        char c = (char)Serial.read();
        g_lastCmdCharMs = millis();
        if (c == '\n') {
            g_cmdBuf[g_cmdLen] = '\0';
            handleCommand(g_cmdBuf);
            g_cmdLen = 0;
        } else if (g_cmdLen < sizeof(g_cmdBuf) - 1) {
            g_cmdBuf[g_cmdLen++] = c;
        }
    }

    // Clear stale incomplete buffer if idle > 3 seconds
    if (g_cmdLen > 0 && (millis() - g_lastCmdCharMs > 3000)) {
        g_cmdBuf[g_cmdLen] = '\0';
        handleCommand(g_cmdBuf);
        g_cmdLen = 0;
    }
}

// ============================================================================
// Bluetooth Low Energy Setup (Nordic UART Service, Ultra-Low-Power Advertising)
// ============================================================================
static void startBleAdvertising() {
    Bluefruit.Advertising.stop();
    Bluefruit.Advertising.clearData();
    Bluefruit.ScanResponse.clearData();

    Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);
    Bluefruit.Advertising.addTxPower();
    Bluefruit.Advertising.addService(bleuart);
    Bluefruit.ScanResponse.addName();

    Bluefruit.Advertising.restartOnDisconnect(true);
    // Fast interval 100ms (160 * 0.625ms) for 30s, then 500ms (800 * 0.625ms) for long battery life
    Bluefruit.Advertising.setInterval(160, 800);
    Bluefruit.Advertising.setFastTimeout(30);
    Bluefruit.Advertising.start(0);
}

static void setupBle() {
    Bluefruit.configPrphBandwidth(BANDWIDTH_MAX);
    Bluefruit.begin();
    Bluefruit.setTxPower(4);
    Bluefruit.setName("LOCKER-EN05");
    // Disable continuous blue status LED to conserve LiPo battery on the locker
    Bluefruit.autoConnLed(false);

    bledfu.begin();
    bleuart.begin();

    startBleAdvertising();
}

// ============================================================================
// Physical Side Buttons Polling (KEY1=D1, KEY2=D2, KEY3=D9)
// ============================================================================
static void pollButtons() {
    // KEY1: Cycle through status presets
    if (digitalRead(PIN_KEY1) == LOW) {
        delay(30);
        if (digitalRead(PIN_KEY1) == LOW) {
            while (digitalRead(PIN_KEY1) == LOW) delay(10);
            g_state.presetIndex = (g_state.presetIndex + 1) % kNumPresets;
            uint8_t idx = g_state.presetIndex;
            strncpy(g_state.status, kPresets[idx].status, sizeof(g_state.status) - 1);
            strncpy(g_state.subtag, kPresets[idx].subtag, sizeof(g_state.subtag) - 1);
            g_state.accent = kPresets[idx].accent;
            g_state.icon   = kPresets[idx].icon;
            g_state.updateCount++;
            saveState();
            g_needsRefresh   = true;
            g_sendStateToBle = true;
        }
    }

    // KEY2: Cycle layout view mode (0: Tactical HUD -> 1: Big Note Poster -> 2: Pinboard Checklist)
    if (digitalRead(PIN_KEY2) == LOW) {
        delay(30);
        if (digitalRead(PIN_KEY2) == LOW) {
            while (digitalRead(PIN_KEY2) == LOW) delay(10);
            g_state.mode = (g_state.mode + 1) % 3;
            g_state.updateCount++;
            saveState();
            g_needsRefresh   = true;
            g_sendStateToBle = true;
        }
    }

    // KEY3: Short press = Fast BLE re-advertise + refresh; Hold > 1s = Flip 180 deg orientation
    if (digitalRead(PIN_KEY3) == LOW) {
        uint32_t t0 = millis();
        delay(30);
        if (digitalRead(PIN_KEY3) == LOW) {
            while (digitalRead(PIN_KEY3) == LOW) {
                delay(10);
                if (millis() - t0 > 1200) break;
            }
            bool held = (millis() - t0 >= 1000);
            while (digitalRead(PIN_KEY3) == LOW) delay(10);

            if (held) {
                g_state.rotation = (g_state.rotation == 3) ? 1 : 3;
                g_state.updateCount++;
                saveState();
            } else {
                startBleAdvertising();
            }
            g_needsRefresh   = true;
            g_sendStateToBle = true;
        }
    }
}

// ============================================================================
// Arduino Setup & Loop
// ============================================================================
void setup() {
    pinMode(PIN_KEY1, INPUT_PULLUP);
    pinMode(PIN_KEY2, INPUT_PULLUP);
    pinMode(PIN_KEY3, INPUT_PULLUP);
    pinMode(PIN_VBAT_EN, OUTPUT);
    digitalWrite(PIN_VBAT_EN, LOW);

    Serial.begin(115200);

    InternalFS.begin();
    loadState();

    setupBle();

    if (display.begin<Board_XIAO_ePaper_EN05, Config_Seeed_ePaper_2inch13_BWRY_JD79676>()) {
        g_displayReady = true;
        display.setRotation(g_state.rotation);
        refreshDisplay();
    } else {
        Serial.print("Display init failed: ");
        Serial.println(display.lastResult().message);
    }
}

void loop() {
    pollIncomingStreams();
    pollButtons();

    if (g_sendStateToBle) {
        g_sendStateToBle = false;
        sendStateOverBle();
    }

    if (g_needsRefresh) {
        g_needsRefresh = false;
        refreshDisplay();
    }

    // FreeRTOS tick delay puts nRF52840 into low-power System-ON sleep between BLE/button events
    delay(50);
}
