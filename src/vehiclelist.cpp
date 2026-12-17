/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file vehiclelist.cpp Lists of vehicles. */

#include "stdafx.h"
#include "train.h"
#include "buried_rail_depot.h"
#include "vehicle_func.h"
#include "vehiclelist.h"
#include "vehiclelist_func.h"
#include "group.h"
#include "tracerestrict.h"
#include "core/serialisation.hpp"

#include "underground_rail.h"
#include "underground_road.h"
#include "roadveh.h"
#include "depot_base.h"
#include "safeguards.h"

/**
 * Pack a VehicleListIdentifier in 32 bits so it can be used as unique WindowNumber.
 * @return The window number.
 */
uint32_t VehicleListIdentifier::Pack() const
{
	uint8_t c = this->company == OWNER_NONE ? 0xF : this->company.base();
	assert(c < (1 << 4));
	assert(to_underlying(this->vtype) < (1 << 2));
	assert(this->index < (1 << 20));
	assert(this->type < VehicleListType::End);
	static_assert(to_underlying(VehicleListType::End) <= (1 << 3));

	return c << 28 | to_underlying(this->type) << 23 | to_underlying(this->vtype) << 26 | this->index;
}

/**
 * Unpack a VehicleListIdentifier from a single uint32.
 * @param data The data to unpack.
 * @return true iff the data was valid (enough).
 */
bool VehicleListIdentifier::UnpackIfValid(uint32_t data)
{
	uint8_t c     = GB(data, 28, 4);
	this->company = c == 0xF ? OWNER_NONE : (CompanyID)c;
	this->type    = (VehicleListType)GB(data, 23, 3);
	this->vtype   = (VehicleType)GB(data, 26, 2);
	this->index   = GB(data, 0, 20);

	return this->type < VehicleListType::End;
}

/**
 * Decode a packed vehicle list identifier into a new one.
 * @param data The data to unpack.
 */
/* static */ VehicleListIdentifier VehicleListIdentifier::UnPack(uint32_t data)
{
	VehicleListIdentifier result;
	[[maybe_unused]] bool ret = result.UnpackIfValid(data);
	assert(ret);
	return result;
}

void VehicleListIdentifier::fmt_format_value(format_target &output) const
{
	output.format("vli({}, {}, {}, {})", this->type, this->vtype, this->company, this->index);
}

/**
 * Generate a list of vehicles inside a depot.
 * @param type    Type of vehicle
 * @param tile    The tile the depot is located on
 * @param engines Pointer to list to add vehicles to
 * @param wagons  Pointer to list to add wagons to (can be nullptr)
 * @param buried Underground workshop to select, or nullptr for the surface.
 * @param individual_wagons If true add every wagon to \a wagons which is not attached to an engine. If false only add the first wagon of every row.
 */
static void CollectDepotVehicles(VehicleType type, TileIndex tile, VehicleList *engines, VehicleList *wagons, bool individual_wagons, const Depot *buried)
{
	engines->clear();
	if (wagons != nullptr && wagons != engines) wagons->clear();

	for (Vehicle *v : VehiclesOnTile(tile, type)) {
		if (!v->IsInDepot()) continue;

		if (type == VehicleType::Train) {
			const Train *t = Train::From(v);
			if (t->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) != (buried != nullptr)) continue;
			if (buried != nullptr && GetShelteredBuriedRailDepot(*t) != buried) continue;
			if (wagons != nullptr && t->First()->IsFreeWagon()) {
				/* A free parts-first unit has an articulated physical head. */
				if (individual_wagons ? (!t->IsArticulatedPart() && !t->IsRearDualheaded()) : t == t->First()) wagons->push_back(t);
				continue;
			}
		} else if (type == VehicleType::Road) {
			const RoadVehicle *rv = RoadVehicle::From(v);
			if (buried != nullptr) {
				if (GetShelteredBuriedRoadDepot(*rv) != buried) continue;
			} else if (rv->buried_level != INT16_MIN) {
				continue;
			}
		}

		if (v->IsMovingFront()) engines->push_back(v->Primary());
	}
}

void BuildDepotVehicleList(VehicleType type, TileIndex tile, VehicleList *engines, VehicleList *wagons, bool individual_wagons)
{
	CollectDepotVehicles(type, tile, engines, wagons, individual_wagons, nullptr);
}

void BuildRailDepotVehicleList(const RailDepotIdentity &identity, VehicleList *engines, VehicleList *wagons, bool individual_wagons)
{
	/* A window can outlive its depot. Never fall back to another layer. */
	if (ResolveRailDepotIdentity(identity.tile, identity.level) != identity) {
		engines->clear();
		if (wagons != nullptr) wagons->clear();
		return;
	}
	const auto *buried = identity.level ? FindBuriedRailDepot(identity.tile, *identity.level) : nullptr;
	CollectDepotVehicles(VehicleType::Train, identity.tile, engines, wagons, individual_wagons, buried);
}

void BuildBuriedDepotVehicleList(const Depot &depot, VehicleList *engines, VehicleList *wagons, bool individual_wagons)
{
	const bool valid = depot.IsBuried() &&
			(FindBuriedRailDepot(depot.xy, depot.buried_level) == &depot || FindBuriedRoadDepot(depot.xy, depot.buried_level) == &depot);
	if (!valid) {
		engines->clear();
		if (wagons != nullptr) wagons->clear();
		return;
	}
	CollectDepotVehicles(GetDepotVehicleType(depot), depot.xy, engines, wagons, individual_wagons, &depot);
}

/** Cargo filter functions */
bool VehicleCargoFilter(const Vehicle *v, const CargoType cid)
{
	if (cid == CargoFilterCriteria::CF_ANY) {
		return true;
	} else if (cid == CargoFilterCriteria::CF_NONE) {
		for (const Vehicle *w = v; w != nullptr; w = w->Next()) {
			if (w->cargo_cap > 0) {
				return false;
			}
		}
		return true;
	} else if (cid == CargoFilterCriteria::CF_FREIGHT) {
		bool have_capacity = false;
		for (const Vehicle *w = v; w != nullptr; w = w->Next()) {
			if (w->cargo_cap) {
				if (IsCargoInClass(w->cargo_type, CargoClass::Passengers)) {
					return false;
				} else {
					have_capacity = true;
				}
			}
		}
		return have_capacity;
	} else {
		for (const Vehicle *w = v; w != nullptr; w = w->Next()) {
			if (w->cargo_cap > 0 && w->cargo_type == cid) {
				return true;
			}
		}
		return false;
	}
}

/** Template/virtual vehicles (e.g. virtual trains) are not part of the player's vehicle lists. */
static bool IsVirtualVehicle(const Vehicle *v)
{
	return HasBit(v->subtype, GVSF_VIRTUAL);
}

/**
 * Generate a list of vehicles based on window type.
 * @param list Pointer to list to add vehicles to
 * @param vli  The identifier of this vehicle list.
 * @param cid Cargo filter (or CargoFilterCriteria::CF_ANY)
 * @return false if invalid list is requested
 */
bool GenerateVehicleSortList(VehicleList *list, const VehicleListIdentifier &vli, const CargoType cid)
{
	list->clear();

	auto add_veh = [&](const Vehicle *v) {
		const Vehicle *prim = v->Primary();
		if (cid == CargoFilterCriteria::CF_ANY || VehicleCargoFilter(prim, cid)) list->push_back(prim);
	};

	auto fill_all_vehicles = [&]() {
		for (const Vehicle *v : Vehicle::IterateTypeFrontOnly(vli.vtype)) {
			/* RoRo: carried road vehicles are real player vehicles, so they stay in the list (their
			 * status shows that they are being transported and locating them follows the carrier). */
			if (!IsVirtualVehicle(v) && v->owner == vli.company && v->First()->Primary()->IsPrimaryVehicle()) {
				add_veh(v);
			}
		}
	};

	switch (vli.type) {
		case VehicleListType::Station:
			FindVehiclesWithOrder(
				[&vli](const Vehicle *v) { return v->type == vli.vtype; },
				[&vli](const Order *order) { return (order->IsType(OT_GOTO_STATION) || order->IsType(OT_GOTO_WAYPOINT) || order->IsType(OT_IMPLICIT)) && order->GetDestination() == vli.ToStationID(); },
				[&add_veh](const Vehicle *v) { add_veh(v); }
			);
			break;

		case VehicleListType::VehicleSharedOrders: {
			/* Add all vehicles from this vehicle's shared order list */
			const Vehicle *v = Vehicle::GetIfValid(vli.ToVehicleID());
			if (v == nullptr || v->type != vli.vtype || !v->First()->Primary()->IsPrimaryVehicle()) return false;

			for (; v != nullptr; v = v->NextShared()) {
				add_veh(v);
			}
			break;
		}

		case VehicleListType::Group:
			if (vli.index != ALL_GROUP) {
				for (const Vehicle *v : Vehicle::IterateTypeFrontOnly(vli.vtype)) {
					/* RoRo: carried road vehicles stay in their group's list as well. */
					if (!IsVirtualVehicle(v) && v->First()->Primary()->IsPrimaryVehicle() &&
						v->owner == vli.company && GroupIsInGroup(v->First()->Primary()->group_id, vli.ToGroupID())) {
						add_veh(v);
					}
				}
				break;
			}
			fill_all_vehicles();
			break;

		case VehicleListType::Company:
			fill_all_vehicles();
			break;

		case VehicleListType::Depot:
			FindVehiclesWithOrder(
				[&vli](const Vehicle *v) { return v->type == vli.vtype; },
				[&vli](const Order *order) { return order->IsType(OT_GOTO_DEPOT) && !(order->GetDepotActionType() & ODATFB_NEAREST_DEPOT) && order->GetDestination() == vli.ToDestinationID(); },
				[&add_veh](const Vehicle *v) { add_veh(v); }
			);
			break;

		case VehicleListType::Slot: {
			if (vli.index == ALL_TRAINS_TRACE_RESTRICT_SLOT_ID) {
				fill_all_vehicles();
			} else {
				const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(vli.index);
				if (slot == nullptr) return false;
				for (VehicleID id : slot->occupants) {
					add_veh(Vehicle::Get(id));
				}
			}
			break;
		}

		case VehicleListType::SingleVehicle: {
			const Vehicle *v = Vehicle::GetIfValid(vli.index);
			if (v != nullptr) add_veh(v);
			break;
		}

		default: return false;
	}

	return true;
}
