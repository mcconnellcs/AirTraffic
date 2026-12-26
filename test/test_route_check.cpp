#include "doctest.h"
#include "route_check.h"

#include <cstring>

static const geo::LatLon kNearHome{32.7763, -79.9327};  // Charleston, SC
static const geo::LatLon kLas{36.0801, -115.1522}, kSfo{37.6190, -122.3749}, kCmh{39.9980, -82.8919};
static const geo::LatLon kCun{21.0365, -86.8771}, kMsp{44.8820, -93.2218}, kIah{29.9844, -95.3414};
static const geo::LatLon kLga{40.7772, -73.8726}, kBog{4.7016, -74.1469}, kYyz{43.6772, -79.6306};
static const geo::LatLon kClt{35.2140, -80.9431}, kChs{32.8986, -80.0405}, kTlv{32.0114, 34.8867};

static RouteInfo makeRoute(geo::LatLon from, geo::LatLon to) {
  RouteInfo r{};
  r.valid = true;
  r.stopCount = 2;
  r.stops[0].pos = from;
  r.stops[1].pos = to;
  return r;
}

static bool fits(const RouteInfo& r, const Flight& f) { return route_check::findLeg(r, f) != route_check::kNoLeg; }

static Flight makePlane(geo::LatLon pos, float track) {
  Flight f{};
  f.pos = pos;
  f.gsKt = 440;
  f.trackDeg = track;
  f.hasTrack = true;
  return f;
}

// Routes and headings below were published for real planes seen within 250 nm
// of Charleston on 2026-12-26. The position is simplified to Charleston.
TEST_CASE("routes that pass nowhere near the plane do not fit") {
  CHECK_FALSE(fits(makeRoute(kLas, kSfo), makePlane(kNearHome, 314)));
  CHECK_FALSE(fits(makeRoute(kSfo, kCmh), makePlane(kNearHome, 30)));
  CHECK_FALSE(fits(makeRoute(kSfo, kTlv), makePlane(kNearHome, 313)));
  CHECK_FALSE(fits(makeRoute(kCun, kMsp), makePlane(kNearHome, 225)));
}

TEST_CASE("routes that pass near the plane fit, even with a normal detour") {
  CHECK(fits(makeRoute(kBog, kYyz), makePlane(kNearHome, 0)));
  CHECK(fits(makeRoute(kIah, kLga), makePlane(kNearHome, 38)));
}

TEST_CASE("a plane flying the route backwards does not fit") {
  CHECK_FALSE(fits(makeRoute(kYyz, kBog), makePlane(kNearHome, 0)));
}

TEST_CASE("a route with stops picks the leg being flown") {
  RouteInfo r = makeRoute(kYyz, kBog);  // Toronto - Bogota - Toronto
  r.stopCount = 3;
  r.stops[2].pos = kYyz;
  CHECK(route_check::findLeg(r, makePlane(kNearHome, 180)) == 0);
  CHECK(route_check::findLeg(r, makePlane(kNearHome, 0)) == 1);
  CHECK(route_check::findLeg(r, makePlane(kLas, 0)) == route_check::kNoLeg);
}

TEST_CASE("a route without two airports has no leg") {
  RouteInfo r{};
  CHECK(route_check::findLeg(r, makePlane(kNearHome, 0)) == route_check::kNoLeg);
}

TEST_CASE("turning near an airport is normal") {
  CHECK(fits(makeRoute(kChs, kClt), makePlane(kNearHome, 180)));
  CHECK(fits(makeRoute(kClt, kChs), makePlane(kNearHome, 0)));
}

TEST_CASE("without a heading only the detour is tested") {
  Flight f = makePlane(kNearHome, 0);
  f.hasTrack = false;
  CHECK(fits(makeRoute(kYyz, kBog), f));
  CHECK_FALSE(fits(makeRoute(kLas, kSfo), f));
}

TEST_CASE("a route with an unknown airport position is not judged") {
  CHECK(fits(makeRoute({0, 0}, kSfo), makePlane(kNearHome, 0)));
}

TEST_CASE("looksLikeFlightNumber accepts airline flights only") {
  CHECK(route_check::looksLikeFlightNumber("AAL1699"));
  CHECK_FALSE(route_check::looksLikeFlightNumber("N123AB"));
  CHECK_FALSE(route_check::looksLikeFlightNumber("ad727d"));
  CHECK_FALSE(route_check::looksLikeFlightNumber(""));
}

TEST_CASE("a new flight number on the same plane needs a new lookup") {
  CHECK(route_check::needsNewLookup("AAL1699", "AAL200"));
  CHECK(route_check::needsNewLookup("N930AN", "AAL200"));  // flight number arrived late
  CHECK_FALSE(route_check::needsNewLookup("AAL1699", "AAL1699"));
  CHECK_FALSE(route_check::needsNewLookup("AAL1699", "N930AN"));  // number briefly missing
}
