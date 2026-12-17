#include <Arduino.h>
#include <Preferences.h>
#include <PxMatrix.h>
#include "config.h"
#include "display.h"
#include "sensors.h"
#include "settings.h"
#include "logos.h"
#include "logo_storage.h"
#include "logger.h"
#include "i18n.h"
#include "fonts/Font4x7Fixed.h"
#include "wifi_icon.h"
#include "wifi_manager.h"
#include "plugins.h"
#include <time.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/TomThumb.h>

// ── Hardware ──

static uint8_t display_draw_time = 30;
static uint8_t displayBrightness = 128;
static bool debugSplashEnabled = false;
static bool refreshPaused = false;
static hw_timer_t *timer = NULL;
static SemaphoreHandle_t displaySem;

static PxMATRIX display(MATRIX_WIDTH, MATRIX_HEIGHT, P_LAT, P_OE, P_A, P_B, P_C, P_D, P_E);

static void IRAM_ATTR displayISR() {
  if (refreshPaused) return;
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(displaySem, &woken);
  if (woken) portYIELD_FROM_ISR();
}

static void displayTask(void *param) {
  for (;;) {
    if (xSemaphoreTake(displaySem, portMAX_DELAY)) {
      display.display(display_draw_time);
    }
  }
}

// ── Colors ──

static const uint16_t COLOR_WHITE  = 0xFFFF;
static const uint16_t COLOR_CYAN   = 0x07FF;
static const uint16_t COLOR_BLUE   = 0x1CDF;
static const uint16_t COLOR_GREEN  = 0x07E0;
static const uint16_t COLOR_YELLOW = 0xFFE0;
static const uint16_t COLOR_ORANGE = 0xFBE0;
static const uint16_t COLOR_RED    = 0xF800;
static const uint16_t COLOR_GRAY   = 0x6B4D;

static uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return display.color565(r, g, b);
}

// ── Data cycling state ──

static SensorData sensorCache = {};
static bool hasData = false;
static unsigned long lastScreenChange = 0;
static int currentScreen = 0;
// Durée d'affichage de chaque écran : réglable dans l'UI web, persistée en
// NVS — voir settingsGetRotationSec() (défaut SCREEN_ROTATION_DEFAULT).

// When a transient splash (WiFi connected / lost / reconnected) is drawn,
// suppress the rotating-data displayUpdate() for a short window so the
// splash stays readable before the rotation resumes naturally.
static unsigned long suppressUpdateUntil = 0;

// Screen IDs
enum Screen { SCR_PM1, SCR_PM25, SCR_PM10, SCR_CO2, SCR_TEMP, SCR_HUMI, SCR_COV, SCR_HCHO,
              SCR_CLOCK, SCR_WEATHER, SCR_CRYPTO,
              SCR_PM_ERR, SCR_CO2_ERR,
              SCR_LOGO_MA, SCR_LOGO_AC, SCR_LOGO_AS,
#ifdef BUILD_LAIRETMOI
              SCR_LOGO_LAM,
#endif
              SCR_CONFIG_WIFI,
              SCR_COUNT };

// ── Helpers ──

static void drawImage(int x, int y, int h, int w, const uint16_t image[]) {
  int counter = 0;
  for (int yy = 0; yy < h; yy++)
    for (int xx = 0; xx < w; xx++)
      display.drawPixel(xx + x, yy + y, image[counter++]);
}

// Like drawImage but treats 0x0000 pixels as transparent (skip the draw).
// Lets the WiFi icon overlay text or coexist with other drawing without
// erasing the underlying pixels.
static void drawImageTransparent(int x, int y, int h, int w, const uint16_t image[]) {
  int counter = 0;
  for (int yy = 0; yy < h; yy++)
    for (int xx = 0; xx < w; xx++) {
      uint16_t px = image[counter++];
      if (px) display.drawPixel(xx + x, yy + y, px);
    }
}

static int wifiFrameIdx = 0;
static const int WIFI_ICON_X = 47;
static const int WIFI_ICON_Y = 15;

static void drawWifiIcon(int frame) {
  display.fillRect(WIFI_ICON_X, WIFI_ICON_Y, WIFI_ICON_W, WIFI_ICON_H, 0);
  drawImageTransparent(WIFI_ICON_X, WIFI_ICON_Y, WIFI_ICON_H, WIFI_ICON_W,
                       wifiFrames[frame % WIFI_ICON_FRAMES]);
}

// ── Tiny network-status badge for measurement screens ──
// 8-wide monochrome icons, one byte per row, MSB = leftmost pixel.

// Upward WiFi, compressed to 6 rows so every strata is one row apart in the
// center column (lit / empty / lit / empty / lit / lit), instead of two empty
// rows separating the apexes. Each arc is still drawn as a 1-pixel-thick
// diagonal outline so the curve reads as a curve, not a chunky bar.
//   y0: ..####..   outer apex
//   y1: .#....#.   outer arc descending diagonally
//   y2: ...##...   middle apex (directly under the outer arc)
//   y3: ..#..#..   middle arc descending diagonally
//   y4: ...##...   2×2 square at the base, row 1
//   y5: ...##...   square row 2
static const uint8_t iconNetOK[6]      = { 0x3C, 0x42, 0x18, 0x24, 0x18, 0x18 };

// Up-arrow only (uplink — data going to OUR server). Half of the original
// two-arrow icon. Allows independent coloring of each arrow.
//   ........   .#......   ###.....   .#......   .#......   .#......   ........
static const uint8_t iconArrowUp[7]    = { 0x00, 0x40, 0xE0, 0x40, 0x40, 0x40, 0x00 };

// Down-arrow only (downlink — general internet reachability).
//   ........   .....#..   .....#..   .....#..   ....###.   .....#..   ........
static const uint8_t iconArrowDown[7]  = { 0x00, 0x04, 0x04, 0x04, 0x0E, 0x04, 0x00 };

static NetStatus netStatus = NET_OFFLINE;

void displaySetNetStatus(NetStatus s) {
  netStatus = s;
}

static void drawMonoIcon(int x, int y, int w, int h, const uint8_t* bitmap, uint16_t color) {
  for (int row = 0; row < h; row++) {
    uint8_t b = bitmap[row];
    for (int col = 0; col < w; col++) {
      if (b & (0x80 >> col)) display.drawPixel(x + col, y + row, color);
    }
  }
}

static void drawNetStatusBadge() {
  const int x = 55, y = 0;
  switch (netStatus) {
    case NET_OFFLINE:
      // No badge — keep the corner clean when we have no network at all.
      break;
    case NET_OK:
      drawMonoIcon(x, y, 8, 6, iconNetOK, COLOR_BLUE);
      break;
    case NET_NO_INTERNET:
      // Both arrows red: nothing flows in either direction.
      drawMonoIcon(x, y, 8, 7, iconArrowUp,   COLOR_RED);
      drawMonoIcon(x, y, 8, 7, iconArrowDown, COLOR_RED);
      break;
    case NET_NO_SERVER:
      // Up red (uploads to our server fail) + down green (general internet
      // works) — tells the user at a glance "it's our server, not your wifi".
      drawMonoIcon(x, y, 8, 7, iconArrowUp,   COLOR_RED);
      drawMonoIcon(x, y, 8, 7, iconArrowDown, COLOR_GREEN);
      break;
  }
}

static void drawCentreString(const String& buf, int y, int offset = 0) {
  int16_t x1, y1;
  uint16_t w, h;
  display.getTextBounds(buf, 0, y, &x1, &y1, &w, &h);
  display.setCursor(((MATRIX_WIDTH - offset) - w) / 2, y);
  display.print(buf);
}

static String truncSSID(const char* ssid, int maxChars = 10) {
  String s(ssid);
  if (s.length() > maxChars) s = s.substring(0, maxChars - 1) + ".";
  return s;
}

// ── Color interpolation for pollution levels ──

// PM: 4 levels
static uint16_t colorPM(float val, float s1, float s2, float s3) {
  if (val < s1) return COLOR_GREEN;
  if (val < s2) return COLOR_YELLOW;
  if (val < s3) return COLOR_ORANGE;
  return COLOR_RED;
}

// Level labels are UPPERCASE on purpose: the default GFX font's lowercase
// descenders (g, y, p, q, j) drop below the baseline and clip off the bottom
// of the matrix on the lower text rows (e.g. the 'y' in "Moyen", 'g' in
// "Degrade"). Uppercase has no descenders, so nothing overflows.
static const char* msgPM(float val, float s1, float s2, float s3) {
  if (val < s1) return TR().lvl_good;
  if (val < s2) return TR().lvl_medium;
  if (val < s3) return TR().lvl_degraded;
  return TR().lvl_bad;
}

// CO2: 3 levels (thresholds from settings)
static uint16_t colorCO2(int val) {
  const ThresholdsCO2& th = settingsGetThresholdsCO2();
  if (val < th.good) return COLOR_GREEN;
  if (val < th.bad)  return COLOR_YELLOW;
  return COLOR_RED;
}

static const char* msgCO2(int val) {
  const ThresholdsCO2& th = settingsGetThresholdsCO2();
  if (val < th.good) return TR().lvl_good;
  // "Aérer" on both elevated levels — only the color escalates (yellow → red).
  return TR().co2_ventilate;
}

// Temperature: comfort zone
static uint16_t colorTemp(float val) {
  if (val < 19) return rgb565(0, 0, 255);
  if (val < 28) return COLOR_GREEN;
  return COLOR_RED;
}

static const char* msgTemp(float val) {
  if (val < 19) return TR().temp_cold;
  if (val < 28) return TR().temp_ok;
  return TR().temp_hot;
}

// Humidity: comfort zone
static uint16_t colorHumi(float val) {
  if (val < 40) return COLOR_RED;
  if (val < 60) return COLOR_GREEN;
  return COLOR_RED;
}

static const char* msgHumi(float val) {
  if (val < 40) return TR().humi_dry;
  if (val < 60) return TR().humi_ideal;
  return TR().humi_wet;
}

// COV (TVOC): based on CCS811 ranges
static uint16_t colorCOV(int val) {
  if (val < 220)  return COLOR_GREEN;
  if (val < 660)  return COLOR_YELLOW;
  if (val < 2200) return COLOR_ORANGE;
  return COLOR_RED;
}

static const char* msgCOV(int val) {
  if (val < 220)  return TR().lvl_good;
  if (val < 660)  return TR().lvl_medium;
  if (val < 2200) return TR().lvl_degraded;
  return TR().lvl_bad;
}

static uint16_t colorHCHO(float val) {
  if (val < 10)  return COLOR_GREEN;
  if (val < 30)  return COLOR_YELLOW;
  if (val < 100) return COLOR_ORANGE;
  return COLOR_RED;
}

static const char* msgHCHO(float val) {
  if (val < 10)  return TR().lvl_good;
  if (val < 30)  return TR().lvl_medium;
  if (val < 100) return TR().lvl_degraded;
  return TR().lvl_bad;
}

// ── Generic measurement screen ──
// Layout:
//   Row 0:  Label (cyan)  +  unit (gray, small)
//   Row 9:  Value (white, large)  +  color square (14x14)
//   Row 25: Status message (colored)

// Unit IDs for special character rendering
enum UnitType { UNIT_UGM3, UNIT_PPM, UNIT_PPB, UNIT_DEGC, UNIT_PERCENT };

static void drawUnit(UnitType unit) {
  display.setFont(&Font4x7Fixed);
  display.setTextColor(COLOR_GRAY);
  switch (unit) {
    case UNIT_UGM3:
      display.write(181);   // µ  (police etroite)
      display.print("g/");  // g/ (police etroite)
      // Le 'm' est dessine avec la police INTEGREE 5x7 : c'est le meme 'm'
      // minuscule propre que celui de "ppm"/"ppb". Le 'm' de la police etroite
      // (4 px) est un bloc plein illisible, et on ne peut pas l'elargir sans
      // decaler tous les offsets de glyphes suivants. La police integree utilise
      // une origine coin-haut-gauche (≠ baseline de la police GFX), donc on la
      // pose a y=0 pour que le corps du 'm' (lignes 2-6) tombe pile sur les
      // memes lignes que le µ et le g etroits. Cout : +1 px de large.
      {
        int xm = display.getCursorX();
        display.setFont(NULL);
        display.setCursor(xm, 0);
        display.print("m");
        int xc = display.getCursorX();
        display.setFont(&Font4x7Fixed);
        display.setCursor(xc, 7);  // retour a la baseline pour le ³
      }
      display.write(179);   // ³
      break;
    case UNIT_PPM:
      display.setFont(NULL);
      display.print("ppm");
      break;
    case UNIT_PPB:
      display.setFont(NULL);
      display.print("ppb");
      break;
    case UNIT_DEGC:
      display.write(176);  // °
      display.print("C");
      break;
    case UNIT_PERCENT:
      display.print("%");
      break;
  }
  display.setFont(NULL);
}

static void drawMeasurementScreen(const char* label, UnitType unit,
                                   const String& value, uint16_t levelColor,
                                   const char* statusMsg, bool co2Label = false) {
  display.clearDisplay();

  // Label (top-left, cyan)
  display.setFont(NULL);
  display.setTextSize(1);
  display.setTextColor(COLOR_CYAN);
  display.setCursor(1, 0);
  if (co2Label) {
    display.print("CO");
    display.write(250);  // subscript 2
  } else {
    display.print(label);
  }

  // Unit: drawUnit() will switchFont(NULL → Font4x7Fixed) which auto-shifts
  // cursor.y by +6 (Adafruit_GFX::setFont). y=1 here → baseline ends up at 7,
  // putting tall glyphs (h=7, yo=-7) at rows 0-6, top-aligned with the label.
  display.setCursor(display.getCursorX() + 2, 1);
  drawUnit(unit);

  // Color indicator square (top-right)
  display.fillRect(50, 9, 14, 14, levelColor);

  // Value (large, centered in left 50px)
  display.setFont(NULL);
  display.setTextSize(2);
  display.setTextColor(COLOR_WHITE);
  drawCentreString(value, 9, 14);

  // Status message (bottom, colored, centered)
  display.setFont(NULL);
  display.setTextSize(1);
  display.setTextColor(levelColor);
  drawCentreString(String(statusMsg), 25);

  // Connectivity badge top-right (above the color square)
  drawNetStatusBadge();
}

// ── Warning triangle (used by error screens) ──
// 14x14 orange filled triangle with a centered "!". Drawn at (x,y).
// Sits exactly where the measurement screens put their color square,
// so error screens reuse the same visual rhythm.
static void drawWarningIcon(int x, int y) {
  // Triangle plein orange (pointe en haut, base en bas)
  display.fillTriangle(
    x + 7,  y,        // sommet (haut centre)
    x,      y + 13,   // bas gauche
    x + 13, y + 13,   // bas droit
    COLOR_ORANGE);
  // "!" blanc au centre — barre 2px de large
  display.fillRect(x + 6, y + 4, 2, 5, COLOR_WHITE);
  // Point du "!"
  display.fillRect(x + 6, y + 10, 2, 2, COLOR_WHITE);
}

// ── Generic error screen ──
// Same layout grammar as drawMeasurementScreen:
//   - top-left "Capteur" (cyan)        ← in place of the metric label
//   - centered sensor name (white, x2) ← in place of the value
//   - 14x14 warning triangle           ← in place of the color square
//   - bottom "Erreur" (red)            ← in place of the status message
//   - top-right network badge          ← unchanged
static void drawErrorScreen(const String& sensorName) {
  display.clearDisplay();

  display.setFont(NULL);
  display.setTextSize(1);
  display.setTextColor(COLOR_CYAN);
  display.setCursor(1, 0);
  display.print(TR().scr_sensor);

  // Triangle d'attention à la place du carré couleur (mêmes coordonnées)
  drawWarningIcon(50, 9);

  // Nom du capteur en grand, centré sur la zone gauche (laisse 14px pour le triangle)
  display.setFont(NULL);
  display.setTextSize(2);
  display.setTextColor(COLOR_WHITE);
  drawCentreString(sensorName, 9, 14);

  // "Erreur" en rouge tout en bas, centré
  display.setTextSize(1);
  display.setTextColor(COLOR_RED);
  drawCentreString(String(TR().scr_error), 25);

  drawNetStatusBadge();
}

// ── Draw individual data screens ──

// Forward declarations
static void displayShowLogoAirCarto();
static void displayShowLogoAtmoSud();
#ifdef BUILD_LAIRETMOI
static void displayShowLogoLairEtMoi();
#endif

static void drawScreenPM1() {
  uint16_t c = colorPM(sensorCache.pm1, 10, 20, 50);
  drawMeasurementScreen("PM1", UNIT_UGM3, String(sensorCache.pm1, 0), c,
                         msgPM(sensorCache.pm1, 10, 20, 50));
}

static void drawScreenPM25() {
  uint16_t c = colorPM(sensorCache.pm25, 10, 20, 50);
  drawMeasurementScreen("PM2.5", UNIT_UGM3, String(sensorCache.pm25, 0), c,
                         msgPM(sensorCache.pm25, 10, 20, 50));
}

static void drawScreenPM10() {
  uint16_t c = colorPM(sensorCache.pm10, 15, 30, 75);
  drawMeasurementScreen("PM10", UNIT_UGM3, String(sensorCache.pm10, 0), c,
                         msgPM(sensorCache.pm10, 15, 30, 75));
}

static void drawScreenCO2() {
  uint16_t c = colorCO2(sensorCache.co2);
  drawMeasurementScreen("CO", UNIT_PPM, String(sensorCache.co2), c,
                         msgCO2(sensorCache.co2), true);
}

static void drawScreenTemp() {
  uint16_t c = colorTemp(sensorCache.temperature);
  drawMeasurementScreen("Temp", UNIT_DEGC, String(sensorCache.temperature, 1), c,
                         msgTemp(sensorCache.temperature));
}

static void drawScreenHumi() {
  uint16_t c = colorHumi(sensorCache.humidity);
  drawMeasurementScreen("Humi", UNIT_PERCENT, String(sensorCache.humidity, 0), c,
                         msgHumi(sensorCache.humidity));
}

static void drawScreenCOV() {
  uint16_t c = colorCOV(sensorCache.tvoc);
  drawMeasurementScreen("COV", UNIT_PPB, String(sensorCache.tvoc), c,
                         msgCOV(sensorCache.tvoc));
}

static void drawScreenHCHO() {
  uint16_t c = colorHCHO(sensorCache.hcho);
  drawMeasurementScreen("HCHO", UNIT_PPB, String(sensorCache.hcho, 0), c,
                         msgHCHO(sensorCache.hcho));
}

static void drawScreenPMError()  { drawErrorScreen("PM");  }
static void drawScreenCO2Error() { drawErrorScreen("CO2"); }

// Config-WiFi screen, drawn as part of the normal rotation while the FSM
// is in WS_AP_CONFIG. After 3 minutes the FSM moves to WS_AP_DATA and
// this screen is no longer added to the rotation — the hotspot keeps
// running in the background, the matrix shows pollutants only.
//
// Vertical layout (32-row matrix, default 8-row font):
//   y=7  "Config"   line 1  (top margin 7)
//   y=17 "WiFi"     line 2  (gap of 2 between lines)
//   bottom margin 7
// → symmetric 7/8/2/8/7 = 32, text block visually centered.
static void drawScreenConfigWifi() {
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(COLOR_ORANGE);
  display.setCursor(1, 7);
  display.print(TR().scr_config);
  display.setTextColor(COLOR_WHITE);
  display.setCursor(1, 17);
  display.print(TR().scr_wifi);
  drawWifiIcon(WIFI_ICON_FRAMES - 1);
}

// ═══════════════════════════════════════════════════════════════════════════
//  Écrans « info » — horloge / météo / bourse (portés depuis ModuleClaude).
//  Données externes : plugins.cpp (Open-Meteo, CoinGecko) + heure NTP.
//  Layouts identiques à l'aperçu de l'interface web (web/app.html).
// ═══════════════════════════════════════════════════════════════════════════

// Couleurs supplémentaires « pures » (une composante faible = 0, sinon la
// dalle rend un pastel délavé).
#define RGB565C(r,g,b) ((uint16_t)((((r)&0xF8)<<8)|(((g)&0xFC)<<3)|((b)>>3)))
static const uint16_t C_AMBER   = RGB565C(0xff,0x88,0x00);
static const uint16_t C_DIM     = RGB565C(0x88,0xa8,0xc0);
static const uint16_t C_SUN     = RGB565C(0xff,0xcc,0x00);
static const uint16_t C_SUNCORE = RGB565C(0xff,0xf1,0xa6);
static const uint16_t C_CLOUDC  = RGB565C(0xe0,0xee,0xfc);
static const uint16_t C_RAIN    = RGB565C(0x00,0xa0,0xff);

// petit texte : police glcd 5x7 (origine haut-gauche, avance 6px)
static void tprint(int x, int y, const char* s, uint16_t c) {
  display.setFont(NULL); display.setTextSize(1);
  display.setTextColor(c); display.setCursor(x, y); display.print(s);
}
static int  tw(const char* s) { return (int)strlen(s) * 6 - 1; }
static void tright(int xr, int y, const char* s, uint16_t c)  { tprint(xr - tw(s), y, s, c); }
static void tcenter(int cx, int y, const char* s, uint16_t c) { tprint(cx - tw(s) / 2, y, s, c); }

// symbole ° 5x4 px (les polices FreeSans n'ont pas un ° propre à cette taille)
static void degreeMark(int x, int y, uint16_t c) {
  display.fillRect(x+1, y, 3, 1, c); display.fillRect(x, y+1, 1, 2, c);
  display.fillRect(x+4, y+1, 1, 2, c); display.fillRect(x+1, y+3, 3, 1, c);
}

// écran « pas de données » (fetch en erreur)
static void drawUnavail(const char* what) {
  display.clearDisplay();
  tcenter(32, 8, what, COLOR_WHITE);
  tcenter(32, 18, i18nGetLang() == LANG_EN ? "NO DATA" : "INDISPO", C_DIM);
}

// ── Horloge ──────────────────────────────────────────────────────────────────
// Suivi de la minute affichée : displayUpdate() redessine l'horloge dès que la
// minute change pendant son slot, sans attendre le prochain tour de rotation.
static int clockShownMinute = -1;

static void drawScreenClock() {
  display.clearDisplay();
  time_t now = time(nullptr);
  struct tm tmv;
  localtime_r(&now, &tmv);   // TZ Europe/Paris posée par configTzTime (plugins.cpp)
  char hhmm[6];
  snprintf(hhmm, sizeof(hhmm), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
  // heure : FreeSansBold 12pt (17px), blanche, centrée, baseline 17
  display.setFont(&FreeSansBold12pt7b);
  display.setTextColor(COLOR_WHITE);
  int16_t bx, by; uint16_t bw, bh;
  display.getTextBounds(hhmm, 0, 17, &bx, &by, &bw, &bh);
  display.setCursor((MATRIX_WIDTH - (int)bw) / 2 - bx, 17);
  display.print(hhmm);
  display.setFont(NULL);
  // date compacte "JEU 16/07" sous l'heure, cyan (accent ModuleAir)
  static const char* const D3_FR[7] = {"DIM","LUN","MAR","MER","JEU","VEN","SAM"};
  static const char* const D3_EN[7] = {"SUN","MON","TUE","WED","THU","FRI","SAT"};
  const char* const* D3 = (i18nGetLang() == LANG_EN) ? D3_EN : D3_FR;
  char dt[16];
  snprintf(dt, sizeof(dt), "%s %02d/%02d", D3[tmv.tm_wday], tmv.tm_mday, tmv.tm_mon + 1);
  tcenter(MATRIX_WIDTH / 2, 23, dt, COLOR_CYAN);
  clockShownMinute = tmv.tm_min;
}

// ── Météo (pixel-art) ────────────────────────────────────────────────────────
static int wxType(int code) {   // 0 soleil,1 éclaircies,2 nuage,3 pluie,4 neige,5 orage
  if (code == 0) return 0;
  if (code <= 2) return 1;
  if (code == 3) return 2;
  if (code >= 45 && code <= 48) return 2;
  if (code >= 51 && code <= 67) return 3;
  if (code >= 71 && code <= 77) return 4;
  if (code >= 80 && code <= 82) return 3;
  if (code >= 95) return 5;
  return 2;
}
static const char* wxLabel(int code) {
  bool en = (i18nGetLang() == LANG_EN);
  switch (wxType(code)) {
    case 0: return en ? "SUNNY" : "ENSOLEILLE";
    case 1: return en ? "PARTLY SUNNY" : "ECLAIRCIES";
    case 3: return (code >= 80) ? (en ? "SHOWERS" : "AVERSES") : (en ? "RAIN" : "PLUIE");
    case 4: return en ? "SNOW" : "NEIGE";
    case 5: return en ? "STORM" : "ORAGE";
    default: return (code >= 45 && code <= 48) ? (en ? "FOG" : "BROUILLARD")
                                               : (en ? "CLOUDY" : "COUVERT");
  }
}
static void wsun(int cx, int cy, int r) {
  static const int d[8][2] = {{0,-1},{0,1},{-1,0},{1,0},{-1,-1},{1,-1},{-1,1},{1,1}};
  for (int i = 0; i < 8; i++) {                          // rayons 2px collés au disque
    display.drawPixel(cx + d[i][0]*(r+1), cy + d[i][1]*(r+1), C_SUN);
    display.drawPixel(cx + d[i][0]*(r+2), cy + d[i][1]*(r+2), C_SUN);
  }
  display.fillCircle(cx, cy, r, C_SUN);
  display.fillCircle(cx, cy, r-2, C_SUNCORE);            // cœur plus clair
}
static void wcloud(int x, int y) {
  display.fillCircle(x+4, y+6, 3, C_CLOUDC); display.fillCircle(x+9, y+4, 4, C_CLOUDC);
  display.fillCircle(x+14, y+6, 3, C_CLOUDC); display.fillRect(x+3, y+7, 13, 3, C_CLOUDC);
}
static void drawWeatherGlyph(int code, int cx, int cy) {
  switch (wxType(code)) {
    case 0: wsun(cx, cy, 6); break;
    case 1: wsun(cx-1, cy-3, 3); wcloud(cx-9, cy); break;
    case 3: wcloud(cx-9, cy-4); for (int i=-4;i<=6;i+=5) display.fillRect(cx+i,cy+7,2,3,C_RAIN); break;
    case 4: wcloud(cx-9, cy-4); for (int i=-4;i<=6;i+=5) display.fillRect(cx+i,cy+7,2,2,COLOR_WHITE); break;
    case 5: { wcloud(cx-9, cy-4); static const int b[4][2]={{0,6},{-1,8},{1,9},{0,11}};
              for (int i=0;i<4;i++) display.drawPixel(cx+b[i][0],cy+b[i][1],C_AMBER); } break;
    default: wcloud(cx-9, cy-2); break;
  }
}

static void drawScreenWeather() {
  const WeatherData& d = pluginsWeather();
  if (!d.valid) { drawUnavail(i18nGetLang() == LANG_EN ? "WEATHER" : "METEO"); return; }
  display.clearDisplay();
  drawWeatherGlyph(d.code, 12, 12);
  int16_t bx, by; uint16_t bw, bh;
  // ville : TomThumb 3x5, cyan, en haut à droite
  String city = pluginsCfg().wxCity;
  city.toUpperCase();
  if (city.length() > 12) city = city.substring(0, 12);
  display.setFont(&TomThumb); display.setTextColor(COLOR_CYAN);
  display.getTextBounds(city.c_str(), 0, 7, &bx, &by, &bw, &bh);
  display.setCursor(MATRIX_WIDTH - 2 - (int)bw, 7); display.print(city);
  // température : FreeSansBold 9pt + °
  display.setFont(&FreeSansBold9pt7b); display.setTextColor(COLOR_WHITE);
  char tp[6];
  snprintf(tp, sizeof(tp), "%d", (int)lroundf(d.temp));
  display.getTextBounds(tp, 30, 21, &bx, &by, &bw, &bh);
  display.setCursor(30, 21); display.print(tp);
  degreeMark(30 + (int)bw + 2, 9, COLOR_WHITE);
  // condition : TomThumb ambre, centrée en bas
  display.setFont(&TomThumb); display.setTextColor(C_AMBER);
  const char* lab = wxLabel(d.code);
  display.getTextBounds(lab, 0, 31, &bx, &by, &bw, &bh);
  display.setCursor((MATRIX_WIDTH - (int)bw) / 2 - bx, 31); display.print(lab);
  display.setFont(NULL);
}

// ── Bourse / crypto ──────────────────────────────────────────────────────────
static void drawScreenCrypto() {
  const CryptoData& d = pluginsCrypto();
  if (!d.valid) { drawUnavail(i18nGetLang() == LANG_EN ? "MARKETS" : "MARCHES"); return; }
  display.clearDisplay();
  for (int i = 0; i < d.count && i < 3; i++) {
    int y = 2 + i * 10;
    bool up = d.items[i].change >= 0;
    tprint(2, y, d.items[i].sym.c_str(), COLOR_WHITE);
    char pr[12];
    float v = d.items[i].price;
    if (v >= 100000)    snprintf(pr, sizeof(pr), "%.0fK", v/1000.0f);
    else if (v >= 1000) snprintf(pr, sizeof(pr), "%.1fK", v/1000.0f);
    else if (v >= 1)    snprintf(pr, sizeof(pr), "%.1f", v);
    else                snprintf(pr, sizeof(pr), "%.3f", v);
    tright(57, y, pr, COLOR_CYAN);
    uint16_t tc = up ? COLOR_GREEN : COLOR_RED;
    if (up) display.fillTriangle(59, y+6, 63, y+6, 61, y+1, tc);
    else    display.fillTriangle(59, y+1, 63, y+1, 61, y+6, tc);
  }
}

// ── Public API ──

// Ordre des couleurs de la dalle LED, selon le PAS physique du panneau :
//   - P2.5 ("petit ecran", pas 2.5mm) -> RRBBGG   (defaut historique, inchange)
//   - P3   ("grand ecran",  pas 3mm)   -> RRGGBB
// Le pas est une donnee MATERIELLE figee a l'assemblage : on la traite comme la
// langue / le stamp AtmoSud. Le flag de build DEFAULT_PANEL_P3 (envs *_p3) ne
// fixe que le defaut de 1er boot, grave ensuite en NVS (namespace "display", cle
// "panelP3"). La NVS survit a l'OTA : un capteur P3 flashe une fois avec un env
// *_p3 garde RRGGBB MEME apres avoir recu le binaire OTA universel (P2.5 par
// defaut) -> aucune reinversion des couleurs lors des mises a jour. Sans le
// flag : P2.5, comportement strictement identique a avant.
#ifdef DEFAULT_PANEL_P3
  static const bool PANEL_P3_DEFAULT = true;
#else
  static const bool PANEL_P3_DEFAULT = false;
#endif

void displayInit() {
  Preferences prefs;
  prefs.begin("display", false);   // read-write : on grave le defaut panneau au 1er boot
  debugSplashEnabled = prefs.getBool("dbgSplash", false);
  displayBrightness = prefs.getUChar("brightness", 128);
  // 1er boot pour CETTE carte (cle "panelP3" absente, sentinelle 0xFF) : on
  // persiste le defaut compile-time en NVS pour qu'il survive a l'OTA universel
  // (meme mecanique que i18nInit pour la langue).
  uint8_t storedPanel = prefs.getUChar("panelP3", 0xFF);
  if (storedPanel != 0 && storedPanel != 1) {
    storedPanel = PANEL_P3_DEFAULT ? 1 : 0;
    prefs.putUChar("panelP3", storedPanel);
  }
  bool panelP3 = (storedPanel == 1);
  prefs.end();

  display.begin(16);
  display.setDriverChip(SHIFT);
  display.setColorOrder(panelP3 ? RRGGBB : RRBBGG);
  display.setBrightness(displayBrightness);
  display.clearDisplay();

  displaySem = xSemaphoreCreateBinary();
  xTaskCreatePinnedToCore(displayTask, "display", 2048, NULL, configMAX_PRIORITIES - 1, NULL, 0);

  timer = timerBegin(0, 80, true);
  timerAttachInterrupt(timer, &displayISR, true);
  timerAlarmWrite(timer, 4000, true);
  timerAlarmEnable(timer);

  Logger.printf("Matrix display init OK (64x32, scan 1/16, panneau=%s, debugSplash=%s)\n",
    panelP3 ? "P3 grand ecran (RRGGBB)" : "P2.5 (RRBBGG)",
    debugSplashEnabled ? "true" : "false");
}

void displaySetSensorData(const SensorData& data) {
  sensorCache = data;
  hasData = true;
}

// Dernier écran de rotation dessiné — sert au rafraîchissement de l'horloge
// (redessin quand la minute change pendant son slot d'affichage).
static Screen lastDrawnScreen = SCR_COUNT;

void displayUpdate() {
  if (!hasData) return;
  // Hold whatever splash was just drawn until its suppression window expires.
  if (millis() < suppressUpdateUntil) return;

  // L'horloge affichée suit la minute courante sans attendre le prochain tour
  // de rotation (le slot peut durer plus longtemps qu'un changement de minute).
  if (lastDrawnScreen == SCR_CLOCK && pluginsTimeValid()) {
    time_t nowT = time(nullptr);
    struct tm tmv;
    localtime_r(&nowT, &tmv);
    if (tmv.tm_min != clockShownMinute) drawScreenClock();
  }

  unsigned long now = millis();
  const unsigned long intervalMs = (unsigned long)settingsGetRotationSec() * 1000UL;
  if (now - lastScreenChange < intervalMs) return;
  lastScreenChange = now;

  // Build list of available screens following the user-configured order
  // (drag & drop in the web UI, CSV in NVS — see settingsGetScreenOrder()).
  const ScreenSettings& scfg = settingsGetScreens();
  const SensorSettings& sensCfg = settingsGetSensors();
  Screen avail[SCR_COUNT];
  int count = 0;

  // Config-WiFi reminder slot. Present only during the first 3 min of the
  // AP-fallback (FSM in WS_AP_CONFIG). After that the FSM moves to
  // WS_AP_DATA, wifiShouldShowConfigSplash() returns false, and this slot
  // drops out of the rotation while the hotspot itself stays up.
  if (wifiShouldShowConfigSplash()) {
    avail[count++] = SCR_CONFIG_WIFI;
  }

  // Logos partenaires : TOUJOURS en tête de cycle, position non configurable
  // (seuls les toggles individuels le sont). Un seul logo par cycle
  // (LOGO_SLOT_COUNT = 3, ou 4 sur la build lairetmoi), tourné à chaque tour.
  Screen logos[LOGO_SLOT_COUNT];
  int logoCount = 0;
  if (scfg.logo_moduleair) logos[logoCount++] = SCR_LOGO_MA;
  if (scfg.logo_aircarto)  logos[logoCount++] = SCR_LOGO_AC;
  if (scfg.logo_atmosud)   logos[logoCount++] = SCR_LOGO_AS;
#ifdef BUILD_LAIRETMOI
  if (scfg.logo_lairetmoi) logos[logoCount++] = SCR_LOGO_LAM;
#endif
  static int logoRotationIdx = 0;
  if (logoCount > 0) avail[count++] = logos[logoRotationIdx % logoCount];

  // Data screens, dans l'ordre configuré. Trois états par famille de capteurs,
  // inchangés :
  //   1. Sensor enabled + reading OK    -> show data screens
  //   2. Sensor enabled + reading KO    -> show single error screen
  //      (l'écran d'erreur PM prend la place du 1er écran PM de l'ordre)
  //   3. Sensor disabled by user        -> hide everything (NOT an error)
  const String& order = settingsGetScreenOrder();
  bool pmErrAdded = false;
  int start = 0;
  while (start < (int)order.length() && count < SCR_COUNT) {
    int comma = order.indexOf(',', start);
    if (comma < 0) comma = order.length();
    String tok = order.substring(start, comma);
    start = comma + 1;

    if (tok == "clock") {
      // n'entre en rotation qu'une fois l'heure NTP acquise
      if (scfg.clock && pluginsTimeValid()) avail[count++] = SCR_CLOCK;
    } else if (tok == "pm1" || tok == "pm25" || tok == "pm10") {
      bool wanted = (tok == "pm1") ? scfg.pm1 : (tok == "pm25") ? scfg.pm25 : scfg.pm10;
      if (sensorCache.pm_ok) {
        // SDS011 : pas de PM1 -> on saute cet écran au lieu d'afficher 0
        if (tok == "pm1" && !sensorCache.pm1_ok) wanted = false;
        if (wanted) avail[count++] = (tok == "pm1") ? SCR_PM1 : (tok == "pm25") ? SCR_PM25 : SCR_PM10;
      } else if (!pmErrAdded && wanted && sensCfg.npm_enabled) {
        avail[count++] = SCR_PM_ERR;
        pmErrAdded = true;
      }
    } else if (tok == "co2") {
      if (scfg.co2) {
        if (sensorCache.co2_ok)          avail[count++] = SCR_CO2;
        else if (sensCfg.mhz19_enabled)  avail[count++] = SCR_CO2_ERR;
      }
    } else if (tok == "temp") {
      if (sensorCache.bme_ok && scfg.temp) avail[count++] = SCR_TEMP;
    } else if (tok == "humi") {
      if (sensorCache.bme_ok && scfg.humi) avail[count++] = SCR_HUMI;
    } else if (tok == "tvoc") {
      if (sensorCache.ccs_ok && scfg.tvoc) avail[count++] = SCR_COV;
    } else if (tok == "hcho") {
      if (sensorCache.sfa40_ok && scfg.hcho) avail[count++] = SCR_HCHO;
    } else if (tok == "weather") {
      // visible dès qu'une donnée est là (ou une erreur -> écran INDISPO) ;
      // pendant le tout premier chargement on saute simplement l'écran.
      if (scfg.weather && (pluginsWeather().valid || pluginsWeather().error))
        avail[count++] = SCR_WEATHER;
    } else if (tok == "crypto") {
      if (scfg.crypto && (pluginsCrypto().valid || pluginsCrypto().error))
        avail[count++] = SCR_CRYPTO;
    }
  }

  if (count == 0) return;

  // Detect end of cycle: when we wrap back to 0, advance logo
  if (currentScreen >= count) {
    currentScreen = 0;
    if (logoCount > 0) logoRotationIdx = (logoRotationIdx + 1) % logoCount;
  }

  static const char* screenNames[] = { "PM1", "PM2.5", "PM10", "CO2", "Temp", "Humi", "COV", "HCHO",
                                       "Horloge", "Meteo", "Bourse",
                                       "PM ERR", "CO2 ERR",
                                       "Logo ModuleAir", "Logo AirCarto", "Logo AtmoSud",
#ifdef BUILD_LAIRETMOI
                                       "Logo L'Air et Moi",
#endif
                                       "Config WiFi" };

  Screen scr = avail[currentScreen];
  Logger.printf("[Display](%us) Screen %d/%d: %s\n", settingsGetRotationSec(), currentScreen + 1, count, screenNames[scr]);

  switch (scr) {
    case SCR_PM1:     drawScreenPM1();      break;
    case SCR_PM25:    drawScreenPM25();     break;
    case SCR_PM10:    drawScreenPM10();     break;
    case SCR_CO2:     drawScreenCO2();      break;
    case SCR_TEMP:    drawScreenTemp();     break;
    case SCR_HUMI:    drawScreenHumi();     break;
    case SCR_COV:     drawScreenCOV();      break;
    case SCR_HCHO:    drawScreenHCHO();     break;
    case SCR_CLOCK:   drawScreenClock();    break;
    case SCR_WEATHER: drawScreenWeather();  break;
    case SCR_CRYPTO:  drawScreenCrypto();   break;
    case SCR_PM_ERR:  drawScreenPMError();  break;
    case SCR_CO2_ERR: drawScreenCO2Error(); break;
    case SCR_LOGO_MA: displayShowLogo();           break;
    case SCR_LOGO_AC: displayShowLogoAirCarto();   break;
    case SCR_LOGO_AS: displayShowLogoAtmoSud();    break;
#ifdef BUILD_LAIRETMOI
    case SCR_LOGO_LAM: displayShowLogoLairEtMoi(); break;
#endif
    case SCR_CONFIG_WIFI: drawScreenConfigWifi();  break;
    default: break;
  }
  lastDrawnScreen = scr;

  currentScreen++;
}

void displayShowLogo() {
  display.clearDisplay();
  drawImage(0, 0, MATRIX_HEIGHT, MATRIX_WIDTH, logoBufferGet(LOGO_SLOT_MA));
}

void displayShowInterieur() {
  Logger.println("[Display] Mesure Air Interieur");
  display.clearDisplay();
  // The "indoor air" splash is a pre-rendered bitmap (text baked into pixels),
  // so it needs a separate English image rather than a font swap.
  const uint16_t* img = (i18nGetLang() == LANG_EN)
                          ? interieur_no_connection_en
                          : interieur_no_connection;
  drawImage(0, 0, MATRIX_HEIGHT, MATRIX_WIDTH, img);
}

static void displayShowLogoAirCarto() {
  display.clearDisplay();
  drawImage(0, 0, MATRIX_HEIGHT, MATRIX_WIDTH, logoBufferGet(LOGO_SLOT_AC));
}

static void displayShowLogoAtmoSud() {
  display.clearDisplay();
  drawImage(0, 0, MATRIX_HEIGHT, MATRIX_WIDTH, logoBufferGet(LOGO_SLOT_AS));
}

#ifdef BUILD_LAIRETMOI
static void displayShowLogoLairEtMoi() {
  display.clearDisplay();
  drawImage(0, 0, MATRIX_HEIGHT, MATRIX_WIDTH, logoBufferGet(LOGO_SLOT_LAM));
}
#endif

void displayShowDebugSplash() {
  Logger.println("[Display] Debug splash (5s)");
  display.clearDisplay();
  display.setTextColor(rgb565(0, 120, 255));
  display.setTextSize(1);
  display.setCursor(1, 8);
  display.print("ModuleAir V4");

  display.setTextColor(rgb565(100, 100, 100));
  String ver = "v" + String(FIRMWARE_VERSION);
  int verWidth = ver.length() * 6;
  display.setCursor((MATRIX_WIDTH - verWidth) / 2, 20);
  display.print(ver);

  delay(5000);
}

// ── WiFi status screens ──
// V2.1-style layout: 3 lines of text on the left (y=0/11/22) +
// animated 16x16 WiFi icon on the right at (47, 15).

// Minimum on-screen time for the "Connexion" screen — keeps it readable
// even when the AP accepts our STA almost immediately.
static const unsigned long WIFI_CONNECTING_MIN_MS = 1800;
static unsigned long wifiConnectingStartMs = 0;

void displayShowWifiConnecting(const char* ssid) {
  Logger.printf("[Display] WiFi connecting: %s\n", ssid);
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(COLOR_CYAN);
  display.setCursor(1, 0);
  display.print(TR().scr_connecting);
  display.setTextColor(COLOR_WHITE);
  display.setCursor(1, 11);
  display.print(truncSSID(ssid, 7));
  wifiFrameIdx = 0;
  drawWifiIcon(0);
  wifiConnectingStartMs = millis();
}

void displayShowWifiDots() {
  wifiFrameIdx = (wifiFrameIdx + 1) % WIFI_ICON_FRAMES;
  drawWifiIcon(wifiFrameIdx);
}

void displayShowWifiConnected(const char* ssid, int rssi) {
  // If "Connexion" was just shown, hold it (with the icon still spinning)
  // until WIFI_CONNECTING_MIN_MS has elapsed since it appeared.
  if (wifiConnectingStartMs) {
    unsigned long elapsed = millis() - wifiConnectingStartMs;
    while (elapsed < WIFI_CONNECTING_MIN_MS) {
      displayShowWifiDots();
      delay(150);
      elapsed = millis() - wifiConnectingStartMs;
    }
    wifiConnectingStartMs = 0;
  }

  Logger.printf("[Display] WiFi connected: %s (%d dBm)\n", ssid, rssi);
  display.clearDisplay();
  display.setTextSize(1);

  display.setTextColor(COLOR_GREEN);
  display.setCursor(1, 0);
  display.print(TR().scr_connected);

  int quality = constrain(2 * (rssi + 100), 0, 100);
  display.setTextColor(COLOR_WHITE);
  display.setCursor(1, 11);
  display.print(quality);
  display.print("%");

  display.setTextColor(COLOR_GRAY);
  display.setCursor(1, 22);
  display.print(truncSSID(ssid, 7));

  drawWifiIcon(WIFI_ICON_FRAMES - 1);

  // Hold the splash for ~3 s, then the data rotation resumes naturally
  // — we DO NOT touch hasData so the existing measurement cache is
  // shown immediately after the suppression window (no 60 s wait).
  suppressUpdateUntil = millis() + 3000;
}

// Drawn once when the AP first comes up (boot fallback or runtime
// escalation) to give immediate feedback before the rotation starts
// inserting the SCR_CONFIG_WIFI slot itself. Uses the SAME y-coordinates
// (7 / 17) as drawScreenConfigWifi() so there's no visible jump when the
// rotation later takes over with its own centered copy of this screen.
void displayShowAPMode(const char* apName, const char* apIP) {
  Logger.printf("[Display] AP mode: %s (%s)\n", apName, apIP);
  display.clearDisplay();
  display.setTextSize(1);

  display.setTextColor(COLOR_ORANGE);
  display.setCursor(1, 7);
  display.print(TR().scr_config);

  display.setTextColor(COLOR_WHITE);
  display.setCursor(1, 17);
  display.print(TR().scr_wifi);

  drawWifiIcon(WIFI_ICON_FRAMES - 1);
}

void displayShowWifiLost() {
  Logger.println("[Display] WiFi lost");
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(COLOR_RED);
  display.setCursor(10, 4);
  display.print(TR().scr_wifi);
  display.setTextColor(COLOR_ORANGE);
  display.setCursor(4, 16);
  display.print(TR().scr_disconnected);

  // Hold for 2 s, then resume normal rotation (with the badge already
  // showing NET_OFFLINE since the WiFi event handler updated it).
  suppressUpdateUntil = millis() + 2000;
}

// Boot STA connect failure splash. Same 3-line layout as displayShowWifiConnecting
// (y=0/11/22) so it reads as the natural "next state" of the connecting screen:
// WiFi (red) / motif (orange) / SSID (gray). Held ~3 s by the caller before the
// AP-mode screen takes over.
void displayShowWifiFailed(const char* ssid, WifiFailReason reason) {
  const char* why = (reason == WIFI_FAIL_AUTH)  ? TR().scr_fail_auth
                  : (reason == WIFI_FAIL_NO_AP) ? TR().scr_fail_noap
                                                : TR().scr_fail_other;
  Logger.printf("[Display] WiFi failed: %s (%s)\n", ssid, why);
  display.clearDisplay();
  display.setTextSize(1);

  display.setTextColor(COLOR_RED);
  display.setCursor(1, 0);
  display.print(TR().scr_wifi);

  display.setTextColor(COLOR_ORANGE);
  display.setCursor(1, 11);
  display.print(why);

  display.setTextColor(COLOR_GRAY);
  display.setCursor(1, 22);
  display.print(truncSSID(ssid, 7));
}

void displayShowWifiReconnected() {
  // Kept as a public hook for compatibility, but it's now a soft reset:
  // we just restart the screen cycle from the first slot. We DO NOT
  // clear hasData (that previously forced a 60 s wait for fresh data
  // before the matrix would resume — meanwhile the "Connecte" splash
  // stayed frozen on screen).
  currentScreen = 0;
  lastScreenChange = 0;
}

// ── Boot animation & BLE provisioning screens ──
//
// These screens, like every other screen, only WRITE the framebuffer
// (clearDisplay + text). The always-running ISR-driven displayTask (core 0)
// scans it out at ~250 Hz. They must NOT call display.display() themselves:
// that would drive the HUB75 panel concurrently with displayTask on another
// core, corrupting the shared scan state and making the screen flicker. The
// old manualRefresh() helper did exactly that (a leftover from when refresh
// was paused during these phases — refreshPaused is never set anymore), which
// is why only the BLE screens flickered while the data/OTA screens stayed
// rock-steady.

// Anti-aliased rotating spinner using bilinear sub-pixel splatting:
// each trail point lives at a float (fx, fy) and distributes its brightness
// across the 4 surrounding integer pixels weighted by (1-dx)(1-dy) etc.
// Accumulating into a brightness buffer means overlapping trail points
// blend properly, and the circular path looks smooth instead of polygonal
// (the usual artifact of plain round() at low resolution).
void displayShowBootAnim() {
  Logger.println("[Display] Boot animation");
  display.clearDisplay();

  const float cx = MATRIX_WIDTH / 2.0f - 0.5f;
  const float cy = MATRIX_HEIGHT / 2.0f - 0.5f;
  const float radius = 13.0f;          // bigger circle (diameter 26 on a 32-tall matrix)
  const int tailLen = 24;              // tail still covers 120° of arc
  const int stepsPerLap = 72;          // 5° per step (unchanged → same rotation speed)
  const int spinLaps = 1;              // one full spin lap (was 2) → shorter animation
  const int spinFrames = stepsPerLap * spinLaps;
  const int fadeFrames = stepsPerLap;  // one extra lap fades the whole spinner out
  const int totalFrames = spinFrames + fadeFrames;
  const float angleStep = (2.0f * (float)M_PI) / stepsPerLap;
  const int frameDelayMs = 28;         // ≈36 fps; total ≈4 s

  // Cubic fade for a clearly defined head + long soft tail.
  uint8_t tailBright[tailLen];
  for (int i = 0; i < tailLen; i++) {
    float t = 1.0f - (float)i / tailLen;
    tailBright[i] = (uint8_t)(t * t * t * 255);
  }

  // Brightness accumulator centered on the matrix middle. uint16_t gives
  // headroom when several trail points splat onto the same pixel.
  static const int BS = 32;
  static uint16_t spinBuf[BS * BS];
  const int bx0 = (int)floorf(cx - BS / 2.0f);
  const int by0 = (int)floorf(cy - BS / 2.0f);

  for (int f = 0; f < totalFrames; f++) {
    memset(spinBuf, 0, sizeof(spinBuf));

    float fadeOut = 1.0f;
    if (f >= spinFrames) {
      float t = (float)(f - spinFrames) / fadeFrames;
      fadeOut = (1.0f - t) * (1.0f - t);
    }

    float headAngle = (float)f * angleStep - (float)M_PI / 2.0f;

    for (int i = 0; i < tailLen; i++) {
      float a = headAngle - (float)i * angleStep;
      float fx = cx + radius * cosf(a);
      float fy = cy + radius * sinf(a);
      float B = (float)tailBright[i] * fadeOut;
      if (B < 1.0f) continue;

      int x0 = (int)floorf(fx);
      int y0 = (int)floorf(fy);
      float dx = fx - x0;
      float dy = fy - y0;

      float w[4] = {
        (1.0f - dx) * (1.0f - dy),
        dx * (1.0f - dy),
        (1.0f - dx) * dy,
        dx * dy
      };
      const int ox[4] = { 0, 1, 0, 1 };
      const int oy[4] = { 0, 0, 1, 1 };

      for (int k = 0; k < 4; k++) {
        int px = x0 + ox[k] - bx0;
        int py = y0 + oy[k] - by0;
        if (px >= 0 && px < BS && py >= 0 && py < BS) {
          uint32_t acc = (uint32_t)spinBuf[py * BS + px] + (uint32_t)(B * w[k]);
          spinBuf[py * BS + px] = (uint16_t)(acc > 255 ? 255 : acc);
        }
      }
    }

    display.clearDisplay();
    for (int by = 0; by < BS; by++) {
      for (int bx = 0; bx < BS; bx++) {
        uint8_t b = (uint8_t)spinBuf[by * BS + bx];
        if (b) display.drawPixel(bx + bx0, by + by0, display.color565(b, b, b));
      }
    }
    delay(frameDelayMs);
  }

  display.clearDisplay();
}

void displayShowBleConnected() {
  Logger.println("[Display] BLE connected");
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(COLOR_CYAN);
  display.setCursor(13, 4);
  display.print("BLE");
  display.setTextColor(COLOR_WHITE);
  display.setCursor(4, 18);
  display.print(TR().ble_connected);
}

void displayShowBleCredentials(const char* ssid) {
  Logger.printf("[Display] BLE credentials for: %s\n", ssid);
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(COLOR_CYAN);
  display.setCursor(1, 0);
  display.print(TR().ble_creds_l1);
  display.setTextColor(COLOR_ORANGE);
  display.setCursor(7, 10);
  display.print(TR().ble_creds_l2);
  display.setTextColor(COLOR_WHITE);
  display.setCursor(4, 22);
  display.print(truncSSID(ssid));
}

void displayShowBleWifiTrying(const char* ssid) {
  Logger.printf("[Display] BLE WiFi trying: %s\n", ssid);
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(COLOR_BLUE);
  display.setCursor(4, 2);
  display.print(TR().ble_connecting);
  display.setTextColor(COLOR_WHITE);
  display.setCursor(4, 14);
  display.print(truncSSID(ssid));
  display.setTextColor(COLOR_GRAY);
  display.setCursor(4, 24);
  display.print("...");
}

void displayShowBleWifiOk(const char* ssid) {
  Logger.printf("[Display] BLE WiFi OK: %s\n", ssid);
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(COLOR_GREEN);
  display.setCursor(7, 4);
  display.print(TR().ble_wifi_ok);
  display.setTextColor(COLOR_WHITE);
  display.setCursor(4, 18);
  display.print(truncSSID(ssid));
}

void displayShowBleWifiFail() {
  Logger.println("[Display] BLE WiFi failed");
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(COLOR_RED);
  display.setCursor(10, 4);
  display.print(TR().scr_wifi);
  display.setTextColor(COLOR_ORANGE);
  display.setCursor(7, 18);
  display.print(TR().ble_fail);
}

void displayShowBleReboot() {
  Logger.println("[Display] BLE reboot");
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(COLOR_GREEN);
  display.setCursor(7, 4);
  display.print(TR().ble_config_ok);
  display.setTextColor(COLOR_WHITE);
  display.setCursor(7, 18);
  display.print(TR().ble_reboot);
}

// ── OTA screens ──

// During OTA, leave the ISR-driven refresh running so the matrix stays lit
// across the whole download — pausing it (as the old code did) blacked out
// the screen between progress ticks because HUB75 LEDs need constant scan.
// Framebuffer updates here are picked up by the next ISR tick (~4 ms).
//
// Layout (64x32 matrix) during download:
//
//   ┌─────────────────────────────────────────────────────┐
//   │              Mise a                                 │  y=2  orange
//   │               jour                                  │  y=12 orange
//   │              42 %                                   │  y=22 white
//   └─────────────────────────────────────────────────────┘
//
// No spinner: the framebuffer is only touched when the integer percent
// changes (~100 small redraws across the whole download), eliminating
// the tearing/hot-row artifacts that concurrent draws produced during
// PxMatrix scan stalls. The residual dimming during flash sector
// erases is inherent to PxMatrix+ESP32-OTA — see arduino-esp32#1356,
// PxMatrix#229; the full fix is migrating to ESP32-HUB75-MatrixPanel-
// DMA (I2S DMA keeps scanning while the instruction cache is off).

// Forward decl: printCentered is defined just below the OTA screens.
static void printCentered(const char* s, int y);

void displayShowOtaUpdate() {
  Logger.println("[Display] OTA update starting");
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(COLOR_ORANGE);
  printCentered(TR().ota_upd_l1, 2);
  printCentered(TR().ota_upd_l2, 12);
  display.setTextColor(COLOR_WHITE);
  printCentered("--%", 22);
}

void displayShowOtaProgress(int percent) {
  static int lastPct = -2;
  if (percent < 0) percent = 0;
  if (percent > 100) percent = 100;
  if (percent == lastPct) return;
  lastPct = percent;

  // Clear the full percent row and redraw centered. ~100 redraws total
  // over the whole download — minimal framebuffer churn so the residual
  // PxMatrix dimming during flash erases stays uniform (no tearing).
  display.fillRect(0, 22, MATRIX_WIDTH, 8, 0);
  display.setTextColor(COLOR_WHITE);
  char buf[8];
  snprintf(buf, sizeof(buf), "%d %%", percent);
  printCentered(buf, 22);
}

// Helper: print a string horizontally centered on the matrix at the given y.
// Default GFX font is 6 px per char (5 glyph + 1 spacing), so width = 6*len.
static void printCentered(const char* s, int y) {
  int width = (int)strlen(s) * 6;
  int x = (MATRIX_WIDTH - width) / 2;
  if (x < 0) x = 0;
  display.setCursor(x, y);
  display.print(s);
}

// 8x8 pixel-art icons drawn via drawBitmap. Hand-authored so every pixel
// lands exactly where intended — no Bresenham rasterizer surprises at this
// tiny scale (which is what made the 3-drawLine "thick check" look jagged
// and disconnected at the elbow).
//
// Adafruit GFX bitmap convention: each byte is one row, MSB = leftmost pixel.

static const uint8_t PROGMEM ota_check_8x8[] = {
  0b00000001,  // . . . . . . . X
  0b00000011,  // . . . . . . X X
  0b00000110,  // . . . . . X X .
  0b00001100,  // . . . . X X . .
  0b10011000,  // X . . X X . . .   <- elbow: short + long strokes meet
  0b11110000,  // X X X X . . . .   <- short stroke base
  0b01100000,  // . X X . . . . .
  0b00000000,  // . . . . . . . .
};

static const uint8_t PROGMEM ota_cross_8x8[] = {
  0b10000001,  // X . . . . . . X
  0b01000010,  // . X . . . . X .
  0b00100100,  // . . X . . X . .
  0b00011000,  // . . . X X . . .
  0b00011000,  // . . . X X . . .
  0b00100100,  // . . X . . X . .
  0b01000010,  // . X . . . . X .
  0b10000001,  // X . . . . . . X
};

void displayShowOtaDone() {
  Logger.println("[Display] OTA done - rebooting");
  display.clearDisplay();
  // Small 8x8 green check icon centered horizontally near the top.
  display.drawBitmap((MATRIX_WIDTH - 8) / 2, 1, ota_check_8x8, 8, 8, COLOR_GREEN);

  display.setTextSize(1);
  // Disable auto-wrap so "Mise a jour" (65 px on a 64 px matrix) stays on
  // its line: the trailing 'r' silently clips its rightmost column instead
  // of wrapping the letter down to the next row.
  display.setTextWrap(false);
  display.setTextColor(COLOR_WHITE);
  printCentered(TR().ota_done_l1, 13);
  display.setTextWrap(true);

  display.setTextColor(COLOR_GREEN);
  printCentered(TR().ota_done_l2, 23);
}

void displayShowOtaFailed() {
  Logger.println("[Display] OTA failed");
  display.clearDisplay();
  // Small 8x8 red X icon centered horizontally near the top.
  display.drawBitmap((MATRIX_WIDTH - 8) / 2, 1, ota_cross_8x8, 8, 8, COLOR_RED);

  display.setTextSize(1);
  display.setTextColor(COLOR_RED);
  printCentered(TR().ota_fail_l1, 13);
  printCentered(TR().ota_fail_l2, 23);
}

// ── Preferences ──

bool displayGetDebugSplash() {
  return debugSplashEnabled;
}

void displaySetDebugSplash(bool enabled) {
  debugSplashEnabled = enabled;
  Preferences prefs;
  prefs.begin("display", false);
  prefs.putBool("dbgSplash", enabled);
  prefs.end();
}

uint8_t displayGetBrightness() {
  return displayBrightness;
}

void displaySetBrightness(uint8_t brightness) {
  displayBrightness = brightness;
  display.setBrightness(brightness);
  Preferences prefs;
  prefs.begin("display", false);
  prefs.putUChar("brightness", brightness);
  prefs.end();
  Logger.printf("[Display] Brightness set to %d\n", brightness);
}
