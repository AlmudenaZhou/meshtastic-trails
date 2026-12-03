# meshtastic-trails

Follow a GPX route on foot with an **M5Stack Cardputer ADV** and the **Cap LoRa-1262** (SX1262 LoRa + ATGM336H GPS), without a phone.

This is the official [Meshtastic firmware](https://github.com/meshtastic/firmware) (`develop` at `0449b1a`, version 2.8.4) with one addition: a **Route** screen. Everything else is plain Meshtastic, so LoRa messaging keeps working with any other Meshtastic device. The original Meshtastic README is in [README-meshtastic.md](README-meshtastic.md). Like Meshtastic, this project is licensed under GPL-3.0.

## What it adds

- **microSD support on the Cardputer ADV.** Stock Meshtastic does not use the SD card on this board, because it shares the SPI bus with the LoRa radio.
- **Route screen:**
  - loads `.gpx` files from `/routes` on the SD card;
  - draws the route around you (north up), with the distance to the route, distance done / total, distance left and an arrow towards the path;
  - **off-route alert**: beep, banner and screen wake-up when you are more than 50 m off the route for 30 s. Both values, and the alert itself, can be changed from the device;
  - works with out-and-back and loop routes, and tells you when you arrive;
  - **records your track** to `/routes/recordings/` as GPX;
  - uses the GPS every 5 s while a route is loaded (Meshtastic's default is every 2 minutes);
  - optional **background map** (streets, paths, rivers) from tiles prepared on a computer with `tools/trails/make_maps.py` ([docs/MAPS.md](docs/MAPS.md)).

## Quick start

1. Build the firmware ([docs/BUILD.md](docs/BUILD.md)) or take a release `.bin`.
2. Copy it to the SD card and install it from [M5Launcher](https://github.com/bmorcelli/Launcher).
3. **First boot without the SD card**: set the LoRa region and **turn Bluetooth off** (System screen). With the SD card mounted there is not enough memory for Bluetooth (see [docs/DESIGN.md](docs/DESIGN.md#memory)).
4. Put your routes in `/routes` on the SD card, insert it and choose a route on the Route screen (Enter → *Choose route*).
5. Optional: make background maps for your routes and copy them to `/maps/lines` ([docs/MAPS.md](docs/MAPS.md)).

How to use it on the device: [docs/USAGE.md](docs/USAGE.md).

## Documentation

| Document | Contents |
|---|---|
| [docs/USAGE.md](docs/USAGE.md) | Screen, keys, menu, settings, where to get routes, SD card layout |
| [docs/BUILD.md](docs/BUILD.md) | How to build, install, read the serial log and update to a newer Meshtastic |
| [docs/DESIGN.md](docs/DESIGN.md) | What changes in Meshtastic, file by file; how the module works; memory; how to change things |
| [docs/MAPS.md](docs/MAPS.md) | Background maps: how to make them, tile format, how they are drawn |

## Status

Tested in a desktop simulation (out-and-back route, going off and back, arrival, a 40 km route, broken files) and on the device (boots, loads routes, detects the GPS). Not yet tested on a real walk. It is based on Meshtastic's development branch, not on a stable release.

## History

1. Meshtastic `0449b1a`, unchanged (history squashed; the full history is in the upstream repository).
2. Cardputer ADV: microSD support and the Route screen.
3. This README and the docs.
4. Background maps (branch `background-maps`).
