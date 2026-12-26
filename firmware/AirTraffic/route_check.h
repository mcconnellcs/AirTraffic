// =============================================================================
//  route_check.h  —  Does the published route make sense for this plane?
// =============================================================================
//  A plane broadcasts WHERE it is, but not where it is GOING. We look the route
//  up by flight number in a volunteer-made list. Airlines reuse flight numbers
//  and change schedules, so the list is sometimes out of date: it might say
//  "Las Vegas to San Francisco" for a plane over South Carolina.
//
//  The position comes from the plane itself, so we trust that and test the
//  route against it.
// =============================================================================
#pragma once

#include "flight.h"

namespace route_check {

// Which leg of the trip is the plane flying? 0 = first stop to second stop, and
// so on. Returns kNoLeg if none of them is believable. If an airport's position
// is unknown we can't test that leg, so we believe it.
constexpr int kNoLeg = -1;
int findLeg(const RouteInfo& route, const Flight& flight);

// Airline flights look like "AAL1699": 3 letters then a digit.
bool looksLikeFlightNumber(const char* callsign);

// The same plane flies many trips a day. True if `now` is a different flight
// number from the one we looked up, so the saved route is no longer right.
bool needsNewLookup(const char* lookedUp, const char* now);

}  // namespace route_check
