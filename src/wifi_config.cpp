#include "wifi_config.h"

#if defined(FIRMWARE_MODE_APP)

#include "bl_ctrl.h"
#include "json_arena.h"
#include "market_fetch.h"
#include "moisture_readings_fetch.h"
#include "power_policy.h"
#include "wifi_portal_html.h"

#include <ArduinoJson.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <errno.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sys/socket.h>

static Preferences prefs;
static WebServer server(80);
static DNSServer dnsServer;

static bool softApActive = false;
static bool httpStarted = false;
static bool colorsChanged = false;
static WifiConfigIdleCb idleCb = nullptr;
static TaskHandle_t portalTaskHandle = nullptr;
static bool portalTaskStarted = false;

enum class PortalCmd : uint8_t { None = 0, RadioOff, WakeSta };
static volatile PortalCmd portalPending = PortalCmd::None;
static volatile bool portalBusy = false;
// Written only by the portal task (and once at the end of wifiConfigBegin).
static volatile bool cachedStaUp = false;
static volatile bool cachedRadioOn = false;
// Boot window hold: millis deadline while the portal HTML tab is open.
static volatile uint32_t portalPageUntilMs = 0;
static const uint32_t kPortalPageHoldMs = 45000;

static void touchPortalPage() {
  portalPageUntilMs = millis() + kPortalPageHoldMs;
}

static void clearPortalPage() { portalPageUntilMs = 0; }

// After the portal task owns WiFi/HTTP, never pump LVGL from wifiIdle —
// connectSta/handleConnect may run on that task.
static void wifiIdle() {
  if (!portalTaskStarted && idleCb)
    idleCb();
  else {
    delay(5);
    yield();
  }
}

static void publishLinkFlags() {
  cachedStaUp = WiFi.status() == WL_CONNECTED;
  cachedRadioOn = WiFi.getMode() != WIFI_OFF;
}

static String apSsid;
static String statusMsg;
static uint32_t dateColor = 0xEFFA5C;
static uint32_t clockColor = 0x00F0FF;

static const char *kPrefsNs = "wifi";
static const char *kPrefsUiNs = "clockui";
static const char *kKeySsid = "ssid";
static const char *kKeyPass = "pass";
static const char *kKeyDateColor = "date_c";
static const char *kKeyClockColor = "clock_c";
static const uint32_t kDefaultDateColor = 0xEFFA5C;
static const uint32_t kDefaultClockColor = 0x00F0FF;
static const uint32_t kStaTimeoutMs = 15000;
static const byte kDnsPort = 53;
static const IPAddress kApIp(192, 168, 4, 1);

static String htmlEscape(const String &in) {
  String out;
  out.reserve(in.length());
  for (size_t i = 0; i < in.length(); ++i) {
    const char c = in[i];
    if (c == '&')
      out += F("&amp;");
    else if (c == '<')
      out += F("&lt;");
    else if (c == '>')
      out += F("&gt;");
    else if (c == '"')
      out += F("&quot;");
    else
      out += c;
  }
  return out;
}

static void loadCreds(String &ssid, String &pass) {
  prefs.begin(kPrefsNs, true);
  ssid = prefs.getString(kKeySsid, "");
  pass = prefs.getString(kKeyPass, "");
  prefs.end();
}

static void saveCreds(const String &ssid, const String &pass) {
  prefs.begin(kPrefsNs, false);
  prefs.putString(kKeySsid, ssid);
  prefs.putString(kKeyPass, pass);
  prefs.end();
}

static void loadColors() {
  prefs.begin(kPrefsUiNs, true);
  dateColor = prefs.getUInt(kKeyDateColor, kDefaultDateColor) & 0xFFFFFFu;
  clockColor = prefs.getUInt(kKeyClockColor, kDefaultClockColor) & 0xFFFFFFu;
  prefs.end();
}

static void saveColors(uint32_t dateRgb, uint32_t clockRgb) {
  const uint32_t nextDate = dateRgb & 0xFFFFFFu;
  const uint32_t nextClock = clockRgb & 0xFFFFFFu;
  if (nextDate != dateColor)
    Serial.printf("color date set #%06X -> #%06X\n",
                  (unsigned)dateColor, (unsigned)nextDate);
  if (nextClock != clockColor)
    Serial.printf("color clock set #%06X -> #%06X\n",
                  (unsigned)clockColor, (unsigned)nextClock);
  dateColor = nextDate;
  clockColor = nextClock;
  prefs.begin(kPrefsUiNs, false);
  prefs.putUInt(kKeyDateColor, dateColor);
  prefs.putUInt(kKeyClockColor, clockColor);
  prefs.end();
  colorsChanged = true;
  Serial.printf("colors saved date=#%06X clock=#%06X\n", (unsigned)dateColor,
                (unsigned)clockColor);
}

static bool parseHexColor(const String &s, uint32_t *out) {
  if (!out || s.length() < 6)
    return false;
  const char *p = s.c_str();
  if (*p == '#')
    ++p;
  char *end = nullptr;
  const unsigned long v = strtoul(p, &end, 16);
  if (end == p)
    return false;
  *out = static_cast<uint32_t>(v) & 0xFFFFFFu;
  return true;
}

static String colorToHtml(uint32_t rgb) {
  char buf[8];
  snprintf(buf, sizeof(buf), "#%06X", (unsigned)(rgb & 0xFFFFFFu));
  return String(buf);
}

static const char *kApSsid = "SmartClock";
static const char *kMdnsHost = "smartclock";

static void stopMdns() { MDNS.end(); }

static void startMdns() {
  stopMdns();
  if (!MDNS.begin(kMdnsHost)) {
    Serial.println("mDNS start failed");
    return;
  }
  MDNS.addService("http", "tcp", 80);
  Serial.printf("mDNS: http://%s.local/\n", kMdnsHost);
}

static bool connectSta(const String &ssid, const String &pass,
                       bool keepAp = true) {
  Serial.printf("WiFi STA connecting to \"%s\"...\n", ssid.c_str());
  // Boot portal needs AP+STA. Periodic wake must be STA-only — forcing
  // AP_STA with SoftAP already stopped leaves the driver half-up and
  // Arduino-ESP32 4.x often fails the first join (mac deinit / STA failed).
  WiFi.mode(keepAp ? WIFI_AP_STA : WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());

  const uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start) < kStaTimeoutMs) {
    wifiIdle();
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("WiFi STA OK  IP=%s\n", WiFi.localIP().toString().c_str());
    return true;
  }

  Serial.println("WiFi STA failed");
  if (keepAp) {
    WiFi.disconnect(false); // keep SoftAP when still in portal mode
  } else {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }
  return false;
}

static void startSoftAp(bool force = false);
static void stopSoftAp();
static void setupHttpRoutes();
static void ensureHttp();

static void startSoftAp(bool force) {
  if (softApActive && !force)
    return;

  if (softApActive) {
    dnsServer.stop();
    WiFi.softAPdisconnect(true);
    softApActive = false;
    delay(50);
  }

  apSsid = kApSsid;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAPConfig(kApIp, kApIp, IPAddress(255, 255, 255, 0));
  // Follow STA channel when joined — SoftAP cannot stay on ch1 in AP_STA.
  // After WiFi.begin(), SoftAP beacons often die; callers force-restart.
  int ch = 1;
  if (WiFi.status() == WL_CONNECTED) {
    ch = WiFi.channel();
    if (ch < 1 || ch > 13)
      ch = 1;
  }
  // Open network — phones often miss hidden APs.
  if (!WiFi.softAP(kApSsid, nullptr, ch, 0, 4)) {
    Serial.println("WiFi SoftAP start FAILED");
    return;
  }
  dnsServer.start(kDnsPort, "*", kApIp);
  softApActive = true;
  Serial.printf("WiFi SoftAP \"%s\" ch=%d  http://%s/\n", kApSsid, ch,
                WiFi.softAPIP().toString().c_str());
}

static void stopSoftAp() {
  if (!softApActive)
    return;
  dnsServer.stop();
  WiFi.softAPdisconnect(true);
  softApActive = false;
  Serial.println("WiFi SoftAP stopped");
}

// Expand WIFI_PORTAL_HTML into dst. Returns length, or 0 on overflow.
static size_t expandPortalHtml(char *dst, size_t dstCap, const char *const *keys,
                               const char *const *vals, size_t nTokens) {
  if (!dst || dstCap < 2)
    return 0;
  const char *src = WIFI_PORTAL_HTML;
  size_t out = 0;
  while (*src) {
    if (src[0] == '{' && src[1] == '{') {
      const char *end = strstr(src + 2, "}}");
      if (!end)
        break;
      const char *key = src + 2;
      const size_t keyLen = static_cast<size_t>(end - key);
      const char *val = "";
      for (size_t i = 0; i < nTokens; ++i) {
        if (keys[i] && strlen(keys[i]) == keyLen &&
            strncmp(keys[i], key, keyLen) == 0) {
          val = vals[i] ? vals[i] : "";
          break;
        }
      }
      const size_t vlen = strlen(val);
      if (out + vlen >= dstCap)
        return 0;
      if (vlen) {
        memcpy(dst + out, val, vlen);
        out += vlen;
      }
      src = end + 2;
      continue;
    }
    if (out + 1 >= dstCap)
      return 0;
    dst[out++] = *src++;
  }
  dst[out] = '\0';
  return out;
}

static void handleRoot() {
  // Never free the JSON arena for the portal page — drop+String+realloc
  // fragments the TLS hole (largest fell to ~14KB → re-hold FAIL).
  // Build into the held arena (or a one-shot malloc), then send with a fixed
  // Content-Length via sendContent (send(const char*) copies into String).
  const bool sta = WiFi.status() == WL_CONNECTED;
  const String ssidEsc =
      htmlEscape(sta ? WiFi.SSID() : (softApActive ? apSsid : String("-")));
  const String ipEsc = htmlEscape(
      sta ? WiFi.localIP().toString()
          : (softApActive ? WiFi.softAPIP().toString() : String("-")));
  const String dateHtml = colorToHtml(dateColor);
  const String clockHtml = colorToHtml(clockColor);

  String marketJson;
  if (!marketConfigGetJson(marketJson))
    marketJson =
        F("{\"v\":1,\"d\":{\"KS\":1,\"KQ\":1,\"NQ\":1,\"USD\":1},\"c\":[]}");

  const bool blAutoOn = blCtrlAutoEnabled();
  const float blNightLux = blCtrlLuxOff();
  const float blDayLux = blCtrlLuxBright();
  const uint8_t blNightPct = blCtrlNightPct();
  const uint8_t blDayPct = blCtrlDayPct();
  const uint8_t moistWarnPct = moistureConfigWarnPct();
  const uint8_t moistCritPct = moistureConfigCritPct();

  String msgBlock;
  if (statusMsg.length()) {
    msgBlock = F("<p class=\"msg\">");
    msgBlock += htmlEscape(statusMsg);
    msgBlock += F("</p>");
    statusMsg = "";
  }

  String mdnsLine;
  if (sta) {
    mdnsLine =
        F("<br><a href=\"http://smartclock.local/\">http://smartclock.local</a>");
  }

  // Same basis as PlatformIO: sketch size vs running app partition (huge_app 3MB).
  const uint32_t flashUsed = ESP.getSketchSize();
  const esp_partition_t *appPart = esp_ota_get_running_partition();
  const uint32_t flashTotal =
      appPart ? appPart->size : (flashUsed + ESP.getFreeSketchSpace());
  const float flashPct =
      flashTotal ? (100.0f * flashUsed / flashTotal) : 0.0f;
  char flashRaw[64];
  snprintf(flashRaw, sizeof(flashRaw), "Flash: %4.1f%% (%u/%u KB)", flashPct,
           (unsigned)((flashUsed + 1023) / 1024),
           (unsigned)((flashTotal + 1023) / 1024));
  const String flashEsc = htmlEscape(String(flashRaw));

  char blNightLuxBuf[16];
  snprintf(blNightLuxBuf, sizeof(blNightLuxBuf), "%.1f", blNightLux);
  char blDayLuxBuf[16];
  snprintf(blDayLuxBuf, sizeof(blDayLuxBuf), "%.0f", blDayLux);
  char blNightBuf[8];
  snprintf(blNightBuf, sizeof(blNightBuf), "%u", (unsigned)blNightPct);
  char blDayBuf[8];
  snprintf(blDayBuf, sizeof(blDayBuf), "%u", (unsigned)blDayPct);
  char moistWarnBuf[8];
  snprintf(moistWarnBuf, sizeof(moistWarnBuf), "%u", (unsigned)moistWarnPct);
  char moistCritBuf[8];
  snprintf(moistCritBuf, sizeof(moistCritBuf), "%u", (unsigned)moistCritPct);

  const char *keys[] = {
      "MSG_BLOCK",    "SSID",        "IP",           "MDNS_LINE",
      "DATE_COLOR",   "CLOCK_COLOR", "BL_CHECKED",   "BL_NIGHT_LUX",
      "BL_DAY_LUX",   "BL_NIGHT",    "BL_DAY",       "MOIST_WARN",
      "MOIST_CRIT",   "FLASH_LINE",  "MARKET_JSON",
  };
  const char *vals[] = {
      msgBlock.c_str(),
      ssidEsc.c_str(),
      ipEsc.c_str(),
      mdnsLine.c_str(),
      dateHtml.c_str(),
      clockHtml.c_str(),
      blAutoOn ? " checked" : "",
      blNightLuxBuf,
      blDayLuxBuf,
      blNightBuf,
      blDayBuf,
      moistWarnBuf,
      moistCritBuf,
      flashEsc.c_str(),
      marketJson.c_str(),
  };
  static_assert(sizeof(keys) / sizeof(keys[0]) == sizeof(vals) / sizeof(vals[0]),
                "portal token arrays");

  const size_t need = sizeof(WIFI_PORTAL_HTML) + 512;
  uint8_t *scratch = nullptr;
  size_t scratchCap = 0;
  uint8_t *owned = nullptr;
  if (marketFetchArenaScratch(&scratch, &scratchCap) && scratchCap >= need) {
    // reuse TLS hole in place
  } else {
    owned = static_cast<uint8_t *>(malloc(need));
    if (!owned) {
      server.send(503, "text/plain", "portal OOM");
      return;
    }
    scratch = owned;
    scratchCap = need;
  }

  const size_t bodyLen = expandPortalHtml(
      reinterpret_cast<char *>(scratch), scratchCap, keys, vals,
      sizeof(keys) / sizeof(keys[0]));
  if (!bodyLen) {
    if (owned)
      free(owned);
    server.send(500, "text/plain", "portal expand failed");
    return;
  }

  server.setContentLength(bodyLen);
  server.send(200, "text/html", "");
  // NetworkClient::write logs EAGAIN ("No more processes") whenever a chunk
  // is bigger than the TCP window, then retries. Send ≤1 MSS ourselves and
  // wait without that log.
  const int fd = server.client().fd();
  const uint8_t *p = scratch;
  size_t left = bodyLen;
  int waits = 0;
  bool sendOk = fd >= 0;
  while (sendOk && left) {
    const size_t n = left > 1024 ? 1024 : left;
    const int wr = ::send(fd, p, n, MSG_DONTWAIT);
    if (wr > 0) {
      p += wr;
      left -= static_cast<size_t>(wr);
      waits = 0;
      continue;
    }
    if (wr < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && waits < 40) {
      ++waits;
      fd_set wfds;
      FD_ZERO(&wfds);
      FD_SET(fd, &wfds);
      struct timeval tv;
      tv.tv_sec = 0;
      tv.tv_usec = 50000;
      if (select(fd + 1, nullptr, &wfds, nullptr, &tv) < 0)
        sendOk = false;
      continue;
    }
    sendOk = false;
  }
  if (!sendOk)
    Serial.println("portal page send incomplete");
  else
    touchPortalPage(); // hold radio until JS heartbeats (or tab closes)

  if (owned)
    free(owned);
  else
    jsonArenaReset(); // clear HTML scratch; keep the contiguous block
}

static void handlePortalPing() {
  touchPortalPage();
  server.send(204);
}

static void handlePortalBye() {
  clearPortalPage();
  server.send(204);
}

static String scanCache = "[]";
static uint32_t scanStartedMs = 0;
static uint32_t scanFinishedMs = 0;
static bool scanInFlight = false;

static void handleScan() {
  // One scan per page open. The page polls /scan many times; restarting a
  // scan on every empty/failed poll locks the Wi‑Fi driver (and the LCD)
  // for tens of seconds.
  const int16_t st = WiFi.scanComplete();
  if (st == WIFI_SCAN_RUNNING) {
    server.send(200, "application/json", "[]");
    return;
  }

  if (st >= 0) {
    String json = "[";
    for (int i = 0; i < st; ++i) {
      if (i)
        json += ',';
      String ssid = WiFi.SSID(i);
      ssid.replace("\\", "\\\\");
      ssid.replace("\"", "\\\"");
      json += "{\"ssid\":\"";
      json += ssid;
      json += "\",\"rssi\":";
      json += String(WiFi.RSSI(i));
      json += ",\"open\":";
      json += (WiFi.encryptionType(i) == WIFI_AUTH_OPEN) ? "true" : "false";
      json += '}';
    }
    json += ']';
    scanCache = json;
    scanInFlight = false;
    scanFinishedMs = millis();
    WiFi.scanDelete();
    server.send(200, "application/json", scanCache);
    return;
  }

  // Finished (even with zero APs) — keep serving the cache. An empty list
  // makes the page poll again; starting another scan each time is the freeze.
  if (scanFinishedMs && (millis() - scanFinishedMs) < 20000) {
    server.send(200, "application/json", scanCache);
    return;
  }

  if (scanInFlight && (millis() - scanStartedMs) < 20000) {
    server.send(200, "application/json", scanCache);
    return;
  }

  WiFi.scanNetworks(/*async=*/true, /*hidden=*/true);
  scanInFlight = true;
  scanStartedMs = millis();
  server.send(200, "application/json", "[]");
}

static void handleConnect() {
  String ssid = server.arg("ssid");
  const String manual = server.arg("manual");
  if (manual.length())
    ssid = manual;
  ssid.trim();
  const String pass = server.arg("pass");

  if (!ssid.length()) {
    statusMsg = "SSID required";
    server.sendHeader("Location", "/", true);
    server.send(302, "text/plain", "");
    return;
  }

  saveCreds(ssid, pass);
  statusMsg = "Connecting to " + ssid + "…";

  // Reply first so the browser is not left hanging during STA join.
  server.sendHeader("Location", "/", true);
  server.send(302, "text/plain", "");
  delay(50);
  server.client().stop();

  stopSoftAp();
  if (connectSta(ssid, pass)) {
    statusMsg = "Connected to " + ssid;
    WiFi.mode(WIFI_STA);
    startMdns();
    ensureHttp();
    Serial.printf("Config portal: http://%s/  or  http://%s.local/\n",
                  WiFi.localIP().toString().c_str(), kMdnsHost);
  } else {
    statusMsg = "Failed to join " + ssid + " — portal open again";
    startSoftAp();
    ensureHttp();
  }
}

static void handleColors() {
  uint32_t dateRgb = dateColor;
  uint32_t clockRgb = clockColor;
  const bool okDate = parseHexColor(server.arg("date_color"), &dateRgb);
  const bool okClock = parseHexColor(server.arg("clock_color"), &clockRgb);
  if (okDate || okClock) {
    saveColors(okDate ? dateRgb : dateColor, okClock ? clockRgb : clockColor);
    server.send(200, "application/json", "{\"ok\":true}");
  } else {
    server.send(400, "application/json", "{\"ok\":false}");
  }
}

static void appendLuxJson(char *dst, size_t cap, float lux) {
  if (!dst || !cap)
    return;
  if (!isfinite(lux)) {
    snprintf(dst, cap, "null");
    return;
  }
  snprintf(dst, cap, "%.1f", (double)lux);
}

static void sendBacklightStatus(bool ok) {
  char luxBuf[16];
  // Prefer raw sample; fall back to EMA so the portal still shows a value.
  float lux = blCtrlLuxRaw();
  if (!isfinite(lux))
    lux = blCtrlLuxEma();
  appendLuxJson(luxBuf, sizeof(luxBuf), lux);

  char buf[192];
  snprintf(buf, sizeof(buf),
           "{\"ok\":%s,\"lux\":%s,\"night_lux\":%.1f,\"day_lux\":%.0f,"
           "\"night\":%u,\"day\":%u,\"auto\":%s}",
           ok ? "true" : "false", luxBuf, (double)blCtrlLuxOff(),
           (double)blCtrlLuxBright(), (unsigned)blCtrlNightPct(),
           (unsigned)blCtrlDayPct(),
           blCtrlAutoEnabled() ? "true" : "false");
  server.send(ok ? 200 : 400, "application/json", buf);
}

static void handleBacklightGet() { sendBacklightStatus(true); }

static void handleBacklight() {
  const String autoArg = server.arg("auto");
  String nightLuxArg = server.arg("night_lux");
  if (!nightLuxArg.length())
    nightLuxArg = server.arg("led_off"); // old portal field name
  const String dayLuxArg = server.arg("day_lux");
  const String nightArg = server.arg("night");
  const String dayArg = server.arg("day");

  if (autoArg.length()) {
    const bool on =
        autoArg != "0" && autoArg != "false" && autoArg != "off";
    blCtrlSetAutoEnabled(on);
    sendBacklightStatus(true);
    return;
  }

  if (!nightLuxArg.length() || !dayLuxArg.length() || !nightArg.length() ||
      !dayArg.length()) {
    sendBacklightStatus(false);
    return;
  }

  const float nightLux = nightLuxArg.toFloat();
  const float dayLux = dayLuxArg.toFloat();
  const int night = nightArg.toInt();
  const int day = dayArg.toInt();
  if (!(nightLux > 0.0f) || !(dayLux > 0.0f) || night < 1 || night > 100 ||
      day < 1 || day > 100) {
    sendBacklightStatus(false);
    return;
  }

  (void)blCtrlSetLevels(nightLux, dayLux, (uint8_t)night, (uint8_t)day);
  sendBacklightStatus(true);
}

static void handleMoisture() {
  const String warnArg = server.arg("warn");
  const String critArg = server.arg("crit");
  if (!warnArg.length() || !critArg.length()) {
    server.send(400, "application/json", "{\"ok\":false}");
    return;
  }

  const int warn = warnArg.toInt();
  const int crit = critArg.toInt();
  if (warn < 1 || warn > 100 || crit < 1 || crit > 100) {
    server.send(400, "application/json", "{\"ok\":false}");
    return;
  }

  if (!moistureConfigSetWarnCritPct((uint8_t)warn, (uint8_t)crit)) {
    server.send(500, "application/json", "{\"ok\":false}");
    return;
  }

  char buf[64];
  snprintf(buf, sizeof(buf), "{\"ok\":true,\"warn\":%u,\"crit\":%u}",
           (unsigned)moistureConfigWarnPct(),
           (unsigned)moistureConfigCritPct());
  server.send(200, "application/json", buf);
}

static void handleMarketGet() {
  String json;
  if (!marketConfigGetJson(json))
    json =
        F("{\"v\":1,\"d\":{\"KS\":1,\"KQ\":1,\"NQ\":1,\"USD\":1},\"c\":[]}");
  server.send(200, "application/json", json);
}

static void handleMarketPost() {
  String body = server.arg("plain");
  if (!body.length())
    body = server.arg("body");
  String err;
  if (!marketConfigApplyJson(body.c_str(), &err)) {
    String resp = "{\"ok\":false,\"err\":\"";
    resp += htmlEscape(err.length() ? err : String("invalid"));
    resp += "\"}";
    server.send(400, "application/json", resp);
    return;
  }
  // NVS only here — HTTPS runs on a background task (see marketFetch).
  marketFetchRequestRefresh();
  server.send(200, "application/json", "{\"ok\":true}");
}

static void handleCaptive() {
  server.sendHeader("Location", String("http://") + kApIp.toString() + "/",
                    true);
  server.send(302, "text/plain", "");
}

static void setupHttpRoutes() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/scan", HTTP_GET, handleScan);
  server.on("/connect", HTTP_POST, handleConnect);
  server.on("/colors", HTTP_POST, handleColors);
  server.on("/backlight", HTTP_GET, handleBacklightGet);
  server.on("/backlight", HTTP_POST, handleBacklight);
  server.on("/moisture", HTTP_POST, handleMoisture);
  server.on("/market", HTTP_GET, handleMarketGet);
  server.on("/market", HTTP_POST, handleMarketPost);
  server.on("/portal/ping", HTTP_POST, handlePortalPing);
  server.on("/portal/bye", HTTP_POST, handlePortalBye);
  // Captive portal probes
  server.on("/generate_204", HTTP_GET, handleCaptive);
  server.on("/hotspot-detect.html", HTTP_GET, handleCaptive);
  server.on("/connecttest.txt", HTTP_GET, handleCaptive);
  server.on("/ncsi.txt", HTTP_GET, handleCaptive);
  // Short 302 — do not rebuild the full config page for probes.
  server.onNotFound(handleCaptive);
}

static void ensureHttp() {
  if (httpStarted)
    return;
  setupHttpRoutes();
  server.begin();
  httpStarted = true;
  Serial.println("HTTP config server on :80");
}

void wifiConfigSetIdleCallback(WifiConfigIdleCb cb) { idleCb = cb; }

static void applyRadioOff() {
  clearPortalPage();
  stopMdns();
  stopSoftAp();
  if (httpStarted) {
    server.stop();
    httpStarted = false;
  }
  WiFi.scanDelete();
  WiFi.disconnect(true);
  // Let in-flight TX drain — mode(OFF) while txing → mac deinit spam on 4.x.
  const uint32_t t0 = millis();
  while (millis() - t0 < 120)
    wifiIdle();
  WiFi.mode(WIFI_OFF);
  publishLinkFlags();
  powerSetRadioActive(false);
  Serial.println("WiFi radio off (config/NTP idle)");
}

static bool applyWakeSta() {
  // Mark radio "on" before connect so the UI loop does not clamp CPU to
  // 40 MHz mid-join (cachedRadioOn was still false → STA failed).
  cachedRadioOn = true;
  powerSetRadioActive(true);
  String ssid, pass;
  loadCreds(ssid, pass);
  if (!ssid.length()) {
    Serial.println("WiFi wake skipped (no saved creds)");
    cachedRadioOn = false;
    powerSetRadioActive(false);
    return false;
  }

  stopSoftAp();
  if (httpStarted) {
    server.stop();
    httpStarted = false;
  }
  stopMdns();
  WiFi.scanDelete();

  if (!connectSta(ssid, pass, /*keepAp=*/false)) {
    publishLinkFlags();
    powerSetRadioActive(false);
    return false;
  }

  publishLinkFlags();
  Serial.println("WiFi wake for NTP sync");
  return true;
}

static void portalWorker(void * /*arg*/) {
  for (;;) {
    const PortalCmd cmd = portalPending;
    if (cmd != PortalCmd::None) {
      portalPending = PortalCmd::None;
      portalBusy = true;
      if (cmd == PortalCmd::RadioOff)
        applyRadioOff();
      else if (cmd == PortalCmd::WakeSta)
        (void)applyWakeSta();
      publishLinkFlags();
      portalBusy = false;
    } else if (cachedRadioOn) {
      if (softApActive)
        dnsServer.processNextRequest();
      if (httpStarted)
        server.handleClient();
      publishLinkFlags();
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }
}

static void startPortalTask() {
  if (portalTaskHandle)
    return;
  // HTTPS market worker is also on core 0; keep portal below UI priority.
  xTaskCreatePinnedToCore(portalWorker, "portal", 12288, nullptr, 1,
                          &portalTaskHandle, 0);
  portalTaskStarted = true;
  Serial.println("WiFi portal task started");
}

static void queuePortalCmd(PortalCmd cmd) {
  if (!portalTaskStarted) {
    portalBusy = true;
    if (cmd == PortalCmd::RadioOff)
      applyRadioOff();
    else if (cmd == PortalCmd::WakeSta)
      (void)applyWakeSta();
    publishLinkFlags();
    portalBusy = false;
    return;
  }
  portalPending = cmd;
}

void wifiConfigBegin() {
  loadColors();

  // Arduino-ESP32 4.x: disconnect() before the driver is up logs
  // ESP_ERR_WIFI_NOT_INIT. mode(OFF) is enough for a clean radio reset.
  WiFi.persistent(false);
  WiFi.mode(WIFI_OFF);
  const uint32_t t0 = millis();
  while (millis() - t0 < 200)
    wifiIdle();

  // SoftAP first so "SmartClock" is visible even while STA joins (or if STA OK).
  startSoftAp();
  ensureHttp();

  String ssid, pass;
  loadCreds(ssid, pass);
  if (ssid.length() && connectSta(ssid, pass)) {
    startMdns();
    ensureHttp();
    Serial.printf("Config portal: http://%s/  or  http://%s.local/\n",
                  WiFi.localIP().toString().c_str(), kMdnsHost);
  }
  // STA scan/join often kills SoftAP beacons while softApActive stays true.
  // Force-restart on the live STA channel so phones can discover it again.
  startSoftAp(true);

  if (softApActive)
    Serial.printf("Join SoftAP \"%s\" → http://%s/\n", kApSsid,
                  WiFi.softAPIP().toString().c_str());

  publishLinkFlags();
  // Own DNS/HTTP/scan off the LVGL loop from here on.
  startPortalTask();
}

void wifiConfigLoop() {
  // Portal task owns DNS/HTTP; kept for API compatibility.
}

bool wifiConfigIsConnected() { return cachedStaUp; }

bool wifiConfigIsRadioOn() { return cachedRadioOn; }

bool wifiConfigSoftApActive() { return softApActive; }

IPAddress wifiConfigLocalIp() {
  if (WiFi.status() == WL_CONNECTED)
    return WiFi.localIP();
  if (softApActive)
    return WiFi.softAPIP();
  return IPAddress();
}

IPAddress wifiConfigSoftApIp() {
  if (softApActive)
    return WiFi.softAPIP();
  return IPAddress();
}

void wifiConfigRadioOff() { queuePortalCmd(PortalCmd::RadioOff); }

bool wifiConfigRequestWake() {
  String ssid, pass;
  loadCreds(ssid, pass);
  if (!ssid.length()) {
    Serial.println("WiFi wake skipped (no saved creds)");
    return false;
  }
  // Optimistic: keep CPU at 240 MHz until portal finishes wake/connect.
  cachedRadioOn = true;
  powerSetRadioActive(true);
  queuePortalCmd(PortalCmd::WakeSta);
  return true;
}

bool wifiConfigCmdIdle() {
  return portalPending == PortalCmd::None && !portalBusy;
}

bool wifiConfigPortalPageOpen() {
  const uint32_t until = portalPageUntilMs;
  if (!until)
    return false;
  return (int32_t)(millis() - until) < 0;
}

uint32_t wifiConfigDateColor() { return dateColor; }
uint32_t wifiConfigClockColor() { return clockColor; }

bool wifiConfigTakeColorsChanged() {
  if (!colorsChanged)
    return false;
  colorsChanged = false;
  return true;
}

#else

void wifiConfigSetIdleCallback(WifiConfigIdleCb /*cb*/) {}
void wifiConfigBegin() {}
void wifiConfigLoop() {}
bool wifiConfigIsConnected() { return false; }
bool wifiConfigIsRadioOn() { return false; }
IPAddress wifiConfigLocalIp() { return IPAddress(); }
void wifiConfigRadioOff() {}
bool wifiConfigRequestWake() { return false; }
bool wifiConfigCmdIdle() { return true; }
bool wifiConfigPortalPageOpen() { return false; }
uint32_t wifiConfigDateColor() { return 0xEFFA5C; }
uint32_t wifiConfigClockColor() { return 0x00F0FF; }
bool wifiConfigTakeColorsChanged() { return false; }

#endif
