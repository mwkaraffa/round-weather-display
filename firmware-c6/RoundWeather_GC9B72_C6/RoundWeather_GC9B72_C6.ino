/*
  Round Weather Display  v2.1  (dashboard layout, built-in fonts)
  Files: RoundWeather_GC9B72.ino + wx_fonts.h (same folder)
  Seeed XIAO ESP32-C6 + DIYUSER 2.1" 360x360 round TFT (GC9B72, SPI)

  Shows: location, date, time, weather icon, temperature, high/low,
         humidity, air quality (US AQI), UV index, wind, pressure.
  Data:  Open-Meteo forecast + air-quality APIs (free, no API key).
  Time:  NTP, using the time zone offset Open-Meteo returns for your location.

  Libraries (Arduino IDE):
    - "GFX Library for Arduino" by moononournation       (Library Manager)
    - "ArduinoJson" by Benoit Blanchon, v7.x             (Library Manager)
    - Arduino_GC9B72 by MaliosDark  -> ZIP from https://github.com/MaliosDark/Arduino_GC9B72
      Sketch > Include Library > Add .ZIP Library

  Board: "XIAO_ESP32C6"  (needs ESP32 Arduino core 3.x)
    The C6 has no PSRAM, so the off-screen frame buffer can't allocate and the
    sketch draws straight to the panel: it works, but you'll see it repaint on
    each update. (On an S3 with PSRAM it's drawn off-screen, flicker-free.)
    Configured for the external U.FL antenna in setup() (GPIO3 low, GPIO14 high).

  Wiring (display pad -> Seeed XIAO ESP32-C6):
    GND -> GND            VCC -> 3V3 (3.3 V ONLY)
    SCL -> D8  / GPIO 19  SDA -> D10 / GPIO 18
    RST -> D1  / GPIO 1   DC  -> D2  / GPIO 2
    CS  -> D3  / GPIO 21  BL  -> D0  / GPIO 0
    Setup button -> D9 / GPIO 20 to GND
    SDO, TE -> not connected
*/

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <Arduino_GFX_Library.h>
#include <Arduino_GC9B72.h>
#include "wx_fonts.h"          // fonts (keep this file in the same folder as the sketch)
#include <WebServer.h>           // built-in (ESP32 core) - setup web portal
#include <DNSServer.h>            // built-in - captive portal redirect
#include <Preferences.h>          // built-in - saves Wi-Fi/location to flash

// ================= USER SETTINGS =================
// Wi-Fi and location are NOT hard-coded. On first boot (or if the saved network
// can't be reached) the display creates its own Wi-Fi network called SETUP_AP_NAME.
// Join it with a phone, open http://192.168.4.1, and enter your Wi-Fi + location.
// Your settings are stored in flash, so you only do this once.
const char* SETUP_AP_NAME = "WeatherSetup";   // the setup network the display broadcasts
const char* SETUP_AP_PASS = "";               // "" = open; or set 8+ chars to password-protect it
const int   SETUP_BTN_PIN = 20;               // external setup button -> GND (D9 on XIAO C6)

// Defaults, used only until you enter your own on the setup page.
const char* DEF_LOCATION  = "Houston";
const float DEF_LAT       = 29.7243;
const float DEF_LON       = -95.4022;

// Live settings, loaded from flash at boot by loadConfig().
String   g_ssid, g_pass, g_locName;
float    g_lat = DEF_LAT, g_lon = DEF_LON;
String   g_scanOpts;                          // cached Wi-Fi scan for the setup page
Preferences prefs;
WebServer   server(80);
DNSServer   dns;
volatile bool g_setupReq = false;             // set by the setup-button interrupt

const bool  IMPERIAL      = true;    // true: °F, mph, inHg   false: °C, km/h, hPa
const bool  CLOCK_24H     = false;
const uint32_t UPDATE_MS  = 10UL * 60UL * 1000UL;   // weather refresh: 10 min
const uint32_t SPI_HZ     = 20000000;                // lower to 10000000 if speckles
// =================================================

#define TFT_SCLK 19   // D8
#define TFT_MOSI 18   // D10
#define TFT_RST   1   // D1
#define TFT_DC    2   // D2
#define TFT_CS   21   // D3 (SS)
#define TFT_BL    0   // D0

Arduino_DataBus *bus = new Arduino_ESP32SPI(TFT_DC, TFT_CS, TFT_SCLK, TFT_MOSI, GFX_NOT_DEFINED);
Arduino_GFX *panel   = new Arduino_GC9B72(bus, TFT_RST, 0, false, 360, 360);
Arduino_Canvas *canvas = nullptr;   // off-screen frame buffer (PSRAM)
Arduino_GFX *g = nullptr;           // what we draw on (canvas or panel)

// Types + prototypes declared up front (the Arduino IDE auto-prototype step
// otherwise places prototypes above these enums and the build fails).
enum Align { AL_LEFT, AL_CENTER, AL_RIGHT };
enum Icon  { IC_NONE, IC_DROP_BLUE, IC_DROP_GREEN, IC_SUN, IC_WIND, IC_GAUGE };
int  drawText(const String &s, int x, int y, const GFXfont *f, uint16_t col, Align a = AL_LEFT);
void drawIcon(Icon ic, int x, int cy);
void valueLine(int cx, int base, int iconCy, Icon ic, const String &main, const GFXfont *fm,
               const String &suf, const GFXfont *fs, uint16_t col, int maxW);

// ---------- colors ----------
static inline uint16_t rgb(int r, int gg, int b) {
  r = constrain(r, 0, 255); gg = constrain(gg, 0, 255); b = constrain(b, 0, 255);
  return ((r & 0xF8) << 8) | ((gg & 0xFC) << 3) | (b >> 3);
}
const uint16_t C_WHITE  = rgb(255, 255, 255);
const uint16_t C_TEXT   = rgb(228, 235, 248);
const uint16_t C_LABEL  = rgb(205, 216, 235);
const uint16_t C_DIM    = rgb(140, 158, 188);
const uint16_t C_EDGE   = rgb(40, 68, 112);
const uint16_t C_YELLOW = rgb(255, 198, 40);
const uint16_t C_GREEN  = rgb(70, 212, 140);
const uint16_t C_BLUE   = rgb(70, 170, 255);
const uint16_t C_TEAL   = rgb(70, 215, 210);
const uint16_t C_RED    = rgb(255, 105, 90);
const uint16_t C_ORANGE = rgb(255, 150, 40);
const uint16_t C_PURPLE = rgb(190, 110, 255);
const uint16_t C_MAROON = rgb(200, 50, 90);

// ---------- weather data ----------
struct Weather {
  bool  ok = false;          // last fetch succeeded
  bool  have = false;        // we have data at all
  float temp = NAN, hi = NAN, lo = NAN;
  int   hum = -1, code = -1;
  bool  day = true;
  float wind = NAN; int windDir = -1;
  float pres = NAN;          // hPa
  float uv = NAN;
  int   aqi = -1;
  long  utcOffset = 0; bool haveOffset = false;
  float fmax[5] = {NAN,NAN,NAN,NAN,NAN};   // 5-day daily high
  float fmin[5] = {NAN,NAN,NAN,NAN,NAN};   // 5-day daily low
  int   fcode[5] = {-1,-1,-1,-1,-1};       // 5-day daily weather code
  int   fdays = 0;                         // how many forecast days we have
} wx;

uint32_t lastFetch = 0;
int lastMinute = -1;
uint32_t lastScreenSwitch = 0;
int      screen = 0;                       // 0 = dashboard, 1 = 5-day forecast
const uint32_t SCREEN_MS = 60UL * 1000UL;  // auto-scroll between screens every 60 s

// ================= background =================
void bgRGB(int y, float &r, float &gg, float &b) {
  // 3-stop vertical gradient: deep navy top -> brighter blue -> near black bottom
  const float s0[3] = {14, 32, 72}, s1[3] = {34, 70, 134}, s2[3] = {4, 10, 26};
  if (y < 120) {
    float t = y / 120.0f;
    r = s0[0] + (s1[0] - s0[0]) * t; gg = s0[1] + (s1[1] - s0[1]) * t; b = s0[2] + (s1[2] - s0[2]) * t;
  } else {
    float t = (y - 120) / 240.0f;
    r = s1[0] + (s2[0] - s1[0]) * t; gg = s1[1] + (s2[1] - s1[1]) * t; b = s1[2] + (s2[2] - s1[2]) * t;
  }
}
uint16_t bgAt(int y) { float r, gg, b; bgRGB(y, r, gg, b); return rgb(r, gg, b); }

uint16_t blendBg(int y, int tr, int tg, int tb, float a) {
  float r, gg, b; bgRGB(y, r, gg, b);
  return rgb(r + (tr - r) * a, gg + (tg - gg) * a, b + (tb - b) * a);
}

void drawBackground() {
  for (int y = 0; y < 360; y++) g->drawFastHLine(0, y, 360, bgAt(y));
  // two soft mountain ridges, fading downward
  for (int x = 0; x < 360; x++) {
    int far  = 132 + 10 * sinf(x * 0.030f + 3.0f) + 6 * sinf(x * 0.071f);
    int near = 152 + 12 * sinf(x * 0.021f + 0.6f) + 7 * sinf(x * 0.057f + 2.0f);
    for (int y = far; y < near; y++) {
      float a = 0.28f * (1 - (y - far) / 60.0f);
      if (a > 0) g->drawPixel(x, y, blendBg(y, 60, 100, 160, a));
    }
    for (int y = near; y < near + 110 && y < 360; y++) {
      float a = 0.55f * (1 - (y - near) / 110.0f);
      g->drawPixel(x, y, blendBg(y, 8, 18, 40, a));
    }
  }
}

// ================= text helpers =================
int advW(const String &s, const GFXfont *f) {
  int w = 0;
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (c < f->first || c > f->last) continue;
    w += f->glyph[c - f->first].xAdvance;
  }
  return w;
}

// draws text with baseline at y; returns x at end of text
int drawText(const String &s, int x, int y, const GFXfont *f, uint16_t col, Align a) {
  int w = advW(s, f);
  if (a == AL_CENTER) x -= w / 2;
  else if (a == AL_RIGHT) x -= w;
  g->setFont(f);
  g->setTextSize(1);
  g->setTextColor(col);
  g->setCursor(x, y);
  g->print(s);
  return x + w;
}

void degree(int x, int y, int r, uint16_t c) {
  g->drawCircle(x, y, r, c);
  g->drawCircle(x, y, r - 1, c);
}

// ================= shape helpers =================
void thickLine(float x0, float y0, float x1, float y1, float t, uint16_t c) {
  float dx = x1 - x0, dy = y1 - y0, len = sqrtf(dx * dx + dy * dy);
  if (len < 0.01f) return;
  float nx = -dy / len * t / 2, ny = dx / len * t / 2;
  g->fillTriangle(x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, c);
  g->fillTriangle(x0 + nx, y0 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny, c);
  g->fillCircle(x0, y0, t / 2, c);
  g->fillCircle(x1, y1, t / 2, c);
}

void drop(int cx, int cy, int r, uint16_t c) {          // water drop, cy = center of round part
  g->fillCircle(cx, cy, r, c);
  g->fillTriangle(cx, cy - r * 2.1f, cx - r * 0.92f, cy - r * 0.4f, cx + r * 0.92f, cy - r * 0.4f, c);
}

void smallSun(int cx, int cy, int r, uint16_t c) {
  g->fillCircle(cx, cy, r, c);
  for (int i = 0; i < 8; i++) {
    float a = i * PI / 4;
    thickLine(cx + cosf(a) * (r + 3), cy + sinf(a) * (r + 3), cx + cosf(a) * (r + 5), cy + sinf(a) * (r + 5), 2, c);
  }
}

void bigSun(int cx, int cy, int r) {
  for (int i = 0; i < 8; i++) {
    float a = i * PI / 4 + PI / 8;
    thickLine(cx + cosf(a) * (r + 7), cy + sinf(a) * (r + 7), cx + cosf(a) * (r + 14), cy + sinf(a) * (r + 14), 4, C_YELLOW);
  }
  g->fillCircle(cx, cy, r, rgb(255, 190, 30));
  g->fillCircle(cx - r * 0.22f, cy - r * 0.22f, r * 0.6f, rgb(255, 214, 90));
}

void moon(int cx, int cy, int r) {
  g->fillCircle(cx, cy, r, rgb(240, 230, 190));
  g->fillCircle(cx + r * 0.5f, cy - r * 0.35f, r * 0.85f, bgAt(cy));
}

// cloud: cx = center, by = bottom, w = width
void cloudShape(int cx, int by, int w, uint16_t c) {
  int h = w * 0.36f;
  g->fillRoundRect(cx - w / 2, by - h, w, h, h / 2, c);
  g->fillCircle(cx - w * 0.20f, by - h * 0.95f, w * 0.20f, c);
  g->fillCircle(cx + w * 0.08f, by - h * 1.25f, w * 0.27f, c);
  g->fillCircle(cx + w * 0.32f, by - h * 0.80f, w * 0.16f, c);
}
void cloud(int cx, int by, int w, uint16_t c, uint16_t shade) {
  cloudShape(cx + 2, by + 3, w, shade);
  cloudShape(cx, by, w, c);
}

// ================= big weather icon =================
void weatherIcon(int cx, int cy, int code, bool day) {
  const uint16_t W = rgb(250, 252, 255), S = rgb(150, 165, 190);
  if (code < 0) { cloud(cx, cy + 30, 80, rgb(120, 130, 150), rgb(70, 80, 100)); return; }

  if (code == 0) {                                   // clear
    day ? bigSun(cx, cy, 24) : moon(cx, cy, 24);
  } else if (code == 1 || code == 2) {               // mostly clear / partly cloudy
    day ? bigSun(cx + 14, cy - 12, 19) : moon(cx + 14, cy - 12, 18);
    cloud(cx - 6, cy + 36, 84, W, S);
  } else if (code == 3) {                            // overcast
    cloud(cx + 16, cy + 18, 64, rgb(170, 182, 200), rgb(110, 120, 140));
    cloud(cx - 8, cy + 36, 84, W, S);
  } else if (code == 45 || code == 48) {             // fog
    cloud(cx, cy + 16, 78, rgb(200, 208, 222), S);
    for (int i = 0; i < 3; i++) thickLine(cx - 34 + i * 6, cy + 26 + i * 8, cx + 30 - i * 4, cy + 26 + i * 8, 4, rgb(170, 182, 200));
  } else if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) {  // drizzle / rain / showers
    cloud(cx, cy + 14, 78, rgb(225, 232, 242), S);
    int len = (code <= 57) ? 7 : 12;
    for (int i = 0; i < 4; i++) {
      int x = cx - 24 + i * 16, y = cy + 24 + (i % 2) * 5;
      thickLine(x, y, x - 4, y + len, 3, C_BLUE);
    }
  } else if ((code >= 71 && code <= 77) || code == 85 || code == 86) {    // snow
    cloud(cx, cy + 14, 78, rgb(225, 232, 242), S);
    for (int i = 0; i < 4; i++) {
      int x = cx - 24 + i * 16, y = cy + 28 + (i % 2) * 9;
      g->fillCircle(x, y, 3, W);
    }
  } else if (code >= 95) {                           // thunderstorm
    cloud(cx, cy + 14, 78, rgb(150, 160, 182), rgb(90, 100, 120));
    g->fillTriangle(cx + 4, cy + 16, cx - 10, cy + 32, cx - 1, cy + 32, C_YELLOW);
    g->fillTriangle(cx - 3, cy + 29, cx + 8, cy + 29, cx - 7, cy + 45, C_YELLOW);
  } else {
    cloud(cx, cy + 30, 80, W, S);
  }
}

String wxText(int code) {
  switch (code) {
    case 0: return "Clear";
    case 1: return "Mostly Clear";
    case 2: return "Partly Cloudy";
    case 3: return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: return "Drizzle";
    case 56: case 57: return "Freezing Drizzle";
    case 61: case 63: return "Rain";
    case 65: return "Heavy Rain";
    case 66: case 67: return "Freezing Rain";
    case 71: case 73: case 75: case 77: return "Snow";
    case 80: case 81: case 82: return "Showers";
    case 85: case 86: return "Snow Showers";
    case 95: case 96: case 99: return "Thunderstorm";
    default: return "";
  }
}

// ================= cards =================
void card(int x, int y, int w, int h) {
  const int rad = 10;
  for (int r = 0; r < h; r++) {           // slightly translucent look: tint the background per row
    int inset = 0;
    if (r < rad)            inset = rad - (int)sqrtf(rad * rad - (rad - r) * (rad - r));
    else if (r >= h - rad)  inset = rad - (int)sqrtf(rad * rad - (r - (h - rad - 1)) * (r - (h - rad - 1)));
    g->drawFastHLine(x + inset, y + r, w - 2 * inset, blendBg(y + r, 50, 90, 150, 0.22f));
  }
  g->drawRoundRect(x, y, w, h, rad, C_EDGE);
}

const int ICON_W = 22;

void drawIcon(Icon ic, int x, int cy) {   // x = left edge, ~18 px wide
  switch (ic) {
    case IC_DROP_BLUE:  drop(x + 9, cy + 3, 7, C_BLUE); break;
    case IC_DROP_GREEN: drop(x + 9, cy + 3, 7, C_GREEN); break;
    case IC_SUN:        smallSun(x + 9, cy, 5, C_YELLOW); break;
    case IC_WIND:
      thickLine(x, cy - 5, x + 13, cy - 5, 2, C_TEAL); g->drawCircle(x + 14, cy - 8, 3, C_TEAL);
      thickLine(x, cy,     x + 18, cy,     2, C_TEAL);
      thickLine(x, cy + 5, x + 10, cy + 5, 2, C_TEAL); g->drawCircle(x + 11, cy + 8, 3, C_TEAL);
      break;
    case IC_GAUGE:
      degree(x + 9, cy, 9, C_TEAL);
      thickLine(x + 9, cy, x + 14, cy - 5, 2, C_WHITE);
      g->fillCircle(x + 9, cy, 2, C_WHITE);
      break;
    default: break;
  }
}

// icon + big value + small suffix, centered on cx
void valueLine(int cx, int base, int iconCy, Icon ic, const String &main, const GFXfont *fm,
               const String &suf, const GFXfont *fs, uint16_t col, int maxW) {
  int wMain = advW(main, fm);
  int wSuf = suf.length() ? advW(suf, fs) + 2 : 0;
  int iw = (ic == IC_NONE) ? 0 : ICON_W;
  if (iw + wMain + wSuf > maxW) iw = 0;          // drop the icon if it won't fit
  int x = cx - (iw + wMain + wSuf) / 2;
  if (iw) { drawIcon(ic, x, iconCy); x += iw; }
  x = drawText(main, x, base, fm, col);
  if (wSuf) drawText(suf, x + 2, base, fs, col);
}

void aqiCategory(int a, String &t, uint16_t &c) {
  if (a < 0)        { t = "";          c = C_DIM; }
  else if (a <= 50) { t = "Good";      c = C_GREEN; }
  else if (a <= 100){ t = "Moderate";  c = C_YELLOW; }
  else if (a <= 150){ t = "Sensitive"; c = C_ORANGE; }
  else if (a <= 200){ t = "Unhealthy"; c = C_RED; }
  else if (a <= 300){ t = "V.Unhealthy"; c = C_PURPLE; }
  else              { t = "Hazardous"; c = C_MAROON; }
}

void uvCategory(float u, String &t, uint16_t &c) {
  if (isnan(u))     { t = "";          c = C_DIM; }
  else if (u < 3)   { t = "Low";       c = C_GREEN; }
  else if (u < 6)   { t = "Moderate";  c = C_YELLOW; }
  else if (u < 8)   { t = "High";      c = C_ORANGE; }
  else if (u < 11)  { t = "Very High"; c = C_RED; }
  else              { t = "Extreme";   c = C_PURPLE; }
}

const char *compass(int deg) {
  static const char *D[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
  if (deg < 0) return "";
  return D[((int)((deg + 22.5f) / 45.0f)) % 8];
}

void arrow(int x, int y, bool up, uint16_t c) {   // x,y = center
  if (up) { thickLine(x, y + 6, x, y - 2, 2, c); g->fillTriangle(x - 5, y - 1, x + 5, y - 1, x, y - 7, c); }
  else    { thickLine(x, y - 6, x, y + 2, 2, c); g->fillTriangle(x - 5, y + 1, x + 5, y + 1, x, y + 7, c); }
}

// ================= main screen =================
void render() {
  drawBackground();

  // --- location ---
  {
    String name = g_locName;
    int w = 14 + advW(name, &WxSansBold9);
    int x = 180 - w / 2;
    g->fillCircle(x + 5, 29, 6, C_WHITE);
    g->fillTriangle(x - 1, 31, x + 11, 31, x + 5, 42, C_WHITE);
    g->fillCircle(x + 5, 29, 2, bgAt(29));
    drawText(name, x + 14, 40, &WxSansBold9, C_WHITE);
  }

  // --- date + time ---
  struct tm t;
  bool haveTime = getLocalTime(&t, 10);
  if (haveTime) {
    static const char *DAYS[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *MON[]  = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    String date = String(DAYS[t.tm_wday]) + ", " + MON[t.tm_mon] + " " + String(t.tm_mday);
    drawText(date, 58, 72, &WxSansBold9, C_TEXT);

    char buf[8];
    if (CLOCK_24H) {
      snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
      drawText(buf, 56, 108, &WxSansBold18, C_WHITE);
    } else {
      int h = t.tm_hour % 12; if (h == 0) h = 12;
      snprintf(buf, sizeof(buf), "%d:%02d", h, t.tm_min);
      int x = drawText(buf, 56, 108, &WxSansBold18, C_WHITE);
      drawText(t.tm_hour < 12 ? "AM" : "PM", x + 4, 108, &WxSansBold9, C_TEXT);
    }
  } else {
    drawText("--:--", 56, 108, &WxSansBold18, C_DIM);
  }

  // --- icon + condition ---
  weatherIcon(242, 80, wx.code, wx.day);
  drawText(wxText(wx.code), 242, 140, &WxSans9, C_TEXT, AL_CENTER);

  // --- temperature ---
  {
    String tv = "--";
    if (!isnan(wx.temp)) {
      tv = (wx.temp > -10 && wx.temp < 100) ? String(wx.temp, 1) : String((int)lroundf(wx.temp));
    }
    int x = drawText(tv, 54, 172, &WxSansBold24, C_WHITE);
    degree(x + 7, 144, 4, C_TEXT);
    drawText(IMPERIAL ? "F" : "C", x + 13, 172, &WxSansBold18, C_TEXT);
  }

  // --- high / low ---
  {
    String hi = isnan(wx.hi) ? "--" : String((int)lroundf(wx.hi));
    String lo = isnan(wx.lo) ? "--" : String((int)lroundf(wx.lo));
    arrow(271, 148, true, C_RED);
    int x = drawText(hi, 280, 154, &WxSansBold9, C_WHITE);
    degree(x + 4, 143, 2, C_WHITE);
    arrow(271, 168, false, C_BLUE);
    x = drawText(lo, 280, 174, &WxSansBold9, C_WHITE);
    degree(x + 4, 163, 2, C_WHITE);
  }

  // --- row 1 cards: humidity / air quality / UV ---
  const int r1y = 182, r1h = 74, cw = 94;
  const int cx1[3] = {33, 133, 233};
  for (int i = 0; i < 3; i++) card(cx1[i], r1y, cw, r1h);

  // humidity
  drawText("Humidity", cx1[0] + cw / 2, r1y + 19, &WxSansBold9, C_LABEL, AL_CENTER);
  valueLine(cx1[0] + cw / 2, r1y + 50, r1y + 37, IC_DROP_BLUE,
            wx.hum < 0 ? "--" : String(wx.hum), &WxSansBold18, "%", &WxSansBold12, C_WHITE, cw - 8);

  // air quality
  {
    String cat; uint16_t col; aqiCategory(wx.aqi, cat, col);
    drawText("Air Quality", cx1[1] + cw / 2, r1y + 19, &WxSansBold9, C_LABEL, AL_CENTER);
    valueLine(cx1[1] + cw / 2, r1y + 50, r1y + 37, IC_DROP_GREEN,
              wx.aqi < 0 ? "--" : String(wx.aqi), &WxSansBold18, "", &WxSans9, C_WHITE, cw - 8);
    drawText(cat, cx1[1] + cw / 2, r1y + 67, &WxSansBold9, col, AL_CENTER);
  }

  // UV
  {
    String cat; uint16_t col; uvCategory(wx.uv, cat, col);
    drawText("UV Index", cx1[2] + cw / 2, r1y + 19, &WxSansBold9, C_LABEL, AL_CENTER);
    valueLine(cx1[2] + cw / 2, r1y + 50, r1y + 37, IC_SUN,
              isnan(wx.uv) ? "--" : String((int)lroundf(wx.uv)), &WxSansBold18, "", &WxSans9,
              isnan(wx.uv) ? C_WHITE : col, cw - 8);
    drawText(cat, cx1[2] + cw / 2, r1y + 67, &WxSansBold9, col, AL_CENTER);
  }

  // --- row 2 cards: wind / pressure ---
  const int r2y = 262, r2h = 58;
  card(70, r2y, 106, r2h);
  card(184, r2y, 106, r2h);

  drawText("Wind", 123, r2y + 17, &WxSansBold9, C_LABEL, AL_CENTER);
  valueLine(123, r2y + 40, r2y + 32, IC_WIND,
            isnan(wx.wind) ? "--" : String((int)lroundf(wx.wind)), &WxSansBold12,
            IMPERIAL ? "mph" : "km/h", &WxSans9, C_WHITE, 100);
  drawText(compass(wx.windDir), 123, r2y + 54, &WxSansBold9, C_DIM, AL_CENTER);

  drawText("Pressure", 237, r2y + 17, &WxSansBold9, C_LABEL, AL_CENTER);
  {
    String pv = "--";
    if (!isnan(wx.pres)) pv = IMPERIAL ? String(wx.pres * 0.02953f, 2) : String((int)lroundf(wx.pres));
    valueLine(237, r2y + 40, r2y + 32, IC_GAUGE, pv, &WxSansBold12, "", &WxSans9, C_WHITE, 100);
  }
  drawText(IMPERIAL ? "inHg" : "hPa", 237, r2y + 54, &WxSansBold9, C_DIM, AL_CENTER);

  // --- status ---
  if (!wx.ok) drawText(wx.have ? "offline" : "no data", 180, 340, &WxSans9, C_DIM, AL_CENTER);

  if (canvas) canvas->flush();
}

// ================= 5-day forecast screen =================
void miniIcon(int code, bool day, int cx, int cy) {
  const uint16_t W = rgb(250, 252, 255), S = rgb(150, 165, 190);
  if (code < 0) { cloud(cx, cy + 7, 28, rgb(120,130,150), rgb(70,80,100)); return; }
  if (code == 0) {
    if (day) smallSun(cx, cy, 7, C_YELLOW); else g->fillCircle(cx, cy, 7, rgb(240,230,190));
  } else if (code == 1 || code == 2) {
    if (day) smallSun(cx + 8, cy - 5, 5, C_YELLOW); else g->fillCircle(cx + 8, cy - 5, 5, rgb(240,230,190));
    cloud(cx - 3, cy + 8, 30, W, S);
  } else if (code == 3 || code == 45 || code == 48) {
    cloud(cx, cy + 7, 30, rgb(185,197,214), S);
  } else if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) {
    cloud(cx, cy + 4, 30, W, S);
    for (int i = 0; i < 3; i++) { int x = cx - 9 + i * 9; thickLine(x, cy + 10, x - 2, cy + 16, 2, C_BLUE); }
  } else if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
    cloud(cx, cy + 4, 30, W, S);
    for (int i = 0; i < 3; i++) g->fillCircle(cx - 9 + i * 9, cy + 13, 2, W);
  } else if (code >= 95) {
    cloud(cx, cy + 4, 30, rgb(150,160,182), rgb(90,100,120));
    g->fillTriangle(cx + 2, cy + 8, cx - 6, cy + 18, cx - 1, cy + 18, C_YELLOW);
  } else {
    cloud(cx, cy + 7, 30, W, S);
  }
}

void renderForecast() {
  drawBackground();
  drawText("5-Day Forecast", 180, 54, &WxSansBold12, C_WHITE, AL_CENTER);

  struct tm t;
  bool haveTime = getLocalTime(&t, 10);
  static const char *DAYS[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};

  int n = wx.fdays; if (n > 5) n = 5;
  if (n == 0) {
    drawText("no forecast", 180, 190, &WxSansBold12, C_DIM, AL_CENTER);
    if (canvas) canvas->flush();
    return;
  }

  const int y0 = 94, dy = 46;
  for (int i = 0; i < n; i++) {
    int ry = y0 + i * dy;
    card(52, ry - 18, 256, 40);

    String dname;
    if (i == 0) dname = "Today";
    else if (haveTime) dname = DAYS[(t.tm_wday + i) % 7];
    else dname = "Day " + String(i + 1);
    drawText(dname, 72, ry + 5, &WxSansBold12, C_TEXT, AL_LEFT);

    miniIcon(wx.fcode[i], true, 168, ry);

    String hi = isnan(wx.fmax[i]) ? "--" : String((int)lroundf(wx.fmax[i]));
    String lo = isnan(wx.fmin[i]) ? "--" : String((int)lroundf(wx.fmin[i]));
    int x = drawText(hi, 236, ry + 5, &WxSansBold12, C_WHITE, AL_LEFT);
    degree(x + 3, ry - 4, 2, C_WHITE);
    x = drawText(lo, 284, ry + 5, &WxSansBold12, C_DIM, AL_LEFT);
    degree(x + 3, ry - 4, 2, C_DIM);
  }
  if (canvas) canvas->flush();
}

// ================= data fetching =================
bool getJson(const String &url, JsonDocument &doc) {
  WiFiClientSecure client;
  client.setInsecure();              // public weather data; skip certificate check
  HTTPClient http;
  http.setTimeout(10000);
  if (!http.begin(client, url)) { Serial.println("http.begin failed"); return false; }
  int code = http.GET();
  if (code != 200) {
    Serial.printf("HTTP %d for %s\n", code, url.c_str());
    http.end();
    return false;
  }
  String body = http.getString();
  http.end();
  DeserializationError err = deserializeJson(doc, body);
  if (err) Serial.printf("JSON error: %s\n", err.c_str());
  return !err;
}

bool fetchWeather() {
  if (WiFi.status() != WL_CONNECTED) return false;
  Serial.printf("free heap before fetch: %u\n", ESP.getFreeHeap());
  String ll = "latitude=" + String(g_lat, 4) + "&longitude=" + String(g_lon, 4);

  // forecast
  String url = "https://api.open-meteo.com/v1/forecast?" + ll +
               "&current=temperature_2m,relative_humidity_2m,weather_code,is_day,"
               "wind_speed_10m,wind_direction_10m,pressure_msl,uv_index"
               "&daily=temperature_2m_max,temperature_2m_min,weather_code&forecast_days=5&timezone=auto";
  if (IMPERIAL) url += "&temperature_unit=fahrenheit&wind_speed_unit=mph";

  JsonDocument doc;
  if (!getJson(url, doc)) return false;
  JsonObject cur = doc["current"];
  wx.temp    = cur["temperature_2m"] | NAN;
  wx.hum     = cur["relative_humidity_2m"] | -1;
  wx.code    = cur["weather_code"] | -1;
  wx.day     = (cur["is_day"] | 1) == 1;
  wx.wind    = cur["wind_speed_10m"] | NAN;
  wx.windDir = cur["wind_direction_10m"] | -1;
  wx.pres    = cur["pressure_msl"] | NAN;
  wx.uv      = cur["uv_index"] | NAN;
  wx.hi      = doc["daily"]["temperature_2m_max"][0] | NAN;
  wx.lo      = doc["daily"]["temperature_2m_min"][0] | NAN;

  JsonArray dmax = doc["daily"]["temperature_2m_max"].as<JsonArray>();
  JsonArray dmin = doc["daily"]["temperature_2m_min"].as<JsonArray>();
  JsonArray dcod = doc["daily"]["weather_code"].as<JsonArray>();
  int nd = dmax.size(); if (nd > 5) nd = 5;
  for (int i = 0; i < nd; i++) {
    wx.fmax[i]  = dmax[i] | NAN;
    wx.fmin[i]  = dmin[i] | NAN;
    wx.fcode[i] = dcod[i] | -1;
  }
  wx.fdays = nd;

  long off = doc["utc_offset_seconds"] | 0L;
  if (!wx.haveOffset || off != wx.utcOffset) {   // (re)start NTP with local offset (handles DST)
    wx.utcOffset = off; wx.haveOffset = true;
    configTime(off, 0, "pool.ntp.org", "time.nist.gov");
  }

  // air quality (separate API; failure here doesn't fail the whole update)
  JsonDocument aq;
  if (getJson("https://air-quality-api.open-meteo.com/v1/air-quality?" + ll + "&current=us_aqi", aq)) {
    float a = aq["current"]["us_aqi"] | -1.0f;
    wx.aqi = (a < 0) ? -1 : (int)lroundf(a);
  }

  Serial.printf("T %.1f  H %d%%  code %d  wind %.0f@%d  p %.0f  uv %.1f  aqi %d\n",
                wx.temp, wx.hum, wx.code, wx.wind, wx.windDir, wx.pres, wx.uv, wx.aqi);
  wx.have = true;
  return true;
}

bool connectWiFi() {
  if (g_ssid.length() == 0) return false;
  WiFi.mode(WIFI_STA);
  WiFi.begin(g_ssid.c_str(), g_pass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) delay(250);
  bool ok = WiFi.status() == WL_CONNECTED;
  Serial.println(ok ? "WiFi OK" : "WiFi failed");
  return ok;
}

// ================= config storage + setup portal =================
String htmlEscape(const String &in) {
  String o;
  for (unsigned i = 0; i < in.length(); i++) {
    char c = in[i];
    if      (c == '"') o += "&quot;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '&') o += "&amp;";
    else o += c;
  }
  return o;
}

void loadConfig() {
  prefs.begin("wxcfg", true);               // read-only
  g_ssid    = prefs.getString("ssid", "");
  g_pass    = prefs.getString("pass", "");
  g_locName = prefs.getString("loc", DEF_LOCATION);
  g_lat     = prefs.getFloat("lat", DEF_LAT);
  g_lon     = prefs.getFloat("lon", DEF_LON);
  prefs.end();
}

String buildConfigPage() {
  String p;
  p += F("<!DOCTYPE html><html><head><meta name=viewport content=\"width=device-width,initial-scale=1\">");
  p += F("<title>Weather Display Setup</title><style>");
  p += F("body{font-family:system-ui,Arial,sans-serif;background:#0b1020;color:#e8eef8;margin:0;padding:18px}");
  p += F(".c{max-width:420px;margin:auto;background:#16203a;border:1px solid #2a4470;border-radius:14px;padding:20px}");
  p += F("h1{font-size:20px;margin:0 0 4px}.s{color:#9fb0cc;font-size:13px;margin:0 0 14px}");
  p += F("label{display:block;font-size:13px;margin:12px 0 4px}");
  p += F("input{width:100%;box-sizing:border-box;padding:10px;border-radius:8px;border:1px solid #2a4470;background:#0b1020;color:#e8eef8;font-size:15px}");
  p += F("button{width:100%;margin-top:18px;padding:12px;border:0;border-radius:8px;background:#3a7bd5;color:#fff;font-size:16px;font-weight:600}");
  p += F("small{color:#7f90ac;display:block;margin-top:12px}</style></head><body><div class=c>");
  p += F("<h1>Weather Display</h1><div class=s>Enter your Wi-Fi and location. Stored on the device.</div>");
  p += F("<form method=POST action=/save>");
  p += F("<label>Wi-Fi network</label><input name=ssid list=nets autocomplete=off value=\"");
  p += htmlEscape(g_ssid);
  p += F("\"><datalist id=nets>");
  p += g_scanOpts;
  p += F("</datalist>");
  p += F("<label>Wi-Fi password</label><input name=pass type=password placeholder=\"(leave blank to keep current)\">");
  p += F("<label>Location name</label><input name=loc value=\"");
  p += htmlEscape(g_locName);
  p += F("\"><label>Latitude</label><input name=lat value=\"");
  p += String(g_lat, 4);
  p += F("\"><label>Longitude</label><input name=lon value=\"");
  p += String(g_lon, 4);
  p += F("\"><button type=submit>Save &amp; Restart</button></form>");
  p += F("<small>Lat/long: right-click your spot in Google Maps to copy them.</small>");
  p += F("</div></body></html>");
  return p;
}

void handleRoot() { server.send(200, "text/html", buildConfigPage()); }

void handleSave() {
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");
  String loc  = server.arg("loc");
  String lat  = server.arg("lat");
  String lon  = server.arg("lon");
  prefs.begin("wxcfg", false);
  if (ssid.length()) prefs.putString("ssid", ssid);
  if (pass.length()) prefs.putString("pass", pass);   // blank = keep current password
  if (loc.length())  prefs.putString("loc", loc);
  if (lat.length())  prefs.putFloat("lat", lat.toFloat());
  if (lon.length())  prefs.putFloat("lon", lon.toFloat());
  prefs.end();
  server.send(200, "text/html",
    F("<!DOCTYPE html><meta name=viewport content=\"width=device-width,initial-scale=1\">"
      "<body style='font-family:system-ui;background:#0b1020;color:#e8eef8;text-align:center;padding:48px'>"
      "<h2>Saved</h2><p>The display is restarting and will connect to your network.</p></body>"));
  delay(900);
  ESP.restart();
}

void portalScreen() {
  drawBackground();
  drawText("Wi-Fi Setup", 180, 92, &WxSansBold18, C_WHITE, AL_CENTER);
  drawText("1. Join this Wi-Fi network:", 180, 138, &WxSans9, C_LABEL, AL_CENTER);
  drawText(SETUP_AP_NAME, 180, 166, &WxSansBold12, C_YELLOW, AL_CENTER);
  drawText("2. Open in a browser:", 180, 210, &WxSans9, C_LABEL, AL_CENTER);
  drawText("192.168.4.1", 180, 238, &WxSansBold12, C_TEAL, AL_CENTER);
  if (canvas) canvas->flush();
}

void startConfigPortal() {
  WiFi.mode(WIFI_AP_STA);                    // AP_STA lets us scan while hosting the AP
  WiFi.softAP(SETUP_AP_NAME, strlen(SETUP_AP_PASS) ? SETUP_AP_PASS : NULL);
  delay(300);
  IPAddress ip = WiFi.softAPIP();            // 192.168.4.1
  Serial.printf("Setup AP \"%s\"  ->  http://%s\n", SETUP_AP_NAME, ip.toString().c_str());
  int n = WiFi.scanNetworks();               // cache nearby networks for the page
  g_scanOpts = "";
  for (int i = 0; i < n && i < 20; i++) g_scanOpts += "<option value=\"" + htmlEscape(WiFi.SSID(i)) + "\">";
  dns.start(53, "*", ip);                    // captive portal: any hostname -> us
  server.on("/", handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.onNotFound(handleRoot);             // any other URL shows the form
  server.begin();
  portalScreen();
  while (true) { dns.processNextRequest(); server.handleClient(); delay(5); }  // until Save -> restart
}

// Interrupt: a quick tap of the external setup button requests Wi-Fi setup.
void IRAM_ATTR onSetupBtn() { g_setupReq = true; }

void enteringSetupScreen() {
  drawBackground();
  drawText("Entering setup...", 180, 185, &WxSansBold12, C_WHITE, AL_CENTER);
  if (canvas) canvas->flush();
}

void splash(const char *msg) {
  drawBackground();
  drawText(msg, 180, 185, &WxSansBold12, C_TEXT, AL_CENTER);
  if (canvas) canvas->flush();
}

// ================= setup / loop =================
void setup() {
  Serial.begin(115200);
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);

  // XIAO ESP32-C6 external U.FL antenna: GPIO3 LOW powers the RF switch,
  // GPIO14 HIGH routes to the external connector. Set this BEFORE Wi-Fi starts.
  // (For the onboard ceramic antenna instead, set GPIO14 LOW or remove these.)
  pinMode(3, OUTPUT);  digitalWrite(3, LOW);    // power the RF switch
  pinMode(14, OUTPUT); digitalWrite(14, HIGH);  // select external antenna

  // The 253 KB frame buffer only fits in PSRAM. The XIAO C6 has none, so using
  // internal RAM for it would starve the HTTPS/TLS weather fetch (layout shows,
  // but every value reads "--"). With no PSRAM, draw directly to the panel.
  if (psramFound()) {
    canvas = new Arduino_Canvas(360, 360, panel);
    if (canvas->begin(SPI_HZ)) {
      g = canvas;
      Serial.println("Using PSRAM frame buffer");
    } else {
      delete canvas; canvas = nullptr;
      panel->begin(SPI_HZ);
      g = panel;
      Serial.println("Canvas alloc failed - drawing direct");
    }
  } else {
    panel->begin(SPI_HZ);
    g = panel;
    Serial.println("No PSRAM - drawing direct (frees RAM for HTTPS)");
  }
  g->setTextWrap(false);

  loadConfig();
  // On the XIAO C6, GPIO0 drives the backlight (not a BOOT button), so it is NOT
  // read here. Reading GPIO0 as a button was forcing the setup portal every boot.
  pinMode(SETUP_BTN_PIN, INPUT_PULLUP);     // external setup button (D9 / GPIO20) -> GND
  attachInterrupt(digitalPinToInterrupt(SETUP_BTN_PIN), onSetupBtn, FALLING);  // quick tap -> setup
  delay(50);
  if (g_ssid.length() == 0 || digitalRead(SETUP_BTN_PIN) == LOW)
    startConfigPortal();                    // no network saved, or setup button held -> portal (restarts)

  splash(("Connecting to " + g_ssid).c_str());  // shows the saved SSID
  if (!connectWiFi()) startConfigPortal();  // saved network unreachable -> portal (restarts)
  wx.ok = fetchWeather();
  lastFetch = millis();
  delay(1500);                     // give NTP a moment so the clock shows on first draw
  render();
  lastScreenSwitch = millis();
}

void loop() {
  bool redraw = false;

  // Quick tap of the external setup button re-enters Wi-Fi setup.
  if (g_setupReq) { enteringSetupScreen(); startConfigPortal(); }

  if (millis() - lastFetch >= UPDATE_MS) {
    if (WiFi.status() != WL_CONNECTED) connectWiFi();
    wx.ok = fetchWeather();
    lastFetch = millis();
    redraw = true;
  }

  struct tm t;
  if (getLocalTime(&t, 10) && t.tm_min != lastMinute) {
    lastMinute = t.tm_min;
    redraw = true;
  }

  if (millis() - lastScreenSwitch >= SCREEN_MS) {   // auto-scroll between screens every 60 s
    screen ^= 1;
    lastScreenSwitch = millis();
    redraw = true;
  }

  if (redraw) { if (screen == 0) render(); else renderForecast(); }
  delay(200);
}
