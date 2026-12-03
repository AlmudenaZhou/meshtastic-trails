# Background maps

The Route screen can draw streets, paths, tracks and rivers under the route, so you can see crossings and side paths when you leave it. The maps are prepared on a computer and copied to the SD card; the Cardputer works fully offline.

## The idea (same as Trail Mate, adapted to the Cardputer)

[Trail Mate](https://github.com/vicliu624/trail-mate) keeps offline map tiles on the SD card in `{z}/{x}/{y}` folders (Web Mercator) and prepares them with a desktop tool, for a buffer around each route. This fork follows the same layout and the same workflow, with one difference forced by the hardware:

- Trail Mate's tiles are PNG images, decoded on the device. Its devices have PSRAM.
- The Cardputer ADV has **no PSRAM** and only about 71 KB of free memory with the SD card mounted, and Meshtastic draws its screen in **1 bit** (black and white).
- So the tiles here are **already in the screen's format**: 256 × 256 pixels, 1 bit per pixel, 32 bytes per row, most significant bit = leftmost pixel, 8192 bytes, no header. The device only copies bits; it never decodes an image.

Instead of downloading map images (which OpenStreetMap's tile servers do not allow in bulk), the lines are drawn by the script from OpenStreetMap data (Overpass API).

## Making the maps

`tools/trails/make_maps.py` (Python 3, standard library only):

```
python3 tools/trails/make_maps.py maps-out routes/my-walk.gpx routes/other.gpx
```

- It reads the GPX files, works out which tiles the screen can show while you walk each route, at the 6 scales of the device (zoom 16 to 11), downloads the OpenStreetMap ways for that area and draws them.
- It writes `maps-out/{z}/{x}/{y}.bin`, only the tiles with something drawn, and `maps-out/README.txt` with the attribution.
- Running it again into the same folder with new routes adds their tiles (overlapping tiles are redrawn).
- To check the result on a computer: `python3 tools/trails/make_maps.py --preview maps-out 16` writes `maps-out/preview-16.pbm`, one image with all the tiles of that zoom (any image viewer opens PBM).
- Offline / tests: `--osm data.json` uses an Overpass JSON file instead of downloading.
- Overpass server: `https://overpass-api.de/api/interpreter` by default. The public servers are sometimes busy (HTTP 502 or 504); the tool retries 4 times, waiting longer each time. To use another one, set `OVERPASS_URL`, for example `OVERPASS_URL=https://overpass.kumi.systems/api/interpreter`.

Copy the **contents** of `maps-out` to `/maps/lines` on the SD card:

```
/maps/lines/16/32435/24732.bin
/maps/lines/16/32435/24733.bin
...
/maps/lines/README.txt
```

## What is drawn

| Zoom (device scale) | About (half the map, at 40° latitude) | Lines |
|---|---|---|
| 16 | 100 m | Main roads (2 px), streets, service roads, tracks and paths (dashed), rivers and streams (long dashes) |
| 15 | 200 m | Same as 16 |
| 14 | 400 m | Main roads, streets, tracks and paths, rivers |
| 13 | 800 m | Main roads, bigger streets (tertiary, unclassified), tracks and paths, rivers |
| 12, 11 | 1.5 km, 3 km | Main roads only |

Sidewalks and crossings (`footway=sidewalk|crossing`) are skipped, because they duplicate the streets. The rules are in `kind()`, `STYLE` and `BY_ZOOM` at the top of the script.

## On the device

- If `/maps/lines` exists on the SD card when the Cardputer starts, the map is drawn under the route. The route becomes 2 px wide so it stands out.
- Menu → **Map: ON/OFF** turns it on and off (saved in the settings). It shows *no maps on SD* when there is no `/maps/lines`.
- Where there are no tiles, the map is simply empty: the route works as before.
- The map scales are the tile zoom levels, so the route and the map always match. The scale shown (`Map 108 m`) is the distance from the center to the edge of the map at your latitude.

## How it works on the device

- `RouteModule::renderMap()` runs in the module's thread (every 2 s, and right away after a zoom change). It copies the part of the tiles around you into a small 1-bit buffer: the visible square plus a 24-pixel margin on each side (about 160 × 160 pixels, 3.2 KB).
- It only reads the SD card again when you have moved more than half the margin (12 pixels: about 22 m at the closest scale) or the scale changed. Walking 600 m at the closest scale means about 24 renders, each reading at most 4 tiles row by row (32 bytes at a time) under `spiLock`.
- `drawFrame()` copies the buffer to the screen with `setPixel`, shifted by your movement since the last render, so the SD card is never read while drawing.
- The buffer is freed when the route is removed or the map is turned off.

## Licence

Map data © OpenStreetMap contributors, available under the Open Database Licence (ODbL): <https://www.openstreetmap.org/copyright>. If you share map tiles, keep the attribution (the generated `README.txt` has it).

## Ideas for later

- More kinds of lines (railways, contour lines) or labels: they would need more pixels than this screen has, so test readability first.
- A raster layer (pre-dithered, also 1-bit) from a source that allows offline use, as an option.
- Running the script for a whole area instead of per route.
