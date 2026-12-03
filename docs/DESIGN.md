# Design and changes

This document explains what this fork changes in Meshtastic and how the Route screen works, so that it can be maintained or changed later.

## Files changed

All changes are on top of Meshtastic `0449b1a` (`develop`, 2.8.4).

| File | Change |
|---|---|
| `variants/esp32s3/m5stack_cardputer_adv/variant.h` | Enables the microSD card (`HAS_SDCARD`, pins, `SDCARD_SHARES_LORA_SPI`) and the Route screen (`HAS_ROUTE`) |
| `src/FSCommon.cpp` | In `setupSDCard()`, puts the LoRa CS pin high before starting the SD card (only with `SDCARD_SHARES_LORA_SPI`) |
| `src/modules/Modules.cpp` | Creates `RouteModule` |
| `src/graphics/Screen.cpp` | On the Route screen, Up/Down zoom the map and Enter opens its menu |
| `src/modules/RouteModule.h`, `.cpp` | New: the whole Route screen |
| `tools/trails/make_maps.py` | New: makes the background map tiles on a computer ([MAPS.md](MAPS.md)) |

Nothing else in Meshtastic is touched. Every change is behind `HAS_ROUTE` / `HAS_SDCARD`, so other boards build exactly as upstream.

## microSD on the Cardputer ADV

The Cardputer ADV's microSD slot shares the SPI bus with the Cap LoRa-1262:

| Signal | Pin |
|---|---|
| SCK | G40 |
| MISO | G39 |
| MOSI | G14 |
| SD CS | G12 |
| LoRa CS | G5 |

- `variant.h` maps Meshtastic's `SPI_SCK/MISO/MOSI` to the LoRa pins and sets `SDCARD_CS` to G12.
- While the SD card starts, the radio must not answer on the bus, so `setupSDCard()` sets the LoRa CS high first.
- Every SD access in `RouteModule` takes `spiLock`, the same lock the radio driver uses, so SD and LoRa never talk at the same time.

## Memory

The Cardputer ADV has an ESP32-S3 with 8 MB of flash and **no PSRAM**.

- With the SD card mounted, about **71 KB** of heap are left after boot.
- If Bluetooth is on, it fails to allocate (`BLE_INIT: Malloc failed`), then LoRa encryption fails (`esp-aes: Failed to allocate memory`) and the device reboot-loops at the welcome screen. That is why Bluetooth must be off when the SD card is inserted.
- The Route screen itself uses: the route (2000 points max: 2 × 4 bytes per point while loading, plus 4 bytes per point for cumulative distances once loaded, so up to 24 KB), a 2 KB read buffer on the stack while loading, the background map buffer (about 3.2 KB, only with maps) and small fixed state. Arrays are shrunk to the real number of points after loading.
- Any new feature must keep this in mind: avoid big buffers, read from the SD card in small pieces, and free memory when the route is removed.

## How `RouteModule` works

`RouteModule` is a Meshtastic `MeshModule` (so it gets a screen frame) and an `OSThread` (so it runs periodically). It does not send or receive packets.

### Main loop (`runOnce`, every 2 s)

1. First run: checks the SD card, loads the settings and, if a route was loaded before the reboot, starts loading it again.
2. Opens a pending menu, if any (menus are requested from banner callbacks and opened here, see *Menus* below).
3. While a GPX is loading, reads one 2 KB block and returns after 5 ms, so loading never blocks the radio or the screen.
4. Applies the GPS interval (`applyGps`).
5. With a route ready: `update()` (position on the route), `checkOffRoute()` (alerts), `recordPoint()` (recording) and `renderMap()` (background map, see [MAPS.md](MAPS.md)).

### Loading a GPX (`startLoad`, `loadStep`, `processTag`, `addPoint`, `finishLoad`)

- A tiny streaming parser: it only looks at tags, collects each tag in a 200-byte buffer and reads the `lat`/`lon` attributes of `<trkpt>`. If the file has no `<trkpt>`, it reads it again looking for `<rtept>`.
- Points closer than `spacing` (5 m) to the previous one are skipped. When 2000 points are reached, every second point is dropped and the spacing doubles. The last point of the file is always kept (it is the finish).
- At the end, arrays are shrunk with `realloc`, cumulative distances are computed and the route name is taken from the file name.

### Matching the position to the route (`update`)

- Positions are converted to a local flat projection in meters around the current position (`Proj`), which is accurate for hiking distances.
- The closest segment is searched first in a window around the last match (30 segments back, 300 ahead), and in the whole route only if that is too far. Among segments that are almost equally close, the first one wins. Together, this keeps out-and-back and loop routes from jumping to the way back.
- From the match it computes the distance to the route, the distance done, and a bearing to a point about 30 m ahead along the route (for the arrow).
- Arrival: within 30 m of the last point and with at least `total - 100 m` done.

### Alerts (`checkOffRoute`, `alert`)

- Off route: more than `alertMeters` for more than `alertSeconds`. Reminder every 2 minutes. Back on the route below 80 % of `alertMeters` (hysteresis).
- `alert()` wakes the screen, focuses the Route frame, shows a banner and plays an RTTTL tone through Meshtastic's `audioThread` (I2S speaker on the Cardputer).

### Recording (`recordPoint`)

- Creates `/routes/recordings/YYYYMMDD-HHMM.gpx` (UTC from the GPS) with header and footer, then for each new point opens the file in `r+` mode, seeks to just before the footer, writes the point and the footer again. So the file is valid GPX at any time.
- A point every 10 m of movement; nothing while standing still.

### Fast GPS (`applyGps`)

- While a route is loaded, `config.position.gps_update_interval` is set to 5 s **in memory only** (it is never saved to Meshtastic's config). The previous value is kept in the module's settings (`gpsorig`) so it can be restored after removing the route, even across reboots.

### Settings

Plain `key=value` text in `/prefs/route.txt` on the internal LittleFS:

```
alert=1
meters=50
seconds=30
zoom=2
record=1
reversed=0
fastgps=1
map=1
gpsorig=0
route=/routes/my-walk.gpx
```

### Screen (`drawFrame`)

- Meshtastic's BaseUI draws on an `OLEDDisplay`-compatible 1-bit buffer, also on the Cardputer's 240×135 TFT. `FONT_SMALL` is 19 px tall there, so the right column uses the same line spacing as the rest of Meshtastic (`getTextPositions`) and fits 5 lines; lines that would fall below the screen are skipped.
- The map is a square on the left, as tall as the space below the header. Route segments are clipped to it (Liang-Barsky).
- Map scales are Web Mercator zoom levels (16 to 11): pixels per meter = 1 / (156543.03 × cos(latitude) / 2^zoom). That way the route, drawn in local meters, and the map tiles share exactly the same pixels.
- The background map buffer is copied first (with `setPixel`), then the route (2 px wide when there is a map), the start/finish marks and your position.

### Menus

Meshtastic's banner callbacks are plain function pointers and cannot capture variables, so they call methods on the global `routeModule`. A sub-menu cannot be opened from inside another banner's callback, so `requestMenu()` stores it and wakes the thread after 50 ms to open it.

## How to change things

| To change | Where |
|---|---|
| Default alert distance / time | `Settings` in `RouteModule.h` |
| Reminder interval, GPS interval with a route, fix timeout | Constants at the top of `RouteModule.cpp` (`REPEAT_ALERT_MS`, `FAST_GPS_S`, `FIX_MAX_AGE_MS`) |
| Map scales | `MAX_TILE_ZOOM` and `NUM_SCALES` in `RouteModule.cpp` (they must match `ZOOMS` in `make_maps.py`) |
| What the map shows | `kind()`, `STYLE` and `BY_ZOOM` in `tools/trails/make_maps.py` |
| How often the map is re-read | `MAP_MARGIN` in `RouteModule.cpp` (and `HALF_VIEW_PX` in `make_maps.py`) |
| Max points / spacing | `MAX_POINTS` in `RouteModule.h`, initial `spacing` in `startLoad` (memory: 12 bytes per point) |
| Folders on the SD card | `ROUTES_DIR`, `RECORDINGS_DIR` |
| Alert tones | `strongTone` / `softTone` in `alert()` (RTTTL) |
| Texts on screen | `drawFrame` (keep them short: the right column is about 13 characters wide) |
| Keys | `Screen::handleInputEvent` in `src/graphics/Screen.cpp` |
| Another board | Define `HAS_ROUTE` and make sure `HAS_SDCARD` works in its `variant.h` |

## How to test

What was checked in the desktop simulation (module code compiled on a PC with mocks):

- Walking an out-and-back route: distance done grows correctly and passing 7 m from the way back does not jump to it.
- Going 120 m off for 40 s: one alert; coming back: "Back on the route"; with the alert off: no alert.
- Arriving at the finish of an out-and-back route: arrival only at the real end, not at the start.
- Reversing the route, reboot (route and direction restored), removing the route (GPS interval restored).
- A 40 km route (simplified to about 1000 points, 40 m spacing), a GPX with only `<rtept>`, an empty GPX and broken files.
- The screen never draws outside the map square.
- Background map (pictures of the simulated screen checked by eye): streets of a test grid line up with the route at every scale; walking 600 m at the closest scale re-reads the tiles 24 times; between reads the map moves with you; turning the map off frees the buffer; far from any tile the map is empty; no memory errors (AddressSanitizer).

On the device: boots with the SD card (Bluetooth off), lists and loads routes, detects the GPS. Still to do: a real walk.
