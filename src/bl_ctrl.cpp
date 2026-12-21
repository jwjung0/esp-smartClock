#include "bl_ctrl.h"

#include "board_pins.h"
#include "light_sensor.h"

#include <Arduino.h>
#include <Preferences.h>
#include <math.h>

static const int kBlPwmFreqHz = 5000;
static const int kBlPwmBits = 8;
static const int kBlPwmMax = (1 << kBlPwmBits) - 1; // 255

// Lux→BL for indoor rooms (duty from portal night/day %). Snap EMA on big
// jumps. luxBright must be reachable indoors so Day 100% can hit full PWM.
static const uint8_t kBlNightPctDefault = 20; // floor in dark
static const uint8_t kBlDayPctDefault = 80;   // peak in bright room
static const float kLuxOffDefault = 1.0f;     // at → night duty; below → off
static const float kLuxOffMin = 0.1f;
static const float kLuxOffMax = 100.0f;
static const float kLuxBrightDefault = 450.0f; // at/above → day duty (indoor)
static const float kLuxBrightMax = 2000.0f;
static const float kLuxEmaAlpha = 0.55f;
static const float kLuxSnapRatio = 2.5f;    // |lux/ema| beyond this → snap
static const uint32_t kTouchWakeMs = 30000; // tap keeps BL on while dark

static const char *kPrefsUiNs = "clockui";
static const char *kKeyBlAuto = "bl_auto";
static const char *kKeyBlLuxOff = "bl_luxoff";
static const char *kKeyBlLuxDay = "bl_luxday";
static const char *kKeyBlNight = "bl_night";
static const char *kKeyBlDay = "bl_day";

#ifndef ESP_ARDUINO_VERSION_MAJOR
#define ESP_ARDUINO_VERSION_MAJOR 2
#endif
#if ESP_ARDUINO_VERSION_MAJOR < 3
static const int kBlLedcChannel = 0;
#endif

static bool pwmReady = false;
static bool wantOn = false;
static bool autoEnabled = true;
static bool prefsLoaded = false;
static bool darkOff = false;
static float luxOff = kLuxOffDefault;
static float luxBright = kLuxBrightDefault;
static uint8_t nightPct = kBlNightPctDefault;
static uint8_t dayPct = kBlDayPctDefault;
static float luxEma = NAN;
static float luxRaw = NAN;
static int dutyCurrent = kBlPwmMax;
static uint32_t touchWakeUntilMs = 0;

static int pctToDuty(uint8_t pct) {
  if (pct < 1)
    pct = 1;
  if (pct > 100)
    pct = 100;
  return (int)lroundf((float)pct * (float)kBlPwmMax / 100.0f);
}

static float clampLuxOff(float v) {
  if (!isfinite(v) || v < kLuxOffMin)
    return kLuxOffMin;
  if (v > kLuxOffMax)
    return kLuxOffMax;
  return v;
}

static float clampLuxBright(float v, float nightLux) {
  if (!isfinite(v))
    v = kLuxBrightDefault;
  if (v > kLuxBrightMax)
    v = kLuxBrightMax;
  float minV = nightLux + 1.0f;
  if (minV > kLuxBrightMax)
    minV = kLuxBrightMax;
  if (v < minV)
    v = minV;
  return v;
}

static void clampNightDay(uint8_t *nightInOut, uint8_t *dayInOut) {
  uint8_t n = nightInOut ? *nightInOut : kBlNightPctDefault;
  uint8_t d = dayInOut ? *dayInOut : kBlDayPctDefault;
  if (n < 1)
    n = 1;
  if (n > 100)
    n = 100;
  if (d < 1)
    d = 1;
  if (d > 100)
    d = 100;
  if (n > d)
    n = d;
  if (nightInOut)
    *nightInOut = n;
  if (dayInOut)
    *dayInOut = d;
}

static void ensurePwm(void) {
  if (pwmReady)
    return;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(PIN_TFT_BL, kBlPwmFreqHz, kBlPwmBits);
#else
  ledcSetup(kBlLedcChannel, kBlPwmFreqHz, kBlPwmBits);
  ledcAttachPin(PIN_TFT_BL, kBlLedcChannel);
#endif
  pwmReady = true;
}

static void holdBlGpioLow(void) {
  if (pwmReady) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcDetach(PIN_TFT_BL);
#else
    ledcDetachPin(PIN_TFT_BL);
#endif
    pwmReady = false;
  }
  pinMode(PIN_TFT_BL, OUTPUT);
  digitalWrite(PIN_TFT_BL, LOW);
}

static void writeDuty(int duty) {
  if (duty < 0)
    duty = 0;
  if (duty > kBlPwmMax)
    duty = kBlPwmMax;
  dutyCurrent = duty;
  if (duty == 0) {
    if (pwmReady) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
      ledcWrite(PIN_TFT_BL, 0);
#else
      ledcWrite(kBlLedcChannel, 0);
#endif
    } else {
      pinMode(PIN_TFT_BL, OUTPUT);
      digitalWrite(PIN_TFT_BL, LOW);
    }
    return;
  }
  ensurePwm();
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(PIN_TFT_BL, (uint32_t)duty);
#else
  ledcWrite(kBlLedcChannel, (uint32_t)duty);
#endif
}

static int luxToDuty(float lux) {
  const int dutyMin = pctToDuty(nightPct);
  const int dutyCap = pctToDuty(dayPct);
  if (lux <= luxOff)
    return dutyMin;
  if (lux >= luxBright)
    return dutyCap;
  const float denom = log10f(luxBright) - log10f(luxOff);
  if (!(denom > 0.0f))
    return dutyCap;
  const float t = (log10f(lux) - log10f(luxOff)) / denom;
  const float tc = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
  // Ease-in: pure log-lux lifts dim rooms too fast (lux 8 of 2→200 ≈ 34%).
  const float eased = tc * tc;
  return dutyMin + (int)lroundf(eased * (float)(dutyCap - dutyMin));
}

static bool touchWakeActive(void) {
  return (int32_t)(millis() - touchWakeUntilMs) < 0;
}

static void applyBrightness(void) {
  if (!wantOn) {
    darkOff = false;
    writeDuty(0);
    return;
  }
  if (!autoEnabled) {
    darkOff = false;
    touchWakeUntilMs = 0;
    writeDuty(kBlPwmMax);
    return;
  }

  float lux = 0;
  if (lightSensorOk() && lightSensorReadLux(&lux)) {
    luxRaw = lux;
    if (isnan(luxEma)) {
      luxEma = lux;
    } else {
      const float hi = lux > luxEma ? lux : luxEma;
      const float lo = lux < luxEma ? lux : luxEma;
      // Cover/uncover: don't crawl toward the new level over many samples.
      if (lo > 1.0f && hi / lo >= kLuxSnapRatio)
        luxEma = lux;
      else
        luxEma = kLuxEmaAlpha * lux + (1.0f - kLuxEmaAlpha) * luxEma;
    }
    // Dark-off latches until touch. Ambient rising alone never clears it.
    if (touchWakeActive()) {
      darkOff = false;
      writeDuty(luxToDuty(luxEma));
      // Bright enough during wake → graduate to normal auto-on (stay lit).
      if (luxEma >= luxOff)
        touchWakeUntilMs = 0;
    } else if (darkOff) {
      writeDuty(0);
    } else if (luxEma < luxOff) {
      darkOff = true;
      writeDuty(0);
    } else {
      writeDuty(luxToDuty(luxEma));
    }
    // Monitor only.
    const int blPct =
        (int)lroundf((float)dutyCurrent * 100.0f / (float)kBlPwmMax);
    Serial.printf("lux=%.1f  bl=%d%%\n", lux, blPct);
  } else {
    luxRaw = NAN;
    darkOff = false;
    writeDuty(pctToDuty(dayPct)); // auto-on, no sensor → day peak, not full
  }
}

void blCtrlBegin(void) {
  if (!prefsLoaded)
    blCtrlLoadPrefs();
  ensurePwm();
  writeDuty(0);
}

void blCtrlLoadPrefs(void) {
  Preferences prefs;
  if (prefs.begin(kPrefsUiNs, true)) {
    autoEnabled = prefs.getBool(kKeyBlAuto, true);
    luxOff = prefs.getFloat(kKeyBlLuxOff, kLuxOffDefault);
    luxBright = prefs.getFloat(kKeyBlLuxDay, kLuxBrightDefault);
    nightPct = (uint8_t)prefs.getUChar(kKeyBlNight, kBlNightPctDefault);
    dayPct = (uint8_t)prefs.getUChar(kKeyBlDay, kBlDayPctDefault);
    prefs.end();
  } else {
    autoEnabled = true;
    luxOff = kLuxOffDefault;
    luxBright = kLuxBrightDefault;
    nightPct = kBlNightPctDefault;
    dayPct = kBlDayPctDefault;
  }
  luxOff = clampLuxOff(luxOff);
  luxBright = clampLuxBright(luxBright, luxOff);
  clampNightDay(&nightPct, &dayPct);
  prefsLoaded = true;
}

void blCtrlUpdateFromLux(void) {
  if (!wantOn || !autoEnabled)
    return;
  applyBrightness();
}

void blCtrlSetOn(bool on) {
  blCtrlBegin();
  wantOn = on;
  applyBrightness();
}

int blCtrlDuty(void) { return dutyCurrent; }

float blCtrlLuxRaw(void) { return luxRaw; }

float blCtrlLuxEma(void) { return luxEma; }

bool blCtrlAutoEnabled(void) {
  if (!prefsLoaded)
    blCtrlLoadPrefs();
  return autoEnabled;
}

void blCtrlSetAutoEnabled(bool enabled) {
  if (!prefsLoaded)
    blCtrlLoadPrefs();
  autoEnabled = enabled;
  Preferences prefs;
  if (prefs.begin(kPrefsUiNs, false)) {
    prefs.putBool(kKeyBlAuto, autoEnabled);
    prefs.end();
  }
  if (wantOn)
    applyBrightness();
  Serial.printf("BL auto brightness %s\n", autoEnabled ? "ON" : "OFF");
}

float blCtrlLuxOff(void) {
  if (!prefsLoaded)
    blCtrlLoadPrefs();
  return luxOff;
}

float blCtrlLuxBright(void) {
  if (!prefsLoaded)
    blCtrlLoadPrefs();
  return luxBright;
}

uint8_t blCtrlNightPct(void) {
  if (!prefsLoaded)
    blCtrlLoadPrefs();
  return nightPct;
}

uint8_t blCtrlDayPct(void) {
  if (!prefsLoaded)
    blCtrlLoadPrefs();
  return dayPct;
}

bool blCtrlSetLevels(float nightLuxIn, float dayLuxIn, uint8_t nightIn,
                     uint8_t dayIn) {
  if (!prefsLoaded)
    blCtrlLoadPrefs();
  luxOff = clampLuxOff(nightLuxIn);
  luxBright = clampLuxBright(dayLuxIn, luxOff);
  clampNightDay(&nightIn, &dayIn);
  nightPct = nightIn;
  dayPct = dayIn;
  Preferences prefs;
  if (prefs.begin(kPrefsUiNs, false)) {
    prefs.putFloat(kKeyBlLuxOff, luxOff);
    prefs.putFloat(kKeyBlLuxDay, luxBright);
    prefs.putUChar(kKeyBlNight, nightPct);
    prefs.putUChar(kKeyBlDay, dayPct);
    prefs.end();
  }
  // Portal Apply: re-check dark-off against the new Night lux so PWM updates
  // now.
  if (!isnan(luxEma) && luxEma >= luxOff)
    darkOff = false;
  if (wantOn)
    applyBrightness();
  Serial.printf("BL nightLux=%.1f dayLux=%.1f night=%u%% day=%u%%\n",
                (double)luxOff, (double)luxBright, (unsigned)nightPct,
                (unsigned)dayPct);
  return true;
}

bool blCtrlWantOn(void) { return wantOn; }

bool blCtrlIsDarkOff(void) { return darkOff; }

bool blCtrlLuxBelowDark(void) {
  return autoEnabled && !isnan(luxEma) && luxEma < luxOff;
}

void blCtrlTouchWake(void) {
  if (!wantOn || !autoEnabled)
    return;
  touchWakeUntilMs = millis() + kTouchWakeMs;
  applyBrightness();
}

void blCtrlReapplyAfterSleep(void) {
  // Light sleep gates LEDC. Stay-off: GPIO LOW, no re-attach (avoids HAL spam).
  if (!wantOn || darkOff || dutyCurrent == 0) {
    holdBlGpioLow();
    dutyCurrent = 0;
    return;
  }
  pwmReady = false;
  ensurePwm();
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(PIN_TFT_BL, (uint32_t)dutyCurrent);
#else
  ledcWrite(kBlLedcChannel, (uint32_t)dutyCurrent);
#endif
}
