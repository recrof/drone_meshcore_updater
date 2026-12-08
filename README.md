# Drone MeshCore Updater

Updates the firmware of a MeshCore device you cannot easily reach, such as a
repeater on a roof, a mast or a hilltop.

The updater is a small board that stores firmware files. Carry it into radio
range of the target, by drone or on foot, and it flashes the target over
Bluetooth, WiFi or sub-GHz radio. You do not need a laptop in the field:
manage it from a phone, or set it to flash on its own when it powers up.

This is a community project, not an official MeshCore one.

## What it can update

| target | how | updater boards that can do it |
|---|---|---|
| nRF52 MeshCore nodes (RAK4631, XIAO nRF52840, …) | Nordic Legacy DFU over **Bluetooth** | XIAO nRF54LM20A, XIAO nRF52840, XIAO MG24, XIAO ESP32-S3, XIAO ESP32-C5 |
| ESP32 MeshCore repeaters | ElegantOTA over **WiFi**, after `start ota` on the target | XIAO ESP32-S3 |
| nRF52 nodes running the [GDFU bootloader](https://github.com/jbrazio/gdfu) | Nordic Legacy DFU over **sub-GHz GFSK** (LoRa radio) | RAK4631, XIAO nRF52840 + Wio-SX1262, Wio Tracker L1 |

The target has to be in its bootloader, or able to reach it. On MeshCore,
the `start ota` command does this. A Bluetooth target that is still running
its application is switched to its bootloader automatically.

## Updater boards

| board | radios used for updates | storage for firmware files | status |
|---|---|---|---|
| Seeed XIAO nRF54LM20A | BLE | 8 MB | proven; 17.8 KB/s |
| Seeed XIAO nRF52840 | BLE | 2 MB | proven |
| Seeed XIAO MG24 | BLE | 4 MB | proven |
| Seeed XIAO ESP32-S3 | BLE, WiFi | ~4 MB | proven on both radios |
| Seeed XIAO ESP32-C5 | BLE (WiFi not yet working) | internal flash | proven on BLE |
| RAK4631 + RAK15001 flash module | sub-GHz (GDFU) | 2 MB | GDFU not yet tried on this board |
| Seeed XIAO nRF52840 + Wio-SX1262 | sub-GHz (GDFU) | 2 MB | not yet tried on hardware |
| Seeed Wio Tracker L1 / L1 Pro | sub-GHz (GDFU), plus screen and joystick | 2 MB | proven |

- **The LoRa boards do not do Bluetooth DFU.** Bluetooth stays on so you can
  manage them from the web client.
- **The Wio Tracker L1 works without a phone:**
  1. Pick a target with the joystick.
  2. Pick a file.
  3. Confirm, and watch the progress on the screen.

## Quick start

Everything happens in **[the web client](https://recrof.github.io/drone_meshcore_updater/)**:

- **Browser:** use Chrome or Edge on desktop or Android. Firefox, Safari and
  iOS have no Web Bluetooth.
- **Install:** none needed. It is a PWA: install it from the browser and it
  works offline.
- **Flashing the updater itself** (step 1) uses Web USB or Web Serial, so it
  works only in **desktop** Chrome or Edge.

### 1. Put the updater firmware on the board

You need this once, and again whenever you update the updater over USB.

1. Plug the board into USB.
2. Open the web client and press **Flash updater**.
3. Pick your board and do what the table says:

   | board | what to do |
   |---|---|
   | XIAO nRF54LM20A, XIAO MG24 | Press **Connect probe** and pick the probe. Nothing to press on the board. |
   | XIAO nRF52840 (with or without Wio), RAK4631 | Double-tap **RESET** (the LED pulses), then pick the serial port. |
   | Wio Tracker L1 | Double-tap **RESET** and drop `merged.uf2` from the release onto the drive that appears. The browser's serial flasher has not been tried on this board yet. |
   | XIAO ESP32-S3, ESP32-C5 | Pick the serial port. If the board does not respond, hold **BOOT**, tap **RESET**, release **BOOT**, and try again. |

4. Press **Flash newest**. This:
   1. downloads the current release;
   2. checks it against the published digest;
   3. writes it and reads it back;
   4. restarts the board.

**A failed write cannot brick the board:**

- The nRF54LM20A's probe is a separate chip.
- The nRF52840 bootloader is never overwritten, and it always accepts a
  `.uf2`.
- The ESP32 ROM loader and the MG24's debug port cannot be erased.

If a write fails, repeat the same steps.

**You cannot pick a file to flash here, on purpose:** a wrong image is the
easiest way to need a rescue. To flash your own build, see
[Development](#development).

### 2. Load firmware files onto it

Everything from here on is over Bluetooth, so the updater only needs power
(see [Power](#power)).

1. Press **Connect** and pick the updater. It advertises as, for example,
   `Xiao nRF52 Updater` or `Wio Tracker L1 Updater`.
2. **Upload** the firmware you will flash to targets:
   - a Nordic DFU `.zip` for Bluetooth or GDFU targets;
   - an application `.bin` for ESP32 targets.

   Files are checked before upload. The client refuses:
   - a compressed or corrupt ZIP;
   - a `.dat`/`.bin` pair from different builds;
   - a merged ESP32 image;
   - this project's own `dfu_application.zip`.

   Keep as many files as fit in storage.

### 3. Flash a target

- **Flash** next to a file: the updater finds a target and sends that file.
- **Scan**: lists everything the updater can hear, with signal strength.
  - Use it to check that the target is in range and to see what it is
    called.
  - Use it to flash one specific device.
  - Signal: −70 dBm or stronger is good for a transfer; weaker than −75 is
    risky.
- **Auto flash** chooses the file by the target's name, using the rules in
  `ble_firmware_mapping` (under **Config**). Use it when one updater carries
  firmware for several kinds of device.
- **Unattended:** set `auto_flash=1` in Config, and the updater starts
  searching as soon as it has power, with no phone in range. This is the
  setting for a drone flight. It needs `ble_firmware_mapping`.
- **Wio Tracker L1:** you can also do all of this from its own screen and
  joystick.

During a run, a banner shows:

- the step;
- the target;
- progress and speed;
- the attempt number.

It is shown whether or not the browser started the run. The LED gives the
same information at a glance:

- blinking: a run is in progress;
- solid: the run is finished;
- a failure has its own pattern.

A Bluetooth target that needs a PIN asks for one in a dialog while the
target is still displaying it.

### 4. When something goes wrong

- **Log** reads the updater's log files (`/lfs1/LOG.0000`–`LOG.0002`) and
  filters them by level.
  - **Watch log** on the banner streams the log live.
  - With no console attached, the log files are the only record of a run.
  - If the updater crashed, the next boot's log names the thread and the
    address.
- **Scan** separates an out-of-range target from one with a different name.
  - Both report "no target found".
  - Scan shows the target if it can be heard.
- **Config** edits `/lfs1/config.txt`.
  - Each key is explained behind its (i).
  - Invalid values are blocked.
  - The file is re-read before every attempt, so a change applies to the
    next retry without a reboot.
- **Reboot** restarts the updater.
- **Update over Bluetooth** updates the updater itself.
  - It refuses an image built for a different board.
  - If the new image cannot bring Bluetooth up, the previous one comes back
    at the next reset.

The updater also speaks standard SMP, so Nordic's
[nRF Connect Device Manager](https://play.google.com/store/apps/details?id=no.nordicsemi.android.mcumgr)
can transfer files too.

### Power

Away from a computer the board needs 5 V on USB-C or a LiPo cell on its
battery pads.

- **USB power bank:** pick one that supports low-power devices (often called
  "low-current" or "trickle-charge" mode).
  - Between transfers the updater draws only a few milliamps.
  - Most power banks switch themselves off below a minimum load, after
    10–30 s.
  - The symptom is an updater that worked during setup and is dead when you
    come back. That is the power bank, not the firmware.
- **LiPo cell:** not included. Solder it to the pads and **check the
  polarity**; the pads have no reverse protection.
  - The web client shows the battery level on the XIAO nRF54LM20A, the XIAO
    nRF52840, the RAK4631 and the Wio Tracker L1.
  - `fast_charge=1` raises the XIAO nRF52840's charge current from 50 to
    100 mA.

## Configuration

`/lfs1/config.txt` is created with defaults on first boot.

- The name is lowercase. The filesystem is case-sensitive, so
  `CONFIG.TXT` is never read.
- Edit it in the web client's **Config** dialog, which lists every key with
  its range and default.
- The file can be copied between updaters of different boards. A key that
  does not apply on a board is ignored there.

Keys worth knowing before a flight:

| key | default | what it does |
|---|---|---|
| `auto_flash` | 0 | Start a search on power-up, with no client. Needs `ble_firmware_mapping`. |
| `ble_firmware_mapping` | empty | Rules from target name to file, e.g. `RAK:rak4631*.zip \| XIAO:xiao_*.zip`. The first rule whose name part occurs in the target's name is used; `*` and `?` work in the file part, and if several files match, the last in alphabetical order wins (`rak_v2.zip` over `rak_v1.zip`). The extension picks the radio: `.zip` for Bluetooth/GDFU, `.bin` for WiFi. |
| `ble_name` | `OTA\|DFU` | Name fragments that identify a target when no file is pinned to one. |
| `ble_pin` | empty | The PIN for Bluetooth targets that require pairing. If it is empty, the client asks when needed. |
| `retries`, `scan_timeout` | 5, 0 | Attempts per run, and seconds to search (0 searches until stopped). |
| `ext_antenna` | 0 | Use the external antenna connector, on boards that have a switch. It is worth ~6 dB on the XIAO MG24, but worse than the on-board antenna with nothing plugged in. |
| `ble_tx_power`, `wifi_tx_power` | 8, 20 dBm | Transmit power. Each radio rounds to a level it supports; the boot log shows the level actually set. |
| `gdfu_profile`, `gdfu_tx_power` | 2, 10 dBm | GDFU frequency profile (1–3) and power (10–22 dBm), on LoRa boards. The target is told to use the same power. |

Timing keys (`pkt_gap_ms`, `erase_pause_ms`, `prn`, …) default to values
measured for each chip. Change them only to diagnose a failing transfer.

## Development

### Setup

This repository is also the west workspace root:

- The application and `west.yml` are in `updater/`.
- `west update` puts Zephyr, NCS, MCUboot and the modules beside it. All of
  these are gitignored.
- It needs **nRF Connect SDK v3.4.0** and the Zephyr SDK.

```bash
git clone https://github.com/recrof/drone_meshcore_updater.git
cd drone_meshcore_updater
west init -l updater                  # marks this folder as the workspace
west update --narrow -o=--depth=1
west blobs fetch hal_espressif        # only for ESP32 boards
west blobs fetch hal_silabs           # only for the MG24
```

- **Install the toolchain** with Nordic's
  [installation guide](https://docs.nordicsemi.com/bundle/ncs-latest/page/nrf/installation/install_ncs.html)
  or the nRF Connect for VS Code extension. You need a Python environment
  with `west` and the Zephyr SDK on `PATH`.
- **After changing `updater/west.yml`,** run `west update` again.
- **ESP32 builds need `esptool >= 5.0.2`.** `build.sh` creates a private
  venv for it (`.venv-esptool/`), because PlatformIO's older esptool is
  often first on `PATH`.

### Build and flash

```bash
./build.sh boards            # list board short names
./build.sh                   # default board: XIAO nRF54LM20A
./build.sh nrf52             # one board: nrf54 nrf52 rak4631 nrf52wio wiol1 mg24 esp32s3 esp32c5
./build.sh all               # every board, continuing past failures
./build.sh nrf52 -p          # pristine build
./build.sh mg24 flash        # flash, however that board flashes
./build.sh bump              # raise the version, to test an OTA update
./build.sh menuconfig
```

Each board builds in its own directory, `updater/build_<board>/`. The
default board builds in `updater/build/`.

**Every build also restages `web/firmware/`.** To flash your own build:

1. Serve `web/` locally.
2. Press **Flash newest**. It writes your build, not the release.

Flashing without the web client:

| board | how |
|---|---|
| XIAO nRF54LM20A | `./build.sh flash` (OpenOCD over the on-board CMSIS-DAP, with `--verify`) |
| nRF52840 boards | Double-tap RESET and copy `merged.uf2` to the drive |
| XIAO MG24 | `./build.sh mg24 flash`. It needs an OpenOCD with `target/efm32s2_g23.cfg`, found in the Arduino Silicon Labs core or set with `OPENOCD=` |
| ESP32-S3 / C5 | Write both images in **one** `esptool write-flash` call. `./build.sh flash` resets between images and loses the board. The MCUboot offset is `0x0` on the S3 and `0x2000` on the C5 |

### Build outputs

| file | use |
|---|---|
| `merged.hex` | Bootloader + application. Flash this over USB. |
| `merged.uf2` | The same as UF2, for nRF52840 boards. |
| `dfu_application.zip` | Updates the updater over Bluetooth. **Not** a firmware package for targets. |
| `updater/zephyr/zephyr.signed.hex` | Application only. It does not boot without MCUboot under it, so it is not published. |

ESP32 boards publish two `.bin` files (MCUboot and application) instead of
`merged.hex`.

### Testing an update of the updater

- MCUboot identifies images by hash, so uploading the running image is
  refused.
- `./build.sh bump` raises the version in `updater/VERSION` and rebuilds,
  giving you a different image to send.
- The web client shows the running version and the version it would send.
- A new image confirms itself once Bluetooth comes up; otherwise MCUboot
  reverts it at the next reset.

### Web client

`web/` is a Vue 3 app with no build step: plain ES modules and a vendored
Vue.

- **Run it:** serve the folder over HTTPS or from `localhost`, then reload
  after each edit. Web Bluetooth does not work from `file://`.
- **One-file version:** `node web/tools/build-single.mjs` writes
  `web/dist/updater.html`, with everything inlined.
- **Tests:**

  ```bash
  for f in web/test/*.test.mjs; do node "$f"; done
  ```

  Several tests check that firmware and client agree: command IDs, enums,
  config ranges and partition offsets. Some compile firmware sources on the
  host.

### Releases

```bash
gh release create v2.6 --target main --title "v2.6" --notes-file notes.txt
```

1. GitHub Actions builds every board.
2. It attaches the artifacts to the release.
3. It publishes the web client with that release's firmware.

The version comes from the tag: `v2.6` ships `2.6.0`. `updater/VERSION` in
git is only the development version.

### Repository layout

```
updater/                  Zephyr application (west manifest in west.yml)
  src/                    firmware sources
  boards/                 per-board overlays and .conf; custom board definitions
  sysbuild/               MCUboot configuration per board
  modules/nordic-legacy-dfu/   Legacy DFU client, ported from Nordic's Android library
  tools/                  merge_hex.py, version stamping, the EFR32 flash loader
web/                      web client (Vue 3, no build step, PWA)
  js/lib/                 protocols: SMP, CMSIS-DAP, esptool, serial DFU, config schema
  js/components/          UI
  test/                   node tests
  tools/                  firmware staging, single-file build
.github/workflows/        build.yml (firmware, releases), web.yml (tests, Pages)
build.sh                  build/flash wrapper
```

## Known limitations

- **Signing keys:** MCUboot images are signed with debug keys checked into
  this repository, so anyone can sign an update that these updaters will
  accept. Replace the keys before giving devices to people who did not build
  them.
- **XIAO ESP32-C5:** WiFi does not work yet, because of the pinned Zephyr
  version.
- **Bluetooth PIN pairing:** not yet tested against a target that requires
  a PIN.
- **GDFU:** not yet tried at 433 or 915 MHz, or from the RAK4631 and the
  XIAO + Wio boards.

## References

- [Zephyr mcumgr / SMP](https://docs.zephyrproject.org/latest/services/device_mgmt/mcumgr.html)
- [MCUboot](https://docs.mcuboot.com/)
- [GDFU](https://github.com/jbrazio/gdfu): Nordic DFU over sub-GHz GFSK
- [MeshCore](https://github.com/meshcore-dev/MeshCore)
