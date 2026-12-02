# dex — feature plan (v5): compact five-todo home screen, no touch

Status legend: `[ ]` not started, `[~]` in progress, `[x]` done.

## 1. Goals

- Show up to five open todos on the home screen instead of one.
- Shrink each todo from the 10 × 14 font (scale 2) to the 5 × 7 font (scale 1)
  so the list fits in the 200 × 200 panel.
- Remove the small instruction/status text at the bottom of the home screen,
  including the "syncing…" wording, and use that space for the list.
- Remove touch support entirely: the FT6336 component, tap events, gear/checkbox
  hit areas, and the debounced PATCH path that only touch could trigger.
- Keep BOOT/PWR gestures, the BOOT-hold menu, recording, settings, Wi-Fi,
  battery, power-off, and factory-reset behaviour unchanged.

## 2. Design

### 2.1 Todo data

- `net_client` requests `GET /api/v1/todos?done=false&limit=5&includeArchived=false`.
- Up to `NET_TODO_MAX` (5) items are stored in server order and copied to the UI
  with `net_client_get_todos()`.
- The first item is still exposed through `net_status_t.todo` so the settings
  page keeps showing the next todo without knowing about the list.
- The periodic-refresh snapshot compares the whole list, so an unchanged
  background fetch does not wake the e-paper.
- The response buffer is raised to 12 KB to fit five full todo objects.

### 2.2 Home layout

- Top bar: `dex`, a small REC dot while recording, the busy hourglass, and the
  battery icon when USB is present. The touch-only gear is gone.
- Content area starts at y = 33. Five rows are 33 px tall:
  - a 5 × 5 bullet at x = 8;
  - the title wrapped at scale 1 over up to three lines (29 characters per
    line, 10 px line height).
  - if the todo has a due date, the title gets two lines and `Due YYYY-MM-DD`
    uses the third.
- No footer instructions, no status line, no "syncing" text, and no checkbox.
- Empty states are centred in the content area: `All clear`, `Not configured`,
  `Offline`, `Error`, or `Checking...` before the first successful fetch.

### 2.3 Touch removal

- Delete `components/touch_panel/` and remove it from the UI build.
- Remove the touch event, tap hit-testing, gear/checkbox actions, debounce timer,
  optimistic done state, and `net_client_patch_done()` / PATCH worker path.
- Remove the now-unused gear and checkbox drawing helpers as well.
- Rename the shared I²C pin macros to `BOARD_I2C_SDA` / `BOARD_I2C_SCL`; the bus
  remains for the ES8311 codec.
- Complete todos from the Rolodex app or web UI instead of the device.

## 3. Tasks

- [x] Add `NET_TODO_MAX` and fetch up to five open todos.
- [x] Parse an array of todos, expose `net_client_get_todos()`, and keep the
      first item in `net_status_t` for the settings page.
- [x] Include the full list in the periodic-refresh snapshot.
- [x] Replace the one-todo home screen with five compact rows at scale 1.
- [x] Remove the home footer instructions, sync/status line, and "syncing"
      wording.
- [x] Add a small REC indicator in the top bar so recording still has feedback.
- [x] Remove touch includes, events, hit-testing, debounce, and PATCH flow.
- [x] Delete the `touch_panel` component and update the UI/board/I²C references.
- [x] Update `README.md` and `AUDIT.md` for the button-only UI and todo list.
- [x] Rebuild for `esp32s3`.

## 4. Validation

- [x] `idf.py build` succeeds (`dex.bin` 0x132340 bytes; 59% partition free, no
      warnings).
- [x] Code review: five rows fit from y = 33 to y = 198, with three 10 px text
      lines per row.
- [x] Code review: a due date uses the third line only when present; a title
      without a due date can use all three lines.
- [x] Code review: an unchanged periodic fetch does not notify the UI because
      the snapshot now includes the todo array.
- [x] Code review: no remaining references to `touch_panel`, `touch_start`, tap
      events, the debounce timer, or `net_client_patch_done`.
- Hardware-only checks (not available here): real 5-todo wrapping, long-title
  truncation, due-date alignment on the panel, and the REC dot.

## 5. Risks / out of scope

- At most five todos are shown; there is no scrolling or pagination.
- Titles longer than three lines are truncated on the device; the full title is
  still available in Rolodex.
- On-device todo completion is gone with touch. This is intentional; use the
  Rolodex app or web UI.
- The home screen no longer shows queued-recording counts or network error
  details. The settings page still shows queue length and the last API result.
- Touch hardware remains on the board but is unused; the firmware supports both
  V1 and V2 layouts with the same 4 MB image.
