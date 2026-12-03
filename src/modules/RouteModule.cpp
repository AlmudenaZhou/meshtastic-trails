#include "RouteModule.h"

#if HAS_SCREEN && defined(HAS_ROUTE) && defined(HAS_SDCARD)

#include "FSCommon.h"
#include "GPSStatus.h"
#include "NodeDB.h"
#include "SPILock.h"
#include "gps/GeoCoord.h"
#include "gps/RTC.h"
#include "graphics/ScreenFonts.h"
#include "graphics/SharedUIDisplay.h"
#include "graphics/draw/CompassRenderer.h"
#include "graphics/draw/NodeListRenderer.h"
#include "main.h"
#include <SD.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#ifdef HAS_I2S
#include "AudioThread.h"
#endif

RouteModule *routeModule;

namespace
{
constexpr const char *ROUTES_DIR = "/routes";
constexpr const char *RECORDINGS_DIR = "/routes/recordings";
constexpr const char *SETTINGS_FILE = "/prefs/route.txt";
constexpr const char *MAPS_DIR = "/maps/lines"; // 1-bit tiles {z}/{x}/{y}.bin made by tools/trails/make_maps.py
constexpr uint32_t PERIOD_MS = 2000;          // how often everything is recomputed
constexpr uint32_t FIX_MAX_AGE_MS = 20000;    // a fix older than this does not count
constexpr uint32_t REPEAT_ALERT_MS = 120000;  // if you stay off the route, reminder every 2 min
constexpr uint32_t FAST_GPS_S = 5;            // GPS interval while a route is loaded
constexpr uint16_t READ_BLOCK = 2048;         // GPX bytes per loading step
constexpr float M_PER_DEG_LAT = 110574.0f;
constexpr float M_PER_DEG_LON_EQUATOR = 111320.0f;
// Map scales: each one is a Web Mercator zoom level, so the route and the background map tiles share
// the same pixels. Scale 0 = zoom 16 (about 1.8 m per pixel at 40 degrees of latitude) ... scale 5 = zoom 11.
constexpr uint8_t MAX_TILE_ZOOM = 16;
constexpr uint8_t NUM_SCALES = 6;
constexpr int16_t MAP_MARGIN = 24;   // extra pixels rendered around the visible map, so small moves need no SD reads
constexpr int16_t TILE = 256;        // tile size in pixels
constexpr int16_t TILE_ROW_BYTES = 32; // one 1-bit tile row
constexpr int16_t DEFAULT_MAP_SIDE = 110; // map square on the Cardputer's screen, used before the first draw

// Meters per pixel at a tile zoom and latitude (Web Mercator)
float metersPerPixel(uint8_t z, int32_t lat)
{
    return 156543.03392f * cosf(lat * 1e-7f * (float)M_PI / 180.0f) / (float)(1UL << z);
}

// Global Web Mercator pixel coordinates at tile zoom z
void mercator(int32_t lat, int32_t lon, uint8_t z, double &x, double &y)
{
    const double n = 256.0 * (double)(1UL << z);
    x = (lon * 1e-7 + 180.0) / 360.0 * n;
    const double s = sin(lat * 1e-7 * M_PI / 180.0);
    y = (0.5 - log((1 + s) / (1 - s)) / (4 * M_PI)) * n;
}

const char REC_HEADER[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                          "<gpx version=\"1.1\" creator=\"Cardputer Route\" xmlns=\"http://www.topografix.com/GPX/1/1\">\n"
                          "<trk><name>Track</name><trkseg>\n";
const char REC_FOOTER[] = "</trkseg></trk></gpx>\n";

// Local projection in meters around (lat0, lon0)
struct Proj {
    int32_t lat0, lon0;
    float kx, ky;
    Proj(int32_t la, int32_t lo) : lat0(la), lon0(lo)
    {
        ky = M_PER_DEG_LAT * 1e-7f;
        kx = M_PER_DEG_LON_EQUATOR * cosf(la * 1e-7f * (float)M_PI / 180.0f) * 1e-7f;
    }
    void xy(int32_t la, int32_t lo, float &x, float &y) const
    {
        x = (float)(lo - lon0) * kx;
        y = (float)(la - lat0) * ky;
    }
};

float meters(int32_t la1, int32_t lo1, int32_t la2, int32_t lo2)
{
    return GeoCoord::latLongToMeter(la1 * 1e-7, lo1 * 1e-7, la2 * 1e-7, lo2 * 1e-7);
}

// Distance from (0,0) to segment A-B (in local meters); t = position along the segment (0..1)
float segmentDist(float ax, float ay, float bx, float by, float &t)
{
    const float dx = bx - ax, dy = by - ay;
    const float l2 = dx * dx + dy * dy;
    t = l2 > 0 ? -(ax * dx + ay * dy) / l2 : 0;
    t = std::max(0.0f, std::min(1.0f, t));
    const float px = ax + t * dx, py = ay + t * dy;
    return sqrtf(px * px + py * py);
}

// Reads the value of an attribute (lat="..." or lat='...') inside a tag
bool attribute(const char *tag, const char *name, double &value)
{
    const size_t n = strlen(name);
    for (const char *p = tag; (p = strstr(p, name)) != nullptr; p += n) {
        // must be the whole name (not "xlat")
        if (p != tag && (isalnum((unsigned char)p[-1]) || p[-1] == '_' || p[-1] == ':'))
            continue;
        const char *q = p + n;
        while (*q == ' ')
            q++;
        if (*q != '=')
            continue;
        q++;
        while (*q == ' ')
            q++;
        if (*q != '"' && *q != '\'')
            continue;
        q++;
        char *end;
        value = strtod(q, &end);
        return end != q;
    }
    return false;
}

void formatDistance(char *buf, size_t n, float m)
{
    if (m < 0)
        snprintf(buf, n, "--");
    else if (lroundf(m) < 1000)
        snprintf(buf, n, "%d m", (int)lroundf(m));
    else if (m < 10000)
        snprintf(buf, n, "%.2f km", m / 1000.0f);
    else
        snprintf(buf, n, "%.1f km", m / 1000.0f);
}

bool endsWithGpx(const char *name)
{
    const size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".gpx") == 0;
}

// Clips a line to a rectangle (Liang-Barsky). Returns false if it is outside.
bool clipLine(float &x0, float &y0, float &x1, float &y1, float xmin, float ymin, float xmax, float ymax)
{
    float t0 = 0, t1 = 1;
    const float dx = x1 - x0, dy = y1 - y0;
    const float p[4] = {-dx, dx, -dy, dy};
    const float q[4] = {x0 - xmin, xmax - x0, y0 - ymin, ymax - y0};
    for (int i = 0; i < 4; i++) {
        if (p[i] == 0) {
            if (q[i] < 0)
                return false;
        } else {
            const float r = q[i] / p[i];
            if (p[i] < 0) {
                if (r > t1)
                    return false;
                if (r > t0)
                    t0 = r;
            } else {
                if (r < t0)
                    return false;
                if (r < t1)
                    t1 = r;
            }
        }
    }
    const float nx0 = x0 + t0 * dx, ny0 = y0 + t0 * dy;
    x1 = x0 + t1 * dx;
    y1 = y0 + t1 * dy;
    x0 = nx0;
    y0 = ny0;
    return true;
}
} // namespace

RouteModule::RouteModule() : MeshModule("route"), concurrency::OSThread("Route", 1000)
{
    routeModule = this;
}

// ======================================================================
// Main loop
// ======================================================================

int32_t RouteModule::runOnce()
{
    if (!started) {
        started = true;
        {
            concurrency::LockGuard g(spiLock);
            sdOk = SD.cardType() != CARD_NONE;
            mapsAvailable = sdOk && SD.exists(MAPS_DIR);
        }
        loadSettings();
        // If a route was loaded before switching off, load it again
        if (sdOk && !settings.route.empty())
            startLoad(settings.route);
    }

    if (pendingMenu != Menu::None) {
        const Menu m = pendingMenu;
        pendingMenu = Menu::None;
        switch (m) {
        case Menu::Main:
            openMenu();
            break;
        case Menu::Choose: {
            listRoutes();
            static const char *options[MAX_ROUTE_LIST + 1];
            options[0] = "Back";
            for (int i = 0; i < numRouteList; i++)
                options[i + 1] = routeList[i].c_str();
            graphics::BannerOverlayOptions b;
            b.message = numRouteList ? "Choose route" : (sdOk ? "No .gpx in /routes" : "No SD card");
            b.optionsArrayPtr = options;
            b.optionsCount = numRouteList + 1;
            b.bannerCallback = [](int sel) {
                if (sel > 0)
                    routeModule->chooseRoute(sel - 1);
                else
                    routeModule->requestMenu(Menu::Main);
            };
            screen->showOverlayBanner(b);
            break;
        }
        case Menu::Meters:
            screen->showNumberPicker("Meters to alert", 30000, 3, false, [](uint32_t v) { routeModule->setMeters(v); });
            break;
        case Menu::Seconds:
            screen->showNumberPicker("Seconds off route", 30000, 3, false, [](uint32_t v) { routeModule->setSeconds(v); });
            break;
        case Menu::Zoom: {
            // Labels: meters from the center to the edge of the map, at the current latitude
            static char labels[NUM_SCALES][12];
            static const char *options[NUM_SCALES];
            const int32_t la = hasFix ? myLat : (numPoints ? lat[0] : 405000000);
            const int16_t side = mapSide ? mapSide : DEFAULT_MAP_SIDE;
            for (uint8_t i = 0; i < NUM_SCALES; i++) {
                const float m = (side / 2.0f) * metersPerPixel(MAX_TILE_ZOOM - i, la);
                if (m < 1000)
                    snprintf(labels[i], sizeof(labels[i]), "%d m", (int)lroundf(m / 10) * 10);
                else
                    snprintf(labels[i], sizeof(labels[i]), "%.1f km", m / 1000.0f);
                options[i] = labels[i];
            }
            graphics::BannerOverlayOptions b;
            b.message = "Map scale";
            b.optionsArrayPtr = options;
            b.optionsCount = NUM_SCALES;
            b.InitialSelected = settings.zoom;
            b.bannerCallback = [](int sel) { routeModule->setZoom((uint8_t)sel); };
            screen->showOverlayBanner(b);
            break;
        }
        default:
            break;
        }
    }

    if (load == Load::Reading) {
        loadStep();
        if (load == Load::Reading)
            return 5; // keep reading soon, without blocking everything else
    }

    // GPS every 5 s only while a route is loaded (and back to the previous value otherwise). No-op if already right.
    applyGps();

    if (load == Load::Ready) {
        update();
        checkOffRoute();
        recordPoint();
        renderMap();
    }
    return PERIOD_MS;
}

void RouteModule::requestMenu(Menu m)
{
    pendingMenu = m;
    setIntervalFromNow(50);
}

// ======================================================================
// Menu
// ======================================================================

void RouteModule::openMenu()
{
    enum Opt { Back, Alert, Meters, Seconds, Choose, Zoom, MapOpt, Record, FastGps, Reverse, Remove };
    static char txtAlert[24], txtMeters[24], txtSeconds[24], txtRecord[24], txtGps[24], txtMap[24];
    snprintf(txtAlert, sizeof(txtAlert), "Alert: %s", settings.alertOn ? "ON" : "OFF");
    snprintf(txtMeters, sizeof(txtMeters), "Distance: %u m", settings.alertMeters);
    snprintf(txtSeconds, sizeof(txtSeconds), "Time: %u s", settings.alertSeconds);
    snprintf(txtRecord, sizeof(txtRecord), "Record: %s", settings.record ? "ON" : "OFF");
    snprintf(txtGps, sizeof(txtGps), "Fast GPS: %s", settings.fastGps ? "ON" : "OFF");
    snprintf(txtMap, sizeof(txtMap), "Map: %s", !mapsAvailable ? "no maps on SD" : (settings.showMap ? "ON" : "OFF"));
    static const char *options[12];
    static int values[12];
    int n = 0;
    options[n] = "Back";
    values[n++] = Back;
    options[n] = txtAlert;
    values[n++] = Alert;
    options[n] = txtMeters;
    values[n++] = Meters;
    options[n] = txtSeconds;
    values[n++] = Seconds;
    options[n] = "Choose route";
    values[n++] = Choose;
    options[n] = "Scale";
    values[n++] = Zoom;
    options[n] = txtMap;
    values[n++] = MapOpt;
    options[n] = txtRecord;
    values[n++] = Record;
    options[n] = txtGps;
    values[n++] = FastGps;
    if (numPoints > 1) {
        options[n] = "Reverse direction";
        values[n++] = Reverse;
        options[n] = "Remove route";
        values[n++] = Remove;
    }

    graphics::BannerOverlayOptions b;
    b.message = "Route";
    b.optionsArrayPtr = options;
    b.optionsEnumPtr = values;
    b.optionsCount = n;
    b.bannerCallback = [](int sel) {
        switch (sel) {
        case Alert:
            routeModule->toggleAlert();
            break;
        case Meters:
            routeModule->requestMenu(Menu::Meters);
            break;
        case Seconds:
            routeModule->requestMenu(Menu::Seconds);
            break;
        case Choose:
            routeModule->requestMenu(Menu::Choose);
            break;
        case Zoom:
            routeModule->requestMenu(Menu::Zoom);
            break;
        case MapOpt:
            routeModule->toggleMap();
            break;
        case Record:
            routeModule->toggleRecord();
            break;
        case FastGps:
            routeModule->toggleFastGps();
            break;
        case Reverse:
            routeModule->reverseDirection();
            break;
        case Remove:
            routeModule->removeRoute();
            break;
        default:
            break;
        }
    };
    screen->showOverlayBanner(b);
}

void RouteModule::toggleAlert()
{
    settings.alertOn = !settings.alertOn;
    offSince = 0;
    alerted = false;
    saveSettings();
    screen->showSimpleBanner(settings.alertOn ? "Off-route alert: ON" : "Off-route alert: OFF", 2000);
}

void RouteModule::toggleRecord()
{
    settings.record = !settings.record;
    if (!settings.record)
        recordFile.clear(); // next time a new file is started
    saveSettings();
    screen->showSimpleBanner(settings.record ? "Record track: ON" : "Record track: OFF", 2000);
}

void RouteModule::toggleFastGps()
{
    settings.fastGps = !settings.fastGps;
    applyGps();
    saveSettings();
    screen->showSimpleBanner(settings.fastGps ? "GPS every 5 s with route" : "Normal GPS", 2000);
}

void RouteModule::toggleMap()
{
    if (!mapsAvailable) {
        screen->showSimpleBanner("No maps in /maps/lines", 2500);
        return;
    }
    settings.showMap = !settings.showMap;
    if (!settings.showMap)
        freeMap();
    saveSettings();
    setIntervalFromNow(20); // render now
    screen->showSimpleBanner(settings.showMap ? "Background map: ON" : "Background map: OFF", 2000);
}

void RouteModule::setMeters(uint32_t m)
{
    if (m < 10)
        m = 10;
    settings.alertMeters = (uint16_t)m;
    offSince = 0;
    alerted = false;
    saveSettings();
    char t[32];
    snprintf(t, sizeof(t), "Alert at %u m", settings.alertMeters);
    screen->showSimpleBanner(t, 2000);
}

void RouteModule::setSeconds(uint32_t s)
{
    settings.alertSeconds = (uint16_t)s;
    offSince = 0;
    alerted = false;
    saveSettings();
    char t[32];
    snprintf(t, sizeof(t), "After %u s off route", settings.alertSeconds);
    screen->showSimpleBanner(t, 2000);
}

void RouteModule::setZoom(uint8_t z)
{
    settings.zoom = std::min<uint8_t>(z, NUM_SCALES - 1);
    saveSettings();
    setIntervalFromNow(20); // render the map at the new scale
}

void RouteModule::zoomIn()
{
    if (settings.zoom > 0) {
        settings.zoom--;
        saveSettings();
        setIntervalFromNow(20);
    }
}

void RouteModule::zoomOut()
{
    if (settings.zoom + 1 < NUM_SCALES) {
        settings.zoom++;
        saveSettings();
        setIntervalFromNow(20);
    }
}

void RouteModule::reverseDirection()
{
    if (numPoints < 2)
        return;
    std::reverse(lat, lat + numPoints);
    std::reverse(lon, lon + numPoints);
    cumul[0] = 0;
    for (uint16_t i = 1; i < numPoints; i++)
        cumul[i] = cumul[i - 1] + (uint32_t)lroundf(meters(lat[i - 1], lon[i - 1], lat[i], lon[i]));
    settings.reversed = !settings.reversed;
    currentSeg = -1;
    arrived = false;
    saveSettings();
    screen->showSimpleBanner("Direction reversed", 2000);
}

void RouteModule::removeRoute()
{
    if (loadHandle) {
        concurrency::LockGuard g(spiLock);
        loadHandle.close();
    }
    freeRoute();
    load = Load::None;
    settings.route.clear();
    settings.reversed = false;
    recordFile.clear();
    saveSettings();
    applyGps();
    screen->showSimpleBanner("Route removed", 2000);
}

void RouteModule::chooseRoute(int i)
{
    if (i < 0 || i >= numRouteList)
        return;
    settings.reversed = false;
    recordFile.clear();
    startLoad(std::string(ROUTES_DIR) + "/" + routeList[i]);
}

void RouteModule::listRoutes()
{
    numRouteList = 0;
    if (!sdOk)
        return;
    // First the routes in /routes (by name) and then the recordings (newest first),
    // so that a recorded walk can be repeated.
    auto readDir = [&](const char *dirName, const char *prefix, bool reverse) {
        const int first = numRouteList;
        concurrency::LockGuard g(spiLock);
        File dir = SD.open(dirName);
        if (!dir || !dir.isDirectory()) {
            if (dir)
                dir.close();
            return;
        }
        for (File f = dir.openNextFile(); f && numRouteList < MAX_ROUTE_LIST; f = dir.openNextFile()) {
            const char *name = f.name();
            if (!f.isDirectory() && name && name[0] != '.' && endsWithGpx(name))
                routeList[numRouteList++] = std::string(prefix) + name;
            f.close();
        }
        dir.close();
        std::sort(routeList + first, routeList + numRouteList);
        if (reverse)
            std::reverse(routeList + first, routeList + numRouteList);
    };
    {
        concurrency::LockGuard g(spiLock);
        if (!SD.exists(ROUTES_DIR))
            SD.mkdir(ROUTES_DIR);
    }
    readDir(ROUTES_DIR, "", false);
    readDir(RECORDINGS_DIR, "recordings/", true);
}

// ======================================================================
// GPX loading (in chunks, without blocking the radio or the screen)
// ======================================================================

void RouteModule::freeRoute()
{
    free(lat);
    free(lon);
    free(cumul);
    lat = lon = nullptr;
    cumul = nullptr;
    numPoints = 0;
    totalLength = 0;
    currentSeg = -1;
    routeDist = -1;
    done = 0;
    hasBearing = false;
    offSince = 0;
    alerted = false;
    arrived = false;
    freeMap();
}

void RouteModule::startLoad(const std::string &file)
{
    freeRoute();
    loadFile = file;
    loadError.clear();
    loadPos = 0;
    loadSize = 0;
    loadRteOnly = false;
    inTag = false;
    tagLen = 0;
    spacing = 5.0f;
    hasLast = false;
    const size_t slash = file.find_last_of('/');
    routeName = slash == std::string::npos ? file : file.substr(slash + 1);
    if (routeName.size() > 4)
        routeName.resize(routeName.size() - 4); // without ".gpx"

    lat = (int32_t *)malloc(MAX_POINTS * sizeof(int32_t));
    lon = (int32_t *)malloc(MAX_POINTS * sizeof(int32_t));
    if (!lat || !lon) {
        freeRoute();
        load = Load::Error;
        loadError = "no memory";
        return;
    }
    {
        concurrency::LockGuard g(spiLock);
        if (loadHandle)
            loadHandle.close();
        loadHandle = SD.open(file.c_str(), FILE_READ);
        if (!loadHandle) {
            freeRoute();
            load = Load::Error;
            loadError = "can't open";
            return;
        }
        loadSize = loadHandle.size();
    }
    load = Load::Reading;
    setIntervalFromNow(5);
}

void RouteModule::loadStep()
{
    char buf[READ_BLOCK];
    int got = 0;
    {
        concurrency::LockGuard g(spiLock);
        if (!loadHandle) {
            freeRoute();
            load = Load::Error;
            loadError = "SD read";
            return;
        }
        got = loadHandle.read((uint8_t *)buf, sizeof(buf));
    }
    if (got <= 0) {
        // End of file
        if (numPoints == 0 && !loadRteOnly) {
            // There were no <trkpt>: try the route points <rtept>
            loadRteOnly = true;
            loadPos = 0;
            {
                concurrency::LockGuard g(spiLock);
                loadHandle.seek(0);
            }
            inTag = false;
            tagLen = 0;
            hasLast = false;
            return;
        }
        finishLoad();
        return;
    }
    loadPos += got;
    for (int i = 0; i < got; i++) {
        const char c = buf[i];
        if (!inTag) {
            if (c == '<') {
                inTag = true;
                tagLen = 0;
            }
        } else if (c == '>') {
            tag[tagLen] = 0;
            processTag();
            inTag = false;
        } else if (tagLen < sizeof(tag) - 1) {
            tag[tagLen++] = c;
        }
    }
}

void RouteModule::processTag()
{
    const char *name = loadRteOnly ? "rtept" : "trkpt";
    const size_t n = strlen(name);
    if (strncmp(tag, name, n) != 0 || (tag[n] != ' ' && tag[n] != '\t' && tag[n] != '\n' && tag[n] != '\r'))
        return;
    double la, lo;
    if (!attribute(tag, "lat", la) || !attribute(tag, "lon", lo))
        return;
    if (la < -90 || la > 90 || lo < -180 || lo > 180)
        return;
    addPoint((int32_t)lround(la * 1e7), (int32_t)lround(lo * 1e7));
}

void RouteModule::addPoint(int32_t la, int32_t lo)
{
    lastLat = la;
    lastLon = lo;
    hasLast = true;
    if (numPoints > 0 && meters(lat[numPoints - 1], lon[numPoints - 1], la, lo) < spacing)
        return;
    if (numPoints == MAX_POINTS) {
        // Full: keep one point out of two and space the next ones further apart
        uint16_t j = 0;
        for (uint16_t i = 0; i < numPoints; i += 2) {
            lat[j] = lat[i];
            lon[j] = lon[i];
            j++;
        }
        numPoints = j;
        spacing *= 2;
        if (meters(lat[numPoints - 1], lon[numPoints - 1], la, lo) < spacing)
            return;
    }
    lat[numPoints] = la;
    lon[numPoints] = lo;
    numPoints++;
}

void RouteModule::finishLoad()
{
    {
        concurrency::LockGuard g(spiLock);
        loadHandle.close();
    }
    // The last point of the file always counts (it is the finish)
    if (hasLast && numPoints > 0 && (lat[numPoints - 1] != lastLat || lon[numPoints - 1] != lastLon)) {
        if (numPoints == MAX_POINTS)
            numPoints--;
        lat[numPoints] = lastLat;
        lon[numPoints] = lastLon;
        numPoints++;
    }
    if (numPoints < 2) {
        freeRoute();
        load = Load::Error;
        loadError = "GPX has no points";
        settings.route.clear();
        saveSettings();
        return;
    }
    // Shrink the memory to what is used
    int32_t *nla = (int32_t *)realloc(lat, numPoints * sizeof(int32_t));
    if (nla)
        lat = nla;
    int32_t *nlo = (int32_t *)realloc(lon, numPoints * sizeof(int32_t));
    if (nlo)
        lon = nlo;
    cumul = (uint32_t *)malloc(numPoints * sizeof(uint32_t));
    if (!cumul) {
        freeRoute();
        load = Load::Error;
        loadError = "no memory";
        return;
    }
    if (settings.reversed) {
        std::reverse(lat, lat + numPoints);
        std::reverse(lon, lon + numPoints);
    }
    cumul[0] = 0;
    for (uint16_t i = 1; i < numPoints; i++)
        cumul[i] = cumul[i - 1] + (uint32_t)lroundf(meters(lat[i - 1], lon[i - 1], lat[i], lon[i]));
    totalLength = cumul[numPoints - 1];
    load = Load::Ready;
    settings.route = loadFile;
    saveSettings();
    applyGps();

    char t[48];
    char d[16];
    formatDistance(d, sizeof(d), (float)totalLength);
    snprintf(t, sizeof(t), "Route loaded: %s", d);
    screen->showSimpleBanner(t, 2500);
    LOG_INFO("Route %s: %u points, %u m (spacing %.0f m)", loadFile.c_str(), numPoints, totalLength, spacing);
}

// ======================================================================
// Tracking
// ======================================================================

void RouteModule::update()
{
    const uint32_t now = millis();
    hasFix = gpsStatus && gpsStatus->getHasLock() && gpsStatus->getLastFixMillis() != 0 &&
             (now - gpsStatus->getLastFixMillis()) < FIX_MAX_AGE_MS;
    if (!hasFix || numPoints < 2) {
        routeDist = -1;
        hasBearing = false;
        return;
    }
    myLat = gpsStatus->getLatitude();
    myLon = gpsStatus->getLongitude();
    const Proj p(myLat, myLon);

    // Finds the closest segment in [from, to). If several are almost equally close (loop or out-and-back
    // routes, where start and finish meet), it keeps the first one.
    auto search = [&](int from, int to, int &bestSeg, float &bestT) {
        float best = 1e12f;
        float ax, ay, bx, by;
        p.xy(lat[from], lon[from], ax, ay);
        for (int i = from; i < to; i++) {
            p.xy(lat[i + 1], lon[i + 1], bx, by);
            float t;
            const float d = segmentDist(ax, ay, bx, by, t);
            if (d < best - std::max(10.0f, best * 0.2f) || (bestSeg < 0 && d < best)) {
                best = d;
                bestSeg = i;
                bestT = t;
            } else if (d < best && i - bestSeg <= 2) {
                // the same stretch of path: refine
                best = d;
                bestSeg = i;
                bestT = t;
            }
            ax = bx;
            ay = by;
        }
        return best;
    };

    const int lastSeg = numPoints - 2;
    int seg = -1;
    float t = 0;
    float d = 1e12f;
    // First near where you were (so that out-and-back routes do not jump to the way back)
    if (currentSeg >= 0) {
        const int from = std::max<int>(0, (int)currentSeg - 30);
        const int to = std::min<int>(lastSeg + 1, (int)currentSeg + 300);
        d = search(from, to, seg, t);
        if (d > std::max<float>(settings.alertMeters * 2.0f, 150.0f))
            d = 1e12f; // too far: search the whole route
    }
    if (d >= 1e12f)
        d = search(0, lastSeg + 1, seg, t);
    if (seg < 0)
        return;

    currentSeg = seg;
    routeDist = d;
    const uint32_t segLen = cumul[seg + 1] - cumul[seg];
    done = cumul[seg] + (uint32_t)lroundf(t * segLen);

    // Bearing towards a point some meters ahead on the route
    const uint32_t target = std::min<uint32_t>(totalLength, done + std::max<uint32_t>(30, (uint32_t)(d * 0.5f)));
    int k = seg + 1;
    while (k < numPoints - 1 && cumul[k] < target)
        k++;
    pathBearing = GeoCoord::bearing(myLat * 1e-7, myLon * 1e-7, lat[k] * 1e-7, lon[k] * 1e-7);
    hasBearing = true;

    // Arrival: close to the end
    const float toEnd = meters(myLat, myLon, lat[numPoints - 1], lon[numPoints - 1]);
    if (!arrived && toEnd < 30 && done + 100 >= totalLength) {
        arrived = true;
        alert("You reached the end", false);
    }
}

void RouteModule::checkOffRoute()
{
    if (!settings.alertOn || routeDist < 0 || arrived) {
        offSince = 0;
        return;
    }
    const uint32_t now = millis();
    if (routeDist > settings.alertMeters) {
        if (offSince == 0)
            offSince = now;
        const bool firstDue = !alerted && (now - offSince) >= settings.alertSeconds * 1000UL;
        const bool reminderDue = alerted && (now - lastAlert) >= REPEAT_ALERT_MS;
        if (firstDue || reminderDue) {
            char t[40];
            snprintf(t, sizeof(t), "Off route: %d m", (int)lroundf(routeDist));
            alert(t, true);
            alerted = true;
            lastAlert = now;
        }
    } else if (routeDist < settings.alertMeters * 0.8f) { // some margin so it does not flicker
        if (alerted)
            alert("Back on the route", false);
        offSince = 0;
        alerted = false;
    }
}

void RouteModule::alert(const char *text, bool strong)
{
    LOG_INFO("Route: %s", text);
    if (screen) {
        screen->onPress(); // wakes the screen up
        requestFocus();    // and switches to the route screen
        UIFrameEvent e;
        e.action = UIFrameEvent::Action::REGENERATE_FRAMESET;
        notifyObservers(&e);
        screen->showSimpleBanner(text, 6000);
    }
#ifdef HAS_I2S
    if (audioThread) {
        static const char strongTone[] = "off:d=8,o=6,b=200:a,p,a,p,a,p,a";
        static const char softTone[] = "ok:d=8,o=6,b=200:c,e,g";
        const char *tone = strong ? strongTone : softTone;
        audioThread->beginRttl(tone, strlen(tone));
        const uint32_t start = millis();
        while (audioThread->isPlaying() && millis() - start < 3000)
            delay(10);
        audioThread->stop();
    }
#endif
}

// ======================================================================
// Recording the real track
// ======================================================================

void RouteModule::recordPoint()
{
    if (!settings.record || !hasFix || !sdOk)
        return;
    const uint32_t now = millis();
    if (!recordFile.empty()) {
        const bool moved = meters(recLat, recLon, myLat, myLon) >= 10;
        if (!moved && now - recMillis < 60000)
            return;
        if (!moved)
            return; // standing still: do not fill the file with identical points
    }
    const uint32_t t = getValidTime(RTCQualityGPS);
    char line[160];
    if (t) {
        const time_t tt = t;
        struct tm g;
        gmtime_r(&tt, &g);
        snprintf(line, sizeof(line), "<trkpt lat=\"%.7f\" lon=\"%.7f\"><time>%04d-%02d-%02dT%02d:%02d:%02dZ</time></trkpt>\n",
                 myLat * 1e-7, myLon * 1e-7, g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec);
    } else {
        snprintf(line, sizeof(line), "<trkpt lat=\"%.7f\" lon=\"%.7f\"></trkpt>\n", myLat * 1e-7, myLon * 1e-7);
    }

    concurrency::LockGuard g(spiLock);
    if (recordFile.empty()) {
        if (!SD.exists(RECORDINGS_DIR)) {
            SD.mkdir(ROUTES_DIR);
            SD.mkdir(RECORDINGS_DIR);
        }
        char name[64];
        if (t) {
            const time_t tt = t;
            struct tm gt;
            gmtime_r(&tt, &gt);
            snprintf(name, sizeof(name), "%s/%04d%02d%02d-%02d%02d.gpx", RECORDINGS_DIR, gt.tm_year + 1900, gt.tm_mon + 1,
                     gt.tm_mday, gt.tm_hour, gt.tm_min);
        } else {
            snprintf(name, sizeof(name), "%s/rec-%lu.gpx", RECORDINGS_DIR, (unsigned long)(now / 1000));
        }
        // Do not overwrite an earlier recording from the same minute
        if (SD.exists(name)) {
            std::string base(name, strlen(name) - 4);
            for (int i = 2; i < 100; i++) {
                snprintf(name, sizeof(name), "%s-%d.gpx", base.c_str(), i);
                if (!SD.exists(name))
                    break;
            }
        }
        File f = SD.open(name, FILE_WRITE);
        if (!f)
            return;
        f.print(REC_HEADER);
        f.print(REC_FOOTER);
        f.close();
        recordFile = name;
    }
    // Write the point before the footer, so the file is always valid GPX
    File f = SD.open(recordFile.c_str(), "r+");
    if (!f)
        return;
    const size_t size = f.size();
    const size_t footer = sizeof(REC_FOOTER) - 1;
    f.seek(size >= footer ? size - footer : size);
    f.print(line);
    f.print(REC_FOOTER);
    f.close();
    recLat = myLat;
    recLon = myLon;
    recMillis = now;
}

// ======================================================================
// More frequent GPS while a route is loaded
// ======================================================================

void RouteModule::applyGps()
{
    const bool want = settings.fastGps && (load == Load::Ready || load == Load::Reading);
    if (want) {
        if (config.position.gps_update_interval == FAST_GPS_S)
            return;
        if (settings.originalGpsInterval == 0) {
            settings.originalGpsInterval = config.position.gps_update_interval ? config.position.gps_update_interval : 120;
            saveSettings();
        }
        config.position.gps_update_interval = FAST_GPS_S; // in memory only
        LOG_INFO("Route: GPS every %u s (was %lu s)", FAST_GPS_S, (unsigned long)settings.originalGpsInterval);
    } else if (settings.originalGpsInterval != 0) {
        config.position.gps_update_interval = settings.originalGpsInterval;
        settings.originalGpsInterval = 0;
        saveSettings();
    }
}

// ======================================================================
// Settings in internal flash
// ======================================================================

void RouteModule::loadSettings()
{
    concurrency::LockGuard g(spiLock);
    File f = FSCom.open(SETTINGS_FILE, FILE_O_READ);
    if (!f)
        return;
    char line[200];
    while (f.available()) {
        size_t n = f.readBytesUntil('\n', line, sizeof(line) - 1);
        line[n] = 0;
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        if (!strcmp(k, "alert"))
            settings.alertOn = atoi(v) != 0;
        else if (!strcmp(k, "meters"))
            settings.alertMeters = std::max(10, atoi(v));
        else if (!strcmp(k, "seconds"))
            settings.alertSeconds = std::max(0, atoi(v));
        else if (!strcmp(k, "zoom"))
            settings.zoom = std::min<int>(std::max(0, atoi(v)), NUM_SCALES - 1);
        else if (!strcmp(k, "record"))
            settings.record = atoi(v) != 0;
        else if (!strcmp(k, "reversed"))
            settings.reversed = atoi(v) != 0;
        else if (!strcmp(k, "fastgps"))
            settings.fastGps = atoi(v) != 0;
        else if (!strcmp(k, "map"))
            settings.showMap = atoi(v) != 0;
        else if (!strcmp(k, "gpsorig"))
            settings.originalGpsInterval = strtoul(v, nullptr, 10);
        else if (!strcmp(k, "route"))
            settings.route = v;
    }
    f.close();
}

void RouteModule::saveSettings()
{
    concurrency::LockGuard g(spiLock);
    FSCom.mkdir("/prefs");
    File f = FSCom.open(SETTINGS_FILE, FILE_O_WRITE);
    if (!f)
        return;
    f.printf("alert=%d\nmeters=%u\nseconds=%u\nzoom=%u\nrecord=%d\nreversed=%d\nfastgps=%d\nmap=%d\ngpsorig=%lu\nroute=%s\n",
             settings.alertOn, settings.alertMeters, settings.alertSeconds, settings.zoom, settings.record, settings.reversed,
             settings.fastGps, settings.showMap, (unsigned long)settings.originalGpsInterval, settings.route.c_str());
    f.close();
}

// ======================================================================
// Background map
// ======================================================================
//
// Tiles: /maps/lines/{z}/{x}/{y}.bin, Web Mercator, 256 x 256 pixels, 1 bit per pixel (32 bytes per row,
// most significant bit = leftmost pixel), 8192 bytes. A missing file means an empty tile. They are made on a
// computer by tools/trails/make_maps.py, so nothing has to be decoded here.
//
// The visible map plus a margin is copied from the tiles into mapBuf (about 2.6 KB) every PERIOD_MS, and only
// when you have moved more than half the margin or the scale changed. drawFrame copies mapBuf to the screen,
// shifted by the movement since the last render, so the SD card is not read on every frame.

void RouteModule::freeMap()
{
    free(mapBuf);
    mapBuf = nullptr;
    mapBufSide = 0;
    mapZoom = 0;
}

void RouteModule::renderMap()
{
    if (!settings.showMap || !mapsAvailable || load != Load::Ready || numPoints < 2)
        return;
    const uint8_t z = MAX_TILE_ZOOM - settings.zoom;
    const int16_t side = mapSide ? mapSide : DEFAULT_MAP_SIDE;
    const int16_t B = side + 2 * MAP_MARGIN;
    double gx, gy;
    mercator(hasFix ? myLat : lat[0], hasFix ? myLon : lon[0], z, gx, gy);
    const int32_t ox = (int32_t)floor(gx) - B / 2;
    const int32_t oy = (int32_t)floor(gy) - B / 2;
    if (mapBuf && mapZoom == z && mapBufSide == B && abs(ox - mapOx) < MAP_MARGIN / 2 && abs(oy - mapOy) < MAP_MARGIN / 2)
        return; // what we have still covers the screen
    const int16_t stride = (B + 7) / 8;
    if (!mapBuf || mapBufSide != B) {
        freeMap();
        mapBuf = (uint8_t *)malloc(stride * B);
        if (!mapBuf) {
            LOG_WARN("Route: no memory for the background map");
            return;
        }
        mapBufSide = B;
    }
    memset(mapBuf, 0, stride * B);

    char path[48];
    uint8_t row[TILE_ROW_BYTES];
    for (int32_t ty = oy / TILE; ty <= (oy + B - 1) / TILE; ty++) {
        for (int32_t tx = ox / TILE; tx <= (ox + B - 1) / TILE; tx++) {
            snprintf(path, sizeof(path), "%s/%u/%ld/%ld.bin", MAPS_DIR, z, (long)tx, (long)ty);
            const int32_t r0 = std::max<int32_t>(oy, ty * TILE), r1 = std::min<int32_t>(oy + B - 1, ty * TILE + TILE - 1);
            const int32_t c0 = std::max<int32_t>(ox, tx * TILE), c1 = std::min<int32_t>(ox + B - 1, tx * TILE + TILE - 1);
            concurrency::LockGuard g(spiLock);
            File f = SD.open(path, FILE_READ);
            if (!f)
                continue; // empty tile
            if (f.size() == (size_t)TILE * TILE_ROW_BYTES && f.seek((r0 - ty * TILE) * TILE_ROW_BYTES)) {
                for (int32_t r = r0; r <= r1; r++) {
                    if (f.read(row, TILE_ROW_BYTES) != TILE_ROW_BYTES)
                        break;
                    uint8_t *dst = mapBuf + (r - oy) * stride;
                    for (int32_t c = c0; c <= c1; c++) {
                        const int32_t px = c - tx * TILE;
                        if (row[px >> 3] & (0x80 >> (px & 7))) {
                            const int32_t bx = c - ox;
                            dst[bx >> 3] |= 0x80 >> (bx & 7);
                        }
                    }
                }
            }
            f.close();
        }
    }
    mapZoom = z;
    mapOx = ox;
    mapOy = oy;
}

// ======================================================================
// Screen
// ======================================================================

void RouteModule::drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    (void)state;
    display->clear();
    display->setFont(FONT_SMALL);
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    // With a route, the title is its name (trimmed); otherwise "Route"
    std::string title = (load == Load::Ready || load == Load::Reading) && !routeName.empty() ? routeName : "Route";
    while (title.size() > 3 && display->getStringWidth(title.c_str()) > display->getWidth() / 2)
        title.pop_back();
    graphics::drawCommonHeader(display, x, y, title.c_str());
    const int *pos = graphics::getTextPositions(display);
    const int16_t top = y + pos[1];
    const int16_t W = display->getWidth();
    const int16_t H = display->getHeight();
    // Same line spacing as the other screens (with the big font of the TFT screen,
    // 5 lines fit below the header)
    const int16_t lineHeight = std::max<int16_t>(pos[2] - pos[1], FONT_HEIGHT_SMALL - 5);
    const int16_t bottom = y + H;
    char t[48], d1[16], d2[16];

    // ---- No route / loading / error ----
    if (load != Load::Ready) {
        int16_t ly = top;
        auto line = [&](const char *txt) {
            if (ly + lineHeight <= bottom + 2)
                display->drawString(x, ly, txt);
            ly += lineHeight;
        };
        if (!sdOk) {
            line("No SD card");
            line("Insert SD and reboot");
        } else if (load == Load::Reading) {
            line("Loading route...");
            const uint8_t pct = loadSize ? (uint8_t)std::min<uint32_t>(100, (uint64_t)loadPos * 100 / loadSize) : 0;
            display->drawProgressBar(x, ly + 2, W - 4, 10, pct);
        } else {
            if (load == Load::Error)
                line(("Error: " + loadError).c_str());
            line("No route loaded");
            line("Enter: choose route");
            line("(SD, routes folder)");
        }
        return;
    }

    // ---- Map (north up) ----
    const int16_t side = std::min<int16_t>(H - top - 1, W / 2);
    if (side != mapSide) {
        mapSide = side; // the map buffer depends on it
        setIntervalFromNow(20);
    }
    const int16_t mx = x, my = top;
    const int16_t cx = mx + side / 2, cy = my + side / 2;
    display->drawRect(mx, my, side, side);

    const bool centered = hasFix;
    // Without a fix: center on the start of the route
    const int32_t cLat = centered ? myLat : lat[0];
    const int32_t cLon = centered ? myLon : lon[0];
    const uint8_t tileZoom = MAX_TILE_ZOOM - settings.zoom;
    const float mpp = metersPerPixel(tileZoom, cLat);
    const float scale = 1.0f / mpp; // pixels per meter
    const Proj p(cLat, cLon);

    // Background map (under everything else), shifted by the movement since it was rendered
    const bool withMap = settings.showMap && mapBuf && mapZoom == tileZoom;
    if (withMap) {
        double gx, gy;
        mercator(cLat, cLon, tileZoom, gx, gy);
        const int32_t dx = (int32_t)floor(gx) - side / 2 - mapOx;
        const int32_t dy = (int32_t)floor(gy) - side / 2 - mapOy;
        const int16_t stride = (mapBufSide + 7) / 8;
        for (int16_t j = 1; j < side - 1; j++) {
            const int32_t by = j + dy;
            if (by < 0 || by >= mapBufSide)
                continue;
            const uint8_t *src = mapBuf + by * stride;
            for (int16_t i = 1; i < side - 1; i++) {
                const int32_t bx = i + dx;
                if (bx >= 0 && bx < mapBufSide && (src[bx >> 3] & (0x80 >> (bx & 7))))
                    display->setPixel(mx + i, my + j);
            }
        }
    }
    float px0 = 0, py0 = 0;
    for (uint16_t i = 0; i < numPoints; i++) {
        float ex, ey;
        p.xy(lat[i], lon[i], ex, ey);
        const float px1 = cx + ex * scale, py1 = cy - ey * scale;
        if (i > 0) {
            float a = px0, b = py0, c = px1, e = py1;
            if (clipLine(a, b, c, e, mx + 1, my + 1, mx + side - 3, my + side - 3)) {
                display->drawLine((int16_t)a, (int16_t)b, (int16_t)c, (int16_t)e);
                if (withMap) { // thicker route, so it stands out from the streets
                    display->drawLine((int16_t)a + 1, (int16_t)b, (int16_t)c + 1, (int16_t)e);
                    display->drawLine((int16_t)a, (int16_t)b + 1, (int16_t)c, (int16_t)e + 1);
                }
            }
        }
        px0 = px1;
        py0 = py1;
    }
    // Start (square) and finish (circle)
    auto mark = [&](int32_t la, int32_t lo, bool finish) {
        float ex, ey;
        p.xy(la, lo, ex, ey);
        const int16_t qx = cx + ex * scale, qy = cy - ey * scale;
        if (qx > mx + 2 && qx < mx + side - 3 && qy > my + 2 && qy < my + side - 3) {
            if (finish)
                display->drawCircle(qx, qy, 3);
            else
                display->drawRect(qx - 2, qy - 2, 5, 5);
        }
    };
    mark(lat[0], lon[0], false);
    mark(lat[numPoints - 1], lon[numPoints - 1], true);

    // Me: triangle pointing where I am heading (if known), otherwise a dot
    if (hasFix) {
        float heading;
        if (graphics::CompassRenderer::getHeadingRadians(myLat * 1e-7, myLon * 1e-7, heading)) {
            const float s = sinf(heading), c = cosf(heading);
            const int16_t ax = cx + 6 * s, ay = cy - 6 * c;
            const int16_t bx = cx + 4 * sinf(heading + 2.5f), by = cy - 4 * cosf(heading + 2.5f);
            const int16_t ex = cx + 4 * sinf(heading - 2.5f), ey = cy - 4 * cosf(heading - 2.5f);
            display->fillTriangle(ax, ay, bx, by, ex, ey);
        } else {
            display->fillCircle(cx, cy, 3);
        }
    }
    display->drawString(mx + 2, my + side - FONT_HEIGHT_SMALL, "N");

    // ---- Data on the right (5 lines at most) ----
    const int16_t tx = mx + side + 4;
    int16_t ly = top;
    auto line = [&](const char *txt) {
        if (ly + lineHeight <= bottom + 2)
            display->drawString(tx, ly, txt);
        ly += lineHeight;
    };
    // Short distances so they fit in the column: "450 m" or "2.3 km"
    auto shortDist = [](char *buf, size_t n, float m) {
        if (lroundf(m) < 1000)
            snprintf(buf, n, "%d m", (int)lroundf(m));
        else
            snprintf(buf, n, "%.1f km", m / 1000.0f);
    };

    if (!hasFix) {
        const uint32_t sats = gpsStatus ? gpsStatus->getNumSatellites() : 0;
        if (config.position.gps_mode != meshtastic_Config_PositionConfig_GpsMode_ENABLED)
            line("GPS off");
        else {
            snprintf(t, sizeof(t), "No GPS (%lu)", (unsigned long)sats);
            line(t);
        }
        shortDist(d1, sizeof(d1), (float)totalLength);
        snprintf(t, sizeof(t), "Total %s", d1);
        line(t);
    } else {
        const bool off = routeDist > settings.alertMeters;
        shortDist(d1, sizeof(d1), routeDist);
        snprintf(t, sizeof(t), off ? "OFF %s" : "Gap %s", d1);
        if (off) {
            const int16_t w = display->getStringWidth(t);
            display->fillRect(tx - 1, ly + 1, w + 2, lineHeight);
            display->setColor(BLACK);
            display->drawString(tx, ly, t);
            display->setColor(WHITE);
        } else {
            display->drawString(tx, ly, t);
        }
        // Arrow towards the path (relative to your heading if known), at the right edge
        if (hasBearing) {
            float heading;
            float rel = pathBearing;
            if (graphics::CompassRenderer::getHeadingRadians(myLat * 1e-7, myLon * 1e-7, heading))
                rel = graphics::CompassRenderer::adjustBearingForCompassMode(pathBearing, heading);
            graphics::NodeListRenderer::drawRelativeCompassArrow(display, x + W - 8, ly + lineHeight / 2,
                                                                 graphics::CompassRenderer::radiansToDegrees360(rel));
        }
        ly += lineHeight;

        if (totalLength >= 1000)
            snprintf(t, sizeof(t), "%.1f/%.1f km", done / 1000.0f, totalLength / 1000.0f);
        else
            snprintf(t, sizeof(t), "%u/%u m", (unsigned)done, (unsigned)totalLength);
        line(t);
        shortDist(d1, sizeof(d1), (float)(totalLength > done ? totalLength - done : 0));
        snprintf(t, sizeof(t), arrived ? "Arrived!" : "Left %s", d1);
        line(t);
    }

    if (settings.alertOn)
        snprintf(t, sizeof(t), "Alert %um %us", settings.alertMeters, settings.alertSeconds);
    else
        snprintf(t, sizeof(t), "Alert OFF");
    line(t);

    shortDist(d2, sizeof(d2), (side / 2.0f) * mpp);
    snprintf(t, sizeof(t), "Map %s%s", d2, (settings.record && !recordFile.empty()) ? " REC" : "");
    line(t);
}
#endif
