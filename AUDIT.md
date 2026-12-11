# dex — security and SOLID audit

Date: 2026-12-09

Scope: the first-party firmware in `main/` and `components/`. Third-party
managed components, ESP-IDF, and the physical board are out of scope except
where their configuration affects security.

Threat model: someone within Wi-Fi range while the on-demand setup screen is
open, a malicious web page in a browser on the same LAN, a stolen device whose
flash is dumped, and a corrupted/untrusted microSD card. The backend
(Rolodex) and the Tailscale network are trusted.

Status legend: **Fixed** = changed in this pass, **Mitigated** = practical
barrier added but root cause remains, **Accepted** = documented residual risk,
**Backlog** = recommended follow-up.

## Findings

| ID | Severity | Finding | Status |
| --- | --- | --- | --- |
| S1 | High | On-demand settings server has no authentication; provisioning AP is open | Accepted / Backlog |
| S2 | Medium | Wi-Fi password and API keys stored unencrypted in NVS | Accepted / Backlog |
| S3 | Medium | Plain `http://` to a non-tailnet host sends bearer keys and audio in clear | Accepted (documented) |
| S4 | Medium | HTTPS certificate validation fails without a valid clock (Tailscale HTTPS) | Fixed |
| S5 | Medium | State-changing endpoints lacked CSRF/content-type barriers and Host checks | Mitigated |
| S6 | Medium | `server_url`, slug, API keys and `state` accepted arbitrary/oversized input | Fixed |
| S7 | Low | Oversized/corrupt SD recordings could block the upload queue forever | Fixed |
| S8 | Low | Queue length was read without the queue lock (data race) | Fixed |
| S9 | Low | No rate limiting on the HTTP API | Accepted (bounded) |
| S10 | Low | Silent `snprintf` truncation in URL/auth construction | Fixed |
| S11 | Info | Settings page output could have been XSS-prone | Verified safe |
| S12 | Info | TLS uses the Espressif CA bundle; `*.ts.net` pins Let's Encrypt roots | Accepted |
| S13 | Low | Last todo list is cached unencrypted in NVS and shown while offline | Accepted (same as S2) |

### S1 — Unauthenticated settings server and open SoftAP (High)

`components/web_server/web_server.c` registers `/api/settings`,
`/api/wifi`, `/api/wifi/remove`, `/api/networks`, `/api/scan` and `/api/reset`
without any authentication or authorization.
`components/wifi_manager/wifi_manager.c` configures the provisioning AP with
`WIFI_AUTH_OPEN`.

While the QR/settings screen is open, any client that can reach the device can:

- overwrite the Rolodex server URL and dynamic API slug/key,
- point the device at an attacker-controlled server, which then receives the
  next recording **and the existing bearer keys** (credential and audio
  exfiltration),
- add, replace, or remove saved Wi-Fi networks,
- call `POST /api/reset` and make the device forget every saved network,
- read nearby SSIDs and status (battery, queue, network names).

The server is not up permanently and only binds while the user opens the
screen, which limits the window. Secret values are not returned in full (only
`abcd...wxyz` hints), but configuration takeover is still possible.

Cheap mitigations applied now: state-changing routes require
`Content-Type: application/json`, bodies are capped at 4 KB, the server has 4
sockets and short timeouts, and the page sends restrictive security headers.
These are barriers, not authentication.

Recommended follow-up:

1. Generate a random per-boot setup token. Put it in the QR URL and require it
   as an `X-Dex-Setup` header (or `?t=`) for `/api/*`; show a short code on the
   e-paper for manual entry.
2. Switch the SoftAP to WPA2 with a random per-boot password displayed on the
   setup screen (and/or encode a Wi-Fi join QR).
3. When the AP is active, reject HTTP requests whose remote address is not on
   the AP subnet.
4. Consider a hardware “hold two buttons to enable setup” gate for high-risk
   operations such as reset.

### S2 — Secrets at rest are not encrypted (Medium)

`components/app_config/app_config.c` stores `std_key`, `dyn_key` and
`dyn_state` as plain NVS strings; `components/wifi_manager/wifi_manager.c`
stores the saved-network passwords in `wifi_p0` … `wifi_p7` (and the legacy
`wifi_pass`) the same way. Anyone who can read the flash image (physical access,
debug tools, a backup) can recover the Wi-Fi passwords and API keys.

Recommended follow-up: enable NVS encryption with a dedicated key partition
and an eFuse-protected key, or move long-lived secrets to a protected storage
partition. This needs a partition-table change and key provisioning, so it was
not done in this pass.

### S3 — Plain HTTP outside a tailnet (Medium)

`components/net_client/net_client.c` sends `Authorization: Bearer …` and WAV
files over whatever scheme is configured. `http://` on a normal LAN is
plaintext and can be observed by other devices on the network.

Mitigation: use `https://` or a Tailscale `100.x.y.z` / MagicDNS endpoint
(WireGuard encrypts the link). The settings page now says this explicitly. A
future option is to warn on the home screen when a non-tailnet `http://` URL is
configured.

### S4 — HTTPS without time sync (Medium)

The ESP32 has no battery-backed RTC. Before this pass nothing started SNTP, so
the clock was near 1970 and mbedTLS correctly rejected valid certificates. This
made a Tailscale `https://host.tailnet.ts.net` endpoint unusable and created
pressure to fall back to plain HTTP.

Fixed: `components/time_sync/` starts non-blocking SNTP after `GOT_IP`, and
`main/app_main.c` calls it from the Wi-Fi event path. The certificate bundle was
already enabled in `sdkconfig.defaults`.

### S5 — CSRF / DNS rebinding (Medium, mitigated)

The settings server has no origin/token check. JSON `Content-Type` blocks
simple cross-site form POSTs and the server never grants CORS, which stops the
easiest browser attacks. DNS rebinding against a LAN IP is still theoretically
possible, and a local process can call the API directly.

Fixed/mitigated: `request_is_json()` now gates `/api/settings`, `/api/wifi` and
`/api/reset`; the page sets `X-Content-Type-Options`, `X-Frame-Options`,
`Referrer-Policy` and a restrictive CSP. Full protection depends on S1
(authentication).

### S6 — Input validation (Fixed)

- `server_url` now must be an absolute `http://`/`https://` URL with a host and
  no whitespace/control characters. This prevents malformed URLs and
  request-line/header injection attempts. It is treated as the Rolodex base URL
  (for example `http://host:4000/api`, or just the host for a Funnel root); the
  firmware appends `/v1/...` or `/hooks/...` to it.
- `dynamic_slug` is limited to letters, digits, `-`, `_` and `.`, so it cannot
  inject path segments such as `../`.
- API keys reject control characters (they end up in an HTTP header).
- `state` rejects CR/LF (it is embedded in the multipart body).
- Category names are trimmed, limited to 8 × 31 bytes, reject control characters
  and are de-duplicated case-insensitively. They are percent-encoded before use
  as a query parameter.
- String fields that would be truncated are rejected instead of silently cut.

### S7 — Untrusted/oversized SD files (Fixed)

Recordings are loaded from `/sdcard/dex/rec-*.wav`. A huge or malformed file
used to make `post_recording()` return `ESP_ERR_INVALID_SIZE`, after which the
drain loop retried the same item forever and blocked every later recording.
The worker now drops such an item and records a visible local failure.

Path handling itself is conservative: names must match `rec-<digits>.wav`,
names are length-limited, and paths are built under the fixed `REC_DIR`.

### S8 — Queue count race (Fixed)

`recorder_get_status()` read `s_queued` without the queue mutex. It now takes
the lock. Item lifetime also gained reference counting so clearing the queue
cannot free a buffer or unlink a file that the network worker is still
uploading.

### S9 — Rate limiting (Accepted)

There is no per-client rate limit. The server is only up while the setup screen
is open, accepts at most 4 sockets, has 5 s send/receive timeouts, and caps JSON
bodies at 4 KB. A local attacker can still make noise or repeatedly trigger
Wi-Fi scans (which block the radio while running). A future token/auth layer
plus a small per-IP token bucket would remove this.

### S10 — Truncation (Fixed)

`components/net_client/` now uses a checked formatting helper for status,
upload, todo-fetch and todo-update URLs. A too-long URL is logged and fails
cleanly instead of silently addressing a different endpoint.

### S11 — Output encoding (Verified safe)

The embedded page uses `esc()` for every value inserted with `innerHTML`
(SSIDs, IPs, request IDs, status text) and `textContent` for the JSON result
body. No server-provided string is injected as HTML unescaped. The CSP added in
this pass provides defence in depth.

### S12 — Certificates (Accepted)

All HTTPS clients keep hostname verification enabled. Non-`*.ts.net` hosts use
the full Espressif CA bundle. For `*.ts.net` hosts the firmware pins the current
Let's Encrypt roots (Root YE and ISRG X1/X2); this narrows the trust set, avoids
the server's cross-signed X2/X1 validation path, and works around an RSA
verification that could exhaust the heap on the device. Other public CAs are not
accepted for `*.ts.net`, and a future Let's Encrypt root rotation will need the
pinned PEM updated. A compromised Let's Encrypt root could still intercept
traffic; for a personal device this is a reasonable trade-off. Pin the exact
host certificate instead if the deployment warrants it.

### S13 — Cached todo list at rest (Low, accepted)

`components/net_client/net_client.c` writes the last successfully fetched todo
list to the `dextodo` NVS namespace so the e-paper can keep showing it while
offline and after power-off. The cache contains up to five all-category todo
titles plus up to five titles for each of the eight configured categories (with
their due dates and category names), not API keys or Wi-Fi passwords. Names use
a compact 64-byte slot to keep the blob near 5.2 KB; if the 24 KB partition is
full, the old blob is erased and replaced. It has the same physical-access
exposure as the secrets in S2 and is erased by the factory-reset path
(`nvs_flash_erase`). The cache is never sent to the network; it is only read for
local rendering. If todo text is sensitive, enable NVS encryption together with
the S2 follow-up.

### Category configuration notes (v7)

- Categories are display filters, not an authorization boundary: they are edited
  by the same unauthenticated settings page as the rest of the Rolodex settings.
- `POST /api/settings` accepts at most 8 category names of 31 bytes each, trims
  surrounding whitespace, rejects control characters, and removes
  case-insensitive duplicates. `app_config_save()` clamps the count and forces
  NUL termination again.
- Category names are percent-encoded before being appended to the todo query
  string. Unreserved characters pass through; everything else becomes `%XX`, so
  spaces, `&`, `#`, quotes and non-ASCII bytes cannot inject or truncate the
  request line. The all-category request omits `category` entirely.
- The settings page escapes category names before inserting them into HTML, and
  the e-paper draws them with the bitmap font, so they cannot inject markup.
- Category names and cached todo categories are returned by `GET /api/settings` /
  the status view only inside the existing on-demand settings-server boundary.

### DNS fallback notes (v8)

- The device uses the DHCP-provided DNS first, then `1.1.1.1` as a backup and
  `8.8.8.8` as a last resort. This keeps public Funnel/tailnet names resolvable
  when a local resolver filters or cannot answer them.
- A DHCP-provided backup server is preserved; the public servers only fill empty
  slots.
- Networks that block outbound DNS still cannot resolve public names, and the
  fallback adds a few seconds of retry delay before a lookup finally fails.

### TLS trust notes (v9)

- The Tailscale Funnel certificate now chains through Let's Encrypt `Root YE`,
  which is newer than the root list in this ESP-IDF. A custom CA bundle entry
  adds it for non-tailnet HTTPS hosts.
- For `*.ts.net` hosts the firmware uses a pinned PEM containing `Root YE` and
  the older `ISRG Root X1/X2`. mbedTLS can stop at `Root YE` instead of
  validating the server's cross-signed X2/X1 chain. That avoids an RSA
  verification step that returned `MBEDTLS_ERR_RSA_PUBLIC_FAILED` combined with
  an MPI allocation failure on the device.
- Hostname verification and certificate validity checks stay enabled. Only the
  set of trusted roots is narrowed for `*.ts.net`.
- The 32 KB HTTP response buffer is now static rather than heap-allocated, which
  leaves a larger contiguous heap block for the TLS handshake.

### Power-management notes (v6)

- The idle timeout is validated to 0–1440 minutes (`0` = never) on the settings
  API and clamped again in `app_config_save()`.
- Only real interaction refreshes the idle clock: button presses and successful
  settings/Wi-Fi changes from the web page. Background polls do not.
- The idle timer is suspended while a recording is in progress so a recording
  cannot be cut off by a power-off.
- The button task consumes the PWR press that powered the board on before it
  starts normal sampling. This prevents the wake press from also running a
  single-click action or a 3-second power-off.
- The button task counts PWR clicks for the 350 ms window. A long press or the
  15-second factory-reset combo clears a pending single/double count, so it
  cannot fire a stale action afterwards.
- `board_power_off()` enables the PWR pull-up in deep sleep before lowering the
  battery latch, so a USB-powered board can wake on PWR.
- The todo cache is written only when the fetched list changes, which limits NVS
  wear. A failed or offline fetch leaves the previous cache intact.

## SOLID review

### Single Responsibility Principle

- `components/ui/ui.c` owns screen rendering, input routing, power and settings
  lifecycle (the largest file). It also runs the idle-timeout check. The menu
  table removes some branching, but the file should eventually be split into
  screens plus a small navigation core.
- `components/board/board.c` owns pins, power rails/latch, button gestures and
  the low-level activity timestamp. The idle *policy* lives in the UI, so the
  board layer does not need to know about `app_config` or screens.
- `components/wifi_manager/wifi_manager.c` owns STA/AP, saved networks in NVS,
  the connection manager, a captive DNS server and factory reset. The DNS
  server in particular is a separate responsibility.
- `components/net_client/net_client.c` owns HTTP, upload queue draining and the
  durable last-todo cache. Persistence could eventually move to a small storage
  helper if more cached views are added.
- `components/web_server/web_server.c` mixes routing, validation, JSON
  rendering and device policy. Extracting per-resource handlers would help.
- Good: `time_sync` was added as a focused component instead of stuffing SNTP
  into `wifi_manager` or `net_client`.

### Open/Closed Principle

- Menu options are now a table (`k_menu_items`): adding an option is a new row
  and an action, not a new branch in the event handler. This is the intended
  extension point.
- New board/UI events still require touching the two `switch` statements
  (`board.c`, `ui.c`). This is acceptable for a small embedded event enum; a
  dispatch table is optional.

### Liskov / Interface Segregation

- There is no inheritance hierarchy, so LSP is not directly applicable.
- `recorder.h` exposes item internals through `recorder_peek()` plus
  `recorder_item_*()`. The reference-count contract is now documented; a future
  improvement is a single `recorder_item_acquire()`/`release()` pair that hides
  the “peek then sent/drop” sequence.

### Dependency Inversion

- Modules depend on concrete headers rather than abstract interfaces. For
  firmware this keeps code small; events already use callbacks
  (`board`, `wifi_manager`, `net_client`, `recorder`) which is the important
  decoupling.
- `app_main.c` acts as the composition root, which is good.

### Other code-quality notes

- Several modules use global mutable state with ad-hoc `volatile` flags
  (`s_inflight`, `s_queued`, `s_recording`). The recorder queue now has explicit
  locking and reference counting; network/UI flags are still simple booleans
  because one writer/one reader dominates. Prefer `atomic_bool`/`atomic_uint`
  if more tasks start touching them.
- URL construction was duplicated in `net_client`; it is now behind
  `format_string()` with truncation checks.
- Error strings and status fields are fixed-size and copied with `snprintf`,
  which is consistent and safe, but truncation is silent in display paths; that
  is acceptable for UI text.

### Boot reliability note (v10)

- System power management (`CONFIG_PM_ENABLE`) is disabled. ESP-IDF compiles
  `esp_pm_impl_isr_hook` into every interrupt vector when PM is enabled; on an
  idle core it can enter a PM mode/frequency switch while the other core is
  disabling flash caches for an NVS erase. The two cores can then wait on each
  other until the interrupt watchdog resets the device. The CPU now stays at
  160 MHz; Wi-Fi modem sleep is independent and remains available.
- Boot logs report whether the cached todo list was loaded, so a future stall
  around NVS can be localized without an unreliable backtrace.

## Summary

The most serious issue is **S1**: while setup is open, the unauthenticated HTTP
API plus open SoftAP allows configuration takeover by anyone in range. It is
bounded by the on-demand screen and does not expose full secrets, but it should
be the next security task (setup token and/or WPA2 AP). **S2** (plaintext NVS)
and **S3** (plain HTTP outside a tailnet) are the next most relevant for a
stolen device or a hostile LAN. The changes in this pass close the practical
HTTPS/Tailscale gap and the easy injection/truncation/queue bugs.
