# bambu-panel

Bambu Lab A1 mini monitor & control panel for a **BeagleBone White** with the
Element14/Adafruit 4.3" capacitive LCD cape (480x272, RGB565), built with **LVGL 8.3**
directly on the Linux framebuffer. No X11, no Wayland, no Python — one small C binary
(~11 MB RSS) that takes over `/dev/fb0`, shows live print state from the printer's LAN
MQTT interface and pulls the `.3mf` cover thumbnail over FTPS.

![panel printing](docs/screenshots/panel-printing.png)

Works **alongside Bambu Handy**: the printer stays in cloud mode (no LAN Only switch
needed) — the panel talks to it over the local network, Handy keeps its cloud remote.

| | |
|---|---|
| **UI** | lvmon-style pale-blue light theme, all-Chinese text (FreeType + WenQuanYi Micro Hei), page slide animations, jelly press feedback |
| **Monitor page** | status badge (IDLE/PRINTING/PAUSED/FINISH/HMS), marquee file name, MQTT lamp, chamber-light toggle, live thumbnail, progress + layers + ETA, nozzle/bed temps, AMS slots |
| **Controls** | pause/resume, stop with confirmation dialog, details/refresh dialog |
| **WiFi page** | connman scan/connect/disconnect with an on-screen passphrase keyboard |
| **Touch** | user-space FT5x06 driver (I2C), 5-point calibration tool (`touch-calibrate`) |
| **Runtime** | systemd service, ~11 MB RSS on a 720 MHz single-core Cortex-A8 |

```
+------------------------------------------------------------------+
| [PRINTING] 3D_Benchy.3mf                             (o)  [=O]   |
+----------------------------------+-------------------------------+
|                                  |  42%                LAYER     |
|        plate_1.png               |                     128 / 200 |
|        thumbnail                 |  [#####...........]           |
|                                  |  ETA 02:38    1h 20m left     |
|                                  |  NOZZLE  210 / 220°C          |
|                                  |  BED      55 / 55°C           |
|                                  |  [red][grey][dark]  AMS slot  |
+----------------------------------+-------------------------------+
|     Pause/Resume      |        Stop       |      Details        |
+------------------------------------------------------------------+
```

* top: status badge (`IDLE`/`PRINTING`/`PAUSED`/`FINISH`/`HMS`), file name, MQTT lamp,
  chamber-light toggle
* left: thumbnail of the running job, scaled to RGB565A8 with box filtering
* right: progress, layers, finish time + remaining, nozzle/bed (actual / target),
  AMS slots with the feeding slot highlighted
* bottom: pause/resume, stop (with confirmation dialog), details/refresh dialog

## How it talks to the printer

* **MQTT** `tls://<printer_ip>:8883`, username `bblp`, password = access code
  (Settings → Network on the printer). Subscribes `device/<serial>/report`, publishes
  commands to `device/<serial>/request`. Reports are **incremental**: only keys present
  in a message update the internal state, nothing is cleared by absent fields.
  **Certificates**: the printer's certificate is self-signed, and libmosquitto 1.x
  verifies the chain even with `tls_insecure_set(true)` (that flag only skips the
  hostname check). On first connect the panel therefore **pins the printer certificate**
  (TOFU): it fetches it with `openssl s_client` and stores it in
  `/var/lib/bambu-panel/printer-ca.pem`, where it acts as its own trust anchor. The pin
  survives restarts; delete the file to re-pin (e.g. after a printer replacement).
* **FTPS** `ftps://<printer_ip>:990` (implicit TLS), same credentials. When
  `print.gcode_file` changes, the `.3mf` is downloaded, `Metadata/plate_1.png` (or the
  lowest `plate_N.png`) is extracted with libzip, decoded with libpng, box-filter-scaled
  and handed to the UI as an RGB565A8 image. Download + decode run in a worker thread.
* Commands published: `pause`, `resume`, `stop`, `ledctrl` (chamber light),
  `pushall` (ask for a full state dump).

Threads: LVGL main thread (UI only, never blocks on the network), MQTT worker,
FTPS worker. Shared state is one mutex-protected struct; the UI renders 500 ms snapshots.

## Layout & dependencies

```
bambu-panel
├── src/main.c          argument/config parsing, --probe, --selftest, --mock simulator
├── src/ui.c            LVGL UI, fbdev driver, evdev touch, dialogs, marquee, touch debug
├── src/state.c/.h      shared state, incremental report merge (cJSON), INI config
├── src/mqtt_client.c   libmosquitto worker (TLS, reconnect, publish)
├── src/ftps_thumb.c    libcurl FTPS download, libzip extract, libpng decode, scale
├── lv_conf.h           LVGL 8.3 config tuned for AM335x (RGB565, no shadows/themes)
├── Makefile            builds LVGL from ./lvgl + the app; optional libs degrade features
├── config.example.ini  printer/display settings template
├── bambu-panel.service systemd unit (blanks the tty cursor, restarts on failure)
└── tests/              self-test helpers, mock MQTT broker, mock FTPS server, tap injector
```

Runtime libraries: `libcjson` (always), `libmosquitto` (MQTT), `libcurl` + `libzip` +
`libpng` (thumbnails), `libdbus` (WiFi page) and `libfreetype` + the `fonts-wqy-microhei`
font (full CJK text). Missing libs only disable the matching feature — the panel still
compiles and runs (commands are logged instead of sent; thumbnails show a placeholder).
LVGL v8.3.11 is fetched by `make fetch` into `./lvgl` (already on the board).

The UI is a pale-blue light theme taken over from lvmon (gradient background, white
rounded cards with soft shadows, pill buttons with a jelly press bounce), fully in
Chinese, with two pages: the print monitor and a **WiFi settings page** (connman scan /
connect with an on-screen passphrase keyboard / disconnect), reached from the WiFi chip
in the top bar.

On the BeagleBone image the dependencies come from the Debian buster **archive**
(buster is EOL, `deb.debian.org` no longer serves it):

```sh
printf 'deb [check-valid-until=no] https://mirrors.aliyun.com/debian-archive/debian buster main\ndeb [check-valid-until=no] https://mirrors.aliyun.com/debian-archive/debian-security buster/updates main\n' > /tmp/buster.list
sudo apt-get -y -o Dir::Etc::sourcelist=/tmp/buster.list -o Dir::Etc::sourceparts=/dev/null -o Acquire::Check-Valid-Until=false update
sudo apt-get -y -o Dir::Etc::sourcelist=/tmp/buster.list -o Dir::Etc::sourceparts=/dev/null -o Acquire::Check-Valid-Until=false install --no-install-recommends \
    libcjson-dev libmosquitto-dev libcurl4-openssl-dev libzip-dev libpng-dev zlib1g-dev \
    libdbus-1-dev libfreetype6-dev fonts-wqy-microhei mosquitto mosquitto-clients
sudo systemctl disable --now mosquitto   # only needed for the mock broker test
```

## Build & install (on the board)

```sh
cd ~/bambu-panel
git clone <this repo> bambu-panel && cd bambu-panel   # or rsync the sources over
make                # first run: compiles LVGL (~6 min on the Bone), then the app (~20 s)
sudo make install   # /usr/local/bin/{bambu-panel,touch-calibrate} + systemd unit + /etc/bambu-panel/config.ini
sudo nano /etc/bambu-panel/config.ini      # printer_ip / printer_sn / access_code
sudo systemctl enable --now bambu-panel
```

### Where are the printer credentials?

On the A1 mini's own screen: **Settings → Network → LAN services** shows the
**IP address**, the 8-character **access code** (case sensitive) and the
**serial number** (also printed on the label under the printer). Enter those three
into `/etc/bambu-panel/config.ini` (mode `600`, root only).

**No LAN Only switch needed.** On current A1 mini firmware the local MQTT (8883) and
FTPS (990) interfaces accept `bblp` + access_code even while the printer runs in cloud
mode, so the panel and Bambu Handy's cloud remote coexist. On first connect the panel
pins the printer's self-signed certificate (TOFU) — see `journalctl -u bambu-panel`:
`mqtt: pinned printer certificate` followed by `mqtt: connected` means it is live.

`lvmon` (an older panel, if present) must stay disabled so nothing else draws on
`/dev/fb0`: `sudo systemctl disable --now lvmon`. Check ownership with
`sudo fuser -v /dev/fb0` (psmisc; or `ls -l /proc/*/fd | grep fb0`).

The service takes over tty1 (`KDSETMODE KD_GRAPHICS`) and stops the blinking console
cursor; kernel messages are silenced with `dmesg -n 1` while it runs.

## Usage

```
bambu-panel -c /etc/bambu-panel/config.ini        # normal run (systemd does this)
bambu-panel --mock                                # simulated printer, no network
bambu-panel --ip 192.168.1.100 --sn 00M00A000000000 --code 00000000
bambu-panel --probe                               # list framebuffer + touch devices
bambu-panel --selftest [file.3mf]                 # offline logic tests
bambu-panel --fb /dev/fb0 --evdev /dev/input/event0
bambu-panel --mock --headless --screenshot /tmp/ui.ppm --exit-after 20
```

## Touch (Element14/Adafruit 4.3" capacitive LCD cape, product #3396)

The cape's touch controller is a **FocalTech FT5x06** on I2C-2 at address 0x38
(read its ID register 0xA8 = `51 01 03` to confirm; the often-quoted "GT911" is a
mislabel — GT911 sits at 0x5D/0x14 and does not respond on this panel). The stock
4.19 kernel ships no FT5x06 driver, so bambu-panel implements one in **user space**
(`src/touch_ft5x06.c` — the same approach as the previous `lvmon`): it polls the chip
over `/dev/i2c-2`, wakes it out of monitor mode (register 0xA7 = 0x00) and maps the
raw coordinates onto the framebuffer.

**Orientation quirk (verified against lvmon's working mapping):** the controller
scans the panel in portrait — its **X axis (0..272) drives the display's Y axis and
its Y axis (0..480) drives the display's X axis**. The built-in mapping applies that
swap already; corners land correctly without any config.

### Calibration

If taps still land off-target (aging, replaced panel), run the calibration tool — it
shows five cross-hairs (centre, then the four corners), records the raw coordinates,
solves a least-squares affine transform, writes
`/etc/bambu-panel/touch-cal.conf` and then paints a dot under your finger so you can
verify live:

```sh
sudo touch-calibrate                       # after sudo make install
# or from the build dir: sudo ./touch-calibrate [-o /path/to/touch-cal.conf]
```

bambu-panel loads that file at startup; delete it to return to the built-in mapping.
Touch device selection (`evdev_device` / `--evdev`):

* `auto` (default): capacitive FT5x06 first, then `/dev/input/event*` (resistive
  ti-tsc or USB panels)
* `i2c:2:0x38`: force the user-space FT5x06 driver (bus, address)
* `/dev/input/event0`: force a kernel evdev device (also how `tests/uinput_tap.py`
  injects synthetic taps for headless testing)

Every sample is logged with `--mock -v` as `touch: ft -> PX,PY down`. The resistive
ti-tsc (AM335x ADC at `/dev/input/event0`, range 0..4095) remains supported as an
evdev fallback; use `--probe` to list devices.

## Self-tests (no printer needed)

```sh
python3 tests/make_test_3mf.py /tmp/test.3mf          # synthetic Bambu-style .3mf
./bambu-panel --selftest /tmp/test.3mf                # state merge + thumbnail pipeline

# MQTT against a local TLS broker that plays a printer (mosquitto must be running):
sudo systemctl start mosquitto
sudo ./bambu-panel --ip 127.0.0.1 --sn 01P00A000000000 --code test1234 &
bash tests/mock_broker.sh 4        # publishes pushall + incremental reports, prints
                                   # every command the panel publishes (pause/stop/led)

# FTPS against the stand-in file server:
python3 tests/make_test_3mf.py /tmp/ftproot/3D_Benchy.3mf
sudo python3 tests/mock_ftps_server.py /tmp/ftproot /tmp/bambu-mock-broker/ca.crt /tmp/bambu-mock-broker/ca.key 990
curl -k -u bblp:test1234 ftps://127.0.0.1:990/3D_Benchy.3mf -o /tmp/x.3mf

# End-to-end on the real LCD (MQTT broker + FTPS server + panel in live mode):
sudo rm -f /var/lib/bambu-panel/printer-ca.pem     # force a fresh TOFU pin
bash tests/phase3_mqtt_test.sh                     # MQTT: reports, HMS badge, pause
bash tests/phase4_ftps_test.sh                     # FTPS: thumbnail appears on screen

# Touch without touching: inject synthetic taps through uinput (root):
sudo python3 tests/uinput_tap.py 5:240,250 8:398,250
```

`tests/phase2_touch_test.sh`, `phase3_mqtt_test.sh` and `phase4_ftps_test.sh` run the
full acceptance sequences (screen + injected taps + screenshots from `/dev/fb0`).

## Known limitations

* No file browser — the panel follows whatever job the printer is running (pushed by
  MQTT); it cannot start prints from the SD card / device.
* Thumbnails are cached per job in `/var/lib/bambu-panel/`; switching jobs re-downloads
  the new `.3mf` (one-time cost of a few seconds to tens of seconds depending on file
  size). Firmware updates that remove FTP (older A1 releases) would disable thumbnails
  entirely; the panel then shows a placeholder.
* The mock `mqtt`/`ftps` servers in `tests/` speak only the subset the panel needs.
* Cloud-mode coexistence is verified on the firmware this panel was developed against
  (A1 mini, Dec 2026). If a future firmware blocks access_code LAN logins outside
  LAN Only mode, the panel would need a Bambu Cloud MQTT transport (same topics,
  account token auth) — not implemented, the LAN transport is strictly better at home.
* The WiFi page manages plain WPA networks through connman; captive portals and
  enterprise (802.1x) networks are out of scope.
* No camera preview: the AM335x has no video decoder, and 720p H.264 software decoding
  saturates the single core, starving the UI. Use Bambu Handy for the live view; a
  low-rate keyframe-snapshot mode (ffmpeg, ~2 s refresh, opt-in) is possible later.
