/**
 * HA_Display - LilyGo T5 4.7" (EPD47, ESP32-S3) Home Assistant desk display
 *
 * Four screens (960x540, landscape). Every screen has a column of navigation icons along the right edge:
 * home (Info), bulb (Sterowanie), roller blind (Rolety), lightning (Energia); the current one is inverted.
 * Content ends at x 856, left of the icons.
 *
 * Screen 1 - info                                                     [home]
 *   SOBOTA                                (day and date drawn 2x)
 *   28 listopada 2026                                                 [bulb]
 *   6°C częściowe zachm.  |  jutro 8/2°C pochmurno
 *   ------------------------------------------                        [blind]
 *   Najbliższe wydarzenia
 *   pon 23.11  Wywóz: Zmieszane                                       [lightning]
 *   wt 24.11  Wywóz: Bio
 *   Aktualizacja 13:50  ·  sygnał WiFi dobry  [battery] 85%
 *
 * Screen 2 "Sterowanie" - toggle tiles (4x3, max 12), configured in TILE_CFG
 *   +-----------+ +-----------+ +-----------+ +-----------+
 *   | Światło   | |           | |           | |           |
 *   | garaż     | |           | |           | |           |
 *   | ON        | |           | |           | |           |
 *   +-----------+ +-----------+ +-----------+ +-----------+
 *   (3 rows) Tap a tile -> homeassistant.toggle.
 *
 * Screen 3 "Rolety" - one row per cover (max 5), configured in COVER_CFG
 *   +----------------------------------------+------+------+------+
 *   | Rolety dół                   zamknięta |  ▲   |  ■   |  ▼   |
 *   +----------------------------------------+------+------+------+
 *   Buttons -> cover.open_cover / stop_cover / close_cover. Tapping the name does nothing.
 *
 * *_GROUP tiles control an HA group entity: toggle groups have a black header, cover groups a light gray
 * name area; both have a thick frame, so groups are easy to tell apart from single devices.
 *
 * Screen 4 "Energia" - today's energy balance and PV production
 *   [Produkcja PV      ] [Zużycie domu      ]   2x2 boxes: kWh today (2x font) + power now
 *   [Pobór z sieci     ] [Oddanie do sieci  ]
 *   hourly bars: consumption (black) and PV production (gray)
 *   Daily values = meter now - meter at midnight. Meter readings at each full hour come from the HA history
 *   API (one small request per hour, fetched in the background), so the chart is complete after a reboot.
 *
 * Screens 2-4 return to screen 1 after SCREEN_TIMEOUT_MS (energy: ENERGY_TIMEOUT_MS) without touch.
 *
 * Data source (Home Assistant, REST API):
 *   input_text.desk_calendar_line_1..3  - filled by automation "EPD: aktualizuj linie wyświetlacza"
 *   input_text.desk_weather_line        - same automation (Met.no)
 *   sensor.desk_clock_line              - fallback day/date, used only until NTP time is available
 *   TILE_CFG / COVER_CFG entities       - polled every TILE_POLL_MS while screen 2 / 3 is shown
 *   ENTITY_GRID_* / ENTITY_PV_*         - every ENERGY_POLL_MS while screen 4 is shown, history hourly
 *
 * Battery: voltage on BATT_PIN (GPIO14, 1:2 divider; POWER_EN must be on while measuring), averaged,
 *          shown in the screen 1 status line, reported to HA as sensor.ha_display_battery every 5 min.
 *
 * Touch (GT911): right column -> switch screen (current icon: fresh data + full redraw);
 *                screen 1 elsewhere -> fetch HA data now + full redraw;
 *                screens 2-4: tile / button -> action, empty area -> refresh.
 *
 * Time comes from NTP (Europe/Warsaw, incl. DST); the date changes at midnight without polling HA.
 * Fonts (plsans*.h) include Polish characters.
 *
 * Connection loss handling:
 *   - last good data is kept on screen and stored in flash (NVS), so it survives a reboot
 *   - data older than STALE_AFTER_S, or from a previous day, is drawn in gray and marked "nieaktualne"
 *   - status line shows how long the connection has been down and how old the data is
 *   - after the first failed request the rest is skipped; retries back off 1 -> 2 -> 5 min
 *   - WiFi reconnect does not block the clock; the board restarts after WIFI_RESTART_AFTER_MS without WiFi
 *   - task watchdog restarts the board if the main loop hangs for WDT_TIMEOUT_S
 */

#ifndef BOARD_HAS_PSRAM
#error "Please enable PSRAM, Arduino IDE -> Tools -> PSRAM -> OPI PSRAM"
#endif

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include <esp_idf_version.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <time.h>
#include <Wire.h>
#include <TouchDrvGT911.hpp>   // SensorLib (lib_deps)
#include "epd_driver.h"
#include "plsans.h"
#include "plsans_bold.h"
#include "secrets.h"   // WIFI_SSID, WIFI_PASSWORD, HA_HOST_ADDR, HA_PORT_NUM, HA_TOKEN_VALUE (not in git)

// ---------- CONFIG ----------
static const char *ENTITY_LINE[3] = {
    "input_text.desk_calendar_line_1",
    "input_text.desk_calendar_line_2",
    "input_text.desk_calendar_line_3",
};
static const char *ENTITY_WEATHER = "input_text.desk_weather_line";
static const char *ENTITY_CLOCK   = "sensor.desk_clock_line";   // fallback only

struct TileCfg {
    const char *entity;
    const char *label;
    bool group;         // HA group entity: drawn black so it stands out from single devices
};

// Screen 2 "Sterowanie" (max 12 = 4 columns x 3 rows), in display order.
//   TOGGLE(entity, label)        - light / switch / fan / input_boolean: tap = homeassistant.toggle
//   TOGGLE_GROUP(entity, label)  - same, for an HA group entity
#define TOGGLE(e, l)       {e, l, false}
#define TOGGLE_GROUP(e, l) {e, l, true}
static const TileCfg TILE_CFG[] = {
    TOGGLE("light.light_garage_entrance_sonoff_light", "Światło garaż"),
    TOGGLE("light.light_main_entrance_sonoff_light", "Światło wejścia"),
};

// Screen 3 "Rolety" (max 5 rows), in display order.
//   COVER(entity, label)         - single roller blind: buttons ▲ open, ■ stop, ▼ close
//   COVER_GROUP(entity, label)   - HA "Cover group" helper
// The covers report no position, so tiles show only open / closed / opening / closing.
// Do not use cover.roleta_N_modbus - those entities do not support stop.
#define COVER(e, l)        {e, l, false}
#define COVER_GROUP(e, l)  {e, l, true}
static const TileCfg COVER_CFG[] = {
    COVER_GROUP("cover.rolety_dol", "Rolety dół"),              // roleta_1, 2, 3, 4, 6
    COVER_GROUP("cover.rolety_gora", "Rolety góra"),            // roleta_7 .. 12
    COVER("cover.roleta_5", "Taras drzwi"),                     // Salon Taras Drzwi, not in the dół / góra groups
    COVER("cover.roleta_6", "Salon Taras"),
    COVER_GROUP("cover.rolety_wszystkie", "Wszystkie"),         // roleta_1 .. 13
};

// Screen 4 "Energia" - same meters as the HA Energy dashboard
static const char *ENTITY_GRID_IMPORT = "sensor.main_e_import";              // kWh, total (grid -> home)
static const char *ENTITY_GRID_EXPORT = "sensor.main_e_export";              // kWh, total (home -> grid)
static const char *ENTITY_GRID_POWER  = "sensor.main_p";                     // W, + import / - export
static const char *ENTITY_PV_DAY      = "sensor.symo_5_0_3_m_1_energy_day";  // Wh, resets daily; unavailable at night
static const char *ENTITY_PV_POWER    = "sensor.symo_5_0_3_m_1_ac_power";    // W; unavailable at night

// Battery
static const char *ENTITY_BATTERY = "sensor.ha_display_battery";   // created/updated by this device via REST API
static const unsigned long BATT_READ_MS   = 60UL * 1000UL;        // measure every minute
static const unsigned long BATT_REPORT_MS = 5UL * 60UL * 1000UL;  // report to HA every 5 min
static const int BATT_LOW_PCT             = 15;                   // warning threshold

static const char *TZ_INFO = "CET-1CEST,M3.5.0,M10.5.0/3";      // Europe/Warsaw
static const char *NTP_1   = "pool.ntp.org";
static const char *NTP_2   = "time.google.com";

static const unsigned long DATA_INTERVAL_MS      = 5UL * 60UL * 1000UL;  // normal HA poll (HA refreshes every 15 min)
static const unsigned long RETRY_INTERVALS_MS[]  = {60UL * 1000UL, 2UL * 60UL * 1000UL, 5UL * 60UL * 1000UL}; // after failures
static const unsigned long WIFI_RETRY_MS         = 30UL * 1000UL;        // pause after a failed connection attempt
static const unsigned long WIFI_RESTART_AFTER_MS = 30UL * 60UL * 1000UL; // reboot after 30 min without WiFi
static const long STALE_AFTER_S                  = 60L * 60L;            // data older than 1 h is "nieaktualne"
static const int FULL_REFRESH_MINUTE             = 0;                    // full refresh once per hour (anti-ghosting)
static const uint32_t WDT_TIMEOUT_S              = 120;                  // loop must reset the watchdog within this time
static const unsigned long TILE_POLL_MS          = 5UL * 1000UL;         // tile state poll (only on screens 2 and 3)
static const unsigned long SCREEN_TIMEOUT_MS     = 60UL * 1000UL;        // screens 2-3: back to screen 1 after no touch
static const unsigned long ENERGY_TIMEOUT_MS     = 5UL * 60UL * 1000UL;  // screen 4 stays longer
static const unsigned long ENERGY_POLL_MS        = 60UL * 1000UL;        // current energy values (only on screen 4)
static const unsigned long TOUCH_POLL_MS         = 300;                  // GT911 poll interval (LilyGo issue #143)

// Power saving on battery (1000 mAh). Skipped while a PC is connected over USB (log, screenshots).
//   - CPU at CPU_MHZ; WiFi only for HA requests (data, screens 2-4, after a touch)
//   - after DEEP_SLEEP_IDLE_MS on screen 1 without touch the board goes to deep sleep: the e-paper keeps
//     the image without power. A timer wakes it every DEEP_SLEEP_REFRESH_MIN (on the full hour) for a few
//     seconds to refresh the data and redraw only the fields that changed; the WAKE_BUTTON (or RST) wakes
//     the full touch UI. Touch cannot wake the board (GT911 INT is not an RTC pin).
//   - below BATT_CUTOFF_V the screen says "Naładuj baterię" and the board sleeps until BATT_RESUME_V
static const uint32_t CPU_MHZ                    = 80;
static const unsigned long WIFI_CONNECT_TIMEOUT_MS = 15UL * 1000UL;      // one connection attempt
static const unsigned long ONLINE_AFTER_TOUCH_MS = 30UL * 1000UL;        // keep WiFi up after a touch on screen 1
static const unsigned long ACTION_WAIT_ONLINE_MS = 6UL * 1000UL;         // tile / cover action waits this long for WiFi
static const unsigned long DEEP_SLEEP_IDLE_MS    = 60UL * 1000UL;        // screen 1 without touch -> deep sleep
static const uint32_t DEEP_SLEEP_REFRESH_MIN     = 60;                   // timer wake-up for a data refresh
static const uint32_t FULL_REFRESH_EVERY_S       = 6UL * 3600UL;         // full e-paper refresh (ghosting) on timer wake-ups
static const float BATT_CUTOFF_V                 = 3.30f;                // protect the Li-ion cell
static const float BATT_RESUME_V                 = 3.50f;                // hysteresis: run again after charging
static const uint32_t LOW_BATT_CHECK_S           = 3600;                 // voltage check while the battery is too low
static const gpio_num_t WAKE_BUTTON              = GPIO_NUM_21;          // user button IO21 (RTC GPIO, active low)
static const uint8_t GRAY = 9;                                           // 0 = black, 15 = white
static const uint8_t TILE_ON_FILL = 12;                                  // light gray background of an "on" tile

// ---------- Layout ----------
struct Field {
    Rect_t area;
    const GFXfont *font;
    int32_t baseline;   // baseline offset from area.y
    String text;
    bool dirty;
    bool gray;
    bool center;        // center text horizontally in the area
    uint8_t scale;      // 1 = normal; 2 = font drawn twice as big (pixels repeated)
};

enum {
    F_DAY, F_DATE, F_WEATHER, F_HEADER, F_EV1, F_EV2, F_EV3, F_STATUS, F_COUNT
};

// All fields end at x 856, left of the navigation icons (NAV_*). Day and date are drawn 2x.
static Field fields[F_COUNT] = {
    /* F_DAY     */ {{24, 8, 832, 82}, &PlSansBold, 70, "", true, false, false, 2},
    /* F_DATE    */ {{24, 92, 832, 72}, &PlSans, 56, "", true, false, false, 2},
    /* F_WEATHER */ {{24, 170, 832, 48}, &PlSans, 36, "", true, false, false, 1},
    /* F_HEADER  */ {{24, 240, 832, 44}, &PlSansBold, 34, "Najbliższe wydarzenia", true, false, false, 1},
    /* F_EV1     */ {{24, 292, 832, 52}, &PlSans, 38, "", true, false, false, 1},
    /* F_EV2     */ {{24, 350, 832, 52}, &PlSans, 38, "", true, false, false, 1},
    /* F_EV3     */ {{24, 408, 832, 52}, &PlSans, 38, "", true, false, false, 1},
    /* F_STATUS  */ {{24, 500, 832, 36}, &PlSans, 28, "Uruchamianie...", true, false, false, 1},   // + battery
};

#define SEP_X 24
#define SEP_Y 230
#define SEP_W 832
#define SEP_H 2

// Battery indicator: drawn in the status line (screen 1), right after the status text
#define BATT_ICON_W 42
#define BATT_ICON_H 22
#define BATT_RESERVE_W 140                             // space kept free for the battery at the end of the status line

// Navigation icons along the right edge on every screen: home, bulb, roller blind, lightning
// (index = Screen value). Content ends at x 856; each icon's tap zone is a quarter of the column.
#define NAV_COUNT 4
#define NAV_X 872
#define NAV_SIZE 64
#define NAV_TOUCH_X 856
static const int32_t NAV_Y[NAV_COUNT] = {35, 170, 305, 440};   // centred in quarters of the height
static const Rect_t NAV_AREA = {864, 0, 72, 540};

// Cover list (screen 3): one row per cover, name + state on the left, three buttons on the right
#define COVER_COLS 1
#define COVER_ROWS 5
#define COVER_MAX (COVER_COLS * COVER_ROWS)
#define COVER_X0 24
#define COVER_Y0 24
#define COVER_W 832
#define COVER_H 88
#define COVER_GAP_X 0
#define COVER_GAP_Y 12
#define COVER_BTN_W 120
static const uint8_t GROUP_FILL = 13;                   // light gray name area of group rows
static const int COVER_COUNT = sizeof(COVER_CFG) / sizeof(COVER_CFG[0]);
static_assert(sizeof(COVER_CFG) / sizeof(COVER_CFG[0]) <= COVER_MAX, "Too many covers (max 5)");

// Energy screen (screen 4): two blocks, each redrawn only when its content changes
static const Rect_t EN_TODAY = {24, 16, 832, 252};     // 2x2 boxes: kWh today (2x font) + power now
static const Rect_t EN_CHART = {24, 284, 832, 254};    // hourly bars
#define EN_BOX_W 408
#define EN_BOX_H 120
#define EN_BOX_GAP 16
#define EN_SLOT_W 34                                    // 24 hours x 34 px = 816
#define EN_CHART_X0 32                                  // (832 - 816) / 2 + 24
#define EN_PLOT_TOP 328
#define EN_PLOT_BOTTOM 500
static const uint8_t EN_CONS_BAR = 0;                   // consumption in the hourly chart (black)
static const uint8_t EN_PV_BAR = 8;                     // PV production in the hourly chart (gray)

// Tile grid (screen 2)
#define TILE_COLS 4
#define TILE_ROWS 3
#define TILE_MAX (TILE_COLS * TILE_ROWS)
#define TILE_X0 24
#define TILE_Y0 24
#define TILE_W 196
#define TILE_H 152
#define TILE_GAP 16
static const int TILE_COUNT = sizeof(TILE_CFG) / sizeof(TILE_CFG[0]);
static_assert(sizeof(TILE_CFG) / sizeof(TILE_CFG[0]) <= TILE_MAX, "Too many tiles (max 12)");

enum Screen { SCREEN_INFO, SCREEN_TILES, SCREEN_COVERS, SCREEN_ENERGY };
static const char *SCREEN_NAME[NAV_COUNT] = {"info", "tiles", "covers", "energy"};

static const char *DNI[7]    = {"Niedziela", "Poniedziałek", "Wtorek", "Środa", "Czwartek", "Piątek", "Sobota"};
static const char *MIES[12]  = {"stycznia", "lutego", "marca", "kwietnia", "maja", "czerwca",
                                "lipca", "sierpnia", "września", "października", "listopada", "grudnia"};

// ---------- State ----------
static unsigned long lastFetchAttempt = 0;
static unsigned long nextFetchDelay   = 0;      // 0 = fetch as soon as possible
static uint8_t failCount              = 0;
static unsigned long failSinceMs      = 0;      // when the current outage started (0 = no outage)
static String lastError;

static time_t dataTs = 0;                       // epoch of the last successful fetch (0 = unknown)
static unsigned long dataMs = 0;                // millis() of the last successful fetch (0 = never in this boot)

static unsigned long wifiLostSinceMs = 0;      // first failed connection attempt (0 = WiFi fine)
static unsigned long wifiFailMs = 0;           // last failed attempt (retry pause)
static unsigned long wifiStartMs = 0;          // start of the current connection attempt
static bool wifiOn = false;                    // radio started (connecting or connected)
static bool wifiUp = false;                    // connected (seen by superviseWiFi)
static bool haveBssid = false;                 // AP channel/BSSID known -> faster reconnect
static int32_t wifiChannel = 0;
static uint8_t wifiBssid[6];
static int lastRssi = 0;                       // RSSI at the last connection, for the status line
static bool powerSave = false;                 // on battery (no PC on USB)
static int8_t powerSaveOverride = -1;          // serial "ps 1" / "ps 0" (testing), -1 = automatic
static bool sleepImage = false;                // the status line describes the deep-sleep image
static bool touchStarted = false;              // GT911 driver initialised in this boot (not on timer wake-ups)
RTC_DATA_ATTR static int rtcResetReason;       // last reset other than a deep-sleep wake-up (reported to HA)

// Kept in RTC memory across deep sleep (lost on reset / power loss)
#define RTC_MAGIC 0x48414431u
#define RTC_TEXT_LEN 256
RTC_DATA_ATTR static uint32_t rtcMagic;
RTC_DATA_ATTR static char rtcText[F_COUNT][RTC_TEXT_LEN];   // screen 1 fields as last drawn
RTC_DATA_ATTR static uint8_t rtcGray[F_COUNT];
RTC_DATA_ATTR static time_t rtcLastFullTs;                    // last full e-paper refresh
RTC_DATA_ATTR static time_t rtcSleepStartTs;                  // when the board went to deep sleep
RTC_DATA_ATTR static bool rtcLowBattery;                      // "Naładuj baterię" is on the screen
RTC_DATA_ATTR static bool rtcTouchOk;                         // touch found at the last interactive start
RTC_DATA_ATTR static bool rtcHaveBssid;
RTC_DATA_ATTR static int32_t rtcWifiChannel;
RTC_DATA_ATTR static uint8_t rtcWifiBssid[6];
RTC_DATA_ATTR static int rtcLastRssi;
// Power statistics since the last battery report (sent to HA as attributes)
RTC_DATA_ATTR static uint64_t rtcSleepMs;
RTC_DATA_ATTR static uint64_t rtcAwakeMs;
RTC_DATA_ATTR static uint32_t rtcTimerWakes;
RTC_DATA_ATTR static uint32_t rtcButtonWakes;
static unsigned long statSinceMs = 0;          // awake time of this boot counted from here

static int lastMinute = -1;
static int lastFullRefreshHour = -1;
static String haHost;                           // resolved host (IP for .local names)

struct TileState {
    String state;       // "on"/"off" (toggle), "open"/"closed"/"opening"/"closing" (cover), "" = unknown
    int position;       // cover position 0..100, -1 = not reported
    String note;        // temporary message instead of the state ("przełączam...", "błąd")
    bool stale;         // last poll failed
    bool dirty;
};
static TileState tiles[TILE_MAX];              // screen 2
static TileState covers[COVER_MAX];            // screen 3
static unsigned long lastTilePoll = 0;         // shared by screens 2 and 3 (only the shown one is polled)
static unsigned long tilePollDelay = 0;

// Energy (screen 4). Meter readings at full hours h = 0..23 of today; NAN = unknown / unavailable.
struct EnergyData {
    int yday;                                  // day of year the hourly readings belong to (-1 = none)
    bool hourFetched[24];
    float impAt[24], expAt[24], pvAt[24];      // grid import / export (kWh), PV today (Wh)
    float impNow, expNow, pvDayNow, pvW, gridW;
    float pvDayMax;                            // highest PV today reading seen (survives the inverter going offline)
    time_t nowTs;                              // when the current values were read (0 = never)
    bool nowStale;                             // last read of the current values failed
    bool dirty;
};
static EnergyData en;
static unsigned long lastEnergyPoll = 0;
static unsigned long energyPollDelay = 0;
static unsigned long lastBoundaryTry = 0;
static unsigned long boundaryRetryMs = 0;
static uint32_t energyHash[2] = {0, 0};        // content hash of each block as last pushed

static Screen screen = SCREEN_INFO;

static float battVolt = -1;          // smoothed battery voltage, -1 = not measured yet
static int battPct = -1;             // percent shown on screen, -1 = unknown
static unsigned long lastBattRead = 0;
static unsigned long lastBattReport = 0;
static unsigned long lastInteractionMs = 0;

static TouchDrvGT911 touch;
static bool touchOk = false;
static bool touchWasDown = false;
static unsigned long lastTouchPoll = 0;
static Preferences prefs;

// ---------- Helpers ----------
static void setField(int i, const String &text)
{
    if (fields[i].text != text) {
        fields[i].text = text;
        fields[i].dirty = true;
    }
}

static void setGray(int i, bool gray)
{
    if (fields[i].gray != gray) {
        fields[i].gray = gray;
        fields[i].dirty = true;
    }
}

static int32_t textWidth(const GFXfont *font, const String &s)
{
    if (s.length() == 0) return 0;
    int32_t x = 0, y = 100, x1, y1, w, h;
    get_text_bounds(font, s.c_str(), &x, &y, &x1, &y1, &w, &h, NULL);
    return w;
}

// Remove the last UTF-8 code point
static void popCodepoint(String &s)
{
    int n = s.length();
    if (n == 0) return;
    n--;
    while (n > 0 && (((uint8_t)s[n]) & 0xC0) == 0x80) n--;
    s.remove(n);
}

// Shorten text with "..." so it fits into maxWidth pixels
static String fitText(const GFXfont *font, const String &in, int32_t maxWidth)
{
    if (textWidth(font, in) <= maxWidth) return in;
    String s = in;
    while (s.length() > 0) {
        popCodepoint(s);
        s.trim();
        if (textWidth(font, s + "...") <= maxWidth) return s + "...";
    }
    return "";
}

static void drawField(Field &f, bool clearFirst = true);
static void drawBatteryAt(int32_t x, int32_t baseline);

static Rect_t coverRect(int i)
{
    int c = i % COVER_COLS, r = i / COVER_COLS;
    Rect_t rect = {COVER_X0 + c * (COVER_W + COVER_GAP_X), COVER_Y0 + r * (COVER_H + COVER_GAP_Y), COVER_W, COVER_H};
    return rect;
}

static Rect_t tileRect(int i)
{
    int c = i % TILE_COLS, r = i / TILE_COLS;
    Rect_t rect = {TILE_X0 + c * (TILE_W + TILE_GAP), TILE_Y0 + r * (TILE_H + TILE_GAP), TILE_W, TILE_H};
    return rect;
}

// Split text into max 2 lines that fit maxWidth (wraps at a space, ellipsizes the rest)
static void wrapTwoLines(const GFXfont *font, const String &text, int32_t maxWidth, String &l1, String &l2)
{
    l1 = text;
    l2 = "";
    if (textWidth(font, text) <= maxWidth) return;
    int cut = -1;
    for (int i = text.indexOf(' '); i >= 0; i = text.indexOf(' ', i + 1)) {
        if (textWidth(font, text.substring(0, i)) <= maxWidth) cut = i;
        else break;
    }
    if (cut < 0) { l1 = fitText(font, text, maxWidth); return; }
    l1 = text.substring(0, cut);
    l2 = fitText(font, text.substring(cut + 1), maxWidth);
}

// ---------- Rendering ----------
// Every screen is composed in a PSRAM framebuffer and pushed to the panel area by area, so `fb` always
// mirrors the panel (used for the serial screenshot, see sendScreenshot()).
static uint8_t *fb = nullptr;                 // EPD_WIDTH x EPD_HEIGHT, 4 bpp

static void fbFill(int32_t x, int32_t y, int32_t w, int32_t h, uint8_t level)
{
    epd_fill_rect(x, y, w, h, level * 17, fb);
}

static void fbFrame(const Rect_t &r, int32_t t)
{
    fbFill(r.x, r.y, r.width, t, 0);
    fbFill(r.x, r.y + r.height - t, r.width, t, 0);
    fbFill(r.x, r.y, t, r.height, 0);
    fbFill(r.x + r.width - t, r.y, t, r.height, 0);
}

// Text into the framebuffer; `bg` must match the gray level under the text
static void fbText(const GFXfont *font, const String &text, int32_t x, int32_t y, uint8_t fg, uint8_t bg)
{
    if (text.length() == 0) return;
    FontProperties props = {};
    props.fg_color = fg;
    props.bg_color = bg;
    props.fallback_glyph = 0;
    props.flags = 0;
    write_mode(font, text.c_str(), &x, &y, fb, BLACK_ON_WHITE, &props);
}

// Text drawn `scale` times bigger (each pixel repeated): rendered 1:1 into fbScratch, then copied into fb.
// (x, y) is the baseline start of the big text; only text pixels are written, so fill the background first.
static uint8_t *fbScratch = nullptr;          // same size as fb

static void fbTextScaled(const GFXfont *font, const String &text, int32_t x, int32_t y, uint8_t fg, uint8_t bg, int scale)
{
    if (text.length() == 0 || !fb || !fbScratch) return;
    const int32_t ox = 2, oy = 4;                             // margin for glyphs reaching past the box
    int32_t w = min((int32_t)EPD_WIDTH, textWidth(font, text) + 2 * ox + 4);
    int32_t h = font->advance_y + oy;
    epd_fill_rect(0, 0, w, h, bg * 17, fbScratch);
    FontProperties props = {};
    props.fg_color = fg;
    props.bg_color = bg;
    props.fallback_glyph = 0;
    props.flags = 0;
    int32_t cx = ox, cy = font->ascender + oy;
    write_mode(font, text.c_str(), &cx, &cy, fbScratch, BLACK_ON_WHITE, &props);

    int32_t left = x - ox * scale, top = y - (font->ascender + oy) * scale;
    for (int32_t py = 0; py < h; py++) {
        const uint8_t *row = fbScratch + py * (EPD_WIDTH / 2);
        for (int32_t px = 0; px < w; px++) {
            uint8_t b = row[px / 2];
            uint8_t v = (px & 1) ? (b >> 4) : (b & 0x0F);
            if (v != bg) epd_fill_rect(left + px * scale, top + py * scale, scale, scale, v * 17, fb);
        }
    }
}

// Copy a framebuffer area to the panel (x and width must be even)
static void fbPush(const Rect_t &r)
{
    int32_t bw = r.width / 2;
    uint8_t *buf = (uint8_t *)malloc((size_t)bw * r.height);
    if (!buf) return;
    for (int32_t y = 0; y < r.height; y++)
        memcpy(buf + y * bw, fb + (r.y + y) * (EPD_WIDTH / 2) + r.x / 2, bw);
    epd_draw_grayscale_image(r, buf);
    free(buf);
}

#define GROUP_HEAD_H 40         // black header of group toggle tiles

// Content hash of a framebuffer area (FNV-1a), used to push only the blocks that changed
static uint32_t fbHash(const Rect_t &r)
{
    uint32_t h = 2166136261u;
    for (int32_t y = r.y; y < r.y + r.height; y++) {
        const uint8_t *p = fb + y * (EPD_WIDTH / 2) + r.x / 2;
        for (int32_t i = 0; i < r.width / 2; i++) h = (h ^ p[i]) * 16777619u;
    }
    return h ? h : 1;           // 0 means "not drawn yet"
}

static int32_t centerX(const GFXfont *font, const String &s, int32_t x, int32_t w)
{
    return x + (w - textWidth(font, s)) / 2;
}

// Screen 1 field: composed in fb (font scale 1 or 2) and pushed; the status line also gets the battery
static void drawField(Field &f, bool clearFirst)
{
    f.dirty = false;
    if (!fb) return;
    fbFill(f.area.x, f.area.y, f.area.width, f.area.height, 15);
    bool status = &f == &fields[F_STATUS];
    String t = fitText(f.font, f.text, f.area.width / f.scale - (status ? BATT_RESERVE_W : 0));
    int32_t tw = textWidth(f.font, t) * f.scale;
    int32_t x = f.center ? f.area.x + (f.area.width - tw) / 2 : f.area.x;
    uint8_t fg = f.gray ? GRAY : 0;
    if (f.scale > 1) fbTextScaled(f.font, t, x, f.area.y + f.baseline, fg, 15, f.scale);
    else fbText(f.font, t, x, f.area.y + f.baseline, fg, 15);
    if (status) drawBatteryAt(x + tw + 20, f.area.y + f.baseline);
    if (clearFirst) epd_clear_area(f.area);
    fbPush(f.area);
}

// Navigation icons along the right edge; the icon of the current screen is inverted (white on black)
static void drawNavColumn()
{
    if (!fb || !touchOk) return;
    fbFill(NAV_AREA.x, NAV_AREA.y, NAV_AREA.width, NAV_AREA.height, 15);
    for (int k = 0; k < NAV_COUNT; k++) {
        int32_t x = NAV_X, y = NAV_Y[k];
        bool active = k == (int)screen;
        uint8_t c = active ? 15 : 0, bg = active ? 0 : 15;
        if (active) fbFill(x - 4, y - 4, NAV_SIZE + 8, NAV_SIZE + 8, 0);
        if (k == 0) {                                       // home
            epd_fill_triangle(x + 32, y + 4, x + 2, y + 32, x + 62, y + 32, c * 17, fb);
            fbFill(x + 10, y + 30, 44, 30, c);
            fbFill(x + 27, y + 42, 10, 18, bg);
        } else if (k == 1) {                                // bulb
            epd_fill_circle(x + 32, y + 24, 19, c * 17, fb);
            fbFill(x + 22, y + 38, 20, 6, c);
            fbFill(x + 23, y + 46, 18, 4, c);
            fbFill(x + 23, y + 52, 18, 4, c);
            fbFill(x + 27, y + 58, 10, 4, c);
        } else if (k == 2) {                                // roller blind: box on top, slats, pull handle
            fbFill(x + 4, y + 2, 56, 10, c);
            fbFill(x + 8, y + 12, 3, 46, c);
            fbFill(x + 53, y + 12, 3, 46, c);
            for (int i = 0; i < 5; i++) fbFill(x + 13, y + 16 + i * 8, 38, 5, c);
            fbFill(x + 30, y + 54, 4, 8, c);
        } else {                                            // lightning bolt
            epd_fill_triangle(x + 40, y + 2, x + 12, y + 36, x + 36, y + 36, c * 17, fb);
            epd_fill_triangle(x + 28, y + 28, x + 52, y + 28, x + 22, y + 62, c * 17, fb);
        }
    }
    fbPush(NAV_AREA);
}

// Navigation icon under the finger (whole quarter of the right column), -1 = none
static int navAt(int16_t x, int16_t y)
{
    if (!touchOk || x < NAV_TOUCH_X) return -1;
    return constrain((int)y * NAV_COUNT / EPD_HEIGHT, 0, NAV_COUNT - 1);
}

static String coverStateText(const TileState &t)
{
    if (t.state == "opening") return "otwiera się...";
    if (t.state == "closing") return "zamyka się...";
    if (t.state == "closed") return "zamknięta";
    if (t.state == "open") return t.position >= 0 && t.position < 100 ? String("otwarta ") + t.position + "%" : String("otwarta");
    return "niedostępna";
}

// Screen 2 tile: name (2 lines), ON / OFF at the bottom; "on" = gray background + thick frame
static void drawToggleTile(int i, bool clearFirst)
{
    TileState &t = tiles[i];
    if (!fb) { t.dirty = false; return; }     // PSRAM framebuffer missing: don't retry (and power the panel) every tick
    Rect_t r = tileRect(i);
    const TileCfg &c = TILE_CFG[i];
    const int32_t pad = 14, inner = r.width - 2 * pad;

    bool on = t.state == "on";
    bool known = on || t.state == "off";
    bool gray = t.stale || !known;
    uint8_t bodyBg = on ? TILE_ON_FILL : 15;

    fbFill(r.x, r.y, r.width, r.height, bodyBg);

    // Label: groups get a black header with white text, single devices plain text
    if (c.group) {
        fbFill(r.x, r.y, r.width, GROUP_HEAD_H, 0);
        fbText(&PlSans, fitText(&PlSans, c.label, inner), r.x + pad, r.y + 29, 15, 0);
    } else {
        String l1, l2;
        wrapTwoLines(&PlSans, c.label, inner, l1, l2);
        int32_t y1 = r.y + pad + PlSans.ascender;
        fbText(&PlSans, l1, r.x + pad, y1, gray ? GRAY : 0, bodyBg);
        fbText(&PlSans, l2, r.x + pad, y1 + PlSans.advance_y, gray ? GRAY : 0, bodyBg);
    }

    String st;
    const GFXfont *f = &PlSans;
    if (t.note.length()) st = t.note;
    else if (on) { st = "ON"; f = &PlSansBold; }
    else if (known) st = "OFF";
    else st = "niedostępne";
    fbText(f, fitText(f, st, inner), r.x + pad, r.y + r.height - 16, (gray && !t.note.length()) ? GRAY : 0, bodyBg);

    // Frame: groups and "on" tiles thick (6 px), the rest thin (2 px)
    fbFrame(r, (c.group || on) ? 6 : 2);

    if (clearFirst) epd_clear_area(r);
    fbPush(r);
    t.dirty = false;
}

// Screen 3 row: name and state on the left, buttons ▲ ■ ▼ on the right.
// Groups have a light gray name area and a thick frame.
static void drawCoverTile(int i, bool clearFirst)
{
    TileState &t = covers[i];
    if (!fb) { t.dirty = false; return; }
    Rect_t r = coverRect(i);
    const TileCfg &c = COVER_CFG[i];
    const int32_t pad = 20, nameW = r.width - 3 * COVER_BTN_W;

    bool gray = (t.stale || t.state.length() == 0) && t.note.length() == 0;
    uint8_t bg = c.group ? GROUP_FILL : 15;
    uint8_t fg = gray ? GRAY : 0;
    int32_t cy = r.y + r.height / 2, base = cy + PlSans.ascender / 2 - 2;

    fbFill(r.x, r.y, r.width, r.height, 15);
    if (c.group) fbFill(r.x, r.y, nameW, r.height, bg);

    String st = t.note.length() ? t.note : coverStateText(t);
    int32_t stW = textWidth(&PlSans, st);
    int32_t stX = r.x + nameW - pad - stW;
    fbText(&PlSans, fitText(&PlSans, c.label, stX - r.x - 2 * pad), r.x + pad, base, fg, bg);
    fbText(&PlSans, st, stX, base, fg, bg);

    // Buttons: 0 = ▲ open, 1 = ■ stop, 2 = ▼ close
    int32_t x0 = r.x + nameW, s = 24;
    for (int b = 0; b < 3; b++) {
        int32_t bx = x0 + b * COVER_BTN_W, cx = bx + COVER_BTN_W / 2;
        fbFill(bx, r.y, 2, r.height, 0);                                   // divider
        if (b == 0) epd_fill_triangle(cx, cy - s, cx - s, cy + s - 4, cx + s, cy + s - 4, 0, fb);
        else if (b == 1) fbFill(cx - s + 4, cy - s + 4, 2 * s - 8, 2 * s - 8, 0);
        else epd_fill_triangle(cx, cy + s, cx - s, cy - s + 4, cx + s, cy - s + 4, 0, fb);
    }

    fbFrame(r, c.group ? 6 : 2);

    if (clearFirst) epd_clear_area(r);
    fbPush(r);
    t.dirty = false;
}

static void markAllDirty(TileState *st, int n)
{
    for (int i = 0; i < n; i++) st[i].dirty = true;
}

// ---------- Energy screen (screen 4) ----------
static bool timeValid(struct tm &t);

static String fmtNum(float v, int decimals)
{
    if (fabsf(v) < (decimals ? 0.05f : 0.5f)) v = 0;          // no "-0,0"
    char buf[16];
    snprintf(buf, sizeof(buf), "%.*f", decimals, v);
    String s = buf;
    s.replace('.', ',');
    return s;
}

static String fmtKwh(float kwh)
{
    if (isnan(kwh)) return "--";
    return fmtNum(kwh, kwh < 100 ? 1 : 0) + " kWh";
}

static String fmtPower(float w)
{
    if (isnan(w)) return "–";
    if (fabsf(w) < 1000) return fmtNum(w, 0) + " W";
    return fmtNum(w / 1000.0f, 1) + " kW";
}

// PV today (Wh) at full hour h. The inverter is offline at night, so missing readings carry the last value.
static float pvCumAt(int h)
{
    float c = 0;
    for (int i = 0; i <= h && i < 24; i++)
        if (en.hourFetched[i] && !isnan(en.pvAt[i]) && en.pvAt[i] > c) c = en.pvAt[i];
    return c;
}

static float pvTodayWh(int curH)
{
    float c = pvCumAt(curH);
    if (!isnan(en.pvDayMax) && en.pvDayMax > c) c = en.pvDayMax;
    return c;
}

// Energy of hour h in kWh (the current hour counts up to now). False when the readings are not known.
static bool hourEnergy(int h, int curH, float &imp, float &ex, float &pv)
{
    if (h > curH || !en.hourFetched[h]) return false;
    float i1, e1, p1;
    if (h < curH) {
        if (!en.hourFetched[h + 1]) return false;
        i1 = en.impAt[h + 1]; e1 = en.expAt[h + 1]; p1 = pvCumAt(h + 1);
    } else {
        if (!en.nowTs) return false;
        i1 = en.impNow; e1 = en.expNow; p1 = pvTodayWh(curH);
    }
    if (isnan(en.impAt[h]) || isnan(en.expAt[h]) || isnan(i1) || isnan(e1)) return false;
    imp = max(0.0f, i1 - en.impAt[h]);
    ex = max(0.0f, e1 - en.expAt[h]);
    pv = max(0.0f, (p1 - pvCumAt(h)) / 1000.0f);
    return true;
}

struct EnergyToday {
    bool ok;
    float imp, ex, pv;      // grid import, grid export, PV production (kWh)
    float pvHome, home;     // PV used at home, home consumption (kWh)
};

static EnergyToday energyToday(int curH)
{
    EnergyToday d = {false, 0, 0, 0, 0, 0};
    if (curH < 0 || !en.hourFetched[0] || !en.nowTs) return d;
    if (isnan(en.impAt[0]) || isnan(en.expAt[0]) || isnan(en.impNow) || isnan(en.expNow)) return d;
    d.imp = max(0.0f, en.impNow - en.impAt[0]);
    d.ex = max(0.0f, en.expNow - en.expAt[0]);
    d.pv = pvTodayWh(curH) / 1000.0f;
    d.pvHome = constrain(d.pv - d.ex, 0.0f, d.pv);
    d.home = d.imp + d.pvHome;
    d.ok = true;
    return d;
}

static void drawEnergyToday(const EnergyToday &d, bool stale)
{
    const Rect_t &R = EN_TODAY;
    static const char *LABEL[4] = {"Produkcja PV", "Zużycie domu", "Pobór z sieci", "Oddanie do sieci"};
    float gw = en.gridW, pw = isnan(en.pvW) ? 0 : en.pvW;
    float kwh[4] = {d.pv, d.home, d.imp, d.ex};
    float now[4] = {en.pvW, isnan(gw) ? NAN : max(0.0f, gw + pw), isnan(gw) ? NAN : max(0.0f, gw), isnan(gw) ? NAN : max(0.0f, -gw)};
    uint8_t fg = stale ? GRAY : 0;

    fbFill(R.x, R.y, R.width, R.height, 15);
    for (int k = 0; k < 4; k++) {
        Rect_t b = {R.x + (k % 2) * (EN_BOX_W + EN_BOX_GAP), R.y + (k / 2) * (EN_BOX_H + 12), EN_BOX_W, EN_BOX_H};
        fbFrame(b, 2);
        fbText(&PlSans, LABEL[k], b.x + 16, b.y + 34, fg, 15);
        String nowS = String("teraz ") + fmtPower(now[k]);
        fbText(&PlSans, nowS, b.x + b.width - 16 - textWidth(&PlSans, nowS), b.y + 34, fg, 15);
        fbTextScaled(&PlSansBold, d.ok ? fmtKwh(kwh[k]) : String("--"), b.x + 16, b.y + 104, fg, 15, 2);
    }
}

static void drawEnergyChart(int curH, bool stale)
{
    const Rect_t &R = EN_CHART;
    fbFill(R.x, R.y, R.width, R.height, 15);

    float cons[24], pv[24];
    bool ok[24];
    float maxV = 0;
    for (int h = 0; h < 24; h++) {
        float imp, ex, p;
        ok[h] = hourEnergy(h, curH, imp, ex, p);
        if (!ok[h]) continue;
        pv[h] = p;
        cons[h] = max(0.0f, imp + p - ex);
        maxV = max(maxV, max(cons[h], pv[h]));
    }
    float scale = max(maxV, 0.5f);

    // Title + legend
    String title;
    if (stale && en.nowTs) {
        struct tm ts;
        localtime_r(&en.nowTs, &ts);
        char buf[48];
        snprintf(buf, sizeof(buf), "Dane nieaktualne (%02d:%02d)", ts.tm_hour, ts.tm_min);
        title = buf;
    } else {
        title = String("Co godzinę, do ") + fmtKwh(scale);
    }
    fbText(&PlSans, title, R.x, R.y + 26, stale ? GRAY : 0, 15);
    int32_t lx = R.x + R.width;
    String l2 = "PV", l1 = "zużycie";
    lx -= textWidth(&PlSans, l2);
    fbText(&PlSans, l2, lx, R.y + 26, 0, 15);
    lx -= 30;
    fbFill(lx, R.y + 4, 22, 22, EN_PV_BAR);
    lx -= 28 + textWidth(&PlSans, l1);
    fbText(&PlSans, l1, lx, R.y + 26, 0, 15);
    lx -= 30;
    fbFill(lx, R.y + 4, 22, 22, EN_CONS_BAR);

    // Light grid lines at 1/4, 1/2, 3/4 of the scale
    const int32_t ph = EN_PLOT_BOTTOM - EN_PLOT_TOP, pw = 24 * EN_SLOT_W;
    for (int q = 1; q < 4; q++) fbFill(EN_CHART_X0, EN_PLOT_BOTTOM - ph * q / 4, pw, 1, 11);

    // Bars: consumption (black) and PV (gray) side by side in each hour slot
    for (int h = 0; h < 24; h++) {
        if (!ok[h]) continue;
        int32_t x = EN_CHART_X0 + h * EN_SLOT_W;
        int32_t hc = (int32_t)(ph * cons[h] / scale + 0.5f), hp = (int32_t)(ph * pv[h] / scale + 0.5f);
        if (cons[h] >= 0.01f && hc < 2) hc = 2;
        if (pv[h] >= 0.01f && hp < 2) hp = 2;
        fbFill(x + 2, EN_PLOT_BOTTOM - hc, 14, hc, EN_CONS_BAR);
        fbFill(x + 18, EN_PLOT_BOTTOM - hp, 14, hp, EN_PV_BAR);
    }
    fbFill(EN_CHART_X0, EN_PLOT_BOTTOM, pw, 2, 0);
    for (int h = 0; h < 24; h += 3) {
        String s = String(h);
        fbText(&PlSans, s, centerX(&PlSans, s, EN_CHART_X0 + h * EN_SLOT_W, EN_SLOT_W), R.y + R.height - 8, 0, 15);
    }
}

// Compose screen 4 and push the blocks whose content changed (all of them when `full`)
static void drawEnergy(bool full)
{
    en.dirty = false;
    if (!fb) return;
    struct tm t;
    int curH = (timeValid(t) && en.yday == t.tm_yday) ? t.tm_hour : -1;
    EnergyToday d = energyToday(curH);
    bool stale = en.nowStale || !d.ok;

    drawEnergyToday(d, stale);
    drawEnergyChart(curH, stale);

    const Rect_t *blocks[2] = {&EN_TODAY, &EN_CHART};
    for (int b = 0; b < 2; b++) {
        uint32_t h = fbHash(*blocks[b]);
        if (!full && h == energyHash[b]) continue;
        if (!full) epd_clear_area(*blocks[b]);
        fbPush(*blocks[b]);
        energyHash[b] = h;
    }
}

// ---------- Battery ----------
// Li-ion discharge curve (open circuit, approx.): voltage -> percent
static int voltageToPercent(float v)
{
    static const float V[] = {3.30f, 3.50f, 3.60f, 3.70f, 3.80f, 3.90f, 4.00f, 4.10f, 4.20f};
    static const int   P[] = {0,     5,     12,    28,    45,    62,    78,    90,    100};
    if (v <= V[0]) return 0;
    for (int i = 1; i < 9; i++) {
        if (v <= V[i]) return P[i - 1] + (int)((v - V[i - 1]) / (V[i] - V[i - 1]) * (P[i] - P[i - 1]) + 0.5f);
    }
    return 100;
}

// Returns the battery voltage in V, or -1 when the reading is invalid
static float readBatteryVoltage()
{
    epd_poweron();                       // POWER_EN must be on for the battery divider
    delay(10);
    uint32_t sum = 0;
    int n = 0;
    for (int i = 0; i < 8; i++) {
        uint32_t mv = analogReadMilliVolts(BATT_PIN);
        if (mv > 500) { sum += mv; n++; }   // ADC2 may return 0 while WiFi is busy - skip those
        delay(2);
    }
    epd_poweroff();
    if (!n) return -1;
    return (float)sum / n * 2.0f / 1000.0f;   // 1:2 divider
}

static void updateBattery()
{
    lastBattRead = millis();
    float v = readBatteryVoltage();
    if (v < 0) return;
    battVolt = (battVolt < 0) ? v : battVolt * 0.7f + v * 0.3f;   // smooth WiFi load dips
    int pct = voltageToPercent(battVolt);
    // redraw only on a real change (avoids e-paper flicker on +-1% noise)
    if (battPct < 0 || abs(pct - battPct) >= 2 || (pct <= BATT_LOW_PCT) != (battPct <= BATT_LOW_PCT)) {
        battPct = pct;
        fields[F_STATUS].dirty = true;           // the battery is drawn in the status line
    }
    Serial.printf("[Batt] %.2f V (avg %.2f V) -> %d%%\n", v, battVolt, pct);
}

// Battery symbol + percent into fb, left edge at x, text on `baseline` (screen 1 status line)
static void drawBatteryAt(int32_t x, int32_t baseline)
{
    if (battPct < 0 || !fb) return;
    bool low = battPct <= BATT_LOW_PCT;
    int32_t y = baseline - BATT_ICON_H + 2;
    Rect_t body = {x, y, BATT_ICON_W, BATT_ICON_H};
    fbFrame(body, 2);
    fbFill(x + BATT_ICON_W, y + 6, 4, BATT_ICON_H - 12, 0);     // tip
    int32_t innerW = BATT_ICON_W - 8;
    int32_t fillW = innerW * battPct / 100;
    if (battPct > 0 && fillW < 2) fillW = 2;
    if (fillW > 0) fbFill(x + 4, y + 4, fillW, BATT_ICON_H - 8, low ? 0 : 4);

    const GFXfont *f = low ? &PlSansBold : &PlSans;
    fbText(f, String(battPct) + "%", x + BATT_ICON_W + 12, baseline, 0, 15);
}

// Draw only what changed on the current screen (partial refresh)
static void drawDirty()
{
    bool any = false;
    switch (screen) {
        case SCREEN_INFO:   for (int i = 0; i < F_COUNT; i++) any |= fields[i].dirty; break;
        case SCREEN_TILES:  for (int i = 0; i < TILE_COUNT; i++) any |= tiles[i].dirty; break;
        case SCREEN_COVERS: for (int i = 0; i < COVER_COUNT; i++) any |= covers[i].dirty; break;
        case SCREEN_ENERGY: any |= en.dirty; break;
    }
    if (!any) return;

    epd_poweron();
    switch (screen) {
        case SCREEN_INFO:   for (int i = 0; i < F_COUNT; i++) if (fields[i].dirty) drawField(fields[i]); break;
        case SCREEN_TILES:  for (int i = 0; i < TILE_COUNT; i++) if (tiles[i].dirty) drawToggleTile(i, true); break;
        case SCREEN_COVERS: for (int i = 0; i < COVER_COUNT; i++) if (covers[i].dirty) drawCoverTile(i, true); break;
        case SCREEN_ENERGY: if (en.dirty) drawEnergy(false); break;
    }
    epd_poweroff();
}

// Full clear + redraw of the current screen (removes ghosting)
static void drawFull()
{
    epd_poweron();
    epd_clear();
    if (fb) memset(fb, 0xFF, EPD_WIDTH * EPD_HEIGHT / 2);              // fb mirrors the cleared panel
    if (screen == SCREEN_INFO && fb) {
        Rect_t sep = {SEP_X, SEP_Y, SEP_W, SEP_H};
        fbFill(sep.x, sep.y, sep.width, sep.height, 0);
        fbPush(sep);
        for (int i = 0; i < F_COUNT; i++) drawField(fields[i], false);   // screen already cleared
    } else if (screen == SCREEN_TILES) {
        for (int i = 0; i < TILE_COUNT; i++) drawToggleTile(i, false);
    } else if (screen == SCREEN_COVERS) {
        for (int i = 0; i < COVER_COUNT; i++) drawCoverTile(i, false);
    } else {
        drawEnergy(true);
    }
    drawNavColumn();
    epd_poweroff();
}

// "12 min", "2 h 5 min", "3 dni"
static String formatAge(unsigned long seconds)
{
    char buf[24];
    if (seconds < 60) return "<1 min";
    if (seconds < 3600) { snprintf(buf, sizeof(buf), "%lu min", seconds / 60); return buf; }
    if (seconds < 86400) {
        unsigned long m = (seconds % 3600) / 60;
        if (m) snprintf(buf, sizeof(buf), "%lu h %lu min", seconds / 3600, m);
        else snprintf(buf, sizeof(buf), "%lu h", seconds / 3600);
        return buf;
    }
    unsigned long d = seconds / 86400;
    snprintf(buf, sizeof(buf), "%lu %s", d, d == 1 ? "dzień" : "dni");
    return buf;
}

// ---------- WiFi / time ----------
static bool secretsFilled()
{
    return strcmp(WIFI_SSID, "YOUR_WIFI_SSID") != 0 && strcmp(HA_TOKEN_VALUE, "YOUR_LONG_LIVED_TOKEN") != 0;
}

static bool timeValid(struct tm &t)
{
    return getLocalTime(&t, 0) && t.tm_year > (2020 - 1900);
}

// ---------- WiFi on demand ----------
static void wifiStart()
{
    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);              // no modem sleep: WiFi is on only briefly, and it lost packets at -70 dBm
    if (haveBssid) WiFi.begin(WIFI_SSID, WIFI_PASSWORD, wifiChannel, wifiBssid);
    else WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    wifiOn = true;
    wifiUp = false;
    wifiStartMs = millis();
}

static void wifiStop()
{
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    wifiOn = false;
    wifiUp = false;
    Serial.println("[WiFi] off");
}

// Starts / stops the radio as `wanted` says and tracks failures. Called once per loop tick.
static void superviseWiFi(bool wanted)
{
    unsigned long now = millis();
    if (WiFi.status() == WL_CONNECTED) {
        if (!wifiUp) {
            wifiUp = true;
            lastRssi = WiFi.RSSI();
            wifiChannel = WiFi.channel();
            memcpy(wifiBssid, WiFi.BSSID(), 6);
            haveBssid = true;
            Serial.printf("[WiFi] connected in %lu ms, IP %s, RSSI %d dBm\n", now - wifiStartMs,
                          WiFi.localIP().toString().c_str(), lastRssi);
            wifiLostSinceMs = 0;
            wifiFailMs = 0;
        }
        if (!wanted) wifiStop();
        return;
    }
    if (wifiUp) {                                  // dropped while in use: start a new attempt
        Serial.println("[WiFi] lost");
        wifiUp = false;
        wifiStartMs = now;
    }
    if (!wanted) {
        if (wifiOn) wifiStop();
        return;
    }
    if (!wifiOn) {
        if (wifiFailMs && now - wifiFailMs < WIFI_RETRY_MS) return;
        wifiStart();
        return;
    }
    if (now - wifiStartMs >= WIFI_CONNECT_TIMEOUT_MS) {
        Serial.println("[WiFi] connection attempt failed");
        if (!wifiLostSinceMs) wifiLostSinceMs = now;
        wifiFailMs = now;
        haveBssid = false;                         // the AP may have changed its channel
        wifiStop();
    }
    if (wifiLostSinceMs && now - wifiLostSinceMs >= WIFI_RESTART_AFTER_MS) {
        Serial.println("No WiFi for too long - restarting");
        delay(100);
        ESP.restart();
    }
}

// Blocking wait for WiFi (setup, tile / cover actions). Starts the radio if needed.
static bool waitOnline(unsigned long timeoutMs)
{
    if (WiFi.status() == WL_CONNECTED) return true;
    if (!wifiOn) wifiStart();
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeoutMs) {
        delay(50);
        esp_task_wdt_reset();
    }
    superviseWiFi(true);                           // record the connection (RSSI, BSSID)
    return WiFi.status() == WL_CONNECTED;
}

// Resolve "xxx.local" through mDNS (plain HTTPClient on ESP32 cannot always do it)
static String resolveHaHost()
{
    String host = HA_HOST_ADDR;
    if (!host.endsWith(".local")) return host;

    static bool mdnsStarted = false;
    if (!mdnsStarted) mdnsStarted = MDNS.begin("lilygo-epd47");

    String name = host.substring(0, host.length() - 6);
    IPAddress ip = MDNS.queryHost(name, 3000);
    if ((uint32_t)ip == 0) {
        Serial.printf("mDNS: %s not found, using hostname\n", host.c_str());
        return host;
    }
    Serial.printf("mDNS: %s -> %s\n", host.c_str(), ip.toString().c_str());
    return ip.toString();
}

// ---------- Persistent cache (NVS) ----------
static void loadCache()
{
    prefs.begin("epd", true);
    for (int i = 0; i < 3; i++) {
        String key = String("l") + (i + 1);
        fields[F_EV1 + i].text = prefs.getString(key.c_str(), "");
    }
    fields[F_WEATHER].text = prefs.getString("w", "");
    dataTs = (time_t)prefs.getLong64("ts", 0);
    prefs.end();
    Serial.printf("Cache loaded (ts=%ld)\n", (long)dataTs);
}

static void saveCache()
{
    prefs.begin("epd", false);
    for (int i = 0; i < 3; i++) {
        String key = String("l") + (i + 1);
        if (prefs.getString(key.c_str(), "") != fields[F_EV1 + i].text) prefs.putString(key.c_str(), fields[F_EV1 + i].text);
    }
    if (prefs.getString("w", "") != fields[F_WEATHER].text) prefs.putString("w", fields[F_WEATHER].text);
    prefs.putLong64("ts", (int64_t)dataTs);
    prefs.end();
}

// ---------- Home Assistant ----------
// Generic HA REST call. `connErr` is set when HA/WiFi is unreachable or the token is rejected
// (no point trying more requests in this round).
static bool haRequest(const char *method, const String &path, const String &body,
                      String &payload, String &err, bool &connErr)
{
    connErr = false;
    if (WiFi.status() != WL_CONNECTED) { err = "brak WiFi"; connErr = true; return false; }
    if (haHost.length() == 0) haHost = resolveHaHost();

    HTTPClient http;
    String url = String("http://") + haHost + ":" + HA_PORT_NUM + path;
    http.setConnectTimeout(4000);
    http.setTimeout(5000);
    if (!http.begin(url)) { err = "URL"; return false; }
    http.addHeader("Authorization", String("Bearer ") + HA_TOKEN_VALUE);
    http.addHeader("Content-Type", "application/json");

    int code = (strcmp(method, "POST") == 0) ? http.POST(body) : http.GET();
    esp_task_wdt_reset();
    if (code < 200 || code > 299) {
        http.end();
        if (code < 0) {
            err = "brak połączenia";
            connErr = true;
            haHost = "";                     // re-resolve next time (IP may have changed)
        } else {
            err = String("HTTP ") + code;
            connErr = (code == 401 || code == 403);   // token problem: every request will fail the same way
        }
        return false;
    }
    payload = http.getString();
    http.end();
    return true;
}

// Read the state (and cover position, if `pos` is given) of one entity
static bool fetchState(const char *entity, String &out, String &err, bool &connErr, int *pos = nullptr)
{
    String payload;
    if (!haRequest("GET", String("/api/states/") + entity, "", payload, err, connErr)) return false;

    JsonDocument filter;
    filter["state"] = true;
    if (pos) filter["attributes"]["current_position"] = true;
    JsonDocument doc;
    DeserializationError jerr = deserializeJson(doc, payload, DeserializationOption::Filter(filter));
    if (jerr) { err = "JSON"; return false; }

    const char *state = doc["state"];
    if (!state) { err = "brak stanu"; return false; }

    out = state;
    if (out == "unknown" || out == "unavailable") out = "";
    if (pos) *pos = doc["attributes"]["current_position"].is<int>() ? doc["attributes"]["current_position"].as<int>() : -1;
    return true;
}

// ---------- Tiles (screens 2 and 3) ----------
static void setTileState(TileState &t, const String &state, bool stale, int position = -2)
{
    if (position == -2) position = t.position;                // -2 = keep
    if (t.state != state || t.stale != stale || t.position != position || t.note.length()) {
        t.state = state;
        t.stale = stale;
        t.position = position;
        t.note = "";
        t.dirty = true;
    }
}

// Read the states of the tiles shown on the current screen (2 = toggles, 3 = covers with position)
static void pollTiles()
{
    lastTilePoll = millis();
    tilePollDelay = TILE_POLL_MS;
    bool isCover = screen == SCREEN_COVERS;
    const TileCfg *cfg = isCover ? COVER_CFG : TILE_CFG;
    TileState *st = isCover ? covers : tiles;
    int n = isCover ? COVER_COUNT : TILE_COUNT;
    bool connErr = false;
    for (int i = 0; i < n; i++) {
        String v, err;
        int pos = -1;
        if (!connErr && fetchState(cfg[i].entity, v, err, connErr, isCover ? &pos : nullptr)) {
            if (v != st[i].state) Serial.printf("[Tile] %s = %s\n", cfg[i].entity, v.c_str());
            setTileState(st[i], v, false, isCover ? pos : -1);
        } else {
            setTileState(st[i], st[i].state, true);   // keep last known state, grayed
        }
    }
}

static void markTilesStale()
{
    TileState *st = screen == SCREEN_COVERS ? covers : tiles;
    int n = screen == SCREEN_COVERS ? COVER_COUNT : TILE_COUNT;
    for (int i = 0; i < n; i++) setTileState(st[i], st[i].state, true);
}

static void toggleTile(int i)
{
    Serial.printf("[Tile %d] toggle %s\n", i, TILE_CFG[i].entity);
    TileState &t = tiles[i];
    if (!waitOnline(ACTION_WAIT_ONLINE_MS)) {
        t.note = "brak WiFi";
        t.dirty = true;
        lastTilePoll = millis();
        tilePollDelay = 3000;                 // show the real state again shortly
        return;
    }

    String payload, err;
    bool connErr;
    String body = String("{\"entity_id\":\"") + TILE_CFG[i].entity + "\"}";
    if (!haRequest("POST", "/api/services/homeassistant/toggle", body, payload, err, connErr)) {
        Serial.printf("[Tile %d] toggle failed: %s\n", i, err.c_str());
        t.note = "błąd";
        t.dirty = true;
        lastTilePoll = millis();
        tilePollDelay = 3000;
        return;
    }

    // Optimistic update for instant feedback, then confirm with a poll
    if (t.state == "on") t.state = "off";
    else if (t.state == "off") t.state = "on";
    t.note = "";
    t.stale = false;
    t.dirty = true;
    lastTilePoll = millis();
    tilePollDelay = 1500;
}

// Cover buttons: 0 = open, 1 = stop, 2 = close
static void coverAction(int i, int button)
{
    static const char *SERVICE[3] = {"open_cover", "stop_cover", "close_cover"};
    static const char *NOTE[3] = {"otwieranie...", "stop", "zamykanie..."};
    TileState &t = covers[i];
    Serial.printf("[Cover %d] cover.%s %s\n", i, SERVICE[button], COVER_CFG[i].entity);
    if (!waitOnline(ACTION_WAIT_ONLINE_MS)) {
        lastTilePoll = millis();
        t.note = "brak WiFi";
        t.dirty = true;
        tilePollDelay = 3000;
        return;
    }
    String payload, err;
    bool connErr;
    String body = String("{\"entity_id\":\"") + COVER_CFG[i].entity + "\"}";
    lastTilePoll = millis();
    if (!haRequest("POST", String("/api/services/cover/") + SERVICE[button], body, payload, err, connErr)) {
        Serial.printf("[Cover %d] action failed: %s\n", i, err.c_str());
        t.note = "błąd";
    } else {
        t.note = NOTE[button];
    }
    t.dirty = true;
    tilePollDelay = 2000;                     // show the real state (opening/closing/position) soon
}

// Publish the battery state to HA (creates/updates sensor.ha_display_battery)
static void reportBattery()
{
    lastBattReport = millis();
    if (battPct < 0 || WiFi.status() != WL_CONNECTED || failSinceMs) return;
    // Power statistics since the last report: share of time in deep sleep, wake-ups by timer / button
    unsigned long now = millis();
    uint64_t awake = rtcAwakeMs + (now - statSinceMs), total = awake + rtcSleepMs;
    int sleepPct = total ? (int)(100.0 * rtcSleepMs / total + 0.5) : 0;
    char body[384];
    snprintf(body, sizeof(body),
             "{\"state\":%d,\"attributes\":{\"unit_of_measurement\":\"%%\",\"device_class\":\"battery\","
             "\"state_class\":\"measurement\",\"voltage\":%.2f,\"friendly_name\":\"HA Display bateria\","
             "\"power_save\":%s,\"sleep_pct\":%d,\"timer_wakes\":%u,\"button_wakes\":%u,\"last_reset\":%d}}",
             battPct, battVolt, powerSave ? "true" : "false", sleepPct, (unsigned)rtcTimerWakes, (unsigned)rtcButtonWakes,
             rtcResetReason);
    statSinceMs = now;
    rtcAwakeMs = 0;
    rtcSleepMs = 0;
    rtcTimerWakes = 0;
    rtcButtonWakes = 0;
    String payload, err;
    bool connErr;
    if (!haRequest("POST", String("/api/states/") + ENTITY_BATTERY, body, payload, err, connErr))
        Serial.printf("[Batt] report failed: %s\n", err.c_str());
}

static int tileAt(int16_t x, int16_t y)
{
    for (int i = 0; i < TILE_COUNT; i++) {
        Rect_t r = tileRect(i);
        if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height) return i;
    }
    return -1;
}

static int coverAt(int16_t x, int16_t y)
{
    for (int i = 0; i < COVER_COUNT; i++) {
        Rect_t r = coverRect(i);
        if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height) return i;
    }
    return -1;
}

// ---------- Energy data (screen 4) ----------
// "123.45" -> 123.45; "", "unavailable", "unknown" -> NAN
static float parseNum(const char *s)
{
    if (!s || !*s) return NAN;
    char *end;
    float v = strtof(s, &end);
    return (end == s) ? NAN : v;
}

static void resetEnergyDay(int yday)
{
    en.yday = yday;
    for (int h = 0; h < 24; h++) {
        en.hourFetched[h] = false;
        en.impAt[h] = en.expAt[h] = en.pvAt[h] = NAN;
    }
    en.pvDayMax = NAN;
    en.dirty = true;
    boundaryRetryMs = 0;
}

// UTC timestamp for the history API, '+' already URL-encoded: 2026-11-28T10:00:00%2B00:00
static String isoUtc(time_t ts)
{
    struct tm g;
    gmtime_r(&ts, &g);
    char buf[40];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S%%2B00:00", &g);
    return buf;
}

// Meter readings at full hour h of today, from the HA history (state at that moment)
static bool fetchHourReadings(const struct tm &today, int h)
{
    struct tm b = today;
    b.tm_hour = h;
    b.tm_min = 0;
    b.tm_sec = 0;
    b.tm_isdst = -1;
    time_t ts = mktime(&b);

    String path = String("/api/history/period/") + isoUtc(ts) + "?filter_entity_id=" + ENTITY_GRID_IMPORT + "," +
                  ENTITY_GRID_EXPORT + "," + ENTITY_PV_DAY + "&end_time=" + isoUtc(ts + 1) + "&minimal_response&no_attributes";
    String payload, err;
    bool connErr;
    if (!haRequest("GET", path, "", payload, err, connErr)) {
        Serial.printf("[Energy] history %02d:00 failed: %s\n", h, err.c_str());
        return false;
    }

    JsonDocument filter;
    filter[0][0]["entity_id"] = true;
    filter[0][0]["state"] = true;
    JsonDocument doc;
    if (deserializeJson(doc, payload, DeserializationOption::Filter(filter))) {
        Serial.printf("[Energy] history %02d:00: bad JSON\n", h);
        return false;
    }

    float imp = NAN, ex = NAN, pv = NAN;
    for (JsonArray list : doc.as<JsonArray>()) {
        const char *id = list[0]["entity_id"];
        float v = parseNum(list[0]["state"].as<const char *>());
        if (!id) continue;
        if (strcmp(id, ENTITY_GRID_IMPORT) == 0) imp = v;
        else if (strcmp(id, ENTITY_GRID_EXPORT) == 0) ex = v;
        else if (strcmp(id, ENTITY_PV_DAY) == 0) pv = v;
    }
    en.impAt[h] = imp;
    en.expAt[h] = ex;
    en.pvAt[h] = pv;
    en.hourFetched[h] = true;
    en.dirty = true;
    Serial.printf("[Energy] %02d:00 import %.2f export %.2f pv %.0f Wh\n", h, imp, ex, pv);
    return true;
}

// Hourly readings still missing (and not in a failure pause) -> keep WiFi up a moment longer
static bool energyWorkPending()
{
    struct tm t;
    if (!timeValid(t) || failSinceMs || boundaryRetryMs > 1000) return false;
    if (en.yday != t.tm_yday) return true;
    for (int h = 0; h <= t.tm_hour; h++) if (!en.hourFetched[h]) return true;
    return false;
}

// Background task (all screens): fetch missing hourly readings of today, one request per call
static void energyBackground()
{
    struct tm t;
    if (!timeValid(t) || WiFi.status() != WL_CONNECTED || failSinceMs) return;
    if (en.yday != t.tm_yday) resetEnergyDay(t.tm_yday);
    if (millis() - lastBoundaryTry < boundaryRetryMs) return;
    for (int h = 0; h <= t.tm_hour; h++) {
        if (en.hourFetched[h]) continue;
        lastBoundaryTry = millis();
        boundaryRetryMs = fetchHourReadings(t, h) ? 500 : 60UL * 1000UL;
        return;
    }
}

// Current meter readings and power (only while screen 4 is shown)
static void fetchEnergyNow()
{
    lastEnergyPoll = millis();
    energyPollDelay = ENERGY_POLL_MS;
    const char *ids[5] = {ENTITY_GRID_IMPORT, ENTITY_GRID_EXPORT, ENTITY_PV_DAY, ENTITY_PV_POWER, ENTITY_GRID_POWER};
    float v[5];
    bool connErr = false;
    int ok = 0;
    String s, err;
    for (int i = 0; i < 5; i++) {
        v[i] = NAN;
        if (!connErr && fetchState(ids[i], s, err, connErr)) { v[i] = parseNum(s.c_str()); ok++; }
    }
    if (ok < 5) {
        Serial.printf("[Energy] read failed (%d/5): %s\n", ok, err.c_str());
        if (!en.nowStale) { en.nowStale = true; en.dirty = true; }
        return;
    }
    en.impNow = v[0];
    en.expNow = v[1];
    en.pvDayNow = v[2];
    en.pvW = v[3];
    en.gridW = v[4];
    struct tm t;
    if (timeValid(t) && en.yday == t.tm_yday && !isnan(en.pvDayNow) && (isnan(en.pvDayMax) || en.pvDayNow > en.pvDayMax))
        en.pvDayMax = en.pvDayNow;
    en.nowTs = time(nullptr);
    en.nowStale = false;
    en.dirty = true;
    Serial.printf("[Energy] now: import %.2f export %.2f pv %.0f Wh, pv %.0f W, grid %.0f W\n",
                  en.impNow, en.expNow, en.pvDayNow, en.pvW, en.gridW);
}

// Switch screens; reads fresh data for screens 2-4 before they are drawn (caller does drawFull)
static void enterScreen(Screen s)
{
    screen = s;
    Serial.printf("[Screen] %s\n", SCREEN_NAME[s]);
    // Without WiFi yet (it is switched on by the touch) the loop reads the data as soon as it connects
    bool online = WiFi.status() == WL_CONNECTED;
    if (s == SCREEN_TILES || s == SCREEN_COVERS) {
        if (online) pollTiles();
        else { lastTilePoll = millis(); tilePollDelay = 0; }
    } else if (s == SCREEN_ENERGY) {
        if (online) fetchEnergyNow();
        else { lastEnergyPoll = millis(); energyPollDelay = 0; }
    }
}

// ---------- Touch (GT911) ----------
static bool initTouch()
{
    Wire.begin(BOARD_SDA, BOARD_SCL);
    pinMode(TOUCH_INT, OUTPUT);              // wake the controller (may be in sleep state)
    digitalWrite(TOUCH_INT, HIGH);
    delay(20);

    // The reset pin is pulled up in hardware, so the address must be found by scanning
    uint8_t addr = 0;
    Wire.beginTransmission(0x14);
    if (Wire.endTransmission() == 0) addr = 0x14;
    Wire.beginTransmission(0x5D);
    if (Wire.endTransmission() == 0) addr = 0x5D;
    if (!addr) {
        Serial.println("Touch: GT911 not found - touch disabled");
        return false;
    }

    touch.setPins(-1, TOUCH_INT);
    if (!touch.begin(Wire, addr, BOARD_SDA, BOARD_SCL)) {
        Serial.println("Touch: GT911 init failed - touch disabled");
        return false;
    }
    touch.setMaxCoordinates(EPD_WIDTH, EPD_HEIGHT);
    pinMode(TOUCH_INT, INPUT);                // GT911 drives INT on touch (polled with getPoint)
    touch.setSwapXY(true);
    touch.setMirrorXY(false, true);
    Serial.printf("Touch: GT911 at 0x%02X\n", addr);
    return true;
}

// Returns true when a new tap (finger down) was detected; x/y are screen coordinates
static bool pollTouch(int16_t &x, int16_t &y)
{
    if (!touchOk) return false;
    if (millis() - lastTouchPoll < TOUCH_POLL_MS) return false;
    lastTouchPoll = millis();

    bool down = touch.getPoint(&x, &y, 1) > 0;
    bool tap = down && !touchWasDown;        // react once per touch, not while the finger stays
    touchWasDown = down;
    return tap;
}

// One fetch round. Returns true when all entities were read.
static bool fetchHaData()
{
    String err, v;
    bool connErr = false;
    String newLines[3], newWeather;
    int ok = 0;
    const int total = 4;

    // Collect everything first; apply only when the whole set is consistent
    for (int i = 0; i < 3 && !connErr; i++) {
        if (fetchState(ENTITY_LINE[i], v, err, connErr)) { newLines[i] = v; ok++; }
    }
    if (!connErr && fetchState(ENTITY_WEATHER, v, err, connErr)) { newWeather = v; ok++; }

    struct tm t;
    bool haveTime = timeValid(t);

    // Day / date fallback until NTP is synchronised. Format: "13:51  Niedziela, 15 listopada"
    if (!haveTime && !connErr && fetchState(ENTITY_CLOCK, v, err, connErr)) {
        int sp = v.indexOf("  ");
        int comma = v.indexOf(',');
        if (sp > 0) {
            if (comma > sp) {
                setField(F_DAY, v.substring(sp + 2, comma));
                String d = v.substring(comma + 1);
                d.trim();
                setField(F_DATE, d);
            }
        }
    }

    if (ok == total) {
        for (int i = 0; i < 3; i++) setField(F_EV1 + i, newLines[i]);
        setField(F_WEATHER, newWeather);
        dataMs = millis();
        dataTs = haveTime ? time(nullptr) : 0;
        saveCache();
        lastError = "";
        Serial.printf("[HA] ok (RSSI %d dBm, CPU %lu MHz). W: %s | 1: %s | 2: %s | 3: %s\n", WiFi.RSSI(),
                      (unsigned long)getCpuFrequencyMhz(), newWeather.c_str(),
                      newLines[0].c_str(), newLines[1].c_str(), newLines[2].c_str());
        return true;
    }

    lastError = err;
    Serial.printf("[HA] failed (%d/%d): %s\n", ok, total, err.c_str());
    return false;
}

// Age of the displayed data in seconds; -1 = unknown
static long dataAgeSeconds()
{
    if (dataMs) return (long)((millis() - dataMs) / 1000UL);
    struct tm t;
    if (dataTs && timeValid(t)) return (long)(time(nullptr) - dataTs);
    return -1;
}

static bool dataFromAnotherDay()
{
    struct tm now, then;
    if (!dataTs || !timeValid(now)) return false;
    localtime_r(&dataTs, &then);
    return then.tm_yday != now.tm_yday || then.tm_year != now.tm_year;
}

// "13:51" today, "14.11 13:51" otherwise
static String formatDataTime()
{
    if (!dataTs) return "";
    struct tm then, now;
    localtime_r(&dataTs, &then);
    char buf[24];
    if (timeValid(now) && then.tm_yday == now.tm_yday && then.tm_year == now.tm_year)
        snprintf(buf, sizeof(buf), "%02d:%02d", then.tm_hour, then.tm_min);
    else
        snprintf(buf, sizeof(buf), "%02d.%02d %02d:%02d", then.tm_mday, then.tm_mon + 1, then.tm_hour, then.tm_min);
    return buf;
}

// Status line + gray "stale" marking
static void updateStatusAndStaleness()
{
    long age = dataAgeSeconds();
    bool hasData = fields[F_EV1].text.length() || fields[F_WEATHER].text.length();
    bool stale = hasData && (age < 0 || age > STALE_AFTER_S || dataFromAnotherDay());

    for (int i = F_WEATHER; i <= F_EV3; i++) {
        if (i == F_HEADER) continue;
        setGray(i, stale);
    }
    setField(F_HEADER, stale ? "Najbliższe wydarzenia (nieaktualne)" : "Najbliższe wydarzenia");

    String status;
    String dataTime = formatDataTime();
    String dataPart = dataTime.length() ? String("dane ") + dataTime : String("brak danych");

    if (wifiLostSinceMs) {
        status = String("Brak WiFi od ") + formatAge((millis() - wifiLostSinceMs) / 1000UL) + "  ·  " + dataPart;
    } else if (failSinceMs) {
        status = (lastError == "brak połączenia" ? String("Brak HA") : String("HA: ") + lastError) + " od " + formatAge((millis() - failSinceMs) / 1000UL) + "  ·  " + dataPart;
    } else {
        const char *sig = lastRssi >= -60 ? "dobry" : (lastRssi >= -72 ? "średni" : "słaby");
        status = String("Aktualizacja ") + (dataTime.length() ? dataTime : String("OK")) + "  ·  sygnał WiFi " + sig;
    }
    if (sleepImage && !wifiLostSinceMs && !failSinceMs)
        status = String("Uśpiony, naciśnij przycisk  ·  dane ") + (dataTime.length() ? dataTime : String("--:--"));
    if (battPct >= 0 && battPct <= BATT_LOW_PCT) status = String("Słaba bateria!  ·  ") + status;
    setField(F_STATUS, status);
}

static void updateClockFields(const struct tm &t)
{
    char buf[48];
    setField(F_DAY, DNI[t.tm_wday]);
    snprintf(buf, sizeof(buf), "%d %s %d", t.tm_mday, MIES[t.tm_mon], t.tm_year + 1900);
    setField(F_DATE, buf);
}

static void doFetch()
{
    lastFetchAttempt = millis();
    if (fetchHaData()) {
        failCount = 0;
        failSinceMs = 0;
        nextFetchDelay = DATA_INTERVAL_MS;
    } else {
        if (!failSinceMs) failSinceMs = millis();
        if (failCount < 255) failCount++;
        int idx = min((int)failCount - 1, 2);
        nextFetchDelay = RETRY_INTERVALS_MS[idx];
    }
    updateStatusAndStaleness();
}

static void setupWatchdog()
{
#if ESP_IDF_VERSION_MAJOR >= 5
    esp_task_wdt_config_t cfg = {};
    cfg.timeout_ms = WDT_TIMEOUT_S * 1000;
    cfg.idle_core_mask = 0;
    cfg.trigger_panic = true;
    if (esp_task_wdt_reconfigure(&cfg) != ESP_OK) esp_task_wdt_init(&cfg);
#else
    esp_task_wdt_init(WDT_TIMEOUT_S, true);   // re-configures the TWDT if already running
#endif
    esp_task_wdt_add(NULL);                   // watch the loop task
}

// ---------- Deep sleep (battery) ----------
// Seconds to the next DEEP_SLEEP_REFRESH_MIN boundary (full hour, so midnight is included) + a small margin
static uint32_t secondsToNextRefresh()
{
    struct tm t;
    if (!timeValid(t)) return DEEP_SLEEP_REFRESH_MIN * 60;
    uint32_t s = (DEEP_SLEEP_REFRESH_MIN - t.tm_min % DEEP_SLEEP_REFRESH_MIN) * 60 - t.tm_sec + 15;
    return s < 60 ? s + DEEP_SLEEP_REFRESH_MIN * 60 : s;
}

// Remember what screen 1 shows, so a timer wake-up redraws only the fields that changed
static void saveScreenToRtc()
{
    for (int i = 0; i < F_COUNT; i++) {
        strlcpy(rtcText[i], fields[i].text.c_str(), RTC_TEXT_LEN);
        rtcGray[i] = fields[i].gray;
    }
    rtcHaveBssid = haveBssid;
    rtcWifiChannel = wifiChannel;
    memcpy(rtcWifiBssid, wifiBssid, 6);
    rtcLastRssi = lastRssi;
    rtcMagic = RTC_MAGIC;
}

static void goDeepSleep(uint32_t seconds)
{
    Serial.printf("[Power] deep sleep for %lu s\n", (unsigned long)seconds);
    if (wifiOn) wifiStop();
    // GT911 asleep with INT held low (a timer wake-up never started the driver: just keep INT low)
    if (touchStarted) touch.sleep();
    else { pinMode(TOUCH_INT, OUTPUT); digitalWrite(TOUCH_INT, LOW); }
    gpio_hold_en((gpio_num_t)TOUCH_INT);
    gpio_deep_sleep_hold_en();
    epd_poweroff_all();
    rtcAwakeMs += millis() - statSinceMs;
    rtcSleepStartTs = time(nullptr);
    rtc_gpio_pullup_en(WAKE_BUTTON);
    rtc_gpio_pulldown_dis(WAKE_BUTTON);
    esp_sleep_enable_ext1_wakeup(1ULL << WAKE_BUTTON, ESP_EXT1_WAKEUP_ANY_LOW);
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
    esp_deep_sleep_start();
}

// Battery below the cut-off: show "Naładuj baterię" once, then sleep and check again every hour
static bool batteryTooLow()
{
    if (!powerSave || battVolt <= 0) return false;
    return battVolt < (rtcLowBattery ? BATT_RESUME_V : BATT_CUTOFF_V);
}

static void lowBatterySleep()
{
    Serial.printf("[Batt] %.2f V - too low, sleeping\n", battVolt);
    if (!rtcLowBattery && fb) {
        epd_poweron();
        epd_clear();
        memset(fb, 0xFF, EPD_WIDTH * EPD_HEIGHT / 2);
        String l1 = "Naładuj baterię";
        char l2[96];
        snprintf(l2, sizeof(l2), "Wyświetlacz wyłączony, żeby chronić baterię (%.2f V).", battVolt);
        fbTextScaled(&PlSansBold, l1, (EPD_WIDTH - textWidth(&PlSansBold, l1) * 2) / 2, 250, 0, 15, 2);
        fbText(&PlSans, l2, (EPD_WIDTH - textWidth(&PlSans, l2)) / 2, 330, 0, 15);
        Rect_t all = {0, 0, EPD_WIDTH, EPD_HEIGHT};
        fbPush(all);
        epd_poweroff();
        rtcLowBattery = true;
        rtcMagic = 0;                                      // screen 1 must be redrawn in full afterwards
    }
    goDeepSleep(LOW_BATT_CHECK_S);
}

// Timer wake-up from deep sleep: refresh the data, redraw what changed on screen 1, sleep again
static void timerRefresh()
{
    rtcTimerWakes++;
    screen = SCREEN_INFO;
    sleepImage = true;
    touchOk = rtcTouchOk;                                  // only for drawing the navigation icons
    updateBattery();
    if (batteryTooLow()) lowBatterySleep();
    bool wasLow = rtcLowBattery;
    rtcLowBattery = false;

    loadCache();                                           // events, weather and the data time
    for (int i = 0; i < F_COUNT; i++) {
        fields[i].text = rtcText[i];
        fields[i].gray = rtcGray[i];
        fields[i].dirty = false;
    }
    haveBssid = rtcHaveBssid;
    wifiChannel = rtcWifiChannel;
    memcpy(wifiBssid, rtcWifiBssid, 6);
    lastRssi = rtcLastRssi;

    if (waitOnline(10000)) {
        doFetch();
        if (failSinceMs) {                                 // one retry: the first requests after connecting may fail
            delay(1500);
            doFetch();
        }
        reportBattery();
    } else {
        wifiLostSinceMs = millis();
        haveBssid = false;                                 // next time scan for the AP again
        Serial.println("[Power] refresh without WiFi");
    }
    if (wifiOn) wifiStop();

    struct tm t;
    if (timeValid(t)) updateClockFields(t);
    updateStatusAndStaleness();

    time_t now = time(nullptr);
    int changed = 0;
    for (int i = 0; i < F_COUNT; i++) changed += fields[i].dirty;
    Serial.printf("[Power] refresh: %d field(s) changed, battery %.2f V\n", changed, battVolt);
    if (wasLow || now - rtcLastFullTs >= (time_t)FULL_REFRESH_EVERY_S) {
        drawFull();
        rtcLastFullTs = now;
    } else {
        drawDirty();                                       // partial refresh of the changed fields only
    }
    saveScreenToRtc();
    goDeepSleep(secondsToNextRefresh());
}

// ---------- Serial screenshot (development) ----------
// "shot N" + newline over USB serial: switch to screen N (0 = info .. 3 = energy), redraw it and send the
// framebuffer: a line "SHOT 960 540", then 960*540/2 raw bytes (2 px per byte, low nibble = even x,
// 0 = black .. 15 = white). scripts/screenshot.py turns it into PNG files.
static String serialLine;

static int pollSerialCommand()
{
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\n' || c == '\r') {
            String l = serialLine;
            serialLine = "";
            l.trim();
            if (l.startsWith("shot ")) {
                int n = l.substring(5).toInt();
                if (n >= 0 && n < NAV_COUNT) return n;
            } else if (l == "ps 1" || l == "ps 0" || l == "ps auto") {   // force power saving on / off (testing)
                powerSaveOverride = (l == "ps auto") ? -1 : (l == "ps 1");
                Serial.printf("[Power] power saving: %s\n", l.c_str() + 3);
            } else if (l.startsWith("sleep ")) {                        // deep sleep for N s (testing)
                uint32_t n = (uint32_t)l.substring(6).toInt();
                if (n >= 5) {
                    sleepImage = true;
                    updateStatusAndStaleness();
                    drawDirty();
                    saveScreenToRtc();
                    goDeepSleep(n);
                }
            }
        } else if (serialLine.length() < 32) {
            serialLine += c;
        }
    }
    return -1;
}

static void sendScreenshot()
{
    if (!fb) { Serial.println("SHOT ERR"); return; }
    Serial.printf("SHOT %d %d\n", EPD_WIDTH, EPD_HEIGHT);
    const size_t n = EPD_WIDTH * EPD_HEIGHT / 2;
    for (size_t i = 0; i < n; i += 4096) {
        Serial.write(fb + i, min((size_t)4096, n - i));
        esp_task_wdt_reset();
    }
    Serial.flush();
}

// ---------- Arduino lifecycle ----------
void setup()
{
    setCpuFrequencyMhz(CPU_MHZ);
    statSinceMs = millis();             // power statistics cover the boot too
    Serial.begin(115200);
    delay(500);
    Serial.println("\nEPD47 Home Assistant desk display");

    setupWatchdog();
    gpio_hold_dis((gpio_num_t)TOUCH_INT);                  // held low during deep sleep (GT911 asleep)
    gpio_deep_sleep_hold_dis();
    epd_init();

    fb = (uint8_t *)ps_malloc(EPD_WIDTH * EPD_HEIGHT / 2);
    if (fb) memset(fb, 0xFF, EPD_WIDTH * EPD_HEIGHT / 2);
    fbScratch = (uint8_t *)ps_malloc(EPD_WIDTH * EPD_HEIGHT / 2);
    for (int i = 0; i < TILE_MAX; i++) tiles[i].position = -1;
    for (int i = 0; i < COVER_MAX; i++) covers[i].position = -1;
    resetEnergyDay(-1);
    en.impNow = en.expNow = en.pvDayNow = en.pvW = en.gridW = NAN;

    if (!secretsFilled()) {
        setField(F_STATUS, "Uzupełnij secrets.h (WiFi i token HA) i wgraj ponownie");
        drawFull();
        return;
    }

    configTzTime(TZ_INFO, NTP_1, NTP_2);                  // local time zone; the RTC keeps the time in deep sleep

    // Wake-up from deep sleep: count the sleep, then a quick refresh (timer) or the full UI (button)
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    Serial.printf("[Power] reset reason %d, wake cause %d, rtc %s, timer wakes %lu\n", (int)esp_reset_reason(),
                  (int)cause, rtcMagic == RTC_MAGIC ? "ok" : "empty", (unsigned long)rtcTimerWakes);
    bool fromDeepSleep = rtcMagic == RTC_MAGIC || rtcLowBattery;
    if (fromDeepSleep && (cause == ESP_SLEEP_WAKEUP_TIMER || cause == ESP_SLEEP_WAKEUP_EXT1)) {
        time_t now = time(nullptr);
        if (rtcSleepStartTs && now > rtcSleepStartTs) rtcSleepMs += (uint64_t)(now - rtcSleepStartTs) * 1000ULL;
        powerSave = !Serial.isPlugged();
        Serial.printf("[Power] woken by %s\n", cause == ESP_SLEEP_WAKEUP_TIMER ? "timer" : "button");
        if (cause == ESP_SLEEP_WAKEUP_TIMER) timerRefresh();   // does not return
        rtcButtonWakes++;
    } else {
        rtcResetReason = (int)esp_reset_reason();            // 1 power-on, 3 software, 4 panic, 9 brownout ...
        rtcSleepMs = rtcAwakeMs = 0;                         // power-on / reset: start the statistics afresh
        rtcTimerWakes = rtcButtonWakes = 0;
        rtcLowBattery = false;
    }
    if (rtcMagic == RTC_MAGIC) {                              // fast reconnect with the remembered AP
        haveBssid = rtcHaveBssid;
        wifiChannel = rtcWifiChannel;
        memcpy(wifiBssid, rtcWifiBssid, 6);
    }
    powerSave = powerSaveOverride >= 0 ? powerSaveOverride == 1 : !Serial.isPlugged();
    updateBattery();
    if (batteryTooLow()) lowBatterySleep();
    rtcLowBattery = false;

    // Show last known data straight away (grayed out until confirmed fresh)
    loadCache();

    Serial.printf("Connecting to WiFi: %s (CPU %lu MHz)\n", WIFI_SSID, (unsigned long)getCpuFrequencyMhz());
    if (!waitOnline(20000)) {
        Serial.println("WiFi connect failed");
        wifiLostSinceMs = wifiFailMs = millis();
        haveBssid = false;                                 // next attempt scans for the AP again
    }

    struct tm t;
    for (int i = 0; i < 20 && WiFi.status() == WL_CONNECTED && !timeValid(t); i++) delay(250);   // NTP up to ~5 s
    if (timeValid(t)) {
        updateClockFields(t);
        lastMinute = t.tm_min;
        lastFullRefreshHour = t.tm_hour;
    }

    touchOk = initTouch();
    touchStarted = touchOk;
    rtcTouchOk = touchOk;

    doFetch();
    reportBattery();
    drawFull();
    rtcLastFullTs = time(nullptr);
}

void loop()
{
    esp_task_wdt_reset();
    if (!secretsFilled()) { delay(10000); return; }

    unsigned long now = millis();
    bool full = false;

    // WiFi only when needed (always while a PC is connected over USB)
    powerSave = powerSaveOverride >= 0 ? powerSaveOverride == 1 : !Serial.isPlugged();
    bool fetchDue = now - lastFetchAttempt >= nextFetchDelay;
    bool wifiWanted = !powerSave || screen != SCREEN_INFO || fetchDue ||
                      now - lastInteractionMs < ONLINE_AFTER_TOUCH_MS || (wifiUp && energyWorkPending());
    superviseWiFi(wifiWanted);

    struct tm t;
    if (timeValid(t) && t.tm_min != lastMinute) {
        lastMinute = t.tm_min;
        updateClockFields(t);
        updateStatusAndStaleness();          // keeps "od X min" and stale marking current
        if (t.tm_min == FULL_REFRESH_MINUTE && t.tm_hour != lastFullRefreshHour) {
            lastFullRefreshHour = t.tm_hour;
            full = true;
        }
    }

    // Touch
    int16_t tx, ty;
    if (pollTouch(tx, ty)) {
        Serial.printf("[Touch] %d,%d\n", tx, ty);
        lastInteractionMs = now;
        int nav = navAt(tx, ty);
        if (nav >= 0) {
            enterScreen((Screen)nav);        // also the current screen: fresh data + full redraw
            if (nav == SCREEN_INFO) nextFetchDelay = 0;
            full = true;
        } else if (screen == SCREEN_INFO) {
            nextFetchDelay = 0;              // fetch HA data in this loop pass
            full = true;                     // and redraw the whole screen (clears ghosting)
        } else if (screen == SCREEN_TILES) {
            int i = tileAt(tx, ty);
            if (i >= 0) toggleTile(i);
            else tilePollDelay = 0;          // tap outside tiles: refresh states
        } else if (screen == SCREEN_COVERS) {
            int i = coverAt(tx, ty);
            if (i >= 0) {
                Rect_t r = coverRect(i);
                int32_t x0 = r.x + r.width - 3 * COVER_BTN_W;
                if (tx >= x0) coverAction(i, min(2, (int)((tx - x0) / COVER_BTN_W)));   // name area: no action
            } else {
                tilePollDelay = 0;
            }
        } else {
            energyPollDelay = 0;             // energy screen: tap refreshes the values
        }
    }

    // Development: screenshot of a screen on request over USB serial
    int shot = pollSerialCommand();
    if (shot >= 0) {
        lastInteractionMs = millis();
        enterScreen((Screen)shot);
        drawFull();
        sendScreenshot();
        full = false;
    }

    // Touch actions may have just polled HA (lastTilePoll / lastEnergyPoll = millis()); an older `now`
    // would make the unsigned differences below wrap around and poll again at once
    now = millis();

    // Back to the info screen after a while without touch
    unsigned long timeout = (screen == SCREEN_ENERGY) ? ENERGY_TIMEOUT_MS : SCREEN_TIMEOUT_MS;
    if (screen != SCREEN_INFO && now - lastInteractionMs >= timeout) {
        screen = SCREEN_INFO;
        Serial.println("[Screen] timeout -> info");
        full = true;
    }

    // Tile states - only while screen 2 or 3 is shown; skipped while HA is down
    if ((screen == SCREEN_TILES || screen == SCREEN_COVERS) && now - lastTilePoll >= tilePollDelay) {
        if (WiFi.status() == WL_CONNECTED && !failSinceMs) pollTiles();
        else if (wifiOn && !wifiLostSinceMs) { lastTilePoll = now; tilePollDelay = 300; }   // still connecting
        else {
            lastTilePoll = now;
            tilePollDelay = TILE_POLL_MS;
            markTilesStale();
        }
    }

    // Energy: current values only on screen 4, hourly readings in the background
    if (screen == SCREEN_ENERGY && now - lastEnergyPoll >= energyPollDelay) {
        if (WiFi.status() == WL_CONNECTED && !failSinceMs) fetchEnergyNow();
        else if (wifiOn && !wifiLostSinceMs) { lastEnergyPoll = now; energyPollDelay = 300; }  // still connecting
        else {
            lastEnergyPoll = now;
            energyPollDelay = ENERGY_POLL_MS;
            if (!en.nowStale) { en.nowStale = true; en.dirty = true; }
        }
    }
    energyBackground();

    // Battery
    if (now - lastBattRead >= BATT_READ_MS) {
        int before = battPct;
        updateBattery();
        if (batteryTooLow()) lowBatterySleep();
        if ((before <= BATT_LOW_PCT) != (battPct <= BATT_LOW_PCT)) updateStatusAndStaleness();
    }
    // HA data (the battery report rides along, so WiFi is not switched on just for it)
    if (fetchDue) {
        if (WiFi.status() == WL_CONNECTED) {
            doFetch();
            if (millis() - lastBattReport >= BATT_REPORT_MS - 30000UL) reportBattery();   // fetch and report share the 5 min cycle
        } else if (!wifiOn) {
            lastFetchAttempt = now;          // connection attempt failed: back off, just refresh the status
            nextFetchDelay = RETRY_INTERVALS_MS[0];
            updateStatusAndStaleness();
        }                                    // else: still connecting
    } else if (wifiUp && millis() - lastBattReport >= BATT_REPORT_MS) {
        reportBattery();
    }

    if (full) drawFull();
    else drawDirty();

    // Battery: deep sleep after a minute on screen 1 without touch (not while data is being fetched)
    if (powerSave && screen == SCREEN_INFO && millis() - lastInteractionMs >= DEEP_SLEEP_IDLE_MS &&
        !(fetchDue && wifiOn)) {
        sleepImage = true;
        updateStatusAndStaleness();
        drawDirty();
        saveScreenToRtc();
        goDeepSleep(secondsToNextRefresh());
    }
    delay(20);   // short tick (touch is polled every TOUCH_POLL_MS)
}
