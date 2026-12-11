# dex — feature plan (v7): categories, larger todo text and retained power behaviour

Status legend: `[ ]` not started, `[~]` in progress, `[x]` done.

## 1. Goals

- Add user-defined todo categories: fetch all open todos, cache them, and let
  the home screen show one category at a time.
- Let **PWR double click** cycle categories (starting at `ALL`, wrapping after
  the last category) and move **PWR triple click** to the settings screen.
- Slightly enlarge the todo text without breaking the five-row layout.
- Reduce idle power by powering the device off after a configurable idle
  timeout (default 20 minutes, 0 = never).
- Wake on a PWR press and ignore that press as a normal single-click action.
- Keep the last successfully fetched todo list on the e-paper while offline and
  after power-off; show a small `OFFLINE`/`OFF` indicator in the top bar instead
  of replacing the list with a full-screen message.
- Preserve the v5 compact five-todo, button-only UI and all existing Wi-Fi,
  settings, recorder, menu, factory-reset and security behaviour.

## 2. Baseline (v6)

The current home screen shows up to five open todos at the 5 × 7 font, with no
touch, no bottom instructions, no status line and no “syncing” text. Background
work runs every five minutes and the e-paper is refreshed only when the visible
frame changes. The idle timeout, wake handling and durable todo cache are in
place; v7 adds categories and a slightly larger todo font on top.

## 3. Design

### 3.1 Idle timeout configuration

- `app_config_t` gains `uint16_t idle_power_off_min`.
- Default: `APP_CONFIG_IDLE_OFF_DEFAULT_MIN` = 20 minutes; `0` disables idle
  power-off. The accepted range is 0–1440 minutes.
- Stored as `idle_off` (u16) in the `dexcfg` NVS namespace.
- Exposed by `GET /api/settings` and accepted by `POST /api/settings`.
- The settings page has a numeric “Power off after idle (minutes)” field.

### 3.2 Activity tracking

- `board_note_activity()` records the current monotonic second; every button
  press (BOOT or PWR) calls it from the debounced button task.
- Successful settings and Wi-Fi changes from the web page call it too.
- The UI checks every 60 seconds whether `board_idle_seconds()` has reached the
  configured timeout. Background network polls do **not** reset the timer.
- The check is suspended while a recording is in progress; the idle clock is
  kept fresh so the timeout starts again when recording stops.
- The check is also suspended during a factory reset.

### 3.3 Power-off and wake

- `handle_power_off()` no longer renders a dedicated full-screen “Power off”
  page. It returns to the home screen, sets an `OFF` marker in the top bar,
  forces one e-paper refresh, waits for any held button to be released, and then
  calls `board_power_off()`.
- `board_power_off()` keeps the deep-sleep PWR wake configured with an internal
  pull-up (`gpio_sleep_set_pull_mode` + ext1 `ANY_LOW`), then drops the battery
  latch. On battery the board is cut completely; on USB it parks in deep sleep.
- The button task waits for the PWR press that powered the board on (or woke it)
  to be released before it starts sampling, so the wake press cannot become a
  single click or a 3-second long press that immediately powers the device off
  again.
- A 3-second PWR hold still powers off immediately. Powering off waits for the
  hold to end before sleeping, which avoids a deep-sleep wake loop on USB.

### 3.4 Durable todo cache

- After a successful todo fetch, `net_client` writes a versioned blob
  (`magic`, version, count, `have_data`, items) to the `dextodo` NVS namespace.
- The blob holds five all-category rows and five rows per configured category.
  Names use a 64-byte slot so the blob stays around 5.2 KB in the 24 KB NVS
  partition.
- The blob is only written when the list actually changes, to limit flash wear.
  Replacing it still needs room for the old and new copy, so on
  `ESP_ERR_NVS_NOT_ENOUGH_SPACE` the old blob is erased and the new one written.
- `net_client_init()` loads the blob before `ui_start()`, so the first home
  paint already has the last list. A successful “all clear” is cached as
  `have_data` with count 0.
- Failed or offline fetches leave the cache untouched.

### 3.5 Offline/off display

- `draw_home()` keeps cached todos and adds a right-aligned top-bar label:
  - `OFF` while a power-off is pending;
  - `OFFLINE` when configured and not connected. Reconnect attempts do not
    briefly hide it, so a failed retry does not toggle the e-paper.
- The REC indicator sits after the category label (dot at x = 104) and the busy
  hourglass shares that slot, leaving room for the status label before the
  battery icon.
- A full-screen empty state is used only when there are no cached todos:
  `Not configured`, `All clear`, `Offline`, `Error` or `Checking...`.
- On wake, the first paint removes the retained `OFF` marker and redraws the
  cached list immediately.

### 3.6 Boot/wake timing

- `app_main` logs `board ready`, `ui started` and `ready` with millisecond
  offsets from the start of `app_main`, plus the deep-sleep wake cause.
- The UI logs the first successful e-paper paint.
- Wi-Fi logs the connection time and `net_client` logs the first todo fetch.
- These logs replace guesses with measurable values on real hardware.

### 3.7 Category configuration

- `app_config_t` gains `category_count` and up to
  `APP_CONFIG_CATEGORY_MAX` (8) names of `APP_CONFIG_CATEGORY_LEN` (32) bytes.
- Stored as `cat_n` plus `cat_0`…`cat_7` in the `dexcfg` NVS namespace. Unused
  keys are erased on save.
- `GET /api/settings` returns a `categories` array; `POST /api/settings` accepts
  one. Names are trimmed, rejected when empty/oversized/control characters, and
  de-duplicated case-insensitively. A missing field keeps the saved list; an
  empty array clears it.
- The settings page shows the current list with **Remove** buttons and an input
  plus **Add** button (up to 8 names, 31 characters each).

### 3.8 Category fetch, filtering and cache

- Each refresh makes one all-categories request and one request per configured
  category. The configured server URL is the base before `/v1` and `/hooks`
  (often `.../api` on a LAN server, or just the host for a Funnel root); the
  firmware appends the API path:
  - all: `GET <server>/v1/todos?done=false&limit=25&includeArchived=false`;
  - category: `GET <server>/v1/todos?done=false&limit=5&includeArchived=false`
    plus `&category=<URL-encoded-name>`.
- `net_todo_t` carries the todo category (a string, or an object with `name`).
  Up to 25 all-category items are kept in RAM, and five items per category.
- The all-category list and the per-category lists are stored separately. The
  ALL view uses the first five all-category rows; each configured category view
  returns its own fetched list directly, without depending on the all-category
  limit or sort order.
- If a category was added after the last fetch and has no list yet,
  `net_client_get_todos_by_category()` falls back to filtering the all-category
  snapshot until that category's request completes.
- If the all-category request fails, the old lists and cache are kept. If an
  individual category request fails, that category keeps its previous rows.
- The NVS cache (version 5) stores the first five all-category rows plus the
  fetched rows and names for every configured category. It caches
  name/due/category/done in compact slots to keep the blob within the 24 KB NVS
  partition; ids are not needed for display.

### 3.9 Gestures and home layout

- The debounced button task counts PWR clicks. It emits single/double when the
  350 ms multi-click window expires and triple immediately on the third release;
  a long press or the factory-reset combo clears the pending count.
- **PWR double click** on the home screen advances `ALL` → first configured
  category → … → last category → `ALL`. With no configured categories it stays
  on `ALL`.
- **PWR triple click** opens the settings screen from home and closes it from
  settings. A **single click** still closes settings, refreshes from home,
  selects menu items, and cancels a recording.
- The top bar draws the selected category immediately right of `dex`, truncated
  with `..` if needed, or `ALL` when no filter is active. Only that category's
  todos are rendered, still at most five rows.
- Todo names use a broadened 10 × 10 expansion of the existing 5 × 7 glyphs with
  an 11 px advance and 11 px line height. Every source column is doubled so the
  strokes stay uniform. Three lines still fit in a 33 px row, so five rows
  continue to fit the 200 × 200 panel. The due-date line keeps the original
  5 × 7 font.

### 3.10 TLS trust for Tailscale

- Tailscale Funnel certificates now chain through Let's Encrypt `Root YE`,
  which is newer than the roots in this ESP-IDF. The custom CA bundle adds it
  for general HTTPS hosts.
- `*.ts.net` URLs use an embedded PEM with `Root YE` and `ISRG Root X1/X2`.
  mbedTLS stops at `Root YE`, so it does not validate the server's cross-signed
  X2/X1 chain. That avoids an RSA verification that failed with an MPI
  allocation error during the handshake.
- The 32 KB HTTP response buffer is static, leaving a larger contiguous heap for
  TLS. Hostname and validity checks remain enabled.

### 3.11 System power management

- `CONFIG_PM_ENABLE` is disabled. ESP-IDF calls `esp_pm_impl_isr_hook` on every
  interrupt when PM is compiled in; on the idle core it can take the PM lock and
  enter a frequency/mode switch while the other core is in a flash cache-disable
  operation (NVS cache/settings erase). The two cores then wait on each other
  and the interrupt watchdog resets the device.
- The CPU runs at the default 160 MHz. Light sleep was already disabled at
  runtime, and Wi-Fi modem sleep is configured separately, so the practical
  idle-power impact is small compared with the NVS/flash deadlock risk.
- Boot logs now report whether a cached todo list was found.

## 4. Tasks

- [x] Add `idle_power_off_min` to `app_config`, NVS load/save, defaults and
      range clamping.
- [x] Add the field to `GET/POST /api/settings` with validation.
- [x] Add the numeric field to the settings page and send it on save.
- [x] Add board activity tracking; reset on button presses and successful web
      settings/Wi-Fi changes.
- [x] Add the 60-second UI idle check, recording/reset suppression, and
      configurable “never”.
- [x] Replace the full-screen power-off page with the retained list + `OFF`
      marker.
- [x] Wait for PWR release before deep sleep and ignore the wake press.
- [x] Configure the PWR pull-up for deep-sleep ext1 wake.
- [x] Persist the last todo list in NVS and load it before the first paint.
- [x] Show `OFFLINE`/`OFF` in the top bar while keeping the cached list.
- [x] Add boot/wake/paint Wi-Fi/fetch timing logs.
- [x] Add persisted category list to `app_config` with NVS load/save.
- [x] Add `categories` to `GET/POST /api/settings` with trimming, limits and
      case-insensitive de-duplication.
- [x] Add the category add/remove list to the settings page.
- [x] Parse the todo category, fetch the all-category list, and fetch every
      configured category explicitly.
- [x] Store the all-category list and each configured category's list
      separately.
- [x] Add `net_client_get_todos_by_category()` with case-insensitive matching.
- [x] Extend the todo cache to the separate all-category + per-category lists
      (version 5).
- [x] Add PWR click counting and the triple-click board event.
- [x] Cycle categories on double click, with wrap back to `ALL`.
- [x] Map triple click to settings and remove it from double click.
- [x] Show the selected category in the top bar next to `dex`.
- [x] Add the broadened 10 × 10 todo-name font, keep the due date at 5 × 7, and
      verify the five-row layout still fits.
- [x] Shrink the todo cache slots, keep five rows per category, and replace the
      old blob when NVS reports `ESP_ERR_NVS_NOT_ENOUGH_SPACE`.
- [x] Add Let's Encrypt `Root YE` to the CA bundle and pin the Let's Encrypt
      roots for `*.ts.net` so the cross-signed X2/X1 chain is not walked.
- [x] Move the 32 KB HTTP response buffer out of the heap.
- [x] Update `README.md`, `AUDIT.md` and this plan.
- [x] Rebuild for `esp32s3`.

## 5. Validation

- [x] `idf.py build` succeeds (`dex.bin` 0x135e10 bytes; 59% partition free, no
      warnings).
- [x] Code review: background polls do not call `board_note_activity()`.
- [x] Code review: a recording cannot be cut by the idle timer, and the idle
      clock is refreshed while recording.
- [x] Code review: the cache is only written after a successful fetch and only
      when the list changes.
- [x] Code review: the cache is loaded before `ui_start()` creates the first
      frame.
- [x] Code review: the wake PWR press is consumed before normal button sampling.
- [x] Code review: `OFF`/`OFFLINE` labels fit before the battery icon and do not
      overlap REC or the hourglass.
- [x] Code review: an incomplete click sequence cannot emit a stale single or
      double action while PWR is held or after a long press.
- [x] Code review: category filtering is case-insensitive and `ALL` passes no
      filter.
- [x] Code review: each configured category is fetched with an URL-encoded
      `category` parameter and the all-category request still runs.
- [x] Code review: the all-category list is capped at 25 items and each
      category list at five; the lists are stored separately rather than merged.
- [x] Code review: an all-category failure keeps the old cache; a single
      category failure keeps that category's previous rows.
- [x] Code review: category names fit the 32-byte config field and the top bar
      truncates instead of overflowing.
- [x] Code review: five 33 px rows with three 11 px name lines (plus a 5 × 7
      due line) stay inside the 200 × 200 panel.
- Hardware-only checks (not available here): measured wake latency, single-click
  wake on battery, power-latch release, e-paper retention after power removal,
  deep-sleep current, real idle power draw, triple-click feel, and the final font
  legibility on the physical panel.

## 6. Risks / out of scope

- On battery, the PWR button must keep the power latch closed until
  `board_init()` runs. A very short tap may be too brief; the safe gesture is a
  brief hold until the display starts updating. This is a hardware timing limit,
  not a software policy.
- USB power keeps the board alive after the latch is lowered, so “power off” is
  deep sleep there. The e-paper still retains the frame.
- The e-paper is 1-bpp and cannot dim; `OFF`/`OFFLINE` is a text indicator, not
  a dimmed backlight.
- The cache is a display convenience, not a second source of truth. Recording
  uploads and todo state still come from Rolodex.
- Idle power-off is allowed from the menu and settings screens. A web page that
  is only being viewed (with no save) does not reset the timer; saving settings
  or Wi-Fi does.
- Categories are display filters, not a full offline mirror. The cache holds the
  first five all-category rows plus up to five rows for each of the eight
  configured categories. RAM keeps up to 25 all-category rows, but only the five
  that can be shown are persisted.
- A refresh makes one all-category request plus one request per configured
  category. With eight categories that is nine GETs every five minutes; this is
  the cost of guaranteeing per-category coverage. A failed all-category request
  leaves the previous cache untouched.
- Category names are percent-encoded before being appended to the query string,
  so spaces and non-ASCII names cannot break the request line.
- DNS uses the DHCP-provided resolver first, then `1.1.1.1` and `8.8.8.8` as
  backup/fallback. A network that blocks outbound DNS can still prevent public
  Funnel names from resolving, and a failed lookup may add a few seconds of
  retry delay.
- The broadened 10 × 10 name font is a pixel expansion of the existing 5 × 7
  glyphs; the due date uses the original 5 × 7 font. Both are uppercase/lowercase
  ASCII only; non-ASCII todo text appears as `?`.
