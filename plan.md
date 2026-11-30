# dex — feature plan (v3)

This plan replaces the previous milestone document. It covers three requests:

1. **Device menu** opened by holding the top (BOOT) button for 4 seconds, with a
   confirmation flow for deleting recordings, and a structure that makes adding
   options cheap.
2. **Security and SOLID audit** of the repository, plus fixes for the cheap,
   low-risk findings. The full report lives in [AUDIT.md](AUDIT.md).
3. **Tailscale server endpoints**: verify that a tailnet address already works,
   close the real gap (HTTPS certificate validation needs a correct clock), and
   document the supported forms.

Status legend: `[ ]` not started, `[~]` in progress, `[x]` done.

## 1. Goals

- Holding **BOOT** for 4 s opens a menu. Short **BOOT** taps move to the next
  option. **PWR** performs the selected option.
- First option: **Clear recordings** — deletes every queued recording from RAM
  and every `rec-*.wav`/`.part` file under `/sdcard/dex`, with an explicit
  “are you sure” step.
- Last option: **Back to home** (return to the main menu/home screen).
- Adding a new option must be a table entry plus an action function, not another
  pile of `if` statements in the input handler.
- The menu must not break existing gestures: BOOT tap still records, PWR
  single/double/long and the 15 s factory-reset combo keep working.
- A Tailscale MagicDNS name (`https://host.tailnet.ts.net`) or tailnet IP
  (`http://100.x.y.z:port`) must work in the existing server URL field.
- The audit must identify concrete issues, rank them, and record what was fixed
  versus what remains accepted/backlog.

## 2. Current state and constraints

- Firmware targets ESP-IDF 5.5.x / ESP32-S3. The build in this environment can
  be compiled, but hardware behaviour (e-paper, SD, buttons, codec) cannot be
  exercised here.
- The server URL is already free-form (`http://` or `https://`), all HTTP
  clients attach `esp_crt_bundle`, and the certificate bundle is enabled.
- SNTP is compiled in (`CONFIG_LWIP_SNTP_*`) but nothing starts it. HTTPS
  certificate validation therefore fails until the clock is valid — the main
  reason a `https://…ts.net` endpoint would not work out of the box.
- The recorder owns a linked queue of SD-backed or RAM-backed WAV items. The
  network worker takes the head item and uploads it outside any queue lock, so
  a naive “delete everything” would race with an in-flight upload.
- The settings HTTP server is intentionally only up while the QR/settings screen
  is visible. It has no authentication; that is a documented risk in the audit.

## 3. Feature A — device menu

### 3.1 Input map after this change

| Context | BOOT short | BOOT hold 4 s | PWR short | PWR double | PWR hold 3 s |
| --- | --- | --- | --- | --- | --- |
| Home | start/stop recording | open menu | sync/cancel recording | settings | power off |
| Menu list | next option | close menu | run option / enter confirm | ignored | power off |
| Menu confirm | cancel | cancel | confirm action | ignored | power off |
| Settings | — | — | close | close | power off |

The 15 s BOOT+PWR factory-reset combo wins over everything and is unchanged.

### 3.2 Extensible menu model

`components/ui/ui.c` gets a small table:

```c
typedef struct {
    const char *label;          /* main row text                       */
    const char *hint;           /* secondary row text                  */
    menu_kind_t kind;           /* ACTION or BACK                      */
    bool confirm;               /* require a second PWR press          */
    const char *confirm_title;  /* shown in the confirmation screen    */
    const char *confirm_hint;
    esp_err_t (*action)(char *message, size_t message_len);
} menu_item_t;
```

- A new option is one table row + one action function. The navigation and
  confirmation code is generic.
- The list scrolls a three-row window, so the table can grow past the screen.
- The action writes a short result string (`cleared 3 recordings`) which is
  rendered under the list until the next interaction.

### 3.3 Clear-recordings semantics

New public recorder API:

```c
esp_err_t recorder_clear_all(uint32_t *removed);
```

- Refuses while a capture session is active (`ESP_ERR_INVALID_STATE`).
- Detaches the whole queue, deletes RAM buffers and SD files.
- Deletes leftover `rec-*.wav` and `rec-*.part` files that were not in the queue
  (for example more than the 64 items recovered at boot).
- Uses per-item reference counts so an item currently being uploaded is not
  freed or unlinked underneath the network worker. Its file is removed by the
  uploader’s normal `recorder_item_sent()` path when the request finishes.
- The UI shows a confirmation screen first: “Clear all recordings?”, with
  `PWR: yes` and `BOOT: no`.

### 3.4 Tasks

- [x] Add `BOARD_EVENT_BOOT_LONG` and 4 s detection in `components/board`.
- [x] Suppress the short BOOT click after a long hold and keep the factory-reset
      combo dominant.
- [x] Add `recorder_clear_all()` with item reference counting and orphan-file
      cleanup.
- [x] Make `recorder_get_status()` read the queue count under the queue lock.
- [x] Add `SCREEN_MENU`, the `menu_item_t` table, list/confirm rendering, and
      BOOT/PWR routing in `components/ui`.
- [x] Add the Clear recordings option with confirmation, plus the final
      Back to home option.
- [x] Update the home-screen footer to advertise “hold BOOT: menu”.
- [x] Update README input documentation.

## 4. Feature B — Tailscale server endpoint

### 4.1 What already works

- `server_url` is not hard-coded and accepts any absolute `http://` or
  `https://` URL (up to 159 characters).
- All GET/POST/PATCH clients attach the full Espressif certificate bundle.
- A tailnet `100.x.y.z` address over plain HTTP works today (the link is already
  encrypted by WireGuard).
- A MagicDNS `https://host.tailnet.ts.net` URL should work through the normal
  DHCP/DNS path, provided the clock is correct for certificate validation.

### 4.2 The real gap

ESP32 has no battery-backed RTC. On boot the clock is near 1970, so mbedTLS
rejects a valid Tailscale/Let’s Encrypt certificate. Start SNTP once the station
gets an IP.

### 4.3 Tasks

- [x] Add a small `time_sync` component that starts SNTP on `GOT_IP`
      (`pool.ntp.org`, non-blocking, idempotent).
- [x] Wire it into the Wi-Fi connect path in `main/app_main.c`.
- [x] Add a short explanation and example to the settings page and README:
      MagicDNS HTTPS, tailnet IP HTTP, and the note that HTTPS needs time sync.
- [x] Keep URL validation strict enough to reject control characters while still
      accepting ports, paths, DNS names and IPv4 addresses.

## 5. Feature C — security and SOLID audit

### 5.1 Deliverables

- [x] Write `AUDIT.md`: scope, threat model, findings with severity,
      file/function references, and remediation status.
- [x] Separate “fixed now” from “accepted risk” and “backlog”.

### 5.2 Cheap hardening implemented with this change

- [x] Start SNTP so HTTPS certificate validation actually works (also security).
- [x] Reject control characters/whitespace in `server_url`, and restrict the
      dynamic slug to URL-safe characters (prevents path injection and malformed
      requests from the settings API).
- [x] Require `Content-Type: application/json` on state-changing HTTP endpoints
      (blocks simple cross-site form POSTs / CSRF).
- [x] Send `X-Content-Type-Options`, `X-Frame-Options`, `Referrer-Policy` and a
      restrictive CSP on the settings page.
- [x] Drop oversized/corrupt SD recordings instead of retrying them forever.
- [x] Prefer checking truncation on URL/auth buffers built with `snprintf`.

### 5.3 Known issues reported but not fully fixed

These are documented in `AUDIT.md` with rationale:

- The on-demand settings server has no authentication, and the provisioning AP
  is open. Anyone in range while the QR screen is open can change Wi-Fi/server
  settings or trigger a reset. Recommended next step: per-boot setup token in
  the QR URL plus a WPA2 AP, or restrict the server to AP clients.
- Wi-Fi passwords and API keys are stored unencrypted in NVS. Recommended:
  NVS encryption with an eFuse/key partition.
- Plain `http://` to a non-tailnet LAN host sends bearer keys and audio in clear.
  Recommended: HTTPS or a tailnet address.
- No request rate limiting. The page/server only run on demand and bodies are
  capped at 4 KB, which limits the blast radius.

## 6. Validation

- [x] `idf.py build` for `esp32s3` succeeds with no new warnings.
- [x] Review the menu state machine for all transitions (home → menu → confirm →
      action → menu → home; long BOOT exits; PWR long still powers off).
- [x] Review the clear-recordings race with an in-flight upload.
- [x] Verify the settings page still loads and saves with the new validations
      (code review; browser/hardware check still advisable).
- [x] Update the README.
- Hardware-only checks (not available here): real 4 s hold timing, SD deletion,
  first-boot SNTP, and an actual Tailscale HTTPS request.

## 7. Risks / out of scope

- Long-hold timing shares the 15 ms button poll; 4 s is approximate but stable.
- Deleting a recording that the server has already accepted but not yet finished
  processing does not cancel the server-side request; only local audio is
  removed. This matches the existing “delete after 202” policy.
- Tailscale itself is not embedded; the device only needs a reachable hostname
  or IP, which the existing network stack already provides.
- Out of scope: OTA, menu options beyond clear-recordings, WPA2 provisioning AP,
  NVS encryption, and a full HTTP auth redesign.
