# dex

Firmware for the **Waveshare ESP32-S3-ePaper-1.54** (V1 and V2).

The firmware is a low-power companion for the **Rolodex** backend: it shows up
to five open todos on a 200 × 200 e-paper screen, records voice notes with the
BOOT button, posts them to a configurable dynamic API, and queues everything
while offline. Power and e-paper refreshes are treated as scarce resources.

## What it does

- Home screen shows up to five open todos from `GET <server>/v1/todos` (where
  `<server>` is the configured base URL, the part before `/v1` and `/hooks`) in
  a compact list. Long titles
  wrap over up to three lines; a due date, when present, uses the last line. The
  top bar shows the selected category (or `ALL`).
- **BOOT** tap starts a voice recording (max 60 s); another tap stops it and
  uploads it. **PWR** cancels a recording.
- Recordings are queued and sent in the order they were made. Uploading the next
  recording does not wait for the previous request to finish processing.
- Recordings are written to **microSD** first so they survive power loss; without
  a card they fall back to RAM (roughly 12 s of audio).
- Files are deleted from the card/RAM once the upload has been accepted.
- **PWR** single click runs all checks (API first), then redraws. **PWR** double
  click cycles the home screen through the configured todo categories, and a
  **PWR** triple click opens the QR/settings screen.
- The firmware is button-only; the touch panel is not used. Complete todos from
  the Rolodex app or web UI.
- Hold **BOOT for 4 seconds** to open the device menu. Short **BOOT** taps move
  to the next option and **PWR** selects it. The first option deletes all queued
  recordings (with a confirmation step); the last option returns home.
- Settings page configures the server base URL (the part before `/v1/...` and
  `/hooks/...`), standard API key, dynamic API name, dynamic API key, the
  `state` string sent with each recording, the idle power-off timeout, and a
  list of todo categories. It also shows device status, battery, queue length,
  and the last dynamic API result. The URL may be a LAN address such as
  `http://192.168.1.40:4000/api`, a **Tailscale MagicDNS** name such as
  `https://host.tailnet.ts.net`, or a tailnet `100.x.y.z` address. The last
  two only work when the device's Wi-Fi network can resolve and route the tailnet
  (see [Reaching a Tailscale-only service](#reaching-a-tailscale-only-service)).
- The SoftAP, captive DNS and settings HTTP server run **only** while the
  QR/settings screen is visible.
- Battery indicator in the top row while charging; battery voltage/percentage
  always shown on the settings page.
- The last successfully fetched todo list is stored in NVS. When the device is
  offline, or powered off, the list stays on the e-paper and the top bar shows
  `OFFLINE` or `OFF` instead of replacing the list with a full-screen message.
- After 20 minutes without a button press the device powers off. The timeout is
  configurable in the settings page (0 = never). A PWR click wakes it; on a
  battery a very short tap may not hold the power latch long enough for boot, so
  hold it briefly until the screen starts updating.
- Hold **PWR for 3 s** to power off immediately (on battery the power latch cuts
  the board completely). Hold **BOOT + PWR for 15 seconds** to erase all
  settings and reboot.

See [plan.md](plan.md) for the design and roadmap, and [AUDIT.md](AUDIT.md) for
the security and SOLID audit.

## Hardware

Waveshare ESP32-S3-ePaper-1.54 family, including the Touch variant. The
firmware does not use the touch panel and does not need PSRAM. It uses a 4 MB
flash layout, so the same binary works on V1 and V2 boards.

A **microSD card (FAT32)** is recommended: it makes the recording queue durable
across resets and power loss, and holds the full 60-second recordings.

| Signal | GPIO |
| --- | --- |
| EPD_PWR | 6 |
| EPD_BUSY | 8 |
| EPD_RST | 9 |
| EPD_DC | 10 |
| EPD_CS | 11 |
| EPD_SCK | 12 |
| EPD_MOSI | 13 |
| PWR button (BAT_KEY) | 18 |
| BOOT button | 0 |
| Codec I²C (ES8311) | 0x18 on SDA 47 / SCL 48 |
| I²S MCLK / BCLK / WS / DIN | 14 / 15 / 38 / 16 |
| Audio power / PA | 42 (active low) / 46 |
| microSD CLK / CMD / D0 | 39 / 41 / 40 (1-bit SDMMC) |
| Battery ADC | 4 (200K/200K divider) |
| Power latch (BAT_Control) | 17 (held high) |


## Build

Install **ESP-IDF 5.5.x** for the `esp32s3` target, then activate the ESP-IDF
environment and build. Pick the snippet for your shell:

```bash
# bash / zsh
. $HOME/esp/esp-idf/export.sh
idf.py set-target esp32s3
idf.py build
```

```fish
# fish
source $HOME/esp/esp-idf/export.fish
idf.py set-target esp32s3
idf.py build
```

`export.sh` is a bash/zsh script; sourcing it from fish fails with
`Unsupported use of '='`. Use `export.fish` in fish instead.

**Troubleshooting activation:** if the export step fails with
`openocd-esp32 ... libusb-1.0.so.0: cannot open shared object file`, install the
libusb runtime and retry:

```bash
sudo apt install libusb-1.0-0   # Debian/Ubuntu
```

## Using the device

1. Power on. The screen shows the open todo list, or a setup message if the
   device has no Rolodex settings yet.
2. Triple-click **PWR** to open the settings screen with a QR code.
3. If the device has no Wi-Fi yet, join the open **`dex-XXXX`** network shown on
   the screen. The captive portal usually opens the settings page; otherwise
   scan the QR code or browse to **http://192.168.4.1/**.
4. Pick a network, enter the password, and tap **Save network**. There is no
   reboot: the device keeps the settings page open and starts joining the
   network in the background. You can save more networks (for example home,
   work, and a phone hotspot) from the same page.
5. On the same settings page, fill in the **Rolodex** section: server base URL
   (for a LAN service usually `http://192.168.1.40:4000/api`; for a Funnel that
   serves `/v1` and `/hooks` at the root, just `https://host.tailnet.ts.net`),
   standard API key, dynamic API name (slug), dynamic API key, the state string,
   the idle power-off timeout (default 20 minutes; 0 = never), and any todo
   categories you want to switch between (up to 8; an empty list shows all
   categories). Save. The device appends `/v1/...` or `/hooks/...` itself.
6. Close the settings screen (single-click **PWR**). The device fetches the
   all-category list (up to 25 todos) and one list for each configured category
   (up to five each), shows the first five rows of the selected view, and caches
   both list types for offline category switching. Double-click **PWR** to
   advance through the categories; the last one wraps back to `ALL`.
7. Tap **BOOT** to record, tap it again to stop and upload. Complete todos from
   the Rolodex app or web UI.
8. Single-click **PWR** to run a manual refresh (drains the queue, polls pending
   statuses, then re-fetches the todo list before redrawing).
9. Hold **BOOT for 4 seconds** to open the menu. Tap **BOOT** to move to the next
   option and press **PWR** to select it. **Clear recordings** asks for
   confirmation, then removes queued audio from the card and RAM; **Back to
   home** leaves the menu. Hold **BOOT** again to close the menu at any time.
   The menu is unavailable while a recording is in progress; stop it first.
10. To wipe everything, hold **BOOT + PWR together for 15 seconds**. The screen
    shows a factory-reset message and the device reboots.
11. After the idle timeout, the screen keeps the todo list with a small `OFF`
    marker and the device powers down. Click **PWR** to wake it. While awake but
    disconnected, the list stays visible with `OFFLINE` in the top bar. Hold
    **PWR for 3 seconds** to power off immediately.

### Todo categories

The settings page lets you add up to eight category names. Matching follows the
Rolodex API and is case-insensitive. The home screen starts with `ALL`, which
omits the `category` filter; each PWR double click selects the next configured
category, then wraps back to `ALL`. The e-paper shows only the selected
category's open todos (up to five). Each refresh makes one all-category request
plus one request per configured category. The device appends `/v1/todos` to the
configured base URL and adds an URL-encoded `category=<name>` parameter; with the
example base this is
`http://192.168.1.40:4000/api/v1/todos?done=false&limit=5&includeArchived=false&category=home`.
Each category list is trimmed to the five rows the panel can show. The
all-category list and each category's fetched rows are stored separately in NVS,
so switching categories still works after a reboot, a power-off, or while
offline.

### Multiple Wi-Fi networks

The device remembers up to eight networks. On boot, and whenever the current
connection drops, it scans for visible saved networks and joins the one with the
strongest signal. Saved networks that are not visible are still tried in the
order they were saved, so hidden SSIDs keep working. The settings page lists the
saved networks and lets you remove one with **Remove**; **Forget all saved
networks** clears every entry and reboots into setup mode. Existing
single-network firmware is migrated automatically on first boot.

### Power and background work

Background network work is deliberately slow: saved-network reconnects are
retried every five minutes, and the device checks pending uploads/status and the
todo list at most every five minutes. Button presses, finished recordings, new
Wi-Fi connections, and settings-page actions kick an immediate check instead.
The settings page also refreshes its own status on focus or every five minutes,
not every few seconds. A background refresh that finds no change does not wake
the display; the e-paper is only refreshed when what it shows actually changes.
System dynamic frequency scaling and automatic light sleep are disabled on
purpose: ESP-IDF's PM idle ISR hook can deadlock with a flash erase (such as an
NVS cache or settings write) on the other core. The CPU stays at the default
160 MHz; Wi-Fi modem sleep still handles radio power separately.

The todo list returned by the last successful fetch is also written to NVS, and
only when it changes, so it survives a power-off and a dead battery. The cache
holds five all-category rows plus five rows for every configured category, which
is all the panel can display. Names are stored in compact 64-byte slots; if the
24 KB NVS partition is full, the old cache is dropped and replaced instead of
leaving a stale list. On boot the UI paints that cached list before the first
network request completes. If the device is offline, or is about to power off,
the list stays on screen and the top bar shows `OFFLINE` or `OFF`; a full-screen
empty state is used only when there is no cached list at all.

Idle power-off is enabled by default after 20 minutes. Only real interaction
resets the timer: a BOOT/PWR press, or a successful settings/Wi-Fi change from
the web page. Background polls do not. The timer is suspended while a recording
is in progress, and 0 in the settings page disables it. When it fires, the
device redraws the home screen with the `OFF` marker, waits for any held button
to be released, drops the battery power latch, and enters deep sleep. On USB the
board stays powered but sleeps; on battery the latch removes power completely.
The e-paper keeps the last frame in both cases. A PWR press wakes the board
through the `BAT_KEY`/`BAT_Control` circuit; the firmware ignores that initial
press so it does not also run a normal single-click action. A very short tap on
battery may not keep the latch closed until `board_init()` runs, so hold it
briefly until the display starts updating.

Boot timing is logged at `board ready`, `ui started`, first e-paper paint, Wi-Fi
connection, and first todo fetch. These logs are the practical way to measure
wake latency on real hardware; the values below are not measured here.

When the device joins Wi-Fi it starts SNTP automatically. This is required for
`https://` endpoints (including Tailscale MagicDNS names) because TLS
certificate validation needs a real clock. Tailnet `100.x.y.z` addresses over
`http://` work without a public time source, and traffic is already encrypted by
WireGuard **if the device can actually reach the tailnet**.

For `*.ts.net` hosts the firmware validates against the Let's Encrypt roots
directly (Root YE, plus the older ISRG X1/X2 roots) instead of walking the
server's cross-signed chain. This keeps the handshake small and avoids an RSA
verification step that can run out of heap on a busy device. Other `https://`
hosts still use the full Espressif CA bundle.

### Reaching a Tailscale-only service

The ESP32 does not run a Tailscale client. A `100.x.y.z` address or a
`*.ts.net` name only works if the device's normal Wi-Fi network can route and
resolve it. Tailscale on your phone or laptop does not automatically give the
device access.

Options, easiest first:

1. **Run the service on the same LAN** and use its LAN address, for example
   `http://192.168.1.40:4000`. Make sure it listens on `0.0.0.0` and the host
   firewall allows the port.
2. **Expose it with Tailscale Funnel** (or another tunnel such as Cloudflare
   Tunnel or ngrok) and use the resulting public HTTPS URL. Funnel is public;
   keep the API keys strong and consider restricting access at the service.
3. **Run a reverse proxy on a LAN machine that is on the tailnet**, for example
   `socat TCP-LISTEN:8080,fork TCP:100.x.y.z:4000`, and point dex at the proxy's
   LAN address. This keeps the service tailnet-only.
4. **Route `100.64.0.0/10` from the LAN** through a Tailscale node with IP
   forwarding/NAT. This is an advanced router configuration and is not required
   for the options above.

A MagicDNS `*.ts.net` name also needs the LAN DNS server to forward the tailnet
domain; otherwise use the numeric `100.x.y.z` address. In the device settings,
use the chosen base: the service address plus `/api` for a LAN Rolodex (for
example `http://192.168.1.40:4000/api`), or just the Funnel host when the Funnel
serves `/v1` and `/hooks` at the root. The firmware adds `/v1/...` or
`/hooks/...` itself. If HTTPS fails while HTTP works, check the serial log for
`clock synchronised` — without a valid clock, certificate validation cannot
succeed.

The device always tries the DNS server supplied by DHCP first. It also installs
`1.1.1.1` as a backup and `8.8.8.8` as a last-resort resolver, so a local DNS
server that blocks or cannot resolve a public `*.ts.net` Funnel name does not
stop the device. Networks that block all external DNS will still fail; in that
case use a LAN address or a resolver that can reach the public name.

## Repository layout

| Path | Purpose |
| --- | --- |
| `main/` | Application entry point and boot order |
| `components/board/` | Pins, power rails/latch, button gestures |
| `components/epaper/` | SSD1681 SPI driver and refresh LUT |
| `components/gfx/` | 1-bpp canvas, text, shapes, QR, hourglass, battery |
| `components/i2c_bus/` | I²C master bus for the ES8311 codec |
| `components/storage/` | microSD mount (optional, 1-bit SDMMC) |
| `components/battery/` | Battery ADC and charging/USB detection |
| `components/time_sync/` | SNTP startup for HTTPS certificate validation |
| `components/recorder/` | ES8311 + I²S capture, WAV, queue (SD first, RAM fallback) |
| `components/app_config/` | NVS settings and last API result |
| `components/net_client/` | Todo list, multipart upload, status polling |
| `components/qrcodegen/` | Nayuki QR Code generator (MIT) |
| `components/wifi_manager/` | Saved networks in NVS, auto-connect, STA/AP, scan, captive DNS |
| `components/web_server/` | HTTP API and embedded mobile settings page |
| `components/ui/` | Screen state machine, compact todo list, power/QR lifecycle |

## Licenses

Project code is MIT licensed (see `LICENSE`). Third-party notices:

- `components/qrcodegen/` — Nayuki QR Code generator, MIT.
- `components/gfx/font5x7.h` — Adafruit GFX classic 5×7 font, BSD.

## Flash the device

1. Connect the board over USB-C.
2. Find the serial port it appeared as:

   **Linux** — list the serial devices, then unplug/replug the board and run it
   again to see which one appears:

   ```sh
   find /dev -maxdepth 1 \( -name 'ttyACM*' -o -name 'ttyUSB*' \) -ls
   ```

   This works in bash, zsh, and fish. Native USB shows up as `/dev/ttyACM0`; a
   USB-UART bridge as `/dev/ttyUSB0`.

   > **fish users:** `ls /dev/ttyACM* /dev/ttyUSB*` fails with `No matches for
   > wildcard` when a pattern matches nothing, because fish treats unmatched
   > globs as an error. Add fish's null-glob qualifier, e.g.
   > `ls -l /dev/ttyACM*(N) /dev/ttyUSB*(N)`, or use the `find` command above.

   If `idf.py` reports `Path '/dev/ttyACM0' is not readable`, you are not in the
   `dialout` group. Check with `id -nG | grep dialout`, then add yourself:

   ```bash
   sudo usermod -aG dialout "$USER"
   ```

   Start a fresh login session afterwards (log out and back in, or reboot; a new
   terminal alone may not pick up the group). To avoid logging out, run
   `newgrp dialout` in the current shell, then source the export script again:

   ```fish
   newgrp dialout
   source $HOME/esp/esp-idf/export.fish
   idf.py -p /dev/ttyACM0 flash monitor
   ```

   **macOS** — list the callout devices and look for `usbmodem` or `usbserial`:

   ```bash
   ls /dev/cu.*
   ```

   Use the matching path, e.g. `/dev/cu.usbmodem1101`.

   **Windows (PowerShell)** — list the COM ports:

   ```powershell
   Get-CimInstance Win32_SerialPort | Select-Object DeviceID, Description
   ```

   Or check **Device Manager → Ports (COM & LPT)**. Use the number you see,
   e.g. `COM5`.

3. Flash and open the monitor using the port from step 2:

   ```bash
   # bash / zsh
   . $HOME/esp/esp-idf/export.sh
   idf.py -p /dev/ttyACM0 flash monitor
   ```

   ```fish
   # fish
   source $HOME/esp/esp-idf/export.fish
   idf.py -p /dev/ttyACM0 flash monitor
   ```

   Replace `/dev/ttyACM0` above with your device (Linux `/dev/ttyUSB0`,
   macOS `/dev/cu.usbmodemXXXX`, Windows `COM5`, …). You can also let ESP-IDF
   guess with `idf.py flash monitor` if only one board is connected.
4. If flashing fails, hold **BOOT**, tap **RST**, release **BOOT** to enter the
   download mode, then retry.
5. Quit the monitor with `Ctrl+]`.

On WSL2, the board must be attached to WSL first, then it appears as
`/dev/ttyACM0` or `/dev/ttyUSB0` inside WSL. List and attach it from PowerShell:

```powershell
usbipd list
usbipd attach --wsl --busid <BUSID>
```

Run `usbipd list` again after attaching to confirm the state is `Attached`, then
use the same `find` command in WSL to locate the device path:

```sh
find /dev -maxdepth 1 \( -name 'ttyACM*' -o -name 'ttyUSB*' \) -ls
```
