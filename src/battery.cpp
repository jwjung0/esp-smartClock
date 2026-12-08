#include "battery.h"

#include "board_pins.h"

#include <Arduino.h>

// Equal 10k / 10k divider: Vcell = 2 * Vadc.
// Linear percent: 3.30 V = 0, 4.10 V = 100 (charger top).
static const uint32_t kDividerScale = 2;
static const int kEmptyMv = 3300;
static const int kFullMv = 4100;
static const uint32_t kSampleMs = 5000;
static const int kSamples = 8;

static int cachedPct = 0;
static bool haveSample = false;
static uint32_t nextSampleMs = 0;

static int readCellMv() {
  // First conversion charges the sample cap; drop it.
  (void)analogReadMilliVolts(PIN_BAT_ADC);
  uint32_t sum = 0;
  for (int i = 0; i < kSamples; ++i)
    sum += analogReadMilliVolts(PIN_BAT_ADC);
  return (int)((sum / (uint32_t)kSamples) * kDividerScale);
}

static int mvToPercent(int cellMv) {
  if (cellMv <= kEmptyMv)
    return 0;
  if (cellMv >= kFullMv)
    return 100;
  return (cellMv - kEmptyMv) * 100 / (kFullMv - kEmptyMv);
}

void batteryBegin() {
  pinMode(PIN_BAT_ADC, INPUT); // no pull: it would skew the divider tap
  analogSetPinAttenuation(PIN_BAT_ADC, ADC_11db);
  Serial.printf("Battery ADC  GPIO%d  10k/10k  %d-%d mV\n", PIN_BAT_ADC,
                kEmptyMv, kFullMv);
  (void)batteryPercent();
}

int batteryPercent() {
  const uint32_t now = millis();
  if (haveSample && (int32_t)(now - nextSampleMs) < 0)
    return cachedPct;

  const int cellMv = readCellMv();
  const int pct = mvToPercent(cellMv);
  if (!haveSample || pct != cachedPct)
    Serial.printf("Battery %d  cell=%d mV\n", pct, cellMv);
  cachedPct = pct;
  haveSample = true;
  nextSampleMs = now + kSampleMs;
  return cachedPct;
}
