---
name: add-setting
description: Add, rename or remove a persisted frame setting (an AppConfig field) end to end. Covers NVS storage, the portal JSON API, the portal page and how the slideshow reacts. Use whenever a new option should be configurable from the web portal.
---

# Add a setting

A setting passes through six places. Missing one gives silent bugs: a value that won't
save, resets after a reboot, or only takes effect after a restart. Use an existing
setting as a template. `swapButtons` (bool) and `syncHours` (number in a select) are
good ones: `grep -n swapButtons src/*` shows every place it appears.

1. **`src/app_config.h`**: the field in `AppConfig` with its default and a short
   comment. Use a per-board default from `board::` when it differs by board (see
   `colorBgr`). Prefer small fixed types (`uint8_t`, `uint16_t`, `bool`).
2. **`src/app_config.cpp`**:
   - `toJson()`: `d["name"] = c.name;`
   - `fromJson()`: `c.name = d["name"] | c.name;` (the `|` default keeps old saved
     configs loading).
   - `begin()`: clamp a value that could be stored out of range, like `intervalSec`.
   Everything is one JSON blob in NVS (`frame`/`cfg`), so no migration is needed. Keep
   the key name stable once released, because renaming it drops users' saved values.
3. **`src/portal.cpp`**: in the config GET handler, `d["name"] = c.name;`. In the POST
   handler, accept it only if present and typed right, and **clamp it there**
   (`if (in["name"].is<int>()) c.name = constrain(..., lo, hi);`). Secrets such as
   passwords or keys must never be echoed back in GET; follow how `wifiPass`, `apiKey`
   and `adminPass` are handled.
4. **`src/portal_html.h`**: the control in the right section; load it from `cfg` in
   the load function (around the `$('swapButtons').value=...` line); include it in the
   body sent by the matching save function (`b.name=...`, or `savePower()` for
   Power-section settings). The page is a raw string in flash, so keep it compact:
   no new libraries or large assets.
5. **`src/main.cpp` `applyConfigChanges()`**: decide how the running slideshow reacts
   when the value changes live. Is the decoded next photo stale (`dropReady`), does
   the panel need `ui::applyPanel`, does the slideshow need `resetSlideshow()`, or
   does the SD cache need `syncCacheState()`? The loop task reads its own copy,
   `gCfg`. Other tasks must call `config::get()`, which returns a snapshot under the
   mutex, and never hold a reference to it.
6. **README.md**: document a user-facing option where similar ones are described.

Board-specific settings (backlight, SD, battery, buttons) should hide their portal row
on boards without the hardware. The status JSON reports board capabilities, so follow
how `btnRow` is hidden.

Then run the `build` skill for both envs.

## Adding a portal command instead

A one-shot action (a button, not a stored value) goes through `state::Cmd`:

1. Add the enum value in `src/app_state.h`, with a comment saying who posts it.
2. Map a string to it in `handleCmd()` in `src/portal.cpp`.
3. Handle it in the `switch (state::take())` in `src/main.cpp`. Commands run on the
   loop task, which is the only task that may touch the TFT, WiFi mode or sleep.
4. Add the button in `portal_html.h`, posting `/api/cmd` with `c=<name>`.
