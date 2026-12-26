#pragma once

#include <Arduino.h>

#include "board.h"

// What the slideshow pulls images from.
enum class Source : uint8_t { All, Album, Person, Tag, Favorites };
// Order in which assets are shown.
enum class Order : uint8_t { Random, Newest, Oldest };

struct AppConfig {
  // Network
  String wifiSsid;
  String wifiPass;
  String hostname = "immich-frame";

  // Immich
  String serverUrl;  // e.g. http://192.168.1.134:2283 (no trailing /api)
  String apiKey;
  bool insecureTls = true;  // skip certificate validation for https servers

  // Slideshow
  Source source = Source::All;
  String sourceId;    // album / person / tag UUID
  String sourceName;  // human readable, for the status page and screen
  Order order = Order::Random;
  uint16_t intervalSec = 30;
  bool fill = false;  // false = fit (letterbox), true = fill (crop)
  bool showDate = false;
  uint8_t rotation = 0;  // TFT_eSPI rotation; 0/2 portrait, 1/3 landscape
  bool matchOrientation = false;  // only play photos whose shape matches the screen orientation
  String transition = "random";  // fx::name() of an effect, "random" or "none"
  bool swapButtons = false;      // false: BTN1 previous, BTN2 next; true: the reverse

  // Panel colour fixes: identical-looking ST7789 modules differ in these.
  bool colorBgr = board::kDefaultBgr;        // panel expects blue-green-red
  bool colorInvert = board::kDefaultInvert;  // panel needs display inversion

  // Power
  uint8_t backlight = 100;  // TFT backlight %, boards with a dimmable backlight
  // Album on the SD card: once every photo is stored, WiFi goes off and the
  // chip sleeps between photos. BOOT brings it back online.
  bool sdCache = true;
  uint16_t syncHours = 24;  // go online this often to pick up album changes; 0 = only on BOOT

  // Portal
  String adminPass;  // optional HTTP basic auth password (user "admin")

  // Touch calibration in TFT_eSPI::calibrateTouch()'s layout. touchCal[4]
  // bits 0-2 are its axis flags; bit 3 (kTouchCalTagged) set means bits 4-5
  // hold the rotation it was made at, so it keeps working after the
  // orientation changes. Older ones lack the tag and belong to the rotation
  // that was set when they were saved.
  bool touchCalValid = false;
  uint16_t touchCal[5] = {0, 0, 0, 0, 0};
};

namespace config {

constexpr uint16_t kTouchCalTagged = 0x08;

// Records the rotation an untagged calibration was made at (see AppConfig).
inline void tagTouchCal(AppConfig& c, uint8_t rotation) {
  if (!(c.touchCal[4] & kTouchCalTagged)) c.touchCal[4] = (c.touchCal[4] & 0x07) | kTouchCalTagged | ((rotation & 3) << 4);
}

void begin();

// Thread-safe snapshot of the current config.
AppConfig get();

// Replace and persist the config. Bumps version() so the slideshow can react.
void set(const AppConfig& cfg);

// Incremented on every set(); compare against a cached value to detect changes.
uint32_t version();

// Erase everything stored in NVS (factory reset).
void erase();

const char* sourceToStr(Source s);
Source sourceFromStr(const String& s);
const char* orderToStr(Order o);
Order orderFromStr(const String& s);

// Strip trailing slashes and a trailing "/api" from a user-entered URL.
String normalizeUrl(String url);

}  // namespace config
