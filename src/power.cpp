#include "power.h"

#include <driver/gpio.h>
#include <driver/ledc.h>
#include <driver/rtc_io.h>
#include <esp32/ulp.h>
#include <esp_sleep.h>
#include <soc/rtc_cntl_reg.h>
#include <soc/rtc_io_reg.h>
#include <soc/soc.h>

#include "board.h"

namespace power {
namespace {

// The backlight PWM is clocked from the RTC 8 MHz oscillator, which (unlike
// the APB clock) keeps running in light sleep, so a dimmed screen stays dimmed
// while the chip sleeps between photos.
constexpr ledc_mode_t kBlMode = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t kBlTimer = LEDC_TIMER_3;
constexpr ledc_channel_t kBlChannel = LEDC_CHANNEL_7;
constexpr uint32_t kBlFreq = 20000;  // above hearing; 8-bit at 20 kHz fits the 8 MHz clock
bool gBlInSleep = false;            // the PWM survives light sleep
bool gBlReady = false;

constexpr uint32_t kSampleMs = 250;  // slower poll: fewer core-0 wake-ups, same cadence
constexpr int kWindowSamples = 20;   // one averaged reading every 5 s awake
constexpr int kHistory = 36;         // 36 readings for the trend
constexpr int kNoBatteryJitterMv = 150;  // charger hunting with no cell fitted (~190 mV seen)
constexpr int kNoBatteryMv = 4300;
constexpr int kStepMv = 30;   // USB plugged in / pulled out shifts the cell at once
constexpr int kTrendMv = 8;   // over kHistory windows
constexpr int kFullMv = 4150;
constexpr int kChargeRiseMv = 100;  // charge current lifts the reading this much (measured on unplug)
constexpr int kWakeStepMv = 60;     // a power-saver wake-up this far off the last level: charger plugged/pulled
constexpr int kAgainstPts = 5;      // the shown level only moves against the charge direction this far (50 mV)

volatile uint8_t gBacklight = 100;

// ---- sleep bookkeeping, kept in RTC memory across deep sleep ----
enum : uint8_t { kSleptNone, kSleptShutdown, kSleptSaver };
RTC_DATA_ATTR uint8_t gSleepKind = kSleptNone;
RTC_DATA_ATTR bool gUlpBacklight = false;  // the ULP is driving the backlight
Boot gBoot = Boot::Cold;

// ---- backlight PWM on the ULP, for deep sleep ----
// The ULP loops: set the pin, wait, clear it, wait; it halts once the stop
// word (in its reserved RTC memory) is non-zero.
constexpr int kUlpStopWord = 120;     // of the 128 reserved words; the program uses ~12
constexpr uint32_t kUlpPeriod = 4000;  // ULP cycles (~8.5 MHz): about 2 kHz

void ulpBacklightStop() {
  RTC_SLOW_MEM[kUlpStopWord] = 1;
  CLEAR_PERI_REG_MASK(RTC_CNTL_STATE0_REG, RTC_CNTL_ULP_CP_SLP_TIMER_EN);  // no restarts
  delay(2);                                                               // a period or two to halt
  if (board::kHasBacklight) rtc_gpio_deinit((gpio_num_t)board::kPinBacklight);
  gUlpBacklight = false;
}

uint32_t blDuty(uint8_t pct);

bool ulpBacklightStart(uint8_t pct) {
  const gpio_num_t pin = (gpio_num_t)board::kPinBacklight;
  const int rtcPin = rtc_io_number_get(pin);
  if (rtcPin < 0) return false;
  const uint32_t bit = rtcPin;
  uint32_t on = kUlpPeriod * blDuty(pct) / 256;
  on = constrain(on, 20u, kUlpPeriod);
  const uint32_t off = kUlpPeriod - on;

  RTC_SLOW_MEM[kUlpStopWord] = 0;
  const ulp_insn_t pwm[] = {
      M_LABEL(1),
      I_MOVI(R3, kUlpStopWord),
      I_LD(R0, R3, 0),
      M_BGE(2, 1),
      I_WR_REG(RTC_GPIO_OUT_W1TS_REG, RTC_GPIO_OUT_DATA_W1TS_S + bit, RTC_GPIO_OUT_DATA_W1TS_S + bit, 1),
      I_DELAY((uint16_t)on),
      I_WR_REG(RTC_GPIO_OUT_W1TC_REG, RTC_GPIO_OUT_DATA_W1TC_S + bit, RTC_GPIO_OUT_DATA_W1TC_S + bit, 1),
      I_DELAY((uint16_t)max<uint32_t>(off, 1)),
      M_BX(1),
      M_LABEL(2),
      I_HALT(),
  };
  size_t size = sizeof(pwm) / sizeof(pwm[0]);

  if (gBlReady) ledc_stop(kBlMode, kBlChannel, 1);
  rtc_gpio_init(pin);
  rtc_gpio_set_direction(pin, RTC_GPIO_MODE_OUTPUT_ONLY);
  rtc_gpio_set_level(pin, 1);
  if (ulp_process_macros_and_load(0, pwm, &size) != ESP_OK || ulp_run(0) != ESP_OK) {
    rtc_gpio_deinit(pin);
    return false;
  }
  gUlpBacklight = true;
  return true;
}

portMUX_TYPE gMux = portMUX_INITIALIZER_UNLOCKED;
Battery gBattery;

// Resting cell voltage (mV) to state of charge, linear between empty and full:
//   percent = (V - Vmin) / (Vmax - Vmin) * 100
// Vmin is 3.2 V rather than the cell's absolute floor, to spare its lifespan.
constexpr int kEmptyMv = 3200;
constexpr int kFullCellMv = 4200;

// Rounded to the nearest point, not cut down.
int percentFor(int mv) {
  if (mv >= kFullCellMv) return 100;
  if (mv <= kEmptyMv) return 0;
  const int span = kFullCellMv - kEmptyMv;
  return ((mv - kEmptyMv) * 200 + span) / (2 * span);
}

// The curve is for a resting cell, so take out the lift while charging. Near
// the top the charger holds 4.2 V and its current (and so the lift) fades
// away, so the correction fades with it: 4.10 V charging counts as 4.00 V,
// 4.20 V as 4.20 V. Without the fade the level jumped by ~10 points the
// moment the charger finished and the state turned from charging to full.
int restingMv(int mv, BatteryState st) {
  if (st != BatteryState::Charging) return mv;
  return mv - constrain(4200 - mv, 0, kChargeRiseMv);
}

}  // namespace

namespace {

// Perceived brightness is roughly quadratic in duty. 256 = always on.
uint32_t blDuty(uint8_t pct) {
  if (pct >= 100) return 256;
  return max<uint32_t>(1, 256u * pct * pct / 10000);
}

void writeBacklight(uint32_t duty) {
  if (!gBlReady) return;
  ledc_set_duty(kBlMode, kBlChannel, duty);
  ledc_update_duty(kBlMode, kBlChannel);
}

void backlightBegin() {
  ledc_timer_config_t t = {};
  t.speed_mode = kBlMode;
  t.duty_resolution = LEDC_TIMER_8_BIT;
  t.timer_num = kBlTimer;
  t.freq_hz = kBlFreq;
  t.clk_cfg = LEDC_USE_RTC8M_CLK;
  gBlInSleep = ledc_timer_config(&t) == ESP_OK;
  if (!gBlInSleep) {
    log_w("backlight: RTC8M clock unavailable, PWM stops in light sleep");
    t.clk_cfg = LEDC_AUTO_CLK;
    if (ledc_timer_config(&t) != ESP_OK) return;
  }
  ledc_channel_config_t c = {};
  c.gpio_num = board::kPinBacklight;
  c.speed_mode = kBlMode;
  c.channel = kBlChannel;
  c.timer_sel = kBlTimer;
  c.duty = blDuty(gBacklight);
  gBlReady = ledc_channel_config(&c) == ESP_OK;
  gpio_sleep_sel_dis((gpio_num_t)board::kPinBacklight);  // keep the pad as is in light sleep
}

// ---- battery state ----
// Everything that shows or acts on the battery (the online badge, the
// double-tap notice, the charge-me screen, the low-battery shutdown and the
// portal) reads the one level kept here, through battery(). It used to be
// worked out two ways: the portal took the 5 s average while the screen and
// the shutdown took a fresh 32-sample burst, a millisecond long, that could
// land on a WiFi transmit; and the charge correction hung on a state that
// went back to "measuring" on every wake-up from power saver. So the numbers
// differed between places and jumped by 5-15 points.
//
// Now: 50 samples over 5 s make a window; windows are smoothed (about 20 s);
// the shown level only follows the way the charge is going (down on
// battery, up on the charger) unless it moves a long way back; and level,
// state and smoothed voltage are kept in RTC memory, so a power-saver
// wake-up carries on from them instead of starting again.
int gSum = 0, gCount = 0, gMin = INT_MAX, gMax = 0;
int gHist[kHistory];
int gHistLen = 0, gHistPos = 0;
int gPrevMv = -1;
BatteryState gState = BatteryState::Unknown;
int gNoisyWindows = 0;  // consecutive windows that looked like no cell
int gFiltMv = -1;       // smoothed cell voltage
int gShown = -1;        // the level everyone sees

// Survives deep sleep, for the next power-saver wake-up.
struct Carry {
  uint32_t magic;
  int16_t mv;
  int8_t pct;
  BatteryState state;
};
constexpr uint32_t kCarryMagic = 0xBA770001;
RTC_DATA_ATTR Carry gCarry;
// The voltage to carry instead of the smoothed one, once noteSleepLevel() has
// read the cell with WiFi off just before a power-saver sleep (-1: none).
int gSleepMv = -1;

// ---- on USB ----
// No pin senses USB, so it is read off the cell, but latched: the battery
// state alone flips on things that aren't a plug, like WiFi starting (a step
// down) or the charger finishing. Set on charging, full, or a charger hunting
// with no cell (high average). Cleared only by a clear unplug: the charge
// lift vanishing at once, or a fall well below the best level seen on USB.
constexpr int kNoCellUsbMv = 4100;   // "no cell" this high is a charger hunting, not an empty cell's noise
constexpr int kUnplugStepMv = 70;    // the charge lift (~100 mV) going at once; WiFi steps are smaller
constexpr int kUsbFallMv = 80;       // sustained fall from the peak: running off the cell
RTC_DATA_ATTR bool gUsb = false;
RTC_DATA_ATTR int16_t gUsbPeakMv = 0;

void updateUsb(BatteryState st, int avg, int stepDown) {
  const bool seen = st == BatteryState::Charging || st == BatteryState::Full ||
                    (st == BatteryState::None && avg >= kNoCellUsbMv);
  if (seen) {
    if (!gUsb) Serial.printf("[battery] on USB (%s, %d mV)\n", stateName(st), avg);
    gUsb = true;
  }
  if (!gUsb) return;
  if (gFiltMv > gUsbPeakMv) gUsbPeakMv = gFiltMv;
  if (seen) return;
  const char* why = nullptr;
  if (stepDown >= kUnplugStepMv) why = "step down";
  else if (gFiltMv > 0 && gUsbPeakMv - gFiltMv >= kUsbFallMv) why = "fell from peak";
  else if (st == BatteryState::None) why = "no cell, low";
  if (!why) return;
  Serial.printf("[battery] on battery (%s: %d mV, peak %d mV)\n", why, gFiltMv > 0 ? gFiltMv : avg, gUsbPeakMv);
  gUsb = false;
  gUsbPeakMv = 0;
}

// The level to show for a smoothed voltage, given what was shown before.
// Small moves against the charge direction are noise (a WiFi burst, the
// backlight; the linear scale is 10 mV a point), so
// they are ignored. A new state starts from the reading as it is.
int levelFor(int mv, BatteryState st, BatteryState prevSt, int shown) {
  if (st == BatteryState::None) return -1;
  if (st == BatteryState::Full) return 100;
  const int pct = percentFor(restingMv(mv, st));
  if (shown < 0 || st != prevSt) return pct;
  int up = 2, down = 2;  // measuring: either way, past a small dead band
  if (st == BatteryState::Discharging) up = kAgainstPts, down = 1;
  if (st == BatteryState::Charging) up = 1, down = kAgainstPts;
  const int d = pct - shown;
  return d >= up || -d >= down ? pct : shown;
}

// Makes the new level the one battery() hands out, and keeps it for the next wake-up.
void publish(BatteryState st, int raw, int jitter) {
  const int pct = levelFor(gFiltMv, st, gState, gShown);
  if (st != gState || pct != gShown)
    Serial.printf("[battery] %d mV raw (jitter %d), %d mV smoothed: %s, %d%%\n", raw, jitter, gFiltMv,
                  stateName(st), pct);
  gState = st;
  gShown = pct;
  Battery b;
  b.state = st;
  b.volts = (st == BatteryState::None ? raw : gFiltMv) / 1000.0f;
  b.percent = pct;
  b.usb = gUsb;
  portENTER_CRITICAL(&gMux);
  gBattery = b;
  gCarry = {kCarryMagic, (int16_t)(gSleepMv > 0 ? gSleepMv : max(gFiltMv, 0)), (int8_t)pct, st};
  portEXIT_CRITICAL(&gMux);
}

void window(int avg, int jitter) {
  BatteryState st = gState;
  bool stepped = false;
  // WiFi bursts dip a real cell briefly; only a sustained swing means no cell.
  gNoisyWindows = jitter > kNoBatteryJitterMv ? gNoisyWindows + 1 : 0;
  if (gNoisyWindows >= 2 || avg > kNoBatteryMv) {
    st = BatteryState::None;
    gHistLen = 0;  // trend restarts once a cell is back
  } else {
    if (st == BatteryState::None) st = BatteryState::Unknown;
    const bool hist = gHistLen == kHistory;
    const int oldest = hist ? gHist[gHistPos] : avg;  // the slot about to be overwritten
    stepped = gPrevMv > 0 && abs(avg - gPrevMv) > kStepMv;
    if (stepped) st = avg > gPrevMv ? BatteryState::Charging : BatteryState::Discharging;
    else if (hist && avg - oldest > kTrendMv) st = BatteryState::Charging;
    else if (hist && oldest - avg > kTrendMv) st = BatteryState::Discharging;
    // Level at the top for minutes and not known to be on battery: the charger has finished.
    else if (hist && avg >= kFullMv && st != BatteryState::Discharging) st = BatteryState::Full;
    if (st == BatteryState::Full && avg < kFullMv - 30) st = BatteryState::Discharging;
    gHist[gHistPos] = avg;
    gHistPos = (gHistPos + 1) % kHistory;
    if (gHistLen < kHistory) gHistLen++;
  }
  const int stepDown = gPrevMv > 0 && st != BatteryState::None ? gPrevMv - avg : 0;
  gPrevMv = st == BatteryState::None ? -1 : avg;
  // Smoothed over about four windows; a plug-in or pull-out is taken at once
  // (a step that changes nothing, like WiFi starting, is just smoothed).
  if (st == BatteryState::None) gFiltMv = -1;
  else if (gFiltMv < 0 || (stepped && st != gState)) gFiltMv = avg;
  else gFiltMv += (avg - gFiltMv) / 4;
  updateUsb(st, avg, stepDown);
  publish(st, avg, jitter);
}

// The first level after a start. A power-saver wake-up carries on from the
// level before the sleep, moved half-way to a fresh reading (taken with WiFi
// off, before anything else loads the cell); a big jump means the charger
// was plugged in or pulled out while it slept. Any other start reads afresh.
//
// Both readings are taken with WiFi off (the one before the sleep by
// noteSleepLevel()), so the difference is the cell, not the radio. A carried
// "charging" has to show for it: a cell on the charger keeps rising while
// the chip sleeps, so a wake-up that finds it no higher drops it. Carried as
// it was, a "charging" picked up by mistake (WiFi switching off looks like a
// plug-in) used to last for good in power saver, and with it the charge bar
// and an exemption from the low-battery shutdown. The price: on a very short
// photo interval a cell that really is charging can read no higher by
// chance, and power saver then shows it as on battery until it is online.
void startLevel(int fresh) {
  const Carry c = gCarry;
  const bool carried = saverWake(gBoot) && c.magic == kCarryMagic;
  BatteryState st = BatteryState::Unknown;
  int mv = fresh;
  if (fresh > kNoBatteryMv) {
    st = BatteryState::None;
  } else if (carried) {
    gShown = c.pct;
    st = c.state;
    const int d = fresh - c.mv;
    if (st == BatteryState::None) mv = fresh;  // stays "none" until a 5 s window says otherwise
    else if (d > kWakeStepMv) st = BatteryState::Charging;
    else if (-d > kWakeStepMv) st = BatteryState::Discharging;
    // Near the top the charger holds the cell at 4.2 V, so plugging in lifts
    // it by less than kWakeStepMv: any clear rise up there is the charger.
    else if (fresh >= kFullMv && d > kStepMv) st = BatteryState::Charging;
    else {
      mv = c.mv + d / 2;
      if (st == BatteryState::Charging && d <= 0) {
        Serial.printf("[battery] no rise while asleep (%d mV): not charging\n", d);
        st = BatteryState::Unknown;
      }
    }
    if (st == BatteryState::Full && mv < kFullMv - 30) st = BatteryState::Discharging;
  }
  if (!carried) gUsb = false, gUsbPeakMv = 0;  // a fresh start decides from scratch
  // The USB latch otherwise only lets go after an 80 mV fall from its peak,
  // which a cell in power saver takes hours to make: with nothing left that
  // says USB (no charging, not full) and the cell no higher than the best
  // seen on it, it is on battery. The peak is updated on every wake-up, so a
  // peak left from an online (WiFi on, lower) reading is replaced first.
  if (carried && gUsb && st != BatteryState::Charging && st != BatteryState::Full &&
      st != BatteryState::None && fresh <= gUsbPeakMv) {
    Serial.printf("[battery] on battery (no rise while asleep: %d mV, peak %d mV)\n", fresh, gUsbPeakMv);
    gUsb = false;
    gUsbPeakMv = 0;
  }
  gFiltMv = st == BatteryState::None ? -1 : mv;
  updateUsb(st, fresh, carried && st != BatteryState::None && c.mv > 0 ? c.mv - fresh : 0);
  gState = carried ? c.state : st;  // publish() then logs only a real change
  if (!carried) gShown = -2;        // forces the first log line after a fresh start
  publish(st, fresh, 0);
}

// 64 samples spread over ~20 ms, so one ADC glitch can't swing it.
int readCellMv() {
  int sum = 0;
  for (int i = 0; i < 64; i++) {
    sum += analogReadMilliVolts(board::kPinBattery);
    delayMicroseconds(250);
  }
  return (int)(sum / 64 * board::kBatteryDivider);
}

void sample() {
  const int mv = (int)(analogReadMilliVolts(board::kPinBattery) * board::kBatteryDivider);
  gSum += mv;
  gCount++;
  gMin = min(gMin, mv);
  gMax = max(gMax, mv);
  if (gCount < kWindowSamples) return;
  const int avg = gSum / gCount, jitter = gMax - gMin;
  gSum = gCount = 0;
  gMin = INT_MAX;
  gMax = 0;
  window(avg, jitter);
}

void task(void*) {
  for (;;) {
    sample();
    vTaskDelay(pdMS_TO_TICKS(kSampleMs));
  }
}

void holdOutput(int pin, int level) {
  if (pin < 0) return;
  gpio_hold_dis((gpio_num_t)pin);
  pinMode(pin, OUTPUT);
  digitalWrite(pin, level);
  gpio_hold_en((gpio_num_t)pin);
}

}  // namespace

void releaseSleepHolds() {
  const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  if (gSleepKind == kSleptShutdown && cause == ESP_SLEEP_WAKEUP_EXT0) {
    gBoot = Boot::FromShutdown;
  } else if (gSleepKind == kSleptSaver) {
    gBoot = cause == ESP_SLEEP_WAKEUP_TIMER  ? Boot::SaverTimer
            : cause == ESP_SLEEP_WAKEUP_EXT0 ? Boot::SaverButton
            : cause == ESP_SLEEP_WAKEUP_EXT1 ? Boot::SaverTouch
                                             : Boot::Cold;
  }
  gSleepKind = kSleptNone;
  // A reset that wasn't a saver wake-up may leave the ULP running.
  if (!saverWake(gBoot)) ulpBacklightStop();

  // Panel and SD chip-selects: drive them high before letting go of the hold.
  for (int pin : {TFT_CS, TOUCH_CS, board::kPinSdCs}) {
    if (pin < 0) continue;
    pinMode(pin, OUTPUT);
    digitalWrite(pin, HIGH);
    gpio_hold_dis((gpio_num_t)pin);
  }
  // Preload the awake level before releasing the full-brightness hold.
  if (board::kHasBacklight && saverWake(gBoot) && !gUlpBacklight) {
    pinMode(board::kPinBacklight, OUTPUT);
    digitalWrite(board::kPinBacklight, HIGH);
  }
  gpio_deep_sleep_hold_dis();
  for (int pin : board::kPinLedOff)
    if (pin >= 0) gpio_hold_dis((gpio_num_t)pin);
  if (board::kPinLed >= 0) gpio_hold_dis((gpio_num_t)board::kPinLed);
  if (board::kHasBacklight && !gUlpBacklight) gpio_hold_dis((gpio_num_t)board::kPinBacklight);
  // Wake-up pins are left routed to the RTC domain.
  if (cause == ESP_SLEEP_WAKEUP_EXT0) rtc_gpio_deinit((gpio_num_t)board::kPinBoot);
  if (cause == ESP_SLEEP_WAKEUP_EXT1 && board::kPinTouchIrq >= 0) rtc_gpio_deinit((gpio_num_t)board::kPinTouchIrq);

  // Unused LEDs off from the start.
  for (int pin : board::kPinLedOff) {
    if (pin < 0) continue;
    pinMode(pin, OUTPUT);
    digitalWrite(pin, board::kLedActiveHigh ? LOW : HIGH);
  }
  if (board::kPinLed >= 0) {
    pinMode(board::kPinLed, OUTPUT);
    digitalWrite(board::kPinLed, board::kLedActiveHigh ? LOW : HIGH);
  }
}

Boot bootReason() { return gBoot; }
bool wokeFromShutdown() { return gBoot == Boot::FromShutdown; }

void begin(uint8_t backlightPct) {
  gBacklight = constrain(backlightPct, 5, 100);
  // A full-brightness saver wake already has a steady high output.
  if (board::kHasBacklight && !gUlpBacklight && (!saverWake(gBoot) || gBacklight < 100)) backlightBegin();
  if (board::kHasBattery) {
    analogSetPinAttenuation(board::kPinBattery, ADC_11db);
    // A level before the first 5 s window, for the start-up battery check.
    startLevel(readCellMv());
    xTaskCreatePinnedToCore(task, "power", 4096, nullptr, 1, nullptr, 0);
  }
}

void noteSleepLevel() {
  if (!board::kHasBattery) return;
  const int mv = readCellMv();
  if (mv > kNoBatteryMv) return;  // no cell: nothing to compare with next time
  portENTER_CRITICAL(&gMux);
  gSleepMv = mv;  // publish() carries this from now on, should the power task get in first
  if (gCarry.magic == kCarryMagic && gCarry.state != BatteryState::None) gCarry.mv = (int16_t)mv;
  portEXIT_CRITICAL(&gMux);
}

void takeBacklight() {
  if (gUlpBacklight) ulpBacklightStop();
  if (board::kHasBacklight && !gBlReady) backlightBegin();
}

void setBacklight(uint8_t pct) {
  gBacklight = constrain(pct, 5, 100);
  writeBacklight(blDuty(gBacklight));
}

void setBusy(bool busy) {
  if (board::kPinLed >= 0) digitalWrite(board::kPinLed, busy == board::kLedActiveHigh ? HIGH : LOW);
}

Battery battery() {
  portENTER_CRITICAL(&gMux);
  Battery b = gBattery;
  portEXIT_CRITICAL(&gMux);
  return b;
}

const char* stateName(BatteryState s) {
  switch (s) {
    case BatteryState::Discharging: return "on battery";
    case BatteryState::Charging: return "charging";
    case BatteryState::Full: return "full";
    case BatteryState::Unknown: return "measuring";
    default: return "none";
  }
}

void saverSleep(uint32_t ms, bool touchWakes) {
  // At 100% there are no PWM edges. A held pin needs neither a running
  // ULP nor its 8 MHz clock. Also use this fallback if PWM cannot start.
  if (board::kHasBacklight && !gUlpBacklight && (gBacklight == 100 || !ulpBacklightStart(gBacklight))) {
    if (gBlReady) ledc_stop(kBlMode, kBlChannel, 1);
    holdOutput(board::kPinBacklight, HIGH);
  }
  // Nothing may reach the panel, touch controller or card while asleep.
  for (int pin : {TFT_CS, TOUCH_CS, board::kPinSdCs}) holdOutput(pin, HIGH);
  for (int pin : board::kPinLedOff) holdOutput(pin, board::kLedActiveHigh ? LOW : HIGH);
  holdOutput(board::kPinLed, board::kLedActiveHigh ? LOW : HIGH);
  gpio_deep_sleep_hold_en();

  const gpio_num_t boot = (gpio_num_t)board::kPinBoot;
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  if (ms) esp_sleep_enable_timer_wakeup((uint64_t)ms * 1000);
  esp_sleep_enable_ext0_wakeup(boot, 0);
  rtc_gpio_pullup_en(boot);
  rtc_gpio_pulldown_dis(boot);
  // A finger still down (or an unarmed controller) would wake it at once.
  const int irq = board::kPinTouchIrq;
  if (touchWakes && irq >= 0 && digitalRead(irq) == HIGH)
    esp_sleep_enable_ext1_wakeup(1ULL << max(0, irq), ESP_EXT1_WAKEUP_ALL_LOW);
  if (gUlpBacklight) {
    // The ULP keeps running in deep sleep as long as its domains stay powered.
    // (Its wake-up source would keep them on too, but can't be combined with
    // ext0, BOOT's wake-up.)
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC8M, ESP_PD_OPTION_ON);
  }
  gSleepKind = kSleptSaver;
  Serial.flush();
  esp_deep_sleep_start();
}

void shutdown() {
  if (gUlpBacklight) ulpBacklightStop();
  if (gBlReady) ledc_stop(kBlMode, kBlChannel, 0);
  if (board::kHasBacklight) holdOutput(board::kPinBacklight, LOW);
  for (int pin : board::kPinLedOff) holdOutput(pin, board::kLedActiveHigh ? LOW : HIGH);
  holdOutput(board::kPinLed, board::kLedActiveHigh ? LOW : HIGH);
  gpio_deep_sleep_hold_en();

  const gpio_num_t boot = (gpio_num_t)board::kPinBoot;
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  esp_sleep_enable_ext0_wakeup(boot, 0);
  rtc_gpio_pullup_en(boot);
  rtc_gpio_pulldown_dis(boot);
  gSleepKind = kSleptShutdown;
  Serial.println("[power] shut down; press BOOT to start");
  Serial.flush();
  esp_deep_sleep_start();
}

}  // namespace power
