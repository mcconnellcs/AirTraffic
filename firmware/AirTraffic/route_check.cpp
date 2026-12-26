#include "route_check.h"

#include <ctype.h>
#include <math.h>
#include <string.h>

namespace route_check {

namespace {

// Planes rarely fly a perfectly straight line: they go around storms and follow
// airways. We allow this much extra distance before we stop believing a route.
constexpr double kDetourBaseNm = 75.0;
constexpr double kDetourShare = 0.10;  // plus 10% of the trip

// Planes turn in every direction near an airport, so heading only counts when
// both airports are at least this far away.
constexpr double kAirportAreaNm = 100.0;
constexpr double kMaxHeadingOffDeg = 100.0;

bool isKnown(geo::LatLon p) { return p.lat != 0.0 || p.lon != 0.0; }

// How far the plane would have to turn to point straight at `to`.
double headingOffDeg(const Flight& flight, geo::LatLon to) {
  return fabs(geo::angleDiffDeg(flight.trackDeg, geo::bearingDeg(flight.pos, to)));
}

// Could the plane be somewhere on the trip between these two airports?
bool legFits(geo::LatLon from, geo::LatLon to, const Flight& flight) {
  if (!isKnown(from) || !isKnown(to)) return true;

  // Going origin -> plane -> destination should be about as long as going direct.
  const double direct = geo::distanceNm(from, to);
  const double flown = geo::distanceNm(from, flight.pos);
  const double remaining = geo::distanceNm(flight.pos, to);
  const double detour = flown + remaining - direct;
  if (detour > kDetourBaseNm + direct * kDetourShare) return false;

  // Far from both airports, the plane should be pointing roughly at its destination.
  if (!flight.hasTrack || flown < kAirportAreaNm || remaining < kAirportAreaNm) return true;
  return headingOffDeg(flight, to) <= kMaxHeadingOffDeg;
}

}  // namespace

int findLeg(const RouteInfo& route, const Flight& flight) {
  int best = kNoLeg;
  double bestOff = 0;
  for (int i = 0; i + 1 < route.stopCount; i++) {
    const geo::LatLon from = route.stops[i].pos, to = route.stops[i + 1].pos;
    if (!legFits(from, to, flight)) continue;
    // If two legs are possible, choose the one the plane is pointing along.
    const double off = flight.hasTrack ? headingOffDeg(flight, to) : 0.0;
    if (best == kNoLeg || off < bestOff) {
      best = i;
      bestOff = off;
    }
  }
  return best;
}

bool looksLikeFlightNumber(const char* callsign) {
  if (strlen(callsign) < 4) return false;
  for (int i = 0; i < 3; i++) {
    if (!isalpha(static_cast<unsigned char>(callsign[i]))) return false;
  }
  return isdigit(static_cast<unsigned char>(callsign[3])) != 0;
}

bool needsNewLookup(const char* lookedUp, const char* now) {
  return looksLikeFlightNumber(now) && strcmp(lookedUp, now) != 0;
}

}  // namespace route_check
