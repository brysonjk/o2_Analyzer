/*
 * Compact O2 Analyzer — ESP32-2424S012 (ESP32-C3, GC9A01 240x240 round, CST816 touch)
 *                       + ADS1115 + R-22D type galvanic O2 sensor
 *
 * Libraries (Arduino Library Manager):
 *   - "GFX Library for Arduino" by moononournation (Arduino_GFX)
 *   - "Adafruit ADS1X15"
 * Board: "ESP32C3 Dev Module", USB CDC On Boot: Enabled, Flash 4MB.
 *
 * Controls (touch screen):
 *   Swipe left/right between pages: main <-> DETAILS (if turned on) <-> MENU. On the menus, tap a button:
 *     CALIBRATE    -> 1-POINT (air) or 2-POINT (air, then 100 % O2). Each sample waits for a
 *                     stable reading and captures it automatically; tap to cancel.
 *     DETAILS      -> on/off: the details page (mV, calibration, linearity, battery; remembered)
 *     BACK
 * Serial (115200): 'c' = 1-point air cal (clears any O2 point), 'o' = add the 100 % O2 point, 'r' = reset cal
 * Power: the side button drives the IP5306 — short press turns on, hold 10 s turns off.
 */

#include <Arduino_GFX_Library.h>
#include <Adafruit_ADS1X15.h>
#include <Wire.h>
#include <Preferences.h>
#include "boot_logo.h"

/* ---------- ESP32-2424S012 pins (verify against your board) ---------- */
#define PIN_TFT_DC    2
#define PIN_TFT_CS    10
#define PIN_TFT_SCK   6
#define PIN_TFT_MOSI  7
#define PIN_TFT_BL    3
#define PIN_TP_SDA    4     // CST816 touch (bit-banged, C3 has one I2C unit)
#define PIN_TP_SCL    5
#define PIN_TP_INT    0
#define PIN_TP_RST    1
// ADS1115 on the 4-pin JST-SH "UART" port: RX pad -> SDA, TX pad -> SCL
#define PIN_ADS_SDA   20
#define PIN_ADS_SCL   21

/* ---------- Measurement settings ---------- */
const float AIR_O2          = 20.9;   // % in dry air
const float BATT_DIVIDER    = 2.0;    // 100k / 100k divider on ADS A2 (set 0 to disable)
const float SENSOR_MIN_MV   = 7.0;    // in air; below = sensor worn out
const float SENSOR_MAX_MV   = 14.5;   // in air; above = suspicious
const float STABLE_BAND_PCT = 0.15;   // "stable": the smoothed reading moved less than this (% O2) over the window...
const float STABLE_LAG_PCT  = 0.10;   // ...and is within this (% O2) of the plain average of the raw samples
const float O2_CAL_PCT      = 100.0;  // O2 % of the gas used for the 2-point cal (e.g. 99.5 for medical O2)
const float LIN_WARN_PCT    = 2.0;    // 2-point linearity: orange beyond +-2 % of ideal...
const float LIN_BAD_PCT     = 5.0;    // ...red beyond +-5 %
const uint32_t CAL_STABLE_MS = 5000;  // a calibration sample captures once the reading has stayed stable this long
const uint32_t CAL_TIMEOUT_MS = 60000; // ...and gives up if it never settles
const uint32_t SAMPLE_MS    = 100;
const int   AVG_N           = 20;     // 2 s rolling window (stability check)
const uint32_t EMA_TAU_MS   = 5000;   // displayed/calibrated mV: exponential average, ~5 s time constant
const float EMA_STEP_MV     = 0.5;    // a sample this far off (or 5 %) is a real change: catch up fast
const float EMA_FAST        = 0.3;
const int   EMA_STEP_N      = 3;      // ...but only after this many in a row, all to the same side (ignores spikes)

/* ---------- Display ---------- */
Arduino_DataBus *bus = new Arduino_ESP32SPI(PIN_TFT_DC, PIN_TFT_CS, PIN_TFT_SCK, PIN_TFT_MOSI, GFX_NOT_DEFINED);
// Quarter turns (0-3). In the T body the USB-C faces you and the sensor points
// away; pick the value that makes the text upright in that orientation.
#define DISPLAY_ROTATION 2
Arduino_GFX *panel   = new Arduino_GC9A01(bus, GFX_NOT_DEFINED, DISPLAY_ROTATION, true /*IPS*/);
Arduino_GFX *gfx     = new Arduino_Canvas(240, 240, panel);   // off-screen buffer -> no flicker

#define C_BG      0x0000
#define C_FG      0xFFFF
#define C_DIM     0x52AA
#define C_ACCENT  0x07FF
#define C_OK      0x07E0
#define C_WARN    0xFD20
#define C_BAD     0xF800

Adafruit_ADS1115 ads;
Preferences prefs;

float calMv     = 0;      // mV reading at AIR_O2
float calO2Mv   = 0;      // optional mV at O2_CAL_PCT (0 = not set; set only by a 2-point cal)
float buf[AVG_N];         // raw mV
float emaBuf[AVG_N];      // smoothed mV, same slots
int   bufIdx = 0, bufCnt = 0;
float mvNow = 0, o2Now = 0;
float battV = 0;
bool  adsOk = false;
enum Screen { SCR_MAIN, SCR_DETAIL, SCR_MENU, SCR_CAL };
Screen screen = SCR_MAIN;
bool  showDetails = false; // tapping the main screen shows the details page before the menu
bool  calTwo = false;      // the running calibration is 2-point
bool  redraw = false;      // draw now instead of waiting for the next 250 ms tick
uint32_t lastTouch = 0;
const uint32_t MENU_TIMEOUT_MS = 30000;   // an untouched menu returns to the main screen
const int SWIPE_PX = 40;                  // horizontal travel that makes a touch a swipe rather than a tap
enum CalStep { CAL_MENU, CAL_AIR, CAL_AIR_OK, CAL_O2, CAL_O2_OK };
CalStep calStep = CAL_MENU;
uint32_t calStart = 0, calStableSince = 0;
uint32_t msgUntil = 0;
char  msg[24] = "";

/* ======================= Minimal bit-bang I2C for CST816 ======================= */
static inline void sdaLow()  { pinMode(PIN_TP_SDA, OUTPUT); digitalWrite(PIN_TP_SDA, LOW); }
static inline void sdaRel()  { pinMode(PIN_TP_SDA, INPUT_PULLUP); }
static inline void sclLow()  { pinMode(PIN_TP_SCL, OUTPUT); digitalWrite(PIN_TP_SCL, LOW); }
static inline void sclRel()  { pinMode(PIN_TP_SCL, INPUT_PULLUP); }
static inline void dly()     { delayMicroseconds(4); }

static void i2cStart() { sdaRel(); sclRel(); dly(); sdaLow(); dly(); sclLow(); }
static void i2cStop()  { sdaLow(); dly(); sclRel(); dly(); sdaRel(); dly(); }
static bool i2cWrite(uint8_t b) {
  for (int i = 7; i >= 0; i--) { (b >> i) & 1 ? sdaRel() : sdaLow(); dly(); sclRel(); dly(); sclLow(); }
  sdaRel(); dly(); sclRel(); dly(); bool ack = !digitalRead(PIN_TP_SDA); sclLow(); return ack;
}
static uint8_t i2cRead(bool ack) {
  uint8_t b = 0; sdaRel();
  for (int i = 0; i < 8; i++) { dly(); sclRel(); dly(); b = (b << 1) | digitalRead(PIN_TP_SDA); sclLow(); }
  ack ? sdaLow() : sdaRel(); dly(); sclRel(); dly(); sclLow(); sdaRel(); return b;
}
static bool touchRead(uint8_t reg, uint8_t *out, int n) {
  i2cStart();
  if (!i2cWrite(0x15 << 1)) { i2cStop(); return false; }
  i2cWrite(reg);
  i2cStart();
  if (!i2cWrite((0x15 << 1) | 1)) { i2cStop(); return false; }
  for (int i = 0; i < n; i++) out[i] = i2cRead(i < n - 1);
  i2cStop();
  return true;
}

// The CST816 reports in the panel's native orientation; turn that into screen coordinates.
static void touchToScreen(int &x, int &y) {
  int t;
  switch (DISPLAY_ROTATION & 3) {
    case 1: t = x; x = y;       y = 239 - t; break;
    case 2: x = 239 - x;        y = 239 - y; break;
    case 3: t = x; x = 239 - y; y = t;       break;
  }
}

/* ============================ Seven-segment digits ============================ */
// segments a..g ; bit0=a ... bit6=g
const uint8_t SEG[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};

void drawSeg7(int x, int y, int w, int h, int t, int d, uint16_t col) {
  int h2 = h / 2;
  uint8_t s = (d < 0) ? 0x40 : SEG[d];   // d<0 -> dash
  auto H = [&](int xx, int yy) { gfx->fillRoundRect(xx + t / 2, yy - t / 2, w - t, t, t / 2, col); };
  auto V = [&](int xx, int yy, int len) { gfx->fillRoundRect(xx - t / 2, yy + t / 2, t, len - t, t / 2, col); };
  if (s & 0x01) H(x, y);
  if (s & 0x02) V(x + w, y, h2);
  if (s & 0x04) V(x + w, y + h2, h2);
  if (s & 0x08) H(x, y + h);
  if (s & 0x10) V(x, y + h2, h2);
  if (s & 0x20) V(x, y, h2);
  if (s & 0x40) H(x, y + h2);
}

// Draws value like "32.4" centred at cx; returns nothing. Shows "--.-" when invalid.
void drawBigNumber(float v, int cx, int y, uint16_t col, bool valid) {
  const int w = 34, h = 70, t = 9, gap = 12;
  int digits[3] = {-1, -1, -1};
  bool hundred = false;
  if (valid) {
    int tenths = (int)lroundf(v * 10);
    tenths = constrain(tenths, 0, 1000);
    if (tenths >= 1000) hundred = true;
    digits[0] = (tenths / 100) % 10; digits[1] = (tenths / 10) % 10; digits[2] = tenths % 10;
  }
  if (hundred) {                       // "100" without decimal
    int total = 3 * w + 2 * gap, x = cx - total / 2;
    drawSeg7(x, y, w, h, t, 1, col); drawSeg7(x + w + gap, y, w, h, t, 0, col); drawSeg7(x + 2 * (w + gap), y, w, h, t, 0, col);
    return;
  }
  int dotW = 14;
  int total = 3 * w + 2 * gap + dotW;
  int x = cx - total / 2;
  if (!valid || digits[0] != 0) drawSeg7(x, y, w, h, t, digits[0], col);     // blank leading zero
  x += w + gap;
  drawSeg7(x, y, w, h, t, digits[1], col);
  x += w + gap / 2;
  gfx->fillCircle(x + dotW / 2, y + h - 1, t / 2 + 1, col);
  x += dotW + gap / 2;
  drawSeg7(x, y, w, h, t, digits[2], col);
}

/* ================================ Helpers ================================ */
void centerTextAt(const char *s, int cx, int y, uint8_t size, uint16_t col) {
  gfx->setTextSize(size);
  gfx->setTextColor(col);
  int w = strlen(s) * 6 * size;
  gfx->setCursor(cx - w / 2, y);
  gfx->print(s);
}
void centerText(const char *s, int y, uint8_t size, uint16_t col) { centerTextAt(s, 120, y, size, col); }

int battPercent(float v) {
  const float tbl[][2] = {{4.20, 100}, {4.10, 90}, {4.00, 80}, {3.90, 66}, {3.80, 52},
                          {3.75, 42}, {3.70, 32}, {3.65, 20}, {3.55, 10}, {3.40, 3}, {3.30, 0}};
  if (v >= tbl[0][0]) return 100;
  for (int i = 1; i < 11; i++)
    if (v >= tbl[i][0])
      return (int)(tbl[i][1] + (v - tbl[i][0]) * (tbl[i - 1][1] - tbl[i][1]) / (tbl[i - 1][0] - tbl[i][0]));
  return 0;
}

bool twoPoint() { return calMv > 0 && calO2Mv > calMv + 1.0; }

float mvToO2(float mv) {
  if (calMv <= 0) return NAN;
  if (twoPoint()) {                                  // two-point line through both cals
    float slope = (O2_CAL_PCT - AIR_O2) / (calO2Mv - calMv);
    return AIR_O2 + (mv - calMv) * slope;
  }
  return mv * AIR_O2 / calMv;                        // galvanic cells are linear through zero
}

// 2-point linearity: the O2/air mV ratio as a % of the ideal ratio (O2_CAL_PCT / AIR_O2).
// 100 % = perfectly proportional; below 100 % = the cell falls off at high O2 (current limiting).
float linearityPct() { return (calO2Mv / calMv) / (O2_CAL_PCT / AIR_O2) * 100.0; }

// R^2 of a straight-line fit through zero, air and O2: (0 %, 0 mV), (AIR_O2, calMv), (O2_CAL_PCT, calO2Mv).
// A galvanic cell gives 0 mV with no O2, so zero is a real third point; with only two points R^2 is always 1.
float calR2() {
  const float x[3] = {0, AIR_O2, O2_CAL_PCT}, y[3] = {0, calMv, calO2Mv};
  float mx = (x[0] + x[1] + x[2]) / 3, my = (y[0] + y[1] + y[2]) / 3, sxy = 0, sxx = 0, syy = 0;
  for (int i = 0; i < 3; i++) { sxy += (x[i] - mx) * (y[i] - my); sxx += (x[i] - mx) * (x[i] - mx); syy += (y[i] - my) * (y[i] - my); }
  return syy > 0 ? sxy * sxy / (sxx * syy) : 0;
}

uint16_t linColor() {
  float dev = fabsf(linearityPct() - 100.0);
  return dev <= LIN_WARN_PCT ? C_OK : dev <= LIN_BAD_PCT ? C_WARN : C_BAD;
}

void flash(const char *s) { strncpy(msg, s, sizeof(msg) - 1); msgUntil = millis() + 2500; }

void saveCal() {
  prefs.putFloat("air", calMv);
  prefs.putFloat("o2", calO2Mv);
}

// Exponential moving average of the sensor mV. Slow (EMA_TAU_MS) to hold the reading steady, but a big
// jump -- changing gas -- switches to EMA_FAST so it doesn't take 15 s to follow. A jump only counts once
// EMA_STEP_N samples in a row are off to the same side, so a noise spike can't kick the reading.
float emaMv = NAN;
int   emaRun = 0;         // consecutive far-off samples: > 0 above the average, < 0 below
void emaAdd(float mv) {
  if (isnan(emaMv)) { emaMv = mv; return; }
  float d = mv - emaMv, a = (float)SAMPLE_MS / EMA_TAU_MS;
  if (fabsf(d) <= max(EMA_STEP_MV, fabsf(emaMv) * 0.05f)) emaRun = 0;
  else if (d > 0) emaRun = emaRun > 0 ? emaRun + 1 : 1;
  else            emaRun = emaRun < 0 ? emaRun - 1 : -1;
  if (abs(emaRun) >= EMA_STEP_N) { a = EMA_FAST; emaRun = emaRun > 0 ? EMA_STEP_N : -EMA_STEP_N; }
  emaMv += a * d;
}

float avgMv() { return isnan(emaMv) ? 0 : emaMv; }

// Settled = the smoothed reading has stopped moving AND agrees with the raw average. The second test is
// needed because a slow filter can look still while it's lagging a real change. mvPerPct = mV per 1 % O2.
bool settled(float mvPerPct) {
  if (bufCnt < AVG_N) return false;
  float lo = 1e9, hi = -1e9, sum = 0;
  for (int i = 0; i < AVG_N; i++) { lo = min(lo, emaBuf[i]); hi = max(hi, emaBuf[i]); sum += buf[i]; }
  return hi - lo < STABLE_BAND_PCT * mvPerPct && fabsf(sum / AVG_N - emaMv) < STABLE_LAG_PCT * mvPerPct;
}

bool isStable() {
  return calMv > 0 && settled(calMv / AIR_O2);
}

// Stability without a calibration: the same limits, relative to the reading itself.
bool isStableRaw() {
  float mv = avgMv();
  return mv > 0.3 && settled(mv / AIR_O2);
}

// 1-point cal in air. Clears any O2 point, so an old O2 point is never paired with a new air point.
bool calibrateAir() {
  float mv = avgMv();
  if (mv < SENSOR_MIN_MV * 0.5) { flash("AIR CAL FAILED"); return false; }
  calMv = mv; calO2Mv = 0; saveCal();
  flash(mv < SENSOR_MIN_MV ? "CAL: WEAK SENSOR" : "CAL 20.9% OK");
  return true;
}

// Second point in O2_CAL_PCT oxygen, after an air cal. Rejects ratios far from ideal (wrong gas or bad air cal).
bool calibrateO2() {
  float mv = avgMv(), ideal = O2_CAL_PCT / AIR_O2;
  if (calMv <= 0)                                     { flash("CAL AIR FIRST"); return false; }
  if (mv < calMv * ideal * 0.8 || mv > calMv * ideal * 1.2) { flash("O2 CAL FAILED: GAS?"); return false; }
  calO2Mv = mv; saveCal(); flash("2-POINT CAL OK");
  return true;
}

void calStartSample(CalStep s) { calStep = s; calStart = millis(); calStableSince = 0; }

/* ================================ Buttons ================================ */
// Three full-width rows; sized to stay inside the gauge ring.
const int BTN_X = 38, BTN_W = 164, BTN_H = 36, BTN_TOP = 72, BTN_PITCH = 42;
int pressedRow = -1;

void drawButton(int row, const char *label, const char *sub) {
  int y = BTN_TOP + row * BTN_PITCH;
  if (row == pressedRow) gfx->fillRoundRect(BTN_X, y, BTN_W, BTN_H, 8, 0x2104);
  gfx->drawRoundRect(BTN_X, y, BTN_W, BTN_H, 8, C_ACCENT);
  gfx->drawRoundRect(BTN_X + 1, y + 1, BTN_W - 2, BTN_H - 2, 7, C_ACCENT);
  if (sub) { centerText(label, y + 5, 2, C_FG); centerText(sub, y + 24, 1, C_DIM); }
  else       centerText(label, y + 11, 2, C_FG);
}

int buttonAt(int x, int y) {
  if (x < BTN_X - 12 || x > BTN_X + BTN_W + 12) return -1;
  for (int r = 0; r < 3; r++) {
    int top = BTN_TOP + r * BTN_PITCH;
    if (y >= top - 3 && y < top + BTN_H + 3) return r;
  }
  return -1;
}

// Runs the calibrate page's sampling steps. A cell creeps toward its final value, so the 2 s window can
// look steady while it's still ~1 % short; requiring CAL_STABLE_MS of continuous stability lets that tail die out.
void calTick() {
  if (calStep != CAL_AIR && calStep != CAL_O2) return;
  uint32_t now = millis(), t = now - calStart;
  bool air = calStep == CAL_AIR;
  if (!isStableRaw()) calStableSince = 0;
  else if (!calStableSince) calStableSince = now;
  if (calStableSince && now - calStableSince >= CAL_STABLE_MS) {
    if (air) calStep = calibrateAir() ? CAL_AIR_OK : CAL_MENU;
    else     calStep = calibrateO2()  ? CAL_O2_OK  : CAL_AIR_OK;
  } else if (t > CAL_TIMEOUT_MS) {
    flash("NOT STABLE: TRY AGAIN");
    calStep = air ? CAL_MENU : CAL_AIR_OK;
  }
}

/* ================================ Drawing ================================ */
void drawCalPage() {
  char l[28];
  centerText("CALIBRATE", 44, 2, C_DIM);
  if (!(calStep == CAL_AIR_OK && calTwo)) { snprintf(l, sizeof l, "%.2f mV", mvNow); centerText(l, 70, 3, C_FG); }
  bool sampling = calStep == CAL_AIR || calStep == CAL_O2;
  if (sampling) {
    bool st = isStableRaw();
    centerText(calStep == CAL_AIR ? "SAMPLING AIR" : "SAMPLING O2", 108, 2, C_FG);
    if (st && calStableSince) {
      snprintf(l, sizeof l, "STABLE: CAPTURE IN %lus", (CAL_STABLE_MS - min(CAL_STABLE_MS, millis() - calStableSince) + 999) / 1000);
      centerText(l, 132, 1, C_OK);
    } else {
      centerText("WAITING FOR STABLE", 132, 1, C_WARN);
    }
    if (calStep == CAL_O2) {
      snprintf(l, sizeof l, "%.2fx AIR (IDEAL %.2f)", mvNow / calMv, O2_CAL_PCT / AIR_O2);
      centerText(l, 148, 1, C_DIM);
    } else {
      centerText("KEEP SENSOR IN FRESH AIR", 148, 1, C_DIM);
    }
    centerText("TAP: CANCEL", 176, 1, C_DIM);
  } else if (calStep == CAL_AIR_OK && calTwo) {
    centerText("AIR SAVED", 70, 2, C_OK);
    snprintf(l, sizeof l, "FLOW %.0f%% O2 OVER SENSOR", O2_CAL_PCT);
    centerText(l, 94, 1, C_ACCENT);
    drawButton(1, "START O2", "WAITS FOR STABLE");
    drawButton(2, "FINISH", "KEEP 1-POINT");
  } else if (calStep == CAL_AIR_OK) {
    centerText("AIR SAVED", 104, 2, C_OK);
    centerText("1-POINT CAL DONE", 126, 1, C_DIM);
    centerText("TAP: FINISH", 176, 1, C_DIM);
  } else if (calStep == CAL_O2_OK) {
    float lin = linearityPct(), dev = fabsf(lin - 100);
    centerText("2-POINT SAVED", 100, 2, C_OK);
    snprintf(l, sizeof l, "LIN %.1f%%", lin);           centerText(l, 124, 2, linColor());
    snprintf(l, sizeof l, "R2 %.4f", calR2());          centerText(l, 146, 1, linColor());
    centerText(dev <= LIN_WARN_PCT ? "SENSOR LINEAR" : dev <= LIN_BAD_PCT ? "MARGINAL: RECHECK" : "NON-LINEAR: REPLACE",
               158, 1, linColor());
    centerText("TAP: FINISH", 176, 1, C_DIM);
  }
}

void drawCalMenu() {
  char l[28];
  centerText("CALIBRATE", 44, 2, C_DIM);
  drawButton(0, "1-POINT", "AIR ONLY");
  snprintf(l, sizeof l, "AIR + %.0f%% O2", O2_CAL_PCT);
  drawButton(1, "2-POINT", l);
  drawButton(2, "BACK", nullptr);
}

// Size-2 text throughout so it reads at arm's length; the battery voltage replaces the % at the top.
void drawDetailPage() {
  char l[28];
  centerText("DETAILS", 46, 2, C_DIM);
  snprintf(l, sizeof l, "%.2f mV", mvNow);
  centerText(l, 68, 3, C_FG);
  if (calMv <= 0) { centerText("NOT CALIBRATED", 110, 2, C_WARN); return; }
  snprintf(l, sizeof l, "AIR %.2f", calMv);
  centerText(l, 104, 2, C_FG);
  if (twoPoint()) {
    snprintf(l, sizeof l, "O2 %.2f", calO2Mv);        centerText(l, 126, 2, C_FG);
    snprintf(l, sizeof l, "LIN %.1f%%", linearityPct()); centerText(l, 148, 2, linColor());
    snprintf(l, sizeof l, "R2 %.4f", calR2());         centerText(l, 170, 2, linColor());
  } else {
    centerText("1-POINT CAL", 132, 2, C_DIM);
  }
}

void drawMenu() {
  centerText("MENU", 44, 2, C_DIM);
  drawButton(0, "CALIBRATE", twoPoint() ? "NOW 2-POINT" : calMv > 0 ? "NOW 1-POINT (AIR)" : "NOT CALIBRATED");
  drawButton(1, showDetails ? "DETAILS: ON" : "DETAILS: OFF", nullptr);
  drawButton(2, "BACK", nullptr);
}

// The ring, battery and page dots stay put while the page content slides between them.
void drawChrome() {
  bool valid = adsOk && calMv > 0 && !isnan(o2Now);

  // outer gauge ring: 0..100 %
  float frac = valid ? constrain(o2Now / 100.0, 0, 1) : 0;
  gfx->fillArc(120, 120, 119, 111, 135, 405, 0x2104);
  if (frac > 0) gfx->fillArc(120, 120, 119, 111, 135, 135 + 270 * frac, isStable() ? C_ACCENT : C_WARN);

  // battery (top)
  if (BATT_DIVIDER > 0 && battV > 2.5) {
    int p = battPercent(battV);
    uint16_t c = p > 25 ? C_OK : (p > 10 ? C_WARN : C_BAD);
    gfx->drawRoundRect(100, 26, 34, 14, 3, C_DIM);
    gfx->fillRect(134, 30, 3, 6, C_DIM);
    gfx->fillRect(102, 28, max(1, 30 * p / 100), 10, c);
    char b[8];
    if (screen == SCR_DETAIL) snprintf(b, sizeof b, "%.2fV", battV);
    else                                   snprintf(b, sizeof b, "%d%%", p);
    gfx->setTextSize(1); gfx->setTextColor(C_DIM); gfx->setCursor(140, 30); gfx->print(b);
  }

  // page dots (not on the calibration screens, which aren't swipeable pages)
  if (screen != SCR_CAL) {
    Screen p[3]; int n = pageList(p);
    for (int i = 0; i < n; i++) {
      int x = 120 - (n - 1) * 5 + i * 10;
      if (p[i] == screen) gfx->fillCircle(x, 218, 2, C_FG);
      else                gfx->drawCircle(x, 218, 2, C_DIM);
    }
  }
}

// Everything inside the ring for the current screen, on a cleared canvas.
void drawContent() {
  gfx->fillScreen(C_BG);
  bool valid = adsOk && calMv > 0 && !isnan(o2Now);
  bool stable = isStable();
  bool sensorWeak = calMv > 0 && calMv < SENSOR_MIN_MV;

  if (screen == SCR_MAIN) {
    centerText("O2", 50, 2, C_DIM);
    drawBigNumber(o2Now, 106, 76, valid ? (sensorWeak ? C_WARN : C_FG) : C_DIM, valid);
    gfx->setTextSize(3); gfx->setTextColor(C_DIM); gfx->setCursor(188, 125); gfx->print("%");   // clear of the last digit, bottoms aligned

    if (valid) {
      char l[24];
      float fo2 = o2Now / 100.0;
      if (fo2 > 0.05) {
        int mod14 = (int)((1.4 / fo2 - 1) * 33.0);
        int mod16 = (int)((1.6 / fo2 - 1) * 33.0);
        // two columns, depth over its PO2, with the label between: narrow enough to stay clear of the ring
        snprintf(l, sizeof l, "%d", max(0, mod14)); centerTextAt(l, 86, 156, 2, C_FG);
        snprintf(l, sizeof l, "%d", max(0, mod16)); centerTextAt(l, 154, 156, 2, C_FG);
        centerTextAt("MOD", 120, 160, 1, C_DIM);
        centerTextAt("@1.4", 86, 176, 1, C_DIM);
        centerTextAt("FT", 120, 176, 1, C_DIM);
        centerTextAt("@1.6", 154, 176, 1, C_DIM);
      }
    }
  } else if (screen == SCR_DETAIL) {
    drawDetailPage();
  } else if (screen == SCR_MENU) {
    drawMenu();
  } else if (calStep == CAL_MENU) {
    drawCalMenu();
  } else {
    drawCalPage();
  }

  // status line
  const char *st; uint16_t sc;
  if (!adsOk)                  { st = "NO ADC";       sc = C_BAD; }
  else if (calMv <= 0)         { st = "NOT CALIBRATED"; sc = C_WARN; }
  else if (mvNow < 0.3)        { st = "NO SENSOR";    sc = C_BAD; }
  else if (sensorWeak)         { st = "SENSOR WEAK";  sc = C_WARN; }
  else if (stable)             { st = "STABLE";       sc = C_OK; }
  else                         { st = "SETTLING";     sc = C_WARN; }
  if (screen >= SCR_MENU)      { st = "";             sc = C_BG; }   // menus and calibration have their own prompts
  if (millis() < msgUntil)     { st = msg;            sc = C_ACCENT; }
  centerText(st, 200, 1, sc);
}

void drawScreen() { drawContent(); drawChrome(); gfx->flush(); }

// Page turn: the old page slides out as the new one slides in from the side (dir +1 = from the right).
// Needs a second 240x240 buffer for the old page, in strips because the heap has no single
// 115 KB block left after the canvas; without it, pages just switch.
const uint32_t SLIDE_MS = 260;
const int SNAP_ROWS = 30, SNAP_N = 240 / SNAP_ROWS;
uint16_t *slideSnap[SNAP_N] = {};
bool slideOk = false;

void allocSlide() {
  slideOk = true;
  for (int i = 0; i < SNAP_N && slideOk; i++) slideOk = (slideSnap[i] = (uint16_t *)malloc(SNAP_ROWS * 240 * 2));
  if (!slideOk) for (int i = 0; i < SNAP_N; i++) { free(slideSnap[i]); slideSnap[i] = nullptr; }
}

void slideTo(Screen to, int dir) {
  if (!slideOk || to == screen) { screen = to; redraw = true; return; }
  uint16_t *fb = ((Arduino_Canvas *)gfx)->getFramebuffer();
  drawContent();
  for (int i = 0; i < SNAP_N; i++) memcpy(slideSnap[i], fb + i * SNAP_ROWS * 240, SNAP_ROWS * 240 * 2);
  screen = to;
  for (uint32_t t0 = millis();;) {
    float p = min(1.0f, (millis() - t0) / (float)SLIDE_MS);
    int off = lroundf(240 * (1 - powf(1 - p, 3)));   // ease out
    drawContent();
    for (int y = 0; y < 240; y++) {
      uint16_t *row = fb + y * 240, *old = slideSnap[y / SNAP_ROWS] + (y % SNAP_ROWS) * 240;
      if (dir > 0) { memmove(row + 240 - off, row, off * 2); memcpy(row, old + off, (240 - off) * 2); }
      else         { memmove(row, row + 240 - off, off * 2); memcpy(row + off, old, (240 - off) * 2); }
    }
    drawChrome();
    gfx->flush();
    if (p >= 1) break;
  }
}

/* ============================== Boot animation ============================== */
// The logo fades in and holds, then cross-fades into the animation. Two versions, picked by edition
// (build with -DEDITION_KYLE, or `pio run -e kyle`, for the second):
//  - Classic (BOOT_NAME ""): two oxygen atoms bond and burst into the gauge ring, then the initials
//    are traced in light, the title types out and BOOT_LINE fades in.
//  - Name (BOOT_NAME set): light shafts sway down through the water, bubbles rise and settle into the
//    name, a glint sweeps across it and the letters fuse into solid strokes. The name then settles
//    where the initials would be (BOOT_INITIALS "") or glides down under them, as the ring sweeps round.
// About 8-11 s in all; a tap skips it.
#ifdef EDITION_KYLE
#define BOOT_INITIALS ""             // the name takes the initials' place
#define BOOT_NAME     "KYLE GOODWIN"
#else
#define BOOT_INITIALS "FSS"          // 1-5 letters or digits ("" with a BOOT_NAME: the name takes their place)
#define BOOT_NAME     ""             // A-Z/0-9, one or two words ("" = classic animation)
#endif
#define BOOT_TITLE    "O2 ANALYZER"
#define BOOT_LINE     "DIVE SAFE"    // small line under the title ("" for none; the name takes it if both are set)
#define BOOT_MS       (strlen(BOOT_NAME) ? 7800 : 5000)
#define LOGO_MS       3000           // logo on screen (fade-in + hold) before the cross-fade starts
#define LOGO_IN_MS    400
#define LOGO_XFADE_MS 800            // overlaps the first LOGO_XFADE_MS of the animation

// Stroke font on a 5 x 9 grid: each point is two digits "xy" (x 0-4 left to right, y 0-8 top to bottom),
// consecutive points are joined, "/" lifts the pen.
static const char *const FONT_AZ[] = {
  "08 00 40 48/04 44", "00 30 41 43 34 04 34 45 47 38 08 00", "41 30 10 01 07 18 38 47", "00 20 42 46 28 08 00",
  "40 00 08 48/04 24", "40 00 08/04 24", "41 30 10 01 07 18 38 47 44 24", "00 08/40 48/04 44", "00 40/20 28/08 48",
  "40 47 38 18 07", "00 08/40 04 48", "00 08 48", "08 00 24 40 48", "08 00 48 40", "10 30 41 47 38 18 07 01 10",
  "08 00 30 41 43 34 04", "10 30 41 47 38 18 07 01 10/26 48", "08 00 30 41 43 34 04 34 48",
  "41 30 10 01 03 14 34 45 47 38 18 07", "00 40/20 28", "00 07 18 38 47 40", "00 28 40", "00 08 24 48 40",
  "00 48/40 08", "00 24/40 24 28", "00 40 08 48"
};
static const char *const FONT_09[] = {
  "10 30 41 47 38 18 07 01 10", "10 20 28", "01 10 30 41 43 08 48", "01 10 30 41 43 34 14 34 45 47 38 18 07",
  "00 04 44/40 48", "40 00 04 34 45 47 38 08", "41 30 10 01 07 18 38 47 45 34 04", "00 40 28",
  "10 30 41 43 34 14 03 01 10 14 34 45 47 38 18 07 05 14", "44 14 03 01 10 30 41 47 38 18 07"
};

static inline uint16_t rgb565(int r, int g, int b) { return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3); }
static uint16_t mix565(uint16_t a, uint16_t b, float f) {
  if (f <= 0) return a;
  if (f >= 1) return b;
  int ar = (a >> 11) & 31, ag = (a >> 5) & 63, ab = a & 31, br = (b >> 11) & 31, bg = (b >> 5) & 63, bb = b & 31;
  return ((int)(ar + (br - ar) * f) << 11) | ((int)(ag + (bg - ag) * f) << 5) | (int)(ab + (bb - ab) * f);
}
static inline float clamp01(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }
static inline float ramp(float t, float t0, float t1) { return clamp01((t - t0) / (t1 - t0)); }
static inline float easeOut(float x) { x = 1 - x; return 1 - x * x * x; }
static uint32_t hash32(uint32_t x) {
  x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b; x ^= x >> 16; return x;
}
static const char *glyph(char c) {
  if (c >= 'a' && c <= 'z') c -= 32;
  if (c >= 'A' && c <= 'Z') return FONT_AZ[c - 'A'];
  if (c >= '0' && c <= '9') return FONT_09[c - '0'];
  return "";
}

// Draw the first `prog` (0..1) of a glyph with a round pen of radius r inside box x, y, w, h.
// Returns the length drawn; the pen tip goes to *tx, *ty. Pass draw=false to only measure.
static float traceGlyph(const char *g, float x, float y, float w, float h, float prog, int r, uint16_t col,
                        float *tx, float *ty, bool draw = true) {
  float left = prog, px = 0, py = 0, done = 0;
  const float step = max(1.0f, r * 0.5f);
  bool pen = false;
  for (int i = 0; g[i];) {
    if (g[i] == '/') { pen = false; i++; continue; }
    if (g[i] == ' ') { i++; continue; }
    float qx = x + (g[i] - '0') * w / 4, qy = y + (g[i + 1] - '0') * h / 8;
    i += 2;
    if (pen) {
      if (left <= 0) break;
      float L = hypotf(qx - px, qy - py), run = min(L, left);
      if (draw) {
        for (float s = 0; s < run; s += step)
          gfx->fillCircle(lroundf(px + (qx - px) * s / L), lroundf(py + (qy - py) * s / L), r, col);
        *tx = px + (qx - px) * run / L; *ty = py + (qy - py) * run / L;
        gfx->fillCircle(lroundf(*tx), lroundf(*ty), r, col);
      }
      left -= L; done += run;
    }
    px = qx; py = qy; pen = true;
  }
  return done;
}
static void traceGlyphFrac(const char *g, float x, float y, float w, float h, float frac, int r, uint16_t col,
                           float *tx, float *ty) {
  float total = traceGlyph(g, x, y, w, h, 1e9, r, col, tx, ty, false);
  traceGlyph(g, x, y, w, h, frac * total, r, col, tx, ty);
}
static void sparkle(int x, int y, int s, uint16_t col) {
  gfx->fillRect(x - s, y, 2 * s + 1, 1, col);
  gfx->fillRect(x, y - s, 1, 2 * s + 1, col);
  if (s > 2) gfx->fillRect(x - 1, y - 1, 3, 3, col);
}
static void typeText(const char *s, int y, uint8_t size, uint16_t col, int n) {
  gfx->setTextSize(size); gfx->setTextColor(col);
  gfx->setCursor(120 - (int)strlen(s) * 6 * size / 2, y);
  for (int i = 0; s[i] && i < n; i++) gfx->print(s[i]);
}

static const uint16_t B_WHITE = 0xFFFF, B_GLOW = 0x022C /* rgb565(0, 70, 96) */, B_DEEP = 0x0022 /* rgb565(0, 4, 18) */;

static void bootFinale(float t, const char *line);

void drawBootClassic(uint32_t t) {
  const uint16_t WHITE = B_WHITE, DEEP = B_DEEP, SHALLOW = rgb565(0, 46, 78);
  const float fadeIn = ramp(t, 0, 500);

  // 1. Water: vertical gradient, lighter at the surface
  for (int y = 0; y < 240; y += 6) gfx->fillRect(0, y, 240, 6, mix565(0, mix565(SHALLOW, DEEP, y / 240.0f), fadeIn));

  // 2. Rising bubbles
  for (int i = 0; i < 18; i++) {
    uint32_t h = hash32(i * 7919 + 17);
    int r = 2 + h % 5, speed = 30 + (h >> 8) % 50;
    float y = 250 - fmodf(t * speed / 1000.0f + (h >> 16) % 260, 270);
    float x = 20 + (h >> 4) % 200 + 5 * sinf(t * 0.004f + i);
    uint16_t c = mix565(DEEP, rgb565(80, 170, 200), fadeIn * (0.35f + 0.65f * (y / 240)));
    gfx->drawCircle(lroundf(x), lroundf(y), r, c);
    gfx->fillRect(lroundf(x - r / 2.0f), lroundf(y - r / 2.0f), 1, 1, WHITE);
  }

  // 3. Two oxygen atoms drift in and bond: O + O -> O2
  if (t < 1250) {
    float a = easeOut(ramp(t, 100, 950)), pulse = ramp(t, 950, 1250);
    for (int k = -1; k <= 1; k += 2) {
      int x = lroundf(120 + k * (13 + 125 * (1 - a))), y = lroundf(120 + k * 40 * (1 - a) * (1 - a));
      int r = 16 + pulse * 6;
      gfx->fillCircle(x, y, r, mix565(rgb565(0, 60, 80), WHITE, pulse));
      gfx->drawCircle(x, y, r, C_ACCENT);
      gfx->setTextSize(2); gfx->setTextColor(mix565(WHITE, C_ACCENT, pulse));
      gfx->setCursor(x - 5, y - 7); gfx->print("O");
    }
  }
  // 4. ...and burst into a shock ring
  if (t >= 1200 && t < 1800) {
    float f = ramp(t, 1200, 1800);
    int rr = lroundf(20 + 96 * easeOut(f));
    uint16_t c = mix565(mix565(WHITE, C_ACCENT, f), DEEP, f * f);
    for (int d = 0; d < 3; d++) gfx->drawCircle(120, 120, rr - d, c);
  }

  bootFinale(t, BOOT_LINE);

  // 9. Iris closes to black
  float iris = ramp(t, BOOT_MS - 550, BOOT_MS);
  if (iris > 0) gfx->fillArc(120, 120, 121, max(1, (int)lroundf(121 * (1 - iris * iris))), 0, 360, C_BG);
}

// Ring sweep, initials, title and the optional small line: steps 5-8, on the classic animation's clock.
static void bootFinale(float t, const char *line) {
  const uint16_t WHITE = B_WHITE, GLOW = B_GLOW, DEEP = B_DEEP;

  // 5. Gauge ring sweeps round from the top, ticks light up behind it
  if (t >= 1500) {
    float p = easeOut(ramp(t, 1500, 2500));
    gfx->fillArc(120, 120, 119, 113, 0, 360, rgb565(0, 30, 44));
    gfx->fillArc(120, 120, 119, 113, 270, 270 + 360 * p, C_ACCENT);
    for (int k = 0; k < 60 && k * 6 <= 360 * p; k++) {
      float ang = (270 + k * 6) * DEG_TO_RAD, ca = cosf(ang), sa = sinf(ang);
      int r0 = k % 5 ? 107 : 103;
      gfx->drawLine(lroundf(120 + r0 * ca), lroundf(120 + r0 * sa), lroundf(120 + 109 * ca), lroundf(120 + 109 * sa),
                    k % 5 ? C_DIM : C_ACCENT);
    }
    if (p < 1) {
      float ang = (270 + 360 * p) * DEG_TO_RAD;
      gfx->fillCircle(lroundf(120 + 116 * cosf(ang)), lroundf(120 + 116 * sinf(ang)), 5, WHITE);
    }
  }

  // 6. The initials are traced in light, one after the other
  const char *ini = BOOT_INITIALS;
  int n = strlen(ini), cw = 40, gap = 14;
  if (n * cw + (n - 1) * gap > 172) { gap = 10; cw = (172 - (n - 1) * gap) / n; }
  int chh = min(66, (int)(cw * 1.65f)), pen = max(3, cw * 5 / 40);
  int x0 = 120 - (n * cw + (n - 1) * gap) / 2, y0 = 118 - chh;
  const uint32_t LT0 = 1700, LSTEP = 320, LDUR = 800;
  for (int pass = 0; pass < 2; pass++) {
    for (int i = 0; i < n; i++) {
      float prog = easeOut(ramp(t, LT0 + i * LSTEP, LT0 + i * LSTEP + LDUR));
      if (prog <= 0) continue;
      uint32_t done = LT0 + i * LSTEP + LDUR;
      int x = x0 + i * (cw + gap);
      float tx = -1, ty = -1;
      if (pass == 0) {
        traceGlyphFrac(glyph(ini[i]), x + pen, y0 + pen, cw - 2 * pen, chh - 2 * pen, prog, pen + 4, GLOW, &tx, &ty);
      } else {
        uint16_t col = mix565(WHITE, C_ACCENT, ramp(t, done, done + 600));
        traceGlyphFrac(glyph(ini[i]), x + pen, y0 + pen, cw - 2 * pen, chh - 2 * pen, prog, pen, col, &tx, &ty);
        if (prog < 1 && tx >= 0) {
          gfx->fillCircle(lroundf(tx), lroundf(ty), pen + 2, WHITE);
          sparkle(lroundf(tx), lroundf(ty), pen + 6, WHITE);
        }
      }
    }
  }

  // 7. Twinkles around the letters once they're finished
  const uint32_t tDone = LT0 + (n - 1) * LSTEP + LDUR;
  for (int i = 0; i < 7 && n > 0; i++) {
    uint32_t h = hash32(i * 104729 + 3);
    float st = (float)tDone - 200 + h % 900, life = ramp(t, st, st + 500);
    if (life <= 0 || life >= 1) continue;
    int s = lroundf(1 + 5 * sinf(life * PI));
    sparkle(x0 - 6 + (h >> 8) % (n * cw + (n - 1) * gap + 12), y0 - 8 + (h >> 20) % (chh + 16), s, WHITE);
  }

  // 8. Title types itself out, then the dedication line fades in
  const uint32_t TT = tDone + 100;
  int len = strlen(BOOT_TITLE);
  int typed = ramp(t, TT, TT + len * 45) * len;
  if (typed > 0) typeText(BOOT_TITLE, 136, 2, C_FG, typed);
  if (typed > 0 && typed < len && (((int)t / 80) & 1)) gfx->fillRect(120 - len * 6 + typed * 12, 136, 10, 14, C_ACCENT);
  float lineF = ramp(t, TT + len * 45, TT + len * 45 + 500);
  if (strlen(line) && lineF > 0) typeText(line, 162, 1, mix565(DEEP, C_FG, lineF * 0.7f), 99);
}

/* ---- Name animation (BOOT_NAME) ---- */
// Each letter has a big box (the name on two lines, centre screen) and a small one (one line, under the title).
struct BootLetter { const char *g; float bx, by, bw, bh, sx, sy, sw, sh; };
struct BootDot { int16_t x, y; };
static BootLetter bootL[28];
static BootDot bootD[360];
static int bootLN = 0, bootDN = 0;
static float nameTop = 0, nameGlintY = 167;

// Dots every `sp` px along a glyph's strokes, for the bubbles to settle on.
static void sampleGlyph(const char *g, float x, float y, float w, float h, float sp) {
  float px = 0, py = 0, carry = 0;
  bool pen = false;
  for (int i = 0; g[i];) {
    if (g[i] == '/') { pen = false; i++; continue; }
    if (g[i] == ' ') { i++; continue; }
    float qx = x + (g[i] - '0') * w / 4, qy = y + (g[i + 1] - '0') * h / 8;
    i += 2;
    if (!pen) carry = 0;
    else {
      float L = hypotf(qx - px, qy - py), d = carry;
      for (; d <= L && bootDN < 360; d += sp) bootD[bootDN++] = {(int16_t)lroundf(px + (qx - px) * d / max(L, 0.01f)),
                                                                (int16_t)lroundf(py + (qy - py) * d / max(L, 0.01f))};
      carry = d - L;
    }
    px = qx; py = qy; pen = true;
  }
}

static void layoutName() {
  const char *name = BOOT_NAME;
  int len = strlen(name), sp = len;
  for (int i = 0; i < len; i++) if (name[i] == ' ') { sp = i; break; }
  int n1 = sp, n2 = max(0, len - sp - 1);
  // big: line 1 up to 32 px per letter in 150 px, line 2 up to 26 px in 176 px; gaps are 0.3 of a letter
  float cw1 = min(32.0f, 150 / (n1 + (n1 - 1) * 0.3f)), cw2 = n2 ? min(26.0f, 176 / (n2 + (n2 - 1) * 0.3f)) : 0;
  float h1 = cw1 * 1.6f, h2 = cw2 * 1.6f, gapY = n2 ? 14 : 0;
  nameTop = 116 - (h1 + gapY + h2) / 2;
  // small: one line under the title, the space as one letter's gap
  float cws = min(10.0f, 168 / (len + (len - 1) * 0.4f)), hs = cws * 1.6f, xs = 120 - (len * cws + (len - 1) * cws * 0.4f) / 2;
  // with no initials the name keeps its two lines, shrunk into the initials' place above the title
  const bool keep = !strlen(BOOT_INITIALS);
  const float K = 0.72f, top = 46;
  nameGlintY = keep ? top + (h1 + gapY + h2) * K / 2 : 167;
  bootLN = 0; bootDN = 0;
  for (int i = 0; i < len && bootLN < 28; i++) {
    if (name[i] == ' ') continue;
    bool second = i > sp;
    int k = second ? i - sp - 1 : i, n = second ? n2 : n1;
    float cw = second ? cw2 : cw1, h = second ? h2 : h1;
    BootLetter &L = bootL[bootLN++];
    L.g = glyph(name[i]);
    L.bw = cw; L.bh = h;
    L.bx = 120 - (n * cw + (n - 1) * cw * 0.3f) / 2 + k * cw * 1.3f;
    L.by = second ? nameTop + h1 + gapY : nameTop;
    if (keep) { L.sw = cw * K; L.sh = h * K; L.sx = 120 + (L.bx - 120) * K; L.sy = top + (L.by - nameTop) * K; }
    else      { L.sw = cws; L.sh = hs; L.sx = xs + i * cws * 1.4f; L.sy = 160; }
    sampleGlyph(L.g, L.bx + 3, L.by + 3, L.bw - 6, L.bh - 6, 5);
  }
}

// Sunlit water: a depth gradient with light shafts that sway and fade on the way down.
static void bootWater(float t, float fadeIn) {
  const uint16_t SHALLOW = rgb565(0, 52, 88), LIGHT = rgb565(120, 210, 235);
  for (int y = 0; y < 240; y += 3) {
    float depth = y / 240.0f;
    uint16_t base = mix565(0, mix565(SHALLOW, B_DEEP, depth), fadeIn);
    gfx->fillRect(0, y, 240, 3, base);
    float fall = (1 - depth) * (1 - depth) * fadeIn;
    for (int k = 0; k < 4; k++) {
      float cx = 30 + k * 58 + 16 * sinf(t * 0.0007f + k * 1.7f) + y * 0.32f;
      float hw = 5 + y * 0.07f + 3 * sinf(t * 0.0011f + k);
      float I = fall * (0.22f + 0.12f * sinf(t * 0.0013f + k * 2.1f));
      gfx->fillRect(lroundf(cx - hw * 1.8f), y, lroundf(hw * 3.6f), 3, mix565(base, LIGHT, I * 0.45f));
      gfx->fillRect(lroundf(cx - hw), y, lroundf(hw * 2), 3, mix565(base, LIGHT, I));
    }
  }
}

static void drawName(float m, int pen, uint16_t col, uint16_t glow) {
  float e = m * m * (3 - 2 * m);                     // smoothstep from the big layout to the small one
  for (int i = 0; i < bootLN; i++) {
    const BootLetter &L = bootL[i];
    float x = L.bx + (L.sx - L.bx) * e, y = L.by + (L.sy - L.by) * e, w = L.bw + (L.sw - L.bw) * e, h = L.bh + (L.sh - L.bh) * e;
    float in = 3 - 2 * e, tx, ty;                    // the bubbles' inset, easing to the small pen's
    if (glow) traceGlyph(L.g, x + in, y + in, w - 2 * in, h - 2 * in, 1e9, pen + 2, glow, &tx, &ty);
    traceGlyph(L.g, x + in, y + in, w - 2 * in, h - 2 * in, 1e9, pen, col, &tx, &ty);
  }
}

void drawBootName(uint32_t t) {
  const uint16_t WHITE = B_WHITE, DEEP = B_DEEP, BUBBLE = rgb565(110, 190, 215);
  const uint32_t T_GLINT = 2500, T_SOLID = 2800, T_MOVE = 3300, T_MOVED = 4000, SHIFT = 2300, T_GLINT2 = 6300;
  if (t == 0 || !bootLN) layoutName();
  bootWater(t, ramp(t, 0, 500));

  // ambient bubbles behind everything
  for (int i = 0; i < 10; i++) {
    uint32_t h = hash32(i * 7919 + 17);
    int r = 1 + h % 3, speed = 25 + (h >> 8) % 40;
    float y = 250 - fmodf(t * speed / 1000.0f + (h >> 16) % 260, 270), x = 20 + (h >> 4) % 200 + 4 * sinf(t * 0.004f + i);
    gfx->drawCircle(lroundf(x), lroundf(y), r, mix565(DEEP, BUBBLE, 0.5f * ramp(t, 0, 500)));
  }

  // 1. Bubbles rise and settle into the name; a glint of light sweeps across it
  if (t < T_SOLID + 400) {
    float fade = ramp(t, T_SOLID, T_SOLID + 400), gx = -60 + 380 * ramp(t, T_GLINT, T_GLINT + 600);
    for (int i = 0; i < bootDN; i++) {
      uint32_t h = hash32(i * 2654435761u + 99);
      float sx = 20 + h % 200, sy = 250 + (h >> 8) % 150;
      float ta = 500 + (h >> 16) % 1500 + (bootD[i].y - nameTop) * 3, p = ramp(t, ta - 1200, ta);
      if (p <= 0) continue;
      float e = p < 0.5f ? 2 * p * p : 1 - 2 * (1 - p) * (1 - p);
      float x = sx + (bootD[i].x - sx) * e + 10 * sinf(t * 0.006f + i) * (1 - e), y = sy + (bootD[i].y - sy) * e;
      if (p < 1) { gfx->drawCircle(lroundf(x), lroundf(y), lroundf(2 + 2 * (1 - e)), mix565(BUBBLE, WHITE, e)); continue; }
      uint16_t c = mix565(WHITE, C_ACCENT, ramp(t, ta, ta + 500));
      float d = fabsf(x - gx + (y - 120) * 0.4f);
      if (d < 18) c = mix565(c, WHITE, 1 - d / 18);
      c = mix565(c, DEEP, fade);
      gfx->fillCircle(lroundf(x), lroundf(y), d < 9 ? 3 : 2, c);
    }
    if (t >= T_GLINT && t < T_GLINT + 600) sparkle(lroundf(gx), lroundf(nameTop + 10 + 0.3f * (gx - 60)), 7, WHITE);
  }

  // 2. The dots fuse into solid strokes, then the name glides down under the title
  if (t >= T_SOLID) {
    float f = ramp(t, T_SOLID, T_SOLID + 400), m = ramp(t, T_MOVE, T_MOVED);
    int pen = strlen(BOOT_INITIALS) ? lroundf(2 - m) : 2;
    uint16_t col = mix565(mix565(B_GLOW, WHITE, f), C_ACCENT, m);
    drawName(m, pen, col, mix565(DEEP, B_GLOW, f * (1 - 0.5f * m)));
    // a last glint along the finished line
    if (t >= T_GLINT2 && t < T_GLINT2 + 700) {
      float gx = 30 + 180 * ramp(t, T_GLINT2, T_GLINT2 + 700);
      sparkle(lroundf(gx), lroundf(nameGlintY), lroundf(2 + 4 * sinf(PI * ramp(t, T_GLINT2, T_GLINT2 + 700))), WHITE);
    }
  }

  // 3. Ring, initials and title, as in the classic animation; the small line only if the name isn't there
  if (t >= SHIFT + 1500) bootFinale(t - SHIFT, strlen(BOOT_INITIALS) ? "" : BOOT_LINE);

  float iris = ramp(t, BOOT_MS - 550, BOOT_MS);
  if (iris > 0) gfx->fillArc(120, 120, 121, max(1, (int)lroundf(121 * (1 - iris * iris))), 0, 360, C_BG);
}

void drawBootFrame(uint32_t t) {
  if (strlen(BOOT_NAME)) drawBootName(t);
  else                   drawBootClassic(t);
}

static bool fingerDown() {
  uint8_t d[1];
  return digitalRead(PIN_TP_INT) == LOW && touchRead(0x02, d, 1) && d[0] > 0;
}

// Blend the logo over what's in the canvas: f = 1 shows only the logo, f = 0 leaves the canvas.
static void blendLogo(float f) {
  uint16_t *fb = ((Arduino_Canvas *)gfx)->getFramebuffer();
  int w = lroundf(clamp01(f) * 256);
  if (w == 0) return;
  for (int i = 0; i < BOOT_LOGO_W * BOOT_LOGO_H; i++) {
    uint16_t a = BOOT_LOGO[i], b = fb[i];
    int r = (((a >> 11) & 31) * w + ((b >> 11) & 31) * (256 - w)) >> 8;
    int g = (((a >> 5) & 63) * w + ((b >> 5) & 63) * (256 - w)) >> 8;
    int bl = ((a & 31) * w + (b & 31) * (256 - w)) >> 8;
    fb[i] = (r << 11) | (g << 5) | bl;
  }
}

void bootAnimation() {
  uint32_t t0 = millis();
  for (uint32_t t = 0; t < LOGO_MS + BOOT_MS; t = millis() - t0) {
    if (t > 400 && fingerDown()) break;          // tap to skip
    if (t < LOGO_MS) {
      gfx->fillScreen(C_BG);
      blendLogo(ramp(t, 0, LOGO_IN_MS));
    } else {
      drawBootFrame(t - LOGO_MS);
      blendLogo(1 - ramp(t, LOGO_MS, LOGO_MS + LOGO_XFADE_MS));
    }
    gfx->flush();
  }
  for (uint32_t w = millis(); fingerDown() && millis() - w < 3000;) delay(20);   // don't let the skip tap open the menu
  gfx->fillScreen(C_BG); gfx->flush();
}

/* ============================== Setup / loop ============================== */
void setup() {
  Serial.begin(115200);
  pinMode(PIN_TFT_BL, OUTPUT); digitalWrite(PIN_TFT_BL, HIGH);

  gfx->begin(40000000);
  allocSlide();
  Serial.printf("slide buffer %s, free heap %u, largest block %u\n", slideOk ? "ok" : "FAILED",
                ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  gfx->fillScreen(C_BG); gfx->flush();

  pinMode(PIN_TP_RST, OUTPUT); digitalWrite(PIN_TP_RST, LOW); delay(10); digitalWrite(PIN_TP_RST, HIGH); delay(50);
  pinMode(PIN_TP_INT, INPUT_PULLUP);
  sdaRel(); sclRel();

  bootAnimation();

  Wire.begin(PIN_ADS_SDA, PIN_ADS_SCL, 400000);
  adsOk = ads.begin(0x48, &Wire);
  ads.setDataRate(RATE_ADS1115_32SPS);

  prefs.begin("o2cal", false);
  calMv   = prefs.getFloat("air", 0);
  calO2Mv = prefs.getFloat("o2", 0);
  showDetails = prefs.getBool("det", false);
}

// The swipeable pages, left to right. The details page is there only when turned on.
int pageList(Screen *p) {
  int n = 0;
  p[n++] = SCR_MAIN;
  if (showDetails) p[n++] = SCR_DETAIL;
  p[n++] = SCR_MENU;
  return n;
}

// dir +1 = finger moved left (next page), -1 = finger moved right (previous page). No wrap-around.
void onSwipe(int dir) {
  if (screen == SCR_CAL) { if (calStep == CAL_MENU && dir < 0) slideTo(SCR_MENU, -1); return; }
  Screen p[3]; int n = pageList(p);
  for (int i = 0; i < n; i++)
    if (p[i] == screen && i + dir >= 0 && i + dir < n) { slideTo(p[i + dir], dir); return; }
}

// A tap acts on release, on the button it started on (so sliding off cancels it).
void onTap(int row) {
  if (screen == SCR_MAIN || screen == SCR_DETAIL) return;   // these pages change by swiping
  if (screen == SCR_MENU) {
    if (row == 0) { calStep = CAL_MENU; slideTo(SCR_CAL, 1); }
    if (row == 1) { showDetails = !showDetails; prefs.putBool("det", showDetails); }
    if (row == 2) slideTo(SCR_MAIN, -1);
    return;
  }
  switch (calStep) {
    case CAL_MENU:
      if (row == 0 || row == 1) { calTwo = row == 1; calStartSample(CAL_AIR); }
      if (row == 2) slideTo(SCR_MENU, -1);
      break;
    case CAL_AIR: calStep = CAL_MENU;   break;      // cancel, nothing changed
    case CAL_O2:  calStep = CAL_AIR_OK; break;      // cancel, keep the air cal
    case CAL_AIR_OK:
      if (!calTwo)       screen = SCR_MAIN;
      else if (row == 1) calStartSample(CAL_O2);
      else if (row == 2) screen = SCR_MAIN;
      break;
    case CAL_O2_OK: screen = SCR_MAIN; break;
  }
}

void handleTouch() {
  static bool down = false;
  static uint32_t downAt = 0;
  static int x = 0, y = 0, sx = 0, sy = 0;
  uint8_t d[5];
  // CST816 sleeps between touches; INT goes low while touched/updating
  if (digitalRead(PIN_TP_INT) == HIGH && !down) return;
  if (!touchRead(0x02, d, 5)) { if (down) { down = false; pressedRow = -1; } return; }
  bool finger = d[0] > 0;
  if (finger) {
    x = ((d[1] & 0x0F) << 8) | d[2]; y = ((d[3] & 0x0F) << 8) | d[4];
    touchToScreen(x, y);
  }
  if (finger && !down) {
    down = true; downAt = millis(); lastTouch = downAt; sx = x; sy = y;
    pressedRow = buttonAt(x, y); redraw = true;
  } else if (!finger && down) {
    down = false;
    int row = pressedRow;
    pressedRow = -1; redraw = true; lastTouch = millis();
    int dx = x - sx, dy = y - sy;
    if (abs(dx) >= SWIPE_PX && abs(dx) > 2 * abs(dy)) {
      Serial.printf("swipe dx=%d dy=%d\n", dx, dy);
      onSwipe(dx < 0 ? 1 : -1);
      return;
    }
    Serial.printf("tap x=%d y=%d row=%d\n", x, y, row);
    if (row >= 0 && buttonAt(x, y) != row) return;   // slid off the button
    if (millis() - downAt < 1500) onTap(row);
  }
}

void loop() {
  static uint32_t tSample = 0, tDraw = 0;

  handleTouch();
  calTick();
  bool idleMenu = screen == SCR_MENU || (screen == SCR_CAL && calStep == CAL_MENU);
  if (idleMenu && millis() - lastTouch > MENU_TIMEOUT_MS) { screen = SCR_MAIN; redraw = true; }

  if (millis() - tSample >= SAMPLE_MS) {
    tSample = millis();
    if (adsOk) {
      ads.setGain(GAIN_SIXTEEN);                       // ±256 mV, 7.8 µV/LSB
      float mv = ads.computeVolts(ads.readADC_Differential_0_1()) * 1000.0;
      emaAdd(mv);
      buf[bufIdx] = mv; emaBuf[bufIdx] = emaMv;
      bufIdx = (bufIdx + 1) % AVG_N; if (bufCnt < AVG_N) bufCnt++;
      mvNow = avgMv();
      o2Now = mvToO2(mvNow);

      if (BATT_DIVIDER > 0) {
        static int bdiv = 0;
        if (++bdiv >= 100) {                           // every 10 s
          bdiv = 0;
          ads.setGain(GAIN_ONE);
          float vb = ads.computeVolts(ads.readADC_SingleEnded(2)) * BATT_DIVIDER;
          battV = battV < 1 ? vb : battV * 0.8 + vb * 0.2;
          // Switching the ADC's input to the ~2 V battery divider leaves charge on its sampling
          // capacitor, which it dumps into the weak O2 cell on the next conversion. Do one
          // throwaway conversion on the sensor so that disturbance never reaches the average.
          ads.setGain(GAIN_SIXTEEN);
          ads.readADC_Differential_0_1();
        }
      }
    }
  }

  if (Serial.available()) {
    char c = Serial.read();
    if (c == 'c') calibrateAir();
    if (c == 'o') calibrateO2();
    if (c == 'r') { calMv = 0; calO2Mv = 0; saveCal(); flash("CAL RESET"); }
  }

  if (redraw) { redraw = false; drawScreen(); }
  if (millis() - tDraw >= 250) {
    tDraw = millis();
    drawScreen();
    Serial.printf("mV=%.3f O2=%.2f%% batt=%.2fV stable=%d\n", mvNow, o2Now, battV, isStable());
  }
}
