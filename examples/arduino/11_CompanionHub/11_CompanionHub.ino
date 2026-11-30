#include <Arduino.h>
#include <Wire.h>
#include <time.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include "Arduino_GFX_Library.h"
#include "pin_config.h"
#include "TouchDrvCSTXXX.hpp"
#include "SensorPCF85063.hpp"
#include "esp_crt_bundle.h"

/*
 * ESP32-S3-Touch-AMOLED-1.75 companion hub
 * Arduino-ESP32 3.x, Waveshare bundled GFX/SensorLib libraries,
 * and ArduinoJson 6.x/7.x.
 *
 * Android companion app connects over BLE. It is responsible for Android
 * Calendar and MediaSession permissions; this firmware never reads phone data
 * except the explicitly transferred metadata/events.
 */

// ---- User settings ----
static const char *WIFI_SSID = "YOUR_WIFI_NAME";
static const char *WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
static const char *WEATHER_ZIP = "10001";   // Any valid US ZIP code
static const char *TZ_INFO = "EST5EDT,M3.2.0/2,M11.1.0/2"; // change for your timezone

// Custom BLE service: phone writes metadata/calendar and subscribes to commands.
static const char *SERVICE_UUID  = "6d7f1000-8d3b-4a2d-9f4e-7b6c5a4d3e2f";
static const char *COMMAND_UUID  = "6d7f1001-8d3b-4a2d-9f4e-7b6c5a4d3e2f";
static const char *METADATA_UUID = "6d7f1002-8d3b-4a2d-9f4e-7b6c5a4d3e2f";
static const char *EVENTS_UUID   = "6d7f1003-8d3b-4a2d-9f4e-7b6c5a4d3e2f";

namespace {
Arduino_DataBus *displayBus = new Arduino_ESP32QSPI(
    LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_CO5300 *display = new Arduino_CO5300(
    displayBus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 6, 0, 0, 0);
TouchDrvCST92xx touch;
SensorPCF85063 rtc;

BLECharacteristic *commandCharacteristic = nullptr;
volatile bool touchPending = false;
uint8_t currentPage = 0; // 0 Music, 1 Weather, 2 Clock / calendar
uint32_t lastDraw = 0;
uint32_t lastWeatherFetch = 0;
String trackTitle = "Waiting for phone...";
String trackArtist = "Connect the Android companion app";
String playbackState = "Not connected";
String weatherSummary = "Weather not loaded";
String eventLines[4];
uint8_t eventCount = 0;
float temperatureF = NAN;
int humidityPercent = -1;
bool bleConnected = false;
bool wifiConnected = false;

void IRAM_ATTR onTouch() { touchPending = true; }

String safeText(String value, size_t maxLen = 48) {
  value.replace("\r", " ");
  value.replace("\n", " ");
  if (value.length() > maxLen) value.remove(maxLen);
  return value;
}

class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *) override { bleConnected = true; }
  void onDisconnect(BLEServer *server) override {
    bleConnected = false;
    server->startAdvertising();
  }
};

class MetadataCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    std::string value = characteristic->getValue();
    if (value.empty()) return;
    String message(value.c_str());
    if (message.startsWith("META|")) {
      int first = message.indexOf('|', 5);
      int second = first < 0 ? -1 : message.indexOf('|', first + 1);
      if (first > 0) {
        trackTitle = safeText(message.substring(5, first));
        if (second > first) {
          trackArtist = safeText(message.substring(first + 1, second));
          playbackState = safeText(message.substring(second + 1, second + 20));
        } else {
          trackArtist = safeText(message.substring(first + 1));
        }
      }
    }
  }
};

class EventsCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    std::string value = characteristic->getValue();
    if (value.empty()) return;
    String input(value.c_str());
    eventCount = 0;
    int start = 0;
    while (start < input.length() && eventCount < 4) {
      int end = input.indexOf('\n', start);
      if (end < 0) end = input.length();
      String line = input.substring(start, end);
      line.trim();
      if (line.startsWith("EVENT|")) {
        int split = line.indexOf('|', 6);
        if (split > 6) {
          String when = safeText(line.substring(6, split), 24);
          String title = safeText(line.substring(split + 1), 32);
          eventLines[eventCount++] = when + "  " + title;
        }
      }
      start = end + 1;
    }
  }
};

void beginBle() {
  BLEDevice::init("AMOLED Companion");
  BLEServer *server = BLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks());
  BLEService *service = server->createService(SERVICE_UUID);

  commandCharacteristic = service->createCharacteristic(
      COMMAND_UUID, BLECharacteristic::PROPERTY_READ |
                    BLECharacteristic::PROPERTY_WRITE |
                    BLECharacteristic::PROPERTY_NOTIFY);
  commandCharacteristic->addDescriptor(new BLE2902());
  commandCharacteristic->setValue("Ready");

  BLECharacteristic *metadata = service->createCharacteristic(
      METADATA_UUID, BLECharacteristic::PROPERTY_READ |
                     BLECharacteristic::PROPERTY_WRITE |
                     BLECharacteristic::PROPERTY_NOTIFY);
  metadata->addDescriptor(new BLE2902());
  metadata->setCallbacks(new MetadataCallbacks());

  BLECharacteristic *events = service->createCharacteristic(
      EVENTS_UUID, BLECharacteristic::PROPERTY_READ |
                   BLECharacteristic::PROPERTY_WRITE);
  events->setCallbacks(new EventsCallbacks());
  service->start();
  BLEAdvertising *advertising = BLEDevice::getAdvertising();
  advertising->addServiceUUID(SERVICE_UUID);
  advertising->setScanResponse(true);
  advertising->start();
}

bool httpsGet(const String &url, String &body) {
  WiFiClientSecure client;
  // Uses the ESP-IDF certificate bundle to validate the HTTPS server.
  client.setCACertBundle(esp_crt_bundle);
  HTTPClient http;
  http.setTimeout(10000);
  if (!http.begin(client, url)) return false;
  int status = http.GET();
  if (status == HTTP_CODE_OK) body = http.getString();
  http.end();
  return status == HTTP_CODE_OK;
}

void fetchWeather() {
  if (WiFi.status() != WL_CONNECTED) {
    wifiConnected = false;
    weatherSummary = "Wi-Fi unavailable";
    return;
  }
  wifiConnected = true;
  String body;
  String zipUrl = String("https://api.zippopotam.us/us/") + WEATHER_ZIP;
  if (!httpsGet(zipUrl, body)) {
    weatherSummary = "ZIP lookup failed";
    return;
  }
  JsonDocument location;
  if (deserializeJson(location, body) || location["places"].size() == 0) {
    weatherSummary = "Invalid US ZIP code";
    return;
  }
  String lat = location["places"][0]["latitude"].as<String>();
  String lon = location["places"][0]["longitude"].as<String>();
  String url = String("https://api.open-meteo.com/v1/forecast?latitude=") + lat +
      "&longitude=" + lon +
      "&current=temperature_2m,relative_humidity_2m,weather_code&temperature_unit=fahrenheit&timezone=auto";
  if (!httpsGet(url, body)) {
    weatherSummary = "Weather service unavailable";
    return;
  }
  JsonDocument forecast;
  if (deserializeJson(forecast, body) || forecast["current"].isNull()) {
    weatherSummary = "Weather data unavailable";
    return;
  }
  temperatureF = forecast["current"]["temperature_2m"] | NAN;
  humidityPercent = forecast["current"]["relative_humidity_2m"] | -1;
  int code = forecast["current"]["weather_code"] | -1;
  const char *conditions = "Conditions updated";
  if (code == 0) conditions = "Clear";
  else if (code <= 3 && code >= 1) conditions = "Partly cloudy";
  else if (code >= 45 && code <= 48) conditions = "Fog";
  else if (code >= 51 && code <= 67) conditions = "Rain";
  else if (code >= 71 && code <= 77) conditions = "Snow";
  else if (code >= 80 && code <= 82) conditions = "Showers";
  else if (code >= 95) conditions = "Thunderstorm";
  weatherSummary = conditions;
}

void drawHeader(const char *title) {
  display->fillScreen(RGB565_BLACK);
  display->setTextColor(RGB565_CYAN);
  display->setTextSize(3);
  display->setCursor(28, 38);
  display->println(title);
  display->drawFastHLine(24, 82, 418, RGB565_DARKGREY);
}

void drawTabs() {
  display->drawFastHLine(20, 408, 426, RGB565_DARKGREY);
  display->setTextSize(2);
  display->setTextColor(currentPage == 0 ? RGB565_YELLOW : RGB565_WHITE);
  display->setCursor(42, 430); display->print("MUSIC");
  display->setTextColor(currentPage == 1 ? RGB565_YELLOW : RGB565_WHITE);
  display->setCursor(186, 430); display->print("WEATHER");
  display->setTextColor(currentPage == 2 ? RGB565_YELLOW : RGB565_WHITE);
  display->setCursor(356, 430); display->print("CLOCK");
}

void drawMusic() {
  drawHeader("Music");
  display->setTextColor(RGB565_WHITE);
  display->setTextSize(2);
  display->setCursor(34, 128); display->println(trackTitle);
  display->setCursor(34, 164); display->println(trackArtist);
  display->setTextColor(RGB565_GREEN);
  display->setCursor(34, 210); display->println(playbackState);
  display->drawRoundRect(34, 280, 100, 58, 12, RGB565_CYAN);
  display->drawRoundRect(183, 280, 100, 58, 12, RGB565_CYAN);
  display->drawRoundRect(332, 280, 100, 58, 12, RGB565_CYAN);
  display->setTextColor(RGB565_WHITE);
  display->setCursor(55, 300); display->print("PREV");
  display->setCursor(202, 300); display->print("PLAY");
  display->setCursor(352, 300); display->print("NEXT");
  display->setTextSize(1);
  display->setCursor(34, 370); display->print(bleConnected ? "BLE: phone connected" : "BLE: waiting for Android companion");
  drawTabs();
}

void drawWeather() {
  drawHeader("Weather");
  display->setTextColor(RGB565_WHITE);
  display->setTextSize(2);
  display->setCursor(36, 112); display->print("US ZIP: "); display->println(WEATHER_ZIP);
  display->setTextColor(RGB565_YELLOW);
  display->setTextSize(4);
  display->setCursor(36, 170);
  if (isnan(temperatureF)) display->println("-- F");
  else { display->print(temperatureF, 1); display->println(" F"); }
  display->setTextColor(RGB565_WHITE);
  display->setTextSize(2);
  display->setCursor(36, 238); display->println(weatherSummary);
  display->setCursor(36, 276);
  if (humidityPercent >= 0) { display->print("Humidity: "); display->print(humidityPercent); display->println("%"); }
  display->setCursor(36, 322); display->println(wifiConnected ? "Wi-Fi connected" : "Wi-Fi not connected");
  display->setTextSize(1);
  display->setCursor(36, 370); display->print("Change WEATHER_ZIP in the sketch to select another ZIP.");
  drawTabs();
}

void drawClock() {
  drawHeader("Clock + Calendar");
  display->setTextColor(RGB565_YELLOW);
  display->setTextSize(4);
  display->setCursor(72, 110);
  time_t now = time(nullptr);
  struct tm local;
  if (now > 1700000000 && localtime_r(&now, &local)) {
    char clockText[16]; strftime(clockText, sizeof(clockText), "%I:%M %p", &local);
    display->println(clockText);
    display->setTextSize(2);
    display->setTextColor(RGB565_WHITE);
    char dateText[32]; strftime(dateText, sizeof(dateText), "%A, %b %d", &local);
    display->setCursor(72, 164); display->println(dateText);
  } else {
    RTC_DateTime dt = rtc.getDateTime();
    char clockText[24];
    snprintf(clockText, sizeof(clockText), "%02d:%02d:%02d", dt.getHour(), dt.getMinute(), dt.getSecond());
    display->println(clockText);
    display->setTextSize(2);
    display->setTextColor(RGB565_WHITE);
    display->setCursor(72, 164);
    display->printf("%04d-%02d-%02d", dt.getYear(), dt.getMonth(), dt.getDay());
  }
  display->setTextColor(RGB565_CYAN);
  display->setTextSize(2);
  display->setCursor(34, 220); display->println("Upcoming events (phone):");
  display->setTextColor(RGB565_WHITE);
  display->setTextSize(1);
  if (eventCount == 0) {
    display->setCursor(38, 260); display->println("No events received. Open the companion app to sync.");
  } else {
    for (uint8_t i = 0; i < eventCount; ++i) {
      display->setCursor(38, 258 + i * 27);
      display->println(eventLines[i]);
    }
  }
  drawTabs();
}

void renderPage() {
  if (currentPage == 0) drawMusic();
  else if (currentPage == 1) drawWeather();
  else drawClock();
}

void sendControl(const char *command) {
  if (!commandCharacteristic) return;
  commandCharacteristic->setValue(command);
  commandCharacteristic->notify();
}

void handleTouch() {
  noInterrupts(); bool pending = touchPending; touchPending = false; interrupts();
  if (!pending) return;
  int16_t x[2] = {0, 0}, y[2] = {0, 0};
  uint8_t count = touch.getPoint(x, y, 2);
  if (!count) return;
  int px = constrain(x[0], 0, LCD_WIDTH - 1);
  int py = constrain(y[0], 0, LCD_HEIGHT - 1);
  if (py > 400) {
    if (px < 150) currentPage = 0;
    else if (px < 320) currentPage = 1;
    else currentPage = 2;
  } else if (currentPage == 0 && py >= 270 && py <= 350) {
    if (px < 155) sendControl("PREVIOUS");
    else if (px < 310) sendControl("PLAY_PAUSE");
    else sendControl("NEXT");
  }
  renderPage();
}

void initializeTime() {
  setenv("TZ", TZ_INFO, 1);
  tzset();
  if (WiFi.status() == WL_CONNECTED) {
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    for (int i = 0; i < 30 && time(nullptr) < 1700000000; ++i) delay(250);
    time_t now = time(nullptr);
    struct tm local;
    if (now > 1700000000 && localtime_r(&now, &local)) {
      rtc.setDateTime(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                      local.tm_hour, local.tm_min, local.tm_sec);
    }
  }
}
} // namespace

void setup() {
  Serial.begin(115200);
  Wire.begin(IIC_SDA, IIC_SCL);
  display->begin();
  display->setBrightness(180);
  display->fillScreen(RGB565_BLACK);

  rtc.begin(Wire, IIC_SDA, IIC_SCL);
  touch.setPins(TP_RESET, TP_INT);
  if (touch.begin(Wire, CST92XX_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) {
    pinMode(TP_INT, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(TP_INT), onTouch, FALLING);
  } else {
    Serial.println("Touch initialization failed; check bundled SensorLib version.");
  }

  beginBle();
  if (strcmp(WIFI_SSID, "YOUR_WIFI_NAME") != 0) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; ++i) delay(250);
    wifiConnected = WiFi.status() == WL_CONNECTED;
  }
  initializeTime();
  if (wifiConnected) {
    fetchWeather();
    lastWeatherFetch = millis();
  }
  renderPage();
}

void loop() {
  handleTouch();
  if (currentPage == 2 && millis() - lastDraw > 1000) {
    lastDraw = millis();
    renderPage();
  }
  if (millis() - lastWeatherFetch > 30UL * 60UL * 1000UL) {
    lastWeatherFetch = millis();
    fetchWeather();
    if (currentPage == 1) renderPage();
  }
  delay(10);
}
