#pragma once

// Two equal 10k resistors from the booster input (cell) to GND.
// The ADC tap is the midpoint, so Vcell = 2 * Vadc.
// Percent is linear: 3.30 V = 0, 4.20 V = 100.

void batteryBegin();

// 0–100. The ADC is read at most once every 5 s.
int batteryPercent();
