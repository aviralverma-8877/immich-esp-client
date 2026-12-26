// Immich photo frame for ESP32 boards with an SPI TFT (see board.h).
//
// loop() (core 1) runs the slideshow: it fetches batches of asset ids from
// Immich, streams each preview JPEG straight into the panel and handles the
// buttons and touch screen. The web portal runs in its own task on core 0.
//
// With an album selected and an SD card fitted, the album is stored on the
// card instead (sd_cache.h) and played from there, with the frame online and
// the portal up. Power saver is a manual switch, off after every power-on or
// reset: BOOT (or the portal) turns it on, and then WiFi goes off and the
// chip deep-sleeps between photos, coming online only for scheduled album
// checks; BOOT again turns it off. BOOT: tap to toggle the power saver,
// double-tap for the battery, hold to shut down.

#include <Arduino.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <rom/crc.h>
#include <sys/time.h>

#include <atomic>
#include <deque>

#include "app_config.h"
#include "app_state.h"
#include "board.h"
#include "display_ui.h"
#include "immich_client.h"
#include "jpeg_stream.h"
#include "portal.h"
#include "power.h"
#include "frame_buffer.h"
#include "sd_cache.h"
#include "transitions.h"

namespace {

using board::kPinBoot;
using board::kPinBtn1;
using board::kPinBtn2;

void setLed(bool on) { power::setBusy(on); }

constexpr uint32_t kWifiConnectTimeoutMs = 20000;
constexpr uint32_t kApRetryStaMs = 60000;
constexpr uint32_t kRetryAfterErrorMs = 30000;
constexpr uint32_t kRoamCheckMs = 5 * 60 * 1000;
constexpr int kRoamWeakRssi = -70;  // dBm; only look for a better AP below this
constexpr int kRoamMinGain = 8;     // dB stronger before it is worth reconnecting
constexpr size_t kBatchSize = 20;
constexpr size_t kHistorySize = 20;
constexpr int kMaxQuickSkips = 8;  // consecutive unusable previews tried back to back
constexpr uint32_t kShutdownHoldMs = 2000;          // hold BOOT this long to shut down
constexpr uint32_t kOnlineIdleMs = 3 * 60 * 1000;   // online this long after BOOT is pressed
constexpr uint32_t kPortalIdleMs = 60 * 1000;       // and this long after the last portal request
constexpr uint32_t kApIdleMs = 10 * 60 * 1000;      // unused setup network gives way to the stored album
constexpr uint32_t kInputQuietMs = 600;             // stay awake this long after a press or touch
constexpr uint32_t kDoubleTapMs = 400;              // a second BOOT tap within this shows the battery

AppConfig gCfg;
bool gHaveShown = false;    // a photo is on screen, so a loading badge makes sense
bool gLoadingShown = false;  // the loading badge is on screen
uint32_t gNextAt = 0;        // millis() when the next photo is due
uint32_t gNoticeUntil = 0;   // the "Web portal online" notice is up until then (0 = not shown)

void showLoading(int step) {
  if (!gHaveShown || gLoadingShown) return;
  gLoadingShown = true;
  ui::loadingBadge(step < 0 ? "Loading previous photo..." : "Loading next photo...");
}

// ---------------------------------------------------------------- inputs ----

struct Button {
  int pin;
  bool down = false;
  bool raw = false;        // last sampled level
  uint32_t rawSince = 0;   // when `raw` last changed
  uint32_t pressedAt = 0;
  bool longFired = false;
};

enum class Press { None, Short, Long };

Button gBtn1{kPinBtn1}, gBtn2{kPinBtn2}, gBtnBoot{kPinBoot};
uint32_t gLastInputAt = 0;  // last time any button or the touch screen was down
uint32_t gBootTapAt = 0;    // a single BOOT tap waiting to see if a second follows (0 = none)

uint32_t since(uint32_t t) { return millis() - t; }

// GPIO36/39 see short low glitches while WiFi switches its radio, so a level
// only counts once it has read the same, three times over, for 30 ms.
bool readPressed(int pin) {
  if (pin < 0) return false;  // button not fitted on this board
  return digitalRead(pin) == LOW && digitalRead(pin) == LOW && digitalRead(pin) == LOW;
}

// Debounced; Short fires on release, Long fires once while still held.
Press pollButton(Button& b, uint32_t longMs) {
  const uint32_t now = millis();
  const bool raw = readPressed(b.pin);
  if (raw) gLastInputAt = now;
  if (raw != b.raw) {
    b.raw = raw;
    b.rawSince = now;
  }
  if (raw != b.down && now - b.rawSince >= 30) {
    b.down = raw;
    if (raw) {
      b.pressedAt = now;
      b.longFired = false;
    } else if (!b.longFired) {
      return Press::Short;
    }
  }
  if (b.down && !b.longFired && now - b.pressedAt >= longMs) {
    b.longFired = true;
    return Press::Long;
  }
  return Press::None;
}

uint32_t gLastTouchPoll = 0;
uint32_t gTouchSeenAt = 0;      // last poll that found a finger
bool gTouchDown = false;        // a tap has fired and the finger hasn't lifted since
bool gTouchCandidate = false;   // pressed on the previous poll; a tap needs two in a row
bool gTouchCalibrated = false;  // a calibration from the portal is in use (else the board default)
uint16_t gTouchCal[5];          // TFT_eSPI calibration layout, see AppConfig::touchCal
uint8_t gTouchCalRot = 0;       // rotation gTouchCal was made at

// The calibration from the settings, or the board's default without one.
void loadTouchCal(const AppConfig& c) {
  gTouchCalibrated = c.touchCalValid && c.touchCal[1] && c.touchCal[3];
  memcpy(gTouchCal, gTouchCalibrated ? c.touchCal : board::kTouchDefaultCal, sizeof(gTouchCal));
  // Untagged: saved by older firmware, which threw it away on every
  // orientation change, so it belongs to the current one.
  gTouchCalRot = (gTouchCal[4] & config::kTouchCalTagged) ? (gTouchCal[4] >> 4) & 3 : c.rotation & 3;
}

// Raw XPT2046 reading to a point on screen in the current rotation. The
// calibration maps raw values to the screen as it was at its own rotation;
// that point is turned into the portrait frame and from there into the
// current one. TFT_eSPI's getTouch() can't do this (its mapping ignores the
// rotation, so a calibration only fits the orientation it was made in) and
// it drops touches just outside the calibrated edges; here they clamp instead.
// Rotation r is r quarter turns from portrait in the same direction on both
// panels (the ST7796 and ST7789 MADCTL tables change the same bits per step).
void touchToScreen(uint16_t rx, uint16_t ry, int& sx, int& sy) {
  const int w0 = TFT_WIDTH, h0 = TFT_HEIGHT;  // portrait size
  const bool odd = gTouchCalRot & 1;
  const int wc = odd ? h0 : w0, hc = odd ? w0 : h0;  // screen size at the calibration's rotation
  const uint16_t f = gTouchCal[4];
  const int a = (f & 1) ? ry : rx, b = (f & 1) ? rx : ry;  // bit 0: raw axes swapped
  int x = constrain((a - (int)gTouchCal[0]) * wc / (int)gTouchCal[1], 0, wc - 1);
  int y = constrain((b - (int)gTouchCal[2]) * hc / (int)gTouchCal[3], 0, hc - 1);
  if (f & 2) x = wc - 1 - x;
  if (f & 4) y = hc - 1 - y;
  int u, v;  // portrait
  switch (gTouchCalRot) {
    case 0: u = x, v = y; break;
    case 1: u = w0 - 1 - y, v = x; break;
    case 2: u = w0 - 1 - x, v = h0 - 1 - y; break;
    default: u = y, v = h0 - 1 - x; break;
  }
  switch (tft.getRotation() & 3) {
    case 0: sx = u, sy = v; break;
    case 1: sx = v, sy = w0 - 1 - u; break;
    case 2: sx = w0 - 1 - u, sy = h0 - 1 - v; break;
    default: sx = h0 - 1 - v, sy = u; break;
  }
}

// A finger on the screen, and where (raw). A bad read on the shared SPI bus
// gives a pressure of 4095 or more (the second pressure sample reads 0) and
// coordinates at the rails; a finger gives neither. Three samples close
// together, with the pressure still there afterwards, so a finger that is
// just landing or lifting doesn't give a stray position.
bool readTouch(uint16_t& rx, uint16_t& ry) {
  uint16_t z = tft.getTouchRawZ();
  if (z <= 600 || z >= 4095) return false;
  uint32_t sumX = 0, sumY = 0;
  uint16_t minX = 4095, maxX = 0, minY = 4095, maxY = 0;
  for (int i = 0; i < 3; i++) {
    uint16_t x = 0, y = 0;
    tft.getTouchRaw(&x, &y);
    if (x <= 50 || x >= 4045 || y <= 50 || y >= 4045) return false;
    sumX += x, sumY += y;
    minX = min(minX, x), maxX = max(maxX, x), minY = min(minY, y), maxY = max(maxY, y);
  }
  if (maxX - minX > 150 || maxY - minY > 150) return false;
  z = tft.getTouchRawZ();
  if (z <= 600 || z >= 4095) return false;
  rx = sumX / 3;
  ry = sumY / 3;
  return true;
}

enum class TouchZone { Prev, Pause, Next };

// Left third = previous, middle = pause, right third = next. Logs each tap so
// a board whose default mapping is the wrong way round is easy to spot.
TouchZone touchZone(uint16_t rx, uint16_t ry, const char* why) {
  int x = 0, y = 0;
  touchToScreen(rx, ry, x, y);
  const int w = tft.width();
  const TouchZone z = x < w / 3 ? TouchZone::Prev : x >= w * 2 / 3 ? TouchZone::Next : TouchZone::Pause;
  static const char* const kNames[] = {"prev", "pause", "next"};
  Serial.printf("[touch] %s raw %u,%u -> x %d/%d y %d (rot %u, %s cal) %s\n", why, rx, ry, x, w, y,
                tft.getRotation(), gTouchCalibrated ? "saved" : "default", kNames[(int)z]);
  return z;
}

// Fires once when a finger lands (two polls in a row, so a single noisy
// reading isn't a tap) and not again until it has been off the screen for a
// moment. Resistive panels drop out briefly under a resting finger; without
// that wait each dropout would count as a new tap.
void pollTouch() {
  constexpr uint32_t kPollMs = 40, kLiftMs = 120;
  const uint32_t now = millis();
  if (now - gLastTouchPoll < kPollMs) return;
  gLastTouchPoll = now;

  uint16_t rx = 0, ry = 0;
  if (!readTouch(rx, ry)) {
    gTouchCandidate = false;
    if (gTouchDown && now - gTouchSeenAt >= kLiftMs) gTouchDown = false;
    return;
  }
  gLastInputAt = gTouchSeenAt = now;
  if (!gTouchCandidate) {
    gTouchCandidate = true;
    return;
  }
  if (gTouchDown) return;  // still the same press
  gTouchDown = true;

  switch (touchZone(rx, ry, "tap")) {
    case TouchZone::Prev: state::post(state::Cmd::Prev); break;
    case TouchZone::Next: state::post(state::Cmd::Next); break;
    case TouchZone::Pause: state::post(state::Cmd::TogglePause); break;
  }
}

// BTN1 = previous, BTN2 = next (holding next pauses), unless swapped in the portal.
void pollInputs() {
  Button& next = gCfg.swapButtons ? gBtn1 : gBtn2;
  Button& prev = gCfg.swapButtons ? gBtn2 : gBtn1;
  switch (pollButton(next, 1200)) {
    case Press::Short: state::post(state::Cmd::Next); break;
    case Press::Long: state::post(state::Cmd::TogglePause); break;
    default: break;
  }
  if (pollButton(prev, 1200) == Press::Short) state::post(state::Cmd::Prev);
  // BOOT: tap to go online, double-tap for the battery, hold to shut down.
  switch (pollButton(gBtnBoot, kShutdownHoldMs)) {
    case Press::Short:
      if (gBootTapAt && since(gBootTapAt) < kDoubleTapMs) {
        gBootTapAt = 0;
        state::post(state::Cmd::ShowBattery);
      } else {
        gBootTapAt = millis() | 1;
      }
      break;
    case Press::Long:
      gBootTapAt = 0;
      state::post(state::Cmd::Shutdown);
      break;
    default: break;
  }
  if (gBootTapAt && !gBtnBoot.down && since(gBootTapAt) >= kDoubleTapMs) {
    gBootTapAt = 0;
    state::post(state::Cmd::GoOnline);
  }
  pollTouch();
}

// While prefetching, only commands that need the screen or change what's
// shown interrupt; "next" simply waits for the photo being prepared. The
// portal waiting for the connection also interrupts, so its preview of the
// photo on screen isn't held up; retryPrefetch() picks the download up again.
bool abortPrefetch() {
  pollInputs();
  if (immich::othersWaiting()) return true;
  state::Cmd c = state::peek();
  if (c == state::Cmd::Next) showLoading(1);  // decoding off-screen, so the panel is free
  return c != state::Cmd::None && c != state::Cmd::Next && c != state::Cmd::TogglePause;
}

// Called between decoded JPEG blocks: lets next/prev interrupt a slow image.
bool abortDecode() {
  pollInputs();
  state::Cmd c = state::peek();
  return c == state::Cmd::Next || c == state::Cmd::Prev || c == state::Cmd::Reload ||
         c == state::Cmd::Reboot || c == state::Cmd::FactoryReset || c == state::Cmd::Shutdown ||
         c == state::Cmd::FormatSd;
}



// ----------------------------------------------------------------- wifi ----

bool gApMode = false;
uint32_t gLastStaAttempt = 0;
uint32_t gApStartedAt = 0;
String gApName;
bool gOffline = false;      // WiFi switched off to save power
uint32_t gOnlineSince = 0;  // when BOOT last brought the frame online
uint32_t gOnlineTriedAt = 0;  // the last try to join the WiFi (0 = none since start)
// Power saver off but offline (WiFi out of reach), the WiFi is tried again
// after this long, doubling after each miss up to kRetryMaxMs: each try
// blocks the slideshow while it connects.
constexpr uint32_t kRetryMs = 120000, kRetryMaxMs = 900000;
uint32_t gRetryMs = kRetryMs;
bool gUserOnline = false;   // online because BOOT was pressed (not just to check the album)
// Power saver off, a WiFi drop is ridden out this long (the station
// reconnects by itself) before the frame counts it as lost and goes offline,
// which then means a full reconnect and album check. Drops of a few seconds
// are common, not least the frame's own roaming (maybeRoam()).
constexpr uint32_t kWifiLostMs = 60000;
uint32_t gWifiDownAt = 0;  // when the connection dropped (0 = connected)

void startMdns(const AppConfig& cfg) {
  if (MDNS.begin(cfg.hostname.c_str())) MDNS.addService("http", "tcp", 80);
}

void startAccessPoint(const AppConfig& cfg) {
  uint8_t mac[6];
  WiFi.macAddress(mac);
  char name[32];
  snprintf(name, sizeof(name), "ImmichFrame-%02X%02X", mac[4], mac[5]);
  gApName = name;

  // Fresh WPA2 password each boot, shown on screen and in the QR code, so a
  // neighbour can't walk onto the setup network. No look-alike characters.
  static const char kChars[] = "abcdefghjkmnpqrstuvwxyz23456789";
  String pass;
  for (int i = 0; i < 8; i++) pass += kChars[esp_random() % (sizeof(kChars) - 1)];

  // Stop a failed station connection from retrying in the background: its
  // channel hopping knocks phones off the AP. Then scan once, before the AP
  // exists, so the setup page can list networks without another scan.
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  WiFi.mode(WIFI_STA);
  const int found = WiFi.scanNetworks();
  Serial.printf("[wifi] %d networks found\n", found);

  WiFi.mode(WIFI_AP_STA);
  bool up = WiFi.softAP(name, pass.c_str());
  gApMode = true;
  gLastStaAttempt = gApStartedAt = millis();
  const String ip = WiFi.softAPIP().toString();
  state::setAp(true, ip);
  Serial.printf("[wifi] setup AP %s %s (pass %s) at %s\n", name, up ? "up" : "FAILED", pass.c_str(), ip.c_str());

  ui::setupScreen(gApName, pass, "http://" + ip, cfg.wifiSsid.length() ? "Could not join " + cfg.wifiSsid : "");
}

// `quiet`: a photo is on screen, so say it in a small notice instead of the splash.
bool connectStation(const AppConfig& cfg, bool quiet = false) {
  if (quiet) {
    ui::loadingBadge("Connecting to " + cfg.wifiSsid + "...");
  } else {
    ui::splash("Connecting to " + cfg.wifiSsid + "...");
  }
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(cfg.hostname.c_str());
  WiFi.setAutoReconnect(true);
  // Start at full speed. Only the slideshow task changes the idle policy.
  WiFi.setSleep(false);
  WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPass.c_str());

  const uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < kWifiConnectTimeoutMs) {
    setLed((millis() / 250) % 2);
    delay(50);
  }
  setLed(false);
  const bool ok = WiFi.status() == WL_CONNECTED;
  Serial.printf("[wifi] %s %s\n", cfg.wifiSsid.c_str(),
                ok ? ("connected, " + WiFi.localIP().toString()).c_str() : "connect failed");
#if defined(BOARD_E32R35T)
  // A photo frame sits in one place, so the signal at connect time is
  // representative. On a strong link, cap TX power to trim the 180-240 mA
  // transmit peaks during sync; on a weak link keep full power, since a low
  // level there just causes retransmits that cost more energy than they save.
  if (ok) esp_wifi_set_max_tx_power(WiFi.RSSI() > -60 ? 44 : 78);  // ~11 vs ~19.5 dBm
#endif
  return ok;
}

// Repeaters and mesh nodes share one SSID, and once joined the ESP32 never
// leaves its AP. While the signal is weak, look for a clearly stronger one;
// reconnecting then picks it, since joining scans every channel by signal.
uint32_t gLastRoamCheck = 0;
void maybeRoam(const AppConfig& cfg) {
  if (millis() - gLastRoamCheck < kRoamCheckMs) return;
  // The portal's network list shares the one set of scan results; scanning
  // here while it reads them frees them under it. Try again later.
  if (portal::lastActivity() && since(portal::lastActivity()) < kPortalIdleMs) return;
  gLastRoamCheck = millis();
  const int rssi = WiFi.RSSI();
  if (rssi > kRoamWeakRssi) return;
  const int n = WiFi.scanNetworks();
  int best = -1;
  for (int i = 0; i < n; i++)
    if (WiFi.SSID(i) == cfg.wifiSsid && (best < 0 || WiFi.RSSI(i) > WiFi.RSSI(best))) best = i;
  if (best >= 0 && WiFi.RSSI(best) >= rssi + kRoamMinGain && WiFi.BSSIDstr(best) != WiFi.BSSIDstr()) {
    Serial.printf("[wifi] roaming from %s (%d dBm) to %s (%d dBm)\n", WiFi.BSSIDstr().c_str(), rssi,
                  WiFi.BSSIDstr(best).c_str(), WiFi.RSSI(best));
    WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPass.c_str());
  }
  WiFi.scanDelete();
}

// In setup mode, periodically retry the saved network while nobody is using
// the AP; once it connects, close the AP and start the slideshow.
void serviceAccessPoint(const AppConfig& cfg) {
  setLed((millis() / 500) % 2);
  // The setup page drives the station itself and restarts when it's done.
  if (cfg.wifiSsid.isEmpty() || portal::setupActive()) return;

  if (WiFi.status() == WL_CONNECTED) {
    if (WiFi.softAPgetStationNum() > 0) return;  // don't yank the AP from someone mid-setup
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    gApMode = false;
    portal::setApMode(false);
    state::setAp(false, WiFi.localIP().toString());
    startMdns(cfg);
    setLed(false);
    gOnlineSince = millis();
    gHaveShown = false;  // the setup screen is up; show a photo straight away
    gNextAt = millis();
    return;
  }
  if (WiFi.softAPgetStationNum() == 0 && millis() - gLastStaAttempt > kApRetryStaMs) {
    gLastStaAttempt = millis();
    WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPass.c_str());
  }
}

// ------------------------------------------------------------ slideshow ----

Asset gQueue[kBatchSize];
size_t gQueueLen = 0, gQueuePos = 0;
int gPage = 1;

std::deque<Asset> gHistory;  // oldest first; back() is the newest shown
size_t gBack = 0;            // 0 = showing the newest, n = n steps back

bool gPaused = false;
uint32_t gCfgVersion = 0;
int gFailures = 0;
bool gShowingPattern = false;
String gScreenMessage;  // what's currently on screen if it isn't a photo

void showMessageOnce(const String& title, const String& l1 = "", const String& l2 = "",
                     uint16_t color = TFT_WHITE) {
  String key = title + "|" + l1 + "|" + l2;
  if (key == gScreenMessage) return;
  gScreenMessage = key;
  gLoadingShown = false;
  ui::message(title, l1, l2, "", color);
}

// ------------------------------------------------- power saver switch ----
// Power saver is the user's choice, never automatic: BOOT turns it on and the
// next BOOT turns it off. While it is off the frame stays online with the
// portal up. In RTC memory, so it lasts through the deep sleeps the saver
// takes. It also sticks across every other restart until BOOT turns it off:
// RTC memory is reset by any start that is not a saver wake (and lost entirely
// on a brownout), so the choice is mirrored to NVS and restored on boot (see
// setup()) whenever there is a stored album to play offline.
RTC_DATA_ATTR bool gSaverOn = false;

// Mirror of gSaverOn in NVS, under the one-shot "boot" namespace.
void saveSaverFlag(bool on) {
  Preferences p;
  p.begin("boot", false);
  p.putBool("saver", on);
  p.end();
}
bool savedSaverFlag() {
  Preferences p;
  p.begin("boot", true);
  const bool on = p.getBool("saver", false);
  p.end();
  return on;
}
// Change the power-saver state and keep the RTC flag and NVS in step.
void setSaver(bool on) {
  gSaverOn = on;
  saveSaverFlag(on);
}

const char* resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_EXT:       return "external reset";
    case ESP_RST_SW:        return "software restart";
    case ESP_RST_PANIC:     return "crash (panic)";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "SDIO";
    default:                return "unknown";
  }
}

// The charge bar along the top while on USB. -1: not drawn.
int gChargeBarPct = -1;

bool chargeBarWanted(int& pct) {
  if (!board::kHasBattery) return false;
  const power::Battery b = power::battery();
  pct = b.percent;
  return b.usb && b.percent >= 0;
}

// The IP in the bottom-right corner while online. 0: not drawn.
uint32_t gIpShown = 0;

// Only while the portal can actually be opened at that address: joined to
// the WiFi with an address, and the web server running. A number, so the
// check every time round the loop allocates nothing.
uint32_t ipWanted() {
  if (gOffline || gApMode || !portal::running() || WiFi.status() != WL_CONNECTED) return 0;
  return (uint32_t)WiFi.localIP();
}

String ipText(uint32_t ip) { return ip ? IPAddress(ip).toString() : String(); }

// A photo was just drawn over the whole screen: put the overlays back on top.
void overlaysAfterPhoto() {
  int pct;
  gChargeBarPct = -1;
  if (chargeBarWanted(pct)) {
    ui::chargeBar(pct);
    gChargeBarPct = pct;
  }
  gIpShown = ipWanted();
  ui::cornerLabel(ipText(gIpShown));
}

// Neutral placeholder while nothing has been shown yet; details are in the portal.
void showWaiting() {
  if (!gHistory.empty()) return;
  showMessageOnce("Waiting for photos", "Status and details at", "http://" + WiFi.localIP().toString());
}

// The next photo, decoded into fb:: while the current one is on screen, so
// next/timer only has to run the transition.
Asset gReady;
bool gHaveReady = false;
// A photo taken from the queue but not shown (its prefetch was interrupted or
// its decode discarded); picked again before the queue moves on.
Asset gPending;
bool gHavePending = false;

void dropReady(bool keepForLater) {
  if (gHaveReady && keepForLater) {
    gPending = gReady;
    gHavePending = true;
  }
  gHaveReady = false;
  state::setNextReady(false);
}

void resetSlideshow() {
  gQueueLen = gQueuePos = 0;
  gPage = 1;
  gHistory.clear();
  gBack = 0;
  gHaveShown = gLoadingShown = false;
  gFailures = 0;
  gNextAt = 0;
  dropReady(false);
  gHavePending = false;
}

bool wantBuffer() { return fx::fromName(gCfg.transition) != fx::Effect::None; }

// Over HTTPS each TLS handshake needs ~40 KB, so the buffer can't stay
// allocated between photos and there is no prefetch.
bool keepBuffer() { return !gCfg.serverUrl.startsWith("https://"); }

bool ensureBuffer() {
  if (fb::active() && fb::width() == tft.width() && fb::height() == tft.height()) return true;
  fb::end();
  if (!wantBuffer()) return false;
  if (fb::begin(tft.width(), tft.height())) return true;
  log_w("no memory for transition buffer (%u free)", ESP.getFreeHeap());
  return false;
}

// Downloads and decodes one preview: into the buffer when one is available
// (screen untouched), otherwise straight onto the panel.
bool loadAsset(const Asset& a, bool prefetch, String& err, bool& aborted, bool& touched, bool& buffered) {
  aborted = touched = buffered = false;
  setLed(true);
  state::setLoading(true);
  bool ok = immich::fetchPreview(gCfg, a.id, [&](Stream& in, int len, String& e) {
    // Allocated after the response headers, i.e. after any TLS handshake.
    buffered = ensureBuffer();
    if (prefetch && !buffered) {
      e = "no buffer";
      return false;
    }
    bool drawn = jpeg::draw(tft, in, len, gCfg.fill, prefetch ? abortPrefetch : abortDecode, e, aborted,
                            touched, buffered);
    if (touched) gScreenMessage = "";
    return drawn;
  }, err);
  setLed(false);
  state::setLoading(false);
  return ok;
}

void finishShowing(const Asset& a, bool fromBuffer) {
  gHaveShown = true;
  gLoadingShown = false;
  if (fromBuffer) {
    gScreenMessage = "";
    fx::run(tft, fx::resolve(fx::fromName(gCfg.transition)));
    if (!keepBuffer()) fb::end();
  }
  if (gCfg.showDate) ui::caption(ui::formatDate(a.date));
  ui::pausedBadge(gPaused);
  overlaysAfterPhoto();
  state::setShowing(a.id, a.date);
  gFailures = 0;
  gNextAt = millis() + gCfg.intervalSec * 1000UL;
}

void recordSkip(const Asset& a, const String& err) {
  // Errors go to the portal only; the screen keeps the last good photo.
  log_w("asset %s: %s", a.id, err.c_str());
  state::setError(String("Skipped ") + a.id + ": " + err);
  state::countSkipped();
  gFailures++;
}

// Next unseen asset, refilling the queue from Immich when it runs out.
// `quiet` (prefetching) leaves the screen and the timer alone on errors.
bool pickFresh(Asset& out, bool quiet) {
  if (gHavePending) {
    out = gPending;
    gHavePending = false;
    return true;
  }
  if (gQueuePos >= gQueueLen) {
    String err;
    gQueuePos = 0;
    if (!immich::fetchBatch(gCfg, gPage, gQueue, kBatchSize, gQueueLen, err)) {
      gQueueLen = 0;
      state::setError("Loading photo list: " + err);
      log_w("fetchBatch: %s", err.c_str());
      if (!quiet) {
        showWaiting();
        gNextAt = millis() + kRetryAfterErrorMs;
      }
      return false;
    }
    if (gQueueLen == 0) {
      state::setError(gCfg.matchOrientation ? "No photos match the screen orientation"
                                            : "No photos found for this selection");
      if (!quiet) {
        showWaiting();
        gNextAt = millis() + kRetryAfterErrorMs * 2;
      }
      return false;
    }
  }
  out = gQueue[gQueuePos++];
  return true;
}

void pushHistory(const Asset& a) {
  gHistory.push_back(a);
  if (gHistory.size() > kHistorySize) gHistory.pop_front();
}

// Decodes the upcoming photo off-screen, skipping unusable previews.
void prefetchNext() {
  if (gHaveReady || gBack > 0 || !fb::active() || !keepBuffer()) return;
  for (int attempt = 0; attempt < kMaxQuickSkips; attempt++) {
    Asset a;
    if (!pickFresh(a, true)) return;
    String err;
    bool aborted, touched, buffered;
    if (loadAsset(a, true, err, aborted, touched, buffered)) {
      gReady = a;
      gHaveReady = true;
      state::setNextReady(true);
      return;
    }
    if (aborted || !buffered) {  // a command wants the loop, or the buffer went away
      gPending = a;
      gHavePending = true;
      return;
    }
    recordSkip(a, err);
  }
}

// Resumes a prefetch that stepped aside, once the connection is free.
uint32_t gPrefetchRetryAt = 0;
void retryPrefetch() {
  if (gHaveReady || !gHavePending || immich::othersWaiting() || millis() - gPrefetchRetryAt < 2000) return;
  gPrefetchRetryAt = millis();
  prefetchNext();
}

// One step of advance(). Returns true when the photo failed cheaply and the
// next one should be tried straight away.
bool advanceOnce(int step, bool requested) {
  gShowingPattern = false;

  // Fast path: the next photo is already decoded.
  if (step > 0 && gBack == 0 && gHaveReady && fb::active()) {
    gHaveReady = false;
    state::setNextReady(false);
    pushHistory(gReady);
    finishShowing(gReady, true);
    prefetchNext();
    return false;
  }

  Asset asset;
  bool fresh = false;
  const size_t prevBack = gBack;
  if (step < 0) {
    if (gBack + 1 >= gHistory.size()) return false;  // nothing older
    gBack++;
    asset = gHistory[gHistory.size() - 1 - gBack];
  } else if (step == 0) {
    if (gHistory.empty()) return advanceOnce(1, false);
    asset = gHistory[gHistory.size() - 1 - gBack];
  } else if (gBack > 0) {
    gBack--;
    asset = gHistory[gHistory.size() - 1 - gBack];
  } else {
    if (!pickFresh(asset, false)) return false;
    fresh = true;
  }

  dropReady(true);  // the buffer is about to be overwritten
  if (requested && step != 0) showLoading(step);
  String err;
  bool aborted, touched, buffered;
  if (loadAsset(asset, false, err, aborted, touched, buffered)) {
    if (fresh) pushHistory(asset);
    finishShowing(asset, buffered);
    prefetchNext();
    return false;
  }
  if (aborted) {
    if (fresh) {
      gPending = asset;
      gHavePending = true;
    }
    return false;  // a pending command takes over
  }

  recordSkip(asset, err);
  // gBack stays moved, so the next step goes past the broken photo instead of
  // retrying it for ever; the redraw is of the one that was on screen.
  if (touched && !gHistory.empty()) {
    // Drawn straight to the panel and failed part way: put the current photo back.
    String redrawErr;
    bool a2, t2, b2;
    const Asset& cur = gHistory[gHistory.size() - 1 - min(prevBack, gHistory.size() - 1)];
    if (loadAsset(cur, false, redrawErr, a2, t2, b2)) {
      if (b2) fx::run(tft, fx::Effect::WipeDown);
      gLoadingShown = false;
    } else if (!a2) {
      log_w("redraw: %s", redrawErr.c_str());
    }
  } else if (gHistory.empty()) {
    showWaiting();
  }
  // A preview rejected at its header costs little, so try the next one right
  // away: otherwise next/prev presses seem to do nothing on a library with
  // many broken previews. Back off once nothing is working.
  if (fresh && !touched && gFailures < kMaxQuickSkips) return true;
  gNextAt = millis() + (gFailures >= kMaxQuickSkips ? kRetryAfterErrorMs : 1000);
  return false;
}

// step: +1 next, -1 previous, 0 redraw the current photo. `requested`: the
// user asked for it, so say so on screen if the photo still has to download.
// A loop, not recursion: each quick skip used to nest another download (and
// TLS handshake) on the 8 KB loop stack.
void advance(int step, bool requested = false) {
  while (advanceOnce(step, requested)) step = 1;
}

// ---------------------------------------------------- album on SD card ----

// Where the slideshow is in the album. Kept in RTC memory, so it carries on
// from the same place after a shutdown.
struct Playlist {
  uint32_t magic;
  uint32_t album;  // crc of the album id
  uint32_t count;  // photos in the album when the order was drawn
  uint32_t pos;    // position in playing order of the photo on screen
  uint32_t seed;   // shuffle of this pass
};
constexpr uint32_t kPlayMagic = 0x504c4131;
RTC_DATA_ATTR Playlist gPlay;

// Seconds on the RTC clock (which keeps counting through deep sleep) of the
// last album check or attempt, for syncHours. Written by both tasks.
RTC_DATA_ATTR volatile uint32_t gLastSyncTime = 0;
void markSynced() { gLastSyncTime = (uint32_t)time(nullptr); }
uint32_t secsSinceSync() { return (uint32_t)time(nullptr) - gLastSyncTime; }
bool syncDue() { return gCfg.syncHours && secsSinceSync() >= gCfg.syncHours * 3600UL; }

// ---- storing task --------------------------------------------------------
//
// A FreeRTOS task on core 1 lists the album and stores its photos on the card
// while the slideshow (loop(), core 1) keeps showing what is already there.
// The slideshow never downloads in this mode; it only reads frames.
//
//   kSyncRun   set by the slideshow while the task may use WiFi and the card
//   kSyncIdle  set by the task whenever it is not mid-download or mid-listing
//
// The slideshow bumps gSyncGen to make the task start over (list the album
// again and retry photos that failed); the task reports which generation it
// has listed and finished.
constexpr EventBits_t kSyncRun = BIT0;
constexpr EventBits_t kSyncIdle = BIT1;
EventGroupHandle_t gSyncEvents;
std::atomic<uint32_t> gSyncGen{1};
std::atomic<uint32_t> gListedGen{0}, gDoneGen{0};
std::atomic<bool> gListChanged{false};  // new album list; the slideshow re-reads it before the task goes on

bool syncRunning() { return xEventGroupGetBits(gSyncEvents) & kSyncRun; }
bool syncListed() { return gListedGen == gSyncGen; }
bool syncComplete() { return gDoneGen == gSyncGen; }
void restartSync() { gSyncGen++; }
void allowSync(bool on) {
  if (on) {
    xEventGroupSetBits(gSyncEvents, kSyncRun);
  } else {
    xEventGroupClearBits(gSyncEvents, kSyncRun);
  }
}

// Stops the task and waits until it has let go of WiFi and the card.
// The task only sees the stop between decoded blocks, and before the first
// one it can be waiting up to ~65 s (30 s for the connection, then connect,
// headers and the JPEG header timeouts). Carrying on before it lets go would
// switch WiFi off or close the card under it, so wait out that worst case.
void stopSync() {
  if (!gSyncEvents) return;
  xEventGroupClearBits(gSyncEvents, kSyncRun);
  if (!(xEventGroupWaitBits(gSyncEvents, kSyncIdle, pdFALSE, pdTRUE, pdMS_TO_TICKS(75000)) & kSyncIdle))
    log_w("storing task did not stop");
}

bool cacheWanted() {
  return cache::mounted() && gCfg.sdCache && gCfg.source == Source::Album && gCfg.sourceId.length() == 36;
}

void checkPlaylist() {
  const uint32_t album = crc32_le(0, (const uint8_t*)gCfg.sourceId.c_str(), gCfg.sourceId.length());
  const uint32_t n = cache::count();
  if (gPlay.magic == kPlayMagic && gPlay.album == album && gPlay.count == n && gPlay.pos < max<uint32_t>(n, 1))
    return;
  gPlay = {kPlayMagic, album, n, 0, esp_random()};
}

// Opens or closes the SD copy to match the settings and the screen size.
void syncCacheState() {
  if (!cacheWanted()) {
    if (cache::isOpen()) {
      stopSync();
      cache::close();
    }
    state::setCache(false, false);
    return;
  }
  if (cache::matches(gCfg.sourceId, tft.width(), tft.height(), gCfg.fill, gCfg.matchOrientation)) return;
  stopSync();
  if (cache::open(gCfg.sourceId, tft.width(), tft.height(), gCfg.fill, gCfg.matchOrientation)) {
    checkPlaylist();
    restartSync();
  }
}

uint32_t mix32(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352d;
  x ^= x >> 15;
  x *= 0x846ca68b;
  x ^= x >> 16;
  return x;
}

// A random permutation of 0..n-1 that needs no memory: a small Feistel
// network over the next even power of two, walking until it lands below n.
size_t shuffled(size_t i, size_t n, uint32_t seed) {
  if (n < 2 || i >= n) return 0;  // i >= n would never come back below n
  int bits = 2;
  while ((1u << bits) < n) bits++;
  if (bits & 1) bits++;
  const int half = bits / 2;
  const uint32_t mask = (1u << half) - 1;
  uint32_t x = i;
  do {
    uint32_t l = x >> half, r = x & mask;
    for (uint32_t round = 0; round < 4; round++) {
      const uint32_t t = l ^ (mix32(r ^ seed ^ (round * 0x9e3779b9u)) & mask);
      l = r;
      r = t;
    }
    x = (l << half) | r;
  } while (x >= n);
  return x;
}

// Album index (oldest first) of the photo at position k (< n) in playing order.
// `n` is the caller's count: the storing task can swap in a shorter album
// list at any time, so it must not be read again here.
size_t slotAt(size_t k, size_t n) {
  if (k >= n) return SIZE_MAX;  // not stored, as far as cache::has() is concerned
  switch (gCfg.order) {
    case Order::Oldest: return k;
    case Order::Newest: return n - 1 - k;
    default: return shuffled(k, n, gPlay.seed);
  }
}

size_t stepPos(size_t k, int dir, size_t n) {
  if (dir > 0) {
    if (++k >= n) {
      k = 0;
      gPlay.seed = esp_random();  // a fresh shuffle each pass
    }
  } else if (dir < 0) {
    k = k == 0 ? n - 1 : k - 1;
  }
  return k;
}

void cacheSkip(size_t idx, const String& err) {
  Asset a{};
  cache::asset(idx, a);
  log_w("asset %s: %s", a.id, err.c_str());
  state::setError(String("Skipped ") + a.id + ": " + err);
  state::countSkipped();
  cache::markFailed(idx);  // not retried until the next pass (syncTask lists the album again)
}

// Next photo to store: the first missing one in playing order after the one
// on screen, so the slideshow rarely has to wait. Runs in the storing task;
// gPlay belongs to the slideshow, but only its position is read here.
bool nextMissing(size_t& idx) {
  const size_t n = cache::count();
  if (n == 0) return false;
  size_t k = gPlay.pos % n;
  for (size_t i = 0; i < n; i++) {
    k = k + 1 >= n ? 0 : k + 1;
    const size_t s = slotAt(k, n);
    if (!cache::has(s) && !cache::failed(s)) {
      idx = s;
      return true;
    }
  }
  return false;
}

// ---- who goes first ----
//
// Heavy work happens one thing at a time, in this order:
//   1. drawing a photo or a message (loop(), core 1)
//   2. the portal (its own task, core 0), above all its Immich requests
//   3. storing the album on the card (syncTask, core 1)
// The storing task runs one priority below the slideshow (see setup() and
// startSyncTask()), so whenever the slideshow has something to do it has
// core 1 to itself, and the storing task decodes while loop() sleeps between
// its passes (it sleeps 10 ms each time round, nearly all of the time).
// What the scheduler can't see is checked by hand: before each download or
// listing, foregroundBusy() (a photo being read from the card, the portal in
// use or wanting the one Immich connection); while one runs, abortStoring()
// (give the connection up at once, pause for the card).

constexpr uint32_t kPortalQuietMs = 2000;  // no new download this soon after any portal request,
// or after the portal last used the Immich connection. Long enough to cover
// one page action's requests back to back, short enough that the thumbnail
// the open portal fetches after each new photo doesn't cost every slide
// several seconds of storing (it was 4 s).
constexpr uint32_t kNetQuietMs = 1500;

bool recent(uint32_t at, uint32_t ms) { return at && since(at) < ms; }

// Why the storing task should not start a download (or listing) now, or
// nullptr when it may. The reason goes in the log.
const char* foregroundBusy() {
  if (cache::reading()) return "photo being drawn";
  if (immich::othersWaiting()) return "portal waiting for Immich";
  if (recent(immich::lastForegroundUse(), kNetQuietMs)) return "portal used Immich";
  if (recent(portal::lastActivity(), kPortalQuietMs)) return "portal request";
  return nullptr;
}

// Why the last download gave way, for the log. Storing task only.
const char* gGaveWayFor = "";

// Decoder callback in the storing task, between blocks and while waiting for
// data. The portal waiting for the connection, or a stop, ends the download
// at once (it is fetched again later). A photo being drawn from the card only
// pauses it: the decoder is mid-photo, and the card serves one at a time.
bool abortStoring() {
  for (;;) {
    if (!syncRunning()) {
      gGaveWayFor = "told to stop";
      return true;
    }
    if (immich::othersWaiting()) {
      gGaveWayFor = "portal wants Immich";
      return true;
    }
    if (!cache::reading()) return false;
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// Polled per photo while listing the album: stops only when told to. (The
// portal gets its turn between pages; restarting a long listing for it
// would never finish.)
bool abortListing() {
  while (cache::reading() && syncRunning()) vTaskDelay(pdMS_TO_TICKS(5));
  return !syncRunning();
}

// Idle for a while, available to stopSync() throughout.
void syncRest(uint32_t ms) {
  xEventGroupSetBits(gSyncEvents, kSyncIdle);
  vTaskDelay(pdMS_TO_TICKS(ms));
}

void syncTask(void*) {
  immich::markBackground();
  int listFailures = 0;
  // After a listing gave up: list generation `relistGen` again at `relistAt`.
  constexpr uint32_t kRelistMinMs = 2 * 60 * 1000, kRelistMaxMs = 60 * 60 * 1000;
  uint32_t relistGen = 0, relistAt = 0, relistWaitMs = kRelistMinMs;
  // After a pass that left photos unstored: the same, so they are tried again
  // (a damaged preview can be regenerated in Immich, a server can come back)
  // without waiting for the next scheduled check, which a frame on USB never
  // gets. Its own pause, growing while photos keep failing.
  uint32_t retryWaitMs = kRelistMinMs;
  String skipWhy;  // why the last photo was skipped, for the summary at the end of a pass
  size_t laterIdx = SIZE_MAX;  // the photo that last failed for a reason worth retrying
  int laterTries = 0;
  // Photos in a row given up on for the server's or network's sake ("later").
  // A few of those and the server is away: the pass ends and is tried again
  // after a pause, rather than working through the whole album at up to
  // ~20 s a photo (which kept a power-saver album check online all that time).
  constexpr int kLaterRunMax = 3;
  int laterRun = 0;
  // For the log: when the last download ended (so the gap before the next
  // one is visible), and how much of that gap was spent giving way, to what.
  uint32_t idleFrom = millis(), heldMs = 0;
  const char* heldBy = "";
  for (;;) {
    xEventGroupSetBits(gSyncEvents, kSyncIdle);
    xEventGroupWaitBits(gSyncEvents, kSyncRun, pdFALSE, pdTRUE, portMAX_DELAY);
    xEventGroupClearBits(gSyncEvents, kSyncIdle);
    // stopSync() may have cleared kSyncRun while we woke; it only waits for
    // kSyncIdle, so check again now that we have claimed it.
    if (!syncRunning() || !cache::isOpen()) continue;
    if (gListChanged) {
      syncRest(50);  // the slideshow re-reads the list first
      continue;
    }

    if (const char* why = foregroundBusy()) {  // a photo being drawn, or the portal first
      const uint32_t t = millis();
      syncRest(100);
      heldMs += millis() - t;
      heldBy = why;
      continue;
    }
    const uint32_t gen = gSyncGen;
    if (gListedGen != gen) {
      const AppConfig cfg = config::get();
      String err;
      bool changed = false;
      if (cache::refresh(cfg, changed, err, abortListing)) {
        listFailures = 0;
        laterRun = 0;
        relistWaitMs = kRelistMinMs;
        cache::clearFailed();  // new session: try them again
        markSynced();
        if (changed) gListChanged = true;
        gListedGen = gen;
      } else if (syncRunning()) {
        state::setError("Loading the album: " + err);
        log_w("album list: %s", err.c_str());
        if (++listFailures >= 3) {  // the server is away; play what's stored and try again later
          listFailures = 0;
          markSynced();
          gListedGen = gen;
          gDoneGen = gen;
          // On battery the next scheduled check tries again, but a frame on
          // USB stays online and never gets one: list again after a pause,
          // twice as long each time the server is still away.
          relistGen = gen;
          relistAt = millis() + relistWaitMs;
          log_w("album list: giving up for %lu s", (unsigned long)(relistWaitMs / 1000));
          relistWaitMs = min<uint32_t>(relistWaitMs * 2, kRelistMaxMs);
        } else {
          syncRest(kRetryAfterErrorMs);
        }
      }
      idleFrom = millis();  // count the next gap from the end of the listing
      heldMs = 0;
      continue;
    }
    if (gDoneGen == gen) {
      // Only if nothing restarted the sync meanwhile (going online, a new
      // album, Reload), which lists again anyway.
      if (relistGen == gen && (int32_t)(millis() - relistAt) >= 0) {
        relistGen = 0;
        uint32_t expected = gen;
        gSyncGen.compare_exchange_strong(expected, gen + 1);
        continue;
      }
      syncRest(500);
      continue;
    }

    size_t idx;
    if (!nextMissing(idx)) {
      const cache::Info ci = cache::info();
      Serial.printf("[cache] album done: %u of %u stored, %u failed\n", (unsigned)ci.cached, (unsigned)ci.total,
                    (unsigned)ci.failed);
      if (ci.failed && relistGen != gen) {
        // One line for the portal that says how many and why, rather than
        // only the last photo's id; the failed ones are not given up on.
        state::setError(String(ci.failed) + " of " + String(ci.total) + " photos could not be stored (last: " +
                        skipWhy + "); trying them again in " + String(retryWaitMs / 60000) + " min");
        Serial.printf("[cache] trying the %u failed photos again in %lu s\n", (unsigned)ci.failed,
                      (unsigned long)(retryWaitMs / 1000));
        relistGen = gen;
        relistAt = millis() + retryWaitMs;
        retryWaitMs = min<uint32_t>(retryWaitMs * 2, kRelistMaxMs);
      } else if (!ci.failed) {
        retryWaitMs = kRelistMinMs;
      }
      gDoneGen = gen;
      continue;
    }
    const AppConfig cfg = config::get();
    String err;
    state::setLoading(true);
    const uint32_t t0 = millis();
    // One line per attempt: which photo, how long since the last attempt
    // ended and how much of that was spent giving way (and to what), then
    // the outcome. A long "after" with little "gave way" means the task
    // was not getting the CPU or the album was being listed; a clean
    // "failed" is the server's preview, not the frame.
    char lead[128];
    snprintf(lead, sizeof(lead), "[cache] photo %u (after %lu ms idle, %lu ms giving way%s%s): ", (unsigned)idx,
             (unsigned long)(t0 - idleFrom), (unsigned long)heldMs, heldMs ? " to " : "", heldMs ? heldBy : "");
    gGaveWayFor = "album changed";
    cache::StoreTimes tm;
    const cache::Stored res = cache::store(cfg, idx, abortStoring, err, &tm);
    state::setLoading(false);
    const unsigned long took = millis() - t0;
    switch (res) {
      case cache::Stored::Ok: {
        const cache::Info ci = cache::info();
        Serial.printf("%sstored %u/%u in %lu ms (request %lu, download+decode %lu, card %lu)\n", lead, (unsigned)ci.cached,
                      (unsigned)ci.total, took, (unsigned long)tm.requestMs, (unsigned long)tm.bodyMs,
                      (unsigned long)tm.writeMs);
        if (idx == laterIdx) laterIdx = SIZE_MAX;
        laterRun = 0;
        break;
      }
      case cache::Stored::Aborted:
        Serial.printf("%sgave way after %lu ms (%s); fetched again later\n", lead, took, gGaveWayFor);
        syncRest(300);
        break;
      case cache::Stored::Later: {
        // Not the photo's fault: try it again after a rest, longer each time,
        // and only give up on it (for this session) after a few goes. In
        // power saver the frame is online only for this check, on battery:
        // one go, no rest.
        const int tries = gSaverOn ? 1 : 3;
        if (idx != laterIdx) {
          laterIdx = idx;
          laterTries = 0;
        }
        if (++laterTries >= tries) {
          Serial.printf("%sskipped after %d tries (%lu ms): %s\n", lead, laterTries, took, err.c_str());
          cacheSkip(idx, err);
          skipWhy = err;
          laterIdx = SIZE_MAX;
          if (++laterRun >= kLaterRunMax) {
            // Ends the pass the way a listing that gave up does; the photos
            // skipped and those not tried yet are tried after the relisting.
            laterRun = 0;
            state::setError("Photos could not be fetched (last: " + err + "); trying again in " +
                            String(retryWaitMs / 60000) + " min");
            Serial.printf("[cache] %d photos in a row failed (server or network): pass ended, again in %lu s\n",
                          kLaterRunMax, (unsigned long)(retryWaitMs / 1000));
            relistGen = gen;
            relistAt = millis() + retryWaitMs;
            retryWaitMs = min<uint32_t>(retryWaitMs * 2, kRelistMaxMs);
            gDoneGen = gen;
          }
        } else {
          Serial.printf("%stry %d of 3 failed after %lu ms: %s; again in %d s\n", lead, laterTries, took,
                        err.c_str(), laterTries * 5);
          syncRest(laterTries * 5000);
        }
        break;
      }
      case cache::Stored::Failed:
        Serial.printf("%sfailed after %lu ms, skipped: %s\n", lead, took, err.c_str());
        cacheSkip(idx, err);
        skipWhy = err;
        laterRun = 0;  // the server answered
        break;
    }
    idleFrom = millis();
    heldMs = 0;
    heldBy = "";
  }
}

// The slideshow (Arduino's loop task) runs above the storing task, which
// runs above the idle task. Both on core 1.
constexpr UBaseType_t kSlideshowPriority = 2, kStorePriority = 1;

void startSyncTask() {
  gSyncEvents = xEventGroupCreate();
  xEventGroupSetBits(gSyncEvents, kSyncIdle);
  // Stack covers a TLS handshake plus the JSON of an album page.
  // Core 1, next to the slideshow, which sleeps most of the time: the task
  // gets nearly the whole core for decoding, and WiFi and the portal keep
  // core 0 to themselves. (Only core 0's idle task is watchdog-checked.)
  // Priority 1, below the slideshow (raised to 2 in setup()): at the same
  // priority the two took turns, and decoding or a TLS handshake here halved
  // the speed a photo was drawn. Not priority 0, though: that is the idle
  // task's level, so the two time-sliced core 1 and the idle task halts the
  // CPU until the next interrupt each time it runs, which took a large share
  // of the core away from decoding and made every wait for network data
  // (1 ms sleeps) last up to a tick longer. Mutexes lend it the priority of
  // whoever waits for it, so a card write or the connection it holds is
  // still let go of promptly.
  xTaskCreatePinnedToCore(syncTask, "store", 12288, nullptr, kStorePriority, nullptr, 1);
}

void showCacheWaiting() {
  if (gHaveShown) return;
  if (gOffline) {
    showMessageOnce("No photos stored yet", "Press BOOT to go online");
  } else {
    showWaiting();
  }
}

// Like advance(), for the album on the card: shows only photos already
// stored. While the rest are still being stored it waits for the next one
// rather than wrapping round to the start.
void cacheAdvance(int step, bool requested = false) {
  gShowingPattern = false;
  const size_t n = cache::count();
  const bool storing = !gOffline && !syncComplete();
  if (n == 0) {
    showCacheWaiting();
    gNextAt = millis() + (storing ? 2000 : kRetryAfterErrorMs);
    return;
  }
  if (gPlay.pos >= n) gPlay.pos = 0;
  // Waiting at the end of the order only makes sense while photos are still
  // to come (not yet tried this pass, and not failed). A scheduled re-check
  // of a stored album used to hold the last photo on screen until the pass
  // was over; a retry of failed photos now holds only while they are tried.
  const cache::Info ci = cache::info();
  const bool more = storing && ci.cached + ci.failed < ci.total;
  size_t k = gPlay.pos;
  int dir = step;
  for (size_t tries = 0; tries < n; tries++) {
    if (dir > 0 && more && gHaveShown && k + 1 >= n) break;  // the rest are on their way
    if (dir != 0) k = stepPos(k, dir, n);
    dir = dir == 0 ? 1 : dir;  // a redraw falls forward past photos it can't show
    const size_t idx = slotAt(k, n);
    if (!cache::has(idx)) continue;
    String err;
    // Redraws go straight up; new photos get the transition.
    const fx::Effect effect = step == 0 ? fx::Effect::None : fx::resolveRows(fx::fromName(gCfg.transition));
    if (cache::show(tft, idx, err, effect)) {
      Asset a{};
      cache::asset(idx, a);
      gPlay.pos = k;
      gNoticeUntil = 0;
      gScreenMessage = "";
      gHaveShown = true;
      gLoadingShown = false;
      if (gCfg.showDate) ui::caption(ui::formatDate(a.date));
      ui::pausedBadge(gPaused);
      overlaysAfterPhoto();
      state::setShowing(a.id, a.date);
      gFailures = 0;
      gNextAt = millis() + gCfg.intervalSec * 1000UL;
      return;
    }
    log_w("show %u: %s", (unsigned)idx, err.c_str());
  }
  if (gHaveShown && storing) {
    // Keep the photo on screen and look again shortly.
    if (requested && step != 0) showLoading(step);
    gNextAt = millis() + 2000;
    return;
  }
  showCacheWaiting();
  gNextAt = millis() + (storing ? 2000 : kRetryAfterErrorMs);
}

void redraw() {
  if (cache::isOpen()) {
    cacheAdvance(0);
  } else {
    advance(0);
  }
}

// Keeps the charge bar and the IP label in step: drawn or updated over the
// photo, and taken away (by repainting the photo from the card) when the
// charger is pulled or the frame goes offline. The IP is checked every time
// round, so it is gone before the power saver sleeps with the photo up. A
// streamed photo keeps a stale overlay until the next one rather than
// downloading again.
void updateOverlays() {
  if (!gHaveShown || gApMode || gShowingPattern || gScreenMessage.length()) return;
  bool repaint = false;

  const uint32_t ip = ipWanted();
  if (ip != gIpShown) {
    const String text = ipText(ip);
    if (ip && text.length() >= ipText(gIpShown).length()) {  // covers the old one
      ui::cornerLabel(text);
      gIpShown = ip;
    } else {
      repaint = true;
    }
  }

  static uint32_t lastCheck = 0;
  if (since(lastCheck) >= 2000) {
    lastCheck = millis();
    int pct;
    if (chargeBarWanted(pct)) {
      if (pct != gChargeBarPct) {
        ui::chargeBar(pct);
        gChargeBarPct = pct;
      }
    } else if (gChargeBarPct >= 0) {
      repaint = true;
    }
  }

  if (!repaint || gNoticeUntil) return;  // a notice up: wait until it has gone
  gChargeBarPct = -1;
  gIpShown = 0;
  if (!cache::isOpen()) return;
  const uint32_t due = gNextAt;
  cacheAdvance(0);  // draws whichever overlays are still wanted
  gNextAt = due;
}

// ------------------------------------------------------------- power ----

constexpr uint32_t kNoticeMs = 6000;

// "Battery 82% - charging", or "" without a battery.
String batteryLine() {
  const power::Battery b = power::battery();
  if (!board::kHasBattery || b.state == power::BatteryState::None || b.percent < 0) return "";
  String s = "Battery " + String(b.percent) + "%";
  if (b.state == power::BatteryState::Charging) s += " - charging";
  else if (b.state == power::BatteryState::Full) s += " - full";
  return s;
}

// Says on screen that the portal is reachable, and where.
void showOnlineBadge() {
  if (!gHaveShown || gApMode || WiFi.status() != WL_CONNECTED) return;
  gLoadingShown = true;  // the next photo paints over it
  ui::notice("Web portal online", "http://" + WiFi.localIP().toString(), "http://" + gCfg.hostname + ".local",
             batteryLine());
  gNoticeUntil = millis() + kNoticeMs;
  if (!gNoticeUntil) gNoticeUntil = 1;
}

void showBatteryNotice() {
  const power::Battery b = power::battery();
  String title, l1, l2;
  if (!board::kHasBattery || b.state == power::BatteryState::None) {
    title = "No battery";
    l1 = "Running on USB power";
  } else {
    title = "Battery " + (b.percent >= 0 ? String(b.percent) + "%" : String("?"));
    l1 = String(b.volts, 2) + " V";
    if (b.state == power::BatteryState::Charging) l2 = "Charging";
    else if (b.state == power::BatteryState::Full) l2 = "Full, on USB power";
    else if (b.state == power::BatteryState::Discharging) l2 = "On battery";
  }
  gLoadingShown = true;  // the next photo paints over it
  ui::notice(title, l1, l2);
  gNoticeUntil = (millis() + kNoticeMs) | 1;
}

// Takes the notice down again: a stored photo redraws in a moment. A
// streamed one would need downloading again, so it waits for the next photo.
void expireNotice() {
  if (!gNoticeUntil || (int32_t)(millis() - gNoticeUntil) < 0) return;
  gNoticeUntil = 0;
  if (!cache::isOpen() || !gHaveShown) return;
  const uint32_t due = gNextAt;
  cacheAdvance(0);
  gNextAt = due;  // a redraw doesn't restart the photo's time
}

void wifiOff() {
  if (WiFi.getMode() == WIFI_OFF) return;
  MDNS.end();
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
}

void goOffline(const char* why) {
  if (gOffline || gApMode) return;
  Serial.printf("[wifi] going offline: %s\n", why);
  stopSync();
  wifiOff();
  gOffline = true;
  gUserOnline = false;
  if (!syncListed()) markSynced();  // the next scheduled check counts from now
  state::setAp(false, "");
}

// Brings WiFi back for the portal and an album check. `user`: BOOT was
// pressed, so open the setup network if the saved one can't be joined.
void goOnline(bool user) {
  if (user) {
    gOnlineSince = millis();
    gUserOnline = true;
  }
  if (!gOffline) {
    if (user) showOnlineBadge();  // already online: just say where
    return;
  }
  Serial.printf("[wifi] going online (%s)\n", user ? "BOOT" : "album check");
  gOnlineTriedAt = max<uint32_t>(millis(), 1);
  const bool ok = gCfg.wifiSsid.length() && connectStation(gCfg, gHaveShown);
  if (ok) {
    gRetryMs = kRetryMs;
    gWifiDownAt = 0;
    gOffline = false;
    restartSync();
    state::setAp(false, WiFi.localIP().toString());
    startMdns(gCfg);
    showOnlineBadge();
    return;
  }
  if (user || cache::info().cached == 0) {
    gOffline = false;
    startAccessPoint(gCfg);
    portal::setApMode(true);
    return;
  }
  wifiOff();  // try again at the next scheduled check
  markSynced();
  gRetryMs = min(gRetryMs * 2, kRetryMaxMs);
  if (gHaveShown) {  // clear the "Connecting" notice, keeping the photo's time
    const uint32_t due = gNextAt;
    cacheAdvance(0);
    gNextAt = due;
  }
}

// Back to the stored album once it is complete and the portal has gone quiet.
void maybeGoOffline() {
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected) {
    gWifiDownAt = 0;
  } else if (!gWifiDownAt) {
    gWifiDownAt = millis() | 1;
  }
  if (cache::info().cached == 0 || portal::setupActive()) return;
  if (connected && !gSaverOn) return;  // power saver off: stay online, portal up
  if (!connected && !gSaverOn && since(gWifiDownAt) < kWifiLostMs) return;  // may be back in a moment
  if (connected && !syncComplete()) return;  // still storing
  if (gUserOnline && since(gOnlineSince) < kOnlineIdleMs) return;  // BOOT was pressed to use the portal
  if (portal::lastActivity() && since(portal::lastActivity()) < kPortalIdleMs) return;  // in use
  goOffline(connected ? "album stored" : "WiFi lost");
}

// The setup network was opened (BOOT with the saved WiFi out of reach) but
// nobody joined it: give up and play the stored album.
void maybeLeaveAp() {
  if (!cache::isOpen() || cache::info().cached == 0 || portal::setupActive()) return;
  if (WiFi.softAPgetStationNum() > 0) gApStartedAt = millis();
  if (min(since(gApStartedAt), since(portal::lastActivity())) < kApIdleMs) return;
  Serial.println("[wifi] setup network unused; back to the stored album");
  WiFi.softAPdisconnect(true);
  gApMode = false;
  portal::setApMode(false);
  wifiOff();
  gOffline = true;
  markSynced();
  state::setAp(false, "");
  gHaveShown = false;
  gNextAt = millis();
}

bool inputBusy() {
  return since(gLastInputAt) < kInputQuietMs || gBootTapAt || gBtnBoot.down || gBtnBoot.raw || gBtn1.down || gBtn2.down ||
         gTouchDown || gTouchCandidate || state::peek() != state::Cmd::None;
}

// ------------------------------------------------------- power saver ----

// Kept through deep sleep: when the next photo is due (RTC clock, ms) and
// whether the slideshow is paused.
RTC_DATA_ATTR int64_t gNextDueMs = 0;
RTC_DATA_ATTR bool gSaverPaused = false;

int64_t wallMs() {
  timeval tv;
  gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

bool cacheUsable() { return cache::isOpen() && cache::info().cached > 0; }

// Deep sleep with the photo on screen until the next photo, the next album
// check, BOOT or a touch.
[[noreturn]] void sleepUntilNextPhoto() {
  uint32_t ms = 0;  // 0 = no timer
  if (!gPaused) ms = max<int32_t>((int32_t)(gNextAt - millis()), 50);
  if (gCfg.syncHours) {
    const uint32_t syncSecs = gCfg.syncHours * 3600UL, done = secsSinceSync();
    const uint32_t toSync = done < syncSecs ? (syncSecs - done) * 1000 : 50;
    ms = ms ? min(ms, toSync) : toSync;
  }
  gNextDueMs = wallMs() + (int32_t)(gNextAt - millis());
  gSaverPaused = gPaused;
  stopSync();
  wifiOff();
  power::noteSleepLevel();  // the wake-up compares its own WiFi-off reading with this one
  power::saverSleep(ms, true);
}

// Offline in the loop: once nothing needs the chip awake, sleep.
void offlineIdle() {
  if (syncDue()) return goOnline(false);
  if (inputBusy() || gNoticeUntil) {  // a press being read, or a notice up
    delay(10);
    return;
  }
  if (!gPaused && (int32_t)(gNextAt - millis()) <= 0) return;  // the loop shows the next photo first
  if (!gSaverOn) {
    // Power saver off: no sleep. Back online now, then every few minutes
    // while the WiFi can't be joined.
    if (!gOnlineTriedAt || since(gOnlineTriedAt) >= gRetryMs) return goOnline(false);
    delay(10);
    return;
  }
  sleepUntilNextPhoto();
}

// BOOT (or the portal's button) with power saver off: WiFi off now and power
// saver from here on.
void enterSaver(const char* why = "power saver (BOOT)") {
  if (!cacheUsable()) {
    showOnlineBadge();  // nothing stored to play offline: stay online
    return;
  }
  Serial.println("[power] power saver on");
  setSaver(true);
  if (gApMode) {
    WiFi.softAPdisconnect(true);
    gApMode = false;
    portal::setApMode(false);
  }
  goOffline(why);
  gOffline = true;
  if (gHaveShown) {
    ui::notice("Power saver on", "WiFi off - press BOOT to turn it off");
    delay(1500);
    const uint32_t due = gNextAt;
    cacheAdvance(0);
    gNextAt = due;
  } else {
    gNextAt = millis();
  }
}

// BOOT with power saver on: off again, and online with the portal for good.
void leaveSaver() {
  Serial.println("[power] power saver off");
  setSaver(false);
  goOnline(true);  // already online (an album check): just says where
}

[[noreturn]] void powerOff() {
  Serial.println("[power] shutting down");
  stopSync();
  wifiOff();
  cache::close();
  tft.fillScreen(TFT_BLACK);
  tft.writecommand(0x28);  // DISPOFF
  tft.writecommand(0x10);  // SLPIN: the panel drops to microamps
  delay(120);
  power::shutdown();
}

[[noreturn]] void shutdownNow() {
  gScreenMessage = "";
  ui::message("Shutting down", "Press BOOT to start again");
  while (digitalRead(kPinBoot) == LOW) delay(10);  // a held button would wake it at once
  delay(300);
  powerOff();
}

// ---- battery protection ----
constexpr int kLowBatteryPct = 5;
RTC_DATA_ATTR uint8_t gLowStrikes = 0;  // low readings in a row (WiFi bursts dip the cell briefly)
uint32_t gLastBatteryCheck = 0;

// Nearly flat and not on the charger. Decided on the same level the screen
// and portal show, so it never shuts down at a level it isn't showing. That
// level is smoothed but follows a falling cell within ~20 s (it holds back
// only rises), a few low readings in a row are needed, and every start or
// wake-up reads the cell with WiFi still off.
// A worn or nearly empty cell can be noisy enough to read as "no cell"; a
// charger hunting with no cell sits near 4.2 V, so "no cell" with a low raw
// voltage is a flat battery, not USB.
constexpr float kNoCellFlatV = 3.4f;
// Below this (smoothed) it is flat whatever the state says: a cell that is
// really on the charger reads above it, the charge current lifting it, so a
// "charging" picked up by mistake can't keep a flat cell running.
constexpr float kFlatFloorV = 3.30f;
bool batteryCritical(int& pct) {
  if (!board::kHasBattery) return false;
  const power::Battery b = power::battery();
  pct = b.percent;
  if (b.state == power::BatteryState::None) {
    pct = 0;
    return b.volts > 0 && b.volts < kNoCellFlatV;
  }
  if (b.volts > 0 && b.volts < kFlatFloorV && b.state != power::BatteryState::Full) {
    pct = max(pct, 0);
    return true;
  }
  return b.percent >= 0 && b.percent < kLowBatteryPct && b.state != power::BatteryState::Charging &&
         b.state != power::BatteryState::Full;
}

// The charge-me screen for a few seconds, then off. BOOT then shows it
// again until the charger is connected.
[[noreturn]] void lowBatteryOff(int pct) {
  Serial.printf("[power] battery at %d%%: shutting down\n", pct);
  gLowStrikes = 0;
  stopSync();
  wifiOff();
  ui::lowBattery(pct);
  delay(3000);
  powerOff();
}

// `strikes`: low readings in a row needed before shutting down.
void checkBattery(int strikes) {
  int pct = -1;
  if (!batteryCritical(pct)) {
    gLowStrikes = 0;
    return;
  }
  log_w("battery low: %d%% (%u)", pct, gLowStrikes + 1);
  if (++gLowStrikes >= strikes) lowBatteryOff(pct);
}

// ---- woken from power saver ----

// What a touch did, read straight after waking (the finger is often still down).
// Same thirds as pollTouch(). A tap so short it is gone before the chip is
// running again can't be located; it counts as "next".
void touchWake() {
  uint16_t rx = 0, ry = 0;
  bool located = false;
  for (const uint32_t t0 = millis(); since(t0) < 250 && !located; delay(10)) located = readTouch(rx, ry);
  TouchZone zone = TouchZone::Next;
  if (located) {
    zone = touchZone(rx, ry, "wake");
  } else {
    Serial.println("[touch] wake: finger already lifted, next");
  }
  if (zone == TouchZone::Prev) {
    cacheAdvance(-1, true);
  } else if (zone == TouchZone::Pause) {
    gPaused = !gPaused;
    state::setPaused(gPaused);
    ui::pausedBadge(gPaused);
    if (!gPaused) gNextAt = millis() + 1500;
  } else {
    cacheAdvance(1, true);
  }
  // Wait for the finger to lift, so the touch doesn't wake us straight away.
  for (const uint32_t t0 = millis(); since(t0) < 2000 && digitalRead(board::kPinTouchIrq) == LOW;) delay(10);
}

// What the BOOT press that woke the frame from power saver was. Read by
// readWakePress() first thing in setup(), before the settings, the panel and
// the card are started (400-800 ms): read after them, as it used to be, a
// quick double tap was over before anyone looked, and turned the power saver
// off instead of showing the battery.
enum class WakePress : uint8_t { Tap, DoubleTap, Hold };
WakePress gWakePress = WakePress::Tap;

// The second tap of a double tap counts until 400 ms after the first is let
// go, and in any case until this long after the chip woke (millis() starts
// at the wake-up, give or take the ~0.1-0.2 s the chip takes to boot): the
// first tap is often over before the chip is running, so "after it was let
// go" can't be timed. So a double tap from sleep should be two quick taps,
// the second within about a second of the first; a slower second tap wakes
// the frame (power saver off) and is then a tap of its own.
constexpr uint32_t kWakeDoubleTapMs = 900;

void readWakePress() {
  // Held from the wake-up: shut down (millis() counts from about the press).
  while (digitalRead(kPinBoot) == LOW) {
    if (millis() >= kShutdownHoldMs) {
      gWakePress = WakePress::Hold;
      return;
    }
    delay(10);
  }
  delay(30);  // the contacts bounce on release; that isn't a second tap
  const uint32_t until = max<uint32_t>(millis() + kDoubleTapMs, kWakeDoubleTapMs);
  while ((int32_t)(millis() - until) < 0) {
    if (digitalRead(kPinBoot) == LOW) {
      gWakePress = WakePress::DoubleTap;
      while (digitalRead(kPinBoot) == LOW) delay(10);
      return;
    }
    delay(5);
  }
  gWakePress = WakePress::Tap;
}

// Woken from power saver: the photo is still on screen and WiFi is off. Does
// what woke the frame and sleeps again. Returns only to go online: true for
// a BOOT press (power saver now off), false for the scheduled album check.
bool saverWakeup(power::Boot boot) {
  gOffline = true;
  gHaveShown = true;
  gPaused = gSaverPaused;
  state::setPaused(gPaused);
  gNextAt = millis() + (uint32_t)max<int64_t>(0, gNextDueMs - wallMs());

  if (boot == power::Boot::SaverButton) {
    // Hold: shut down. Double tap: battery. Single tap: power saver off, online.
    // (Already read, see readWakePress().)
    if (gWakePress == WakePress::Hold) shutdownNow();
    if (gWakePress == WakePress::Tap) {
      Serial.println("[power] power saver off");
      setSaver(false);
      return true;
    }
    showBatteryNotice();
    delay(kNoticeMs);
    const uint32_t due = gNextAt;
    cacheAdvance(0);
    gNextAt = due;
  } else if (boot == power::Boot::SaverTouch) {
    touchWake();
  }

  if (syncDue()) return false;
  if (!gPaused && (int32_t)(millis() - gNextAt) >= 0) cacheAdvance(1);
  sleepUntilNextPhoto();
}

// Loop body while the album plays from the SD card.
void cacheLoop() {
  const bool connected = !gOffline && WiFi.status() == WL_CONNECTED;
  // The worker also schedules retries after a completed pass.
  if (syncRunning() != connected) allowSync(connected);
  state::setCache(true, connected && !syncComplete());
  if (gListChanged) {  // the storing task has a new album list
    checkPlaylist();
    gListChanged = false;
  }
  expireNotice();

  if (!gPaused && (int32_t)(millis() - gNextAt) >= 0) {
    cacheAdvance(gHaveShown ? 1 : 0);
  } else if (gOffline) {
    offlineIdle();
    return;
  } else {
    maybeGoOffline();
    // Power saver off: the frame never goes offline, so the scheduled album
    // check (which otherwise comes with going online) is started here. The
    // listing marks the time, when it succeeds and when it gives up, so this
    // fires once per period.
    if (connected && !gOffline && syncComplete() && syncDue()) {
      Serial.println("[cache] scheduled album check");
      restartSync();
    }
    if (connected && syncComplete()) maybeRoam(gCfg);  // a scan would stall a download
  }
  delay(gOffline ? 0 : 10);
}

// TFT_eSPI's private validTouch(): a press firm enough, and two samples close together.
bool steadyTouch(uint16_t& x, uint16_t& y, uint16_t threshold) {
  uint16_t z1 = 1, z2 = 0;
  while (z1 > z2) {  // wait for the pressure to stop rising
    z2 = z1;
    z1 = tft.getTouchRawZ();
    delay(1);
  }
  if (z1 <= threshold) return false;
  uint16_t x1, y1, x2, y2;
  tft.getTouchRaw(&x1, &y1);
  delay(1);
  if (tft.getTouchRawZ() <= threshold) return false;
  delay(2);
  tft.getTouchRaw(&x2, &y2);
  if (abs(x1 - x2) > 20 || abs(y1 - y2) > 20) return false;
  x = x1;
  y = y1;
  return true;
}

// TFT_eSPI::calibrateTouch() with a time limit. That one waits forever for
// each corner, so started from the portal with nobody at the frame it held
// the slideshow loop (and every queued command, even Reboot) for good.
// Same corners, sampling and parameter layout (see touchToScreen()).
bool runTouchCalibration(uint16_t params[5]) {
  constexpr uint32_t kCornerTimeoutMs = 20000;
  constexpr uint16_t kThreshold = 350 / 2;  // TFT_eSPI's Z_THRESHOLD/2: corners are less sensitive
  constexpr int kSize = 15;
  const int w = tft.width(), h = tft.height();
  // Up left, bottom left, up right, bottom right: (corner x, corner y, inward x, inward y).
  const int corners[4][4] = {{0, 0, kSize, kSize}, {0, h - 1, kSize, h - 1 - kSize},
                             {w - 1, 0, w - 1 - kSize, kSize}, {w - 1, h - 1, w - 1 - kSize, h - 1 - kSize}};
  int32_t v[8] = {0};
  for (int i = 0; i < 4; i++) {
    tft.fillScreen(TFT_BLACK);
    const int cx = corners[i][0], cy = corners[i][1], ix = corners[i][2], iy = corners[i][3];
    tft.drawLine(cx, cy, ix, iy, TFT_MAGENTA);
    tft.drawLine(cx, cy, ix, cy, TFT_MAGENTA);
    tft.drawLine(cx, cy, cx, iy, TFT_MAGENTA);
    if (i > 0) delay(1000);  // time to lift the finger
    for (int j = 0; j < 8; j++) {
      uint16_t x, y;
      const uint32_t t0 = millis();
      while (!steadyTouch(x, y, kThreshold)) {
        if (since(t0) > kCornerTimeoutMs) return false;
        delay(5);
      }
      v[i * 2] += x;
      v[i * 2 + 1] += y;
    }
    v[i * 2] /= 8;
    v[i * 2 + 1] /= 8;
  }
  int32_t x0, x1, y0, y1;
  const bool rotate = abs(v[0] - v[2]) > abs(v[1] - v[3]);  // touch and panel axes swapped
  if (rotate) {
    x0 = (v[1] + v[3]) / 2, x1 = (v[5] + v[7]) / 2, y0 = (v[0] + v[4]) / 2, y1 = (v[2] + v[6]) / 2;
  } else {
    x0 = (v[0] + v[2]) / 2, x1 = (v[4] + v[6]) / 2, y0 = (v[1] + v[5]) / 2, y1 = (v[3] + v[7]) / 2;
  }
  const bool invX = x0 > x1, invY = y0 > y1;
  if (invX) std::swap(x0, x1);
  if (invY) std::swap(y0, y1);
  x1 -= x0;
  y1 -= y0;
  params[0] = x0 ? x0 : 1;
  params[1] = x1 ? x1 : 1;
  params[2] = y0 ? y0 : 1;
  params[3] = y1 ? y1 : 1;
  params[4] = rotate | (invX << 1) | (invY << 2);
  return true;
}

void calibrateTouch() {
  gScreenMessage = "";
  ui::message("Touch calibration", "Touch each corner arrow as it appears");
  delay(1500);
  AppConfig cfg = config::get();
  uint16_t cal[5];
  if (!runTouchCalibration(cal)) {
    ui::message("Calibration cancelled", "No touch for 20 s", "Run it again from the portal");
    delay(2000);
    redraw();
    return;
  }
  memcpy(cfg.touchCal, cal, sizeof(cal));
  cfg.touchCalValid = true;
  config::tagTouchCal(cfg, tft.getRotation());  // so it still fits after a rotation change
  loadTouchCal(cfg);
  config::set(cfg);
  gCfgVersion = config::version();  // nothing else changed
  gCfg = cfg;
  ui::message("Calibrated", "Left: prev  Mid: pause  Right: next");
  delay(1500);
  redraw();
}

void handleCommands() {
  for (state::Cmd cmd = state::take(); cmd != state::Cmd::None; cmd = state::take()) {
    switch (cmd) {
      case state::Cmd::Next:
        if (gApMode) break;
        if (cache::isOpen()) {
          cacheAdvance(1, true);
        } else {
          advance(1, true);
        }
        break;
      case state::Cmd::Prev:
        if (gApMode) break;
        if (cache::isOpen()) {
          cacheAdvance(-1, true);
        } else {
          advance(-1, true);
        }
        break;
      case state::Cmd::TogglePause:
        gPaused = !gPaused;
        state::setPaused(gPaused);
        if (gPaused) {
          ui::pausedBadge(true);
        } else {
          gNextAt = millis() + 1500;
        }
        break;
      case state::Cmd::Reload:
        resetSlideshow();
        restartSync();  // and check the album again
        break;
      case state::Cmd::GoOnline:
        // BOOT toggles the power saver, whether the frame is between photos
        // with WiFi off or online for an album check.
        if (gSaverOn) {
          leaveSaver();
        } else {
          enterSaver();
        }
        break;
      case state::Cmd::ShowBattery:
        showBatteryNotice();
        break;
      case state::Cmd::GoOffline:
        // The portal's power saver button: same as BOOT turning it on (which
        // also closes the setup network if the portal was reached through it).
        if (cacheUsable()) {
          delay(500);  // let the HTTP response go out
          enterSaver("power saver (portal)");
        } else {
          state::setError("Nothing stored on the SD card yet, so the frame stays online");
        }
        break;
      case state::Cmd::Shutdown:
        delay(500);
        shutdownNow();
        break;
      case state::Cmd::FormatSd: {
        delay(500);
        gScreenMessage = "";
        ui::message("Formatting SD card", "This takes a few seconds");
        stopSync();
        const bool ok = cache::format();
        if (!ok) state::setError("Formatting the SD card failed");
        resetSlideshow();
        syncCacheState();
        break;
      }
      case state::Cmd::TestPattern:
        ui::testPattern();
        gLoadingShown = false;
        gShowingPattern = true;
        gScreenMessage = "";
        gNextAt = millis() + 60000;  // hold it for a minute
        break;
      case state::Cmd::CalibrateTouch:
        calibrateTouch();
        break;
      case state::Cmd::Reboot:
        ui::message("Restarting...");
        delay(800);  // let the HTTP response go out
        ESP.restart();
        break;
      case state::Cmd::SetupMode: {
        // One-shot flag: next boot opens the setup AP, settings are kept.
        Preferences prefs;
        prefs.begin("boot", false);
        prefs.putBool("setup", true);
        prefs.end();
        ui::message("Restarting...", "into setup mode");
        delay(800);
        ESP.restart();
        break;
      }
      case state::Cmd::FactoryReset:
        ui::message("Factory reset", "Erasing settings...", "", "", TFT_RED);
        config::erase();
        WiFi.disconnect(true, true);
        delay(800);
        ESP.restart();
        break;
      case state::Cmd::None:
        break;
    }
  }
}

// Re-reads the config after the portal saved it and resets what's affected.
void applyConfigChanges() {
  if (config::version() == gCfgVersion) return;
  AppConfig next = config::get();
  gCfgVersion = config::version();

  const bool sourceChanged = next.source != gCfg.source || next.sourceId != gCfg.sourceId ||
                             next.order != gCfg.order || next.serverUrl != gCfg.serverUrl ||
                             next.apiKey != gCfg.apiKey || next.sdCache != gCfg.sdCache ||
                             next.matchOrientation != gCfg.matchOrientation ||
                             (next.matchOrientation && (next.rotation & 1) != (gCfg.rotation & 1));
  const bool lookChanged = next.fill != gCfg.fill || next.showDate != gCfg.showDate;
  const bool rotated = next.rotation != gCfg.rotation;
  const bool colorChanged = next.colorBgr != gCfg.colorBgr || next.colorInvert != gCfg.colorInvert;
  const bool intervalChanged = next.intervalSec != gCfg.intervalSec;
  const String prevTransition = gCfg.transition;
  gCfg = next;
  loadTouchCal(gCfg);  // the portal tags an older calibration when the rotation changes

  power::setBacklight(gCfg.backlight);

  const bool transitionChanged = next.transition != prevTransition;
  if (rotated || lookChanged || transitionChanged) dropReady(true);  // decoded for the old settings
  if (rotated || !wantBuffer() || !keepBuffer()) fb::end();  // https: TLS needs that memory
  if (rotated || colorChanged) {
    ui::applyPanel(gCfg.rotation, gCfg.colorBgr, gCfg.colorInvert);
    gScreenMessage = "";
  }
  syncCacheState();  // album, scaling or screen size may have changed
  if (gShowingPattern && (rotated || colorChanged)) {
    ui::testPattern();  // keep the pattern up while colours are being tuned
  } else if (sourceChanged) {
    resetSlideshow();
  } else if (rotated || colorChanged || lookChanged) {
    redraw();
  } else if (intervalChanged) {
    gNextAt = millis() + gCfg.intervalSec * 1000UL;
  }
}

}  // namespace

void setup() {
  power::releaseSleepHolds();
  const power::Boot wake = power::bootReason();
  const bool saver = power::saverWake(wake);
  const esp_reset_reason_t resetReason = esp_reset_reason();
  const char* const resetName = resetReasonName(resetReason);
  Serial.begin(115200);
  static const char* const kWhy[] = {"", " (woken by BOOT)", " (saver: next photo)", " (saver: BOOT)",
                                     " (saver: touch)"};
  Serial.printf("[boot] Immich Frame %s on %s%s, restart: %s\n", FW_VERSION, board::kName, kWhy[(int)wake],
                resetName);

  pinMode(board::kPinSdCs, OUTPUT);
  digitalWrite(board::kPinSdCs, HIGH);
  if (board::kHasButtons) {
    pinMode(kPinBtn1, INPUT);  // GPIO36/39 are input-only with no internal pull-ups
    pinMode(kPinBtn2, INPUT);
  }
  pinMode(kPinBoot, INPUT_PULLUP);
  if (board::kPinTouchIrq >= 0) pinMode(board::kPinTouchIrq, INPUT);
  // The press that woke the frame from shutdown is not a "go online" press.
  if (power::wokeFromShutdown()) {
    while (digitalRead(kPinBoot) == LOW) delay(10);
    delay(50);
  }
  // BOOT woke it from power saver: tap, double tap or hold, read now, while
  // the second tap of a quick double tap can still be seen.
  if (wake == power::Boot::SaverButton) readWakePress();

  config::begin();
  state::begin();
  immich::begin();
  state::setResetReason(resetName);
  gCfg = config::get();
  gCfgVersion = config::version();

  if (saver) {
    ui::attach(gCfg.rotation, gCfg.colorBgr, gCfg.colorInvert);  // the photo stays up
  } else {
    ui::begin(gCfg.rotation, gCfg.colorBgr, gCfg.colorInvert);
  }
  power::begin(gCfg.backlight);
  loadTouchCal(gCfg);
  // Too flat to run: the charge-me screen, then off. A saver wake-up wants a
  // second low reading first; a start (WiFi not on yet) reads true at once.
  checkBattery(saver ? 2 : 1);

  // Holding both buttons while powering up wipes all settings.
  if (!saver && board::kHasButtons && digitalRead(kPinBtn1) == LOW && digitalRead(kPinBtn2) == LOW) {
    ui::message("Factory reset?", "Keep holding both buttons for 3 s", "", "", TFT_RED);
    uint32_t start = millis();
    while (digitalRead(kPinBtn1) == LOW && digitalRead(kPinBtn2) == LOW) {
      if (millis() - start > 3000) {
        config::erase();
        ui::message("Settings erased", "Release the buttons");
        while (digitalRead(kPinBtn1) == LOW || digitalRead(kPinBtn2) == LOW) delay(20);
        ESP.restart();
      }
      delay(20);
    }
  }

  WiFi.persistent(false);
  // Default fast scan joins the first AP heard with the SSID, not the strongest.
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  Preferences boot;
  boot.begin("boot", false);
  const bool forceSetup = boot.getBool("setup", false);
  if (forceSetup) boot.remove("setup");
  boot.end();

  // setup() and loop() run in Arduino's loop task (priority 1). Lift it one
  // above the storing task so drawing always goes first; loop() sleeps
  // 10 ms every time round, so the storing task still gets the core
  // whenever nothing is being drawn.
  vTaskPrioritySet(nullptr, kSlideshowPriority);
  // The frame claims its card the first time it sees it.
  const cache::Card card = cache::begin();
  if (card == cache::Card::NeedsFormat) {
    ui::splash("Preparing the SD card...");
    if (!cache::format()) state::setError("Could not format the SD card");
  } else if (card == cache::Card::Unreadable) {
    // Its photos may still be there: never erase it on our own.
    state::setError("SD card can't be read. It was not erased; use Power > Format SD card to start it afresh");
  }
  syncCacheState();
  gOnlineSince = millis();

  // Power saver sticks across every restart until BOOT turns it off. A saver
  // deep-sleep wake already has gSaverOn from RTC memory; any other start lost
  // it, so restore the saved choice here, now the card is open to confirm
  // there is a stored album to play offline. (No album: leave the saved flag
  // for a later boot that can act on it.)
  if (!saver) {
    gSaverOn = board::kHasBattery && savedSaverFlag() && cacheUsable();
    if (gSaverOn) Serial.printf("[power] resuming saved power saver (restart: %s)\n", resetName);
  }

  // Skip the storing task and its TLS stack on a local photo wake.
  const bool resumeAlbum = saver && cacheUsable();
  const bool user = resumeAlbum && saverWakeup(wake);
  startSyncTask();
  if (resumeAlbum) {
    power::takeBacklight();
    goOnline(user);
    portal::begin(gApMode);
    return;
  }
  if (saver) {  // card gone: start normally, and the saver can't play without it
    power::takeBacklight();
    setSaver(false);
  }

  bool startOffline = false;
  if (!forceSetup && cache::isOpen() && cache::info().cached > 0) {
    // Straight from the card, then online in the background of the photo.
    cacheAdvance(0);
    if (gCfg.wifiSsid.length() && connectStation(gCfg, true)) {
      state::setAp(false, WiFi.localIP().toString());
      startMdns(gCfg);
      showOnlineBadge();
    } else {
      startOffline = true;
    }
  } else if (!forceSetup && gCfg.wifiSsid.length() && connectStation(gCfg)) {
    state::setAp(false, WiFi.localIP().toString());
    startMdns(gCfg);
    ui::splashStatus("Connected - " + WiFi.localIP().toString(), TFT_GREEN);
    delay(1500);
    ui::splashStatus("Loading photos...");  // the first photo replaces the splash
  } else {
    startAccessPoint(gCfg);
  }

  portal::begin(gApMode);
  if (startOffline) {
    gOnlineTriedAt = max<uint32_t>(millis(), 1);  // just tried: the next try waits
    goOffline("saved WiFi not reachable");
    markSynced();
    if (gHaveShown) cacheAdvance(0);  // clear the "Connecting" notice
  }
}

#if defined(BOARD_E32R35T)
// Keep the radio awake throughout album sync and portal sessions. Avoid
// switching its power policy between individual transfers on either core.
static void updateIdlePower() {
  static bool slow = false;
  const bool idle = gHaveShown && !gOffline && !gApMode && !gNoticeUntil &&
                    (gPaused || (int32_t)(gNextAt - millis()) > 250) &&
                    (!cache::isOpen() || syncComplete()) && !gHavePending &&
                    since(portal::lastActivity()) > kPortalIdleMs && !portal::setupActive() &&
                    config::version() == gCfgVersion && !inputBusy() && WiFi.status() == WL_CONNECTED;
  if (idle == slow) return;
  if (setCpuFrequencyMhz(idle ? 80 : F_CPU / 1000000UL)) {
    // MIN_MODEM (wake every beacon) not MAX_MODEM: MAX_MODEM sleeps through a
    // whole DTIM group, which on a long-DTIM AP left the portal unreachable
    // for several seconds on the first request after idle -- the opposite of
    // what non-saver mode is for. The extra idle saving was not worth it.
    WiFi.setSleep(idle ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
    slow = idle;
  }
}
#endif

void loop() {
  pollInputs();
#if defined(BOARD_E32R35T)
  updateIdlePower();
#endif
  handleCommands();
  applyConfigChanges();
  updateOverlays();
  if (since(gLastBatteryCheck) >= 30000) {
    gLastBatteryCheck = millis();
    checkBattery(3);
  }
  // A card left mid-write by a reset may not answer at start-up: try again
  // for the first two minutes, and pick it up if it is ours (never
  // formatting it here). Each try blocks for a moment, so not for ever.
  static uint32_t lastCardTry = 0;
  if (board::kHasSd && !cache::mounted() && millis() < 120000 && since(lastCardTry) >= 15000 && !gApMode) {
    lastCardTry = millis();
    if (cache::begin() == cache::Card::Ready) {
      Serial.println("[cache] SD card found");
      resetSlideshow();
      syncCacheState();
    }
  }

  if (gApMode) {
    serviceAccessPoint(gCfg);
    maybeLeaveAp();
    delay(10);
    return;
  }
  if (cache::isOpen()) return cacheLoop();
  if (gOffline) return goOnline(false);  // no stored album to play any more

  if (gCfg.serverUrl.isEmpty() || gCfg.apiKey.isEmpty()) {
    showMessageOnce("Almost there", "Open http://" + WiFi.localIP().toString(), "to set Immich server + key",
                    TFT_YELLOW);
  } else if (WiFi.status() != WL_CONNECTED) {
    if (gHistory.empty()) showMessageOnce("WiFi disconnected", "Reconnecting to " + gCfg.wifiSsid);
  } else if (!gPaused && (int32_t)(millis() - gNextAt) >= 0) {
    advance(1);
  } else {
    retryPrefetch();
    maybeRoam(gCfg);
  }
  delay(10);
}
