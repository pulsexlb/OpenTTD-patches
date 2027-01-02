/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file buried_rail_depot.h Layer-specific identity for buried PXP rail depots. */
#ifndef BURIED_RAIL_DEPOT_H
#define BURIED_RAIL_DEPOT_H

#include <optional>
#include <vector>
#include "company_type.h"
#include "depot_type.h"
#include "extraplanar_rail_type.h"
#include "map_type.h"

struct Order;
struct Vehicle;
struct Train;

/** Resolve a buried workshop from an order destination DepotID. */
const Depot *GetOrderedBuriedRailDepot(const Order &order);

/** Resolve the buried workshop occupying this exact rail tile and level. */
const Depot *FindBuriedRailDepot(TileIndex tile, int16_t level);
Depot *GetBuriedRailDepot(TileIndex tile, int16_t level);

/** Restore the pre-v23 track link for persisted waypoint-backed workshops. */
bool MigrateLegacyBuriedRailDepots();

/** Owner of a depot, read from the buried rail for underground workshops. */
Owner GetDepotOwner(const Depot &depot);

/** Validate that every buried workshop reference and marker matches. */
bool ValidateBuriedRailDepots();

/** Buried depot windows use the DepotID with the high bit set. */
inline uint32_t BuriedDepotWindowNumber(DepotID id) { return 0x80000000U | id.base(); }
const Depot *GetBuriedDepotForView(TileIndex tile);
void ShowBuriedDepotWindow(const Depot &depot);
bool PostBuriedVehicleClone(const Depot &depot, const Vehicle &source, bool share_orders, bool open_window);
void ShowBuriedDepotVehicleList(const Depot &depot);
void ShowBuriedDepotDepartures(const Depot &depot);
void CloseBuriedDepotVehicleList(const Depot &depot);
/** Close everything that shows a depot below the ground, before it goes. */
void CloseWindowsOfBuriedDepot(const Depot &depot);

/** Stations use untagged IDs and surface boards use bit 31 with a tile. */
inline int32_t BuriedDepotBoardNumber(DepotID id) { return 0x40000000 | id.base(); }
void ShowBuriedPurchaseWindow(const Depot &depot);

/** Keep underground depot identities distinct from surface tile lookups.
 * A missing level means the surface, never Z=0. */
struct RailDepotIdentity {
	TileIndex tile;
	std::optional<int16_t> level;
	DepotID id;

	bool operator==(const RailDepotIdentity &) const = default;
};

std::optional<RailDepotIdentity> ResolveRailDepotIdentity(TileIndex tile, std::optional<int16_t> level);
void BuildRailDepotVehicleList(const RailDepotIdentity &identity, std::vector<const Vehicle *> *engines,
		std::vector<const Vehicle *> *wagons, bool individual_wagons = false);

/**
 * The depot below the ground in which a vehicle stands.
 * @param v The vehicle.
 * @return Its number, DepotID::Invalid() for a vehicle that is in none, and nothing if it says to be in one that is not there: that must not be taken for the surface.
 */
std::optional<DepotID> GetBuriedDepotOf(const Vehicle *v);

/** Resolve an explicitly sheltered vehicle part using its physical tile and height. */
const Depot *GetShelteredBuriedRailDepot(const Train &part);

/** Whether an underground connection visits the given buried workshop. */
bool BuriedRailRouteVisitsDepot(TileIndex entrance, TileIndex exit, DepotID depot, const Train *train);

/** Preview a route from the physical rail of a buried workshop. When cost is
 * given it reports the estimated full travel cost for choosing an exit side. */
std::vector<UndergroundRouteStep> PlanBuriedRailDepotDeparture(const Train &train, TileIndex tile, int16_t level, uint64_t *cost = nullptr);

/** Relocate a sheltered consist to the connected workshop behind it when a
 * drive-through depot chain makes that exit preferable. Returns the selected workshop. */
const Depot *ChooseThroughBuriedRailDepot(Train &train, const Depot &depot);

/** Complete a scheduled buried workshop stop only after the physical consist is
 * sheltered on its own reserved underground route. */
bool CompleteBuriedRailDepotArrival(Train &train, TileIndex tile, int16_t level);

#endif /* BURIED_RAIL_DEPOT_H */
