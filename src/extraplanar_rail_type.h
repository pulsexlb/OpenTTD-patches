/* SPDX-License-Identifier: GPL-2.0-or-later */
/** @file extraplanar_rail_type.h Forward declarations and compatibility aliases for extraplanar rail types. */

#ifndef EXTRAPLANAR_RAIL_TYPE_H
#define EXTRAPLANAR_RAIL_TYPE_H

#include <cstdint>

enum class ExtraplanarLegacySignal : uint8_t;
struct ExtraplanarRailPiece;
struct ExtraplanarRouteStep;
struct ExtraplanarConnections;
class ExtraplanarReservations;

using BuriedLegacySignal = ExtraplanarLegacySignal;
using BuriedTrack = ExtraplanarRailPiece;
using UndergroundRouteStep = ExtraplanarRouteStep;
using UndergroundConnections = ExtraplanarConnections;

#endif /* EXTRAPLANAR_RAIL_TYPE_H */
