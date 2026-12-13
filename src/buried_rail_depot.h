/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file buried_rail_depot.h Layer-specific identity for legacy PXP rail depots. */
#ifndef BURIED_RAIL_DEPOT_H
#define BURIED_RAIL_DEPOT_H

#include <optional>
#include <variant>
#include <vector>
#include "depot_type.h"
#include "station_type.h"
#include "map_type.h"

struct Waypoint;
struct Order;
const Waypoint *GetOrderedBuriedRailDepot(const Order &order);
bool RestoreBuriedDepotIdentities();
Depot *GetBuriedDepot(const Waypoint &wp);
struct Vehicle;

inline uint32_t BuriedDepotWindowNumber(StationID id) { return 0x80000000U | id.base(); }
void ShowBuriedDepotWindow(const Waypoint &wp);
void ShowBuriedDepotVehicleList(const Waypoint &wp);
void ShowBuriedDepotDepartures(const Waypoint &wp);
void CloseBuriedDepotVehicleList(const Waypoint &wp);

/** Stations use untagged IDs and surface boards use bit 31 with a tile. */
inline int32_t BuriedDepotBoardNumber(DepotID id) { return 0x40000000 | id.base(); }
void ShowBuriedPurchaseWindow(const Waypoint &wp);

/** Keep legacy waypoint IDs distinct from native depot IDs even if the
 * numeric indices coincide. A missing level means the surface, never Z=0. */
struct RailDepotIdentity {
	TileIndex tile;
	std::optional<int16_t> level;
	std::variant<DepotID, StationID> id;

	bool operator==(const RailDepotIdentity &) const = default;
};

std::optional<RailDepotIdentity> ResolveRailDepotIdentity(TileIndex tile, std::optional<int16_t> level);
void BuildRailDepotVehicleList(const RailDepotIdentity &identity, std::vector<const Vehicle *> *engines,
		std::vector<const Vehicle *> *wagons, bool individual_wagons = false);

/** Resolve an old underground depot from its exact rail tile and level.
 * The surface map is deliberately not inspected, even at the same XY.
 */
const Waypoint *FindLegacyBuriedRailDepot(TileIndex tile, int16_t level);

struct Train;
struct UndergroundRouteStep;

/** Resolve an explicitly sheltered vehicle part using its physical tile and height. */
const Waypoint *GetShelteredBuriedRailDepot(const Train &part);

/** Preview a route from the physical rail of a legacy depot. */
std::vector<UndergroundRouteStep> PlanLegacyBuriedRailDepotDeparture(const Train &train, TileIndex tile, int16_t level);

/** Complete a scheduled legacy depot stop only after the physical consist is
 * sheltered on its own reserved underground route. */
bool CompleteLegacyBuriedRailDepotArrival(Train &train, TileIndex tile, int16_t level);

#endif /* BURIED_RAIL_DEPOT_H */
