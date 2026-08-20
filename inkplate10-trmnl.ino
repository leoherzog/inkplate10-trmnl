#include "Inkplate.h"
#include "esp_sleep.h"
#include "esp_netif.h"
#include <HTTPClient.h>
#include <WiFi.h>
#include <ArduinoJson.h>

#if !defined(ARDUINO_INKPLATE10) && !defined(ARDUINO_INKPLATE10V2)
#error "Wrong board selected. Pick Inkplate 10 (or Inkplate 10 V2) in the Boards menu."
#endif

#define TRMNL_API_KEY "YOUR_TRMNL_API_KEY"
// GPIO39 is the RTC interrupt line, not the button.
#define INKPLATE_WAKE 36

const char* WIFI_SSID = "network-name";
const char* WIFI_PASS = "network-password";

#define DISPLAY_WIDTH 1200
#define DISPLAY_HEIGHT 825

#define WIFI_TIMEOUT_MS 30000

// A cached BSSID + channel lets WiFi.begin() skip the full channel scan, which is
// the bulk of the awake time on a scheduled wake.
#define WIFI_FAST_CONNECT_TIMEOUT_MS 5000
#define WIFI_FAST_CONNECT_MIN_RSSI   (-75)   // below this, rescan for a better AP
#define WIFI_FULL_SCAN_INTERVAL_SEC  (24UL * 60 * 60)  // force a roam scan daily

// The MAC suffix keeps multiple devices on one network distinct; the official
// build uses the server-issued friendly_id, which a BYOD sketch never receives.
#define WIFI_CLIENT_HOSTNAME_PREFIX "TRMNL"

// Escalating backoff ladders (seconds).
const int WIFI_RETRY_TIMES[] = {60, 180, 300};
const int API_RETRY_TIMES[]  = {15, 30, 60};
#define API_FALLBACK_SLEEP 900

// TRMNL serves 1bpp black/white images, so 1-bit mode loses nothing and halves
// the framebuffer vs INKPLATE_3BIT.
Inkplate display(INKPLATE_1BIT);
HTTPClient http;

// Survives deep sleep; lost only on full power loss, which self-heals on the next fetch.
RTC_DATA_ATTR int lastRefreshRate = 900;          // last server-issued cadence (seconds)
RTC_DATA_ATTR int wifiRetryCount  = 0;
RTC_DATA_ATTR int apiRetryCount   = 0;
RTC_DATA_ATTR uint32_t notReadyStreak = 0;        // consecutive not-ready (202/500) responses
RTC_DATA_ATTR char lastImageKey[256] = "";        // identifies the image currently on the panel
RTC_DATA_ATTR bool usedCachedImage = false;       // last cycle skipped the redraw (Image-Cached header)
RTC_DATA_ATTR int  prevWakeTime    = 0;           // ms awake last cycle (Wake-Time header)

RTC_DATA_ATTR uint8_t  cachedBssid[6]    = {0};
RTC_DATA_ATTR uint8_t  cachedChannel     = 0;     // 0 = no hint, go straight to a full scan
// Accumulated from the sleep durations we schedule; the official firmware uses NTP
// epoch time, which this sketch has no clock for. Starts at the threshold so a cold
// boot always scans.
RTC_DATA_ATTR uint32_t secsSinceFullScan = WIFI_FULL_SCAN_INTERVAL_SEC;

float batteryVoltage = 0.0;

// The Inkplate library picks its image decoder from the URL's file extension
// (substring after the last '.'), so a query string or extension-less URL fails to
// decode without ever downloading. Reject those up front.
bool hasDrawableExtension(const char* url) {
  String u(url);
  String ext = u.substring(u.lastIndexOf('.') + 1);
  ext.toLowerCase();
  return ext == "bmp" || ext == "dib" || ext == "png" || ext == "jpg" || ext == "jpeg";
}

const char* wakeupSource() {
  switch (esp_sleep_get_wakeup_cause()) {
    case ESP_SLEEP_WAKEUP_TIMER: return "timer";
    case ESP_SLEEP_WAKEUP_EXT0:  return "button";
    default:                     return "powercycle";
  }
}

String wifiClientHostname() {
  String mac = WiFi.macAddress();  // "AA:BB:CC:DD:EE:FF"
  String suffix = mac.substring(12, 14) + mac.substring(15, 17);
  suffix.toLowerCase();
  return String(WIFI_CLIENT_HOSTNAME_PREFIX) + "-" + suffix;
}

// WiFi.setHostname() alone is unreliable on arduino-esp32 3.x; the DHCP client reads
// the name off the netif, so set it there too. Must run after WiFi.mode(WIFI_STA)
// (which creates the netif) and before WiFi.begin().
void applyWifiHostname(const String& hostname) {
  WiFi.setHostname(hostname.c_str());
  esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (netif) esp_netif_set_hostname(netif, hostname.c_str());
}

// Returning early on CONNECT_FAILED / NO_SSID_AVAIL keeps a bad password or a
// vanished AP from burning the full timeout awake.
wl_status_t waitForWifi(unsigned long timeoutMs) {
  // WiFi.status() is event-driven, so a failure status left over from the fast-connect
  // attempt can still be latched when the full-scan begin() is issued. Ignore terminal
  // failures until the new attempt has settled.
  const unsigned long settleMs = 500;
  unsigned long start = millis();
  for (;;) {
    unsigned long elapsed = millis() - start;
    wl_status_t s = WiFi.status();
    if (s == WL_CONNECTED) return s;
    if (elapsed > settleMs && (s == WL_CONNECT_FAILED || s == WL_NO_SSID_AVAIL)) return s;
    if (elapsed > timeoutMs) return s;
    delay(100);
  }
}

// Bypassed when the periodic roam scan is due, so the device can still move to a
// nearer AP; a weak fast connect is dropped for the same reason.
bool tryFastConnect() {
  if (cachedChannel == 0) return false;

  if (secsSinceFullScan >= WIFI_FULL_SCAN_INTERVAL_SEC) {
    Serial.printf("Roam scan due (%lu s since last full scan); skipping fast connect\n",
                  (unsigned long)secsSinceFullScan);
    return false;
  }

  Serial.printf("Fast connect: channel %u, BSSID %02X:%02X:%02X:%02X:%02X:%02X\n",
                cachedChannel, cachedBssid[0], cachedBssid[1], cachedBssid[2],
                cachedBssid[3], cachedBssid[4], cachedBssid[5]);
  WiFi.setScanMethod(WIFI_FAST_SCAN);
  WiFi.begin(WIFI_SSID, WIFI_PASS, cachedChannel, cachedBssid);

  if (waitForWifi(WIFI_FAST_CONNECT_TIMEOUT_MS) == WL_CONNECTED) {
    int32_t rssi = WiFi.RSSI();
    if (rssi >= WIFI_FAST_CONNECT_MIN_RSSI) {
      Serial.printf("Fast connect succeeded, RSSI %d dBm\n", (int)rssi);
      return true;
    }
    Serial.printf("Fast connect weak (%d dBm < %d dBm); scanning for a better AP\n",
                  (int)rssi, WIFI_FAST_CONNECT_MIN_RSSI);
  } else {
    Serial.println("Fast connect failed; falling back to a full channel scan");
  }

  WiFi.disconnect();
  delay(100);
  return false;
}

void cacheFastConnectHint(bool usedFullScan) {
  const uint8_t* bssid = WiFi.BSSID();
  if (!bssid) return;
  memcpy(cachedBssid, bssid, sizeof(cachedBssid));
  cachedChannel = (uint8_t)WiFi.channel();
  if (usedFullScan) secsSinceFullScan = 0;
}

void showError(const char* title, const char* detail) {
  // The banner replaces whatever image was on the panel. Without clearing the key, a
  // server still serving that same filename would match on the next healthy cycle,
  // skip the redraw, and leave the banner up indefinitely.
  lastImageKey[0] = '\0';

  display.clearDisplay();
  display.setTextColor(BLACK);
  display.setTextSize(4);
  display.setCursor(80, 360);
  display.println(title);
  if (detail && strlen(detail) > 0) {
    display.setTextSize(2);
    display.setCursor(80, 440);
    display.println(detail);
  }
  display.display();
}

void goToDeepSleep(int seconds) {
  Serial.printf("Sleeping for %d seconds (or until button press)...\n", seconds);
  prevWakeTime = millis();  // Wake-Time for the next request
  secsSinceFullScan += (uint32_t)seconds + (millis() / 1000);  // drives the periodic roam scan
  display.disconnect();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)INKPLATE_WAKE, 0);
  esp_deep_sleep_start();
}

// No timer wake source, so a dead AP can't drain the battery with periodic wake-ups.
void goToDeepSleepButtonOnly() {
  Serial.println("Retries exhausted; sleeping until button press only...");
  prevWakeTime = millis();
  display.disconnect();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)INKPLATE_WAKE, 0);
  esp_deep_sleep_start();
}

// 15/30/60 -> 900s fallback.
void apiErrorSleep() {
  int seconds;
  if (apiRetryCount < (int)(sizeof(API_RETRY_TIMES) / sizeof(API_RETRY_TIMES[0]))) {
    seconds = API_RETRY_TIMES[apiRetryCount];
    apiRetryCount++;
  } else {
    seconds = API_FALLBACK_SLEEP;
  }
  goToDeepSleep(seconds);
}

// A server that says "not ready" (202 = no plugin attached, 500 = transient) may stay
// that way for days, so the poll has to decay or it quietly eats the battery. Upstream's
// RefreshInterval::fastPollSeconds ramps 5s -> 60s -> 900s -> 1h; this sketch starts at
// 60s because a BYOD client never runs the setup handshake that needs 5-second polling.
int notReadySleep(uint32_t streak) {
  if (streak <= 10) return 60;    // ~10 min of attentive polling
  if (streak <= 20) return 900;   // then 15 min for ~2.5 h
  return 3600;                    // then hourly
}

// 60/180/300 -> button-only.
void wifiErrorSleep() {
  showError("Wi-Fi connection failed", "Will retry automatically");
  // The cached AP just proved unreachable; drop the hint so the next wake goes
  // straight to a full scan instead of repeating the same doomed probe.
  cachedChannel = 0;
  int count = (int)(sizeof(WIFI_RETRY_TIMES) / sizeof(WIFI_RETRY_TIMES[0]));
  if (wifiRetryCount >= count) {
    goToDeepSleepButtonOnly();
  }
  int seconds = WIFI_RETRY_TIMES[wifiRetryCount];
  wifiRetryCount++;
  goToDeepSleep(seconds);
}

void setup() {

  Serial.begin(115200);
  display.begin();
  // NetworkController leaves followRedirects uninitialized, so a global Inkplate
  // zero-inits it to HTTPC_DISABLE_FOLLOW_REDIRECTS and image.draw() would fail on
  // the 301 that image_url issues toward the CDN.
  display.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  setCpuFrequencyMhz(80);
  btStop();

  // No pinMode for INKPLATE_WAKE: GPIO34-39 are input-only with no internal
  // pull-ups (INPUT_PULLUP is a no-op there); the button has an external pull-up.

  // Read the battery BEFORE the radio is energized so WiFi current doesn't depress
  // the ADC reading reported to the server.
  batteryVoltage = display.readBattery();
  Serial.printf("Battery voltage: %.2f V\n", batteryVoltage);

  const char* updateSource = wakeupSource();
  Serial.printf("Wake source: %s\n", updateSource);

  Serial.println("Connecting to WiFi...");
  // Credentials are compiled in, and fast connect can call WiFi.begin() twice per
  // wake; skip arduino-esp32's redundant NVS writes of the AP config.
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  // Every cycle ends in deep sleep, so a background reconnect is never useful; worse,
  // it races the disconnect()/rescan in tryFastConnect() and can reassociate with the
  // very AP we just rejected for weak signal. Upstream added the same call in v1.8.13.
  WiFi.setAutoReconnect(false);
  String hostname = wifiClientHostname();
  applyWifiHostname(hostname);
  Serial.printf("Hostname: %s\n", hostname.c_str());

  bool usedFullScan = false;
  if (!tryFastConnect()) {
    // arduino-esp32 defaults to WIFI_FAST_SCAN, which takes the *first* AP found
    // regardless of signal, so a mesh/repeater network can latch onto a distant one.
    usedFullScan = true;
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    if (waitForWifi(WIFI_TIMEOUT_MS) != WL_CONNECTED) {
      Serial.println("WiFi failed; backing off and sleeping...");
      wifiErrorSleep();
    }
  }
  Serial.println("WiFi connected!");
  cacheFastConnectHint(usedFullScan);
  wifiRetryCount = 0;

  Serial.println("Requesting display JSON from TRMNL...");
  http.begin("https://trmnl.app/api/display");
  http.setTimeout(30000);
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  http.addHeader("Access-Token", TRMNL_API_KEY);
  http.addHeader("ID", WiFi.macAddress());
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Update-Source", updateSource);
  http.addHeader("Battery-Voltage", String(batteryVoltage, 2));
  http.addHeader("User-Agent", "InkPlate10-TRMNL");
  http.addHeader("RSSI", String(WiFi.RSSI()));
  http.addHeader("Model", "inkplate_10");  // canonical server-side model name (see /api/models)
  http.addHeader("Width", String(DISPLAY_WIDTH));
  http.addHeader("Height", String(DISPLAY_HEIGHT));
  http.addHeader("Refresh-Rate", String(lastRefreshRate));
  http.addHeader("Image-Cached", usedCachedImage ? "true" : "false");
  http.addHeader("Wake-Time", String(prevWakeTime));
  http.addHeader("WiFi-Band", "2.4");  // 2.4GHz-only radio; server appends " GHz"

  // A single transient hiccup shouldn't cost a full sleep interval. Retry only on
  // connection errors / 5xx.
  int code = -1;
  for (int attempt = 0; attempt < 3; attempt++) {
    code = http.GET();
    if (code > 0 && code < 500) break;  // usable response (2xx/3xx/4xx)
    Serial.printf("GET attempt %d failed, code %d\n", attempt + 1, code);
    if (attempt < 2) delay(2000);
  }

  if (code == 404) {  // MAC / API key not registered
    Serial.println("404: device not registered");
    showError("Device not registered", "Check API key / pairing");
    http.end();
    goToDeepSleep(900);
  }

  // 429 is accepted because its body still carries a refresh_rate we should honor.
  if (!((code >= 200 && code < 300) || code == 429)) {
    Serial.printf("TRMNL GET failed, code %d\n", code);
    showError("Server unreachable", "Retrying with backoff");
    http.end();
    apiErrorSleep();
  }

  String payload = http.getString();
  http.end();
  JsonDocument doc;
  auto err = deserializeJson(doc, payload);
  if (err) {
    Serial.println("JSON parse error; backing off");
    showError("Bad server response", "Could not parse data");
    apiErrorSleep();
  }

  int respRefresh = doc["refresh_rate"] | 0;

  unsigned int status = doc["status"] | 0;
  if (status != 0) {
    // The server responded, so the API path itself is healthy: clear the backoff.
    apiRetryCount = 0;
    if (status == 202 || status == 500) {
      // 202 = plugin not attached yet; 500 = transient server error. Poll again soon, but
      // decay the interval so a device that is never configured doesn't poll forever.
      notReadyStreak++;
      int backoff = notReadySleep(notReadyStreak);
      int s = respRefresh > backoff ? respRefresh : backoff;  // never poll faster than the ladder
      Serial.printf("TRMNL not ready (status %u, streak %lu); polling again in %d s\n",
                    status, (unsigned long)notReadyStreak, s);
      goToDeepSleep(s);
    } else {
      // Unknown status: e-paper retains the prior image, so just re-sleep.
      Serial.printf("Unknown TRMNL status %u; keeping image, sleeping %d s\n", status, lastRefreshRate);
      goToDeepSleep(lastRefreshRate);
    }
  }

  // Reached only when status == 0: every branch above sleeps and never returns.
  apiRetryCount = 0;
  notReadyStreak = 0;  // real content, so the not-ready ladder starts over next time

  const char* imageUrl = doc["image_url"];
  if (!imageUrl || strlen(imageUrl) == 0) {
    Serial.println("No image_url in response; backing off");
    showError("No image from server", "Will retry");
    apiErrorSleep();
  }

  int refreshSec = respRefresh > 0 ? respRefresh : 900;  // default 15 min if missing
  lastRefreshRate = refreshSec;

  // filename is stable across signed/rotating URLs, so prefer it as the cache key.
  const char* filename = doc["filename"] | "";
  const char* cacheKey = (strlen(filename) > 0) ? filename : imageUrl;
  bool unchanged = (strcmp(cacheKey, lastImageKey) == 0);

  Serial.printf("Image URL: %s\nRefresh in: %d s\nCached: %s\n",
                imageUrl, refreshSec, unchanged ? "yes (skip redraw)" : "no");

  if (unchanged) {
    // E-paper is persistent, so skip the download and the costly full refresh.
    Serial.println("Image unchanged; skipping redraw.");
    usedCachedImage = true;
    goToDeepSleep(refreshSec);
  }

  if (!hasDrawableExtension(imageUrl)) {
    Serial.printf("image_url has no drawable extension: %s\n", imageUrl);
    showError("Unsupported image URL", "Expected .bmp/.png/.jpg");
    apiErrorSleep();
  }

  display.clearDisplay();
  // https://soldered.com/documentation/inkplate/10/wifi/image-from-web/#drawing-an-image-from-a-url
  if (!display.image.draw(imageUrl, 0, 0)) {
    Serial.println("drawImage failed!");
    showError("Image failed to load", "Will retry");
    apiErrorSleep();
  }

  display.display();
  Serial.println("Image displayed.");
  usedCachedImage = false;
  strncpy(lastImageKey, cacheKey, sizeof(lastImageKey) - 1);
  lastImageKey[sizeof(lastImageKey) - 1] = '\0';

  goToDeepSleep(refreshSec);

}

void loop() {
  // never reached; ESP32 restarts on wake
}
