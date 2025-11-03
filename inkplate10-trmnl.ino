#include "Inkplate.h"
#include <HTTPClient.h>
#include <WiFi.h>
#include <ArduinoJson.h>

#define TRMNL_API_KEY "YOUR_TRMNL_API_KEY"
#define INKPLATE_WAKE 39

const char* WIFI_SSID = "network-name";
const char* WIFI_PASS = "network-password";

Inkplate display(INKPLATE_3BIT);
HTTPClient http;
RTC_DATA_ATTR int lastRefreshRate = 900;  // Default 15 minutes, persists across deep sleep

void setup() {

  Serial.begin(115200);
  display.begin();
  // power‑save
  setCpuFrequencyMhz(80);
  btStop();

  pinMode(INKPLATE_WAKE, INPUT_PULLUP);

  Serial.print("Connecting to WiFi...");
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - start > 60000) {
      Serial.println("\nWiFi failed; restarting...");
      ESP.restart();
    }
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWiFi connected!");

  double batteryVoltage = display.readBattery();
  Serial.printf("Battery voltage: %.2f V\n", batteryVoltage);

  Serial.println("Requesting display JSON from TRMNL...");
  http.begin("https://trmnl.app/api/display");
  http.setTimeout(30000);  // 30 second timeout
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  // Identify your device
  http.addHeader("Access-Token", TRMNL_API_KEY);
  http.addHeader("ID", WiFi.macAddress());
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Battery-Voltage", String(batteryVoltage, 2));
  http.addHeader("User-Agent", "InkPlate10-TRMNL/1.0");
  http.addHeader("FW-Version", "1.0.0");
  http.addHeader("RSSI", String(WiFi.RSSI()));
  http.addHeader("Model", "inkplate10");
  http.addHeader("Width", "1200");
  http.addHeader("Height", "825");
  http.addHeader("Refresh-Rate", String(lastRefreshRate));

  int code = http.GET();
  if (code < 200 || code >= 300) {  // Accept any 2xx success code
    Serial.printf("TRMNL GET failed, code %d\n", code);
    http.end();
    goToDeepSleep(300);  // retry in 5 min if API fails
  }

  String payload = http.getString();
  http.end();
  JsonDocument doc;
  auto err = deserializeJson(doc, payload);
  if (err) {
    Serial.println("JSON parse error; sleeping 5 min");
    goToDeepSleep(300);
  }

  int status = doc["status"] | -1;
  if (status != 0) {
    Serial.printf("TRMNL API status error: %d\n", status);
    goToDeepSleep(300);
  }

  const char* imageUrl = doc["image_url"];
  if (!imageUrl || strlen(imageUrl) == 0) {
    Serial.println("No image_url in response; sleeping 5 min");
    goToDeepSleep(300);
  }

  int refreshSec = doc["refresh_rate"] | 900;  // Default to 15 min if missing
  lastRefreshRate = refreshSec;  // Store for next API request

  Serial.printf("Image URL: %s\nRefresh in: %d s\n", imageUrl, refreshSec);

  display.clearDisplay();
  if (!display.drawImage(imageUrl, 0, 0)) { // https://soldered.com/documentation/inkplate/10/wifi/image-from-web/#drawing-an-image-from-a-url
    Serial.println("drawImage failed!");
  } else {
    display.display();
    Serial.println("Image displayed.");
  }

  // 5) Deep‑sleep for server‑specified interval
  goToDeepSleep(refreshSec);

}

void loop() {
  // never reached; ESP32 restarts on wake
}

void goToDeepSleep(int seconds) {
  Serial.printf("Sleeping for %d seconds (or until button press)...\n", seconds);
  display.disconnect();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  // Configure both wake sources: timer AND button
  esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)INKPLATE_WAKE, 0);
  esp_deep_sleep_start();
}
