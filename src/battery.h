#pragma once

// Two equal 10k resistors from LiPo + (cell / TP4056 B+) to GND.
// The ADC tap is the midpoint, so Vcell = 2 * Vadc.
// Percent is linear: 3.30 V = 0, 4.10 V = 100 (charger top).

void batteryBegin();

// 0–100. The ADC is read at most once every 5 s.
int batteryPercent();
