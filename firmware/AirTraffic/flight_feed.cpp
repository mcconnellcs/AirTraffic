#include "flight_feed.h"

#include <WiFi.h>
#include <ctype.h>
#include <esp_heap_caps.h>
#include <string.h>
#include <time.h>

#include <mutex>

#include "demo_flights.h"
#include "net_client.h"
#include "parsers.h"
#include "route_check.h"

namespace feed {

namespace {

// ---- Websites we use (all free, no account or key needed) --------------------
constexpr const char* kPrimaryUrl = "https://api.adsb.lol/v2/point/%.4f/%.4f/%d";
constexpr const char* kFallbackUrl = "https://opendata.adsb.fi/api/v3/lat/%.4f/lon/%.4f/dist/%d";
// Routes: one small file per flight number, in folders by its first two letters.
constexpr const char* kRouteUrl = "https://vrs-standing-data.adsb.lol/routes/%.2s/%s.json";
constexpr const char* kBackupRouteUrl = "https://api.adsbdb.com/v0/callsign/%s";
constexpr const char* kAirlineUrl = "https://api.adsbdb.com/v0/airline/%s";
constexpr const char* kAircraftUrl = "https://api.adsbdb.com/v0/aircraft/%s";
constexpr const char* kLocateUrl =
    "https://ipwho.is/?fields=success,city,latitude,longitude,timezone";

constexpr uint32_t kRetryLocateMs = 15000;
constexpr uint32_t kBreatherMs = 20;        // pause between downloads (see feedTask)
constexpr uint32_t kPrefetchGapMs = 1200;   // be polite: at most ~1 route lookup per second
constexpr size_t kCacheSize = 48;
constexpr size_t kPrefetchCount = 12;       // look up routes for the 12 nearest planes
constexpr size_t kMaxPhotoBytes = 80 * 1024;
// Airline logos, by ICAO code, from the esp32flight project's collection.
constexpr const char* kLogoUrl = "https://raw.githubusercontent.com/theqkash/esp32flight-logos/main/logos/%s.png";
constexpr size_t kMaxLogoBytes = 40 * 1024;
constexpr size_t kLogoCacheSize = 12;
constexpr int kMaxQueryRadiusNm = 250;

struct CacheEntry {
  char hex[8];
  char callsign[10];  // the flight number the saved route belongs to
  Details details;
  uint32_t usedMs;
};

struct Request {
  char hex[8];
  char callsign[10];
};

std::mutex dataLock;   // protects everything in this block
AppSettings settings{};
bool settingsChanged = false;
FeedStatus currentStatus{};
Snapshot snapshot{};
std::vector<CacheEntry> cache;
std::vector<Request> prefetch;
Request focus{};
bool haveFocus = false;
bool demoMode = false;
uint32_t demoStartMs = 0;

struct LogoEntry {
  char icao[4];
  uint8_t* png;     // nullptr = this airline has no logo (remembered so we don't ask again)
  size_t length;
  uint32_t usedMs;
};

std::mutex logoLock;   // protects the logo cache
std::vector<LogoEntry> logos;

std::mutex photoLock;  // protects the photo
char photoHex[8] = "";
uint8_t* photo = nullptr;
size_t photoLength = 0;

template <size_t N>
void copyText(char (&dest)[N], const char* src) {
  strncpy(dest, src ? src : "", N - 1);
  dest[N - 1] = '\0';
}

}  // namespace

const char* stateName(FeedState state) {
  switch (state) {
    case FeedState::WaitingForWifi: return "waiting for Wi-Fi";
    case FeedState::Locating: return "locating";
    case FeedState::Loading: return "loading";
    case FeedState::Live: return "live";
    case FeedState::Error: return "error";
  }
  return "?";
}

namespace {

void setState(FeedState state, const char* error = "") {
  std::lock_guard<std::mutex> guard(dataLock);
  if (state != currentStatus.state || strcmp(error, currentStatus.lastError) != 0) {
    Serial.printf("[feed] %s%s%s\n", stateName(state), error[0] ? ": " : "", error);
  }
  currentStatus.state = state;
  currentStatus.lastError = error;
}

CacheEntry* findEntry(const char* hex) {  // caller must hold dataLock
  for (CacheEntry& e : cache) {
    if (strcmp(e.hex, hex) == 0) return &e;
  }
  return nullptr;
}

CacheEntry& entryFor(const char* hex) {  // caller must hold dataLock
  if (CacheEntry* e = findEntry(hex)) return *e;
  if (cache.size() >= kCacheSize) {  // forget the one we used longest ago
    size_t oldest = 0;
    for (size_t i = 1; i < cache.size(); i++) {
      if (cache[i].usedMs < cache[oldest].usedMs) oldest = i;
    }
    cache.erase(cache.begin() + oldest);
  }
  CacheEntry e{};
  copyText(e.hex, hex);
  e.usedMs = millis();
  cache.push_back(e);
  return cache.back();
}

// ---- Where are we? ----------------------------------------------------------

bool locate(const AppSettings& s) {
  setState(FeedState::Locating);
  if (isDemo()) {
    std::lock_guard<std::mutex> guard(dataLock);
    currentStatus.haveLocation = true;
    currentStatus.home = demo::kHome;
    copyText(currentStatus.city, demo::kCity);
    return true;
  }
  JsonDocument doc(net::psramAllocator());
  Geolocation where{};
  if (net::getJson(kLocateUrl, doc) == net::Result::Ok) where = parsers::parseGeolocation(doc);

  if (!where.valid && s.autoLocation) {
    Serial.printf("[feed] location lookup failed (Wi-Fi %s)\n", WiFi.status() == WL_CONNECTED ? "connected" : "NOT connected");
    setState(FeedState::Error, "can't find location");
    return false;
  }
  // Set the clock from the internet (NTP) using our time zone offset.
  configTime(where.valid ? where.utcOffsetSec : 0, 0, "pool.ntp.org", "time.google.com");

  std::lock_guard<std::mutex> guard(dataLock);
  currentStatus.haveLocation = true;
  if (s.autoLocation) {
    currentStatus.home = where.pos;
    copyText(currentStatus.city, where.city);
  } else {
    currentStatus.home = s.home;
    snprintf(currentStatus.city, sizeof(currentStatus.city), "%.2f, %.2f", s.home.lat, s.home.lon);
  }
  Serial.printf("[feed] home %.4f, %.4f (%s)\n", currentStatus.home.lat, currentStatus.home.lon,
                currentStatus.city);
  return true;
}

// ---- Flights ----------------------------------------------------------------

void queuePrefetch(const std::vector<Flight>& flights) {  // caller must hold dataLock
  prefetch.clear();
  for (size_t i = 0; i < flights.size() && prefetch.size() < kPrefetchCount; i++) {
    const CacheEntry* e = findEntry(flights[i].hex);
    if (e != nullptr && e->details.routeDone) continue;
    Request r{};
    copyText(r.hex, flights[i].hex);
    copyText(r.callsign, flights[i].callsign);
    prefetch.push_back(r);
  }
}

// Tests the saved route against where the plane is now, and shows the leg it is
// flying. Demo planes and their routes are made up, so there is nothing to test.
void checkRoute(CacheEntry& e, const Flight& f) {  // caller must hold dataLock
  if (demoMode) return;
  RouteInfo& route = e.details.route;
  const int leg = route_check::findLeg(route, f);
  e.details.routeFits = leg != route_check::kNoLeg;
  if (!e.details.routeFits) return;
  route.origin = route.stops[leg];
  route.dest = route.stops[leg + 1];
}

// After each download: forget routes from a plane's previous flight, and
// re-test the rest against the new positions.
void refreshRoutes(const std::vector<Flight>& flights) {  // caller must hold dataLock
  for (const Flight& f : flights) {
    if (haveFocus && strcmp(focus.hex, f.hex) == 0 &&
        route_check::needsNewLookup(focus.callsign, f.callsign)) {
      copyText(focus.callsign, f.callsign);
    }
    CacheEntry* e = findEntry(f.hex);
    if (e == nullptr || !e->details.routeDone) continue;
    if (route_check::needsNewLookup(e->callsign, f.callsign)) {
      e->details.route = RouteInfo{};
      e->details.airlineDone = false;
      e->details.routeDone = false;  // looked up again by the focus or prefetch work
      continue;
    }
    checkRoute(*e, f);
  }
}

// Pretend planes for demo mode, trimmed to the radar range like real ones.
parsers::AircraftResult demoSnapshot(geo::LatLon home, uint16_t rangeNm) {
  uint32_t elapsed;
  {
    std::lock_guard<std::mutex> guard(dataLock);
    elapsed = millis() - demoStartMs;
  }
  parsers::AircraftResult result{true, demo::flights(home, elapsed), 0};
  std::vector<Flight> inRange;
  for (const Flight& f : result.flights) {
    if (f.distNm <= rangeNm * 1.15f) inRange.push_back(f);
  }
  result.totalInRange = inRange.size();
  result.flights = std::move(inRange);
  return result;
}

// Downloads and parses nearby planes. Returns false (and sets the error) on failure.
bool downloadSnapshot(geo::LatLon home, uint16_t rangeNm, parsers::AircraftResult* parsed,
                      const char** source) {
  static const JsonDocument filter = parsers::aircraftFilter();
  int radius = static_cast<int>(rangeNm * 1.2f) + 5;
  if (radius > kMaxQueryRadiusNm) radius = kMaxQueryRadiusNm;

  char url[128];
  *source = "adsb.lol";
  JsonDocument doc(net::psramAllocator());
  snprintf(url, sizeof(url), kPrimaryUrl, home.lat, home.lon, radius);
  net::Result result = net::getJson(url, doc, &filter);
  if (result != net::Result::Ok) {
    *source = "adsb.fi";
    doc.clear();
    snprintf(url, sizeof(url), kFallbackUrl, home.lat, home.lon, radius);
    result = net::getJson(url, doc, &filter);
  }
  if (result != net::Result::Ok) {
    setState(FeedState::Error, net::describe(result));
    return false;
  }
  *parsed = parsers::parseAircraft(doc, home, rangeNm * 1.15, kMaxFlights);
  if (!parsed->ok) {
    setState(FeedState::Error, "unexpected reply");
    return false;
  }
  return true;
}

void fetchFlights(geo::LatLon home, uint16_t rangeNm) {
  parsers::AircraftResult parsed;
  const char* source = "demo";
  if (isDemo()) {
    parsed = demoSnapshot(home, rangeNm);
  } else if (!downloadSnapshot(home, rangeNm, &parsed, &source)) {
    return;
  }

  std::lock_guard<std::mutex> guard(dataLock);
  snapshot.sequence++;
  snapshot.receivedMs = millis();
  snapshot.flights = std::move(parsed.flights);
  currentStatus.state = FeedState::Live;
  currentStatus.lastError = "";
  currentStatus.source = source;
  currentStatus.lastUpdateMs = snapshot.receivedMs;
  currentStatus.totalInRange = parsed.totalInRange;
  refreshRoutes(snapshot.flights);  // before queueing, so changed flights are queued
  queuePrefetch(snapshot.flights);
}

// ---- Details (route, aircraft, photo) -----------------------------------------

// Text from the internet is only allowed into a URL if it is plain letters,
// digits or dashes. Anything else (a "/", "?", "%"...) could change the request.
bool safeForUrl(const char* text) {
  if (text == nullptr || *text == '\0') return false;
  for (const char* p = text; *p; p++) {
    if (!isalnum(static_cast<unsigned char>(*p)) && *p != '-') return false;
  }
  return true;
}

// We only fetch photos from the site adsbdb points at, over HTTPS.
bool safePhotoUrl(const char* url) {
  return strncmp(url, "https://airport-data.com/", 25) == 0 ||
         strncmp(url, "https://image.airport-data.com/", 31) == 0;
}

// Copies the latest report for one plane. Returns false if it has left.
bool findFlight(const char* hex, Flight* out) {
  std::lock_guard<std::mutex> guard(dataLock);
  for (const Flight& f : snapshot.flights) {
    if (strcmp(f.hex, hex) != 0) continue;
    *out = f;
    return true;
  }
  return false;
}

// Asks adsb.lol first. If it has no route, or one that can't be right, we get a
// second opinion from adsbdb.
RouteInfo lookUpRoute(const Request& r) {
  Flight flight{};
  const bool haveFlight = findFlight(r.hex, &flight);
  auto believable = [&](const RouteInfo& route) {
    return route.valid && (!haveFlight || route_check::findLeg(route, flight) != route_check::kNoLeg);
  };

  char url[96];
  RouteInfo first{};
  snprintf(url, sizeof(url), kRouteUrl, r.callsign, r.callsign);
  JsonDocument doc(net::psramAllocator());
  if (net::getJson(url, doc) == net::Result::Ok) first = parsers::parseRouteFile(doc);
  if (believable(first)) return first;

  RouteInfo backup{};
  snprintf(url, sizeof(url), kBackupRouteUrl, r.callsign);
  doc.clear();
  if (net::getJson(url, doc) == net::Result::Ok) backup = parsers::parseRoute(doc);
  if (believable(backup) || !first.valid) return backup;
  return first;  // neither fits: the screens will say "Route unknown"
}

void fetchRoute(const Request& r) {
  RouteInfo route{};
  if (isDemo()) {
    route = demo::route(r.callsign);
  } else if (route_check::looksLikeFlightNumber(r.callsign) && safeForUrl(r.callsign)) {
    route = lookUpRoute(r);
  }
  std::lock_guard<std::mutex> guard(dataLock);
  CacheEntry& e = entryFor(r.hex);
  copyText(e.callsign, r.callsign);
  e.details.route = route;
  e.details.routeDone = true;
  e.details.routeFits = true;  // until tested against a position
  e.details.airlineDone = false;
  e.usedMs = millis();
  if (!route.valid) return;
  for (const Flight& f : snapshot.flights) {
    if (strcmp(f.hex, r.hex) == 0) checkRoute(e, f);
  }
  if (!e.details.routeFits) {
    Serial.printf("[feed] %s: no published route matches its position, hiding it\n", r.callsign);
  }
}

// adsb.lol gives the airline's code ("DAL") but not its name, so ask adsbdb.
void fetchAirlineName(const Request& r, const char* airlineIcao) {
  char name[sizeof(RouteInfo::airline)] = "";
  if (safeForUrl(airlineIcao)) {
    char url[96];
    snprintf(url, sizeof(url), kAirlineUrl, airlineIcao);
    JsonDocument doc(net::psramAllocator());
    if (net::getJson(url, doc) == net::Result::Ok) parsers::parseAirlineName(doc, name, sizeof(name));
  }
  std::lock_guard<std::mutex> guard(dataLock);
  CacheEntry& e = entryFor(r.hex);
  copyText(e.details.route.airline, name);
  e.details.airlineDone = true;
}

void fetchAircraft(const Request& r) {
  AircraftInfo info{};
  if (isDemo()) {
    info = demo::aircraft(r.callsign);
  } else if (r.hex[0] != '~' && safeForUrl(r.hex)) {  // '~' = non-ICAO target: no database entry
    char url[96];
    snprintf(url, sizeof(url), kAircraftUrl, r.hex);
    JsonDocument doc(net::psramAllocator());
    if (net::getJson(url, doc) == net::Result::Ok) info = parsers::parseAircraftInfo(doc);
  }
  std::lock_guard<std::mutex> guard(dataLock);
  CacheEntry& e = entryFor(r.hex);
  e.details.aircraft = info;
  e.details.aircraftDone = true;
}

void fetchPhoto(const Request& r, const char* url) {
  uint8_t* data = nullptr;
  size_t length = 0;
  net::getBytes(url, &data, &length, kMaxPhotoBytes);  // data stays null on failure
  std::lock_guard<std::mutex> guard(photoLock);
  if (photo != nullptr) heap_caps_free(photo);
  photo = data;
  photoLength = length;
  copyText(photoHex, r.hex);
}

LogoEntry* findLogo(const char* icao) {  // caller must hold logoLock
  for (LogoEntry& e : logos) {
    if (strcmp(e.icao, icao) == 0) return &e;
  }
  return nullptr;
}

bool logoKnown(const char* icao) {
  std::lock_guard<std::mutex> guard(logoLock);
  return findLogo(icao) != nullptr;
}

void fetchLogo(const char* icao) {
  char url[128];
  snprintf(url, sizeof(url), kLogoUrl, icao);
  uint8_t* data = nullptr;
  size_t length = 0;
  net::getBytes(url, &data, &length, kMaxLogoBytes);  // stays null if there is no logo

  std::lock_guard<std::mutex> guard(logoLock);
  if (logos.size() >= kLogoCacheSize) {  // forget the one used longest ago
    size_t oldest = 0;
    for (size_t i = 1; i < logos.size(); i++) {
      if (logos[i].usedMs < logos[oldest].usedMs) oldest = i;
    }
    heap_caps_free(logos[oldest].png);
    logos.erase(logos.begin() + oldest);
  }
  LogoEntry e{};
  copyText(e.icao, icao);
  e.png = data;
  e.length = length;
  e.usedMs = millis();
  logos.push_back(e);
}

// Does one piece of detail work for the focused plane. Returns true if it did.
bool workOnFocus() {
  Request r{};
  Details d{};
  {
    std::lock_guard<std::mutex> guard(dataLock);
    if (!haveFocus) return false;
    r = focus;
    const CacheEntry* e = findEntry(r.hex);
    if (e != nullptr) d = e->details;
  }
  if (!d.routeDone) {
    fetchRoute(r);
    return true;
  }
  if (d.route.valid && d.route.airline[0] == '\0' && !d.airlineDone) {
    fetchAirlineName(r, d.route.airlineIcao);
    return true;
  }
  if (!d.aircraftDone) {
    fetchAircraft(r);
    return true;
  }

  const char* airline = d.route.valid ? d.route.airlineIcao : "";
  if (airline[0] && safeForUrl(airline) && !logoKnown(airline)) {
    fetchLogo(airline);
    return true;
  }

  bool photoDone = false;
  {
    std::lock_guard<std::mutex> guard(photoLock);
    photoDone = strcmp(photoHex, r.hex) == 0;
  }
  if (!photoDone && d.aircraft.valid && safePhotoUrl(d.aircraft.photoUrl)) {
    fetchPhoto(r, d.aircraft.photoUrl);
    return true;
  }
  if (!photoDone) {
    std::lock_guard<std::mutex> guard(photoLock);
    copyText(photoHex, r.hex);  // no photo exists; remember we checked
    if (photo != nullptr) heap_caps_free(photo);
    photo = nullptr;
    photoLength = 0;
  }
  return false;
}

bool workOnPrefetch() {
  Request r{};
  {
    std::lock_guard<std::mutex> guard(dataLock);
    if (prefetch.empty()) return false;
    r = prefetch.front();
    prefetch.erase(prefetch.begin());
    const CacheEntry* e = findEntry(r.hex);
    if (e != nullptr && e->details.routeDone) return true;
  }
  fetchRoute(r);
  return true;
}

// ---- The background task --------------------------------------------------------

void feedTask(void*) {
  uint32_t nextFetchMs = 0, nextLocateMs = 0;
  bool located = false;

  for (;;) {
    if (!isDemo() && WiFi.status() != WL_CONNECTED) {
      setState(FeedState::WaitingForWifi);
      delay(500);
      continue;
    }

    AppSettings s;
    bool changed;
    {
      std::lock_guard<std::mutex> guard(dataLock);
      s = settings;
      changed = settingsChanged;
      settingsChanged = false;
    }
    if (changed) {
      located = false;
      nextLocateMs = 0;
      nextFetchMs = 0;
    }

    if (!located) {
      if (millis() >= nextLocateMs) {
        located = locate(s);
        nextLocateMs = millis() + kRetryLocateMs;
        if (located) setState(FeedState::Loading);
      }
      delay(100);
      continue;
    }

    if (millis() >= nextFetchMs) {
      geo::LatLon home;
      {
        std::lock_guard<std::mutex> guard(dataLock);
        home = currentStatus.home;
      }
      fetchFlights(home, s.rangeNm);
      nextFetchMs = millis() + kRefreshMs;
      delay(kBreatherMs);
      continue;
    }

    // Each download is a burst of work. The short pauses between them let
    // core 0's housekeeping run; without them the watchdog reboots the board.
    if (workOnFocus()) {
      delay(kBreatherMs);
      continue;
    }
    if (workOnPrefetch()) {
      delay(kPrefetchGapMs);
      continue;
    }
    delay(50);
  }
}

}  // namespace

void begin(const AppSettings& s) {
  {
    std::lock_guard<std::mutex> guard(dataLock);
    settings = s;
    currentStatus.state = FeedState::WaitingForWifi;
    currentStatus.source = "";
    currentStatus.lastError = "";
    cache.reserve(kCacheSize);
  }
  // 20 KB of stack: HTTPS needs room, and so do routes with many stops. Priority 1, pinned to core 0.
  xTaskCreatePinnedToCore(feedTask, "flight_feed", 20 * 1024, nullptr, 1, nullptr, 0);
}

void updateSettings(const AppSettings& s) {
  std::lock_guard<std::mutex> guard(dataLock);
  const bool locationChanged = s.autoLocation != settings.autoLocation ||
                               s.home.lat != settings.home.lat || s.home.lon != settings.home.lon;
  const bool rangeChanged = s.rangeNm != settings.rangeNm;
  settings = s;
  if (locationChanged) {
    settingsChanged = true;
    currentStatus.haveLocation = false;
  } else if (rangeChanged) {
    settingsChanged = true;
  }
}

void setDemo(bool on) {
  std::lock_guard<std::mutex> guard(dataLock);
  if (demoMode == on) return;
  demoMode = on;
  demoStartMs = millis();
  settingsChanged = true;  // makes the task locate again and fetch straight away
  currentStatus.haveLocation = false;
  cache.clear();
  prefetch.clear();
}

bool isDemo() {
  std::lock_guard<std::mutex> guard(dataLock);
  return demoMode;
}

bool latest(uint32_t lastSequence, Snapshot* out) {
  std::lock_guard<std::mutex> guard(dataLock);
  if (snapshot.sequence == lastSequence) return false;
  *out = snapshot;
  return true;
}

FeedStatus status() {
  std::lock_guard<std::mutex> guard(dataLock);
  return currentStatus;
}

void wantDetails(const char* hex, const char* callsign, bool wantFocus) {
  std::lock_guard<std::mutex> guard(dataLock);
  if (wantFocus) {
    copyText(focus.hex, hex);
    copyText(focus.callsign, callsign);
    haveFocus = true;
  }
  if (CacheEntry* e = findEntry(hex)) e->usedMs = millis();
}

bool details(const char* hex, Details* out) {
  std::lock_guard<std::mutex> guard(dataLock);
  const CacheEntry* e = findEntry(hex);
  if (e == nullptr) return false;
  *out = e->details;
  return true;
}

LogoState lockLogo(const char* icao, const uint8_t** data, size_t* length) {
  logoLock.lock();
  LogoEntry* e = findLogo(icao);
  if (e == nullptr || e->png == nullptr) {
    const LogoState state = e == nullptr ? LogoState::Pending : LogoState::None;
    logoLock.unlock();
    return state;
  }
  e->usedMs = millis();
  *data = e->png;
  *length = e->length;
  return LogoState::Ready;  // caller must unlockLogo()
}

void unlockLogo() { logoLock.unlock(); }

bool lockPhoto(const char* hex, const uint8_t** data, size_t* length) {
  photoLock.lock();
  if (photo == nullptr || strcmp(photoHex, hex) != 0) {
    photoLock.unlock();
    return false;
  }
  *data = photo;
  *length = photoLength;
  return true;
}

void unlockPhoto() { photoLock.unlock(); }

}  // namespace feed
