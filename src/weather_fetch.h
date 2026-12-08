#pragma once

#include <stddef.h>
#include <time.h>

#if defined(__cplusplus)
extern "C" {
#endif

void weatherFetchBegin(void);

// HTTPS fetch Naver KMA. Requires STA already connected.
bool weatherFetchOnce(void);

bool weatherFetchHasData(void);
bool weatherFetchTakeUpdated(void); // true once per successful update

bool weatherFetchGet(float *tempC, float *humidityPct, char *mainOut,
                     size_t mainOutLen);

// Condition id: Naver wetrCd.
bool weatherFetchGetId(int *idOut);

// true when outdoor snapshot is valid (always Naver).
bool weatherFetchIsNaver(void);

bool weatherConfigPreferNaver(void);
const char *weatherConfigSourceId(void); // always "naver"
bool weatherConfigSetSource(const char *src); // accepts "naver" only

// UTC unix sunrise/sunset from last successful fetch.
bool weatherFetchGetSunTimes(time_t *sunrise, time_t *sunset);

// Daily forecast high/low °C (when available).
bool weatherFetchGetHiLo(float *hiC, float *loC);

#if defined(__cplusplus)
}
#endif
