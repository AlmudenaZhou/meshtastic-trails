# Using the Route screen

## First boot

1. Boot **without** the SD card. Meshtastic asks for the LoRa region: choose the one for your country (`EU_868` in Spain and most of Europe).
2. Go to the **System** screen, press Enter and turn **Bluetooth off**. This is required as long as the SD card is inserted: see [DESIGN.md](DESIGN.md#memory).
3. Switch off, insert the SD card and switch on again.
4. The first GPS fix can take 5–15 minutes under open sky (it does not work indoors). After that it takes seconds to a minute. `No GPS (7)` means it sees 7 satellites but has no fix yet.

If you want to use the Meshtastic phone app, turn Bluetooth on and remove the SD card.

## Keys

The Cardputer's arrow keys move between Meshtastic screens (left / right). On the Route screen:

| Key | Action |
|---|---|
| Up / Down | Zoom the map in / out |
| Enter | Open the Route menu |

## The screen

- **Left:** the map, north up. The route is a line, the start a small square and the finish a circle. With background maps on the SD card, streets (solid), tracks and paths (dashed) and rivers (long dashes) are drawn underneath and the route becomes thicker ([MAPS.md](MAPS.md)). You are in the center: a triangle pointing where you are heading, or a dot if you are standing still. Without a GPS fix, the map is centered on the start of the route.
- **Right**, top to bottom:
  - `Gap 7 m`: distance to the route. It becomes `OFF 120 m`, highlighted, when you are beyond the alert distance. The arrow at the right edge points towards the path (a point about 30 m ahead along the route).
  - `0.7/3.0 km`: distance done along the route / total.
  - `Left 2.3 km`: distance left (`Arrived!` at the end).
  - `Alert 50m 30s` or `Alert OFF`.
  - `Map 108 m`: map scale (meters from the center to the edge, at your latitude), with `REC` while recording.
- **Header:** the route name.

## Menu (Enter)

| Option | What it does |
|---|---|
| Alert: ON/OFF | Turns the off-route alert on or off immediately |
| Distance | Meters off the route before alerting (default 50) |
| Time | Seconds off the route before alerting (default 30) |
| Choose route | List of `.gpx` files in `/routes`, then your recordings (newest first) |
| Scale | Map scale, 6 steps from about 100 m to 3 km (the exact values depend on the latitude) |
| Map: ON/OFF | Background map on or off (*no maps on SD* if there is no `/maps/lines`) |
| Record: ON/OFF | Record your track while a route is loaded |
| Fast GPS: ON/OFF | GPS every 5 s while a route is loaded (uses more battery) |
| Reverse direction | Walk the route backwards |
| Remove route | Unload the route and restore the normal GPS interval |

All settings are stored in the device's internal flash (`/prefs/route.txt`), not on the SD card, so they can be changed on the trail. After a reboot, the last route is loaded again with the same direction.

## Alerts

- **Off route:** if you are more than *Distance* meters from the route for more than *Time* seconds, it beeps, wakes the screen, switches to the Route screen and shows `Off route: 63 m`. If you stay off, it reminds you every 2 minutes.
- **Back on the route:** when you get closer than 80 % of *Distance* (the margin avoids flickering right at the limit), a short tone and `Back on the route`.
- **Arrival:** within 30 m of the finish, with almost the whole route done, `You reached the end`. Off-route alerts stop.
- On out-and-back and loop routes, the position is matched near where you were, so passing next to the way back does not make it jump, and at the start it picks the beginning of the route, not the end.

## Routes

- Any GPX with `<trkpt>` (track points) works; if there are none, `<rtept>` (route points) are used.
- Up to 15 files appear in the list. Routes are simplified to at most 2000 points, one every 5 m (further apart on very long routes).
- Where to get them: Wikiloc or Komoot (account needed), Waymarked Trails (no account), national mapping agencies, or a planner such as BRouter. Example with BRouter (`lon,lat` points separated by `|`, here a loop):

```
B='https://brouter.de/brouter?profile=hiking-mountain&alternativeidx=0&format=gpx'
curl -sS -o my-walk.gpx "$B&lonlats=-3.6265,40.5575|-3.6430,40.5690|-3.6265,40.5575"
```

## SD card layout

```
/routes/                    your .gpx routes
/routes/recordings/         recorded tracks: YYYYMMDD-HHMM.gpx (UTC), -2, -3... if the name exists
/maps/lines/{z}/{x}/{y}.bin  background map tiles (optional, see MAPS.md)
```

Recordings add a point every 10 m walked and are always valid GPX, even if the device switches off in the middle. They also show up in *Choose route*, so a recorded walk can be repeated.

## Things to know

- **Battery:** with a route loaded the GPS is on all the time (every 5 s). Leave with a full battery; *Fast GPS: OFF* saves power but the position updates far less often.
- **No compass:** the Cardputer has no magnetometer. Arrows use the direction you are moving in; when you stand still the map stays north up and the arrow shows the absolute direction.
