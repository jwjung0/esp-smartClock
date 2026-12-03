#pragma once

#include <stddef.h>
#include <stdbool.h>

#if defined(__cplusplus)
#include <Arduino.h>
#endif

#if defined(__cplusplus)
extern "C" {
#endif

#define MARKET_MAX_QUOTES 8
#define MARKET_MAX_CUSTOM 4
#define MARKET_TAG_LEN 16
#define MARKET_CODE_LEN 16

typedef struct {
  char tag[MARKET_TAG_LEN];
  float price;
  float pct; // signed percent change; 0 = unchanged
  bool valid;
} MarketQuote;

void marketFetchBegin(void);

// Queue a background refetch. Never blocks the UI task.
void marketFetchRequestRefresh(void);
// After the next market worker pass (quotes/weather), also GET climate +
// moisture history (ingest wake). Cleared once attempted.
void marketFetchRequestHistoryAfter(void);
// Grab the large contiguous hole left after boot HTTPS, before history JSON
// splits it (that left largest≈16KB and mbedtls_ssl_setup returned -141).
void marketFetchHoldJsonArena(void);
// Borrow the held arena as a scratch buffer (portal HTML). Does not free it —
// freeing then reallocating fragments the TLS hole. False if not held.
bool marketFetchArenaScratch(uint8_t **ptr, size_t *cap);
// True while a background fetch is queued or running.
bool marketFetchBusy(void);
// Apply finished background results on the LVGL/main loop.
void marketFetchService(void);

bool marketFetchHasData(void);
bool marketFetchTakeUpdated(void); // true once per successful fetch

size_t marketFetchCount(void);
bool marketFetchGetAt(size_t index, MarketQuote *out);

#if defined(__cplusplus)
} // extern "C"

// Config portal helpers (C++ only).
void marketFetchReloadFromNvs(void);
bool marketConfigGetJson(String &out);
// Apply JSON from portal; on success persists NVS and reloads slots.
// Optional errMsg receives a short reason on failure.
bool marketConfigApplyJson(const char *json, String *errMsg);
bool marketConfigIsVisible(void);
bool marketConfigTakeVisibilityChanged(void);
#endif
