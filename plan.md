# dex — feature plan (v4): multiple saved Wi-Fi networks

This plan covers one request: remember more than one Wi-Fi network and connect
automatically to whichever saved network is available. It builds on the
completed v3 work (BOOT-hold menu, clear-recordings, Tailscale/SNTP support, and
the security/SOLID audit) and leaves that behaviour intact.

Status legend: `[ ]` not started, `[~]` in progress, `[x]` done.

## 1. Goals

- Save several SSID/password pairs (for example home, work, and a phone
  hotspot) and keep them across reboots.
- On boot and after a disconnect, join the saved network that is currently
  available, preferring the strongest signal.
- Keep working with hidden networks and with the existing single-network NVS
  data from older firmware.
- Add and remove networks from the settings page without rebooting; the device
  starts using a newly saved network in the background.
- Leave the provisioning SoftAP, captive DNS, settings server, SNTP, queue,
  menu, and reset behaviour unchanged except where the new feature requires it.

## 2. Current state and constraints

- The firmware targets ESP-IDF 5.5.x / ESP32-S3. Behaviour is verified by
  compilation and code review; hardware (radio, e-paper, SD, buttons) is not
  available in this environment.
- Wi-Fi was single-network: `wifi_ssid` / `wifi_pass` in NVS, one retry timer,
  and a reboot after saving credentials.
- The settings HTTP server only runs while the QR/settings screen is open. The
  provisioning AP is open and unauthenticated — a documented audit risk that is
  not changed by this feature.
- `net_client` only consumes `wifi_manager_sta_connected()`, so it does not need
  to know about the network list.
- Up to eight networks keeps the NVS footprint and the settings page small.

## 3. Design

### 3.1 Storage and migration

- Keep the existing NVS namespace `dex`.
- New keys:
  - `wifi_count` — number of saved networks (`0..8`).
  - `wifi_s0` … `wifi_s7` — SSIDs.
  - `wifi_p0` … `wifi_p7` — passwords.
- On load, read `wifi_count` and the indexed keys. If no indexed network is
  present but the legacy `wifi_ssid` / `wifi_pass` keys exist, copy them to slot
  0, persist the new layout, and erase the legacy keys.
- Saving an existing SSID updates its password in place (preserving order);
  a new SSID is appended. When all eight slots are full the API returns a
  conflict instead of silently evicting a network.
- Removing a network shifts the remaining entries down and persists the new
  count. The in-memory list is rolled back if the NVS commit fails.

### 3.2 Connection manager

A dedicated `wifi_connect` task replaces the old single-network retry timer.

- Wake it with a binary semaphore (“kick”) after boot, save, remove, AP stop,
  or an unexpected disconnect. A 60 s timeout also provides a slow retry poll
  so a router that returns is eventually found.
- Each round, if the station is not connected:
  1. Scan for visible APs (serialised with the settings-page scan by a mutex).
  2. Match scan results against the saved SSIDs and keep the best RSSI per
     saved network.
  3. Try visible saved networks strongest-first; then try networks that were
     not seen in their saved order, so hidden SSIDs still work.
  4. Configure the station, call `esp_wifi_connect()`, and wait up to 15 s for
     `IP_EVENT_STA_GOT_IP` or `WIFI_EVENT_STA_DISCONNECTED`.
  5. On failure, drain the disconnect event before the next candidate so a late
     event cannot be mistaken for the next network’s failure.
- The event handler updates connected/connecting state, copies the IP and SSID,
  and sets event-group bits. It never scans or blocks on a long operation.
- A status mutex protects the network list, current/connecting SSID, IP, and
  connection flags. Scans are never performed while holding that mutex.

### 3.3 APIs and settings page

- `wifi_manager_get_status()` now reports `connecting` and `saved_count`.
- New APIs:
  - `wifi_manager_remove_network(ssid)`.
  - `wifi_manager_get_saved_networks(out, max)` (copies the list and reports
    which entry is connected or being tried).
- HTTP:
  - `GET /api/networks` — saved-network list.
  - `POST /api/wifi/remove` — remove one network (JSON body).
  - `POST /api/wifi` — add/update a network and **do not reboot**.
  - `POST /api/reset` — still forgets every network and reboots.
- `/api/status` includes `saved_count` and `connecting`.
- The settings page lists saved networks with `CONNECTED` / `TRYING` chips and
  a `Remove` button, explains strongest-signal selection, shows multi-network
  wording in the status banner, and reports newly saved networks as “connect
  when in range” instead of “restarting”.

### 3.4 AP and power behaviour

- Opening settings still starts `WIFI_MODE_APSTA` plus captive DNS; closing it
  returns to `WIFI_MODE_STA` when at least one network is saved.
- With no saved networks, closing settings still stops Wi-Fi completely to save
  power. Wi-Fi also stays idle at boot until setup when nothing is saved.
- Factory reset and `/api/reset` still erase/forget everything and reboot.

## 4. Tasks

- [x] Add `WIFI_MANAGER_MAX_NETWORKS`, saved-network status fields, and the
      saved-network API types.
- [x] Load/persist the indexed NVS layout and migrate `wifi_ssid`/`wifi_pass`.
- [x] Replace the retry timer with a connection-manager task, kick semaphore,
      connection result event group, status mutex, and scan mutex.
- [x] Select the strongest visible saved network, then fall back to saved order
      for hidden/unseen networks.
- [x] Handle GOT_IP/disconnect events without blocking the Wi-Fi event task.
- [x] Add `wifi_manager_save_credentials()` update-in-place semantics and the
      eight-network limit.
- [x] Add `wifi_manager_remove_network()` with in-memory rollback on NVS error.
- [x] Add `wifi_manager_get_saved_networks()`.
- [x] Keep `wifi_manager_forget_credentials()` as “forget all networks”.
- [x] Preserve AP enable/disable, captive DNS, settings URL, factory reset, and
      no-network power saving.
- [x] Add `GET /api/networks` and `POST /api/wifi/remove`.
- [x] Add `saved_count` / `connecting` to `/api/status`.
- [x] Remove the reboot from `POST /api/wifi`; keep it on `/api/reset`.
- [x] Build the saved-network list, remove buttons, and multi-network status
      wording in the settings page.
- [x] Update the README for multiple networks and the no-reboot save flow.
- [x] Rebuild for `esp32s3` and review locking/event races.

## 5. Validation

- [x] `idf.py build` succeeds (`dex.bin` 0x134e70 bytes, 59% partition free).
- [x] Code review: legacy migration path, full-slot handling, remove-current
      network, save-while-connected, AP start/stop, and no-network power-off.
- [x] Code review: cannot deadlock by scanning while holding the status mutex;
      the Wi-Fi event task only takes the mutex for short state updates.
- [x] Code review: a late disconnect event is drained before the next
      association attempt.
- Hardware-only checks (not available here): real RSSI-based selection, hidden
  SSID fallback, SoftAP stability during a background scan, and NVS migration
  from a device running the previous firmware.

## 6. Power tuning follow-up

The first multi-network build still woke the radio and server too often for a
battery-powered device. Background work now follows one rule: **no more often
than every five minutes, or immediately when the user interacts with the
device.**

- [x] Slow saved-network reconnects from 60 s to 5 min. A disconnect, save,
      removal, or AP stop still kicks an immediate attempt.
- [x] Slow the `net_client` background timer and per-slot status polling from
      2 min to 5 min.
- [x] Rate-limit the background todo fetch too, so a timer tick shortly after a
      user-triggered refresh does not cause a duplicate GET.
- [x] Keep button presses, finished recordings, Wi-Fi connects, todo updates,
      and settings-page saves/removes as immediate forced refreshes.
- [x] Slow the settings-page status polling from 10 s to 5 min, and refresh
      immediately when the tab becomes visible or regains focus.
- [x] Do not wake the UI for a periodic network refresh that returned the same
      visible state; the e-paper only updates when the framebuffer changes.
- [x] Document the power/background behaviour in the README.
- [x] Rebuild for `esp32s3`.

## 7. Risks / out of scope

- Scanning while the SoftAP is active can briefly disturb AP clients. The
  connection task delays a kicked scan by 300 ms so an HTTP response can be
  sent first; a client that polls immediately may still see one failed request.
- A newly saved network is not forced over an existing good connection. The
  device stays on the current network and uses the new list on the next
  reconnect, avoiding unnecessary drops.
- Passwords remain unencrypted in NVS, the provisioning AP remains open, and
  the settings server remains unauthenticated. These stay in the audit backlog;
  this change does not make them worse beyond storing a few more SSIDs.
- Out of scope: WPA2 provisioning AP, setup tokens, NVS encryption, per-network
  static IP/DNS settings, and network priority reordering beyond saved order.
