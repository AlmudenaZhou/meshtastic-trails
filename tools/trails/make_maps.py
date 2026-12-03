#!/usr/bin/env python3
"""
Background maps for the Route screen (meshtastic-trails).

Like Trail Mate, maps are stored on the SD card as {z}/{x}/{y} tiles (Web Mercator, 256 x 256 px)
covering a buffer around each route. Unlike Trail Mate, the tiles are not PNG: the Cardputer ADV has
no PSRAM and Meshtastic draws its screen in 1 bit, so each tile is already in that format (1 bit per
pixel, 32 bytes per row, most significant bit = leftmost pixel, 8192 bytes). The device only copies
bits; it never decodes an image.

The lines are drawn here from OpenStreetMap data (Overpass API): roads, streets, tracks, paths and
rivers. Map data (c) OpenStreetMap contributors, ODbL.

Usage:
    python3 make_maps.py OUT_DIR route1.gpx [route2.gpx ...]
    python3 make_maps.py --osm data.json OUT_DIR route.gpx     (offline: Overpass JSON from a file)
    python3 make_maps.py --preview OUT_DIR Z                   (writes OUT_DIR/preview-Z.pbm to look at)

Writes OUT_DIR/{z}/{x}/{y}.bin (only tiles with something drawn) and OUT_DIR/README.txt.
Copy the contents of OUT_DIR to /maps/lines on the SD card. Running it again with more routes adds
their tiles. Python 3 standard library only.
"""
import json
import math
import os
import re
import sys
import time
import urllib.parse
import urllib.request

ZOOMS = range(11, 17)   # the device's 6 scales: zoom 16 (closest) ... 11
HALF_VIEW_PX = 84       # half of the device's map buffer: half the map square (about 57 px) + margin (24 px)
OVERPASS = os.environ.get("OVERPASS_URL", "https://overpass-api.de/api/interpreter")  # another server: set OVERPASS_URL
AGENT = "meshtastic-trails/1.0 (+https://github.com/AlmudenaZhou/meshtastic-trails)"

# Kinds of line and how they are drawn: (width in px, dash on, dash off; 0 = solid)
MAJOR, STREET, SERVICE, TRAIL, WATER = range(5)
STYLE = {MAJOR: (2, 0, 0), STREET: (1, 0, 0), SERVICE: (1, 0, 0), TRAIL: (1, 2, 2), WATER: (1, 4, 3)}
# Which kinds appear at each zoom (fewer when zoomed out, so it stays readable)
BY_ZOOM = {
    16: {MAJOR, STREET, SERVICE, TRAIL, WATER},
    15: {MAJOR, STREET, SERVICE, TRAIL, WATER},
    14: {MAJOR, STREET, TRAIL, WATER},
    13: {MAJOR, STREET, TRAIL, WATER},
    12: {MAJOR},
    11: {MAJOR},
}
BIG_STREET = {"tertiary", "tertiary_link", "unclassified"}  # the only streets at zoom 13


def kind(tags):
    h = tags.get("highway")
    if h:
        if tags.get("footway") in ("sidewalk", "crossing") or h in ("proposed", "construction", "elevator", "platform"):
            return None
        if h in ("motorway", "trunk", "primary", "secondary", "motorway_link", "trunk_link", "primary_link",
                 "secondary_link"):
            return MAJOR
        if h in ("tertiary", "tertiary_link", "unclassified", "residential", "living_street", "road"):
            return STREET
        if h in ("service", "pedestrian"):
            return SERVICE
        if h in ("track", "path", "footway", "cycleway", "bridleway", "steps"):
            return TRAIL
        return None
    if tags.get("waterway") in ("river", "stream", "canal"):
        return WATER
    return None


def merc(lat, lon, z):
    """Global pixel coordinates (float) in Web Mercator at zoom z."""
    n = 256 * (1 << z)
    x = (lon + 180.0) / 360.0 * n
    s = math.sin(math.radians(lat))
    y = (0.5 - math.log((1 + s) / (1 - s)) / (4 * math.pi)) * n
    return x, y


def read_gpx(path):
    txt = open(path, encoding="utf-8", errors="replace").read()
    points = []
    for tag in ("trkpt", "rtept"):
        for m in re.finditer(r"<%s\b([^>]*)>" % tag, txt):
            attrs = m.group(1)
            la = re.search(r"\blat\s*=\s*[\"']([-0-9.eE+]+)", attrs)
            lo = re.search(r"\blon\s*=\s*[\"']([-0-9.eE+]+)", attrs)
            if la and lo:
                points.append((float(la.group(1)), float(lo.group(1))))
        if points:
            break
    return points


def route_tiles(points):
    """Tiles needed at each zoom: everything the screen can show while you walk the route."""
    need = {z: set() for z in ZOOMS}
    m = HALF_VIEW_PX + 8
    for z in ZOOMS:
        for la, lo in points:
            x, y = merc(la, lo, z)
            for tx in range(int((x - m) // 256), int((x + m) // 256) + 1):
                for ty in range(int((y - m) // 256), int((y + m) // 256) + 1):
                    need[z].add((tx, ty))
    return need


def tiles_bbox(tiles, z):
    """(south, west, north, east) covering a set of tiles at zoom z."""
    n = 1 << z
    xs = [t[0] for t in tiles]
    ys = [t[1] for t in tiles]

    def lon(x):
        return x / n * 360.0 - 180.0

    def lat(y):
        return math.degrees(math.atan(math.sinh(math.pi * (1 - 2 * y / n))))

    return lat(max(ys) + 1), lon(min(xs)), lat(min(ys)), lon(max(xs) + 1)


def overpass(query):
    data = urllib.parse.urlencode({"data": query}).encode()
    for attempt in range(4):
        try:
            req = urllib.request.Request(OVERPASS, data=data, headers={"User-Agent": AGENT})
            with urllib.request.urlopen(req, timeout=200) as r:
                return json.load(r)
        except Exception as e:  # busy server: wait and retry
            print("  overpass: %s, retry %d" % (e, attempt + 1), file=sys.stderr)
            time.sleep(20 * (attempt + 1))
    raise SystemExit("Overpass does not answer")


def download(box, major_only):
    b = "%.6f,%.6f,%.6f,%.6f" % box
    if major_only:
        q = '[out:json][timeout:180];way["highway"~"^(motorway|trunk|primary|secondary)(_link)?$"](%s);out geom;' % b
    else:
        q = ('[out:json][timeout:180];(way["highway"](%s);way["waterway"~"^(river|stream|canal)$"](%s););out geom;'
             % (b, b))
    return overpass(q)


class Canvas:
    """1-bit tiles of one zoom, only for the wanted tiles."""

    def __init__(self, z, wanted):
        self.z = z
        self.wanted = wanted
        self.tiles = {}

    def dot(self, x, y):
        k = (x >> 8, y >> 8)
        if k not in self.wanted:
            return
        b = self.tiles.get(k)
        if b is None:
            b = self.tiles[k] = bytearray(8192)
        px, py = x & 255, y & 255
        b[py * 32 + (px >> 3)] |= 0x80 >> (px & 7)

    def line(self, x0, y0, x1, y1, width, on, off, phase):
        """Bresenham; returns the dash phase so dashes continue across segments."""
        x0, y0, x1, y1 = int(round(x0)), int(round(y0)), int(round(x1)), int(round(y1))
        dx, dy = abs(x1 - x0), -abs(y1 - y0)
        sx, sy = (1 if x0 < x1 else -1), (1 if y0 < y1 else -1)
        err = dx + dy
        while True:
            if not on or phase % (on + off) < on:
                self.dot(x0, y0)
                if width > 1:
                    self.dot(x0 + 1, y0)
                    self.dot(x0, y0 + 1)
                    self.dot(x0 + 1, y0 + 1)
            phase += 1
            if x0 == x1 and y0 == y1:
                return phase
            e2 = 2 * err
            if e2 >= dy:
                err += dy
                x0 += sx
            if e2 <= dx:
                err += dx
                y0 += sy


def draw(canvas, ways):
    z = canvas.z
    xs = [k[0] for k in canvas.wanted]
    ys = [k[1] for k in canvas.wanted]
    x_min, x_max, y_min, y_max = min(xs) * 256, (max(xs) + 1) * 256, min(ys) * 256, (max(ys) + 1) * 256
    for cls, geom, tags in ways:
        if cls not in BY_ZOOM[z]:
            continue
        if z == 13 and cls == STREET and tags.get("highway") not in BIG_STREET:
            continue
        if z == 13 and cls == TRAIL and tags.get("highway") not in ("track", "path"):
            continue
        if z == 13 and cls == WATER and tags.get("waterway") != "river":
            continue
        width, on, off = STYLE[cls]
        pts = [merc(p["lat"], p["lon"], z) for p in geom]
        if max(p[0] for p in pts) < x_min or min(p[0] for p in pts) > x_max or \
           max(p[1] for p in pts) < y_min or min(p[1] for p in pts) > y_max:
            continue  # completely outside the wanted area
        phase = 0
        for (a, b), (c, d) in zip(pts, pts[1:]):
            phase = canvas.line(a, b, c, d, width, on, off, phase)


def preview(out, z):
    """Joins all the tiles of a zoom into one PBM image, to check them on a computer."""
    d = os.path.join(out, str(z))
    tiles = {}
    for x in os.listdir(d):
        for f in os.listdir(os.path.join(d, x)):
            tiles[(int(x), int(f[:-4]))] = open(os.path.join(d, x, f), "rb").read()
    xs = [k[0] for k in tiles]
    ys = [k[1] for k in tiles]
    w, h = (max(xs) - min(xs) + 1) * 256, (max(ys) - min(ys) + 1) * 256
    img = bytearray(w // 8 * h)
    for (tx, ty), b in tiles.items():
        ox, oy = (tx - min(xs)) * 32, (ty - min(ys)) * 256
        for r in range(256):
            img[(oy + r) * (w // 8) + ox:(oy + r) * (w // 8) + ox + 32] = b[r * 32:(r + 1) * 32]
    name = os.path.join(out, "preview-%d.pbm" % z)
    with open(name, "wb") as f:
        f.write(b"P4\n%d %d\n" % (w, h) + bytes(img))
    print(name)


def main():
    args = sys.argv[1:]
    if len(args) == 3 and args[0] == "--preview":
        preview(args[1], int(args[2]))
        return 0
    osm_file = None
    if len(args) > 1 and args[0] == "--osm":
        osm_file = json.load(open(args[1]))
        args = args[2:]
    if len(args) < 2:
        print(__doc__)
        return 1
    out, gpxs = args[0], args[1:]

    need = {z: set() for z in ZOOMS}
    for g in gpxs:
        points = read_gpx(g)
        if not points:
            print("%s: no points, skipped" % g, file=sys.stderr)
            continue
        for z, tiles in route_tiles(points).items():
            need[z] |= tiles
        print("%s: %d points" % (os.path.basename(g), len(points)))
    if not need[16]:
        return 1

    # Two downloads: everything around the routes (zooms 13-16) and only big roads further out (11-12)
    if osm_file is not None:
        detail = major = osm_file
    else:
        detail = download(tiles_bbox(need[13], 13), False)
        major = download(tiles_bbox(need[11], 11), True)

    def ways(data):
        out_ways = []
        for el in data.get("elements", []):
            if el.get("type") == "way" and el.get("geometry"):
                c = kind(el.get("tags", {}))
                if c is not None:
                    out_ways.append((c, el["geometry"], el.get("tags", {})))
        return out_ways

    detail_ways, major_ways = ways(detail), ways(major)
    print("ways: %d (detail), %d (major roads)" % (len(detail_ways), len(major_ways)))

    total = 0
    for z in ZOOMS:
        canvas = Canvas(z, need[z])
        draw(canvas, detail_ways if z >= 13 else major_ways)
        written = 0
        for (tx, ty), b in canvas.tiles.items():
            if not any(b):
                continue
            d = os.path.join(out, str(z), str(tx))
            os.makedirs(d, exist_ok=True)
            with open(os.path.join(d, "%d.bin" % ty), "wb") as f:
                f.write(b)
            written += 1
        total += written
        print("zoom %d: %d tiles needed, %d with something drawn" % (z, len(need[z]), written))
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "README.txt"), "a") as f:
        f.write("Background maps for the Route screen (meshtastic-trails), made by tools/trails/make_maps.py.\n"
                "Tiles {z}/{x}/{y}.bin: Web Mercator, 256x256, 1 bit per pixel (32 bytes per row).\n"
                "Map data (c) OpenStreetMap contributors, ODbL: https://www.openstreetmap.org/copyright\n"
                "%s: %s\n" % (time.strftime("%Y-%m-%d"), ", ".join(os.path.basename(g) for g in gpxs)))
    print("total: %d tiles, %d KB" % (total, total * 8))
    return 0


if __name__ == "__main__":
    sys.exit(main())
