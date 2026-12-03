---
name: build
description: Build, flash or monitor the Immich Frame firmware with PlatformIO. Use after any change under src/, lib/ or platformio.ini to check it compiles for BOTH boards (RJ9 Adapter and E32R35T), or when asked to upload/flash the frame or read its serial log.
argument-hint: "[check | upload rj9|e32r35t | monitor]"
---

# Build, flash and monitor

Two boards share one source tree, selected by build flags in `platformio.ini`:

| Env | Board | Notes |
| --- | --- | --- |
| `immich-frame` (default) | ESP32 RJ9 Adapter, ST7789 240x320 | buttons, status LED, no SD/battery/backlight pin |
| `e32r35t` | Hosyond 3.5" ESP32-32E, ST7796U 320x480 | `BOARD_E32R35T`, SD card, battery, ULP backlight, no buttons |

Code guarded by `board::kHas*` constants or `#if defined(BOARD_E32R35T)` compiles
differently per board, so **a change only counts as building once both envs build.**

## Check (default)

```sh
pio run -e immich-frame -e e32r35t
```

`pio` is on PATH in Git Bash (`~/.platformio/penv/Scripts/pio`). Each env takes about
20 s. Report, per env, success or the first real compiler error (file:line), plus the
RAM/Flash summary lines. As of v0.4.0 the baseline is RAM ~19% (static only; heap and
task stacks come on top) and Flash ~65% of the 1.9 MB `min_spiffs.csv` app partition.
Call out a jump of more than a few percent.

A `-Wnarrowing` warning from `I_WR_REG` in `src/power.cpp` (ULP macros) is known and
harmless. Point out any other new warning.

Don't build the `release-*` envs to check a change: they overwrite the committed
`docs/firmware/*.bin` and manifests. That is the `release` skill's job.

## Upload

Ask which board is plugged in if it isn't clear, then:

```sh
pio run -e immich-frame -t upload    # RJ9 Adapter (CH340, 460800 baud: 921600 is noisy)
pio run -e e32r35t -t upload         # Hosyond 3.5"
```

If more than one serial port exists, list them with `pio device list` and pass
`--upload-port COMx`. Flashing changes the device, so only upload when the user asked.

An already-deployed frame can also be updated without USB from the portal
(Device > Firmware update) with `.pio/build/<env>/firmware.bin`.

## Monitor

```sh
pio device monitor -b 115200
```

This blocks, so run it in the background and read its output, or have the user run it.
The `esp32_exception_decoder` filter turns backtraces into file:line. Boot lines start
with `[boot] Immich Frame <version> on <board>` and say why the chip woke (power saver
timer, BOOT, touch). For a crash or reset loop, hand the log to the `crash-investigator`
agent.

## Local secrets

`include/secrets.h` (gitignored, copy of `secrets.example.h`) gives first-boot WiFi and
Immich defaults to dev builds. Never print its contents or commit it.
