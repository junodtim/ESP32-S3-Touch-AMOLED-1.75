# Companion Hub (Arduino IDE)

Arduino sketch for Waveshare ESP32-S3-Touch-AMOLED-1.75 with three touch-selectable pages:

- **Music:** BLE media controls and phone-supplied track/artist/playback metadata.
- **Weather:** Wi-Fi lookup for a configurable US ZIP code using the Zippopotam.us ZIP lookup and Open-Meteo current conditions.
- **Clock + calendar:** board RTC/NTP clock and up to four events transferred from the Android companion app over BLE.

## Setup

1. Install Arduino IDE 2.x and Espressif **Arduino-ESP32 3.x** board support. Select **ESP32S3 Dev Module** (or the matching Waveshare board entry, if installed), enable PSRAM, and use the repository's validated Arduino core version when possible.
2. Install **ArduinoJson** (6.x or 7.x) from Library Manager.
3. Install the board's bundled Arduino libraries from `examples/arduino/libraries` as needed. The sketch uses the same Arduino GFX, SensorLib, touch driver, and `pin_config.h` as the repository examples. Keep `pin_config.h` on the Arduino include path (the bundled `Mylibrary` library is the source).
4. Open `11_CompanionHub.ino` in Arduino IDE. Edit `WIFI_SSID`, `WIFI_PASSWORD`, `WEATHER_ZIP`, and `TZ_INFO` near the top of the sketch.
5. Connect the board by USB, select its serial port, and upload. No SD card is required.

If HTTPS requests fail because your Arduino-ESP32 build has no ESP certificate bundle enabled, enable the ESP x509 certificate bundle in that core's configuration or use a core build that includes `esp_crt_bundle`.

## Android companion app is required

The ESP32 sketch is the BLE peripheral. Android must run a companion app to access Android media controls and calendar events. The app needs the appropriate Android Bluetooth permissions; calendar access requires the user's calendar permission, and media control should use Android's supported media-session/notification-listener APIs with explicit user approval. The sketch itself does not access the phone's private music files or calendar database.

BLE service UUID: `6d7f1000-8d3b-4a2d-9f4e-7b6c5a4d3e2f`

Characteristics:

| Characteristic UUID | Direction | Payload |
| --- | --- | --- |
| `6d7f1001-8d3b-4a2d-9f4e-7b6c5a4d3e2f` | Phone subscribes to notifications; board writes commands | `PREVIOUS`, `PLAY_PAUSE`, or `NEXT`. Board also advertises `Ready` on read. |
| `6d7f1002-8d3b-4a2d-9f4e-7b6c5a4d3e2f` | Phone writes | `META|title|artist|state` e.g. `META|Song Name|Artist Name|Playing` |
| `6d7f1003-8d3b-4a2d-9f4e-7b6c5a4d3e2f` | Phone writes | Up to four newline-separated records: `EVENT|YYYY-MM-DD HH:MM|Event title` |

Subscribe to the command characteristic's notifications to receive touch controls. The app should handle commands through Android's media session APIs and periodically send metadata/events to the other characteristics. Use short UTF-8 ASCII-friendly titles; the sketch truncates display strings and reserves room for BLE MTU limits.

## Notes

- Weather is refreshed at startup and every 30 minutes. A valid Wi-Fi connection is required. ZIP lookup and weather are HTTPS requests, validated using the ESP-IDF certificate bundle.
- The ZIP is sent to Zippopotam.us to resolve approximate coordinates; Open-Meteo receives those coordinates to provide current conditions. Weather is not an emergency service.
- The timezone default is US Eastern with daylight-saving transitions. Change `TZ_INFO` for your location; examples include `CST6CDT,M3.2.0/2,M11.1.0/2`, `MST7MDT,M3.2.0/2,M11.1.0/2`, and `PST8PDT,M3.2.0/2,M11.1.0/2`.
- The RTC provides local fallback time; NTP sets it when Wi-Fi is available.
- This is a starting example, not a fully validated app. Build and verify against your installed Arduino core and bundled library versions. Touch coordinates depend on the touch-driver calibration/rotation.
