#include "weather_fetch.h"

#if defined(FIRMWARE_MODE_APP) || defined(FIRMWARE_MODE_CHECKUP)

#include "weather_config.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

struct WeatherSnap {
  bool valid;
  float tempC;
  float humidityPct;
  char main[16];
  int id;
  bool hasSun;
  time_t sunrise;
  time_t sunset;
  bool hasHiLo;
  float tempHiC;
  float tempLoC;
};

static WeatherSnap naverSnap;
static bool hasData = false;
static volatile bool updatedFlag = false;
static float cachedTempC = NAN;
static float cachedHumidityPct = NAN;
static char cachedMain[16] = "";
static int cachedId = 0;
static bool hasSunTimes = false;
static time_t cachedSunrise = 0;
static time_t cachedSunset = 0;
static bool hasHiLo = false;
static float cachedTempHiC = NAN;
static float cachedTempLoC = NAN;

static void clearSnap(WeatherSnap *s) {
  if (!s)
    return;
  s->valid = false;
  s->tempC = NAN;
  s->humidityPct = NAN;
  s->main[0] = '\0';
  s->id = 0;
  s->hasSun = false;
  s->sunrise = 0;
  s->sunset = 0;
  s->hasHiLo = false;
  s->tempHiC = NAN;
  s->tempLoC = NAN;
}

// Normalize hi/lo and expand the band so current temp can sit on the bar.
static void setSnapHiLo(WeatherSnap *s, float hi, float lo) {
  if (!s || isnan(hi) || isnan(lo))
    return;
  if (hi < lo) {
    const float tmp = hi;
    hi = lo;
    lo = tmp;
  }
  if (!isnan(s->tempC)) {
    if (s->tempC > hi)
      hi = s->tempC;
    if (s->tempC < lo)
      lo = s->tempC;
  }
  s->tempHiC = hi;
  s->tempLoC = lo;
  s->hasHiLo = true;
}

static void publishSnap(void) {
  if (!naverSnap.valid) {
    hasData = false;
    cachedTempC = NAN;
    cachedHumidityPct = NAN;
    cachedMain[0] = '\0';
    cachedId = 0;
    hasSunTimes = false;
    cachedSunrise = 0;
    cachedSunset = 0;
    hasHiLo = false;
    cachedTempHiC = NAN;
    cachedTempLoC = NAN;
    return;
  }

  hasData = true;
  cachedTempC = naverSnap.tempC;
  cachedHumidityPct = naverSnap.humidityPct;
  strncpy(cachedMain, naverSnap.main, sizeof(cachedMain) - 1);
  cachedMain[sizeof(cachedMain) - 1] = '\0';
  cachedId = naverSnap.id;
  hasSunTimes = naverSnap.hasSun;
  cachedSunrise = naverSnap.sunrise;
  cachedSunset = naverSnap.sunset;
  hasHiLo = naverSnap.hasHiLo;
  cachedTempHiC = naverSnap.tempHiC;
  cachedTempLoC = naverSnap.tempLoC;
}

// Map Naver wetrCd / wetrTxt → condition main + keep numeric wetrCd as id.
static void classifyNaver(const char *wetrCd, const char *wetrTxt, char *mainOut,
                          size_t mainLen, int *idOut) {
  const int cd = wetrCd && wetrCd[0] ? atoi(wetrCd) : 0;
  if (idOut)
    *idOut = cd;
  if (!mainOut || mainLen == 0)
    return;
  mainOut[0] = '\0';

  if (wetrTxt && wetrTxt[0]) {
    if (strstr(wetrTxt, "낙뢰") || strstr(wetrTxt, "천둥")) {
      strncpy(mainOut, "Thunderstorm", mainLen - 1);
    } else if (strstr(wetrTxt, "눈")) {
      strncpy(mainOut, "Snow", mainLen - 1);
    } else if (strstr(wetrTxt, "비") || strstr(wetrTxt, "소나기") ||
               strstr(wetrTxt, "빗방울")) {
      strncpy(mainOut, "Rain", mainLen - 1);
    } else if (strstr(wetrTxt, "안개") || strstr(wetrTxt, "황사") ||
               strstr(wetrTxt, "연무") || strstr(wetrTxt, "박무") ||
               strstr(wetrTxt, "먼지")) {
      strncpy(mainOut, "Mist", mainLen - 1);
    } else if (strstr(wetrTxt, "맑음")) {
      strncpy(mainOut, "Clear", mainLen - 1);
    } else if (strstr(wetrTxt, "구름")) {
      strncpy(mainOut, "Clouds", mainLen - 1);
    } else if (strstr(wetrTxt, "흐림")) {
      strncpy(mainOut, "Clouds", mainLen - 1);
      if (idOut && *idOut == 0)
        *idOut = 7;
    }
  }

  if (mainOut[0]) {
    mainOut[mainLen - 1] = '\0';
    return;
  }

  // Code-only fallback (common Naver / KMA ico_wt codes).
  switch (cd) {
  case 1:
    strncpy(mainOut, "Clear", mainLen - 1);
    break;
  case 2:
  case 3:
  case 5:
  case 6:
    strncpy(mainOut, "Clouds", mainLen - 1);
    break;
  case 7:
  case 8:
    strncpy(mainOut, "Clouds", mainLen - 1);
    break;
  case 9:
  case 10:
  case 11:
  case 12:
  case 40:
  case 41:
  case 42:
    strncpy(mainOut, "Rain", mainLen - 1);
    break;
  case 13:
  case 14:
  case 15:
  case 16:
  case 17:
    strncpy(mainOut, "Snow", mainLen - 1);
    break;
  case 29:
  case 30:
  case 31:
  case 32:
  case 33:
  case 34:
    strncpy(mainOut, "Thunderstorm", mainLen - 1);
    break;
  default:
    strncpy(mainOut, "Clouds", mainLen - 1);
    break;
  }
  mainOut[mainLen - 1] = '\0';
}

// Naver sun times are local KST wall-clock HHMMSS + aplYmd YYYYMMDD.
static bool naverLocalToUnix(const char *ymd, const char *hhmmss, time_t *out) {
  if (!ymd || !hhmmss || !out || strlen(ymd) < 8 || strlen(hhmmss) < 6)
    return false;
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
  if (sscanf(ymd, "%4d%2d%2d", &y, &mo, &d) != 3)
    return false;
  if (sscanf(hhmmss, "%2d%2d%2d", &h, &mi, &s) != 3)
    return false;
  struct tm t;
  memset(&t, 0, sizeof(t));
  t.tm_year = y - 1900;
  t.tm_mon = mo - 1;
  t.tm_mday = d;
  t.tm_hour = h;
  t.tm_min = mi;
  t.tm_sec = s;
  t.tm_isdst = -1;
  const time_t tt = mktime(&t); // device TZ is KST via configTime(+9)
  if (tt == (time_t)-1)
    return false;
  *out = tt;
  return true;
}

static bool fetchNaver(void) {
  if (!NAVER_WEATHER_REGION_CODE || !NAVER_WEATHER_REGION_CODE[0]) {
    Serial.println("weather fetch Naver: missing region code");
    return false;
  }

  // choiceQuery={"nowSynthesisFcast":{"naverRgnCd":"<code>","cpName":"KMA"}}
  char url[384];
  snprintf(url, sizeof(url),
           "https://weather.naver.com/choiceApi/api?choiceQuery="
           "%%7B%%22nowSynthesisFcast%%22%%3A%%7B%%22naverRgnCd%%22%%3A%%22%s"
           "%%22%%2C%%22cpName%%22%%3A%%22KMA%%22%%7D%%7D",
           NAVER_WEATHER_REGION_CODE);

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(8000);
  http.setReuse(false);
  http.setUserAgent("Mozilla/5.0 (ESP32) esp-smartClock/1.0");
  if (!http.begin(client, url)) {
    Serial.println("weather fetch Naver: http.begin failed");
    return false;
  }
  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Encoding", "identity");
  http.addHeader("Referer", "https://weather.naver.com/");

  yield();
  const int code = http.GET();
  String body = http.getString();
  http.end();
  yield();

  if (code != HTTP_CODE_OK) {
    Serial.printf("weather fetch Naver: HTTP %d\n", code);
    if (body.length()) {
      body.replace('\n', ' ');
      if (body.length() > 160)
        body = body.substring(0, 160);
      Serial.printf("weather fetch Naver: %s\n", body.c_str());
    }
    return false;
  }

  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    Serial.printf("weather fetch Naver: JSON %s\n", err.c_str());
    return false;
  }

  JsonObject nowFcast =
      doc["results"]["choiceResult"]["nowSynthesisFcast"]["nowFcast"]
          .as<JsonObject>();
  if (nowFcast.isNull() ||
      (!nowFcast["tmpr"].is<float>() && !nowFcast["tmpr"].is<int>() &&
       !nowFcast["tmpr"].is<double>())) {
    Serial.println("weather fetch Naver: missing nowFcast.tmpr");
    return false;
  }

  WeatherSnap snap;
  clearSnap(&snap);
  snap.tempC = nowFcast["tmpr"].as<float>();
  snap.humidityPct = nowFcast["humd"] | NAN;
  const char *wetrCd = nowFcast["wetrCd"] | "";
  const char *wetrTxt = nowFcast["wetrTxt"] | "";
  classifyNaver(wetrCd, wetrTxt, snap.main, sizeof(snap.main), &snap.id);

  JsonArray sunList =
      doc["results"]["choiceResult"]["nowSynthesisFcast"]["sunRiseSetList"]
          .as<JsonArray>();
  if (!sunList.isNull() && sunList.size() > 0) {
    JsonObject sun0 = sunList[0].as<JsonObject>();
    const char *ymd = sun0["aplYmd"] | (nowFcast["aplYmd"] | "");
    const char *rise = sun0["sriseTm"] | "";
    const char *set = sun0["ssetTm"] | "";
    time_t sunrise = 0, sunset = 0;
    if (naverLocalToUnix(ymd, rise, &sunrise) &&
        naverLocalToUnix(ymd, set, &sunset) && sunset > sunrise) {
      snap.sunrise = sunrise;
      snap.sunset = sunset;
      snap.hasSun = true;
    }
  }

  // Today's daily hi/lo from weekly forecast (aplYmd = KST YYYYMMDD).
  char todayYmd[16] = "";
  {
    time_t now = time(nullptr);
    struct tm localTm;
    if (now > 0 && localtime_r(&now, &localTm)) {
      const int y = localTm.tm_year + 1900;
      const int m = localTm.tm_mon + 1;
      const int d = localTm.tm_mday;
      if (y >= 2000 && y <= 2100 && m >= 1 && m <= 12 && d >= 1 && d <= 31)
        snprintf(todayYmd, sizeof(todayYmd), "%04d%02d%02d", y, m, d);
    }
  }
  JsonArray weekList =
      doc["results"]["choiceResult"]["nowSynthesisFcast"]["weeklyFcastList"]
          .as<JsonArray>();
  if (!weekList.isNull() && weekList.size() > 0) {
    JsonObject day = weekList[0].as<JsonObject>();
    if (todayYmd[0]) {
      for (JsonObject cand : weekList) {
        const char *ymd = cand["aplYmd"] | "";
        if (ymd[0] && strcmp(ymd, todayYmd) == 0) {
          day = cand;
          break;
        }
      }
    }
    const bool hasMin = day["minTmpr"].is<float>() || day["minTmpr"].is<int>() ||
                        day["minTmpr"].is<double>();
    const bool hasMax = day["maxTmpr"].is<float>() || day["maxTmpr"].is<int>() ||
                        day["maxTmpr"].is<double>();
    if (hasMin && hasMax)
      setSnapHiLo(&snap, day["maxTmpr"].as<float>(), day["minTmpr"].as<float>());
  }

  snap.valid = true;
  naverSnap = snap;
  if (snap.hasHiLo) {
    Serial.printf("weather fetch Naver ok  T=%.1f RH=%.0f main=%s wetrCd=%d "
                  "txt=%s hi=%.1f lo=%.1f\n",
                  snap.tempC, snap.humidityPct, snap.main, snap.id, wetrTxt,
                  snap.tempHiC, snap.tempLoC);
  } else {
    Serial.printf(
        "weather fetch Naver ok  T=%.1f RH=%.0f main=%s wetrCd=%d txt=%s\n",
        snap.tempC, snap.humidityPct, snap.main, snap.id, wetrTxt);
  }
  return true;
}

void weatherFetchBegin(void) {
  clearSnap(&naverSnap);
  hasData = false;
  updatedFlag = false;
  cachedTempC = NAN;
  cachedHumidityPct = NAN;
  cachedMain[0] = '\0';
  cachedId = 0;
  hasSunTimes = false;
  cachedSunrise = 0;
  cachedSunset = 0;
  hasHiLo = false;
  cachedTempHiC = NAN;
  cachedTempLoC = NAN;
#if defined(FIRMWARE_MODE_CHECKUP)
  Serial.println("weather fetch: Naver (checkup)");
#else
  Serial.println("weather fetch: Naver (ingest wake)");
#endif
}

bool weatherFetchHasData(void) { return hasData; }

bool weatherFetchTakeUpdated(void) {
  if (!updatedFlag)
    return false;
  updatedFlag = false;
  return true;
}

bool weatherFetchGet(float *tempC, float *humidityPct, char *mainOut,
                     size_t mainOutLen) {
  if (!hasData)
    return false;
  if (tempC)
    *tempC = cachedTempC;
  if (humidityPct)
    *humidityPct = cachedHumidityPct;
  if (mainOut && mainOutLen > 0) {
    strncpy(mainOut, cachedMain, mainOutLen - 1);
    mainOut[mainOutLen - 1] = '\0';
  }
  return true;
}

bool weatherFetchGetId(int *idOut) {
  if (!hasData)
    return false;
  if (idOut)
    *idOut = cachedId;
  return true;
}

bool weatherFetchIsNaver(void) { return hasData; }

bool weatherConfigPreferNaver(void) { return true; }

const char *weatherConfigSourceId(void) { return "naver"; }

bool weatherConfigSetSource(const char *src) {
  if (!src || !src[0])
    return false;
  String s(src);
  s.trim();
  s.toLowerCase();
  return s == "naver";
}

bool weatherFetchGetSunTimes(time_t *sunrise, time_t *sunset) {
  if (!hasSunTimes)
    return false;
  if (sunrise)
    *sunrise = cachedSunrise;
  if (sunset)
    *sunset = cachedSunset;
  return true;
}

bool weatherFetchGetHiLo(float *hiC, float *loC) {
  if (!hasData || !hasHiLo)
    return false;
  if (hiC)
    *hiC = cachedTempHiC;
  if (loC)
    *loC = cachedTempLoC;
  return true;
}

bool weatherFetchOnce(void) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("weather fetch: not connected");
    return false;
  }

  if (!fetchNaver())
    return false;

  publishSnap();
  updatedFlag = true;
  Serial.printf("weather active=Naver  T=%.1f RH=%.0f main=%s id=%d\n",
                cachedTempC, cachedHumidityPct, cachedMain, cachedId);
  return true;
}

#else

void weatherFetchBegin(void) {}
bool weatherFetchOnce(void) { return false; }
bool weatherFetchHasData(void) { return false; }
bool weatherFetchTakeUpdated(void) { return false; }
bool weatherFetchGet(float *, float *, char *, size_t) { return false; }
bool weatherFetchGetId(int *) { return false; }
bool weatherFetchIsNaver(void) { return false; }
bool weatherConfigPreferNaver(void) { return true; }
const char *weatherConfigSourceId(void) { return "naver"; }
bool weatherConfigSetSource(const char *) { return false; }
bool weatherFetchGetSunTimes(time_t *, time_t *) { return false; }
bool weatherFetchGetHiLo(float *, float *) { return false; }

#endif
