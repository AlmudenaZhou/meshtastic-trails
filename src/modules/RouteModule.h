#pragma once
/**
 * RouteModule: follow a GPX route stored on the microSD card.
 *
 * - Reads the GPX files in the routes folder of the SD card (<trkpt> points, or <rtept> if there is no track).
 * - "Route" screen: map with the route line around your position (north up), distance to the route,
 *   distance done / total, distance left and an arrow towards the path.
 * - Off-route alert (beep, banner and screen wake-up) when you are more than N meters away for more than
 *   S seconds. It can be turned on/off and tuned from the device itself.
 * - Records the real track to the routes/recordings folder of the SD card.
 * - Optional background map (streets and paths) from 1-bit tiles in /maps/lines on the SD card,
 *   prepared on a computer with tools/trails/make_maps.py.
 * - Settings are stored in internal flash (/prefs/route.txt), not on the SD card.
 */
#include "configuration.h"

#if HAS_SCREEN && defined(HAS_ROUTE) && defined(HAS_SDCARD)

#include "Observer.h"
#include "concurrency/OSThread.h"
#include "mesh/MeshModule.h"
#include <SD.h>
#include <string>

class RouteModule : public MeshModule, public concurrency::OSThread, public Observable<const UIFrameEvent *>
{
  public:
    RouteModule();

    // Called from Screen when the visible frame is the route screen
    void openMenu();
    void zoomIn();
    void zoomOut();

    bool wantPacket(const meshtastic_MeshPacket *p) override { return false; }

  protected:
    int32_t runOnce() override;
    Observable<const UIFrameEvent *> *getUIFrameObservable() override { return this; }
    bool wantUIFrame() override { return true; }
    void drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y) override;

  public:
    // ---- Settings (persistent) ----
    struct Settings {
        bool alertOn = true;
        uint16_t alertMeters = 50;
        uint16_t alertSeconds = 30;
        uint8_t zoom = 2;
        bool record = true;
        bool reversed = false;
        bool fastGps = true;
        bool showMap = true;
        uint32_t originalGpsInterval = 0; // 0 = we have not changed it
        std::string route;                // loaded route (to reload it after a reboot)
    } settings;

    // For the menus (banner callbacks cannot capture variables)
    enum class Menu : uint8_t { None, Main, Choose, Meters, Seconds, Zoom };
    void requestMenu(Menu m);
    void toggleAlert();
    void toggleRecord();
    void toggleFastGps();
    void toggleMap();
    void reverseDirection();
    void removeRoute();
    void setMeters(uint32_t m);
    void setSeconds(uint32_t s);
    void setZoom(uint8_t z);
    void chooseRoute(int index);

    static constexpr int MAX_ROUTE_LIST = 15;
    std::string routeList[MAX_ROUTE_LIST];
    int numRouteList = 0;

  private:
    // ---- Route in memory ----
    static constexpr uint16_t MAX_POINTS = 2000;
    int32_t *lat = nullptr; // 1e-7 degrees
    int32_t *lon = nullptr;
    uint32_t *cumul = nullptr; // cumulative meters from the start
    uint16_t numPoints = 0;
    uint32_t totalLength = 0;
    std::string routeName;

    // ---- Incremental GPX loading ----
    enum class Load : uint8_t { None, Reading, Ready, Error };
    Load load = Load::None;
    std::string loadFile;
    File loadHandle; // open while reading
    std::string loadError;
    uint32_t loadPos = 0, loadSize = 0;
    bool loadRteOnly = false; // second pass: <rtept>
    bool inTag = false;
    char tag[200];
    uint16_t tagLen = 0;
    float spacing = 5.0f;
    int32_t lastLat = 0, lastLon = 0; // last point read (even if not stored)
    bool hasLast = false;
    void startLoad(const std::string &file);
    void loadStep();
    void processTag();
    void addPoint(int32_t la, int32_t lo);
    void finishLoad();
    void freeRoute();

    // ---- Tracking state ----
    bool hasFix = false;
    int32_t myLat = 0, myLon = 0;
    float routeDist = -1; // meters to the route
    uint32_t done = 0;    // meters walked along the route
    int32_t currentSeg = -1;
    float pathBearing = 0; // radians, towards a point some meters ahead on the route
    bool hasBearing = false;
    uint32_t offSince = 0; // millis since you went off the route
    bool alerted = false;
    uint32_t lastAlert = 0;
    bool arrived = false;
    void update();
    void checkOffRoute();
    void alert(const char *text, bool strong);

    // ---- Track recording ----
    std::string recordFile;
    int32_t recLat = 0, recLon = 0;
    uint32_t recMillis = 0;
    void recordPoint();

    // ---- Background map ----
    bool mapsAvailable = false; // the SD card has /maps/lines
    uint8_t *mapBuf = nullptr;  // 1-bit map around the last center, mapBufSide x mapBufSide pixels
    int16_t mapBufSide = 0;
    int16_t mapSide = 0; // size of the map square on screen (set by drawFrame)
    uint8_t mapZoom = 0; // tile zoom of mapBuf (0 = nothing rendered)
    int32_t mapOx = 0, mapOy = 0; // global pixel of mapBuf's top-left corner
    void renderMap();
    void freeMap();

    // ---- Fast GPS while a route is loaded ----
    void applyGps();

    // ---- Settings ----
    void loadSettings();
    void saveSettings();
    void listRoutes();

    Menu pendingMenu = Menu::None;
    bool sdOk = false;
    bool started = false;
};

extern RouteModule *routeModule;

#endif
