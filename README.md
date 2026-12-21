# tokenbox

<p align="center"><img src="docs/demo.gif" width="360" alt="tokenbox counting up Claude Code tokens"></p>

A toy live token usage display for *Claude Code*, *Codex*, *Antigravity* and *OpenCode* on a
[Waveshare ESP32-S3-Touch-AMOLED-2.16](https://docs.waveshare.com/ESP32-S3-Touch-AMOLED-2.16).

Requires running a small service on your machine to communicate token usage to the device. (See instructions below)

Shake to open a session in a terminal.

## Install the service

For a display that already has the tokenbox firmware. For a blank board, flash
it first: see [Build and flash the firmware](#build-and-flash-the-firmware).

Needs [uv](https://docs.astral.sh/uv/) and either macOS or Linux with `systemd`.

1. **Serial access** (Linux only): `sudo usermod -aG dialout $USER`, then reboot
   (logging out is often not enough).
2. **Install the host** and start it at login (display plugged in over USB-C):
   ```sh
   uv tool install git+https://github.com/otoomey/tokenbox
   tokenbox service install
   ```
3. *(optional)* **Claude plan limits:** add
   `"statusLine": { "type": "command", "command": "tokenbox statusline" }`
   to `~/.claude/settings.json`

That's it: from now on the display shows data within a few seconds of being
plugged in.

| | macOS | Linux |
|---|---|---|
| service | launchd agent | systemd user service |
| log | `tail -f ~/Library/Logs/tokenbox.log` | `journalctl --user -u tokenbox -f` |
| port | `/dev/cu.usbmodem*` | `/dev/ttyACM*` |
| shake opens | Ghostty, else Terminal | Ghostty, gnome-terminal, `x-terminal-emulator` |
| remove | `tokenbox service uninstall` | `tokenbox service uninstall` |

On macOS the first shake asks for permission to control Ghostty (or Terminal),
and the first Bluetooth connection asks for permission to use Bluetooth.

### Updates

The service looks for a new release on GitHub at start and every 6 hours. A
release is a `vX.Y.Z` tag; when one is newer than the installed version it is
installed with `uv tool install` and the service restarts itself. Only a host
installed from GitHub as above does this (not a checkout or a local install).

```sh
tokenbox update                     # check and install now
tokenbox service install --no-update   # never check
```

The display firmware is updated over the air by the same service, over USB or
Bluetooth. Each release carries a firmware image with a generation number
(`FW_VERSION` in `firmware/src/main.cpp`); when a release has a higher one than
the display reports, the service downloads it, checks its SHA-256, sends it to
the display and the display reboots into it. It only does this while the display
is on USB power or has at least 50% battery, and the screen shows progress.
The display checks the image again and keeps the old one until the new one has
run for 20 seconds, so an image that crashes is rolled back by itself.

```sh
tokenbox firmware               # flash the newest release's firmware now
tokenbox firmware --file build/tokenbox.ino.bin   # or a local build
```

Displays that were flashed before this existed (they report firmware 1) have to
be flashed over USB once; see below.

### Data sources

| tool | tokens | plan limits |
|---|---|---|
| Claude Code | `~/.claude/projects/**/*.jsonl` | via the statusLine hook above |
| Codex | `~/.codex/sessions/**/*.jsonl` | same logs (`rate_limits`) |
| Antigravity | `~/.gemini/antigravity/brain/*/.system_generated/logs/transcript.jsonl` | none |
| OpenCode | `~/.local/share/opencode` (JSON storage or `opencode.db`) | none |

### Multiple displays & controls

A single `tokenbox run` service automatically drives all connected USB and remembered Bluetooth displays at once, and each display can either show all swipeable tools (auto-sliding to whichever tool just responded) or be pinned to specific tool(s):

```sh
tokenbox devices                          # list connected & remembered displays
tokenbox assign tokenbox-c7f9 claude      # lock a display to one tool
tokenbox assign tokenbox-c7f9 codex,claude,antigravity  # set default order (still swipeable)
tokenbox assign tokenbox-c7f9 all         # reset to all tools
```

On the display:
- **Token burn effects**: hero counter ticks in `0.001M` steps with 3D spinning gold coins (following 360° IMU gravity) and a 16-timbre ES8311 polyphonic synthesizer.
- **Short-press `+/KEY` (GPIO 18)**: cycle `Festive Mode` (Tokenbox + snow/garland online, Aurora Snow Globe offline) → `Snow Globe` (fullscreen Christmas tree, 360° snow, tap/shake fireworks + music box) → `Classic Mode`.
- **Long-press `+/KEY` (0.6 s)**: cycle audio volume (`Soft` → `Medium` → `Muted`).
- **`BOOT` button**: cycle brightness.

## Bluetooth

Plug the display in over USB once so the host learns its name, then unplug it
(it has a battery, or power it from a charger). The host connects over
Bluetooth, and the first time the display shows a passkey to type into the
computer's pairing prompt. Only a paired host is listened to.

Priority: a host on the USB cable first; otherwise Bluetooth; with neither the
display shows a QR code for installing the host and keeps advertising.
`--no-ble` turns Bluetooth off. Bluetooth is tested on macOS only.

## Build and flash the firmware

Needs a checkout and a USB-C cable; the board shows up as `/dev/cu.usbmodem*`
(macOS) or `/dev/ttyACM0` (Linux).

```sh
git clone https://github.com/otoomey/tokenbox && cd tokenbox
uv sync
mkdir -p backup && uv run esptool --port /dev/ttyACM0 read-flash 0 ALL backup/factory.bin   # optional: keep the factory firmware
```

Then build and flash with one of:

- **`scripts/flash-arduino.sh`** (recommended): `brew install arduino-cli` (or
  see its [install page](https://arduino.github.io/arduino-cli/latest/installation/)),
  and it fetches Espressif's official ESP32 core and the libraries itself.
  `--build` only compiles.
- **`scripts/flash.sh`**: PlatformIO, which downloads its toolchain (~1 GB,
  into `~/.platformio`) from the community `pioarduino` fork. On macOS 26,
  XProtect blocked that setup, so use the Arduino script there.

Both pause the service while flashing and start it again afterwards.

```sh
scripts/monitor.sh            # serial log without resetting the board
uv run tokenbox run -v        # run the host from the checkout
uv run esptool --port /dev/ttyACM0 write-flash 0 backup/factory.bin   # restore the factory firmware
```

Keep the two scripts' settings in step with `firmware/platformio.ini`.

### Releasing

Bump `version` in `pyproject.toml` (and `FW_VERSION` in `firmware/src/main.cpp`
if the display needs the new firmware), commit, then tag and push:

```sh
git tag v0.3.0 && git push origin v0.3.0
```

The `release` workflow builds the firmware and publishes a GitHub release with
`firmware.bin` and `firmware.json`, after checking that the tag matches
`pyproject.toml`. Running services pick the release up within 6 hours.
Releases made before the workflow existed have no firmware and are skipped.

To test the update path without a release, build variants and push them with
`tokenbox firmware --file`: `EXTRA_FLAGS="-DFW_VERSION=3" scripts/flash-arduino.sh --build`,
or add `-DFW_CRASH_TEST` to check that an image that crashes on startup is rolled back.

### Board notes

- Display: CO5300 480×480 QSPI (GPIO 4–7 data, 38 clock, 12 CS, 39 reset);
  touch CST9220 and IMU QMI8658 on I²C (GPIO 15 SDA, 14 SCL).
- The USB-Serial/JTAG resets the chip whenever RTS is high while DTR is low,
  and its RTS reset lands in download mode. The host opens the port with DTR
  high / RTS low (no reset); the flash scripts boot with a watchdog reset.
- Built against Arduino-ESP32 3.3.5 (pioarduino `55.03.35` for PlatformIO) and
  GFX Library for Arduino 1.7.0.
- The 16 MB partition table has two app slots (`ota_0`, `ota_1`) for over-the-air
  updates, and the bootloader's app rollback is on.
- A flash write disables the cache and interrupts for a moment, which can hang an
  I²C transaction in flight for good. During an update the IMU task pauses and
  the loop skips touch and power polling.
- USB replies are flushed after every message; otherwise one can sit in the
  USB-Serial/JTAG transmit buffer until the next write.
