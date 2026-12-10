#include "clock_app.h"

#include <Arduino.h>

#if defined(FIRMWARE_MODE_APP)

#include "battery.h"
#include "bl_ctrl.h"
#include "bme_sensor.h"
#include "board_pins.h"
#include "climate_history_fetch.h"
#include "data_ingest.h"
#include "light_sensor.h"
#include "market_fetch.h"
#include "moisture_readings_fetch.h"
#include "power_policy.h"
#include "time_sync.h"
#include "weather_fetch.h"
#include "wifi_config.h"

#include <lvgl.h>
#include <TFT_eSPI.h>
#include <ui.h>
#include <esp_sleep.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <math.h>
#include <sys/time.h>

static const uint16_t kScreenW = 240;
static const uint16_t kScreenH = 320;
static const uint32_t kNtpWaitMs = 15000;
static const uint32_t kBootConfigMs = 1UL * 60UL * 1000UL; // portal window
static const uint32_t kDailySyncMs = 24UL * 60UL * 60UL * 1000UL;
static const uint32_t kClimateUiMs = 5000; // refresh ui_temp / ui_humid
static const uint32_t kLuxBlMs = 3000; // scan frequency for ambient sensor (VEML7700)
static const uint32_t kMarketPageMs = 2000; // one stock quote at a time
static const uint32_t kProgressAnimMs = 500;
static const uint32_t kCreepIntervalMs = 60;
static const uint32_t kTouchDebounceMs = 50;

// Partial LVGL buffer — keep size tied to width only so a taller panel
// does not steal BSS from Wi‑Fi / TLS (Naver HTTPS market fetch).
// Arduino-ESP32 4.x needs ~0.5KB more DRAM than 2.x; 22 lines keeps link room.
static const uint16_t kDrawBufPixels = kScreenW * 22;
static lv_disp_draw_buf_t draw_buf;
static lv_color_t buf[kDrawBufPixels];
static TFT_eSPI tft = TFT_eSPI(kScreenW, kScreenH);
static bool onHomeScreen = false;
static bool onChartScreen = false;
static bool onMoistureChartScreen = false;

// Chart series buffers (SquareLine placeholders are too short).
static lv_coord_t chartDailyT[CLIMATE_HISTORY_DAILY_N];
static lv_coord_t chartDailyRh[CLIMATE_HISTORY_DAILY_N];
static lv_coord_t chartMonthlyT[CLIMATE_HISTORY_MONTHLY_MAX];
static lv_coord_t chartMonthlyRh[CLIMATE_HISTORY_MONTHLY_MAX];
static lv_coord_t chartMoisturePct[MOISTURE_READINGS_MAX];
static lv_chart_series_t *chart1Temp = nullptr;
static lv_chart_series_t *chart1Rh = nullptr;
static lv_chart_series_t *chart2Temp = nullptr;
static lv_chart_series_t *chart2Rh = nullptr;
static lv_chart_series_t *chart3Moisture = nullptr;
static bool chartSeriesBound = false;
static bool moistureChartSeriesBound = false;
// Moisture X tick mapping (shared by applyMoistureXAxis + onChartXTickLabel).
static uint8_t moistureXMajorCnt = 2;
static uint8_t moistureXSlotCount = 1; // daySpan or distinct-hour slots
static bool moistureXHourMode = false;

static uint32_t bootConfigUntilMs = 0;
static uint32_t nextNtpSyncMs = 0;
static uint32_t nextClimateUiMs = 0;
static uint32_t nextLuxBlMs = 0;
static uint32_t nextMarketPageMs = 0;
static const uint32_t kMoistureBannerMs = 2UL * 60UL * 1000UL; // show 2 min per fetch
static uint32_t moistureBannerUntilMs = 0;
static bool moistureBannerInWarn = false;
static bool moistureBannerDismissed = false;
static int moistureBannerBlinkPhase = -1; // -1 unset; 0 off; 1 on
static size_t marketPageIndex = 0;
static bool bootConfigOpen = false;
static int loadingCreepCeiling = 0;
static uint32_t lastCreepMs = 0;
static bool idleSleepActive = false;
static bool touchPrevHigh = false;
static uint32_t touchStableSinceMs = 0;
static bool touchStableHigh = false;

static void setBacklight(bool on) { blCtrlSetOn(on); }
static void lvglPump();
static void showHome();
static void showChart();
static void showMoistureChart();
static void updateMoistureBannerUi();
static bool serviceMoistureBannerBlink();
static uint8_t fitMoistureYAxis(int16_t *yMin, int16_t *yMax);
static uint8_t countMoistureDistinctHours(void);
static int moistureIndexForDaySlot(int daySlot);
static int moistureIndexForHourSlot(int hourSlot);
static int moistureSlotForMajor(int majorIdx, int majors, int slots);
static uint8_t applyMoistureXAxis(lv_obj_t *chart, uint16_t n);

// Cast before | — LV_PART_* and LV_STATE_* are different enums (GCC warning).
static const lv_style_selector_t kMain =
    static_cast<lv_style_selector_t>(LV_PART_MAIN) |
    static_cast<lv_style_selector_t>(LV_STATE_DEFAULT);
static const lv_style_selector_t kIndicator =
    static_cast<lv_style_selector_t>(LV_PART_INDICATOR) |
    static_cast<lv_style_selector_t>(LV_STATE_DEFAULT);

// HH/MM/SS as two fixed-width digit cells (proportional fonts won't shift).
struct DigitPair {
  lv_obj_t *tens;
  lv_obj_t *ones;
};
static DigitPair hhPair = {};
static DigitPair mmPair = {};
static DigitPair ssPair = {};
static lv_obj_t *colonDotTop = nullptr;
static lv_obj_t *colonDotBot = nullptr;

static void my_disp_flush(lv_disp_drv_t *disp, const lv_area_t *area,
                          lv_color_t *color_p) {
  const uint32_t w = (area->x2 - area->x1 + 1);
  const uint32_t h = (area->y2 - area->y1 + 1);

  tft.startWrite();
  tft.setAddrWindow(area->x1, area->y1, w, h);
  tft.pushColors((uint16_t *)&color_p->full, w * h, true);
  tft.endWrite();

  lv_disp_flush_ready(disp);
}

static void my_touchpad_read(lv_indev_drv_t * /*indev_driver*/,
                             lv_indev_data_t *data) {
  data->state = LV_INDEV_STATE_REL;
}

static void applyClockColors() {
  // Portal "clock" color → HH / MM / colon dots; "date" → date + weekday.
  const lv_color_t clock = lv_color_hex(wifiConfigClockColor());
  const lv_color_t date = lv_color_hex(wifiConfigDateColor());
  if (ui_date)
    lv_obj_set_style_text_color(ui_date, date, kMain);
  if (ui_wkday)
    lv_obj_set_style_text_color(ui_wkday, date, kMain);
  for (lv_obj_t *d : {hhPair.tens, hhPair.ones, mmPair.tens, mmPair.ones}) {
    if (d)
      lv_obj_set_style_text_color(d, clock, kMain);
  }
  for (lv_obj_t *dot : {colonDotTop, colonDotBot}) {
    if (dot)
      lv_obj_set_style_bg_color(dot, clock, kMain);
  }
}

static void styleSolidBlack(lv_obj_t *obj) {
  if (!obj)
    return;
  lv_obj_set_style_bg_color(obj, lv_color_hex(0x000000), kMain);
  lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, kMain);
}

static lv_coord_t maxDigitGlyphWidth(const lv_font_t *font,
                                     lv_coord_t letterSpace) {
  lv_coord_t maxW = 0;
  for (char d = '0'; d <= '9'; ++d) {
    char s[2] = {d, '\0'};
    const lv_coord_t w =
        lv_txt_get_width(s, 1, font, letterSpace, LV_TEXT_FLAG_NONE);
    if (w > maxW)
      maxW = w;
  }
  return maxW;
}

// Replace a 2-digit SquareLine label with two fixed digit slots (no
// proportional shift).
static void setupDigitPair(DigitPair *pair, lv_obj_t *host) {
  if (!pair || !host || !ui_home)
    return;
  if (pair->tens) // already built
    return;

  const lv_font_t *font = lv_obj_get_style_text_font(host, LV_PART_MAIN);
  if (!font)
    return;

  const lv_color_t color = lv_obj_get_style_text_color(host, LV_PART_MAIN);
  const lv_coord_t letterSpace =
      lv_obj_get_style_text_letter_space(host, LV_PART_MAIN);
  const lv_coord_t digitW = maxDigitGlyphWidth(font, letterSpace) + 2;
  const lv_coord_t pairW = digitW * 2;
  const lv_coord_t lineH = lv_font_get_line_height(font) + 2;
  // Use style offsets (SquareLine ALIGN_CENTER), NOT lv_obj_get_x/y (absolute
  // after layout).
  const lv_coord_t x = lv_obj_get_style_x(host, LV_PART_MAIN);
  const lv_coord_t y = lv_obj_get_style_y(host, LV_PART_MAIN);

  lv_obj_add_flag(host, LV_OBJ_FLAG_HIDDEN);

  lv_obj_t *box = lv_obj_create(ui_home);
  lv_obj_remove_style_all(box);
  lv_obj_set_size(box, pairW, lineH);
  lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(box, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(box, 0, LV_PART_MAIN);
  lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_align(box, LV_ALIGN_CENTER, x, y);

  pair->tens = lv_label_create(box);
  pair->ones = lv_label_create(box);
  for (lv_obj_t *dig : {pair->tens, pair->ones}) {
    lv_obj_set_width(dig, digitW);
    lv_label_set_long_mode(dig, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(dig, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(dig, color, LV_PART_MAIN);
    lv_obj_set_style_text_align(dig, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_letter_space(dig, letterSpace, LV_PART_MAIN);
    lv_label_set_text(dig, "0");
  }
  lv_obj_align(pair->tens, LV_ALIGN_LEFT_MID, 0, 0);
  lv_obj_align(pair->ones, LV_ALIGN_RIGHT_MID, 0, 0);
}

static void setDigitPair(const DigitPair &pair, int value) {
  if (!pair.tens || !pair.ones)
    return;
  if (value < 0)
    value = 0;
  char t[2] = {static_cast<char>('0' + ((value / 10) % 10)), '\0'};
  char o[2] = {static_cast<char>('0' + (value % 10)), '\0'};
  if (strcmp(lv_label_get_text(pair.tens), t) != 0)
    lv_label_set_text(pair.tens, t);
  if (strcmp(lv_label_get_text(pair.ones), o) != 0)
    lv_label_set_text(pair.ones, o);
}

// Blink two 6px dots between HH and MM (ui_colon1 removed from SquareLine).
static void setupColonDots() {
  if (!ui_home || !ui_hh1 || !ui_mm1 || colonDotTop)
    return;

  // Midpoint between HH/MM style offsets (ALIGN_CENTER).
  const lv_coord_t hx = lv_obj_get_style_x(ui_hh1, LV_PART_MAIN);
  const lv_coord_t mx = lv_obj_get_style_x(ui_mm1, LV_PART_MAIN);
  const lv_coord_t hy = lv_obj_get_style_y(ui_hh1, LV_PART_MAIN);
  const lv_coord_t cx = (hx + mx) / 2;
  const lv_coord_t cy = hy;
  const lv_color_t color = lv_color_hex(wifiConfigClockColor());

  for (int i = 0; i < 2; ++i) {
    lv_obj_t *dot = lv_obj_create(ui_home);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, 6, 6);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(dot, color, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(dot, 0, LV_PART_MAIN);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(dot, LV_ALIGN_CENTER, cx, cy + (i == 0 ? -10 : 10));
    if (i == 0)
      colonDotTop = dot;
    else
      colonDotBot = dot;
  }
}

// Lock label width to widest glyphs so "1"→"8" etc. does not shift neighbors.
static void fixDigitLabelWidth(lv_obj_t *label, uint8_t glyphCount,
                               const char *glyphs, lv_text_align_t align) {
  if (!label || glyphCount == 0)
    return;

  const lv_font_t *font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
  if (!font)
    return;

  const lv_coord_t letterSpace =
      lv_obj_get_style_text_letter_space(label, LV_PART_MAIN);

  lv_coord_t maxW = 0;
  for (const char *p = glyphs; *p; ++p) {
    char s[2] = {*p, '\0'};
    const lv_coord_t w =
        lv_txt_get_width(s, 1, font, letterSpace, LV_TEXT_FLAG_NONE);
    if (w > maxW)
      maxW = w;
  }

  const lv_coord_t width =
      (lv_coord_t)(maxW * glyphCount + letterSpace * (glyphCount - 1) + 4);

  lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
  lv_obj_set_style_min_width(label, width, LV_PART_MAIN);
  lv_obj_set_width(label, width);
  lv_obj_set_style_text_align(label, align, LV_PART_MAIN);
}

static void fixNumericLabelWidths() {
  static const char kDigits[] = "0123456789";

  // Time: true per-digit slots (fixes seconds shift with Orbitron).
  // Must run before layout update so we read SquareLine style offsets.
  setupDigitPair(&hhPair, ui_hh1);
  setupDigitPair(&mmPair, ui_mm1);
  setupDigitPair(&ssPair, ui_ss1);
  setupColonDots();

  // Keep ui_temp / ui_current_temp as SIZE_CONTENT — forcing a wide box with
  // LV_ALIGN_CENTER grows both edges and overlaps the fixed °C labels.
  fixDigitLabelWidth(ui_humid, 2, kDigits, LV_TEXT_ALIGN_CENTER);
  fixDigitLabelWidth(ui_current_humid, 2, kDigits, LV_TEXT_ALIGN_CENTER);

  if (ui_date) {
    const lv_font_t *font = lv_obj_get_style_text_font(ui_date, LV_PART_MAIN);
    if (font) {
      const char *sample = "00.00.00";
      const lv_coord_t w =
          lv_txt_get_width(sample, strlen(sample), font, 0, LV_TEXT_FLAG_NONE) +
          4;
      lv_label_set_long_mode(ui_date, LV_LABEL_LONG_CLIP);
      lv_obj_set_style_min_width(ui_date, w, LV_PART_MAIN);
      lv_obj_set_width(ui_date, w);
      lv_obj_set_style_text_align(ui_date, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    }
  }
  if (ui_wkday) {
    const lv_font_t *font = lv_obj_get_style_text_font(ui_wkday, LV_PART_MAIN);
    if (font) {
      const char *sample = "WWW";
      const lv_coord_t w =
          lv_txt_get_width(sample, strlen(sample), font, 0, LV_TEXT_FLAG_NONE) +
          4;
      lv_label_set_long_mode(ui_wkday, LV_LABEL_LONG_CLIP);
      lv_obj_set_style_min_width(ui_wkday, w, LV_PART_MAIN);
      lv_obj_set_width(ui_wkday, w);
      lv_obj_set_style_text_align(ui_wkday, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    }
  }
}

static void clearChartBuffers(void) {
  for (size_t i = 0; i < CLIMATE_HISTORY_DAILY_N; ++i) {
    chartDailyT[i] = LV_CHART_POINT_NONE;
    chartDailyRh[i] = LV_CHART_POINT_NONE;
  }
  for (size_t i = 0; i < CLIMATE_HISTORY_MONTHLY_MAX; ++i) {
    chartMonthlyT[i] = LV_CHART_POINT_NONE;
    chartMonthlyRh[i] = LV_CHART_POINT_NONE;
  }
  for (size_t i = 0; i < MOISTURE_READINGS_MAX; ++i)
    chartMoisturePct[i] = LV_CHART_POINT_NONE;
}

static const int16_t kTempAxisFallbackMin = 0;
static const int16_t kTempAxisFallbackMax = 40;
static const int16_t kMoistureAxisFallbackMin = 0;
static const int16_t kMoistureAxisFallbackMax = 100;
static const uint8_t kMoistureYMajorMax = 6;
static const uint8_t kMoistureXMajorMax = 5;

// Fit primary-Y range to unique integer majors (cap kMoistureYMajorMax).
// Expands ymin downward when capped and span is not divisible by (majors-1).
static uint8_t fitMoistureYAxis(int16_t *yMin, int16_t *yMax) {
  if (!yMin || !yMax)
    return 2;
  if (*yMax <= *yMin)
    *yMax = (int16_t)(*yMin + 1);

  int span = (int)*yMax - (int)*yMin;
  uint8_t majorCnt = (uint8_t)(span + 1);
  if (majorCnt > kMoistureYMajorMax)
    majorCnt = kMoistureYMajorMax;
  if (majorCnt < 2)
    majorCnt = 2;

  const int steps = (int)majorCnt - 1;
  int need = span;
  if (need < steps)
    need = steps;
  if (need % steps != 0)
    need = ((need + steps - 1) / steps) * steps;

  int pad = need - span;
  if (pad > 0) {
    int ymin = (int)*yMin - pad;
    if (ymin < 0) {
      *yMax = (int16_t)(*yMax - ymin); // push remainder up
      *yMin = 0;
    } else {
      *yMin = (int16_t)ymin;
    }
    span = (int)*yMax - (int)*yMin;
    if (span % steps != 0)
      *yMax = (int16_t)(*yMin + ((span + steps - 1) / steps) * steps);
  }
  return majorCnt;
}

static uint8_t countMoistureDistinctHours(void) {
  const uint16_t n = moistureReadingsCount();
  int prev = -1;
  uint8_t count = 0;
  for (uint16_t i = 0; i < n; ++i) {
    int hour = 0;
    if (!moistureReadingsHourAt(i, &hour))
      continue;
    if (hour != prev) {
      ++count;
      prev = hour;
    }
  }
  return count;
}

static int moistureSlotForMajor(int majorIdx, int majors, int slots) {
  if (majors <= 1 || slots <= 1)
    return 0;
  int s = (majorIdx * (slots - 1)) / (majors - 1);
  if (s < 0)
    s = 0;
  if (s >= slots)
    s = slots - 1;
  return s;
}

// First sample index for the slot-th unique calendar day (0-based).
static int moistureIndexForDaySlot(int daySlot) {
  const int n = (int)moistureReadingsCount();
  if (n < 1 || daySlot < 0)
    return 0;
  int slot = -1;
  int prevMon = -1, prevDay = -1;
  for (int i = 0; i < n; ++i) {
    int mon = 0, day = 0;
    if (!moistureReadingsDateAt((uint16_t)i, &mon, &day))
      continue;
    if (mon != prevMon || day != prevDay) {
      ++slot;
      prevMon = mon;
      prevDay = day;
    }
    if (slot == daySlot)
      return i;
  }
  return n - 1;
}

// First sample index for the slot-th unique hour run (0-based, single-day mode).
static int moistureIndexForHourSlot(int hourSlot) {
  const int n = (int)moistureReadingsCount();
  if (n < 1 || hourSlot < 0)
    return 0;
  int slot = -1;
  int prev = -1;
  for (int i = 0; i < n; ++i) {
    int hour = 0;
    if (!moistureReadingsHourAt((uint16_t)i, &hour))
      continue;
    if (hour != prev) {
      ++slot;
      prev = hour;
    }
    if (slot == hourSlot)
      return i;
  }
  return n - 1;
}

static void findChartSeries(lv_obj_t *chart, lv_chart_series_t **tempOut,
                            lv_chart_series_t **rhOut) {
  if (tempOut)
    *tempOut = nullptr;
  if (rhOut)
    *rhOut = nullptr;
  if (!chart)
    return;
  for (lv_chart_series_t *s = lv_chart_get_series_next(chart, nullptr); s;
       s = lv_chart_get_series_next(chart, s)) {
    if (s->y_axis_sec) {
      if (rhOut)
        *rhOut = s;
    } else if (tempOut) {
      *tempOut = s;
    }
  }
}

// Daily: 5 evenly spaced majors (labels 0/6/12/18/23) + minors; vdiv=5 matches.
static void applyDailyXAxis(lv_obj_t *chart) {
  if (!chart)
    return;
  lv_chart_set_point_count(chart, CLIMATE_HISTORY_DAILY_N);
  // major_cnt=5, minor_cnt=6 → majors at 0%,25%,50%,75%,100% (same as vdiv=5)
  lv_chart_set_axis_tick(chart, LV_CHART_AXIS_PRIMARY_X, 5, 3, 5, 6, true, 20);
  // Y labels stay 3 (dynamic min/mid/max); h-grid denser at 5. vdiv=5 ↔ X majors
  lv_chart_set_div_line_count(chart, 5, 5);
}

// Monthly (≥8 days): major every 7 days + minor ticks between; vdiv = major count.
static void applyMonthlyXAxis(lv_obj_t *chart, uint8_t days) {
  if (!chart)
    return;
  if (days < 1)
    days = 1;
  if (days > CLIMATE_HISTORY_MONTHLY_MAX)
    days = CLIMATE_HISTORY_MONTHLY_MAX;

  lv_chart_set_point_count(chart, days);

  uint8_t majorCnt;
  uint8_t minorCnt;
  if (days <= 7) {
    // Too short for weekly majors — one tick per day.
    majorCnt = days;
    minorCnt = 1;
  } else {
    // majors at day index 0,7,14,… ; minors fill the 7-day gaps
    majorCnt = (uint8_t)((days - 1) / 7 + 1);
    minorCnt = 7;
  }

  lv_chart_set_axis_tick(chart, LV_CHART_AXIS_PRIMARY_X, 5, 3, majorCnt,
                         minorCnt, true, 20);
  // Vertical grid lines match major X ticks only.
  // Y labels stay 3 (dynamic min/mid/max); h-grid denser at 5. vdiv matches X majors.
  // LVGL draw_div_lines divides by (vdiv_cnt-1) — never pass 1 or the chip panics.
  const uint8_t vdiv = (majorCnt < 2) ? 2 : majorCnt;
  lv_chart_set_div_line_count(chart, 5, vdiv);
}

static void onChartXTickLabel(lv_event_t *e) {
  lv_obj_draw_part_dsc_t *dsc = lv_event_get_draw_part_dsc(e);
  if (!dsc || dsc->part != LV_PART_TICKS ||
      dsc->type != LV_CHART_DRAW_PART_TICK_LABEL || !dsc->text ||
      !dsc->label_dsc)
    return;
  if (dsc->id != LV_CHART_AXIS_PRIMARY_X)
    return;

  lv_obj_t *obj = lv_event_get_target(e);
  const int v = (int)dsc->value;
  if (obj == ui_Chart1) {
    // major index 0..4 → hours 0/6/12/18/23 (aligned with 5 v-grid lines)
    static const int kHours[] = {0, 6, 12, 18, 23};
    if (v >= 0 && v < 5)
      lv_snprintf(dsc->text, dsc->text_length, "%d", kHours[v]);
    else
      dsc->text[0] = '\0';
  } else if (obj == ui_Chart2) {
    const int days = (int)climateHistoryMonthDays();
    // days>7: tick value is major index → dayIndex = v*7
    // days<=7: tick value is day index
    int dayIndex = (days > 7) ? (v * 7) : v;
    if (dayIndex < 0)
      dayIndex = 0;
    if (days > 0 && dayIndex >= days)
      dayIndex = days - 1;
    int mon = 0, day = 0;
    if (climateHistoryMonthDateAt((uint8_t)dayIndex, &mon, &day))
      lv_snprintf(dsc->text, dsc->text_length, "%d", day);
    else
      lv_snprintf(dsc->text, dsc->text_length, "%d", dayIndex + 1);
  } else if (obj == ui_chart3) {
    const int n = (int)moistureReadingsCount();
    const int majors = (int)moistureXMajorCnt;
    const int slots = (int)moistureXSlotCount;
    if (n < 1 || majors < 1 || v < 0 || v >= majors) {
      dsc->text[0] = '\0';
      return;
    }
    // Major index → unique day/hour slot (see applyMoistureXAxis).
    const int slot = moistureSlotForMajor(v, majors, slots);

    // Blank if this major maps to the same slot as the previous major.
    if (v > 0 && moistureSlotForMajor(v - 1, majors, slots) == slot) {
      dsc->text[0] = '\0';
      return;
    }

    if (moistureXHourMode) {
      const int idx = moistureIndexForHourSlot(slot);
      int hour = 0;
      if (moistureReadingsHourAt((uint16_t)idx, &hour))
        lv_snprintf(dsc->text, dsc->text_length, "%dh", hour);
      else
        dsc->text[0] = '\0';
    } else {
      const int idx = moistureIndexForDaySlot(slot);
      int mon = 0, day = 0;
      if (moistureReadingsDateAt((uint16_t)idx, &mon, &day))
        lv_snprintf(dsc->text, dsc->text_length, "%dd", day);
      else
        dsc->text[0] = '\0';
    }
  }
}

static void updateChartTitles(void) {
  struct tm localTm;
  if (timeSyncGet(&localTm) && ui_daily) {
    static const char *kDow[] = {"Sun", "Mon", "Tue", "Wed",
                                 "Thu", "Fri", "Sat"};
    const int wday =
        (localTm.tm_wday >= 0 && localTm.tm_wday < 7) ? localTm.tm_wday : 0;
    char buf[32];
    snprintf(buf, sizeof(buf), "%d/%d %s", localTm.tm_mon + 1, localTm.tm_mday,
             kDow[wday]);
    lv_label_set_text(ui_daily, buf);
  }

  if (ui_monthly) {
    int sy = 0, sm = 0, sd = 0, ey = 0, em = 0, ed = 0;
    char buf[32];
    if (climateHistoryGetMonthlyStart(&sy, &sm, &sd) &&
        climateHistoryGetMonthlyEnd(&ey, &em, &ed)) {
      snprintf(buf, sizeof(buf), "%d/%d ~ %d/%d", sm, sd, em, ed);
    } else {
      snprintf(buf, sizeof(buf), "--/--");
    }
    lv_label_set_text(ui_monthly, buf);
  }
}

static void paintChartFromCache(void) {
  if (!chartSeriesBound || !ui_Chart1 || !ui_Chart2)
    return;

  uint8_t days = climateHistoryMonthDays();
  if (days < 1)
    days = 1;
  if (days > CLIMATE_HISTORY_MONTHLY_MAX)
    days = CLIMATE_HISTORY_MONTHLY_MAX;

  if (climateHistoryHasData()) {
    (void)climateHistoryCopyDaily(
        reinterpret_cast<int16_t *>(chartDailyT),
        reinterpret_cast<int16_t *>(chartDailyRh), CLIMATE_HISTORY_DAILY_N);
    (void)climateHistoryCopyMonthly(
        reinterpret_cast<int16_t *>(chartMonthlyT),
        reinterpret_cast<int16_t *>(chartMonthlyRh),
        CLIMATE_HISTORY_MONTHLY_MAX, &days);
  }

  // Left Y °C: floor(min) / ceil(max) of climate temps (e.g. 25.4 → 26).
  int16_t dailyYMin = kTempAxisFallbackMin;
  int16_t dailyYMax = kTempAxisFallbackMax;
  int16_t monthlyYMin = kTempAxisFallbackMin;
  int16_t monthlyYMax = kTempAxisFallbackMax;
  if (!climateHistoryGetDailyTempAxis(&dailyYMin, &dailyYMax)) {
    dailyYMin = kTempAxisFallbackMin;
    dailyYMax = kTempAxisFallbackMax;
  }
  if (!climateHistoryGetMonthlyTempAxis(&monthlyYMin, &monthlyYMax)) {
    monthlyYMin = kTempAxisFallbackMin;
    monthlyYMax = kTempAxisFallbackMax;
  }
  lv_chart_set_range(ui_Chart1, LV_CHART_AXIS_PRIMARY_Y, dailyYMin, dailyYMax);
  lv_chart_set_range(ui_Chart2, LV_CHART_AXIS_PRIMARY_Y, monthlyYMin,
                     monthlyYMax);

  applyDailyXAxis(ui_Chart1);
  applyMonthlyXAxis(ui_Chart2, days);
  if (chart1Temp)
    lv_chart_set_ext_y_array(ui_Chart1, chart1Temp, chartDailyT);
  if (chart1Rh)
    lv_chart_set_ext_y_array(ui_Chart1, chart1Rh, chartDailyRh);
  if (chart2Temp)
    lv_chart_set_ext_y_array(ui_Chart2, chart2Temp, chartMonthlyT);
  if (chart2Rh)
    lv_chart_set_ext_y_array(ui_Chart2, chart2Rh, chartMonthlyRh);

  lv_chart_refresh(ui_Chart1);
  lv_chart_refresh(ui_Chart2);
  updateChartTitles();
}

static void setupChartWidgets(void) {
  if (!ui_Chart1 || !ui_Chart2)
    return;

  clearChartBuffers();

  lv_chart_set_range(ui_Chart1, LV_CHART_AXIS_PRIMARY_Y, 0, 40);
  lv_chart_set_range(ui_Chart1, LV_CHART_AXIS_SECONDARY_Y, 0, 100);
  // Daily X: 5 majors (0/6/12/18/23) + minors; v-grid matches majors
  applyDailyXAxis(ui_Chart1);
  // Left Y °C: 3 labels (dynamic); right Y %: 0/50/100
  lv_chart_set_axis_tick(ui_Chart1, LV_CHART_AXIS_PRIMARY_Y, 5, 3, 3, 2, true,
                         40);
  lv_chart_set_axis_tick(ui_Chart1, LV_CHART_AXIS_SECONDARY_Y, 5, 3, 3, 2, true,
                         30);

  lv_chart_set_range(ui_Chart2, LV_CHART_AXIS_PRIMARY_Y, 0, 40);
  lv_chart_set_range(ui_Chart2, LV_CHART_AXIS_SECONDARY_Y, 0, 100);
  // Monthly X: major every 7 days + minors; v-grid matches majors
  applyMonthlyXAxis(ui_Chart2, CLIMATE_HISTORY_MONTHLY_MAX);
  lv_chart_set_axis_tick(ui_Chart2, LV_CHART_AXIS_PRIMARY_Y, 5, 3, 3, 2, true,
                         40);
  lv_chart_set_axis_tick(ui_Chart2, LV_CHART_AXIS_SECONDARY_Y, 5, 3, 3, 2, true,
                         30);

  findChartSeries(ui_Chart1, &chart1Temp, &chart1Rh);
  findChartSeries(ui_Chart2, &chart2Temp, &chart2Rh);
  if (chart1Temp)
    lv_chart_set_ext_y_array(ui_Chart1, chart1Temp, chartDailyT);
  if (chart1Rh)
    lv_chart_set_ext_y_array(ui_Chart1, chart1Rh, chartDailyRh);
  if (chart2Temp)
    lv_chart_set_ext_y_array(ui_Chart2, chart2Temp, chartMonthlyT);
  if (chart2Rh)
    lv_chart_set_ext_y_array(ui_Chart2, chart2Rh, chartMonthlyRh);

  lv_obj_add_event_cb(ui_Chart1, onChartXTickLabel, LV_EVENT_DRAW_PART_BEGIN,
                      nullptr);
  lv_obj_add_event_cb(ui_Chart2, onChartXTickLabel, LV_EVENT_DRAW_PART_BEGIN,
                      nullptr);

  chartSeriesBound = (chart1Temp && chart1Rh && chart2Temp && chart2Rh);
  if (!chartSeriesBound)
    Serial.println("chart: series bind incomplete");
}

__attribute__((unused)) static void chartUiPump() {
  lvglPump();
}

// Returns X major count. Updates moistureX* statics for the tick callback.
static uint8_t applyMoistureXAxis(lv_obj_t *chart, uint16_t n) {
  if (!chart)
    return 2;
  if (n < 1)
    n = 1;
  if (n > MOISTURE_READINGS_MAX)
    n = MOISTURE_READINGS_MAX;

  const uint16_t daySpan = moistureReadingsDaySpan();
  uint8_t slots;
  bool hourMode;
  if (daySpan > 1) {
    hourMode = false;
    slots = (daySpan > 255) ? 255 : (uint8_t)daySpan;
  } else {
    hourMode = true;
    slots = countMoistureDistinctHours();
    if (slots < 1)
      slots = 1;
  }

  uint8_t majorCnt = slots;
  if (majorCnt > kMoistureXMajorMax)
    majorCnt = kMoistureXMajorMax;
  if (majorCnt < 2)
    majorCnt = 2;

  moistureXHourMode = hourMode;
  moistureXSlotCount = slots;
  moistureXMajorCnt = majorCnt;

  lv_chart_set_point_count(chart, n);
  lv_chart_set_axis_tick(chart, LV_CHART_AXIS_PRIMARY_X, 5, 3, majorCnt, 2,
                         true, 20);
  return majorCnt;
}

static void updateMoisturePeriodTitle(void) {
  if (!ui_period)
    return;
  int sm = 0, sd = 0, em = 0, ed = 0;
  char buf[40];
  const uint16_t days = moistureReadingsDaySpan();
  if (moistureReadingsGetStart(nullptr, &sm, &sd) &&
      moistureReadingsGetEnd(nullptr, &em, &ed) && days > 0) {
    snprintf(buf, sizeof(buf), "%d/%d ~ %d/%d (%u days)", sm, sd, em, ed,
             (unsigned)days);
  } else {
    snprintf(buf, sizeof(buf), "--/--");
  }
  lv_label_set_text(ui_period, buf);
}

static void paintMoistureChartFromCache(void) {
  if (!moistureChartSeriesBound || !ui_chart3 || !chart3Moisture)
    return;

  uint16_t n = moistureReadingsCount();
  if (n < 1)
    n = 1;
  if (n > MOISTURE_READINGS_MAX)
    n = MOISTURE_READINGS_MAX;

  if (moistureReadingsHasData()) {
    (void)moistureReadingsCopySeries(
        reinterpret_cast<int16_t *>(chartMoisturePct), MOISTURE_READINGS_MAX,
        &n);
  }

  // Bind large Y buffer before raising point_count (SquareLine stub is 10 pts).
  lv_chart_set_ext_y_array(ui_chart3, chart3Moisture, chartMoisturePct);
  // Primary Y %: floor(min)/ceil(max), then fit unique integer majors (max 6).
  int16_t yMin = kMoistureAxisFallbackMin;
  int16_t yMax = kMoistureAxisFallbackMax;
  if (!moistureReadingsGetPctAxis(&yMin, &yMax)) {
    yMin = kMoistureAxisFallbackMin;
    yMax = kMoistureAxisFallbackMax;
  }
  const uint8_t yMajorCnt = fitMoistureYAxis(&yMin, &yMax);
  lv_chart_set_range(ui_chart3, LV_CHART_AXIS_PRIMARY_Y, yMin, yMax);
  // Dense sample series — dots crowd the line; keep markers small.
  lv_obj_set_style_size(ui_chart3, (n > 40) ? 0 : 2, kIndicator);
  const uint8_t xMajorCnt = applyMoistureXAxis(ui_chart3, n);
  lv_chart_set_axis_tick(ui_chart3, LV_CHART_AXIS_PRIMARY_Y, 5, 3, yMajorCnt, 2,
                         true, 40);
  // hdiv ↔ Y majors, vdiv ↔ X majors (LVGL panics if either is 1).
  const uint8_t hdiv = (yMajorCnt < 2) ? 2 : yMajorCnt;
  const uint8_t vdiv = (xMajorCnt < 2) ? 2 : xMajorCnt;
  lv_chart_set_div_line_count(ui_chart3, hdiv, vdiv);
  lv_chart_refresh(ui_chart3);
  updateMoisturePeriodTitle();
}

static void setupMoistureChartWidgets(void) {
  if (!ui_chart3)
    return;

  for (size_t i = 0; i < MOISTURE_READINGS_MAX; ++i)
    chartMoisturePct[i] = LV_CHART_POINT_NONE;

  chart3Moisture = nullptr;
  for (lv_chart_series_t *s = lv_chart_get_series_next(ui_chart3, nullptr); s;
       s = lv_chart_get_series_next(ui_chart3, s)) {
    if (!s->y_axis_sec) {
      chart3Moisture = s;
      break;
    }
  }
  if (!chart3Moisture) {
    moistureChartSeriesBound = false;
    Serial.println("moisture chart: series bind incomplete");
    return;
  }

  // Ext buffer first (still at SquareLine's 10-point count), then raise count.
  lv_chart_set_ext_y_array(ui_chart3, chart3Moisture, chartMoisturePct);
  int16_t yMin = kMoistureAxisFallbackMin;
  int16_t yMax = kMoistureAxisFallbackMax;
  const uint8_t yMajorCnt = fitMoistureYAxis(&yMin, &yMax);
  lv_chart_set_range(ui_chart3, LV_CHART_AXIS_PRIMARY_Y, yMin, yMax);
  const uint8_t xMajorCnt = applyMoistureXAxis(ui_chart3, MOISTURE_READINGS_MAX);
  lv_chart_set_axis_tick(ui_chart3, LV_CHART_AXIS_PRIMARY_Y, 5, 3, yMajorCnt, 2,
                         true, 40);
  const uint8_t hdiv = (yMajorCnt < 2) ? 2 : yMajorCnt;
  const uint8_t vdiv = (xMajorCnt < 2) ? 2 : xMajorCnt;
  lv_chart_set_div_line_count(ui_chart3, hdiv, vdiv);

  static bool moistureTickCbAdded = false;
  if (!moistureTickCbAdded) {
    lv_obj_add_event_cb(ui_chart3, onChartXTickLabel, LV_EVENT_DRAW_PART_BEGIN,
                        nullptr);
    moistureTickCbAdded = true;
  }

  moistureChartSeriesBound = true;
}

static void hideMoistureBannerWidgets(void) {
  if (ui_banner)
    lv_obj_add_flag(ui_banner, LV_OBJ_FLAG_HIDDEN);
  if (ui_moisture_label)
    lv_obj_add_flag(ui_moisture_label, LV_OBJ_FLAG_HIDDEN);
  if (ui_moisture)
    lv_obj_add_flag(ui_moisture, LV_OBJ_FLAG_HIDDEN);
}

static void showMoistureBannerWidgets(void) {
  if (ui_banner)
    lv_obj_clear_flag(ui_banner, LV_OBJ_FLAG_HIDDEN);
  if (ui_moisture_label)
    lv_obj_clear_flag(ui_moisture_label, LV_OBJ_FLAG_HIDDEN);
  if (ui_moisture)
    lv_obj_clear_flag(ui_moisture, LV_OBJ_FLAG_HIDDEN);
}

static void clearMoistureBannerEpisode(void) {
  moistureBannerInWarn = false;
  moistureBannerDismissed = false;
  moistureBannerUntilMs = 0;
  moistureBannerBlinkPhase = -1;
}

static void updateMoistureBannerUi(void) {
  if (!ui_banner || !ui_moisture_label || !ui_moisture)
    return;

  float pct = NAN;
  if (!moistureReadingsLatestPct(&pct)) {
    hideMoistureBannerWidgets();
    clearMoistureBannerEpisode();
    return;
  }

  const float warnAt = (float)moistureConfigWarnPct();
  const float critAt = (float)moistureConfigCritPct();
  if (pct > warnAt) {
    hideMoistureBannerWidgets();
    clearMoistureBannerEpisode();
    return;
  }

  // Fresh warn episode: blink for 2 min, then hide until the next moisture
  // server fetch (ingest wake) while still ≤ warn.
  if (!moistureBannerInWarn) {
    moistureBannerInWarn = true;
    moistureBannerDismissed = false;
    moistureBannerUntilMs = millis() + kMoistureBannerMs;
    moistureBannerBlinkPhase = -1;
  }

  if (!moistureBannerDismissed &&
      (int32_t)(millis() - moistureBannerUntilMs) >= 0) {
    moistureBannerDismissed = true;
    hideMoistureBannerWidgets();
    return;
  }

  if (moistureBannerDismissed) {
    hideMoistureBannerWidgets();
    return;
  }

  const uint32_t bg = (pct <= critAt) ? 0xB33A3Au : 0xD66A6Au;
  lv_obj_set_style_bg_color(ui_banner, lv_color_hex(bg), kMain);
  char buf[16];
  snprintf(buf, sizeof(buf), "%d%%", (int)lroundf(pct));
  lv_label_set_text(ui_moisture, buf);

  // Visible on the "on" half of each second (same cadence as colon).
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  const bool on = tv.tv_usec < 500000L;
  moistureBannerBlinkPhase = on ? 1 : 0;
  if (on)
    showMoistureBannerWidgets();
  else
    hideMoistureBannerWidgets();
}

// Returns true when banner visibility changed (needs LVGL flush).
static bool serviceMoistureBannerBlink(void) {
  if (!onHomeScreen || !moistureBannerInWarn || moistureBannerDismissed)
    return false;

  if ((int32_t)(millis() - moistureBannerUntilMs) >= 0) {
    moistureBannerDismissed = true;
    hideMoistureBannerWidgets();
    moistureBannerBlinkPhase = 0;
    return true;
  }

  struct timeval tv;
  gettimeofday(&tv, nullptr);
  const bool on = tv.tv_usec < 500000L;
  if ((int)on == moistureBannerBlinkPhase)
    return false;
  moistureBannerBlinkPhase = on ? 1 : 0;
  if (on)
    showMoistureBannerWidgets();
  else
    hideMoistureBannerWidgets();
  return true;
}

static void showChart() {
  styleSolidBlack(ui_chart);
  setupChartWidgets();
  paintChartFromCache();
  (void)climateHistoryTakeUpdated();
  lv_disp_load_scr(ui_chart);
  onHomeScreen = false;
  onChartScreen = true;
  onMoistureChartScreen = false;
  wifiConfigSetIdleCallback(chartUiPump);
  lvglPump();
}

static void showMoistureChart() {
  styleSolidBlack(ui_moisture_chart);
  setupMoistureChartWidgets();
  paintMoistureChartFromCache();
  (void)moistureReadingsTakeUpdated();
  lv_disp_load_scr(ui_moisture_chart);
  onHomeScreen = false;
  onChartScreen = false;
  onMoistureChartScreen = true;
  wifiConfigSetIdleCallback(chartUiPump);
  lvglPump();
}

static void applyDarkTheme() {
  const lv_color_t white = lv_color_hex(0xFFFFFF);

  styleSolidBlack(ui_home);
  styleSolidBlack(ui_loading);
  styleSolidBlack(ui_chart);
  styleSolidBlack(ui_moisture_chart);
  lv_disp_set_bg_color(NULL, lv_color_hex(0x000000));
  lv_disp_set_bg_opa(NULL, LV_OPA_COVER);

  if (ui_box1) {
    lv_obj_set_style_border_color(ui_box1, lv_color_hex(0x555555), kMain);
    lv_obj_set_style_radius(ui_box1, 4, kMain);
  }

  if (ui_connect)
    lv_obj_set_style_text_color(ui_connect, white, kMain);
  if (ui_progress) {
    lv_obj_set_style_bg_color(ui_progress, lv_color_hex(0x333333), kMain);
    lv_obj_set_style_bg_opa(ui_progress, LV_OPA_COVER, kMain);
    lv_obj_set_style_radius(ui_progress, 4, kMain);
    lv_obj_set_style_anim_time(ui_progress, kProgressAnimMs, kMain);
    lv_obj_set_style_bg_color(ui_progress, lv_color_hex(0xFDDF03), kIndicator);
    lv_obj_set_style_bg_opa(ui_progress, LV_OPA_COVER, kIndicator);
    lv_obj_set_style_radius(ui_progress, 4, kIndicator);
    lv_bar_set_range(ui_progress, 0, 100);
    lv_bar_set_value(ui_progress, 0, LV_ANIM_OFF);
  }
  if (ui_temp)
    lv_obj_set_style_text_color(ui_temp, white, kMain);
  if (ui_temp_sub)
    lv_obj_set_style_text_color(ui_temp_sub, white, kMain);
  if (ui_humid)
    lv_obj_set_style_text_color(ui_humid, white, kMain);
  if (ui_celcus)
    lv_obj_set_style_text_color(ui_celcus, white, kMain);
  if (ui_pct)
    lv_obj_set_style_text_color(ui_pct, white, kMain);
  const lv_color_t wxTemp = lv_color_hex(0xFBB000);
  const lv_color_t wxHumid = lv_color_hex(0x2EA7FF);
  if (ui_current_temp)
    lv_obj_set_style_text_color(ui_current_temp, wxTemp, kMain);
  if (ui_current_humid)
    lv_obj_set_style_text_color(ui_current_humid, wxHumid, kMain);
  if (ui_current_celcus)
    lv_obj_set_style_text_color(ui_current_celcus, wxTemp, kMain);
  if (ui_current_pct)
    lv_obj_set_style_text_color(ui_current_pct, wxHumid, kMain);

  fixNumericLabelWidths();
}

static void lvglPump() {
  lv_timer_handler();
  delay(5);
}

static void setLoadingProgress(int value, bool anim) {
  if (!ui_progress)
    return;
  if (value < 0)
    value = 0;
  if (value > 100)
    value = 100;
  lv_bar_set_value(ui_progress, value, anim ? LV_ANIM_ON : LV_ANIM_OFF);
}

static void setLoadingCreepCeiling(int ceiling) {
  loadingCreepCeiling = ceiling;
  lastCreepMs = 0;
}

static void loadingCreepTick() {
  if (!ui_progress || loadingCreepCeiling <= 0)
    return;
  const uint32_t now = millis();
  if (lastCreepMs != 0 && (now - lastCreepMs) < kCreepIntervalMs)
    return;
  lastCreepMs = now;

  const int cur = lv_bar_get_value(ui_progress);
  if (cur >= loadingCreepCeiling)
    return;

  int next = cur + 1;
  if (next > loadingCreepCeiling)
    next = loadingCreepCeiling;
  // Hold under 100 until boot finishes.
  if (loadingCreepCeiling < 100 && next > 99)
    next = 99;
  lv_bar_set_value(ui_progress, next, LV_ANIM_ON);
}

static void loadingPump() {
  loadingCreepTick();
  lvglPump();
}

static void updateLoadingIp() {
  if (!ui_ipaddr)
    return;
  // Prefer SoftAP IP on loading — that's the config portal address.
  IPAddress ip = wifiConfigSoftApIp();
  if (ip == IPAddress())
    ip = wifiConfigLocalIp();
  if (ip == IPAddress()) {
    lv_label_set_text(ui_ipaddr, "");
    return;
  }
  lv_label_set_text(ui_ipaddr, ip.toString().c_str());
}

static void showLoading(const char *status) {
  if (ui_connect)
    lv_label_set_text(ui_connect, status);
  updateLoadingIp();
  lv_disp_load_scr(ui_loading);
  onHomeScreen = false;
  onChartScreen = false;
  onMoistureChartScreen = false;
  loadingPump();
  lv_refr_now(NULL); // full flush before backlight may turn on
}

static bool isLocalNight() {
  time_t sunrise = 0;
  time_t sunset = 0;
  if (weatherFetchGetSunTimes(&sunrise, &sunset)) {
    const time_t now = time(nullptr);
    if (now > 0)
      return now < sunrise || now >= sunset;
  }
  // Fallback before first weather fetch (or missing sys.*).
  struct tm t;
  if (!timeSyncGet(&t))
    return false;
  return t.tm_hour < 6 || t.tm_hour >= 20;
}

// Naver weather main/wetrCd → SquareLine assets on ui_weather.
// wetrCd 5/6 구름많음 → sun|moon+clouds; 7 흐림 → clouds.
static void setWeatherIcon(const char *main) {
  if (!ui_weather)
    return;
  const bool night = isLocalNight();
  int weatherId = 0;
  weatherFetchGetId(&weatherId);

  const lv_img_dsc_t *src = &ui_img_575321948; // weather-clouds
  if (main && main[0]) {
    if (strcmp(main, "Clear") == 0)
      src = night ? &ui_img_1018541966 // weather-clear-night
                  : &ui_img_weather_clear_png;
    else if (strcmp(main, "Clouds") == 0) {
      const bool partly =
          weatherId == 2 || weatherId == 3 || weatherId == 5 || weatherId == 6;
      if (partly)
        src = night ? &ui_img_icon_cloudy_night_png
                    : &ui_img_icon_cloudy_sun_png;
      else
        src = &ui_img_575321948; // overcast / broken / unknown
    } else if (strcmp(main, "Rain") == 0 || strcmp(main, "Drizzle") == 0)
      src = &ui_img_579096672; // weather-rain
    else if (strcmp(main, "Thunderstorm") == 0)
      src = &ui_img_1449682034; // weather-thunder
    else if (strcmp(main, "Snow") == 0)
      src = &ui_img_2047004501; // weather-snow
    else if (strcmp(main, "Tornado") == 0)
      src = &ui_img_1449682034; // no extreme asset — reuse thunder
    else if (strcmp(main, "Mist") == 0 || strcmp(main, "Smoke") == 0 ||
             strcmp(main, "Haze") == 0 || strcmp(main, "Dust") == 0 ||
             strcmp(main, "Fog") == 0 || strcmp(main, "Sand") == 0 ||
             strcmp(main, "Ash") == 0 || strcmp(main, "Squall") == 0)
      src = &ui_img_959432778; // weather-atmosphere
  }
  if (lv_img_get_src(ui_weather) != src)
    lv_img_set_src(ui_weather, src);
}

static void refreshWeatherIconFromCache() {
  char mainBuf[16];
  if (!weatherFetchGet(nullptr, nullptr, mainBuf, sizeof(mainBuf)))
    return;
  setWeatherIcon(mainBuf);
}

// iOS-style battery gauge in the ui_wifi slot (40x20: 36x20 body + nub).
// Number sits inside the body with no % sign. Two stacked labels: white on the
// empty part, black inside the fill clip, so digits flip contrast at the fill.
//
// LVGL child coords are relative to the parent's content area (inside pad +
// border). Place fill/labels at (0, …) — do not add another border offset.
static const lv_coord_t kBatBodyW = 36;
static const lv_coord_t kBatH = 20;
static const lv_coord_t kBatNubW = 3;
static const lv_coord_t kBatNubH = 8;
static const lv_coord_t kBatBorder = 2;
static const lv_coord_t kBatInnerW = kBatBodyW - 2 * kBatBorder;
static const lv_coord_t kBatInnerH = kBatH - 2 * kBatBorder;
static const int kBatLowPct = 20;
// White fill + white@50 unfilled on black; dual labels handle digit contrast.
static const uint32_t kBatNormalHex = 0xFFFFFF;
static const lv_opa_t kBatNormalOpa = LV_OPA_COVER;
static const lv_opa_t kBatUnfilledOpa = LV_OPA_60;
static const uint32_t kBatLowHex = 0xFF3B30; // red at or below kBatLowPct

static lv_obj_t *batRoot = nullptr;;
static lv_obj_t *batBody = nullptr;
static lv_obj_t *batNub = nullptr;
static lv_obj_t *batFill = nullptr;
static lv_obj_t *batLabelLight = nullptr;
static lv_obj_t *batLabelDark = nullptr;
static int batShownPct = -1;
static uint32_t batShownColor = 0;
static lv_opa_t batShownOpa = LV_OPA_TRANSP;

static lv_obj_t *makeBatBox(lv_obj_t *parent, lv_coord_t w, lv_coord_t h) {
  lv_obj_t *o = lv_obj_create(parent);
  lv_obj_remove_style_all(o);
  lv_obj_set_size(o, w, h);
  lv_obj_set_style_pad_all(o, 0, kMain);
  lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
  return o;
}

static lv_obj_t *makeBatLabel(lv_obj_t *parent, lv_color_t color, lv_coord_t x,
                              lv_coord_t y) {
  lv_obj_t *l = lv_label_create(parent);
  lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
  lv_obj_set_width(l, kBatInnerW);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_14, kMain);
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, kMain);
  lv_obj_set_style_text_color(l, color, kMain);
  lv_label_set_text(l, "");
  lv_obj_set_pos(l, x, y);
  return l;
}

static void ensureBatteryGauge() {
  if (batRoot || !ui_home)
    return;
  batRoot = makeBatBox(ui_home, kBatBodyW + 1 + kBatNubW, kBatH);
  lv_obj_align(batRoot, LV_ALIGN_CENTER, -98, -140); // same slot as ui_wifi

  batBody = makeBatBox(batRoot, kBatBodyW, kBatH);
  lv_obj_set_pos(batBody, 0, 0);
  lv_obj_set_style_radius(batBody, 5, kMain);
  lv_obj_set_style_border_width(batBody, kBatBorder, kMain);
  lv_obj_set_style_border_side(batBody, LV_BORDER_SIDE_FULL, kMain);
  // Unfilled interior: fill color at kBatUnfilledOpa (updated with accent).
  lv_obj_set_style_bg_color(batBody, lv_color_hex(kBatNormalHex), kMain);
  lv_obj_set_style_bg_opa(batBody, kBatUnfilledOpa, kMain);
  lv_obj_set_style_clip_corner(batBody, true, kMain);

  batNub = makeBatBox(batRoot, kBatNubW, kBatNubH);
  lv_obj_set_pos(batNub, kBatBodyW + 1, (kBatH - kBatNubH) / 2);
  lv_obj_set_style_radius(batNub, 1, kMain);
  lv_obj_set_style_bg_opa(batNub, LV_OPA_COVER, kMain);

  // Content-area coords: (0,0) is already flush with the inner border edge.
  const lv_coord_t textY =
      (kBatInnerH - lv_font_get_line_height(&lv_font_montserrat_14)) / 2;
  batLabelLight = makeBatLabel(batBody, lv_color_white(), 0, textY);

  // Fill covers the full content height so it meets the outline top/bottom.
  batFill = makeBatBox(batBody, 0, kBatInnerH);
  lv_obj_set_pos(batFill, 0, 0);
  lv_obj_set_style_radius(batFill, 3, kMain);
  lv_obj_set_style_bg_opa(batFill, LV_OPA_COVER, kMain);
  // Same textY as the light label; fill clips the black digits to its width.
  batLabelDark = makeBatLabel(batFill, lv_color_black(), 0, textY);

  lv_obj_add_flag(batRoot, LV_OBJ_FLAG_HIDDEN);
  batShownPct = -1;
}

static void updateBatteryGauge() {
  ensureBatteryGauge();
  if (!batRoot)
    return;
  const int pct = batteryPercent();
  const bool low = pct <= kBatLowPct;
  const uint32_t accentHex = low ? kBatLowHex : kBatNormalHex;
  const lv_opa_t accentOpa = low ? LV_OPA_COVER : kBatNormalOpa;
  const bool wasHidden = lv_obj_has_flag(batRoot, LV_OBJ_FLAG_HIDDEN);
  if (pct == batShownPct && accentHex == batShownColor &&
      accentOpa == batShownOpa && !wasHidden)
    return;

  if (accentHex != batShownColor || accentOpa != batShownOpa ||
      batShownPct < 0) {
    const lv_color_t accent = lv_color_hex(accentHex);
    lv_obj_set_style_border_color(batBody, accent, kMain);
    lv_obj_set_style_border_opa(batBody, accentOpa, kMain);
    lv_obj_set_style_bg_color(batBody, accent, kMain);
    lv_obj_set_style_bg_opa(batBody, kBatUnfilledOpa, kMain);
    lv_obj_set_style_bg_color(batNub, accent, kMain);
    lv_obj_set_style_bg_opa(batNub, accentOpa, kMain);
    lv_obj_set_style_bg_color(batFill, accent, kMain);
    lv_obj_set_style_bg_opa(batFill, accentOpa, kMain);
    // White on unfilled (~gray); black label inside fill stays as-is.
    lv_obj_set_style_text_color(batLabelLight, lv_color_white(), kMain);
    lv_obj_set_style_text_opa(batLabelLight, LV_OPA_COVER, kMain);
    batShownColor = accentHex;
    batShownOpa = accentOpa;
  }
  if (pct != batShownPct) {
    char buf[8];
    snprintf(buf, sizeof(buf), "%d", pct);
    lv_label_set_text(batLabelLight, buf);
    lv_label_set_text(batLabelDark, buf);
    const lv_coord_t fillW = (lv_coord_t)(pct * kBatInnerW / 100);
    if (fillW <= 0) {
      lv_obj_add_flag(batFill, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_set_width(batFill, fillW);
      lv_obj_clear_flag(batFill, LV_OBJ_FLAG_HIDDEN);
    }
    batShownPct = pct;
  }
  if (wasHidden)
    lv_obj_clear_flag(batRoot, LV_OBJ_FLAG_HIDDEN);
}

static void updateWifiIcon() {
  if (!ui_wifi)
    return;
  // Wi-Fi icon only while STA is connected; otherwise the battery gauge.
  if (wifiConfigIsConnected()) {
    if (lv_img_get_src(ui_wifi) != &ui_img_539372687)
      lv_img_set_src(ui_wifi, &ui_img_539372687); // icons-wifi
    lv_obj_clear_flag(ui_wifi, LV_OBJ_FLAG_HIDDEN);
    if (batRoot && !lv_obj_has_flag(batRoot, LV_OBJ_FLAG_HIDDEN))
      lv_obj_add_flag(batRoot, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  lv_obj_add_flag(ui_wifi, LV_OBJ_FLAG_HIDDEN);
  updateBatteryGauge();
}

static void updateOutdoorWeatherUi() {
  float t = 0, h = 0;
  char mainBuf[16];
  if (!weatherFetchGet(&t, &h, mainBuf, sizeof(mainBuf))) {
    if (ui_current_temp)
      lv_label_set_text(ui_current_temp, "--");
    if (ui_current_humid)
      lv_label_set_text(ui_current_humid, "--");
    if (ui_temp_hi)
      lv_label_set_text(ui_temp_hi, "--");
    if (ui_temp_lo)
      lv_label_set_text(ui_temp_lo, "--");
    setWeatherIcon(nullptr);
    return;
  }

  if (ui_current_temp) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%.0f", (double)t);
    lv_label_set_text(ui_current_temp, buf);
  }
  if (ui_current_humid) {
    if (isnan(h))
      lv_label_set_text(ui_current_humid, "--");
    else {
      char buf[16];
      snprintf(buf, sizeof(buf), "%.0f", (double)h);
      lv_label_set_text(ui_current_humid, buf);
    }
  }

  float hi = 0, lo = 0;
  if (weatherFetchGetHiLo(&hi, &lo)) {
    char buf[16];
    if (ui_temp_hi) {
      snprintf(buf, sizeof(buf), "%.0f", (double)hi);
      lv_label_set_text(ui_temp_hi, buf);
    }
    if (ui_temp_lo) {
      snprintf(buf, sizeof(buf), "%.0f", (double)lo);
      lv_label_set_text(ui_temp_lo, buf);
    }
    if (ui_temp_fcst) {
      int loI = (int)lroundf(lo);
      int hiI = (int)lroundf(hi);
      if (hiI <= loI)
        hiI = loI + 1;
      int curI = (int)lroundf(t);
      if (curI < loI)
        curI = loI;
      if (curI > hiI)
        curI = hiI;
      lv_bar_set_mode(ui_temp_fcst, LV_BAR_MODE_NORMAL);
      lv_bar_set_range(ui_temp_fcst, loI, hiI);
      lv_bar_set_value(ui_temp_fcst, curI, LV_ANIM_OFF);
    }
  } else {
    if (ui_temp_hi)
      lv_label_set_text(ui_temp_hi, "--");
    if (ui_temp_lo)
      lv_label_set_text(ui_temp_lo, "--");
  }

  setWeatherIcon(mainBuf);
}

// Korean market colors: up=red, down=blue, flat=white (LVGL #RRGGBB recolor).
static uint32_t marketColorForPct(float pct) {
  if (pct > 0.0f)
    return 0xFF3333;
  if (pct < 0.0f)
    return 0x3399FF;
  return 0xFFFFFF;
}

// Format with thousands separators, e.g. 25437.00 → "25,437.00"
static void formatPriceWithCommas(float price, char *out, size_t outLen) {
  if (!out || outLen < 8) {
    if (out && outLen)
      out[0] = '\0';
    return;
  }

  const bool neg = price < 0.0f;
  if (neg)
    price = -price;

  const long whole = (long)price;
  int cents = (int)lroundf((price - (float)whole) * 100.0f);
  long adjWhole = whole;
  if (cents >= 100) {
    cents -= 100;
    adjWhole += 1;
  } else if (cents < 0) {
    cents += 100;
    adjWhole -= 1;
  }

  char digits[16];
  snprintf(digits, sizeof(digits), "%ld", adjWhole < 0 ? -adjWhole : adjWhole);

  size_t used = 0;
  if (neg && used + 1 < outLen)
    out[used++] = '-';

  const size_t len = strlen(digits);
  for (size_t i = 0; i < len; ++i) {
    if (i > 0 && (len - i) % 3 == 0) {
      if (used + 1 >= outLen)
        break;
      out[used++] = ',';
    }
    if (used + 1 >= outLen)
      break;
    out[used++] = digits[i];
  }

  if (used + 4 < outLen)
    snprintf(out + used, outLen - used, ".%02d", cents);
  else
    out[used < outLen ? used : outLen - 1] = '\0';
}

static void applyMarketVisibility() {
  const bool show = marketConfigIsVisible();
  if (ui_stock_index) {
    if (show)
      lv_obj_clear_flag(ui_stock_index, LV_OBJ_FLAG_HIDDEN);
    else
      lv_obj_add_flag(ui_stock_index, LV_OBJ_FLAG_HIDDEN);
  }
  if (ui_icon_stock) {
    if (show)
      lv_obj_clear_flag(ui_icon_stock, LV_OBJ_FLAG_HIDDEN);
    else
      lv_obj_add_flag(ui_icon_stock, LV_OBJ_FLAG_HIDDEN);
  }
}

// Next valid quote index after `from` (wrap). Returns false if none valid.
static bool marketNextValidIndex(size_t from, size_t *outIndex) {
  const size_t n = marketFetchCount();
  if (!outIndex || n == 0)
    return false;
  for (size_t step = 0; step < n; ++step) {
    const size_t i = (from + step) % n;
    MarketQuote q;
    if (marketFetchGetAt(i, &q) && q.valid) {
      *outIndex = i;
      return true;
    }
  }
  return false;
}

// Largest Montserrat that fits the stock row (icon left, ~185px usable).
static const lv_font_t *marketFontForPlain(const char *plain) {
  static const lv_font_t *kFonts[] = {
      &lv_font_montserrat_20, &lv_font_montserrat_18, &lv_font_montserrat_16,
      &lv_font_montserrat_14, &lv_font_montserrat_12,
  };
  static const lv_coord_t kMaxW = 185;
  if (!plain)
    return kFonts[0];
  const uint32_t len = (uint32_t)strlen(plain);
  for (size_t i = 0; i < sizeof(kFonts) / sizeof(kFonts[0]); ++i) {
    const lv_coord_t w =
        lv_txt_get_width(plain, len, kFonts[i], 0, LV_TEXT_FLAG_NONE);
    if (w <= kMaxW)
      return kFonts[i];
  }
  return kFonts[sizeof(kFonts) / sizeof(kFonts[0]) - 1];
}

static void setMarketLabel(const char *plain, const char *colored) {
  if (!ui_stock_index)
    return;
  lv_obj_set_style_text_font(ui_stock_index, marketFontForPlain(plain), kMain);
  lv_label_set_text(ui_stock_index, colored ? colored : plain);
}

static void paintMarketPage(void) {
  if (!ui_stock_index)
    return;

  lv_label_set_recolor(ui_stock_index, true);

  if (!marketFetchHasData() || marketFetchCount() == 0) {
    setMarketLabel("KS --", nullptr);
    return;
  }

  size_t idx = marketPageIndex;
  MarketQuote q;
  if (!marketFetchGetAt(idx, &q) || !q.valid) {
    if (!marketNextValidIndex(0, &idx)) {
      setMarketLabel("KS --", nullptr);
      return;
    }
    marketPageIndex = idx;
    if (!marketFetchGetAt(idx, &q) || !q.valid) {
      setMarketLabel("KS --", nullptr);
      return;
    }
  }

  char priceBuf[24];
  formatPriceWithCommas(q.price, priceBuf, sizeof(priceBuf));
  char plain[72];
  snprintf(plain, sizeof(plain), "%s %s %+0.2f%%", q.tag, priceBuf,
           (double)q.pct);
  char line[96];
  snprintf(line, sizeof(line), "#%06X %s#", (unsigned)marketColorForPct(q.pct),
           plain);
  setMarketLabel(plain, line);
}

static void updateMarketUi() {
  applyMarketVisibility();
  if (!marketConfigIsVisible())
    return;
  paintMarketPage();
}

static void serviceMarketPageRotate(bool *uiDirty) {
  if (!onHomeScreen || !marketConfigIsVisible())
    return;
  if ((int32_t)(millis() - nextMarketPageMs) < 0)
    return;

  nextMarketPageMs = millis() + kMarketPageMs;
  if (!marketFetchHasData() || marketFetchCount() == 0)
    return;

  size_t next = 0;
  if (!marketNextValidIndex(marketPageIndex + 1, &next))
    return;
  if (next == marketPageIndex)
    return; // only one valid quote
  marketPageIndex = next;
  paintMarketPage();
  if (uiDirty)
    *uiDirty = true;
}

static const uint32_t kArcDim = 0x555555;

static int clampi(int v, int lo, int hi) {
  if (v < lo)
    return lo;
  if (v > hi)
    return hi;
  return v;
}

static void setArcAccent(lv_obj_t *arc, uint32_t hex) {
  if (!arc)
    return;
  const lv_color_t c = lv_color_hex(hex);
  lv_obj_set_style_arc_color(arc, c, LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(arc, c, LV_PART_KNOB);
  lv_obj_set_style_bg_opa(arc, LV_OPA_COVER, LV_PART_KNOB);
}

// Temp arc accent: every 5°C from blue (cold) to red (hot).
static uint32_t colorFromTempC(int tC) {
  if (tC < 16)
    return 0x0b02f5;
  if (tC < 20)
    return 0x024ff5;
  if (tC < 24)
    return 0x008cff;
  if (tC < 28)
    return 0x00F0FF;
  if (tC < 32)
    return 0xF0D000;
  if (tC < 36)
    return 0xFF8A00;
  return 0xF8381E;
}

// Humid arc accent: every 20% from orange to blue.
static uint32_t colorFromHumidPct(int pct) {
  if (pct < 21)
    return 0xFE9F00;
  if (pct < 41)
    return 0xF0C000;
  if (pct < 61)
    return 0x00F0FF;
  if (pct < 81)
    return 0x20A0E0;
  return 0x0490F9;
}

static void paintClimateUi(bool ok, float t, float h) {
  if (ui_arc_humid)
    lv_arc_set_range(ui_arc_humid, 0, 100);

  if (!ok) {
    if (ui_temp)
      lv_label_set_text(ui_temp, "--");
    if (ui_temp_sub)
      lv_label_set_text(ui_temp_sub, "");
    if (ui_humid)
      lv_label_set_text(ui_humid, "--");
    if (ui_arc_temp)
      lv_arc_set_value(ui_arc_temp, 10);
    if (ui_arc_humid)
      lv_arc_set_value(ui_arc_humid, 0);
    setArcAccent(ui_arc_temp, kArcDim);
    setArcAccent(ui_arc_humid, kArcDim);
    return;
  }

  // Labels show the raw reading; arcs use clamped integer fill.
  char full[16];
  snprintf(full, sizeof(full), "%.1f", (double)t);
  char *dot = strchr(full, '.');
  if (dot) {
    *dot = '\0';
    if (ui_temp)
      lv_label_set_text(ui_temp, full);
    if (ui_temp_sub) {
      char sub[8];
      snprintf(sub, sizeof(sub), ".%s", dot + 1);
      lv_label_set_text(ui_temp_sub, sub);
    }
  } else {
    if (ui_temp)
      lv_label_set_text(ui_temp, full);
    if (ui_temp_sub)
      lv_label_set_text(ui_temp_sub, "");
  }

  const int tArc = clampi((int)lroundf(t), 10, 40);
  if (ui_arc_temp)
    lv_arc_set_value(ui_arc_temp, tArc);
  setArcAccent(ui_arc_temp, colorFromTempC(tArc));

  const bool humidOk = bmeSensorHasHumidity() && !isnan(h);
  if (ui_humid) {
    if (!humidOk)
      lv_label_set_text(ui_humid, "--");
    else {
      char humBuf[8];
      snprintf(humBuf, sizeof(humBuf), "%d", (int)lroundf(h));
      lv_label_set_text(ui_humid, humBuf);
    }
  }

  if (!humidOk) {
    if (ui_arc_humid)
      lv_arc_set_value(ui_arc_humid, 0);
    setArcAccent(ui_arc_humid, kArcDim);
  } else {
    const int hArc = clampi((int)lroundf(h), 0, 100);
    if (ui_arc_humid)
      lv_arc_set_value(ui_arc_humid, hArc);
    setArcAccent(ui_arc_humid, colorFromHumidPct(hArc));
  }
}

static void updateClimateUi() {
  float t = 0, h = 0, p = 0;
  paintClimateUi(bmeSensorRead(&t, &h, &p), t, h);
}

// Returns true when colon visibility changed (needs LVGL flush).
static bool blinkColon() {
  if (!colonDotTop || !colonDotBot)
    return false;
  // ON for first 500 ms of each wall-clock second (same edge as SS update).
  static int lastOn = -1;
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  const bool on = tv.tv_usec < 500000L;
  if ((int)on == lastOn)
    return false;
  lastOn = (int)on;
  for (lv_obj_t *dot : {colonDotTop, colonDotBot}) {
    if (on)
      lv_obj_clear_flag(dot, LV_OBJ_FLAG_HIDDEN);
    else
      lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
  }
  return true;
}

static void paintTime(const struct tm &localTm) {
  static int lastYday = -1;
  static int lastNight = -1; // -1 unset, 0 day, 1 night

  setDigitPair(hhPair, localTm.tm_hour);
  setDigitPair(mmPair, localTm.tm_min);
  setDigitPair(ssPair, localTm.tm_sec);

  if (localTm.tm_yday != lastYday) {
    if (ui_date) {
      char dateBuf[16];
      timeSyncFormatDate(localTm, dateBuf, sizeof(dateBuf));
      lv_label_set_text(ui_date, dateBuf);
    }
    if (ui_wkday) {
      char wdBuf[8];
      timeSyncFormatWeekday(localTm, wdBuf, sizeof(wdBuf));
      lv_label_set_text(ui_wkday, wdBuf);
    }
    lastYday = localTm.tm_yday;
  }
  {
    // Swap Clear / partly-cloudy day|night icon at sunrise/sunset.
    const int night = isLocalNight() ? 1 : 0;
    if (night != lastNight) {
      lastNight = night;
      refreshWeatherIconFromCache();
    }
  }
  blinkColon();
}

static void homeUiPump() {
  if (onHomeScreen) {
    struct tm localTm;
    if (timeSyncTick(&localTm)) {
      paintTime(localTm);
      (void)serviceMoistureBannerBlink();
      lv_timer_handler();
      lv_refr_now(NULL);
    } else {
      blinkColon(); // mid-second OFF; lvglPump flushes below
      (void)serviceMoistureBannerBlink();
    }
  }
  lvglPump();
}

static void showHome() {
  applyClockColors();
  struct tm localTm;
  if (timeSyncGet(&localTm))
    paintTime(localTm);
  updateClimateUi();
  updateOutdoorWeatherUi();
  updateWifiIcon();
  nextClimateUiMs = millis() + kClimateUiMs;
  lv_disp_load_scr(ui_home);
  onHomeScreen = true;
  onChartScreen = false;
  onMoistureChartScreen = false;
  // During portal Connect / scan waits, wifiIdle() keeps the clock moving.
  wifiConfigSetIdleCallback(homeUiPump);
  // Apply ticker after home is the active screen so circular scroll starts.
  applyMarketVisibility();
  updateMarketUi();
  updateMoistureBannerUi();
  (void)marketFetchTakeUpdated();
  (void)marketConfigTakeVisibilityChanged();
  lvglPump();
}

// TTP223 active-high: rising edge wakes BL if dark-off, else cycles screens.
static void pollTouchNav(void) {
  const bool rawHigh = digitalRead(PIN_TOUCH_OUT) == HIGH;
  const uint32_t now = millis();
  if (rawHigh != touchPrevHigh) {
    touchPrevHigh = rawHigh;
    touchStableSinceMs = now;
    return;
  }
  if ((uint32_t)(now - touchStableSinceMs) < kTouchDebounceMs)
    return;
  if (rawHigh == touchStableHigh)
    return;

  const bool wasHigh = touchStableHigh;
  touchStableHigh = rawHigh;
  if (wasHigh || !rawHigh)
    return; // only rising edge

  // Dark-off: wake only (no screen change). Lit: navigate; refresh hold if dark.
  if (blCtrlIsDarkOff()) {
    blCtrlTouchWake();
    return;
  }
  if (blCtrlLuxBelowDark())
    blCtrlTouchWake();

  if (onHomeScreen)
    showChart();
  else if (onChartScreen)
    showMoistureChart();
  else if (onMoistureChartScreen)
    showHome();
}

static void waitForNtp() {
  showLoading("Syncing time...");
  setLoadingProgress(40, true);
  setLoadingCreepCeiling(70);
  const uint32_t start = millis();
  while (!timeSyncIsReady() && (millis() - start) < kNtpWaitMs) {
    loadingPump();
  }
  setLoadingProgress(75, true);
  setLoadingCreepCeiling(0);
  if (timeSyncIsReady())
    Serial.println("NTP sync OK");
  else
    Serial.println("NTP sync timeout");
}

static void closeBootConfigWindow() {
  if (!bootConfigOpen)
    return;
  bootConfigOpen = false;
  wifiConfigRadioOff();
  updateWifiIcon();
  Serial.println("Boot config window closed (1 min)");
}

enum class NtpPhase : uint8_t { Idle, Waking, Waiting, MarketWait };

static NtpPhase ntpPhase = NtpPhase::Idle;
static uint32_t ntpWaitStartMs = 0;
static time_t ntpEpochBefore = 0;
static bool ntpHadTime = false;
static const uint32_t kNtpMarketWaitMs = 90000;

static bool canIdleLightSleep(void) {
  // Market is static (CLIP) — does not block idle. Chart screens are static.
  return (onHomeScreen || onChartScreen || onMoistureChartScreen) &&
         !bootConfigOpen && !wifiConfigIsRadioOn() && wifiConfigCmdIdle() &&
         !marketFetchBusy() && ntpPhase == NtpPhase::Idle;
}

static void serviceDailyNtp() {
  if (ntpPhase == NtpPhase::Idle) {
    if ((int32_t)(millis() - nextNtpSyncMs) < 0)
      return;
    Serial.println("Daily NTP sync…");
    powerSetRadioActive(true);
    if (!wifiConfigRequestWake()) {
      powerSetRadioActive(false);
      nextNtpSyncMs = millis() + kDailySyncMs;
      return;
    }
    ntpPhase = NtpPhase::Waking;
    return;
  }

  if (ntpPhase == NtpPhase::Waking) {
    if (!wifiConfigCmdIdle())
      return;
    if (!wifiConfigIsConnected()) {
      ntpPhase = NtpPhase::Idle;
      nextNtpSyncMs = millis() + kDailySyncMs;
      return;
    }
    timeSyncRequestResync();
    struct tm before;
    ntpHadTime = getLocalTime(&before, 0);
    ntpEpochBefore = ntpHadTime ? mktime(&before) : 0;
    ntpWaitStartMs = millis();
    ntpPhase = NtpPhase::Waiting;
    return;
  }

  if (ntpPhase == NtpPhase::MarketWait) {
    const bool timedOut = (millis() - ntpWaitStartMs) >= kNtpMarketWaitMs;
    // Hold radio for quotes (+ weather on same worker) until idle or timeout.
    if (!timedOut && marketFetchBusy())
      return;
    wifiConfigRadioOff();
    ntpPhase = NtpPhase::Idle;
    nextNtpSyncMs = millis() + kDailySyncMs;
    Serial.println("Daily NTP market catch-up done; WiFi off");
    return;
  }

  // Waiting
  struct tm nowTm;
  bool done = (millis() - ntpWaitStartMs) >= kNtpWaitMs;
  if (!done && getLocalTime(&nowTm, 0)) {
    const time_t t1 = mktime(&nowTm);
    if (!ntpHadTime || t1 != ntpEpochBefore ||
        (millis() - ntpWaitStartMs) > 3000)
      done = true;
  }
  if (!done)
    return;

  // If quotes never arrived this boot, use the NTP Wi‑Fi window to catch up.
  if (!marketFetchHasData() && marketConfigIsVisible()) {
    marketFetchRequestRefresh();
    ntpWaitStartMs = millis();
    ntpPhase = NtpPhase::MarketWait;
    Serial.println("Daily NTP sync done; catching up market…");
    return;
  }

  wifiConfigRadioOff();
  ntpPhase = NtpPhase::Idle;
  nextNtpSyncMs = millis() + kDailySyncMs;
  Serial.println("Daily NTP sync done; WiFi off");
}

void clockAppSetup() {
  // UI preempts the portal task (priority 1), especially on unicore S2 Mini.
  vTaskPrioritySet(NULL, 3);

  // Hold backlight off before anything else — TFT_eSPI used to force it on
  // during ST7789 init while GRAM was still white.
  blCtrlLoadPrefs();
  setBacklight(false);

  Serial.begin(115200);
  delay(500);
  Serial.println();
  Serial.printf("smartClock app + LVGL %u.%u.%u\n", lv_version_major(),
                lv_version_minor(), lv_version_patch());

  lv_init();

  tft.begin();
  // Portrait on 240x320 ST7789.
  tft.setRotation(0);
  tft.fillScreen(TFT_BLACK);
  Serial.printf("TFT setup %s  MOSI=%d SCLK=%d CS=%d DC=%d RST=%d BL=%d\n",
                USER_SETUP_INFO, PIN_TFT_MOSI, PIN_TFT_SCLK, PIN_TFT_CS,
                PIN_TFT_DC, PIN_TFT_RST, PIN_TFT_BL);

  lv_disp_draw_buf_init(&draw_buf, buf, NULL, kDrawBufPixels);

  static lv_disp_drv_t disp_drv;
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = kScreenW;
  disp_drv.ver_res = kScreenH;
  disp_drv.flush_cb = my_disp_flush;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  static lv_indev_drv_t indev_drv;
  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = my_touchpad_read;
  lv_indev_drv_register(&indev_drv);

  ui_init();
  applyDarkTheme();
  batteryBegin();

  pinMode(PIN_TOUCH_OUT, INPUT_PULLDOWN);
  touchPrevHigh = digitalRead(PIN_TOUCH_OUT) == HIGH;
  touchStableHigh = touchPrevHigh;
  touchStableSinceMs = millis();
  Serial.printf("TTP223 touch  OUT=GPIO%d (home→climate→moisture)\n",
                PIN_TOUCH_OUT);

  // Creep progress during STA connect waits inside wifiConfigBegin.
  wifiConfigSetIdleCallback(loadingPump);

  showLoading("Connecting WiFi...");
  setLoadingProgress(5, false);
  setLoadingCreepCeiling(35);
  setBacklight(true);
  Serial.println("UI init done (loading)");

  wifiConfigBegin();
  updateLoadingIp(); // STA or SoftAP IP once WiFi is up
  setLoadingProgress(40, true);
  setLoadingCreepCeiling(0);
  loadingPump();

  if (wifiConfigIsConnected()) {
    timeSyncBegin();
    waitForNtp();
  } else {
    showLoading("WiFi setup mode");
    setLoadingProgress(40, true);
    setLoadingCreepCeiling(40);
    const uint32_t t0 = millis();
    while (millis() - t0 < 1500)
      loadingPump();
    setLoadingCreepCeiling(0);
  }

  bootConfigOpen = wifiConfigIsRadioOn();
  bootConfigUntilMs = millis() + kBootConfigMs;
  nextNtpSyncMs = millis() + kDailySyncMs;
  if (bootConfigOpen)
    Serial.println("Boot config window: 1 min (then WiFi off)");

  bmeSensorBegin();
  lightSensorBegin();
  nextLuxBlMs = millis() + kLuxBlMs;
  nextMarketPageMs = millis() + kMarketPageMs;
  marketPageIndex = 0;
  // Apply lux-based duty once sensor is up (BL already on from loading).
  blCtrlUpdateFromLux();
  weatherFetchBegin();
  marketFetchBegin();
  climateHistoryFetchBegin();
  moistureReadingsFetchBegin();
  // Startup only: stay on the loading screen until quotes are in hand.
  // Later refreshes stay on the market task and paint when ready.
  if (wifiConfigIsConnected() && marketConfigIsVisible()) {
    showLoading("Fetching market...");
    setLoadingProgress(80, true);
    setLoadingCreepCeiling(95);
    marketFetchRequestRefresh();
    const uint32_t marketWaitStart = millis();
    const uint32_t kBootMarketWaitMs = 30000;
    while (!marketFetchHasData() &&
           (millis() - marketWaitStart) < kBootMarketWaitMs) {
      marketFetchService();
      loadingPump();
    }
  }
  // Boot history so chart is not empty until the first 30 min wake.
  // Quotes unblock early; weather HTTPS still runs on the market worker.
  // Fetching history while that TLS session is live (and SoftAP portal is
  // pumping) often yields HTTP -7 on the larger moisture payload.
  if (wifiConfigIsConnected()) {
    showLoading("Fetching history...");
    setLoadingProgress(90, true);
    setLoadingCreepCeiling(98);
    loadingPump();
    const uint32_t histWaitStart = millis();
    const uint32_t kBootHistIdleWaitMs = 20000;
    while (marketFetchBusy() &&
           (millis() - histWaitStart) < kBootHistIdleWaitMs) {
      marketFetchService();
      loadingPump();
    }
    // Capture the post-HTTPS hole before these documents split it.
    marketFetchHoldJsonArena();
    (void)climateHistoryFetchOnce();
    loadingPump();
    if (!moistureReadingsFetchOnce()) {
      Serial.println("moisture readings: boot retry");
      const uint32_t retryStart = millis();
      while (millis() - retryStart < 400)
        loadingPump();
      (void)moistureReadingsFetchOnce();
    }
  }
  dataIngestBegin();

  setLoadingProgress(100, true);
  setLoadingCreepCeiling(0);
  const uint32_t doneStart = millis();
  while (millis() - doneStart < 350)
    loadingPump();

  showHome();
  powerSetRadioActive(wifiConfigIsRadioOn());
}

void clockAppLoop() {
  bool didTimeTick = false;
  bool uiDirty = false;

  pollTouchNav();

  const bool radioOn = wifiConfigIsRadioOn();
  // Keep 240 MHz while a wake/off command is in flight — otherwise the loop
  // sees stale cachedRadioOn=false and drops to 40 MHz mid-STA join.
  const bool radioBusy = !wifiConfigCmdIdle();
  powerSetRadioActive(radioOn || radioBusy);
  powerSetUiBoost(false);
  const bool needFastLvgl = bootConfigOpen || radioOn || radioBusy;

  // Keep UI alive first — WiFi/HTTP/I2C must not starve the clock.
  if (onHomeScreen) {
    struct tm localTm;
    if (timeSyncTick(&localTm)) {
      paintTime(localTm);
      didTimeTick = true;
      // One-shot flush keeps digits from fading between idle slices.
      lv_timer_handler();
      lv_refr_now(NULL);
    } else if (blinkColon()) {
      // Mid-second OFF (~0.5 s) — flush without waiting for next SS tick.
      uiDirty = true;
    }
    if (serviceMoistureBannerBlink())
      uiDirty = true;
    // Climate every 5 s — AHT20 needs ~80 ms; Request/Take avoid delay().
    if ((int32_t)(millis() - nextClimateUiMs) >= 0) {
      bmeSensorRequest();
      nextClimateUiMs = millis() + kClimateUiMs;
    }
    {
      float t = 0, h = 0, p = 0;
      if (bmeSensorTake(&t, &h, &p)) {
        paintClimateUi(true, t, h);
        uiDirty = true;
      }
    }
    serviceMarketPageRotate(&uiDirty);
  }

  // Auto-BL on home or chart (debug chart-only still needs lux).
  if ((onHomeScreen || onChartScreen || onMoistureChartScreen) &&
      (int32_t)(millis() - nextLuxBlMs) >= 0) {
    blCtrlUpdateFromLux();
    nextLuxBlMs = millis() + kLuxBlMs;
  }

  if (wifiConfigTakeColorsChanged()) {
    applyClockColors();
    uiDirty = true;
  }
  if (marketConfigTakeVisibilityChanged()) {
    applyMarketVisibility();
    if (marketConfigIsVisible()) {
      marketPageIndex = 0;
      nextMarketPageMs = millis() + kMarketPageMs;
      updateMarketUi();
    }
    uiDirty = true;
  }

  if (needFastLvgl || didTimeTick || uiDirty)
    lv_timer_handler();

  // Portal DNS/HTTP runs on its own task — do not call wifiConfigLoop here.
  if (bootConfigOpen) {
    if ((int32_t)(millis() - bootConfigUntilMs) >= 0)
      closeBootConfigWindow();
  } else {
    serviceDailyNtp();
  }

  marketFetchService();

  dataIngestLoop(!bootConfigOpen);
  if (dataIngestTakeRadioOff()) {
    wifiConfigRadioOff();
    updateWifiIcon();
  }
  if (onHomeScreen && weatherFetchTakeUpdated()) {
    updateOutdoorWeatherUi();
    lv_timer_handler();
  }
  if (onHomeScreen && marketFetchTakeUpdated()) {
    marketPageIndex = 0;
    nextMarketPageMs = millis() + kMarketPageMs;
    updateMarketUi();
    lv_timer_handler();
  }
  if (onChartScreen && climateHistoryTakeUpdated()) {
    paintChartFromCache();
    lv_timer_handler();
  }
  if (moistureConfigTakeChanged()) {
    // Restart warn episode so new thresholds show immediately.
    clearMoistureBannerEpisode();
    if (onHomeScreen) {
      updateMoistureBannerUi();
      lv_timer_handler();
    }
  }
  if (moistureReadingsTakeUpdated()) {
    // New server sample → restart 1 min blink if still in warn.
    clearMoistureBannerEpisode();
    if (onHomeScreen)
      updateMoistureBannerUi();
    if (onMoistureChartScreen)
      paintMoistureChartFromCache();
    lv_timer_handler();
  }
  if (onHomeScreen)
    updateWifiIcon();

  if (canIdleLightSleep()) {
    if (!idleSleepActive) {
      idleSleepActive = true;
      Serial.println("Power: idle (CPU 40 MHz, poll ≤100 ms)");
    }
    // Short slices so HH/MM/SS keep ticking; long delay(1s) looked frozen.
    uint64_t sleepUs = powerUsUntilNextSecond();
    if (sleepUs > 100000ULL)
      sleepUs = 100000ULL;
    const uint32_t now = millis();
    auto clampWakeMs = [&](uint32_t deadlineMs) {
      const int32_t left = (int32_t)(deadlineMs - now);
      if (left <= 0)
        return;
      uint64_t us = (uint64_t)left * 1000ULL;
      if (us < 20000ULL)
        us = 20000ULL;
      if (us < sleepUs)
        sleepUs = us;
    };
    clampWakeMs(nextClimateUiMs);
    clampWakeMs(nextLuxBlMs);
    clampWakeMs(nextNtpSyncMs);
    if (onHomeScreen && marketConfigIsVisible())
      clampWakeMs(nextMarketPageMs);

    // Light sleep when BL is off (LEDC idle), or auto-off with BL held
    // digital HIGH. Auto-dim PWM must stay awake — LEDC stops in light sleep.
    const bool blOff = !blCtrlWantOn() || blCtrlDuty() == 0;
    if (blOff) {
      esp_sleep_enable_timer_wakeup(sleepUs);
      esp_light_sleep_start();
      blCtrlReapplyAfterSleep();
    } else if (!blCtrlAutoEnabled() && blCtrlWantOn()) {
      pinMode(PIN_TFT_BL, OUTPUT);
      digitalWrite(PIN_TFT_BL, HIGH);
      esp_sleep_enable_timer_wakeup(sleepUs);
      esp_light_sleep_start();
      blCtrlReapplyAfterSleep();
    } else {
      delay((uint32_t)(sleepUs / 1000ULL));
    }
  } else {
    if (idleSleepActive) {
      idleSleepActive = false;
      Serial.println("Power: leave idle");
    }
    // Portal / radio: ~5 ms LVGL cadence.
    delay(needFastLvgl ? 5 : 30);
  }
}

#else

void clockAppSetup() {}
void clockAppLoop() {}

#endif
