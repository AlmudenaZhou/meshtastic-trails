# Building and installing

## Requirements

- PlatformIO **6.2.0** exactly. The ESP32 platform used by Meshtastic rejects 6.2.0.post1, which is what `pip install platformio` installs today (error: `IncompatiblePlatform`).
- About 7 GB of disk for the PlatformIO toolchains and libraries (first build only).
- Internet access during the first build (PlatformIO downloads the platform, toolchain and libraries).

## Build with Docker (recommended)

No local install needed. From the repository root:

```
docker run --rm -v "$PWD":/fw -v "$HOME/.platformio-trails":/root/.platformio -w /fw python:3.13-bookworm \
  bash -c "pip install -q platformio==6.2.0 && pio run -e m5stack-cardputer-adv"
```

- The second volume keeps the downloaded toolchains between builds. The first build takes several minutes; the next ones about 5.
- The PlatformIO environment is `m5stack-cardputer-adv`, the stock Meshtastic one for this board.

## Build without Docker

```
python3 -m venv .venv && . .venv/bin/activate
pip install platformio==6.2.0
pio run -e m5stack-cardputer-adv
```

## Output

In `.pio/build/m5stack-cardputer-adv/`:

| File | Use |
|---|---|
| `firmware-m5stack-cardputer-adv-<version>.<commit>.bin` | Application only. **This is the one to install from M5Launcher.** |
| `firmware-m5stack-cardputer-adv-<version>.<commit>.factory.bin` | Full image (bootloader, partitions, app). For flashing over USB with esptool. |

Each build is named after the current commit, so older builds are not overwritten.

## Installing

### From M5Launcher (keeps the Launcher)

1. Copy the application `.bin` to the SD card (any name, for example `meshtastic-trails.bin`).
2. Boot the Cardputer into the Launcher, choose **SD** and the file.
3. To go back to another app, boot into the Launcher and install it.

Flashing the factory image over USB replaces the Launcher, so it is not recommended if you use it.

### Over USB (no Launcher)

```
esptool.py --chip esp32s3 --port /dev/ttyACM0 write_flash 0 firmware-m5stack-cardputer-adv-<version>.<commit>.factory.bin
```

M5Stack recommends removing the Cap before flashing over USB.

## Reading the serial log

Meshtastic writes its log to the USB serial port at 115200 baud. **Opening the port resets the Cardputer.** On Linux:

```
for d in /dev/ttyACM*; do echo "$d $(udevadm info -q property -n $d | grep ID_USB_SERIAL_SHORT)"; done   # which is which
stty -F /dev/ttyACM0 115200 raw -echo -hupcl && timeout 60 cat /dev/ttyACM0 > log.txt
grep -a -i -E 'heap|alloc|gps|sd |error|route' log.txt | head -40
```

- `Free heap` is the free memory. Below about 60 KB things start failing.
- A line with `ATGM336H` in the GPS messages means the GPS was detected. Zero satellites indoors is normal.

## Updating to a newer Meshtastic

The changes are small and self-contained ([DESIGN.md](DESIGN.md#files-changed)), so they can be moved to a newer Meshtastic with git:

```
git remote add upstream https://github.com/meshtastic/firmware.git
git fetch upstream                       # or a release tag, e.g. v2.8.x
git checkout -b update upstream/develop
git cherry-pick <commit "Cardputer ADV: microSD support and Route screen">
```

Conflicts, if any, are most likely in `src/graphics/Screen.cpp` (key handling) and `src/modules/Modules.cpp` (module creation). The checks in [DESIGN.md](DESIGN.md#how-to-test) should be repeated after an update.

## Unit simulation

The module logic (GPX parsing, matching the position to the route, alerts, recording) was tested on a PC with small mocks of the Meshtastic and Arduino APIs (fake SD card on a local folder, fake GPS, fake display that records the text). The tests are not part of this repository yet; see [DESIGN.md](DESIGN.md#how-to-test) for what was checked.
