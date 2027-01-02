/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file order_cmd.cpp Handling of orders. */

#include "stdafx.h"
#include "waypoint_func.h"
#include "underground_rail.h"
#include "company_gui.h"
#include "schedule_group_gui.h"
#include "passenger_journey.h"
#include "external_city.h"
#include <map>
#include <set>
#include <tuple>
#include <string>
#include "3rdparty/fmt/format.h"
#include "debug.h"

#include "command_func.h"
#include "company_func.h"
#include "news_func.h"
#include "strings_func.h"
#include "timetable.h"
#include "station_base.h"
#include "station_map.h"
#include "rail_platform_geometry.h"
#include "station_func.h"
#include "map_func.h"
#include "cargotype.h"
#include "vehicle_func.h"
#include "vehicle_type.h"
#include "depot_base.h"
#include "buried_rail_depot.h"
#include "underground_road.h"
#include "core/bitmath_func.hpp"
#include "core/container_func.hpp"
#include "core/pool_func.hpp"
#include "aircraft.h"
#include "roadveh.h"
#include "station_base.h"
#include "waypoint_base.h"
#include "company_base.h"
#include "infrastructure_func.h"
#include "order_backup.h"
#include "order_bulk.h"
#include "order_cmd.h"
#include "cheat_type.h"
#include "viewport_func.h"
#include "order_dest_func.h"
#include "roadveh_transport.h"
#include "vehiclelist.h"
#include "tracerestrict.h"
#include "group.h"
#include "train.h"
#include "date_func.h"
#include "schdispatch.h"
#include "timetable_cmd.h"
#include "train_cmd.h"
#include "train.h"

#include "table/strings.h"

#include <limits>
#include <ranges>
#include <vector>

#include "safeguards.h"


/**
 * Get the hangar an aircraft's depot order refers to.
 * An aircraft's depot order names a hangar (a DepotID); orders written before that
 * encoding name the destination airport's StationID. Both are resolved to the hangar.
 * @param o the order, which must be an aircraft's depot order.
 * @return the hangar, or \c nullptr if the order does not resolve to one.
 */
const Depot *GetOrderHangar(const Order &o)
{
	/* Aircraft hangar orders name the airport, not the hangar: that is what the order
	 * GUI, the script API, CmdSendVehicleToDepot and FindClosestDepot store. Depot and
	 * station indices are allocated from separate pools, so a depot with the same numeric
	 * index can exist at a completely different airport; trying the depot interpretation
	 * first would silently redirect the aircraft to that other airport's hangar. */
	const Station *st = Station::GetIfValid(o.GetDestination().ToStationID());
	/* A valid station with no hangar is not a legacy DepotID: falling back
	 * would redirect a canonical order to an unrelated colliding depot. */
	if (st != nullptr) return st->airport.hangar;

	/* Compatibility with an order that stored the hangar depot index instead, e.g. an
	 * aircraft saved in the middle of an automatic servicing order. */
	const Depot *depot = Depot::GetIfValid(o.GetDestination().ToDepotID());
	if (depot != nullptr && !depot->IsBuried() && IsAirportTile(depot->xy)) return depot;

	return nullptr;
}

DestinationID GetTargetDestination(const Order &o, bool is_aircraft)
{
	DestinationID destination_id = o.GetDestination();
	switch (o.GetType()) {
		case OT_GOTO_STATION:
			return destination_id;
		case OT_GOTO_DEPOT:
			if (is_aircraft) {
				const Depot *hangar = GetOrderHangar(o);
				if (hangar != nullptr) return DestinationID(GetStationIndex(hangar->xy));

				/* Orders to the nearest depot, or orders to a hangar which no longer exists, do not
				 * resolve to a hangar. Fall back to the station the order names, if any. */
				if (Station::IsValidID(destination_id.ToStationID())) return destination_id;
				return DestinationID{StationID::Invalid()};
			}
			assert(Depot::IsValidID(destination_id.ToDepotID()));
			return destination_id;
		default:
			return DestinationID{StationID::Invalid()};
	}
}

/* DestinationID must be at least as large as every these below, because it can
 * be any of them
 */
static_assert(sizeof(DestinationID) >= sizeof(DepotID));
static_assert(sizeof(DestinationID) >= sizeof(StationID));
static_assert(sizeof(DestinationID) >= sizeof(TraceRestrictSlotID));

/* OrderTypeMask must be large enough for all order types */
static_assert(std::numeric_limits<OrderTypeMask>::digits >= OT_END);

OrderPool _order_pool("Order");
INSTANTIATE_POOL_METHODS(Order)
OrderListPool _orderlist_pool("OrderList");
INSTANTIATE_POOL_METHODS(OrderList)

btree::btree_map<uint32_t, uint32_t> _order_destination_refcount_map;
bool _order_destination_refcount_map_valid = false;

enum class CmdInsertOrderIntlFlag : uint8_t {
	AllowLoadByCargoType,   ///< Allow load by cargo type
	AllowDuplicateUnbunch,  ///< Allow duplicate unbunch orders
	NoUnbunchChecks,        ///< Do not perform unbunch checks
	NoConditionTargetCheck, ///< Do not check target of conditional jump orders
};
using CmdInsertOrderIntlFlags = EnumBitSet<CmdInsertOrderIntlFlag, uint8_t>;

static CommandCost CmdInsertOrderIntl(DoCommandFlags flags, Vehicle *v, VehicleOrderID sel_ord, const Order &new_order, CmdInsertOrderIntlFlags insert_flags);

void IntialiseOrderDestinationRefcountMap()
{
	ClearOrderDestinationRefcountMap();
	std::set<std::tuple<OrderListID, Owner, VehicleType>> counted;
	for (const Vehicle *head : Vehicle::IterateFrontOnly()) {
		/* A train's physical head can be a wagon ahead of its order owner.
		 * Count the same list that FreeChain will later unregister. */
		const Vehicle *v = head->type == VehicleType::Train ? head->Primary() : head;
		if (v->orders == nullptr || !counted.emplace(v->orders->index, v->owner, v->type).second) continue;
		for (const Order *order : v->Orders()) {
			if (order->IsType(OT_GOTO_STATION) || order->IsType(OT_GOTO_WAYPOINT) || order->IsType(OT_IMPLICIT)) {
				_order_destination_refcount_map[OrderDestinationRefcountMapKey(order->GetDestination().ToStationID(), v->owner, order->GetType(), v->type)]++;
			}
		}
	}
	_order_destination_refcount_map_valid = true;
}

void ClearOrderDestinationRefcountMap()
{
	_order_destination_refcount_map.clear();
	_order_destination_refcount_map_valid = false;
}

void UpdateOrderDestinationRefcount(const Order *order, VehicleType type, Owner owner, int delta)
{
	if (order->IsType(OT_GOTO_STATION) || order->IsType(OT_GOTO_WAYPOINT) || order->IsType(OT_IMPLICIT)) {
		_order_destination_refcount_map[OrderDestinationRefcountMapKey(order->GetDestination().ToStationID(), owner, order->GetType(), type)] += delta;
	}
}

void Order::InvalidateGuiOnRemove()
{
	/* We can visit oil rigs and buoys that are not our own. They will be shown in
	 * the list of stations. So, we need to invalidate that window if needed. */
	if (this->IsType(OT_GOTO_STATION) || this->IsType(OT_GOTO_WAYPOINT)) {
		BaseStation *bs = BaseStation::GetIfValid(this->GetDestination().ToStationID());
		if (bs != nullptr && bs->owner == OWNER_NONE) InvalidateWindowClassesData(WindowClass::StationList);
	}
}

/**
 * 'Free' the order
 * @note ONLY use on "current_order" vehicle orders!
 */
void Order::Free()
{
	this->type  = OT_NOTHING;
	this->flags = 0;
	this->dest  = 0;
	this->couple_speed_value1 = this->couple_speed_value2 = 0;
	this->couple_speed_unit1 = this->couple_speed_unit2 = 1;
	this->couple_speed_comparator1 = this->couple_speed_comparator2 = 0;
	DeAllocExtraInfo();
}

/**
 * Convert the order type field to the current bit layout, from the layout used by savegames which
 * store it in a single byte, i.e. savegames which do not have the XSLFI_ORDER_DECOUPLE feature.
 *
 * Old layout: order type bits 0..3, stop location bits 4..5, condition comparator bits 5..7,
 * non-stop type bits 6..7; the latter two overlap, as only one of them is used per order type.
 * Current layout: order type bits 0..4, stop location bits 5..6, non-stop type bits 7..8,
 * condition comparator bits 9..11.
 */
void Order::ConvertLegacyTypeLayout()
{
	const uint16_t old = this->type;
	this->type = 0;
	SB(this->type, 0, 5, GB(old, 0, 4));
	SB(this->type, 5, 2, GB(old, 4, 2));
	SB(this->type, 7, 2, GB(old, 6, 2));
	SB(this->type, 9, 3, GB(old, 5, 3));
}

/**
 * Makes this order a Go To Station order.
 * @param destination the station to go to.
 */
void Order::MakeGoToStation(StationID destination)
{
	if (this->extra != nullptr) ClrBit(this->extra->external_cargo_flags, 7);
	this->type = OT_GOTO_STATION;
	this->flags = 0;
	this->dest = destination;
}

/**
 * Makes this order a Go To Depot order.
 * @param destination   the depot to go to.
 * @param order         is this order a 'default' order, or an overridden vehicle order?
 * @param non_stop_type how to get to the depot?
 * @param action        what to do in the depot?
 * @param cargo         the cargo type to change to.
 */
void Order::MakeGoToDepot(DestinationID destination, OrderDepotTypeFlags order, OrderNonStopFlags non_stop_type, OrderDepotActionFlags action, CargoType cargo)
{
	this->type = OT_GOTO_DEPOT;
	this->SetDepotOrderType(order);
	this->SetDepotActionType(action);
	this->SetNonStopType(non_stop_type);
	this->dest = destination;
	this->SetRefit(cargo);
}

/**
 * Makes this order a Go To Waypoint order.
 * @param destination the waypoint to go to.
 */
void Order::MakeGoToWaypoint(StationID destination)
{
	this->type = OT_GOTO_WAYPOINT;
	this->flags = 0;
	this->dest = destination;
}

/**
 * Makes this order a Loading order.
 * @param ordered is this an ordered stop?
 */
void Order::MakeLoading(bool ordered)
{
	this->type = OT_LOADING;
	if (!ordered) this->flags = 0;
}

/**
 * Update the jump counter, for percent probability
 * conditional orders
 *
 * Not that jump_counter is signed and may become
 * negative when a jump has been taken
 *
 * @param percent the jump chance in %.
 * @param dry_run whether this is a dry-run, so do not execute side-effects
 *
 * @return true if the jump should be taken
 */
bool Order::UpdateJumpCounter(uint8_t percent, bool dry_run)
{
	const int8_t jump_counter = this->GetJumpCounter();
	if (dry_run) return jump_counter >= 0;
	if (jump_counter >= 0) {
		this->SetJumpCounter(jump_counter + (percent - 100));
		return true;
	}
	this->SetJumpCounter(jump_counter + percent);
	return false;
}

/**
 * Makes this order a Leave Station order.
 */
void Order::RecordFareDistance(TileIndex from, TileIndex to, uint tiles)
{
	this->CheckExtraInfoAlloced();
	this->extra->fare_from = from;
	this->extra->fare_to = to;
	this->extra->fare_tiles = tiles;
}

void Order::RecordBusDeparture(uint64_t tick)
{
	this->CheckExtraInfoAlloced();
	auto &last = this->extra->last_bus_departure;
	if (last != 0 && tick > last) {
		const uint64_t interval = std::min<uint64_t>(tick - last, UINT32_MAX);
		auto &average = this->extra->bus_headway;
		average = average == 0 ? interval : (3ULL * average + interval + 2) / 4;
	}
	last = tick;
}

void Order::MakeLeaveStation()
{
	this->type = OT_LEAVESTATION;
	this->flags = 0;
}

/**
 * Makes this order a Decouple order.
 */
void Order::MakeDecouple()
{
	this->type = OT_DECOUPLE;
	this->flags = 0;
}

/**
 * Makes this order a Go To Couple order.
 */
void Order::MakeGoToCouple()
{
	this->type = OT_GOTO_COUPLE;
	this->flags = 0;
	this->couple_speed_value1 = this->couple_speed_value2 = 0;
	this->couple_speed_unit1 = this->couple_speed_unit2 = 1;
	this->couple_speed_comparator1 = this->couple_speed_comparator2 = 0;
}

/**
 * Makes this order a waiting for couple order.
 */
void Order::MakeWaitCouple()
{
	this->type = OT_WAIT_COUPLE;
	this->flags = 0;
	this->SetRequiresSplitPartner(false);
}

/**
 * Makes this order a Dummy order.
 */
void Order::MakeDummy()
{
	this->type = OT_DUMMY;
	this->flags = 0;
}

/**
 * Makes this order an conditional order.
 * @param order the order to jump to.
 */
void Order::MakeConditional(VehicleOrderID order)
{
	this->type = OT_CONDITIONAL;
	this->flags = order;
	this->dest = 0;
}

/**
 * Makes this order an implicit order.
 * @param destination the station to go to.
 */
void Order::MakeImplicit(StationID destination)
{
	this->type = OT_IMPLICIT;
	this->dest = destination;
}

void Order::MakeWaiting()
{
	const bool wait_timetabled = this->IsWaitTimetabled();
	this->type = OT_WAITING;
	this->SetWaitTimetabled(wait_timetabled);
}

void Order::MakeLoadingAdvance(StationID destination)
{
	this->type = OT_LOADING_ADVANCE;
	this->dest = destination;
}

void Order::MakeReleaseSlot()
{
	this->type = OT_SLOT;
	this->dest = INVALID_TRACE_RESTRICT_SLOT_ID;
	this->flags = OSST_RELEASE;
}

void Order::MakeTryAcquireSlot()
{
	this->type = OT_SLOT;
	this->dest = INVALID_TRACE_RESTRICT_SLOT_ID;
	this->flags = OSST_TRY_ACQUIRE;
}

void Order::MakeReleaseSlotGroup()
{
	this->type = OT_SLOT_GROUP;
	this->dest = INVALID_TRACE_RESTRICT_SLOT_ID;
	this->flags = OSGST_RELEASE;
}

void Order::MakeChangeCounter()
{
	this->type = OT_COUNTER;
	this->dest = INVALID_TRACE_RESTRICT_COUNTER_ID;
	this->flags = 0;
}

void Order::MakeLabel(OrderLabelSubType subtype)
{
	this->type = OT_LABEL;
	this->flags = subtype;
}

void Order::MakeExecuteSchedule()
{
	this->type = OT_EXECUTE_SCHEDULE;
	this->dest = OrderListID::Invalid();
	this->flags = 0;
	/* This order is only a marker: it has no travel or wait time of its own
	 * (see HasNoTimetableTimes()). Clear any values left behind when another
	 * order type was converted to this one; automatic separation sums the raw
	 * travel/wait times, so leftovers would be charged to the cycle. */
	this->SetTravelTime(0);
	this->SetWaitTime(0);
}

/**
 * Make this depot/station order also a refit order.
 * @param cargo   the cargo type to change to.
 * @pre IsType(OT_GOTO_DEPOT) || IsType(OT_GOTO_STATION).
 */
void Order::SetRefit(CargoType cargo)
{
	this->refit_cargo = cargo;
}

/**
 * Does this order have the same type, flags and destination?
 * @param other the second order to compare to.
 * @return true if the type, flags and destination match.
 */
bool Order::Equals(const Order &other) const
{
	/* In case of go to nearest depot orders we need "only" compare the flags
	 * with the other and not the nearest depot order bit or the actual
	 * destination because those get clear/filled in during the order
	 * evaluation. If we do not do this the order will continuously be seen as
	 * a different order and it will try to find a "nearest depot" every tick. */
	if ((this->IsType(OT_GOTO_DEPOT) && this->type == other.type) &&
			((this->GetDepotActionType() & ODATFB_NEAREST_DEPOT) != 0 ||
			 (other.GetDepotActionType() & ODATFB_NEAREST_DEPOT) != 0)) {
		return this->GetDepotOrderType() == other.GetDepotOrderType() &&
				(this->GetDepotActionType() & ~ODATFB_NEAREST_DEPOT) == (other.GetDepotActionType() & ~ODATFB_NEAREST_DEPOT);
	}

	return this->type == other.type && this->flags == other.flags && this->dest == other.dest && this->GetServiceNumberMode() == other.GetServiceNumberMode() && this->GetServiceNumber() == other.GetServiceNumber();
}

/**
 * Is this order derived from another order.
 * @param other the second order to compare to.
 * @return true the order is derived from the other order.
 */
bool Order::IsDerivedFrom(const Order &other) const
{
	if (this->IsAnyLoadingType() || this->IsType(OT_GOTO_STATION)) {
		return other.IsType(OT_GOTO_STATION) && this->dest == other.dest;
	}

	return this->Equals(other);
}

/**
 * Pack this order into a 16 bits integer as close to the TTD
 * representation as possible.
 * @return the TTD-like packed representation.
 */
uint16_t Order::MapOldOrder() const
{
	uint16_t order = this->GetType();
	switch (this->GetType()) {
		case OT_GOTO_STATION:
			if (this->GetUnloadType() == OrderUnloadType::Unload) SetBit(order, 5);
			if (this->IsFullLoadOrder()) SetBit(order, 6);
			if (this->GetNonStopType() & ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS) SetBit(order, 7);
			order |= GB(this->GetDestination().value, 0, 8) << 8;
			break;
		case OT_GOTO_DEPOT:
			if (!this->GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders)) SetBit(order, 6);
			SetBit(order, 7);
			order |= GB(this->GetDestination().value, 0, 8) << 8;
			break;
		case OT_LOADING:
			if (this->IsFullLoadOrder()) SetBit(order, 6);
			/* If both "no load" and "no unload" are set, return nothing order instead */
			if ((this->GetLoadType() == OrderLoadType::NoLoad) && (this->GetUnloadType() == OrderUnloadType::NoUnload)) {
				order = OT_NOTHING;
			}
			break;
		default:
			break;
	}
	return order;
}

/**
 * Updates the widgets of a vehicle which contains the order-data
 * @param v The vehicle to update the widgets for.
 * @param data The arbitrary data to send to the widgets.
 */
void InvalidateVehicleOrder(const Vehicle *v, int data)
{
	InvalidateWindowData(WindowClass::VehicleView, v->index);
	SetWindowDirty(WindowClass::ScheduledDispatchSlots, v->index);

	/* The vehicle may share a player-created order list; its standalone windows
	 * must be kept in sync (e.g. the editor's scrollbar count). */
	if (v->orders != nullptr && v->orders->IsPlayerCreated()) {
		InvalidateWindowData(WindowClass::OrderList, v->orders->index.base(), data);
		InvalidateWindowData(WindowClass::OrderListEditor, v->orders->index.base(), data);
		InvalidateWindowData(WindowClass::OrderListTimetable, v->orders->index.base(), data);
		InvalidateWindowData(WindowClass::OrderListSchedule, v->orders->index.base(), data);
	}

	if (data != 0) {
		/* Calls SetDirty() too */
		InvalidateWindowData(WindowClass::VehicleOrders, v->index, data);
		InvalidateWindowData(WindowClass::VehicleTimetable, v->index, data);
		return;
	}

	SetWindowDirty(WindowClass::VehicleOrders, v->index);
	SetWindowDirty(WindowClass::VehicleTimetable, v->index);
}

/**
 *
 * Updates the widgets of a vehicle which contains the order-data
 *
 */
void InvalidateVehicleOrderOnMove(const Vehicle *v, VehicleOrderID from, VehicleOrderID to, uint16_t count)
{
	SetWindowDirty(WindowClass::VehicleView, v->index);
	SetWindowDirty(WindowClass::ScheduledDispatchSlots, v->index);

	extern void InvalidateOrderListWindowOnOrderMove(VehicleID veh, VehicleOrderID from, VehicleOrderID to, uint16_t count);
	extern void InvalidateTimetableListWindowOnOrderMove(VehicleID veh, VehicleOrderID from, VehicleOrderID to, uint16_t count);
	InvalidateOrderListWindowOnOrderMove(v->index, from, to, count);
	InvalidateTimetableListWindowOnOrderMove(v->index, from, to, count);
}

const char *Order::GetLabelText() const
{
	assert(this->IsType(OT_LABEL) && this->GetLabelSubType() == OLST_TEXT);
	if (this->extra == nullptr) return "";
	const char *text = (const char *)(this->extra->cargo_type_flags);
	if (ttd_strnlen(text, lengthof(this->extra->cargo_type_flags)) == lengthof(this->extra->cargo_type_flags)) {
		/* Not null terminated, give up */
		return "";
	}
	return text;
}

void Order::SetLabelText(std::string_view text)
{
	assert(this->IsType(OT_LABEL) && this->GetLabelSubType() == OLST_TEXT);
	this->CheckExtraInfoAlloced();
	strecpy(std::span((char *)(this->extra->cargo_type_flags), lengthof(this->extra->cargo_type_flags)), text);
}

/**
 *
 * Assign data to an order (from another order)
 *   This function makes sure that the index is maintained correctly
 * @param other the data to copy (except next pointer).
 *
 */
void Order::AssignOrder(const Order &other)
{
	this->type  = other.type;
	this->flags = other.flags;
	this->dest  = other.dest;

	this->refit_cargo   = other.refit_cargo;
	this->decouple_flags = other.decouple_flags;

	this->wait_time   = other.wait_time;

	this->travel_time = other.travel_time;
	this->max_speed   = other.max_speed;

	this->occupancy = other.occupancy;
	this->couple_speed_value1 = other.couple_speed_value1;
	this->couple_speed_value2 = other.couple_speed_value2;
	this->couple_speed_unit1 = other.couple_speed_unit1;
	this->couple_speed_unit2 = other.couple_speed_unit2;
	this->couple_speed_comparator1 = other.couple_speed_comparator1;
	this->couple_speed_comparator2 = other.couple_speed_comparator2;

	if (other.extra != nullptr) {
		this->AllocExtraInfo();
		*(this->extra) = *(other.extra);
	} else {
		this->DeAllocExtraInfo();
	}
}

void Order::AllocExtraInfo()
{
	if (!this->extra) {
		this->extra.reset(new OrderExtraInfo());
		/* Default the couple-slot field to "no slot": slot IDs start at 0,
		 * so a zeroed xdata would otherwise read back as a selected slot. */
		this->extra->xdata = static_cast<uint16_t>(INVALID_TRACE_RESTRICT_SLOT_ID.base());
	}
}

void Order::DeAllocExtraInfo()
{
	this->extra.reset();
}

void CargoStationIDVectorSet::FillNextStoppingStation(const Vehicle *v, const OrderList *o, const Order *first, uint hops)
{
	this->more.clear();
	this->first = o->GetNextStoppingStation(v, ALL_CARGOTYPES, first, hops);
	if (this->first.cargo_mask != ALL_CARGOTYPES) {
		CargoTypes have_cargoes = this->first.cargo_mask;
		do {
			this->more.push_back(o->GetNextStoppingStation(v, ~have_cargoes, first, hops));
			have_cargoes |= this->more.back().cargo_mask;
		} while (have_cargoes != ALL_CARGOTYPES);
	}
}

void OrderList::PostDestructor(size_t index)
{
	const OrderListID id{static_cast<uint16_t>(index)};
	EraseRecentSchedule(id);
	CloseScheduleTariff(id);
}

void OrderList::CopyOrderListContents(const OrderList &other)
{
	this->passenger_tariff = other.passenger_tariff;
	this->legacy_schedule_fare = other.legacy_schedule_fare;
	this->orders = other.orders;
	this->route_overlay_colour = other.route_overlay_colour;
	this->num_manual_orders = other.num_manual_orders;
	this->num_vehicles = other.num_vehicles;
	this->first_shared = other.first_shared;
	this->timetable_duration = other.timetable_duration;
	this->total_duration = other.total_duration;
	this->dispatch_schedules = other.dispatch_schedules;
}

/**
 * Recomputes everything.
 * @param v one of vehicle that is using this orderlist
 */
void OrderList::Initialize(Vehicle *v)
{
	if (this->IsPlayerCreated()) ClearOrderDestinationRefcountMap();
	this->first_shared = v;

	this->num_manual_orders = 0;
	this->num_vehicles = 1;
	this->timetable_duration = 0;
	this->total_duration = 0;

	VehicleType type = v->type;
	Owner owner = v->owner;

	for (const Order *o : this->Orders()) {
		if (!o->IsType(OT_IMPLICIT)) ++this->num_manual_orders;
		if (!o->IsType(OT_CONDITIONAL)) {
			this->timetable_duration += o->GetTimetabledWait() + o->GetTimetabledTravel();
			this->total_duration += o->GetWaitTime() + o->GetTravelTime();
		}
		if (!this->IsPlayerCreated()) RegisterOrderDestination(o, type, owner);
	}

	for (Vehicle *u = this->first_shared->PreviousShared(); u != nullptr; u = u->PreviousShared()) {
		++this->num_vehicles;
		this->first_shared = u;
	}

	for (const Vehicle *u = v->NextShared(); u != nullptr; u = u->NextShared()) ++this->num_vehicles;
}

/**
 * Recomputes Timetable duration.
 * Split out into a separate function so it can be used by afterload.
 */
void OrderList::RecalculateTimetableDuration()
{
	this->timetable_duration = 0;
	for (const Order *o : this->Orders()) {
		if (!o->IsType(OT_CONDITIONAL)) {
			this->timetable_duration += o->GetTimetabledWait() + o->GetTimetabledTravel();
		}
	}
}

/**
 * Recompute the derived counters of a player-created order list that has no
 * vehicles. Such lists are never passed to #Initialize, so after loading a
 * savegame their manual order count and durations would stay zero otherwise.
 */
void OrderList::InitializePlayerCreated()
{
	assert(this->IsPlayerCreated());
	assert(this->GetNumVehicles() == 0 && this->first_shared == nullptr);

	this->RecalculateDerivedCounters();
}

/**
 * Recompute the counters derived from the orders that are never saved: the number of manual
 * orders and the timetable/total durations.
 *
 * Order lists that have no vehicles are never passed to #Initialize, so on loading a savegame
 * these counters would stay zero. A zero #num_manual_orders makes #SkipToNextRealOrderIndex fall
 * back to order 0, which loses the resume position of an execute-schedule detour.
 */
void OrderList::RecalculateDerivedCounters()
{
	this->num_manual_orders = 0;
	this->timetable_duration = 0;
	this->total_duration = 0;
	for (const Order *o : this->Orders()) {
		if (!o->IsType(OT_IMPLICIT)) ++this->num_manual_orders;
		if (!o->IsType(OT_CONDITIONAL)) {
			this->timetable_duration += o->GetTimetabledWait() + o->GetTimetabledTravel();
			this->total_duration += o->GetWaitTime() + o->GetTravelTime();
		}
	}
}

/**
 * Free a complete order chain.
 * @param keep_orderlist If this is true only delete the orders, otherwise also delete the OrderList.
 * @note do not use on "current_order" vehicle orders!
 */

/**
 * Detach every vehicle that still names \a going_away as its home order list.
 *
 * #primary_order is a plain pool index, so a value left behind after the list is destroyed
 * silently refers to whatever list reuses the slot next, and the vehicle then believes it is
 * away on an execute-schedule detour towards a foreign list. Any list that is still named as
 * someone's home must therefore not be destroyed without this.
 *
 * Vehicles that still have the list as their own orders are the caller's business: it clears
 * that reference itself right after we return.
 *
 * @param going_away the order list that is about to be destroyed
 */
static void DetachHomeReferences(OrderList *going_away)
{
	for (Vehicle *u : Vehicle::Iterate()) {
		std::erase_if(u->execute_schedule_stack, [&](uint32_t frame) { return OrderListID{uint16_t(frame)} == going_away->index; });
		if (u->primary_order != going_away->index || u->orders == going_away) continue;
		u->primary_order = (u->orders != nullptr) ? u->orders->index : OrderListID::Invalid();
		u->primary_order_index = INVALID_VEH_ORDER_ID;
		u->execute_schedule_stack.clear();
	}
}

/**
 * Whether any vehicle that is away on an execute-schedule detour still names \a ol as its home.
 *
 * Such a list must neither be emptied nor destroyed: the vehicle has to come back to it, and
 * #primary_order is a plain pool index, so the list going away would silently hand the vehicle
 * whatever list reuses the slot next.
 *
 * Vehicles that have the list as their own orders do not count: they are the caller's business
 * and it drops that reference itself.
 *
 * @param ol the order list to test
 * @return true when the list is still needed as the home of another vehicle
 */
bool OrderListIsSomeonesHome(const OrderList *ol)
{
	for (const Vehicle *u : Vehicle::Iterate()) {
		if (u->primary_order == ol->index && u->orders != ol) return true;
		for (uint32_t frame : u->execute_schedule_stack) if (OrderListID{uint16_t(frame)} == ol->index) return true;
	}
	return false;
}

/**
 * Whether any vehicle owned by another company is currently using \a ol.
 *
 * A vehicle uses a list when it is attached to it, when the list is its home
 * while it is away executing another list, or when the list is suspended
 * somewhere in its execute-schedule stack.
 *
 * @param ol the order list to test
 * @return true when a vehicle of another company is using the list
 */
bool OrderListIsUsedByOtherCompany(const OrderList *ol)
{
	for (const Vehicle *v : Vehicle::Iterate()) {
		if (v->owner == ol->GetCompany()) continue;
		if (v->orders == ol || v->primary_order == ol->index) return true;
		for (uint32_t frame : v->execute_schedule_stack) {
			if (OrderListID{uint16_t(frame)} == ol->index) return true;
		}
	}
	return false;
}

/**
 * Get the company that owns an order list for reference-clearing purposes.
 *
 * Player-created lists know their owner. Vehicle-owned lists derive it from
 * their vehicles; a list can temporarily have no vehicle in its shared chain
 * while they are all away on execute-schedule detours, so also check the home
 * and suspended-list references.
 *
 * @param ol the order list to query
 * @return the owning company, or #INVALID_OWNER when it cannot be determined
 */
Owner GetOrderListReferenceOwner(const OrderList *ol)
{
	if (ol->IsPlayerCreated()) return ol->GetCompany();
	if (const Vehicle *v = ol->GetFirstSharedVehicle(); v != nullptr) return v->owner;
	for (const Vehicle *v : Vehicle::Iterate()) {
		if (v->primary_order == ol->index) return v->owner;
		for (uint32_t frame : v->execute_schedule_stack) {
			if (OrderListID{uint16_t(frame)} == ol->index) return v->owner;
		}
	}
	return INVALID_OWNER;
}

/** Does this decouple mode adopt a player-created schedule? */
static bool IsScheduleDecoupleMode(OrderDecoupleOrdersFlags mode)
{
	return mode == ODOF_EXECUTE_SCHEDULE || mode == ODOF_LOAD_AND_SCHEDULE;
}

/**
 * Clear references to \a target in other companies' schedules because it is
 * being made private. Execute-schedule orders become undefined; decouple
 * orders revert to keeping their own orders.
 *
 * @param target the order list that is about to become private
 */
static void ResetForeignScheduleReferences(const OrderList *target)
{
	for (OrderList *ol : OrderList::Iterate()) {
		if (ol == target || ol->IsScheduleGroup()) continue;
		if (GetOrderListReferenceOwner(ol) == target->GetCompany()) continue;

		bool changed = false;
		for (Order *order : ol->Orders()) {
			if (order->IsExecuteScheduleOrder() && order->GetDestination().ToOrderListID() == target->index) {
				order->SetDestination(OrderListID::Invalid());
				changed = true;
			}
			if (!order->IsType(OT_DECOUPLE)) continue;
			if (IsScheduleDecoupleMode(order->GetDecoupleFirstOrdersType()) && order->GetDecoupleFirstScheduleID() == target->index) {
				order->SetDecoupleFirstOrdersType(ODOF_KEEP_ORDERS);
				order->SetDecoupleFirstScheduleID(OrderListID::Invalid());
				changed = true;
			}
			if (IsScheduleDecoupleMode(order->GetDecoupleSecondOrdersType()) && order->GetDecoupleSecondScheduleID() == target->index) {
				order->SetDecoupleSecondOrdersType(ODOF_KEEP_ORDERS);
				order->SetDecoupleSecondScheduleID(OrderListID::Invalid());
				changed = true;
			}
		}

		if (!changed || ol->IsPlayerCreated()) continue;
		for (Vehicle *v = ol->GetFirstSharedVehicle(); v != nullptr; v = v->NextShared()) {
			InvalidateVehicleOrder(v, VIWD_MODIFY_ORDERS);
		}
	}
}

void OrderList::FreeChain(bool keep_orderlist)
{
	if (this->IsPlayerCreated()) {
		/* Player-created order lists are managed via dedicated commands. They must not be freed by the
		 * normal lifecycle, and they also do not unregister destinations as none were ever registered. */
		ClearOrderDestinationRefcountMap();
		for (Order *o : this->Orders()) {
			if (!CleaningPool()) o->InvalidateGuiOnRemove();
		}
		this->orders.clear();
		this->num_manual_orders = 0;
		this->timetable_duration = 0;
		this->total_duration = 0;
		return;
	}

	/* The list is normally guaranteed to have a shared vehicle here, but be
	 * defensive: an empty list has no destinations to unregister anyway. */
	if (this->GetFirstSharedVehicle() != nullptr) {
		VehicleType type = this->GetFirstSharedVehicle()->type;
		Owner owner = this->GetFirstSharedVehicle()->owner;
		for (Order *o : this->Orders()) {
			UnregisterOrderDestination(o, type, owner);
			if (!CleaningPool()) o->InvalidateGuiOnRemove();
		}
	} else {
		for (Order *o : this->Orders()) {
			if (!CleaningPool()) o->InvalidateGuiOnRemove();
		}
	}
	this->orders.clear();

	if (keep_orderlist) {
		this->num_manual_orders = 0;
		this->timetable_duration = 0;
		this->total_duration = 0;
	} else {
		delete this;
	}
}

/**
 * Get the next order which will make the given vehicle stop at a station
 * or refit at a depot or evaluate a non-trivial condition.
 * @param next The order to start looking at.
 * @param hops The number of orders we have already looked at.
 * @param cargo_mask The bit set of cargoes that the we are looking at, this may be reduced to indicate the set of cargoes that the result is valid for. This may be 0 to ignore cargo types entirely.
 * @return Either of
 *         \li a station order
 *         \li a refitting depot order
 *         \li a non-trivial conditional order
 *         \li nullptr  if the vehicle won't stop anymore.
 */
const Order *OrderList::GetNextDecisionNode(const Order *next, uint hops, CargoTypes &cargo_mask, bool external_markets) const
{
	if (hops > std::min<uint>(64, this->GetNumOrders()) || next == nullptr) return nullptr;

	if (next->IsType(OT_CONDITIONAL)) {
		if (next->GetConditionVariable() != OrderConditionVariable::Unconditionally) return next;

		/* We can evaluate trivial conditions right away. They're conceptually
		 * the same as regular order progression. */
		return this->GetNextDecisionNode(
				this->GetOrderAt(next->GetConditionSkipToOrder()),
				hops + 1, cargo_mask, external_markets);
	}

	const bool external_stop = external_markets && next->IsExternalTripOrder() && GetExternalOrderStation(next) != StationID::Invalid();
	if (next->IsType(OT_GOTO_DEPOT)) {
		if ((next->GetDepotActionType() & ODATFB_HALT) != 0) return nullptr;
		if (next->IsRefit()) return next;
	}

	bool can_load_or_unload = false;
	if ((next->IsType(OT_GOTO_STATION) || next->IsType(OT_IMPLICIT) || external_stop) &&
			(next->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) == 0) {
		if (cargo_mask.None()) {
			can_load_or_unload = true;
		} else if (next->GetUnloadType() == OrderUnloadType::CargoTypeUnload || next->GetLoadType() == OrderLoadType::CargoTypeLoad) {
			/* This is a cargo-specific load/unload order.
			 * If the first cargo is both a no-load and no-unload order, skip it.
			 * Drop cargoes which don't match the first one. */
			can_load_or_unload = CargoMaskValueFilter<bool>(cargo_mask, [&](CargoType cargo) {
				return (next->GetCargoLoadType(cargo) != OrderLoadType::NoLoad) || (next->GetCargoUnloadType(cargo) != OrderUnloadType::NoUnload);
			});
		} else if ((next->GetLoadType() != OrderLoadType::NoLoad) || (next->GetUnloadType() != OrderUnloadType::NoUnload)) {
			can_load_or_unload = true;
		}
	}

	if (!can_load_or_unload) {
		return this->GetNextDecisionNode(this->GetNext(next), hops + 1, cargo_mask, external_markets);
	}

	return next;
}

/**
 * Recursively determine the next deterministic station to stop at.
 * @param next_station The next stations that we have already seen, and might be adding to.
 * @param v The vehicle we're looking at.
 * @param CargoTypes cargo_mask Bit-set of the cargo IDs of interest. This may be 0 to ignore cargo types entirely.
 * @param first Order to start searching at or nullptr to start at cur_implicit_order_index + 1.
 * @param hops Number of orders we have already looked at.
 * @return A CargoMaskedStationIDVector of the cargo mask the result is valid for, and the next stopping station or StationID::Invalid().
 * @pre The vehicle is currently loading and v->last_station_visited is meaningful.
 * @note This function may draw a random number. Don't use it from the GUI.
 */
CargoMaskedStationIDVector OrderList::GetNextStoppingStation(const Vehicle *v, CargoTypes cargo_mask, const Order *first, uint hops, bool in_target) const
{
	/* Seen orders are keyed by (order list, order index) so that prediction can
	 * traverse into executed schedule lists without mixing up indexes. */
	static std::map<std::pair<uint32_t, VehicleOrderID>, bool> seen_orders_container;
	if (hops == 0) {
		if (this->GetNumOrders() == 0) return CargoMaskedStationIDVector(cargo_mask); // No orders at all
		seen_orders_container.clear();
		/* The top-level call always runs on the vehicle's own order list: when
		 * it is executing a schedule, this list is the executed target. */
		in_target = v->IsExecutingSchedule();
	}

	auto seen_order = [&](const Order *o) -> bool & {
		return seen_orders_container[{static_cast<uint32_t>(this->index.base()), this->GetIndexOfOrder(o)}];
	};

	/* Returning from an executed schedule is modelled when the prediction
	 * advances from the last order of the list back to its first one, which is
	 * exactly where the runtime calls ReturnFromExecuteSchedule. Track the
	 * index the current position was advanced from. */
	const VehicleOrderID last_index = this->GetNumOrders() - 1;
	VehicleOrderID prev_index = INVALID_VEH_ORDER_ID;

	const Order *next = first;
	if (first == nullptr) {
		next = this->GetOrderAt(v->cur_implicit_order_index);
		if (next == nullptr) {
			next = this->GetFirstOrder();
			if (next == nullptr) return CargoMaskedStationIDVector(cargo_mask);
		} else {
			/* GetNext never returns nullptr if there is a valid station in the list.
			 * As the given "next" is already valid and a station in the list, we
			 * don't have to check for nullptr here. */
			prev_index = this->GetIndexOfOrder(next);
			next = this->GetNext(next);
			assert(next != nullptr);
		}
	}

	do {
		if (seen_order(next)) return CargoMaskedStationIDVector(cargo_mask); // Already handled

		const VehicleOrderID cur_index = this->GetIndexOfOrder(next);

		/* The walk advanced from the last order back to the first one: at
		 * runtime the vehicle returns to its primary order list here
		 * (ReturnFromExecuteSchedule) and resumes at the remembered position,
		 * so predict the primary's next stop instead of looping this list. */
		if (in_target && prev_index != INVALID_VEH_ORDER_ID && cur_index == 0 && prev_index == last_index) {
			OrderList *primary = OrderList::GetIfValid(v->primary_order);
			if (primary != nullptr && primary != this && primary->GetNumOrders() > 0) {
				const Order *resume = primary->GetOrderAt(v->primary_order_index);
				if (resume != nullptr && !seen_order(resume)) {
					CargoMaskedStationIDVector st = primary->GetNextStoppingStation(v, cargo_mask, resume, hops + 1);
					if (!st.station.empty()) return st;
				}
			}
			/* The return could not be modelled: fall through and keep walking
			 * this list like a plain cyclic list. */
		}

		/* An execute-schedule order makes the vehicle jump to the target list
		 * and stop at its first station, so predict inside the target instead
		 * of continuing in this list. Cycles between lists are broken by the
		 * seen-checks. */
		if (next->IsExecuteScheduleOrder()) {
			OrderList *target = OrderList::GetIfValid(next->GetDestination().ToOrderListID());
			if (target != nullptr && target != this && target->GetNumOrders() > 0 && target->IsPlayerCreated() && target->IsVisibleToCompany(v->owner)) {
				/* Skip a leading stop at the station the vehicle is standing at:
				 * at runtime such an order resolves instantly without travelling,
				 * and predicting it here would run into the seen-check right
				 * after the same-station skip below. */
				const Order *start = target->GetFirstOrder();
				for (uint skipped = 0; skipped < target->GetNumOrders(); ++skipped) {
					if (!(start->IsType(OT_GOTO_STATION) || start->IsType(OT_IMPLICIT))) break;
					if (start->GetDestination() != v->last_station_visited) break;
					start = target->GetNext(start);
				}
				if (!seen_order(start)) {
					seen_order(next) = true;
					CargoMaskedStationIDVector st = target->GetNextStoppingStation(v, cargo_mask, start, hops + 1, true);
					if (!st.station.empty()) return st;
					/* The target list has no stops of its own: the vehicle passes
					 * through it and resumes this list, so skip the order. */
				}
			}
		}

		const Order *decision_node = this->GetNextDecisionNode(next, ++hops, cargo_mask, true);

		if (decision_node == nullptr || seen_order(decision_node)) return CargoMaskedStationIDVector(cargo_mask); // Invalid or already handled

		seen_order(next) = true;
		seen_order(decision_node) = true;

		next = decision_node;

		/* Resolve possibly nested conditionals by estimation. */
		while (next->IsType(OT_CONDITIONAL)) {
			/* We return both options of conditional orders. */
			const Order *skip_to = this->GetOrderAt(next->GetConditionSkipToOrder());
			if (!seen_order(skip_to)) skip_to = this->GetNextDecisionNode(skip_to, hops, cargo_mask, true);
			const Order *advance = this->GetNext(next);
			if (!seen_order(advance)) advance = this->GetNextDecisionNode(advance, hops, cargo_mask, true);

			if (advance == nullptr || advance == first || skip_to == advance || seen_order(advance)) {
				next = (skip_to == first) ? nullptr : skip_to;
			} else if (skip_to == nullptr || skip_to == first || seen_order(skip_to)) {
				next = (advance == first) ? nullptr : advance;
			} else {
				CargoMaskedStationIDVector st1 = this->GetNextStoppingStation(v, cargo_mask, skip_to, hops, in_target);
				cargo_mask &= st1.cargo_mask;
				CargoMaskedStationIDVector st2 = this->GetNextStoppingStation(v, cargo_mask, advance, hops, in_target);
				st1.cargo_mask &= st2.cargo_mask;
				st1.station.insert(st1.station.end(), st2.station.begin(), st2.station.end());
				return st1;
			}

			if (next == nullptr || seen_order(next)) return CargoMaskedStationIDVector(cargo_mask);
			++hops;
		}

		/* Don't return a next stop if the vehicle has to unload everything. */
		if ((next->IsType(OT_GOTO_STATION) || next->IsType(OT_IMPLICIT)) &&
				next->GetDestination() == v->last_station_visited && cargo_mask.Any()) {
			/* This is a cargo-specific load/unload order.
			 * Don't return a next stop if first cargo has transfer or unload set.
			 * Drop cargoes which don't match the first one. */
			bool invalid = CargoMaskValueFilter<bool>(cargo_mask, [&](CargoType cargo) {
				const OrderUnloadType unload_type = next->GetCargoUnloadType(cargo);
				return unload_type == OrderUnloadType::Transfer || unload_type == OrderUnloadType::Unload;
			});
			if (invalid) return CargoMaskedStationIDVector(cargo_mask);
		}

		/* The next iteration advances from the position we are on now. */
		prev_index = cur_index;
	} while ((next->IsType(OT_GOTO_DEPOT) && !next->IsExternalTripOrder()) || next->IsSlotCounterOrder() || next->IsType(OT_DUMMY) || next->IsType(OT_LABEL) || next->IsExecuteScheduleOrder()
			|| (next->IsBaseStationOrder() && next->GetDestination() == v->last_station_visited));

	return CargoMaskedStationIDVector(cargo_mask, { next->IsExternalTripOrder() ? GetExternalOrderStation(next) : next->GetDestination().ToStationID() });
}

/**
 * Get the next order at which the vehicle will stop (loading/unloading),
 * resolving conditional orders by estimation. No cargo filter is applied.
 * @param v The vehicle to find the next stopping order for.
 * @param first The first order to consider, or nullptr to start at the current order.
 * @param hops Number of hops already made (to prevent endless recursion).
 * @return The next stopping order(s), or an empty vector if none.
 */
std::vector<const Order *> OrderList::GetNextStoppingOrder(const Vehicle *v, const Order *first, uint hops) const
{
	CargoTypes cargo_mask{}; // No cargo filter (all cargoes).

	const Order *next = first;
	if (first == nullptr) {
		next = this->GetOrderAt(v->cur_implicit_order_index);
		if (next == nullptr) {
			next = this->GetFirstOrder();
			if (next == nullptr) return {};
		} else {
			/* GetNext never returns nullptr if there is a valid station in the list.
			 * As the given "next" is already valid and a station in the list, we
			 * don't have to check for nullptr here. */
			next = this->GetNext(next);
			assert(next != nullptr);
		}
	}

	do {
		/* An execute-schedule order makes the vehicle jump to the target list;
		 * predict inside the target instead. */
		if (next != nullptr && next->IsExecuteScheduleOrder()) {
			OrderList *target = OrderList::GetIfValid(next->GetDestination().ToOrderListID());
			if (target != nullptr && target != this && target->GetNumOrders() > 0 && target->IsPlayerCreated() && target->IsVisibleToCompany(v->owner)) {
				/* Skip a leading stop at the station the vehicle is standing at,
				 * mirroring the runtime behaviour (see GetNextStoppingStation). */
				const Order *start = target->GetFirstOrder();
				for (uint skipped = 0; skipped < target->GetNumOrders(); ++skipped) {
					if (!(start->IsType(OT_GOTO_STATION) || start->IsType(OT_IMPLICIT))) break;
					if (start->GetDestination() != v->last_station_visited) break;
					start = target->GetNext(start);
				}
				return target->GetNextStoppingOrder(v, start, hops + 1);
			}
		}

		next = this->GetNextDecisionNode(next, ++hops, cargo_mask);

		/* Resolve possibly nested conditionals by estimation. */
		while (next != nullptr && next->IsType(OT_CONDITIONAL)) {
			/* We return both options of conditional orders. */
			const Order *skip_to = this->GetNextDecisionNode(
					this->GetOrderAt(next->GetConditionSkipToOrder()), hops, cargo_mask);
			const Order *advance = this->GetNextDecisionNode(
					this->GetNext(next), hops, cargo_mask);
			if (advance == nullptr || advance == first || skip_to == advance) {
				next = (skip_to == first) ? nullptr : skip_to;
			} else if (skip_to == nullptr || skip_to == first) {
				next = (advance == first) ? nullptr : advance;
			} else {
				std::vector<const Order *> or1 = this->GetNextStoppingOrder(v, skip_to, hops);
				std::vector<const Order *> or2 = this->GetNextStoppingOrder(v, advance, hops);
				or1.insert(or1.end(), or2.rbegin(), or2.rend());
				return or1;
			}
			++hops;
		}

		/* Don't return a next stop if the vehicle has to unload everything. */
		if (next == nullptr || ((next->IsType(OT_GOTO_STATION) || next->IsType(OT_IMPLICIT)) &&
				next->GetDestination() == v->last_station_visited &&
				(next->GetUnloadType() == OrderUnloadType::Unload || next->GetUnloadType() == OrderUnloadType::Transfer))) {
			return {};
		}
	} while (next->IsType(OT_GOTO_DEPOT) || next->GetDestination() == v->last_station_visited);

	return { next };
}

/**
 * Insert a new order into the order chain.
 * @param ins_order is the order to insert into the chain.
 * @param index is the position where the order is supposed to be inserted.
 */
void OrderList::InsertOrderAt(Order &&ins_order, VehicleOrderID index)
{
	if (index >= this->orders.size()) {
		index = (VehicleOrderID)this->orders.size();
	}

	Order *new_order = &*this->orders.emplace(this->orders.begin() + index, std::move(ins_order));

	if (!new_order->IsType(OT_IMPLICIT)) ++this->num_manual_orders;
	if (!new_order->IsType(OT_CONDITIONAL)) {
		this->timetable_duration += new_order->GetTimetabledWait() + new_order->GetTimetabledTravel();
		this->total_duration += new_order->GetWaitTime() + new_order->GetTravelTime();
	}
	/* Player-created order lists have no executing vehicle and never register their destinations. */
	if (!this->IsPlayerCreated()) {
		RegisterOrderDestination(new_order, this->GetFirstSharedVehicle()->type, this->GetFirstSharedVehicle()->owner);
	} else {
		ClearOrderDestinationRefcountMap();
	}

	/* We can visit oil rigs and buoys that are not our own. They will be shown in
	 * the list of stations. So, we need to invalidate that window if needed. */
	if (new_order->IsType(OT_GOTO_STATION) || new_order->IsType(OT_GOTO_WAYPOINT)) {
		BaseStation *bs = BaseStation::GetIfValid(new_order->GetDestination().ToStationID());
		if (bs != nullptr && bs->owner == OWNER_NONE) InvalidateWindowClassesData(WindowClass::StationList);
	}
}


/**
 * Remove an order from the order list and delete it.
 * @param index is the position of the order which is to be deleted.
 */
void OrderList::DeleteOrderAt(VehicleOrderID index)
{
	if (index >= this->GetNumOrders()) return;

	Order *to_remove = &(this->orders[index]);

	if (!to_remove->IsType(OT_IMPLICIT)) --this->num_manual_orders;
	if (!to_remove->IsType(OT_CONDITIONAL)) {
		this->timetable_duration -= (to_remove->GetTimetabledWait() + to_remove->GetTimetabledTravel());
		this->total_duration -= (to_remove->GetWaitTime() + to_remove->GetTravelTime());
	}
	const Vehicle *first = this->GetFirstSharedVehicle();
	if (!this->IsPlayerCreated() && first != nullptr) {
		UnregisterOrderDestination(to_remove, first->type, first->owner);
	} else {
		ClearOrderDestinationRefcountMap();
	}

	to_remove->InvalidateGuiOnRemove();

	this->orders.erase(this->orders.begin() + index);
}

/**
 * Move an order to another position within the order list.
 * @param from is the zero-based position of the orders to move.
 * @param to is the zero-based position where the orders are moved to.
 * @param count is the number of orders to move
 */
void OrderList::MoveOrders(VehicleOrderID from, VehicleOrderID to, uint16_t count)
{
	if (count == 0 || from >= this->GetNumOrders() || to >= this->GetNumOrders() || from == to) return;

	if (from < to) {
		if (to < from + count) return;
		/* Rotate from towards end */
		const auto it = this->orders.begin();
		std::rotate(it + from, it + from + count, it + to + count);
	} else {
		if (from + count > this->GetNumOrders()) return;
		/* Rotate from towards begin */
		const auto it = this->orders.begin();
		std::rotate(it + to, it + from, it + from + count);
	}
}

/**
 * Removes the vehicle from the shared order list.
 * @note This is supposed to be called when the vehicle is still in the chain
 * @param v vehicle to remove from the list
 */
void OrderList::RemoveVehicle(Vehicle *v)
{
	ClearOrderDestinationRefcountMap();
	--this->num_vehicles;
	if (v == this->first_shared) this->first_shared = v->NextShared();
}

/**
 * Make the given vehicle follow this order list, inserting it into this list's shared chain.
 * The vehicle must have been removed from its previous list first.
 * @param v vehicle to add
 */
void OrderList::AssignVehicle(Vehicle *v)
{
	ClearOrderDestinationRefcountMap();
	if (this->first_shared == nullptr) {
		this->first_shared = v;
		this->AddVehicle(v);
	} else {
		v->AddToShared(this->first_shared);
	}
}

/**
 * Checks whether all orders of the list have a filled timetable.
 * @return whether all orders have a filled timetable.
 */
bool OrderList::IsCompleteTimetable() const
{
	for (const Order *o : this->Orders()) {
		/* Implicit orders are, by definition, not timetabled. */
		if (o->IsType(OT_IMPLICIT)) continue;
		if (!o->IsCompletelyTimetabled()) return false;
	}
	return true;
}

/**
 * Checks the internal consistency of the order list and reports every
 * inconsistency through \a log instead of asserting.
 *
 * This is used from the cache checks, which also run while a desync report is
 * being generated. Aborting there would kill a server that is only trying to
 * report a problem, and would discard the very information needed to diagnose
 * it. The hard assertions are kept in #DebugCheckSanity for the callers where
 * an inconsistent list is a programming error that must not be ignored.
 * @param log Callback receiving a description of each inconsistency found.
 */
void OrderList::CheckSanity(const std::function<void(std::string_view)> &log) const
{
	VehicleOrderID check_num_orders = 0;
	VehicleOrderID check_num_manual_orders = 0;
	size_t check_num_vehicles = 0;
	Ticks check_timetable_duration = 0;
	Ticks check_total_duration = 0;

	Debug(misc, 6, "Checking OrderList {} for sanity...", this->index);

	for (const Order *o : this->Orders()) {
		++check_num_orders;
		if (!o->IsType(OT_IMPLICIT)) ++check_num_manual_orders;
		if (!o->IsType(OT_CONDITIONAL)) {
			check_timetable_duration += o->GetTimetabledWait() + o->GetTimetabledTravel();
			check_total_duration += o->GetWaitTime() + o->GetTravelTime();
		}
	}

	if (this->GetNumOrders() != check_num_orders) {
		log(fmt::format("order list {}: num_orders mismatch: stored {}, counted {}", this->index, this->GetNumOrders(), check_num_orders));
	}
	if (this->num_manual_orders != check_num_manual_orders) {
		log(fmt::format("order list {}: num_manual_orders mismatch: stored {}, counted {}", this->index, this->num_manual_orders, check_num_manual_orders));
	}
	if (this->timetable_duration != check_timetable_duration) {
		log(fmt::format("order list {}: timetable_duration mismatch: stored {}, counted {}", this->index, this->timetable_duration, check_timetable_duration));
	}
	if (this->total_duration != check_total_duration) {
		log(fmt::format("order list {}: total_duration mismatch: stored {}, counted {}", this->index, this->total_duration, check_total_duration));
	}

	/* Stop after more vehicles than exist in the pool: a corrupted chain may be cyclic. */
	const size_t max_vehicles = Vehicle::GetNumItems();
	for (const Vehicle *v = this->first_shared; v != nullptr; v = v->NextShared()) {
		if (++check_num_vehicles > max_vehicles) {
			log(fmt::format("order list {}: shared chain is longer than the {} vehicles in the pool (cycle?)", this->index, max_vehicles));
			return;
		}
		if (v->orders != this) {
			log(fmt::format("order list {}: shared chain vehicle {} has orders pointer {} (primary order list {}), expected order list {}",
					this->index, v->index, fmt::ptr(v->orders), v->primary_order, this->index));
		}
	}
	if (this->num_vehicles != check_num_vehicles) {
		log(fmt::format("order list {}: num_vehicles mismatch: stored {}, counted {}", this->index, this->num_vehicles, check_num_vehicles));
	}

	Debug(misc, 6, "... detected {} orders ({} manual), {} vehicles, {} timetabled, {} total",
			this->GetNumOrders(), this->num_manual_orders,
			this->num_vehicles, this->timetable_duration, this->total_duration);
}

#ifdef WITH_ASSERT
/**
 * Checks for internal consistency of order list. Triggers assertion if something is wrong.
 */
void OrderList::DebugCheckSanity() const
{
	VehicleOrderID check_num_orders = 0;
	VehicleOrderID check_num_manual_orders = 0;
	uint check_num_vehicles = 0;
	Ticks check_timetable_duration = 0;
	Ticks check_total_duration = 0;

	Debug(misc, 6, "Checking OrderList {} for sanity...", this->index);

	for (const Order *o : this->Orders()) {
		++check_num_orders;
		if (!o->IsType(OT_IMPLICIT)) ++check_num_manual_orders;
		if (!o->IsType(OT_CONDITIONAL)) {
			check_timetable_duration += o->GetTimetabledWait() + o->GetTimetabledTravel();
			check_total_duration += o->GetWaitTime() + o->GetTravelTime();
		}
	}
	assert_msg(this->GetNumOrders() == check_num_orders, "{}, {}", this->GetNumOrders(), check_num_orders);
	assert_msg(this->num_manual_orders == check_num_manual_orders, "{}, {}", this->num_manual_orders, check_num_manual_orders);
	assert_msg(this->timetable_duration == check_timetable_duration, "{}, {}", this->timetable_duration, check_timetable_duration);
	assert_msg(this->total_duration == check_total_duration, "{}, {}", this->total_duration, check_total_duration);

	for (const Vehicle *v = this->first_shared; v != nullptr; v = v->NextShared()) {
		++check_num_vehicles;
		assert_msg(v->orders == this, "{}, {}", fmt::ptr(v->orders), fmt::ptr(this));
	}
	assert_msg(this->num_vehicles == check_num_vehicles, "{}, {}", this->num_vehicles, check_num_vehicles);
	Debug(misc, 6, "... detected {} orders ({} manual), {} vehicles, {} timetabled, {} total",
			this->GetNumOrders(), this->num_manual_orders,
			this->num_vehicles, this->timetable_duration, this->total_duration);
}
#endif

/**
 * Checks whether the order goes to a station or not, i.e. whether the
 * destination is a station
 * @param v the vehicle to check for
 * @param o the order to check
 * @return true if the destination is a station
 */
static inline bool OrderGoesToStation(const Vehicle *v, const Order *o)
{
	return o->IsType(OT_GOTO_STATION) ||
			(v->type == VehicleType::Aircraft && o->IsType(OT_GOTO_DEPOT) && !(o->GetDepotActionType() & ODATFB_NEAREST_DEPOT) && o->GetDestination() != StationID::Invalid());
}

/**
 * Checks whether the order goes to a road depot
 * @param v the vehicle to check for
 * @param o the order to check
 * @return true if the destination is a road depot
 */
static inline bool OrderGoesToRoadDepot(const Vehicle *v, const Order *o)
{
	return (v->type == VehicleType::Road) && o->IsType(OT_GOTO_DEPOT) && !(o->GetDepotActionType() & ODATFB_NEAREST_DEPOT);
}

/**
 * Delete all news items regarding defective orders about a vehicle
 * This could kill still valid warnings (for example about void order when just
 * another order gets added), but assume the company will notice the problems,
 * when they're changing the orders.
 * @param v The vehicle to remove the order news for.
 */
static void DeleteOrderWarnings(const Vehicle *v)
{
	DeleteVehicleNews(v->index, AdviceType::Order);
}

/**
 * Returns a tile somewhat representing the order destination (not suitable for pathfinding).
 * @param v The vehicle to get the location for.
 * @param airport Get the airport tile and not the station location for aircraft.
 * @return destination of order, or INVALID_TILE if none.
 */
TileIndex Order::GetLocation(const Vehicle *v, bool airport) const
{
	switch (this->GetType()) {
		case OT_GOTO_WAYPOINT: {
			const Waypoint *wp = Waypoint::GetIfValid(this->GetDestination().ToStationID());
			return wp == nullptr ? INVALID_TILE : wp->xy;
		}

		case OT_GOTO_STATION:
		case OT_IMPLICIT: {
			if (this->IsExternalFlightOrder()) {
				const auto city = GetExternalOrderCity(*this);
				if (!ExternalCity::IsValidID(city)) return INVALID_TILE;
				return GetExternalFlightBoundary(city, v == nullptr ? TileIndex{} : v->tile);
			}
			const StationID station = this->GetDestination().ToStationID();
			const Station *st = Station::GetIfValid(station);
			if (st == nullptr) return INVALID_TILE;
			if (airport && v != nullptr && v->type == VehicleType::Aircraft) return st->airport.tile;
			return st->xy;
		}

		case OT_GOTO_DEPOT: {
			if (this->GetDepotActionType() & ODATFB_NEAREST_DEPOT) return INVALID_TILE;
			if (this->GetDestination() == DepotID::Invalid()) return INVALID_TILE;

			if (v != nullptr && v->type == VehicleType::Aircraft) {
				const Depot *hangar = GetOrderHangar(*this);
				if (hangar == nullptr) return INVALID_TILE;
				const Station *st = Station::GetIfValid(GetStationIndex(hangar->xy));
				return st != nullptr ? st->xy : INVALID_TILE;
			}
			const Depot *depot = Depot::GetIfValid(this->GetDestination().ToDepotID());
			return depot != nullptr ? depot->xy : INVALID_TILE;
		}
		default:
			return INVALID_TILE;
	}
}

/**
 * Returns a tile somewhat representing the order's auxiliary location (not related to vehicle movement).
 * @param secondary Whether to return a second auxiliary location, if available.
 * @return auxiliary location of order, or INVALID_TILE if none.
 */
TileIndex Order::GetAuxiliaryLocation(bool secondary) const
{
	if (this->IsType(OT_CONDITIONAL)) {
		if (secondary && ConditionVariableTestsCargoWaitingAmount(this->GetConditionVariable()) && this->HasConditionViaStation()) {
			const Station *st = Station::GetIfValid(this->GetConditionViaStationID());
			if (st != nullptr) return st->xy;
		}
		if (ConditionVariableHasStationID(this->GetConditionVariable())) {
			const Station *st = Station::GetIfValid(this->GetConditionStationID());
			if (st != nullptr) return st->xy;
		}
	}
	if (this->IsType(OT_LABEL) && IsDestinationOrderLabelSubType(this->GetLabelSubType())) {
		const BaseStation *st = BaseStation::GetIfValid(this->GetDestination().ToStationID());
		if (st != nullptr) return st->xy;
	}
	return INVALID_TILE;
}

/**
 * Get the distance between two orders of a vehicle. Conditional orders are resolved
 * and the bigger distance of the two order branches is returned.
 * @param prev Origin order.
 * @param cur Destination order.
 * @param v The vehicle to get the distance for.
 * @param conditional_depth Internal param for resolving conditional orders.
 * @param orders Order list to resolve conditional branches in; nullptr uses the vehicle's active list.
 * @return Maximum distance between the two orders.
 */
uint GetOrderDistance(const Order *prev, const Order *cur, const Vehicle *v, int conditional_depth, const OrderList *orders)
{
	if (orders == nullptr) orders = v->orders;
	if (cur->IsType(OT_CONDITIONAL)) {
		if (conditional_depth > std::min<int>(64, orders->GetNumOrders())) return 0;

		conditional_depth++;

		int dist1 = GetOrderDistance(prev, orders->GetOrderAt(cur->GetConditionSkipToOrder()), v, conditional_depth, orders);
		int dist2 = GetOrderDistance(prev, orders->GetNext(cur), v, conditional_depth, orders);
		return std::max(dist1, dist2);
	}

	TileIndex prev_tile = prev->GetLocation(v, true);
	TileIndex cur_tile = cur->GetLocation(v, true);
	if (prev_tile == INVALID_TILE || cur_tile == INVALID_TILE) return 0;
	return v->type == VehicleType::Aircraft ? DistanceSquare(prev_tile, cur_tile) : DistanceManhattan(prev_tile, cur_tile);
}

/* ------------------------------------------------------------------
 *  Support for editing player-created (standalone) order lists.
 * ------------------------------------------------------------------ */

/** Invalidate dedicated windows that display standalone player-created order lists. */
static void InvalidateStandaloneOrderListWindows()
{
	ClearOrderDestinationRefcountMap();
	InvalidateWindowClassesData(WindowClass::OrderList, VIWD_MODIFY_ORDERS);
	InvalidateWindowClassesData(WindowClass::OrderListEditor, VIWD_MODIFY_ORDERS);
	InvalidateWindowClassesData(WindowClass::OrderListTimetable, VIWD_MODIFY_ORDERS);
	InvalidateWindowClassesData(WindowClass::OrderListSchedule, VIWD_MODIFY_ORDERS);
	InvalidateWindowClassesData(WindowClass::DecoupleSchedulePicker, VIWD_MODIFY_ORDERS);
}

/** Invalidate every GUI that displays a standalone player-created order list. */
void InvalidateStandaloneOrderGUIs()
{
	InvalidateStandaloneOrderListWindows();

	/* Vehicles sharing a player-created list must refresh their windows too. */
	for (const OrderList *ol : OrderList::Iterate()) {
		if (!ol->IsPlayerCreated()) continue;
		for (const Vehicle *v = ol->GetFirstSharedVehicle(); v != nullptr; v = v->NextShared()) {
			InvalidateVehicleOrder(v, VIWD_MODIFY_ORDERS);
		}
	}
}

/** Resolve a command id to a standalone (player-created) order list, or nullptr when invalid. */
static OrderList *GetStandaloneOrderList(uint32_t id)
{
	if (id >= OrderListID::End().base()) return nullptr;
	OrderList *ol = OrderList::GetIfValid(OrderListID(static_cast<uint16_t>(id)));
	return (ol != nullptr && ol->IsPlayerCreated() && !ol->IsScheduleGroup()) ? ol : nullptr;
}

/** Validate a folder belonging to the command company. The root has no folder. */
static bool IsValidScheduleGroup(OrderListID id)
{
	if (id == OrderListID::Invalid()) return true;
	const OrderList *group = OrderList::GetIfValid(id);
	return group != nullptr && group->IsScheduleGroup() && group->GetCompany() == _current_company;
}

/** Check a loaded folder hierarchy in linear time before exposing it to commands/UI. */
bool AreScheduleGroupsValid()
{
	std::vector<uint8_t> visited(OrderListID::End().base(), 0);
	for (const OrderList *ol : OrderList::Iterate()) {
		if (ol->IsScheduleGroup() && (!ol->IsPlayerCreated() || ol->IsPublic() || ol->GetNumOrders() != 0)) return false;
		std::vector<OrderListID> path;
		for (const OrderList *node = ol; node != nullptr;) {
			if (visited[node->index.base()] == 2) break;
			if (visited[node->index.base()] == 1) return false;
			visited[node->index.base()] = 1;
			path.push_back(node->index);
			OrderListID parent = node->GetScheduleGroup();
			if (parent == OrderListID::Invalid()) break;
			const OrderList *group = OrderList::GetIfValid(parent);
			if (!node->IsPlayerCreated() || group == nullptr || !group->IsScheduleGroup() || group->GetCompany() != node->GetCompany()) return false;
			node = group;
		}
		for (OrderListID id : path) visited[id.base()] = 2;
	}
	return true;
}

static bool StandaloneHasUnbunchingOrder(const OrderList *ol)
{
	for (const Order *o : ol->Orders()) {
		if (o->IsType(OT_GOTO_DEPOT) && o->GetDepotActionType() & ODATFB_UNBUNCH) return true;
	}
	return false;
}

static bool StandaloneHasConditionalOrder(const OrderList *ol)
{
	for (const Order *o : ol->Orders()) {
		if (o->IsType(OT_CONDITIONAL)) return true;
	}
	return false;
}

static bool StandaloneHasFullLoadOrder(const OrderList *ol)
{
	for (const Order *o : ol->Orders()) {
		if (o->IsType(OT_GOTO_STATION) && o->IsFullLoadOrder()) return true;
		if (o->IsType(OT_GOTO_STATION) && o->GetLoadType() == OrderLoadType::CargoTypeLoad) {
			for (CargoType cid{}; cid < NUM_CARGO; cid++) {
				if (IsFullLoadOrderLoadType(o->GetCargoLoadType(cid))) return true;
			}
		}
	}
	return false;
}

/**
 * Validate a new order's references for insertion into a player-created order list.
 * There is no vehicle involved, so only destination existence is checked; unlike the
 * vehicle path all order types and destinations are allowed regardless of type.
 */
static CommandCost ValidateStandaloneNewOrder(const Order &new_order)
{
	if (new_order.IsType(OT_GOTO_COUPLE) && (new_order.GetCoupleSpeedComparator(0) > 6 || new_order.GetCoupleSpeedComparator(1) > 6 || new_order.GetCoupleSpeedUnit(0) >= 6 || new_order.GetCoupleSpeedUnit(1) >= 6)) return CMD_ERROR;
	switch (new_order.GetType()) {
		case OT_GOTO_STATION:
			if (new_order.IsExternalFlightOrder()) {
				if (!_settings_game.vehicle.external_connections) return CMD_ERROR;
				const auto city = GetExternalOrderCity(new_order);
				if (city != ExternalCityID::Invalid()) {
					const ExternalCity *ext = ExternalCity::GetIfValid(city);
					if (ext == nullptr || !Station::IsValidID(ext->market_station) || GetExternalFlightBoundary(city, TileIndex{}) == INVALID_TILE) return CommandCost(STR_EXTERNAL_FLIGHT_INVALID);
				}
				break;
			}
			if (Station::GetIfValid(new_order.GetDestination().ToStationID()) == nullptr) return CMD_ERROR;
			break;

		case OT_GOTO_WAYPOINT:
			if (Waypoint::GetIfValid(new_order.GetDestination().ToStationID()) == nullptr) return CMD_ERROR;
			break;

		case OT_GOTO_DEPOT:
			/* A "go to nearest depot" order carries no destination at all: its destination is
			 * DepotID::Invalid() by construction, so there is nothing to validate. */
			if ((new_order.GetDepotActionType() & ODATFB_NEAREST_DEPOT) == 0) {
				if (Depot::GetIfValid(new_order.GetDestination().ToDepotID()) == nullptr) return CMD_ERROR;
			}
			break;

		default:
			break;
	}
	return CommandCost();
}

/**
 * Adjust the remembered resume position of every vehicle that is currently away
 * on an execute-schedule detour but calls the given order list home. Those
 * vehicles are not part of the list's shared chain, so their position must be
 * updated separately when the list's contents change.
 * @param home the order list the vehicles call home
 * @param adjust callable adjusting a VehicleOrderID in place
 */
template <typename F>
static void AdjustExecutingResumeIndices(OrderListID home, F &&adjust)
{
	for (Vehicle *u : Vehicle::Iterate()) {
		if (u->orders == nullptr || !u->IsExecutingSchedule()) continue;
		if (u->primary_order == home) adjust(u->primary_order_index);
		for (uint32_t &frame : u->execute_schedule_stack) {
			if (OrderListID{uint16_t(frame)} != home) continue;
			VehicleOrderID resume = frame >> 16;
			if (resume == INVALID_VEH_ORDER_ID) continue;
			adjust(resume);
			frame = uint16_t(frame) | (uint32_t(resume) << 16);
		}
	}
}

static void CancelLoadingDueToDeletedOrder(Vehicle *v);

/**
 * Update the order indices of the vehicles following a standalone order list
 * (its shared chain, e.g. vehicles executing it) after an order was inserted.
 * @param ol the order list that got an order inserted
 * @param sel_ord the position the order was inserted at
 */
static void StandaloneListInsertUpdateVehicles(OrderList *ol, VehicleOrderID sel_ord)
{
	for (Vehicle *u = ol->GetFirstSharedVehicle(); u != nullptr; u = u->NextShared()) {
		/* If there is added an order before the current one, we need
		 * to update the selected order. We do not change implicit/real order indices though.
		 * If the new order is between the current implicit order and real order, the implicit order will
		 * later skip the inserted order. */
		if (sel_ord <= u->cur_real_order_index) {
			uint cur = u->cur_real_order_index + 1;
			/* Check if we don't go out of bound */
			if (cur < u->GetNumOrders()) {
				u->cur_real_order_index = cur;
			}
		}
		if (sel_ord == u->cur_implicit_order_index && u->IsGroundVehicle()) {
			/* We are inserting an order just before the current implicit order.
			 * We do not know whether we will reach current implicit or the newly inserted order first.
			 * So, disable creation of implicit orders until we are on track again. */
			u->GetGroundVehicleFlags().Set(GroundVehicleFlag::SuppressImplicitOrders);
		}
		if (sel_ord <= u->cur_implicit_order_index) {
			uint cur = u->cur_implicit_order_index + 1;
			/* Check if we don't go out of bound */
			if (cur < u->GetNumOrders()) {
				u->cur_implicit_order_index = cur;
			}
		}

		if (u->cur_timetable_order_index != INVALID_VEH_ORDER_ID && sel_ord <= u->cur_timetable_order_index) {
			uint cur = u->cur_timetable_order_index + 1;
			/* Check if we don't go out of bound */
			if (cur < u->GetNumOrders()) {
				u->cur_timetable_order_index = cur;
			}
		}

		/* Unbunching data is no longer valid. */
		u->ResetDepotUnbunching();

		/* Update any possible open window of the vehicle */
		InvalidateVehicleOrder(u, INVALID_VEH_ORDER_ID | (sel_ord << 16));
	}

	/* Keep the resume position of vehicles executing another list but calling
	 * this list home in sync as well. */
	AdjustExecutingResumeIndices(ol->index, [&](VehicleOrderID &idx) {
		if (sel_ord <= idx) {
			uint cur = idx + 1;
			/* Check if we don't go out of bound */
			if (cur < ol->GetNumOrders()) {
				idx = cur;
			}
		}
	});
}

/**
 * Update the order indices of vehicles following an order list after an order was deleted.
 * @param ol the order list that had an order deleted
 * @param sel_ord the position the order was deleted at
 * @param reset_unbunching whether to reset linked vehicles' unbunching data now
 */
static void OrderListDeleteUpdateVehicles(OrderList *ol, VehicleOrderID sel_ord, bool reset_unbunching)
{
	for (Vehicle *u = ol->GetFirstSharedVehicle(); u != nullptr; u = u->NextShared()) {
		if (sel_ord == u->cur_real_order_index && u->current_order.IsAnyLoadingType()) {
			CancelLoadingDueToDeletedOrder(u);
		}

		if (sel_ord < u->cur_real_order_index) {
			u->cur_real_order_index--;
		} else if (sel_ord == u->cur_real_order_index) {
			u->UpdateRealOrderIndex();
		}

		if (sel_ord < u->cur_implicit_order_index) {
			u->cur_implicit_order_index--;
		} else if (sel_ord == u->cur_implicit_order_index) {
			/* Make sure the index is valid */
			if (u->cur_implicit_order_index >= u->GetNumOrders()) u->cur_implicit_order_index = 0;

			/* Skip non-implicit orders for the implicit-order-index (e.g. if the current implicit order was deleted */
			while (u->cur_implicit_order_index != u->cur_real_order_index && !u->GetOrder(u->cur_implicit_order_index)->IsType(OT_IMPLICIT)) {
				u->cur_implicit_order_index++;
				if (u->cur_implicit_order_index >= u->GetNumOrders()) u->cur_implicit_order_index = 0;
			}
		}
		/* Unbunching data is no longer valid. */
		if (reset_unbunching) u->ResetDepotUnbunching();

		if (u->cur_timetable_order_index != INVALID_VEH_ORDER_ID) {
			if (sel_ord < u->cur_timetable_order_index) {
				u->cur_timetable_order_index--;
			} else if (sel_ord == u->cur_timetable_order_index) {
				u->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
			}
		}

		/* Update any possible open window of the vehicle */
		InvalidateVehicleOrder(u, sel_ord | (INVALID_VEH_ORDER_ID << 16));
	}

	/* Keep the resume position of vehicles executing another list but calling
	 * this list home in sync as well. If the order to resume at was deleted,
	 * its successor has shifted into its place. */
	AdjustExecutingResumeIndices(ol->index, [&](VehicleOrderID &idx) {
		if (sel_ord < idx) {
			idx--;
		} else if (sel_ord == idx && idx >= ol->GetNumOrders()) {
			idx = 0;
		}
	});
}

/** Insert an order into a standalone order list and fix up conditional jump targets. */
static void InsertOrderOnStandaloneList(OrderList *ol, Order &&new_o, VehicleOrderID sel_ord)
{
	ol->InsertOrderAt(std::move(new_o), sel_ord);

	StandaloneListInsertUpdateVehicles(ol, sel_ord);

	/* As we insert an order, the order to skip to will be 'wrong'. */
	VehicleOrderID cur_order_id = 0;
	if (sel_ord + 1 == ol->GetNumOrders() && sel_ord > 0) {
		/* Avoid scanning whole order list for inserts at the end. */
		cur_order_id = sel_ord - 1;
	}
	for (Order *order : ol->Orders(cur_order_id)) {
		if (order->IsType(OT_CONDITIONAL)) {
			VehicleOrderID order_id = order->GetConditionSkipToOrder();
			if (order_id >= sel_ord) {
				order->SetConditionSkipToOrder(order_id + 1);
			}
			if (order_id == cur_order_id) {
				order->SetConditionSkipToOrder((VehicleOrderID)((order_id + 1) % ol->GetNumOrders()));
			}
		}
		cur_order_id++;
	}

	InvalidateStandaloneOrderGUIs();
}

/**
 * Clear the early check points of couple orders whose location order is gone.
 * A check point only works while a station/waypoint order earlier in the list
 * references its location; drop any check point left dangling after edits.
 * @param ol the order list to repair, may be nullptr.
 */
static void ClearDanglingCoupleCheckPoints(OrderList *ol)
{
	if (ol == nullptr) return;
	for (VehicleOrderID ci = 0; ci < ol->GetNumOrders(); ++ci) {
		Order *couple = ol->GetOrderAt(ci);
		if (couple == nullptr || !couple->IsType(OT_GOTO_COUPLE) || !couple->HasCoupleCheckPoint()) continue;
		const StationID station = couple->GetCoupleCheckPoint();
		bool present = false;
		for (VehicleOrderID i = 0; i < ci; ++i) {
			const Order *point = ol->GetOrderAt(i);
			if (point != nullptr && (point->IsType(OT_GOTO_STATION) || point->IsType(OT_GOTO_WAYPOINT)) &&
					point->GetDestination().ToStationID() == station) {
				present = true;
				break;
			}
		}
		if (!present) couple->SetCoupleCheckPoint(StationID::Invalid());
	}
}

/** Delete an order and fix up attached/suspended indices and conditional jumps. */
static void DeleteOrderFromList(OrderList *ol, VehicleOrderID sel_ord, bool finalize = true)
{
	const Order *removed = ol->GetOrderAt(sel_ord);
	if (removed == nullptr) return;
	const bool implicit = removed->IsType(OT_IMPLICIT);
	ol->DeleteOrderAt(sel_ord);
	if (finalize) ClearDanglingCoupleCheckPoints(ol);
	OrderListDeleteUpdateVehicles(ol, sel_ord, finalize);

	const VehicleOrderID count = ol->GetNumOrders();
	for (VehicleOrderID i = 0; i < count; ++i) {
		Order *order = ol->GetOrderAt(i);
		if (!order->IsType(OT_CONDITIONAL)) continue;

		VehicleOrderID target = order->GetConditionSkipToOrder();
		if (target > count) continue; // It was already invalid before the deletion.
		if (target > sel_ord || (!implicit && target == sel_ord && target != 0)) {
			--target;
		} else if (implicit && target == sel_ord && target == count) {
			target = 0;
		}
		/* A jump to a removed implicit stop follows its successor, as if
		 * the implicit stop had been skipped. Avoid a self-jump. */
		if (target == i) target = (target + 1) % count;
		order->SetConditionSkipToOrder(target);
	}
}

/**
 * Add an order to the orders of a vehicle or a player-created order list.
 * @return the cost of this operation or an error
 */
CommandCost CmdInsertOrder(DoCommandFlags flags, const InsertOrderCmdData &data)
{
	Order new_order{};
	MemberPtrsTie(new_order, Order::GetCmdRefFields()) = data.new_order;
	/* The command payload carries the destination, not OrderExtraInfo. Virtual
	 * city stations unambiguously identify external flights on every peer;
	 * an undefined destination needs the explicit flag. */
	if (new_order.IsType(OT_GOTO_STATION)) {
		const Station *station = Station::GetIfValid(new_order.GetDestination().ToStationID());
		if (station != nullptr && station->external_city != UINT16_MAX) {
			new_order.MakeExternalFlight(station->index);
			MemberPtrsTie(new_order, Order::GetCmdRefFields()) = data.new_order;
		} else if (data.external_flight) {
			new_order.MakeExternalFlight(new_order.GetDestination().ToStationID());
			MemberPtrsTie(new_order, Order::GetCmdRefFields()) = data.new_order;
		}
	}

	if (data.is_list) {
		OrderList *ol = GetStandaloneOrderList(data.list.base());
		if (ol == nullptr) return CMD_ERROR;

		CommandCost ret = CheckOwnership(ol->GetCompany());
		if (ret.Failed()) return ret;

		ret = ValidateStandaloneNewOrder(new_order);
		if (ret.Failed()) return ret;

		VehicleOrderID sel_ord = data.sel_ord;
		if (sel_ord == INVALID_VEH_ORDER_ID) sel_ord = static_cast<VehicleOrderID>(ol->GetNumOrders()); // Append to end of list
		if (sel_ord > ol->GetNumOrders()) return CMD_ERROR;
		if (ol->GetNumOrders() >= MAX_VEH_ORDER_ID) return CommandCost(STR_ERROR_TOO_MANY_ORDERS);

		if (flags.Test(DoCommandFlag::Execute)) {
			InsertOrderOnStandaloneList(ol, Order(new_order), sel_ord);
		}

		CommandCost cost;
		cost.SetResultData(sel_ord);
		return cost;
	}

	return CmdInsertOrderIntl(flags, Vehicle::GetIfValid(data.veh), data.sel_ord, new_order, {});
}

/**
 * Duplicate an order in the orderlist of a vehicle.
 * @param flags operation to perform
 * @param veh_id ID of the vehicle
 * @param sel_ord The order to duplicate
 * @return the cost of this operation or an error
 */
CommandCost CmdDuplicateOrder(DoCommandFlags flags, VehicleID veh_id, VehicleOrderID sel_ord)
{
	Vehicle *v = Vehicle::GetIfValid(veh_id);

	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	if (sel_ord >= v->GetNumOrders()) return CMD_ERROR;

	const Order *src_order = v->GetOrder(sel_ord);
	if (src_order == nullptr) return CMD_ERROR;

	Order new_order(*src_order);
	new_order.SetTravelTimetabled(false);
	new_order.SetTravelTime(0);
	new_order.SetTravelFixed(false);
	new_order.SetDispatchScheduleIndex(-1);
	CommandCost cost = CmdInsertOrderIntl(flags, v, sel_ord + 1, new_order, CmdInsertOrderIntlFlag::AllowLoadByCargoType);
	if (cost.Failed()) return cost;
	return CommandCost();
}

/**
 * Edit the colour of the vehicle's route overlay.
 * @param flags type of operation
 * @param veh_id ID of the vehicle
 * @param colour colour
 * @return the cost of this operation or an error
 */
CommandCost CmdSetRouteOverlayColour(DoCommandFlags flags, VehicleID veh_id, Colours colour)
{
	if (colour >= Colours::End) return CMD_ERROR;

	Vehicle *v = Vehicle::GetIfValid(veh_id);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle() || v->orders == nullptr) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		v->orders->SetRouteOverlayColour(colour);
	}
	return CommandCost();
}

static CommandCost PreInsertOrderCheck(Vehicle *v, const Order &new_order, CmdInsertOrderIntlFlags insert_flags)
{
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	/* Check if the inserted order is to the correct destination (owner, type),
	 * and has the correct flags if any */
	switch (new_order.GetType()) {
		case OT_GOTO_STATION: {
			const bool flight = new_order.IsExternalFlightOrder();
			const Station *st = Station::GetIfValid(new_order.GetDestination().ToStationID());
			if (!flight) {
				if (st == nullptr) return CMD_ERROR;

				if (st->owner != OWNER_NONE) {
					CommandCost ret = CheckInfraUsageAllowed(v->type, st->owner);
					if (ret.Failed()) return ret;
				}
			}

			if (flight && (!_settings_game.vehicle.external_connections || v->type != VehicleType::Aircraft ||
					(GetExternalOrderCity(new_order) != ExternalCityID::Invalid() && GetExternalFlightBoundary(GetExternalOrderCity(new_order), v->tile) == INVALID_TILE))) return CommandCost(STR_EXTERNAL_FLIGHT_INVALID);
			if (st != nullptr && st->external_city != UINT16_MAX && !flight) return CommandCost(STR_EXTERNAL_FLIGHT_INVALID);
			if (!flight && !CanVehicleUseStation(v, st)) return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_ADD_ORDER, GetVehicleCannotUseStationReason(v, st));
			for (Vehicle *u = v->FirstShared(); u != nullptr; u = u->NextShared()) {
				if (!flight && !CanVehicleUseStation(u, st)) return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_ADD_ORDER_SHARED, GetVehicleCannotUseStationReason(u, st));
			}

			/* Non stop only allowed for ground vehicles. */
			if (new_order.GetNonStopType() != ONSF_STOP_EVERYWHERE && !v->IsGroundVehicle()) return CMD_ERROR;
			if (_settings_game.order.nonstop_only && !(new_order.GetNonStopType() & ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS) && v->IsGroundVehicle()) return CMD_ERROR;

			/* Filter invalid load/unload types. */
			switch (new_order.GetLoadType()) {
				case OrderLoadType::CargoTypeLoad:
					if (insert_flags.Test(CmdInsertOrderIntlFlag::AllowLoadByCargoType)) break;
					return CMD_ERROR;

				case OrderLoadType::LoadIfPossible:
				case OrderLoadType::NoLoad:
					break;

				case OrderLoadType::FullLoad:
				case OrderLoadType::FullLoadAny:
					if (!insert_flags.Test(CmdInsertOrderIntlFlag::NoUnbunchChecks) && v->HasUnbunchingOrder()) return CommandCost(STR_ERROR_UNBUNCHING_NO_FULL_LOAD);
					break;

				default:
					return CMD_ERROR;
			}
			switch (new_order.GetUnloadType()) {
				case OrderUnloadType::UnloadIfPossible:
				case OrderUnloadType::Unload:
				case OrderUnloadType::Transfer:
				case OrderUnloadType::NoUnload:
					break;
				case OrderUnloadType::CargoTypeUnload:
					if (insert_flags.Test(CmdInsertOrderIntlFlag::AllowLoadByCargoType)) break;
					return CMD_ERROR;
				default: return CMD_ERROR;
			}

			/* Filter invalid stop locations */
			switch (new_order.GetStopLocation()) {
				case OrderStopLocation::NearEnd:
				case OrderStopLocation::Middle:
				case OrderStopLocation::Through:
					if (v->type != VehicleType::Train) return CMD_ERROR;
					[[fallthrough]];

				case OrderStopLocation::FarEnd:
					break;

				default:
					return CMD_ERROR;
			}

			break;
		}

		case OT_GOTO_DEPOT: {
			if ((new_order.GetDepotActionType() & ODATFB_NEAREST_DEPOT) == 0) {
				if (v->type == VehicleType::Aircraft) {
					const Station *st = Station::GetIfValid(new_order.GetDestination().ToStationID());

					if (st == nullptr) return CMD_ERROR;

					CommandCost ret = CheckInfraUsageAllowed(v->type, st->owner);
					if (ret.Failed()) return ret;

					if (!CanVehicleUseStation(v, st) || !st->airport.HasHangar()) {
						return CMD_ERROR;
					}
				} else {
					const Depot *dp = Depot::GetIfValid(new_order.GetDestination().ToDepotID());

					if (dp == nullptr) return CMD_ERROR;
					if (dp->IsBuried()) {
						if (v->type == VehicleType::Train) {
							if (GetOrderedBuriedRailDepot(new_order) == nullptr ||
									!IsInfraUsageAllowed(v->type, v->owner, GetDepotOwner(*dp))) return CMD_ERROR;
						} else if (v->type == VehicleType::Road) {
							if (GetOrderedBuriedRoadDepot(new_order) != dp) return CMD_ERROR;
							const auto road = _buried_roads.find({dp->buried_level, dp->xy});
							if (road == _buried_roads.end() || !road->second.IsDepot() || road->second.depot != dp->index.base() ||
									road->second.roadtype >= ROADTYPE_END) return CMD_ERROR;
							const RoadType rt = static_cast<RoadType>(road->second.roadtype);
							if (!RoadVehicle::From(v)->compatible_roadtypes.Test(rt) ||
									!IsInfraUsageAllowed(VehicleType::Road, v->owner, GetDepotOwner(*dp))) return CMD_ERROR;
						} else {
							return CMD_ERROR;
						}
					} else {
						CommandCost ret = CheckInfraUsageAllowed(v->type, GetTileOwner(dp->xy), dp->xy);
						if (ret.Failed()) return ret;

						switch (v->type) {
							case VehicleType::Train:
								if (!IsRailDepotTile(dp->xy)) return CMD_ERROR;
								break;

							case VehicleType::Road:
								if (!IsRoadDepotTile(dp->xy)) return CMD_ERROR;
								if ((GetPresentRoadTypes(dp->xy) & RoadVehicle::From(v)->compatible_roadtypes).None()) return CMD_ERROR;
								break;

							case VehicleType::Ship:
								if (!IsShipDepotTile(dp->xy)) return CMD_ERROR;
								break;

							default: return CMD_ERROR;
						}
					}
				}
			}

			if (new_order.GetNonStopType() != ONSF_STOP_EVERYWHERE && !v->IsGroundVehicle()) return CMD_ERROR;
			if (_settings_game.order.nonstop_only && !(new_order.GetNonStopType() & ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS) && v->IsGroundVehicle()) return CMD_ERROR;

			/* Check depot order type is valid. */
			OrderDepotTypeFlags depot_order_type = new_order.GetDepotOrderType();
			if (depot_order_type.Test(OrderDepotTypeFlag::PartOfOrders)) depot_order_type.Reset(OrderDepotTypeFlag::Service);
			depot_order_type.Reset(OrderDepotTypeFlag::PartOfOrders);
			if (depot_order_type.Any()) return CMD_ERROR;

			if (new_order.GetDepotActionType() & ~(ODATFB_HALT | ODATFB_SELL | ODATFB_NEAREST_DEPOT | ODATFB_UNBUNCH)) return CMD_ERROR;
			if (new_order.IsExternalTripOrder()) {
				const Depot *portal = Depot::GetIfValid(new_order.GetDestination().ToDepotID());
				if (!_settings_game.vehicle.external_connections || (v->type != VehicleType::Train && v->type != VehicleType::Road && v->type != VehicleType::Ship) || portal == nullptr ||
						!Vehicle::IsExternalPortal(portal->xy) || new_order.GetDepotActionType() != ODATF_SERVICE_ONLY ||
						new_order.GetDepotOrderType().Test(OrderDepotTypeFlag::Service)) return CommandCost(STR_EXTERNAL_TRIP_INVALID_PORTAL);
			}

			/* Vehicles cannot have a "service if needed" order that also has a depot action. */
			if (new_order.GetDepotOrderType().Test(OrderDepotTypeFlag::Service) && (new_order.GetDepotActionType() & (ODATFB_HALT | ODATFB_UNBUNCH))) return CMD_ERROR;

			/* Check if we're allowed to have a new unbunching order. */
			if ((new_order.GetDepotActionType() & ODATFB_UNBUNCH)) {
				if (v->HasFullLoadOrder()) return CommandCost(STR_ERROR_UNBUNCHING_NO_UNBUNCHING_FULL_LOAD);
				if (!insert_flags.Test(CmdInsertOrderIntlFlag::AllowDuplicateUnbunch) && !insert_flags.Test(CmdInsertOrderIntlFlag::NoUnbunchChecks) && v->HasUnbunchingOrder()) return CommandCost(STR_ERROR_UNBUNCHING_ONLY_ONE_ALLOWED);
				if (v->HasConditionalOrder()) return CommandCost(STR_ERROR_UNBUNCHING_NO_UNBUNCHING_CONDITIONAL);
			}
			break;
		}

		case OT_GOTO_WAYPOINT: {
			const Waypoint *wp = Waypoint::GetIfValid(new_order.GetDestination().ToStationID());
			if (wp == nullptr) return CMD_ERROR;

			switch (v->type) {
				default: return CMD_ERROR;

				case VehicleType::Train: {
					if (!wp->facilities.Test(StationFacility::Train)) return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_ADD_ORDER, STR_ERROR_NO_RAIL_WAYPOINT);

					CommandCost ret = CheckInfraUsageAllowed(v->type, wp->owner);
					if (ret.Failed()) return ret;
					break;
				}

				case VehicleType::Road: {
					if (!wp->facilities.Test(StationFacility::BusStop) && !wp->facilities.Test(StationFacility::TruckStop)) return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_ADD_ORDER, STR_ERROR_NO_ROAD_WAYPOINT);

					CommandCost ret = CheckInfraUsageAllowed(v->type, wp->owner);
					if (ret.Failed()) return ret;
					break;
				}

				case VehicleType::Ship:
					if (!wp->facilities.Test(StationFacility::Dock)) return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_ADD_ORDER, STR_ERROR_NO_BUOY);
					if (wp->owner != OWNER_NONE) {
						CommandCost ret = CheckInfraUsageAllowed(v->type, wp->owner);
						if (ret.Failed()) return ret;
					}
					break;
			}

			/* Order flags can be any of the following for waypoints:
			 * [non-stop]
			 * non-stop orders (if any) are only valid for trains/RVs */
			if (new_order.GetNonStopType() != ONSF_STOP_EVERYWHERE && !v->IsGroundVehicle()) return CMD_ERROR;
			if (_settings_game.order.nonstop_only && !(new_order.GetNonStopType() & ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS) && v->IsGroundVehicle()) return CMD_ERROR;
			break;
		}

		case OT_CONDITIONAL: {
			VehicleOrderID skip_to = new_order.GetConditionSkipToOrder();
			if (skip_to != 0 && skip_to >= v->GetNumOrders() && !insert_flags.Test(CmdInsertOrderIntlFlag::NoConditionTargetCheck)) return CMD_ERROR; // Always allow jumping to the first (even when there is no order).
			if (new_order.GetConditionVariable() >= OrderConditionVariable::End) return CMD_ERROR;
			if (!insert_flags.Test(CmdInsertOrderIntlFlag::NoUnbunchChecks) && v->HasUnbunchingOrder()) return CommandCost(STR_ERROR_UNBUNCHING_NO_CONDITIONAL);

			OrderConditionComparator occ = new_order.GetConditionComparator();
			if (occ >= OrderConditionComparator::End) return CMD_ERROR;
			switch (new_order.GetConditionVariable()) {
				case OrderConditionVariable::SlotOccupancy:
				case OrderConditionVariable::VehicleInSlot: {
					TraceRestrictSlotID slot{new_order.GetXDataLow()};
					if (slot != INVALID_TRACE_RESTRICT_SLOT_ID) {
						const TraceRestrictSlot *trslot = TraceRestrictSlot::GetIfValid(slot);
						if (trslot == nullptr) return CMD_ERROR;
						if (new_order.GetConditionVariable() == OrderConditionVariable::VehicleInSlot && trslot->vehicle_type != v->type) return CMD_ERROR;
						if (!trslot->IsUsableByOwner(v->owner)) return CMD_ERROR;
					}
					switch (occ) {
						case OrderConditionComparator::IsTrue:
						case OrderConditionComparator::IsFalse:
						case OrderConditionComparator::Equal:
						case OrderConditionComparator::NotEqual:
							break;

						default:
							return CMD_ERROR;
					}
					break;
				}

				case OrderConditionVariable::VehicleInSlotGroup: {
					TraceRestrictSlotGroupID slot_group{new_order.GetXDataLow()};
					if (slot_group != INVALID_TRACE_RESTRICT_SLOT_GROUP) {
						const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(slot_group);
						if (sg == nullptr || sg->vehicle_type != v->type) return CMD_ERROR;
						if (!sg->CompanyCanReferenceSlotGroup(v->owner)) return CMD_ERROR;
					}
					switch (occ) {
						case OrderConditionComparator::IsTrue:
						case OrderConditionComparator::IsFalse:
							break;

						default:
							return CMD_ERROR;
					}
					break;
				}

				case OrderConditionVariable::CargoLoadPercentage:
					if (!CargoSpec::Get(new_order.GetConditionValue())->IsValid()) return CMD_ERROR;
					if (new_order.GetXData() > 100) return CMD_ERROR;
					if (occ == OrderConditionComparator::IsTrue || occ == OrderConditionComparator::IsFalse) return CMD_ERROR;
					break;

				case OrderConditionVariable::CargoWaitingAmount:
				case OrderConditionVariable::CargoWaitingAmountPercentage:
					if (!CargoSpec::Get(new_order.GetConditionValue())->IsValid()) return CMD_ERROR;
					if (occ == OrderConditionComparator::IsTrue || occ == OrderConditionComparator::IsFalse) return CMD_ERROR;
					break;

				case OrderConditionVariable::CargoWaiting:
				case OrderConditionVariable::CargoAcceptance:
					if (!CargoSpec::Get(new_order.GetConditionValue())->IsValid()) return CMD_ERROR;
					[[fallthrough]];
				case OrderConditionVariable::RequiresService:
					if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse) return CMD_ERROR;
					break;

				case OrderConditionVariable::Unconditionally:
					if (occ != OrderConditionComparator::Equal) return CMD_ERROR;
					if (new_order.GetConditionValue() != 0) return CMD_ERROR;
					break;

				case OrderConditionVariable::FreePlatforms:
				case OrderConditionVariable::DrivingBackwards:
					if (v->type != VehicleType::Train) return CMD_ERROR;
					if (occ == OrderConditionComparator::IsTrue || occ == OrderConditionComparator::IsFalse) return CMD_ERROR;
					break;

				case OrderConditionVariable::DecouplePart:
					if (v->type != VehicleType::Train) return CMD_ERROR;
					if (occ != OrderConditionComparator::Equal && occ != OrderConditionComparator::NotEqual) return CMD_ERROR;
					if (new_order.GetConditionValue() > 2) return CMD_ERROR;
					break;

				case OrderConditionVariable::CoupleTargetSlot: {
					if (v->type != VehicleType::Train) return CMD_ERROR;
					if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse) return CMD_ERROR;
					const uint16_t mode = new_order.GetConditionValue();
					if (mode > to_underlying(CoupleTargetSlotMode::SlotGroup)) return CMD_ERROR;
					if (mode == to_underlying(CoupleTargetSlotMode::Slot)) {
						TraceRestrictSlotID slot{new_order.GetXDataLow()};
						if (slot != INVALID_TRACE_RESTRICT_SLOT_ID) {
							const TraceRestrictSlot *trslot = TraceRestrictSlot::GetIfValid(slot);
							if (trslot == nullptr || trslot->vehicle_type != v->type) return CMD_ERROR;
							if (!trslot->IsUsableByOwner(v->owner)) return CMD_ERROR;
						}
					} else {
						TraceRestrictSlotGroupID slot_group{new_order.GetXDataLow()};
						if (slot_group != INVALID_TRACE_RESTRICT_SLOT_GROUP) {
							const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(slot_group);
							if (sg == nullptr || sg->vehicle_type != v->type) return CMD_ERROR;
							if (!sg->CompanyCanReferenceSlotGroup(v->owner)) return CMD_ERROR;
						}
					}
					break;
				}

				case OrderConditionVariable::DispatchSlot: {
					if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse) return CMD_ERROR;
					uint submode = GB(new_order.GetConditionValue(), ODCB_SRC_START, ODCB_SRC_COUNT);
					if (submode < ODCS_BEGIN || submode >= ODCS_END) return CMD_ERROR;
					break;
				}

				case OrderConditionVariable::Percent:
					if (occ != OrderConditionComparator::Equal) return CMD_ERROR;
					[[fallthrough]];
				case OrderConditionVariable::LoadPercentage:
				case OrderConditionVariable::Reliability:
				case OrderConditionVariable::MaxReliability:
					if (new_order.GetConditionValue() > 100) return CMD_ERROR;
					[[fallthrough]];

				default:
					if (occ == OrderConditionComparator::IsTrue || occ == OrderConditionComparator::IsFalse) return CMD_ERROR;
					break;
			}
			break;
		}

		case OT_SLOT: {
			TraceRestrictSlotID data = new_order.GetDestination().ToSlotID();
			if (data != INVALID_TRACE_RESTRICT_SLOT_ID) {
				const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(data);
				if (slot == nullptr || slot->vehicle_type != v->type) return CMD_ERROR;
				if (!slot->IsUsableByOwner(v->owner)) return CMD_ERROR;
			}
			switch (new_order.GetSlotSubType()) {
				case OSST_RELEASE:
				case OSST_TRY_ACQUIRE:
					break;

				default:
					return CMD_ERROR;
			}
			break;
		}

		case OT_SLOT_GROUP: {
			TraceRestrictSlotGroupID data = new_order.GetDestination().ToSlotGroupID();
			if (data != INVALID_TRACE_RESTRICT_SLOT_GROUP) {
				const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(data);
				if (sg == nullptr || sg->vehicle_type != v->type) return CMD_ERROR;
				if (!sg->CompanyCanReferenceSlotGroup(v->owner)) return CMD_ERROR;
			}
			switch (new_order.GetSlotGroupSubType()) {
				case OSGST_RELEASE:
					break;

				default:
					return CMD_ERROR;
			}
			break;
		}

		case OT_COUNTER: {
			TraceRestrictCounterID data = new_order.GetDestination().ToCounterID();
			if (data != INVALID_TRACE_RESTRICT_COUNTER_ID) {
				const TraceRestrictCounter *ctr = TraceRestrictCounter::GetIfValid(data);
				if (ctr == nullptr) return CMD_ERROR;
				if (!ctr->IsUsableByOwner(v->owner)) return CMD_ERROR;
			}
			break;
		}

		case OT_EXECUTE_SCHEDULE: {
			OrderListID target_id = new_order.GetDestination().ToOrderListID();
			if (target_id != OrderListID::Invalid()) {
				const OrderList *target = OrderList::GetIfValid(target_id);
				if (target == nullptr || !target->IsPlayerCreated()) return CMD_ERROR;
				if (!target->IsVisibleToCompany(v->owner)) return CMD_ERROR;
			}
			break;
		}

		case OT_LABEL: {
			switch (new_order.GetLabelSubType()) {
				case OLST_TEXT:
					break;

				case OLST_DEPARTURES_VIA:
				case OLST_DEPARTURES_REMOVE_VIA: {
					const BaseStation *st = BaseStation::GetIfValid(new_order.GetDestination().ToStationID());
					if (st == nullptr) return CMD_ERROR;

					if (st->owner != OWNER_NONE) {
						CommandCost ret = CheckInfraUsageAllowed(v->type, st->owner);
						if (ret.Failed()) return ret;
					}
					break;
				}

				case OLST_ERROR:
					switch (new_order.GetLabelError()) {
						case OrderLabelError::Default:
						case OrderLabelError::ParseError:
							break;
						default:
							return CMD_ERROR;
					}
					break;

				default:
					return CMD_ERROR;
			}
			break;
		}

		case OT_GOTO_COUPLE:
			if (new_order.GetCoupleSpeedComparator(0) > 6 || new_order.GetCoupleSpeedComparator(1) > 6 || new_order.GetCoupleSpeedUnit(0) >= 6 || new_order.GetCoupleSpeedUnit(1) >= 6) return CMD_ERROR;
			break;

		case OT_WAIT_COUPLE:
		case OT_DECOUPLE:
			/* Wait/decouple orders have no destination or flags validation. */
			break;

		default: return CMD_ERROR;
	}

	return CommandCost();
}

static CommandCost CmdInsertOrderIntl(DoCommandFlags flags, Vehicle *v, VehicleOrderID sel_ord, const Order &new_order, CmdInsertOrderIntlFlags insert_flags)
{
	CommandCost ret = PreInsertOrderCheck(v, new_order, insert_flags);
	if (ret.Failed()) return ret;

	if (sel_ord == INVALID_VEH_ORDER_ID) sel_ord = v->GetNumOrders(); // Append to end of list

	if (sel_ord < v->GetNumOrders()) {
		Order *selected_order = v->GetOrder(sel_ord);
		if (selected_order->GetType() == OT_DECOUPLE) sel_ord--;
	}

	if (sel_ord > v->GetNumOrders()) return CMD_ERROR;

	if (v->GetNumOrders() >= MAX_VEH_ORDER_ID) return CommandCost(STR_ERROR_TOO_MANY_ORDERS);
	if (v->orders == nullptr && !OrderList::CanAllocateItem()) return CommandCost(STR_ERROR_NO_MORE_SPACE_FOR_ORDERS);

	if (flags.Test(DoCommandFlag::Execute)) {
		Order order(new_order);
		/* RoRo: a dedicated road vehicle carrier (every cargo part refitted to the "Vehicles" cargo)
		 * defaults newly added station orders to road vehicle transport: load the road vehicles going
		 * to the next stop and unload every road vehicle which wants to get off here. Every other
		 * vehicle keeps the normal-cargo defaults (load/unload if possible, no vehicle transport).
		 * Orders copied from another vehicle already carry their own flags and are left alone. */
		if (order.IsType(OT_GOTO_STATION) && order.GetRVTransportFlags() == 0 && RVTransportVehicleCarriesOnlyVehicles(v)) {
			order.GetRVTransportFlagsRef() = ORVTF_LOAD | ORVTF_UNLOAD;
			order.SetLoadType(OrderLoadType::NoLoad);
			order.SetUnloadType(OrderUnloadType::NoUnload);
		}
		InsertOrder(v, std::move(order), sel_ord);
	}

	CommandCost cost;
	cost.SetResultData(sel_ord);
	return cost;
}

/**
 * Insert a new order but skip the validation.
 * @param v       The vehicle to insert the order to.
 * @param new_o   The new order.
 * @param sel_ord The position the order should be inserted at.
 */
void InsertOrder(Vehicle *v, Order &&new_o, VehicleOrderID sel_ord)
{
	/* Create new order and link in list */
	if (v->orders == nullptr) {
		v->orders = OrderList::Create(std::move(new_o), v);
		v->primary_order = v->orders->index;
	} else {
		v->orders->InsertOrderAt(std::move(new_o), sel_ord);
	}

	Vehicle *u = v->FirstShared();
	DeleteOrderWarnings(u);
	for (; u != nullptr; u = u->NextShared()) {
		assert(v->orders == u->orders);

		/* If there is added an order before the current one, we need
		 * to update the selected order. We do not change implicit/real order indices though.
		 * If the new order is between the current implicit order and real order, the implicit order will
		 * later skip the inserted order. */
		if (sel_ord <= u->cur_real_order_index) {
			uint cur = u->cur_real_order_index + 1;
			/* Check if we don't go out of bound */
			if (cur < u->GetNumOrders()) {
				u->cur_real_order_index = cur;
			}
		}
		if (sel_ord == u->cur_implicit_order_index && u->IsGroundVehicle()) {
			/* We are inserting an order just before the current implicit order.
			 * We do not know whether we will reach current implicit or the newly inserted order first.
			 * So, disable creation of implicit orders until we are on track again. */
			u->GetGroundVehicleFlags().Set(GroundVehicleFlag::SuppressImplicitOrders);
		}
		if (sel_ord <= u->cur_implicit_order_index) {
			uint cur = u->cur_implicit_order_index + 1;
			/* Check if we don't go out of bound */
			if (cur < u->GetNumOrders()) {
				u->cur_implicit_order_index = cur;
			}
		}

		if (u->cur_timetable_order_index != INVALID_VEH_ORDER_ID && sel_ord <= u->cur_timetable_order_index) {
			uint cur = u->cur_timetable_order_index + 1;
			/* Check if we don't go out of bound */
			if (cur < u->GetNumOrders()) {
				u->cur_timetable_order_index = cur;
			}
		}

		/* Unbunching data is no longer valid. */
		u->ResetDepotUnbunching();

		/* Update any possible open window of the vehicle */
		InvalidateVehicleOrder(u, INVALID_VEH_ORDER_ID | (sel_ord << 16));
	}

	/* Keep the resume position of vehicles executing another list but calling
	 * this list home in sync as well. */
	AdjustExecutingResumeIndices(v->orders->index, [&](VehicleOrderID &idx) {
		if (sel_ord <= idx) {
			uint cur = idx + 1;
			/* Check if we don't go out of bound */
			if (cur < v->GetNumOrders()) {
				idx = cur;
			}
		}
	});

	/* As we insert an order, the order to skip to will be 'wrong'. */
	VehicleOrderID cur_order_id = 0;
	if (sel_ord + 1 == v->GetNumOrders() && sel_ord > 0) {
		/* Avoid scanning whole order list for inserts at the end. */
		cur_order_id = sel_ord - 1;
	}
	for (Order *order : v->Orders(cur_order_id)) {
		if (order->IsType(OT_CONDITIONAL)) {
			VehicleOrderID order_id = order->GetConditionSkipToOrder();
			if (order_id >= sel_ord) {
				order->SetConditionSkipToOrder(order_id + 1);
			}
			if (order_id == cur_order_id) {
				order->SetConditionSkipToOrder((order_id + 1) % v->GetNumOrders());
			}
		}
		cur_order_id++;
	}

	/* Make sure to rebuild the whole list */
	InvalidateWindowClassesData(GetWindowClassForVehicleType(v->type));
	InvalidateWindowClassesData(WindowClass::DepartureBoard);
}

/**
 * Declone an order-list
 * @param *dst delete the orders of this vehicle
 * @param flags execution flags
 * @return The command's costs.
 */
static CommandCost DecloneOrder(Vehicle *dst, DoCommandFlags flags)
{
	if (flags.Test(DoCommandFlag::Execute)) {
		/* Clear scheduled dispatch flag if any */
		if (dst->vehicle_flags.Test(VehicleFlag::ScheduledDispatch)) {
			dst->vehicle_flags.Reset(VehicleFlag::ScheduledDispatch);
		}

		DeleteVehicleOrders(dst);
		InvalidateVehicleOrder(dst, VIWD_REMOVE_ALL_ORDERS);
		InvalidateWindowClassesData(GetWindowClassForVehicleType(dst->type));
		InvalidateWindowClassesData(WindowClass::DepartureBoard);
	}
	return CommandCost();
}

/**
 * Get the first cargoID that points to a valid cargo (usually 0)
 */
static CargoType GetFirstValidCargo()
{
	for (CargoType i{}; i < NUM_CARGO; i++) {
		if (CargoSpec::Get(i)->IsValid()) return i;
	}
	/* No cargos defined -> 'Houston, we have a problem!' */
	NOT_REACHED();
}

/**
 * Delete an order from the orders of a vehicle or a player-created order list.
 * @param flags operation to perform
 * @param is_list whether #id refers to an order list instead of a vehicle
 * @param id ID of the vehicle or order list
 * @param sel_ord the order to delete
 * @return the cost of this operation or an error
 */
CommandCost CmdDeleteOrder(DoCommandFlags flags, OrderTargetType target_type, uint32_t id, VehicleOrderID sel_ord)
{
	const bool is_list = target_type == OrderTargetType::OrderList;
	if (is_list) {
		OrderList *ol = GetStandaloneOrderList(id);
		if (ol == nullptr) return CMD_ERROR;

		CommandCost ret = CheckOwnership(ol->GetCompany());
		if (ret.Failed()) return ret;

		/* Selecting past the last order (the 'End of Orders' line) deletes all orders. */
		if (sel_ord >= ol->GetNumOrders()) {
			if (flags.Test(DoCommandFlag::Execute)) {
				while (ol->GetNumOrders() > 0) DeleteOrderFromList(ol, ol->GetNumOrders() - 1);
				InvalidateStandaloneOrderGUIs();
			}
			return CommandCost();
		}
		if (ol->GetOrderAt(sel_ord) == nullptr) return CMD_ERROR;

		/* If the next order is a decouple order, it must be deleted together with this one. */
		Order *next_order = ol->GetOrderAt(sel_ord + 1);
		if (next_order != nullptr && next_order->IsType(OT_DECOUPLE)) {
			CmdDeleteOrder(flags, OrderTargetType::OrderList, id, sel_ord + 1);
		}

		if (flags.Test(DoCommandFlag::Execute)) {
			DeleteOrderFromList(ol, sel_ord);
			InvalidateStandaloneOrderGUIs();
		}
		return CommandCost();
	}

	Vehicle *v = Vehicle::GetIfValid(VehicleID(id));

	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	/* If we did not select an order, we maybe want to de-clone the orders */
	if (sel_ord >= v->GetNumOrders()) return DecloneOrder(v, flags);

	if (v->GetOrder(sel_ord) == nullptr) return CMD_ERROR;

	/* If the next order is a decouple order, it must be deleted together with this one. */
	Order *next_order = v->GetOrder(sel_ord + 1);
	if (next_order != nullptr && next_order->IsType(OT_DECOUPLE)) {
		CmdDeleteOrder(flags, OrderTargetType::Vehicle, v->index.base(), sel_ord + 1);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		DeleteOrder(v, sel_ord);
	}
	return CommandCost();
}

/**
 * Cancel the current loading order of the vehicle as the order was deleted.
 * @param v the vehicle
 */
static void CancelLoadingDueToDeletedOrder(Vehicle *v)
{
	if (v->current_order.IsType(OT_LOADING_ADVANCE)) {
		v->vehicle_flags.Set(VehicleFlag::LoadingFinished);
		return;
	}

	assert(v->current_order.IsType(OT_LOADING));
	/* NON-stop flag is misused to see if a train is in a station that is
	 * on its order list or not */
	v->current_order.SetNonStopType(ONSF_STOP_EVERYWHERE);
	/* When full loading, "cancel" that order so the vehicle doesn't
	 * stay indefinitely at this station anymore. */
	if (v->current_order.IsFullLoadOrder()) v->current_order.SetLoadType(OrderLoadType::LoadIfPossible);
}

/**
 * Delete an order but skip the parameter validation.
 * @param v       The vehicle to delete the order from.
 * @param sel_ord The id of the order to be deleted.
 */
void DeleteOrder(Vehicle *v, VehicleOrderID sel_ord)
{
	DeleteOrderWarnings(v->FirstShared());
	DeleteOrderFromList(v->orders, sel_ord);

	InvalidateWindowClassesData(GetWindowClassForVehicleType(v->type));
	InvalidateWindowClassesData(WindowClass::DepartureBoard);
}

/**
 * Goto order of order-list.
 * @param flags operation to perform
 * @param veh_id The ID of the vehicle which order is skipped
 * @param sel_ord the selected order to which we want to skip
 * @return the cost of this operation or an error
 */
CommandCost CmdSkipToOrder(DoCommandFlags flags, VehicleID veh_id, VehicleOrderID sel_ord)
{
	Vehicle *v = Vehicle::GetIfValid(veh_id);
	if (v != nullptr && v->IsInExternalTrip()) return CommandCost(STR_EXTERNAL_TRIP_LOCKED);

	if (v != nullptr) {
		/* Skip decouple orders when skipping to an order. */
		Order *order = v->GetOrder(sel_ord);
		if (order != nullptr && order->GetType() == OT_DECOUPLE) sel_ord = (sel_ord + 1) % v->GetNumOrders();
	}

	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle() || sel_ord == v->cur_implicit_order_index || sel_ord >= v->GetNumOrders() || v->GetNumOrders() < 2) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		const OrderListID selected_list = v->orders->index;
		const bool was_loading = v->current_order.IsAnyLoadingType();
		if (was_loading) v->LeaveStation();
		CancelSkippedPassengerCalls(*v, sel_ord, was_loading);
		if (v->current_order.IsType(OT_WAITING)) v->HandleWaiting(true);

		if (v->type == VehicleType::Train) {
			for (Train *u = Train::From(v); u != nullptr; u = u->Next()) {
				u->flags.Reset(VehicleRailFlag::BeyondPlatformEnd);
			}
		}

		/* Ending the wait can finish an executed schedule. The selection is
		 * an index into the old list, not the home list; keep the normal resume
		 * position (including its timetable index) if the list changed. */
		if (v->orders != nullptr && v->orders->index == selected_list) {
			v->cur_implicit_order_index = v->cur_real_order_index = sel_ord;
			v->UpdateRealOrderIndex();
			v->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
		}

		/* Unbunching data is no longer valid. */
		v->ResetDepotUnbunching();

		InvalidateVehicleOrder(v, VIWD_MODIFY_ORDERS);

		v->StopSeparation();

		/* We have an aircraft/ship, they have a mini-schedule, so update them all */
		if (v->type == VehicleType::Aircraft || v->type == VehicleType::Ship) DirtyVehicleListWindowForVehicle(v);
	}

	return CommandCost();
}

/**
 * Stop executing the assigned schedule immediately and return to the vehicle's
 * own order list, without waiting for the current pass of the schedule to end.
 * @param flags operation to perform
 * @param veh the vehicle to exit the schedule for
 * @return the cost of this operation or an error
 */
CommandCost CmdExitExecuteSchedule(DoCommandFlags flags, VehicleID veh)
{
	Vehicle *v = Vehicle::GetIfValid(veh);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	if (!v->IsExecutingSchedule()) return CMD_ERROR;

	if (flags.Test(DoCommandFlag::Execute)) {
		/* If the vehicle is loading at a station of the executed schedule,
		 * start departing before switching back to its own orders. */
		if (v->current_order.IsAnyLoadingType()) v->LeaveStation();

		v->ReturnFromExecuteSchedule();

		InvalidateVehicleOrder(v, VIWD_MODIFY_ORDERS);

		/* We have an aircraft/ship, they have a mini-schedule, so update them all */
		if (v->type == VehicleType::Aircraft || v->type == VehicleType::Ship) DirtyVehicleListWindowForVehicle(v);
	}

	return CommandCost();
}

/**
 * Move an order inside the orderlist
 * @param flags operation to perform
 * @param flags operation to perform
 * @param is_list whether #id refers to an order list instead of a vehicle
 * @param id ID of the vehicle or order list
 * @param moving_order the order to move
 * @param target_order the target order
 * @param count the number of orders to move
 * @return the cost of this operation or an error
 * @note The target order will move one place down in the orderlist
 *  if you move the order upwards else it'll move it one place down
 */
CommandCost CmdMoveOrder(DoCommandFlags flags, OrderTargetType target_type, uint32_t id, VehicleOrderID moving_order, VehicleOrderID target_order, uint16_t count)
{
	const bool is_list = target_type == OrderTargetType::OrderList;
	OrderList *ol = nullptr;
	Vehicle *v = nullptr;
	if (is_list) {
		ol = GetStandaloneOrderList(id);
		if (ol == nullptr) return CMD_ERROR;
	} else {
		v = Vehicle::GetIfValid(VehicleID(id));
		if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;
	}

	auto get_order = [&](VehicleOrderID pos) -> const Order * {
		return v != nullptr ? v->GetOrder(pos) : ol->GetOrderAt(pos);
	};

	CommandCost ret = CheckOwnership(v != nullptr ? v->owner : ol->GetCompany());
	if (ret.Failed()) return ret;

	const VehicleOrderID order_count = v != nullptr ? v->GetNumOrders() : ol->GetNumOrders();

	/* Don't make senseless movements */
	if (count == 0 || order_count <= 1 || moving_order >= order_count || target_order >= order_count || moving_order == target_order) return CMD_ERROR;

	if (moving_order < target_order) {
		if (target_order < moving_order + count) return CMD_ERROR;
	} else {
		if (moving_order + count > order_count) return CMD_ERROR;
	}

	/* Decouple orders are bound to the order before them, so they cannot be moved. */
	const Order *moving_one = get_order(moving_order);
	if (moving_one == nullptr || moving_one->IsType(OT_DECOUPLE)) return CMD_ERROR;
	const Order *after_moving_one = get_order(moving_order + 1);
	if (after_moving_one != nullptr && after_moving_one->IsType(OT_DECOUPLE)) return CMD_ERROR;
	const Order *target_one = get_order(moving_order > target_order ? target_order : target_order + 1);
	if (target_one != nullptr && target_one->IsType(OT_DECOUPLE)) return CMD_ERROR;

	if (flags.Test(DoCommandFlag::Execute)) {
		(v != nullptr ? v->orders : ol)->MoveOrders(moving_order, target_order, count);

		if (is_list) {
			/* As we move an order, the order to skip to will be 'wrong'. */
			for (Order *order : ol->Orders()) {
				if (order->IsType(OT_CONDITIONAL)) {
					VehicleOrderID idx = order->GetConditionSkipToOrder();
					if (idx >= order_count) continue;
					if (idx >= moving_order && idx < moving_order + count) order->SetConditionSkipToOrder(target_order + (idx - moving_order));
					else if (idx > moving_order && idx <= target_order) order->SetConditionSkipToOrder(idx - count);
					else if (idx < moving_order && idx >= target_order) order->SetConditionSkipToOrder(idx + count);
				}
			}

			/* Update the order indices of the vehicles following the list and the
			 * resume positions of vehicles executing another list but calling this
			 * list home. */
			auto adjust_order_idx = [&](VehicleOrderID idx) -> VehicleOrderID {
				if (idx >= order_count) return idx;
				if (idx >= moving_order && idx < moving_order + count) return target_order + (idx - moving_order);
				if (idx > moving_order && idx <= target_order) return idx - count;
				if (idx < moving_order && idx >= target_order) return idx + count;
				return idx;
			};
			for (Vehicle *u = ol->GetFirstSharedVehicle(); u != nullptr; u = u->NextShared()) {
				u->cur_real_order_index = adjust_order_idx(u->cur_real_order_index);
				u->cur_implicit_order_index = adjust_order_idx(u->cur_implicit_order_index);
				u->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
				u->ResetDepotUnbunching();
				InvalidateVehicleOrderOnMove(u, moving_order, target_order, count);
			}
			AdjustExecutingResumeIndices(ol->index, [&](VehicleOrderID &idx) {
				idx = adjust_order_idx(idx);
			});

			InvalidateStandaloneOrderGUIs();
			return CommandCost();
		}

		/* Update shared list */
		Vehicle *u = v->FirstShared();

		DeleteOrderWarnings(u);

		auto adjust_order_idx = [&](VehicleOrderID idx) -> VehicleOrderID {
			if (idx >= order_count) return idx;
			if (idx >= moving_order && idx < moving_order + count) return target_order + (idx - moving_order);
			if (idx > moving_order && idx <= target_order) return idx - count;
			if (idx < moving_order && idx >= target_order) return idx + count;
			return idx;
		};

		for (; u != nullptr; u = u->NextShared()) {
			/* Update the current order.
			 * There are multiple ways to move orders, which result in cur_implicit_order_index
			 * and cur_real_order_index to not longer make any sense. E.g. moving another
			 * real order between them.
			 *
			 * Basically one could choose to preserve either of them, but not both.
			 * While both ways are suitable in this or that case from a human point of view, neither
			 * of them makes really sense.
			 * However, from an AI point of view, preserving cur_real_order_index is the most
			 * predictable and transparent behaviour.
			 *
			 * With that decision it basically does not matter what we do to cur_implicit_order_index.
			 * If we change orders between the implicit- and real-index, the implicit orders are mostly likely
			 * completely out-dated anyway. So, keep it simple and just keep cur_implicit_order_index as well.
			 * The worst which can happen is that a lot of implicit orders are removed when reaching current_order.
			 */
			u->cur_real_order_index = adjust_order_idx(u->cur_real_order_index);
			u->cur_implicit_order_index = adjust_order_idx(u->cur_implicit_order_index);

			/* Unbunching data is no longer valid. */
			u->ResetDepotUnbunching();


			u->cur_timetable_order_index = INVALID_VEH_ORDER_ID;

			assert(v->orders == u->orders);
			/* Update any possible open window of the vehicle */
			InvalidateVehicleOrderOnMove(u, moving_order, target_order, count);
		}

		/* Keep the resume position of vehicles executing another list but calling
		 * this list home in sync as well. */
		AdjustExecutingResumeIndices(v->orders->index, [&](VehicleOrderID &idx) {
			idx = adjust_order_idx(idx);
		});

		/* As we move an order, the order to skip to will be 'wrong'. */
		for (Order *order : v->Orders()) {
			if (order->IsType(OT_CONDITIONAL)) {
				order->SetConditionSkipToOrder(adjust_order_idx(order->GetConditionSkipToOrder()));
			}
		}

		/* Make sure to rebuild the whole list */
		InvalidateWindowClassesData(GetWindowClassForVehicleType(v->type));
		InvalidateWindowClassesData(WindowClass::DepartureBoard);
	}

	return CommandCost();
}

static void AdjustTravelAfterOrderReverse(std::span<Order> orders)
{
	auto is_usable = [](const Order &o) -> bool {
		if (o.HasNoTimetableTimes()) return false;
		if (o.IsType(OT_CONDITIONAL)) return false;
		if (o.IsType(OT_GOTO_DEPOT) && o.GetDepotOrderType().Test(OrderDepotTypeFlag::Service)) return false;
		return true;
	};

	struct TravelInfo {
		TimetableTicks travel_time;
		bool travel_timetabled;
		bool travel_fixed;
		uint16_t max_speed;

		void Read(const Order &o)
		{
			this->travel_time = o.GetTravelTime();
			this->travel_timetabled = o.IsTravelTimetabled();
			this->travel_fixed = o.IsTravelFixed();
			this->max_speed = o.GetMaxSpeed();
		}

		void Write(Order &o) const
		{
			o.SetTravelTime(this->travel_time);
			o.SetTravelTimetabled(this->travel_timetabled);
			o.SetTravelFixed(this->travel_fixed);
			o.SetMaxSpeed(this->max_speed);
		}
	};

	TravelInfo tail_info{};
	const Order *tail = nullptr;
	Order *head = nullptr;
	/* Iterate from tail to head, shuffle travel info by one place in head to tail direction. */
	for (Order &o : std::views::reverse(orders)) {
		if (!is_usable(o)) continue;
		if (tail == nullptr) {
			tail = &o;
			tail_info.Read(o);
		}
		if (head != nullptr) {
			TravelInfo info{};
			info.Read(o);
			info.Write(*head);
		}
		head = &o;
	}
	if (head != nullptr && head != tail) {
		/* tail_info contains that state of tail before it was overwritten, write it to the end head (first usable order). */
		tail_info.Write(*head);
	}
}

/**
 * Reverse an orderlist
 * @param flags operation to perform
 * @param veh the ID of the vehicle
 * @param op operation to perform
 * @return the cost of this operation or an error
 */
CommandCost CmdReverseOrderList(DoCommandFlags flags, VehicleID veh, ReverseOrderOperation op)
{
	Vehicle *v = Vehicle::GetIfValid(veh);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	/* A decouple order is bound to the station order before it; the two form
	 * an inseparable pair whenever the list is reordered or copied. */
	auto is_station_with_decouple = [](const Order &o) {
		return o.IsType(OT_GOTO_STATION) && o.GetDecouple() == ODF_DECOUPLE;
	};

	switch (op) {
		case ReverseOrderOperation::Reverse: {
			VehicleOrderID order_count = v->GetNumOrders();
			if (order_count < 2) return CMD_ERROR;
			if (flags.Test(DoCommandFlag::Execute)) {
				/* Reversing the list would put the decouple ahead of its station.
				 * Pairs are reversed as one unit: the pair members keep the
				 * positions a plain reversal would give them, only their internal
				 * order is restored. */
				std::vector<VehicleOrderID> remap(order_count);
				for (VehicleOrderID k = 0; k < order_count; ++k) remap[k] = (order_count - 1) - k;
				for (VehicleOrderID k = 0; k + 1 < order_count; ++k) {
					if (is_station_with_decouple(*v->GetOrder(k)) && v->GetOrder(k + 1)->IsType(OT_DECOUPLE)) {
						remap[k] = (order_count - 2) - k;
						remap[k + 1] = (order_count - 1) - k;
					}
				}

				auto map_order_id = [&](VehicleOrderID idx) -> VehicleOrderID {
					if (idx == INVALID_VEH_ORDER_ID) return idx;
					return remap[idx];
				};

				std::vector<Order> &orders = v->orders->GetOrderVector();
				std::reverse(orders.begin(), orders.end());
				for (size_t j = 0; j + 1 < orders.size(); ++j) {
					if (orders[j].IsType(OT_DECOUPLE) && is_station_with_decouple(orders[j + 1])) {
						std::swap(orders[j], orders[j + 1]);
						++j;
					}
				}
				AdjustTravelAfterOrderReverse(orders);

				/* As we move an order, the order to skip to will be 'wrong'. */
				for (Order &order : orders) {
					if (order.IsType(OT_CONDITIONAL)) {
						order.SetConditionSkipToOrder(map_order_id(order.GetConditionSkipToOrder()));
					}
				}

				/* Update shared list */
				Vehicle *u = v->FirstShared();
				DeleteOrderWarnings(u);
				for (; u != nullptr; u = u->NextShared()) {
					u->cur_real_order_index = map_order_id(u->cur_real_order_index);
					u->cur_implicit_order_index = map_order_id(u->cur_implicit_order_index);
					u->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
					u->ResetDepotUnbunching();
					InvalidateVehicleOrder(u, VIWD_REMOVE_ALL_ORDERS); // All orders have moved/been modified, deselect
				}

				/* Keep the resume position of vehicles executing another list but
				 * calling this list home in sync as well. */
				AdjustExecutingResumeIndices(v->orders->index, [&](VehicleOrderID &idx) {
					idx = map_order_id(idx);
				});
			}
			break;
		}

		case ReverseOrderOperation::AppendReversed: {
			const uint order_count = v->GetNumOrders();
			if (order_count < 3) return CMD_ERROR;
			const uint max_order = order_count - 1;
			if (((order_count * 2) - 2) > MAX_VEH_ORDER_ID) return CommandCost(STR_ERROR_TOO_MANY_ORDERS);
			for (uint i = 0; i < order_count; i++) {
				const Order *o = v->GetOrder(i);
				if (o->IsType(OT_CONDITIONAL)) return CMD_ERROR;
				if (i >= 1 && i < max_order && o->IsType(OT_GOTO_DEPOT) && o->GetDepotActionType() & ODATFB_UNBUNCH) {
					return CommandCost(STR_ERROR_UNBUNCHING_ONLY_ONE_ALLOWED);
				}
			}
			for (int i = static_cast<int>(max_order) - 1; i >= 1; i--) {
				/* A decouple order is bound to the station order before it. Copy
				 * a pair as one unit so the appended block keeps the decouple
				 * after its station; skip a decouple order whose station lies
				 * outside the copied range, and strip the decouple flag from a
				 * station whose decouple order is outside it. */
				if (v->GetOrder(i)->IsType(OT_DECOUPLE) && i >= 2 &&
						is_station_with_decouple(*v->GetOrder(i - 1))) {
					Order station_copy(*v->GetOrder(i - 1));
					CommandCost ret = PreInsertOrderCheck(v, station_copy, {CmdInsertOrderIntlFlag::AllowLoadByCargoType, CmdInsertOrderIntlFlag::NoUnbunchChecks});
					if (ret.Failed()) return ret;
					Order decouple_copy(*v->GetOrder(i));
					ret = PreInsertOrderCheck(v, decouple_copy, {CmdInsertOrderIntlFlag::AllowLoadByCargoType, CmdInsertOrderIntlFlag::NoUnbunchChecks});
					if (ret.Failed()) return ret;
					if (flags.Test(DoCommandFlag::Execute)) {
						v->orders->InsertOrderAt(std::move(station_copy), v->GetNumOrders());
						v->orders->InsertOrderAt(std::move(decouple_copy), v->GetNumOrders());
					}
					i--;
					continue;
				}
				if (v->GetOrder(i)->IsType(OT_DECOUPLE) && i == 1) continue;
				Order new_order(*v->GetOrder(i));
				if (i == static_cast<int>(max_order) - 1 && is_station_with_decouple(new_order)) {
					new_order.SetDecouple(ODF_NOTHING);
					new_order.SetNumDecouple(0);
				}
				CommandCost ret = PreInsertOrderCheck(v, new_order, {CmdInsertOrderIntlFlag::AllowLoadByCargoType, CmdInsertOrderIntlFlag::NoUnbunchChecks});
				if (ret.Failed()) return ret;

				if (flags.Test(DoCommandFlag::Execute)) v->orders->InsertOrderAt(std::move(new_order), v->GetNumOrders());
			}
			if (flags.Test(DoCommandFlag::Execute)) {
				std::vector<Order> &orders = v->orders->GetOrderVector();
				AdjustTravelAfterOrderReverse(std::span<Order>(orders).subspan(order_count));

				Vehicle *u = v->FirstShared();
				DeleteOrderWarnings(u);
				for (; u != nullptr; u = u->NextShared()) {
					u->ResetDepotUnbunching();
					InvalidateVehicleOrder(u, VIWD_MODIFY_ORDERS);
				}
			}
			break;
		}

		default:
			return CMD_ERROR;
	}

	return CommandCost();
}

/** Does this modification change one of the road vehicle transport fields of an order? */
static bool IsRVTransportOrderModify(ModifyOrderFlags mof)
{
	return mof == MOF_RV_TRANSPORT || mof == MOF_RV_LOAD_STATE || mof == MOF_RV_CARGO_MODE ||
			mof == MOF_RV_MIN_WAIT || mof == MOF_RV_SLOT || mof == MOF_RV_SLOT_GROUP || mof == MOF_RV_GROUP || mof == MOF_RV_MAX;
}

/**
 * Modify an order in the orderlist of a vehicle.
 * @param flags operation to perform
 * @param veh ID of the vehicle
 * @param sel_ord the selected order (if any). If the last order is given,
 *                the order will be inserted before that one
 *                the maximum vehicle order id is 254.
 * @param mof what data to modify (@see ModifyOrderFlags)
 * @param data the data to modify
 * @param cargo_id Cargo type, or the captured velocity unit code (0..5) for MOF_COUPLE_SPEED_VALUE1/2
 * @param text for MOF_LABEL_TEXT and MOF_COUPLE_SERVICE_NUMBER
 * @return the cost of this operation or an error
 */
CommandCost CmdModifyOrder(DoCommandFlags flags, OrderTargetType target_type, uint32_t id, VehicleOrderID sel_ord, ModifyOrderFlags mof, uint16_t data, CargoType cargo_id, const std::string &text)
{
	const bool is_list = target_type == OrderTargetType::OrderList;

	if (mof >= MOF_END) return CMD_ERROR;

	if (mof != MOF_LABEL_TEXT && mof != MOF_COUPLE_SERVICE_NUMBER && !text.empty()) return CMD_ERROR;

	OrderList *ol = nullptr;
	Vehicle *v = nullptr;
	if (is_list) {
		ol = GetStandaloneOrderList(id);
		if (ol == nullptr) return CMD_ERROR;
	} else {
		v = Vehicle::GetIfValid(VehicleID(id));
		if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;
	}

	Owner target_owner = is_list ? ol->GetCompany() : v->owner;

	CommandCost ret = CheckOwnership(target_owner);
	if (ret.Failed()) return ret;

	/* Is it a valid order? */
	if (!is_list) ol = v->orders;
	if (ol == nullptr || sel_ord >= ol->GetNumOrders()) return CMD_ERROR;

	Order *order = ol->GetOrderAt(sel_ord);
	assert(order != nullptr);

	/* Dispatch nested order commands to the same target mode as this command. */
	auto insert_order_cmd = [&](DoCommandFlags cmd_flags, VehicleOrderID pos, const Order &new_o) {
		return is_list ? CmdInsertOrder(cmd_flags, InsertOrderCmdData(ol->index, pos, new_o)) :
				CmdInsertOrder(cmd_flags, InsertOrderCmdData(v->index, pos, new_o));
	};
	auto change_timetable_cmd = [&](VehicleOrderID pos, ModifyTimetableFlags mtf2, uint32_t data2, ModifyTimetableCtrlFlags ctrl2) {
		if (is_list) {
			CmdChangeTimetable(flags, OrderTargetType::OrderList, id, pos, mtf2, data2, ctrl2);
		} else {
			Command<Commands::ChangeTimetable>::Do(flags, OrderTargetType::Vehicle, v->index.base(), pos, mtf2, data2, ctrl2);
		}
	};

	if (mof == MOF_COLOUR) {
		if (order->GetType() == OT_IMPLICIT) return CMD_ERROR;
	} else {
		switch (order->GetType()) {
			case OT_GOTO_STATION:
				if (order->IsExternalFlightOrder() && (mof == MOF_EXTERNAL_RETURN_DEPOT || mof == MOF_EXTERNAL_FLIGHT_CITY)) break;
				if (mof != MOF_NON_STOP && mof != MOF_STOP_LOCATION && mof != MOF_UNLOAD && mof != MOF_LOAD && mof != MOF_CARGO_TYPE_UNLOAD && mof != MOF_CARGO_TYPE_LOAD && mof != MOF_RV_TRAVEL_DIR && mof != MOF_DECOUPLE
						&& !IsRVTransportOrderModify(mof)) return CMD_ERROR;
				break;

			case OT_GOTO_DEPOT:
				if (mof != MOF_NON_STOP && mof != MOF_DEPOT_ACTION && mof != MOF_EXTERNAL_RETURN_DEPOT &&
						!(order->IsExternalTripOrder() && (mof == MOF_LOAD || mof == MOF_UNLOAD || mof == MOF_CARGO_TYPE_LOAD || mof == MOF_CARGO_TYPE_UNLOAD))) return CMD_ERROR;
				break;

			case OT_GOTO_WAYPOINT:
				if (mof != MOF_NON_STOP && mof != MOF_WAYPOINT_FLAGS && mof != MOF_RV_TRAVEL_DIR) return CMD_ERROR;
				break;

			case OT_CONDITIONAL:
				if (mof != MOF_COND_VARIABLE && mof != MOF_COND_COMPARATOR && mof != MOF_COND_VALUE && mof != MOF_COND_VALUE_2 && mof != MOF_COND_VALUE_3 && mof != MOF_COND_VALUE_4 && mof != MOF_COND_DESTINATION && mof != MOF_COND_STATION_ID) return CMD_ERROR;
				break;

			case OT_GOTO_COUPLE:
				if (mof != MOF_COUPLE_LOAD && mof != MOF_COUPLE_CARGO && mof != MOF_COUPLE_VALUE && mof != MOF_COUPLE_SLOT && mof != MOF_COUPLE_SLOT_GROUP && mof != MOF_COUPLE_GROUP && mof != MOF_COUPLE_STATION && mof != MOF_COUPLE_USE_WAITING_SCHEDULE && mof != MOF_COUPLE_CHECK_POINT && mof != MOF_COUPLE_REJECT_SLOWER && mof != MOF_COUPLE_REJECT_FASTER
						&& mof != MOF_COUPLE_SPEED_COMPARATOR1 && mof != MOF_COUPLE_SPEED_COMPARATOR2 && mof != MOF_COUPLE_SPEED_VALUE1 && mof != MOF_COUPLE_SPEED_VALUE2
						&& mof != MOF_COUPLE_SPEED_MIN_MODE && mof != MOF_COUPLE_SPEED_MAX_MODE
						&& mof != MOF_COUPLE_SERVICE_NUMBER) return CMD_ERROR;
				break;

			case OT_WAIT_COUPLE:
				if (mof != MOF_WAIT_COUPLE_STATION && mof != MOF_WAIT_COUPLE_TRACTION && mof != MOF_WAIT_COUPLE_COMPANY && mof != MOF_WAIT_COUPLE_SLOT
						&& mof != MOF_WAIT_COUPLE_PARTNER_SLOT && mof != MOF_WAIT_COUPLE_PARTNER_SLOT_GROUP && mof != MOF_WAIT_COUPLE_PARTNER_GROUP
						&& mof != MOF_WAIT_COUPLE_POWER_MODE && mof != MOF_WAIT_COUPLE_POWER_VALUE && mof != MOF_WAIT_COUPLE_SPLIT_PARTNER) return CMD_ERROR;
				break;

			case OT_DECOUPLE:
				if (mof != MOF_FIRST_ORDERS && mof != MOF_SECOND_ORDERS && mof != MOF_DECOUPLE_VALUE && mof != MOF_DECOUPLE_FIRST_SCHEDULE && mof != MOF_DECOUPLE_SECOND_SCHEDULE && mof != MOF_DECOUPLE_FIRST_LOAD_SCHEDULE && mof != MOF_DECOUPLE_SECOND_LOAD_SCHEDULE
						&& mof != MOF_DECOUPLE_FIRST_SAME_DIR && mof != MOF_DECOUPLE_SECOND_SAME_DIR
						&& mof != MOF_DECOUPLE_FIRST_KEEP_LATENESS && mof != MOF_DECOUPLE_SECOND_KEEP_LATENESS) return CMD_ERROR;
				break;

			case OT_SLOT:
				if (mof != MOF_SLOT) return CMD_ERROR;
				break;

			case OT_SLOT_GROUP:
				if (mof != MOF_SLOT_GROUP) return CMD_ERROR;
				break;

			case OT_COUNTER:
				if (mof != MOF_COUNTER_ID && mof != MOF_COUNTER_OP && mof != MOF_COUNTER_VALUE) return CMD_ERROR;
				break;

			case OT_EXECUTE_SCHEDULE:
				if (mof != MOF_EXECUTE_SCHEDULE) return CMD_ERROR;
				break;

			case OT_LABEL:
				if (order->GetLabelSubType() == OLST_TEXT) {
					if (mof != MOF_LABEL_TEXT) return CMD_ERROR;
				} else if (IsDeparturesOrderLabelSubType(order->GetLabelSubType())) {
					if (mof != MOF_DEPARTURES_SUBTYPE) return CMD_ERROR;
				} else {
					return CMD_ERROR;
				}
				break;

			default:
				return CMD_ERROR;
		}
	}

	switch (mof) {
		default: NOT_REACHED();

		case MOF_NON_STOP:
			if (!is_list && !v->IsGroundVehicle()) return CMD_ERROR;
			if (data >= ONSF_END) return CMD_ERROR;
			if ((data & ONSF_NO_STOP_AT_DESTINATION_STATION) && order->IsType(OT_GOTO_DEPOT)) return CMD_ERROR;
			if (data == order->GetNonStopType()) return CommandCost();
			if (!is_list && _settings_game.order.nonstop_only && !(data & ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS) && v->IsGroundVehicle()) return CMD_ERROR;
			break;

		case MOF_STOP_LOCATION:
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (data >= to_underlying(OrderStopLocation::End)) return CMD_ERROR;
			break;

		case MOF_CARGO_TYPE_UNLOAD:
			if (cargo_id >= NUM_CARGO && cargo_id != INVALID_CARGO) return CMD_ERROR;
			if (data == to_underlying(OrderUnloadType::CargoTypeUnload)) return CMD_ERROR;
			/* FALL THROUGH */
		case MOF_UNLOAD: {
			if (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) return CMD_ERROR;

			OrderUnloadType unload_type = static_cast<OrderUnloadType>(data);
			if (order->IsExternalTripOrder() && (unload_type == OrderUnloadType::Transfer || unload_type == OrderUnloadType::Unload)) return CommandCost(STR_EXTERNAL_NO_TRANSFER);
			if (unload_type == order->GetUnloadType()) return CMD_ERROR;

			/* Test for invalid types. */
			switch (unload_type) {
				case OrderUnloadType::UnloadIfPossible:
				case OrderUnloadType::Unload:
				case OrderUnloadType::Transfer:
				case OrderUnloadType::NoUnload:
				case OrderUnloadType::CargoTypeUnload:
					break;

				default: return CMD_ERROR;
			}
			break;
		}

		case MOF_CARGO_TYPE_LOAD:
			if (cargo_id >= NUM_CARGO && cargo_id != INVALID_CARGO) return CMD_ERROR;
			if (data == to_underlying(OrderLoadType::CargoTypeLoad) || data == to_underlying(OrderLoadType::FullLoadAny)) return CMD_ERROR;
			/* FALL THROUGH */
		case MOF_LOAD:
			if (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) return CMD_ERROR;
			if ((data > to_underlying(OrderLoadType::NoLoad) && data != to_underlying(OrderLoadType::CargoTypeLoad)) || data == 1) return CMD_ERROR;
			if (data == to_underlying(order->GetLoadType())) return CommandCost();
			if (IsFullLoadOrderLoadType(static_cast<OrderLoadType>(data)) &&
					(is_list ? StandaloneHasUnbunchingOrder(ol) : v->HasUnbunchingOrder())) return CommandCost(STR_ERROR_UNBUNCHING_NO_FULL_LOAD);
			break;

		case MOF_RV_TRANSPORT:
			/* Road vehicle transport (RoRo): only meaningful for station orders, value = load/unload/match flags. */
			if (!order->IsType(OT_GOTO_STATION)) return CommandCost(STR_ERROR_RV_TRANSPORT_STATION_ORDER_ONLY);
			if ((data & ~(ORVTF_LOAD | ORVTF_UNLOAD | ORVTF_MATCH_DEST | ORVTF_WAIT | ORVTF_UNLOAD_ALL |
					ORVTF_OWN_WAIT | ORVTF_OWN_UNLOAD)) != 0) return CMD_ERROR;
			break;

		case MOF_RV_LOAD_STATE:
			/* RoRo selection criterion: load state of a candidate road vehicle. */
			if (!order->IsType(OT_GOTO_STATION)) return CommandCost(STR_ERROR_RV_TRANSPORT_STATION_ORDER_ONLY);
			if (data > RVTLS_FULL) return CMD_ERROR;
			break;

		case MOF_RV_CARGO_MODE:
			/* RoRo selection criterion: cargo of a candidate road vehicle; the cargo itself is passed along. */
			if (!order->IsType(OT_GOTO_STATION)) return CommandCost(STR_ERROR_RV_TRANSPORT_STATION_ORDER_ONLY);
			if (data > RVTC_IS_CARRYING) return CMD_ERROR;
			if (data != RVTC_ANY && !IsValidCargoType(cargo_id)) return CMD_ERROR;
			break;

		case MOF_RV_MIN_WAIT:
			/* RoRo selection criterion: minimum waiting time of a candidate road vehicle (in days). */
			if (!order->IsType(OT_GOTO_STATION)) return CommandCost(STR_ERROR_RV_TRANSPORT_STATION_ORDER_ONLY);
			break;

		case MOF_RV_MAX:
			/* RoRo: most road vehicles to load in one visit (0 = no limit). */
			if (!order->IsType(OT_GOTO_STATION)) return CommandCost(STR_ERROR_RV_TRANSPORT_STATION_ORDER_ONLY);
			if (data > 0xFF) return CMD_ERROR;
			break;

		case MOF_RV_SLOT: {
			/* RoRo selection criterion: trace restrict slot the candidate must hold (slot id + 1, 0 = any).
			 * Any slot type is accepted: the occupant check is vehicle type agnostic. */
			if (!order->IsType(OT_GOTO_STATION)) return CommandCost(STR_ERROR_RV_TRANSPORT_STATION_ORDER_ONLY);
			if (data != 0 && TraceRestrictSlot::GetIfValid(TraceRestrictSlotID{static_cast<uint16_t>(data - 1)}) == nullptr) return CMD_ERROR;
			break;
		}

		case MOF_RV_SLOT_GROUP: {
			/* RoRo selection criterion: trace restrict slot group the candidate must hold a slot of (group id + 1, 0 = any).
			 * The candidate can be a road vehicle or a train, so only those group types are accepted. */
			if (!order->IsType(OT_GOTO_STATION)) return CommandCost(STR_ERROR_RV_TRANSPORT_STATION_ORDER_ONLY);
			if (data != 0) {
				const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(data - 1);
				if (sg == nullptr || (sg->vehicle_type != VehicleType::Road && sg->vehicle_type != VehicleType::Train)) return CMD_ERROR;
				if (!sg->CompanyCanReferenceSlotGroup(target_owner)) return CMD_ERROR;
			}
			break;
		}

		case MOF_RV_GROUP: {
			/* RoRo selection criterion: vehicle group the candidate must belong to (group id + 1, 0 = any).
			 * The candidate can be a road vehicle or a train, so only those group types are accepted. */
			if (!order->IsType(OT_GOTO_STATION)) return CommandCost(STR_ERROR_RV_TRANSPORT_STATION_ORDER_ONLY);
			if (data != 0) {
				const Group *g = Group::GetIfValid(data - 1);
				if (g == nullptr || (g->vehicle_type != VehicleType::Road && g->vehicle_type != VehicleType::Train)) return CMD_ERROR;
				if (g->owner != target_owner) return CMD_ERROR;
			}
			break;
		}

		case MOF_DEPOT_ACTION:
			if (data >= DA_END) return CMD_ERROR;
			if (data == DA_EXTERNAL) {
				const Depot *portal = Depot::GetIfValid(order->GetDestination().ToDepotID());
				if (!_settings_game.vehicle.external_connections || (!is_list && v->type != VehicleType::Train && v->type != VehicleType::Road && v->type != VehicleType::Ship) ||
						(order->GetDepotActionType() & ODATFB_NEAREST_DEPOT) || portal == nullptr || !Vehicle::IsExternalPortal(portal->xy)) return CommandCost(STR_EXTERNAL_TRIP_INVALID_PORTAL);
			}

			/* Check if we are allowed to add unbunching. We are always allowed to remove it. */
			if (data == DA_UNBUNCH) {
				/* Only one unbunching order is allowed in the orders. If this order already has an unbunching action, no error is needed. */
				if ((is_list ? StandaloneHasUnbunchingOrder(ol) : v->HasUnbunchingOrder()) && !(order->GetDepotActionType() & ODATFB_UNBUNCH)) return CommandCost(STR_ERROR_UNBUNCHING_ONLY_ONE_ALLOWED);

				if (!is_list && v->vehicle_flags.Test(VehicleFlag::ScheduledDispatch)) return CommandCost(STR_ERROR_UNBUNCHING_NO_UNBUNCHING_SCHED_DISPATCH);
				if (!is_list && v->vehicle_flags.Test(VehicleFlag::TimetableSeparation)) return CommandCost(STR_ERROR_UNBUNCHING_NO_UNBUNCHING_AUTO_SEPARATION);

				/* We don't allow unbunching if there is a conditional order. */
				if (is_list ? StandaloneHasConditionalOrder(ol) : v->HasConditionalOrder()) return CommandCost(STR_ERROR_UNBUNCHING_NO_UNBUNCHING_CONDITIONAL);
				/* We don't allow unbunching if there is a full load order. */
				if (is_list ? StandaloneHasFullLoadOrder(ol) : v->HasFullLoadOrder()) return CommandCost(STR_ERROR_UNBUNCHING_NO_UNBUNCHING_FULL_LOAD);
			}
			break;

		case MOF_COND_VARIABLE: {
			OrderConditionVariable cond_variable = static_cast<OrderConditionVariable>(data);
			if (cond_variable >= OrderConditionVariable::End) return CMD_ERROR;
			if ((cond_variable == OrderConditionVariable::FreePlatforms || cond_variable == OrderConditionVariable::DrivingBackwards || cond_variable == OrderConditionVariable::DecouplePart || cond_variable == OrderConditionVariable::CoupleTargetSlot) && !is_list && v->type != VehicleType::Train) return CMD_ERROR;
			break;
		}

		case MOF_COND_COMPARATOR: {
			OrderConditionComparator occ = static_cast<OrderConditionComparator>(data);
			if (occ >= OrderConditionComparator::End) return CMD_ERROR;
			switch (order->GetConditionVariable()) {
				case OrderConditionVariable::Unconditionally:
				case OrderConditionVariable::Percent:
					return CMD_ERROR;

				case OrderConditionVariable::RequiresService:
				case OrderConditionVariable::CargoAcceptance:
				case OrderConditionVariable::CargoWaiting:
				case OrderConditionVariable::DispatchSlot:
				case OrderConditionVariable::DrivingBackwards:
					if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse) return CMD_ERROR;
					break;

				case OrderConditionVariable::DecouplePart:
					if (occ != OrderConditionComparator::Equal && occ != OrderConditionComparator::NotEqual) return CMD_ERROR;
					break;

				case OrderConditionVariable::CoupleTargetSlot:
					if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse) return CMD_ERROR;
					break;

				case OrderConditionVariable::SlotOccupancy:
					if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse && occ != OrderConditionComparator::Equal && occ != OrderConditionComparator::NotEqual) return CMD_ERROR;
					break;

				case OrderConditionVariable::VehicleInSlot: {
					if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse && occ != OrderConditionComparator::Equal && occ != OrderConditionComparator::NotEqual) return CMD_ERROR;
					const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(order->GetXData());
					if (slot != nullptr && (!is_list && slot->vehicle_type != v->type)) return CMD_ERROR;
					break;
				}

				case OrderConditionVariable::VehicleInSlotGroup: {
					if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse) return CMD_ERROR;
					const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(order->GetXData());
					if (sg != nullptr && (!is_list && sg->vehicle_type != v->type)) return CMD_ERROR;
					break;
				}

				case OrderConditionVariable::Timetable:
					if (occ == OrderConditionComparator::IsTrue || occ == OrderConditionComparator::IsFalse || occ == OrderConditionComparator::Equal || occ == OrderConditionComparator::NotEqual) return CMD_ERROR;
					break;

				default:
					if (occ == OrderConditionComparator::IsTrue || occ == OrderConditionComparator::IsFalse) return CMD_ERROR;
					break;
			}
			break;
		}

		case MOF_COND_VALUE:
			switch (order->GetConditionVariable()) {
				case OrderConditionVariable::Unconditionally:
				case OrderConditionVariable::RequiresService:
				case OrderConditionVariable::DrivingBackwards:
					return CMD_ERROR;

				case OrderConditionVariable::DecouplePart:
					if (data > 2) return CMD_ERROR;
					break;

				case OrderConditionVariable::LoadPercentage:
				case OrderConditionVariable::Reliability:
				case OrderConditionVariable::MaxReliability:
				case OrderConditionVariable::Percent:
				case OrderConditionVariable::CargoLoadPercentage:
					if (data > 100) return CMD_ERROR;
					break;

				case OrderConditionVariable::SlotOccupancy: {
					if (data != INVALID_TRACE_RESTRICT_SLOT_ID) {
						const TraceRestrictSlot *trslot = TraceRestrictSlot::GetIfValid(data);
						if (trslot == nullptr) return CMD_ERROR;
						if (!trslot->IsUsableByOwner(target_owner)) return CMD_ERROR;
					}
					break;
				}

				case OrderConditionVariable::VehicleInSlot:
					if (data != INVALID_TRACE_RESTRICT_SLOT_ID) {
						const TraceRestrictSlot *trslot = TraceRestrictSlot::GetIfValid(data);
						if (trslot == nullptr) return CMD_ERROR;
						if ((!is_list && trslot->vehicle_type != v->type)) return CMD_ERROR;
						if (!trslot->IsUsableByOwner(target_owner)) return CMD_ERROR;
					}
					break;

				case OrderConditionVariable::VehicleInSlotGroup:
					if (data != INVALID_TRACE_RESTRICT_SLOT_GROUP) {
						const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(data);
						if (sg == nullptr || (!is_list && sg->vehicle_type != v->type)) return CMD_ERROR;
						if (!sg->CompanyCanReferenceSlotGroup(target_owner)) return CMD_ERROR;
					}
					break;

				case OrderConditionVariable::CoupleTargetSlot: {
					const uint16_t mode = order->GetConditionValue();
					if (mode > to_underlying(CoupleTargetSlotMode::SlotGroup)) return CMD_ERROR;
					if (mode == to_underlying(CoupleTargetSlotMode::Slot)) {
						TraceRestrictSlotID slot{data};
						if (slot != INVALID_TRACE_RESTRICT_SLOT_ID) {
							const TraceRestrictSlot *trslot = TraceRestrictSlot::GetIfValid(slot);
							if (trslot == nullptr || (!is_list && trslot->vehicle_type != v->type)) return CMD_ERROR;
							if (!trslot->IsUsableByOwner(target_owner)) return CMD_ERROR;
						}
					} else {
						TraceRestrictSlotGroupID slot_group{data};
						if (slot_group != INVALID_TRACE_RESTRICT_SLOT_GROUP) {
							const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(slot_group);
							if (sg == nullptr || (!is_list && sg->vehicle_type != v->type)) return CMD_ERROR;
							if (!sg->CompanyCanReferenceSlotGroup(target_owner)) return CMD_ERROR;
						}
					}
					break;
				}

				case OrderConditionVariable::CargoAcceptance:
				case OrderConditionVariable::CargoWaiting:
					if (!(data < NUM_CARGO && CargoSpec::Get(data)->IsValid())) return CMD_ERROR;
					break;

				case OrderConditionVariable::CargoWaitingAmount:
				case OrderConditionVariable::CargoWaitingAmountPercentage:
				case OrderConditionVariable::CounterValue:
				case OrderConditionVariable::TimeDate:
				case OrderConditionVariable::Timetable:
					break;

				case OrderConditionVariable::DispatchSlot: {
					uint submode = GB(data, ODCB_SRC_START, ODCB_SRC_COUNT);
					if (submode < ODCS_BEGIN || submode >= ODCS_END) return CMD_ERROR;
					break;
				}

				default:
					if (data > 2047) return CMD_ERROR;
					break;
			}
			break;

		case MOF_COND_VALUE_2:
			switch (order->GetConditionVariable()) {
				case OrderConditionVariable::CargoLoadPercentage:
				case OrderConditionVariable::CargoWaitingAmount:
				case OrderConditionVariable::CargoWaitingAmountPercentage:
					if (!(data < NUM_CARGO && CargoSpec::Get(data)->IsValid())) return CMD_ERROR;
					break;

				case OrderConditionVariable::CounterValue:
					if (data != INVALID_TRACE_RESTRICT_COUNTER_ID) {
						const TraceRestrictCounter *ctr = TraceRestrictCounter::GetIfValid(data);
						if (ctr == nullptr) return CMD_ERROR;
						if (!ctr->IsUsableByOwner(target_owner)) return CMD_ERROR;
					}
					break;

				case OrderConditionVariable::TimeDate:
					if (data >= TRTDVF_END) return CMD_ERROR;
					break;

				case OrderConditionVariable::Timetable:
					if (data >= OTCM_END) return CMD_ERROR;
					break;

				case OrderConditionVariable::DispatchSlot:
					if (data != UINT16_MAX && data >= ol->GetScheduledDispatchScheduleCount()) {
						return CMD_ERROR;
					}
					break;

				case OrderConditionVariable::CoupleTargetSlot:
					if (data > to_underlying(CoupleTargetSlotMode::SlotGroup)) return CMD_ERROR;
					break;

				default:
					return CMD_ERROR;
			}
			break;

		case MOF_COND_VALUE_3:
			switch (order->GetConditionVariable()) {
				case OrderConditionVariable::CargoWaitingAmount:
				case OrderConditionVariable::CargoWaitingAmountPercentage:
					if (!(data == ORDER_NO_VIA_STATION || Station::GetIfValid(data) != nullptr)) return CMD_ERROR;
					if (order->GetConditionStationID() == data) return CMD_ERROR;
					break;

				case OrderConditionVariable::DispatchSlot: {
					if (GB(order->GetConditionValue(), ODCB_MODE_START, ODCB_MODE_COUNT) != OCDM_ROUTE_ID) return CMD_ERROR;
					if (data >= 0x100) return CMD_ERROR;
					break;
				}

				default:
					return CMD_ERROR;
			}
			break;

		case MOF_COND_VALUE_4:
			switch (order->GetConditionVariable()) {
				case OrderConditionVariable::CargoWaitingAmountPercentage:
					if (data > 1) return CMD_ERROR;
					break;

				default:
					return CMD_ERROR;
			}
			break;

		case MOF_COND_STATION_ID:
			if (ConditionVariableHasStationID(order->GetConditionVariable())) {
				if (Station::GetIfValid(data) == nullptr) return CMD_ERROR;
			} else {
				return CMD_ERROR;
			}
			break;

		case MOF_COND_DESTINATION:
			if (data >= ol->GetNumOrders() || data == sel_ord) return CMD_ERROR;
			break;

		case MOF_SECOND_ORDERS:
		case MOF_FIRST_ORDERS:
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (data >= ODOF_END) return CMD_ERROR;
			break;

		case MOF_DECOUPLE_FIRST_SCHEDULE:
		case MOF_DECOUPLE_SECOND_SCHEDULE:
		case MOF_DECOUPLE_FIRST_LOAD_SCHEDULE:
		case MOF_DECOUPLE_SECOND_LOAD_SCHEDULE: {
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (order->GetType() != OT_DECOUPLE) return CMD_ERROR;
			const OrderList *target = OrderList::GetIfValid(OrderListID(data));
			if (target == nullptr || !target->IsPlayerCreated()) return CMD_ERROR;
			if (!target->IsVisibleToCompany(target_owner)) return CMD_ERROR;
			break;
		}

		case MOF_DECOUPLE_FIRST_KEEP_LATENESS:
		case MOF_DECOUPLE_SECOND_KEEP_LATENESS:
		case MOF_DECOUPLE_FIRST_SAME_DIR:
		case MOF_DECOUPLE_SECOND_SAME_DIR:
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (order->GetType() != OT_DECOUPLE) return CMD_ERROR;
			if (data > 1) return CMD_ERROR;
			break;

		case MOF_DECOUPLE:
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (data > 1) return CMD_ERROR;
			if (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) return CMD_ERROR;
			if (order->GetDecouple() == ODF_NOTHING && data == ODF_DECOUPLE) {
				Order marker;
				marker.MakeDecouple();
				ret = insert_order_cmd(DoCommandFlags{flags}.Reset(DoCommandFlag::Execute), sel_ord + 1, marker);
				if (ret.Failed()) return ret;
			}
			break;

		case MOF_DECOUPLE_VALUE:
			if (data > 127) return CMD_ERROR;
			break;

		case MOF_COUPLE_LOAD:
			if (data >= ODC_END) return CMD_ERROR;
			break;

		case MOF_COUPLE_CARGO:
			if (cargo_id >= NUM_CARGO && cargo_id != CARGO_NO_REFIT) return CMD_ERROR;
			break;

		case MOF_COUPLE_VALUE:
			if (data > 127) return CMD_ERROR;
			break;

		case MOF_COUPLE_SERVICE_NUMBER:
			if (order->GetType() != OT_GOTO_COUPLE) return CMD_ERROR;
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (Utf8StringLength(text) >= MAX_LENGTH_VEHICLE_NAME_CHARS) return CMD_ERROR;
			break;

		case MOF_COUPLE_SLOT:
			if (data != INVALID_TRACE_RESTRICT_SLOT_ID) {
				const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(data);
				if (slot == nullptr || (!is_list && slot->vehicle_type != v->type)) return CMD_ERROR;
				if (!slot->IsUsableByOwner(target_owner)) return CMD_ERROR;
			}
			break;

		case MOF_COUPLE_SLOT_GROUP:
			/* Encoded as slot group ID + 1; 0 clears the restriction. */
			if (data != 0) {
				const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(data - 1);
				if (sg == nullptr || (!is_list && sg->vehicle_type != v->type)) return CMD_ERROR;
				if (!sg->CompanyCanReferenceSlotGroup(target_owner)) return CMD_ERROR;
			}
			break;

		case MOF_COUPLE_GROUP:
			/* Encoded as group ID + 1; 0 clears the restriction. Only train groups of the
			 * consist's own company make sense as a coupling criterion. */
			if (data != 0) {
				const Group *g = Group::GetIfValid(data - 1);
				if (g == nullptr || g->vehicle_type != VehicleType::Train) return CMD_ERROR;
				if (g->owner != target_owner) return CMD_ERROR;
			}
			break;

		case MOF_COUPLE_STATION:
			/* Encoded as station ID + 1; 0 clears the restriction. */
			if (data != 0) {
				const Station *st = Station::GetIfValid(data - 1);
				if (st == nullptr) return CMD_ERROR;
			}
			break;

		case MOF_EXTERNAL_FLIGHT_CITY: {
			if (!order->IsExternalFlightOrder() || !_settings_game.vehicle.external_connections) return CommandCost(STR_EXTERNAL_FLIGHT_INVALID);
			if (data != UINT16_MAX) {
				const auto *city = ExternalCity::GetIfValid(ExternalCityID{data});
				if (city == nullptr || !Station::IsValidID(city->market_station) || GetExternalFlightBoundary(city->index, is_list ? TileIndex{} : v->tile) == INVALID_TILE) return CommandCost(STR_EXTERNAL_FLIGHT_INVALID);
			}
			for (const Vehicle *u = ol->GetFirstSharedVehicle(); u != nullptr; u = u->NextShared()) {
				if (u->type != VehicleType::Aircraft) return CMD_ERROR;
			}
			break;
		}

		case MOF_EXTERNAL_RETURN_DEPOT: {
			if (order->IsExternalFlightOrder()) {
				if (!is_list && v->type != VehicleType::Aircraft) return CMD_ERROR;
				if (data != UINT16_MAX) {
					const Station *airport = Station::GetIfValid(StationID{data});
					if (airport == nullptr || !airport->facilities.Test(StationFacility::Airport) || !IsInfraUsageAllowed(VehicleType::Aircraft, target_owner, airport->owner) ||
							(!is_list && !CanVehicleUseStation(v, airport))) return CommandCost(STR_EXTERNAL_FLIGHT_INVALID_AIRPORT);
				}
				break;
			}
			if (!order->IsExternalTripOrder() || (!is_list && v->type != VehicleType::Train && v->type != VehicleType::Road && v->type != VehicleType::Ship)) return CMD_ERROR;
			if (data != UINT16_MAX) {
				const Depot *exit = Depot::GetIfValid(DepotID{data});
				if (exit == nullptr || !Depot::IsExternalConnection(exit->xy) || !IsInfraTileUsageAllowed(GetDepotVehicleType(exit->xy), target_owner, exit->xy)) return CommandCost(STR_EXTERNAL_RETURN_INVALID);
				const Depot *entry = Depot::GetIfValid(order->GetDestination().ToDepotID());
                if (entry == nullptr || !entry->IsOfType(exit)) return CommandCost(STR_EXTERNAL_RETURN_INCOMPATIBLE);
                if (!is_list && v->type == VehicleType::Train && (!IsRailDepotTile(exit->xy) || !Train::From(v)->compatible_railtypes.Test(GetRailType(exit->xy)))) return CommandCost(STR_EXTERNAL_RETURN_INCOMPATIBLE);
                if (!is_list && v->type == VehicleType::Road && (!IsRoadDepotTile(exit->xy) || (RoadVehicle::From(v)->compatible_roadtypes & GetPresentRoadTypes(exit->xy)).None())) return CommandCost(STR_EXTERNAL_RETURN_INCOMPATIBLE);
			}
			break;
		}

		case MOF_WAIT_COUPLE_SLOT: {
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (data != UINT16_MAX) {
				const auto *slot = TraceRestrictSlot::GetIfValid(TraceRestrictSlotID{uint16_t(data)});
				if (slot == nullptr || slot->vehicle_type != VehicleType::Train || !slot->IsUsableByOwner(is_list ? ol->GetCompany() : v->owner)) return CMD_ERROR;
			}
			break;
		}

		case MOF_WAIT_COUPLE_COMPANY:
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			/* New UI toggles one bit at command execution, avoiding lost rapid clicks in multiplayer. */
			if (data >= 0x8000) {
				if (data >= 0x8000 + MAX_COMPANIES || !Company::IsValidID(data - 0x8000)) return CMD_ERROR;
			} else if (data > MAX_COMPANIES || (data != 0 && !Company::IsValidID(data - 1))) return CMD_ERROR;
			break;

		case MOF_WAIT_COUPLE_TRACTION:
			if ((!is_list && v->type != VehicleType::Train) || data > 3) return CMD_ERROR;
			break;

		case MOF_WAIT_COUPLE_PARTNER_SLOT: {
			/* Encoded as the raw slot ID; UINT16_MAX clears the restriction. */
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (data != UINT16_MAX) {
				const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(TraceRestrictSlotID{uint16_t(data)});
				if (slot == nullptr || slot->vehicle_type != VehicleType::Train) return CMD_ERROR;
				if (!slot->IsUsableByOwner(target_owner)) return CMD_ERROR;
			}
			break;
		}

		case MOF_WAIT_COUPLE_PARTNER_SLOT_GROUP:
			/* Encoded as slot group ID + 1; 0 clears the restriction. */
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (data != 0) {
				const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(data - 1);
				if (sg == nullptr || sg->vehicle_type != VehicleType::Train) return CMD_ERROR;
				if (!sg->CompanyCanReferenceSlotGroup(target_owner)) return CMD_ERROR;
			}
			break;

		case MOF_WAIT_COUPLE_POWER_MODE:
			if (data > to_underlying(WaitCouplePowerMode::Equal)) return CMD_ERROR;
			[[fallthrough]];
		case MOF_WAIT_COUPLE_POWER_VALUE:
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			break;

		case MOF_WAIT_COUPLE_SPLIT_PARTNER:
			if (data > 1 || (!is_list && v->type != VehicleType::Train)) return CMD_ERROR;
			break;

		case MOF_WAIT_COUPLE_PARTNER_GROUP:
			/* Encoded as group ID + 1; 0 clears the restriction. Only train groups of the
			 * waiting consist's own company make sense as a coupling criterion. */
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (data != 0) {
				const Group *g = Group::GetIfValid(data - 1);
				if (g == nullptr || g->vehicle_type != VehicleType::Train) return CMD_ERROR;
				if (g->owner != target_owner) return CMD_ERROR;
			}
			break;

		case MOF_WAIT_COUPLE_STATION:
			/* Encoded as station ID + 1; 0 makes the train hold where it is. */
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (data != 0) {
				const Station *st = Station::GetIfValid(data - 1);
				/* The train has to be able to travel there and stop, so a station without rail
				 * platforms is rejected: resolving such a destination would skip an order
				 * (see Train::GetOrderStationLocation). */
				if (st == nullptr || !st->facilities.Test(StationFacility::Train)) return CMD_ERROR;
			}
			break;

		case MOF_COUPLE_CHECK_POINT:
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (data != 0) {
				bool found = false;
				for (VehicleOrderID i = 0; i < sel_ord; ++i) {
					const Order *candidate = ol->GetOrderAt(i);
					if (candidate != nullptr && (candidate->IsType(OT_GOTO_STATION) || candidate->IsType(OT_GOTO_WAYPOINT)) && candidate->GetDestination().base() == data - 1) { found = true; break; }
				}
				if (!found) return CMD_ERROR;
			}
			break;

		case MOF_COUPLE_SPEED_MIN_MODE:
		case MOF_COUPLE_SPEED_MAX_MODE:
			if (data > to_underlying(CoupleSpeedBoundMode::Manual)) return CMD_ERROR;
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (!order->IsType(OT_GOTO_COUPLE)) return CMD_ERROR;
			break;

		case MOF_COUPLE_SPEED_COMPARATOR1:
		case MOF_COUPLE_SPEED_COMPARATOR2:
			if (data > 6) return CMD_ERROR;
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (!order->IsType(OT_GOTO_COUPLE)) return CMD_ERROR;
			break;

		case MOF_COUPLE_SPEED_VALUE1:
		case MOF_COUPLE_SPEED_VALUE2:
			/* These threshold commands use the auxiliary byte for the captured velocity unit,
			 * so that changing a value and its unit is one atomic network command. */
			if (cargo_id >= 6) return CMD_ERROR;
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (!order->IsType(OT_GOTO_COUPLE)) return CMD_ERROR;
			break;

		case MOF_COUPLE_REJECT_SLOWER:
		case MOF_COUPLE_REJECT_FASTER:
			if (data > 1) return CMD_ERROR;
			[[fallthrough]];
		case MOF_COUPLE_USE_WAITING_SCHEDULE:
			if (!is_list && v->type != VehicleType::Train) return CMD_ERROR;
			if (order->GetType() != OT_GOTO_COUPLE) return CMD_ERROR;
			break;

		case MOF_WAYPOINT_FLAGS:
			if (data != (data & OrderWaypointFlags{OrderWaypointFlag::Reverse, OrderWaypointFlag::Stop}.base())) return CMD_ERROR;
			if (data == OrderWaypointFlags{OrderWaypointFlag::Reverse, OrderWaypointFlag::Stop}.base()) return CMD_ERROR;
			break;

		case MOF_SLOT:
			if (data != INVALID_TRACE_RESTRICT_SLOT_ID) {
				const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(data);
				if (slot == nullptr || (!is_list && slot->vehicle_type != v->type)) return CMD_ERROR;
				if (!slot->IsUsableByOwner(target_owner)) return CMD_ERROR;
			}
			break;

		case MOF_SLOT_GROUP:
			if (data != INVALID_TRACE_RESTRICT_SLOT_GROUP) {
				const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(data);
				if (sg == nullptr || (!is_list && sg->vehicle_type != v->type)) return CMD_ERROR;
				if (!sg->CompanyCanReferenceSlotGroup(target_owner)) return CMD_ERROR;
			}
			break;

		case MOF_EXECUTE_SCHEDULE:
			if (data != OrderListID::Invalid().base()) {
				const OrderList *target = OrderList::GetIfValid(OrderListID(data));
				if (target == nullptr || !target->IsPlayerCreated()) return CMD_ERROR;
				if (!target->IsVisibleToCompany(target_owner)) return CMD_ERROR;
			}
			break;

		case MOF_RV_TRAVEL_DIR:
			if (!is_list && v->type != VehicleType::Road) return CMD_ERROR;
			if (data >= to_underlying(DiagDirection::End) && data != to_underlying(DiagDirection::Invalid)) return CMD_ERROR;
			break;

		case MOF_COUNTER_ID:
			if (data != INVALID_TRACE_RESTRICT_COUNTER_ID) {
				const TraceRestrictCounter *ctr = TraceRestrictCounter::GetIfValid(data);
				if (ctr == nullptr) return CMD_ERROR;
				if (!ctr->IsUsableByOwner(target_owner)) return CMD_ERROR;
			}
			break;

		case MOF_COUNTER_OP:
			if (data != TRCCOF_INCREASE && data != TRCCOF_DECREASE && data != TRCCOF_SET) {
				return CMD_ERROR;
			}
			break;

		case MOF_COUNTER_VALUE:
			break;

		case MOF_COLOUR:
			if (data >= to_underlying(Colours::End) && data != to_underlying(Colours::Invalid)) {
				return CMD_ERROR;
			}
			break;

		case MOF_LABEL_TEXT:
			break;

		case MOF_DEPARTURES_SUBTYPE:
			if (!IsDeparturesOrderLabelSubType(static_cast<OrderLabelSubType>(data))) {
				return CMD_ERROR;
			}
			break;
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		switch (mof) {
			case MOF_NON_STOP:
				order->SetNonStopType((OrderNonStopFlags)data);
				if ((data & ONSF_NO_STOP_AT_DESTINATION_STATION) && order->IsType(OT_GOTO_STATION)) {
					order->SetRefit(CARGO_NO_REFIT);
					order->SetLoadType(OrderLoadType::LoadIfPossible);
					order->SetUnloadType(OrderUnloadType::UnloadIfPossible);
					if (order->IsWaitTimetabled() || order->GetWaitTime() > 0) {
						change_timetable_cmd(sel_ord, MTF_WAIT_TIME, 0, ModifyTimetableCtrlFlag::ClearField);
					}
					if (order->IsScheduledDispatchOrder(false)) {
						change_timetable_cmd(sel_ord, MTF_ASSIGN_SCHEDULE, -1, {});
					}
				}
				break;

			case MOF_STOP_LOCATION:
				order->SetStopLocation(static_cast<OrderStopLocation>(data));
				break;

			case MOF_UNLOAD:
				order->SetUnloadType(static_cast<OrderUnloadType>(data));
				break;

			case MOF_CARGO_TYPE_UNLOAD:
				if (cargo_id == INVALID_CARGO) {
					for (CargoType i{}; i < NUM_CARGO; i++) {
						order->SetUnloadType(static_cast<OrderUnloadType>(data), i);
					}
				} else {
					order->SetUnloadType(static_cast<OrderUnloadType>(data), cargo_id);
				}
				break;

			case MOF_LOAD:
				order->SetLoadType(static_cast<OrderLoadType>(data));
				if (static_cast<OrderLoadType>(data) == OrderLoadType::NoLoad) order->SetRefit(CARGO_NO_REFIT);
				break;

			case MOF_RV_TRANSPORT:
				order->GetRVTransportFlagsRef() = static_cast<uint8_t>(data);
				break;

			case MOF_RV_LOAD_STATE:
				order->GetRVTransportLoadStateRef() = static_cast<uint8_t>(data);
				break;

			case MOF_RV_CARGO_MODE:
				order->GetRVTransportCargoModeRef() = static_cast<uint8_t>(data);
				order->GetRVTransportCargoRef() = (data == RVTC_ANY) ? INVALID_CARGO : static_cast<uint8_t>(cargo_id);
				break;

			case MOF_RV_MIN_WAIT:
				order->GetRVTransportMinWaitRef() = static_cast<uint16_t>(data);
				break;

			case MOF_RV_SLOT:
				order->GetRVTransportSlotRef() = static_cast<uint16_t>(data);
				break;

			case MOF_RV_SLOT_GROUP:
				order->GetRVTransportSlotGroupRef() = static_cast<uint16_t>(data);
				break;

			case MOF_RV_GROUP:
				order->GetRVTransportGroupRef() = static_cast<uint16_t>(data);
				break;

			case MOF_RV_MAX:
				order->GetRVTransportMaxRef() = static_cast<uint8_t>(data);
				break;

			case MOF_CARGO_TYPE_LOAD:
				if (cargo_id == INVALID_CARGO) {
					for (CargoType i{}; i < NUM_CARGO; i++) {
						order->SetLoadType(static_cast<OrderLoadType>(data), i);
					}
				} else {
					order->SetLoadType(static_cast<OrderLoadType>(data), cargo_id);
				}
				break;

			case MOF_DEPOT_ACTION: {
				OrderDepotActionFlags base_order_action_type = order->GetDepotActionType() & ~(ODATFB_HALT | ODATFB_SELL | ODATFB_UNBUNCH);
				order->SetDepotExtraFlags(OrderDepotExtraFlags{order->GetDepotExtraFlags()}.Set(OrderDepotExtraFlag::ExternalTrip, data == DA_EXTERNAL));
				switch (data) {
					case DA_EXTERNAL:
						order->SetDepotOrderType(OrderDepotTypeFlags{OrderDepotTypeFlag::PartOfOrders});
						order->SetDepotActionType(ODATF_SERVICE_ONLY);
						order->SetRefit(CARGO_NO_REFIT);
						if (Depot *portal = Depot::GetIfValid(order->GetDestination().ToDepotID()); portal != nullptr && GetTileOwner(portal->xy) == _current_company) {
							portal->is_external_connection = true;
							MarkTileDirtyByTile(portal->xy);
						}
						break;
					case DA_ALWAYS_GO:
						order->SetDepotOrderType(OrderDepotTypeFlags{order->GetDepotOrderType()}.Reset(OrderDepotTypeFlag::Service));
						order->SetDepotActionType((OrderDepotActionFlags)(base_order_action_type));
						break;

					case DA_SERVICE:
						order->SetDepotOrderType(OrderDepotTypeFlags{order->GetDepotOrderType()}.Set(OrderDepotTypeFlag::Service));
						order->SetDepotActionType((OrderDepotActionFlags)(base_order_action_type));
						order->SetRefit(CARGO_NO_REFIT);
						break;

					case DA_STOP:
						order->SetDepotOrderType(OrderDepotTypeFlags{order->GetDepotOrderType()}.Reset(OrderDepotTypeFlag::Service));
						order->SetDepotActionType((OrderDepotActionFlags)(base_order_action_type | ODATFB_HALT));
						order->SetRefit(CARGO_NO_REFIT);
						break;

					case DA_SELL:
						order->SetDepotOrderType(OrderDepotTypeFlags{order->GetDepotOrderType()}.Reset(OrderDepotTypeFlag::Service));
						order->SetDepotActionType((OrderDepotActionFlags)(base_order_action_type | ODATFB_HALT | ODATFB_SELL));
						order->SetRefit(CARGO_NO_REFIT);
						break;

					case DA_UNBUNCH:
						order->SetDepotOrderType(OrderDepotTypeFlags{order->GetDepotOrderType()}.Reset(OrderDepotTypeFlag::Service));
						order->SetDepotActionType((OrderDepotActionFlags)(base_order_action_type | ODATFB_UNBUNCH));
						break;

					default:
						NOT_REACHED();
				}
				break;
			}

			case MOF_COND_VARIABLE: {
				/* Check whether old conditional variable had a cargo as value */
				const OrderConditionVariable old_condition = order->GetConditionVariable();
				const OrderConditionVariable new_condition = (OrderConditionVariable)data;
				bool old_var_was_cargo = (order->GetConditionVariable() == OrderConditionVariable::CargoAcceptance || order->GetConditionVariable() == OrderConditionVariable::CargoWaiting
						|| order->GetConditionVariable() == OrderConditionVariable::CargoLoadPercentage || order->GetConditionVariable() == OrderConditionVariable::CargoWaitingAmount
						|| order->GetConditionVariable() == OrderConditionVariable::CargoWaitingAmountPercentage);
				bool old_var_was_slot = (order->GetConditionVariable() == OrderConditionVariable::SlotOccupancy || order->GetConditionVariable() == OrderConditionVariable::VehicleInSlot);
				bool old_var_was_slot_group = (order->GetConditionVariable() == OrderConditionVariable::VehicleInSlotGroup);
				bool old_var_was_counter = (order->GetConditionVariable() == OrderConditionVariable::CounterValue);
				bool old_var_was_time = (order->GetConditionVariable() == OrderConditionVariable::TimeDate);
				bool old_var_was_tt = (order->GetConditionVariable() == OrderConditionVariable::Timetable);
				bool old_var_was_couple_target_slot = (order->GetConditionVariable() == OrderConditionVariable::CoupleTargetSlot);

				order->SetConditionVariable(new_condition);

				if (ConditionVariableHasStationID(new_condition) && !ConditionVariableHasStationID(old_condition)) {
					order->SetConditionStationID(StationID::Invalid());
				}
				OrderConditionComparator occ = order->GetConditionComparator();
				switch (new_condition) {
					case OrderConditionVariable::Unconditionally:
						order->SetConditionComparator(OrderConditionComparator::Equal);
						order->SetConditionValue(0);
						break;

					case OrderConditionVariable::SlotOccupancy:
					case OrderConditionVariable::VehicleInSlot:
						if (!old_var_was_slot) {
							order->GetXDataRef() = INVALID_TRACE_RESTRICT_SLOT_ID.base();
						} else if (new_condition == OrderConditionVariable::VehicleInSlot && order->GetXData() != INVALID_TRACE_RESTRICT_SLOT_ID) {
							const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(order->GetXData());
							if (slot == nullptr || (!is_list && slot->vehicle_type != v->type)) {
								order->GetXDataRef() = INVALID_TRACE_RESTRICT_SLOT_ID.base();
							}
						}
						if (old_condition != order->GetConditionVariable()) order->SetConditionComparator(OrderConditionComparator::IsTrue);
						break;

					case OrderConditionVariable::VehicleInSlotGroup:
						if (!old_var_was_slot_group) {
							order->GetXDataRef() = INVALID_TRACE_RESTRICT_SLOT_GROUP.base();
						}
						if (old_condition != order->GetConditionVariable()) order->SetConditionComparator(OrderConditionComparator::IsTrue);
						break;

					case OrderConditionVariable::CounterValue:
						if (!old_var_was_counter) order->GetXDataRef() = INVALID_TRACE_RESTRICT_COUNTER_ID.base() << 16;
						if (occ == OrderConditionComparator::IsTrue || occ == OrderConditionComparator::IsFalse) order->SetConditionComparator(OrderConditionComparator::Equal);
						break;

					case OrderConditionVariable::TimeDate:
						if (!old_var_was_time) {
							order->SetConditionValue(0);
							order->GetXDataRef() = 0;
						}
						if (occ == OrderConditionComparator::IsTrue || occ == OrderConditionComparator::IsFalse) order->SetConditionComparator(OrderConditionComparator::Equal);
						break;

					case OrderConditionVariable::Timetable:
						if (!old_var_was_tt) {
							order->SetConditionValue(0);
							order->GetXDataRef() = 0;
						}
						if (occ == OrderConditionComparator::IsTrue || occ == OrderConditionComparator::IsFalse || occ == OrderConditionComparator::Equal || occ == OrderConditionComparator::NotEqual) order->SetConditionComparator(OrderConditionComparator::LessThan);
						break;

					case OrderConditionVariable::CargoAcceptance:
					case OrderConditionVariable::CargoWaiting:
						if (!old_var_was_cargo) order->SetConditionValue((uint16_t) GetFirstValidCargo());
						if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse) order->SetConditionComparator(OrderConditionComparator::IsTrue);
						break;
					case OrderConditionVariable::CargoLoadPercentage:
						if (!old_var_was_cargo) order->SetConditionValue((uint16_t) GetFirstValidCargo());
						order->GetXDataRef() = 0;
						order->SetConditionComparator(OrderConditionComparator::Equal);
						break;
					case OrderConditionVariable::CargoWaitingAmount:
					case OrderConditionVariable::CargoWaitingAmountPercentage:
						if (!old_var_was_cargo) order->SetConditionValue((uint16_t) GetFirstValidCargo());
						if (!ConditionVariableTestsCargoWaitingAmount(old_condition)) order->ClearConditionViaStation();
						order->SetXDataLow(0);
						order->SetXData2High(0);
						order->SetConditionComparator(OrderConditionComparator::Equal);
						break;
					case OrderConditionVariable::RequiresService:
					case OrderConditionVariable::DrivingBackwards:
						if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse) order->SetConditionComparator(OrderConditionComparator::IsTrue);
						order->SetConditionValue(0);
						break;

					case OrderConditionVariable::DecouplePart:
						if (occ != OrderConditionComparator::Equal && occ != OrderConditionComparator::NotEqual) order->SetConditionComparator(OrderConditionComparator::Equal);
						order->SetConditionValue(0);
						break;
					case OrderConditionVariable::CoupleTargetSlot:
						if (!old_var_was_couple_target_slot) {
							order->SetConditionValue(0);
							order->GetXDataRef() = INVALID_TRACE_RESTRICT_SLOT_ID.base();
						}
						if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse) order->SetConditionComparator(OrderConditionComparator::IsTrue);
						break;
					case OrderConditionVariable::DispatchSlot:
						if (occ != OrderConditionComparator::IsTrue && occ != OrderConditionComparator::IsFalse) order->SetConditionComparator(OrderConditionComparator::IsTrue);
						order->SetConditionValue(ODCS_VEH << ODCB_SRC_START);
						order->GetXDataRef() = UINT16_MAX;
						break;

					case OrderConditionVariable::Percent:
						order->SetConditionComparator(OrderConditionComparator::Equal);
						/* FALL THROUGH */
					case OrderConditionVariable::LoadPercentage:
					case OrderConditionVariable::Reliability:
					case OrderConditionVariable::MaxReliability:
						if (order->GetConditionValue() > 100) order->SetConditionValue(100);
						[[fallthrough]];

					default:
						if (old_var_was_cargo || old_var_was_slot || old_var_was_counter || old_var_was_time || old_var_was_tt || old_var_was_couple_target_slot) order->SetConditionValue(0);
						if (occ == OrderConditionComparator::IsTrue || occ == OrderConditionComparator::IsFalse) order->SetConditionComparator(OrderConditionComparator::Equal);
						break;
				}
				break;
			}

			case MOF_COND_COMPARATOR:
				order->SetConditionComparator((OrderConditionComparator)data);
				break;

			case MOF_COND_VALUE:
				switch (order->GetConditionVariable()) {
					case OrderConditionVariable::SlotOccupancy:
					case OrderConditionVariable::CargoLoadPercentage:
					case OrderConditionVariable::TimeDate:
					case OrderConditionVariable::Timetable:
						order->GetXDataRef() = data;
						break;

					case OrderConditionVariable::VehicleInSlot:
						order->GetXDataRef() = data;
						if (!is_list && data != INVALID_TRACE_RESTRICT_SLOT_ID && TraceRestrictSlot::Get(data)->vehicle_type != v->type) {
							if (order->GetConditionComparator() == OrderConditionComparator::Equal) order->SetConditionComparator(OrderConditionComparator::IsTrue);
							if (order->GetConditionComparator() == OrderConditionComparator::NotEqual) order->SetConditionComparator(OrderConditionComparator::IsFalse);
						}
						break;

					case OrderConditionVariable::VehicleInSlotGroup:
						order->GetXDataRef() = data;
						break;

					case OrderConditionVariable::CoupleTargetSlot:
						order->SetXDataLow(data);
						break;

					case OrderConditionVariable::CargoWaitingAmount:
					case OrderConditionVariable::CargoWaitingAmountPercentage:
					case OrderConditionVariable::CounterValue:
						order->SetXDataLow(data);
						break;

					case OrderConditionVariable::DispatchSlot:
						order->SetConditionValue(data);
						if (GB(data, ODCB_MODE_START, ODCB_MODE_COUNT) != OCDM_ROUTE_ID && order->GetXData2Low() != 0) {
							/* Clear any route ID when changing mode */
							order->SetXData2Low(0);
						}
						break;

					default:
						order->SetConditionValue(data);
						break;
				}
				break;

			case MOF_COND_VALUE_2:
				switch (order->GetConditionVariable()) {
					case OrderConditionVariable::CounterValue:
						order->SetXDataHigh(data);
						break;

					case OrderConditionVariable::DispatchSlot:
						order->SetConditionDispatchScheduleID(data);
						if (GB(order->GetConditionValue(), ODCB_MODE_START, ODCB_MODE_COUNT) == OCDM_ROUTE_ID && order->GetXData2Low() != 0) {
							/* Clear any route ID when changing schedule */
							order->SetXData2Low(0);
						}
						break;

					default:
						order->SetConditionValue(data);
						break;
				}
				break;

			case MOF_COND_VALUE_3:
				switch (order->GetConditionVariable()) {
					case OrderConditionVariable::CargoWaitingAmount:
					case OrderConditionVariable::CargoWaitingAmountPercentage:
						order->SetConditionViaStationID(StationID(data));
						break;

					case OrderConditionVariable::DispatchSlot:
						order->SetXData2Low(data);
						break;

					default:
						NOT_REACHED();
				}
				break;

			case MOF_COND_VALUE_4:
				SB(order->GetXData2Ref(), 16, 1, data);
				break;

			case MOF_COND_STATION_ID:
				order->SetConditionStationID(StationID(data));
				if (ConditionVariableTestsCargoWaitingAmount(order->GetConditionVariable()) && data == order->GetConditionViaStationID()) {
					/* Clear via if station is set to the same ID */
					order->ClearConditionViaStation();
				}
				break;

			case MOF_COND_DESTINATION:
				order->SetConditionSkipToOrder(data);
				break;

			case MOF_DECOUPLE_VALUE:
				order->SetNumDecouple(data);
				break;

			case MOF_DECOUPLE: {
				const OrderDecoupleFlags old_flags = order->GetDecouple();
				if (old_flags == ODF_DECOUPLE && data == ODF_NOTHING) {
					/* A legacy or edited list may have lost its marker. Never delete an
					 * unrelated successor or invoke the out-of-range declone command. */
					const Order *marker = ol->GetOrderAt(sel_ord + 1);
					if (marker != nullptr && marker->IsType(OT_DECOUPLE)) {
						ret = CmdDeleteOrder(flags, target_type, id, sel_ord + 1);
						if (ret.Failed()) return ret;
					}
				} else if (old_flags == ODF_NOTHING && data == ODF_DECOUPLE) {
					Order new_order;
					new_order.MakeDecouple();
					new_order.SetDecoupleFirstOrdersType(ODOF_KEEP_ORDERS_NO_LOAD);
					new_order.SetDecoupleSecondOrdersType(ODOF_LOAD_AND_WAIT);
					ret = insert_order_cmd(flags, sel_ord + 1, new_order);
					if (ret.Failed()) return ret;
				}
				/* Insertion can reallocate the order vector. Refresh before changing
				 * the station flags or synchronising any vehicle's current order. */
				order = ol->GetOrderAt(sel_ord);
				order->SetDecouple(data);
				break;
			}

			case MOF_COUPLE_LOAD:
				order->SetCoupleLoad((OrderCoupleFlags)data);
				break;

			case MOF_COUPLE_CARGO:
				order->SetCoupleCargoType(cargo_id);
				break;

			case MOF_COUPLE_VALUE:
				order->SetNumCouple(data);
				break;

			case MOF_COUPLE_SLOT:
				order->SetCoupleSlot(TraceRestrictSlotID{(uint16_t)data});
				break;

			case MOF_COUPLE_SLOT_GROUP:
				order->SetCoupleSlotGroup(data == 0 ? TraceRestrictSlotGroupID::Invalid() : TraceRestrictSlotGroupID{(uint16_t)(data - 1)});
				break;

			case MOF_COUPLE_GROUP:
				order->SetCoupleGroup(data == 0 ? GroupID::Invalid() : GroupID{(uint16_t)(data - 1)});
				break;

			case MOF_COUPLE_STATION:
				order->SetCoupleStation(data == 0 ? StationID::Invalid() : StationID{(uint16_t)(data - 1)});
				break;

			case MOF_EXTERNAL_FLIGHT_CITY:
				order->SetDestination(data == UINT16_MAX ? StationID::Invalid() : ExternalCity::Get(ExternalCityID{data})->market_station);
				ClearOrderDestinationRefcountMap();
				break;

			case MOF_EXTERNAL_RETURN_DEPOT:
				order->SetExternalReturnDepot(DepotID{data});
				break;

			case MOF_WAIT_COUPLE_SLOT:
				order->SetWaitCoupleSlot(TraceRestrictSlotID{uint16_t(data)});
				break;

			case MOF_WAIT_COUPLE_COMPANY:
				if (data >= 0x8000) order->SetWaitCoupleCompanyMask(order->GetWaitCoupleCompanyMask() ^ (1U << (data - 0x8000)));
				else order->SetWaitCoupleCompany(data);
				break;

			case MOF_WAIT_COUPLE_TRACTION:
				order->SetWaitCoupleTraction(data);
				break;

			case MOF_WAIT_COUPLE_PARTNER_SLOT:
				order->SetWaitCouplePartnerSlot(data == UINT16_MAX ? TraceRestrictSlotID::Invalid() : TraceRestrictSlotID{uint16_t(data)});
				break;

			case MOF_WAIT_COUPLE_PARTNER_SLOT_GROUP:
				order->SetWaitCouplePartnerSlotGroup(data == 0 ? TraceRestrictSlotGroupID::Invalid() : TraceRestrictSlotGroupID{(uint16_t)(data - 1)});
				break;

			case MOF_WAIT_COUPLE_POWER_MODE:
				order->SetWaitCouplePowerMode(static_cast<WaitCouplePowerMode>(data));
				break;
			case MOF_WAIT_COUPLE_SPLIT_PARTNER:
				order->SetRequiresSplitPartner(data != 0);
				break;
			case MOF_WAIT_COUPLE_POWER_VALUE:
				order->SetWaitCouplePowerValue(data);
				break;

			case MOF_WAIT_COUPLE_PARTNER_GROUP:
				order->SetWaitCouplePartnerGroup(data == 0 ? GroupID::Invalid() : GroupID{(uint16_t)(data - 1)});
				break;

			case MOF_WAIT_COUPLE_STATION:
				order->SetWaitCoupleStation(data == 0 ? StationID::Invalid() : StationID{(uint16_t)(data - 1)});
				break;

			case MOF_COUPLE_SPEED_MIN_MODE:
			case MOF_COUPLE_SPEED_MAX_MODE:
				order->SetCoupleSpeedBoundMode(mof == MOF_COUPLE_SPEED_MIN_MODE ? 0 : 1, static_cast<CoupleSpeedBoundMode>(data));
				break;

			case MOF_COUPLE_SPEED_COMPARATOR1:
			case MOF_COUPLE_SPEED_COMPARATOR2:
				order->SetCoupleSpeedComparator(mof == MOF_COUPLE_SPEED_COMPARATOR1 ? 0 : 1, data);
				break;

			case MOF_COUPLE_SPEED_VALUE1:
			case MOF_COUPLE_SPEED_VALUE2:
				order->SetCoupleSpeedValue(mof == MOF_COUPLE_SPEED_VALUE1 ? 0 : 1, data);
				order->SetCoupleSpeedUnit(mof == MOF_COUPLE_SPEED_VALUE1 ? 0 : 1, cargo_id);
				break;

			case MOF_COUPLE_REJECT_SLOWER:
				order->SetCoupleRejectSlower(data != 0);
				break;

			case MOF_COUPLE_REJECT_FASTER:
				order->SetCoupleRejectFaster(data != 0);
				break;

			case MOF_COUPLE_USE_WAITING_SCHEDULE:
				order->SetCoupleUseWaitingSchedule(data != 0);
				break;

			case MOF_COUPLE_CHECK_POINT:
				order->SetCoupleCheckPoint(data == 0 ? StationID::Invalid() : StationID{(uint16_t)(data - 1)});
				break;

			case MOF_COUPLE_SERVICE_NUMBER:
				order->SetCoupleServiceNumber(text);
				break;

			case MOF_FIRST_ORDERS:
				order->SetDecoupleFirstOrdersType((OrderDecoupleOrdersFlags)data);
				break;

			case MOF_SECOND_ORDERS:
				order->SetDecoupleSecondOrdersType((OrderDecoupleOrdersFlags)data);
				break;

			case MOF_DECOUPLE_FIRST_KEEP_LATENESS:
			case MOF_DECOUPLE_SECOND_KEEP_LATENESS:
				order->SetDecoupleKeepLateness(mof == MOF_DECOUPLE_FIRST_KEEP_LATENESS, data != 0);
				break;

			case MOF_DECOUPLE_FIRST_SAME_DIR:
				order->SetDecoupleFirstSameDirExit(data != 0);
				break;

			case MOF_DECOUPLE_SECOND_SAME_DIR:
				order->SetDecoupleSecondSameDirExit(data != 0);
				break;

			case MOF_DECOUPLE_FIRST_SCHEDULE:
				order->SetDecoupleFirstOrdersType(ODOF_EXECUTE_SCHEDULE);
				order->SetDecoupleFirstScheduleID(OrderListID{(uint16_t)data});
				break;

			case MOF_DECOUPLE_SECOND_SCHEDULE:
				order->SetDecoupleSecondOrdersType(ODOF_EXECUTE_SCHEDULE);
				order->SetDecoupleSecondScheduleID(OrderListID{(uint16_t)data});
				break;

			case MOF_DECOUPLE_FIRST_LOAD_SCHEDULE:
				order->SetDecoupleFirstOrdersType(ODOF_LOAD_AND_SCHEDULE);
				order->SetDecoupleFirstScheduleID(OrderListID{(uint16_t)data});
				break;

			case MOF_DECOUPLE_SECOND_LOAD_SCHEDULE:
				order->SetDecoupleSecondOrdersType(ODOF_LOAD_AND_SCHEDULE);
				order->SetDecoupleSecondScheduleID(OrderListID{(uint16_t)data});
				break;

			case MOF_WAYPOINT_FLAGS:
				order->SetWaypointFlags(static_cast<OrderWaypointFlags>(data));
				break;

			case MOF_SLOT:
			case MOF_SLOT_GROUP:
			case MOF_COUNTER_ID:
			case MOF_EXECUTE_SCHEDULE:
				order->SetDestination(data);
				break;

			case MOF_RV_TRAVEL_DIR:
				order->SetRoadVehTravelDirection((DiagDirection)data);
				break;

			case MOF_COUNTER_OP:
				order->SetCounterOperation(data);
				break;

			case MOF_COUNTER_VALUE:
				order->GetXDataRef() = data;
				break;

			case MOF_COLOUR:
				order->SetColour((Colours)data);
				break;

			case MOF_LABEL_TEXT:
				order->SetLabelText(text);
				break;

			case MOF_DEPARTURES_SUBTYPE:
				order->SetLabelSubType(static_cast<OrderLabelSubType>(data));
				break;

			default: NOT_REACHED();
		}

		for (Vehicle *u = ol->GetFirstSharedVehicle(); u != nullptr; u = u->NextShared()) {
			if (mof == MOF_EXTERNAL_FLIGHT_CITY && sel_ord == u->cur_real_order_index && u->current_order.IsExternalFlightOrder()) {
				auto *aircraft = Aircraft::From(u);
				/* A journey already outside keeps its city, inventory and timing.
				 * The edited order is used on its next execution. */
				if (!aircraft->IsInExternalTrip() && !aircraft->external_landing) {
					aircraft->current_order.SetDestination(order->GetDestination());
					UpdateOrderDest(aircraft, &aircraft->current_order);
					if (aircraft->IsAircraftFreelyFlying()) AircraftUpdateNextPos(aircraft);
				}
				InvalidateVehicleOrder(u, VIWD_MODIFY_ORDERS);
			}
			if (sel_ord == u->cur_real_order_index && order->IsExternalTripOrder() && u->current_order.HasExternalCargoPolicy() &&
					(mof == MOF_LOAD || mof == MOF_UNLOAD || mof == MOF_CARGO_TYPE_LOAD || mof == MOF_CARGO_TYPE_UNLOAD)) {
				u->current_order.SetLoadType(order->GetLoadType());
				u->current_order.SetUnloadType(order->GetUnloadType());
				for (CargoType cargo : EnumRange(NUM_CARGO)) {
					u->current_order.SetLoadType(order->GetCargoLoadTypeRaw(cargo), cargo);
					u->current_order.SetUnloadType(order->GetCargoUnloadTypeRaw(cargo), cargo);
				}
			}
		}
		if (is_list) {
			if (mof == MOF_DECOUPLE) {
				for (Vehicle *u = ol->GetFirstSharedVehicle(); u != nullptr; u = u->NextShared()) {
					if (sel_ord != u->cur_real_order_index || !u->current_order.IsType(OT_GOTO_STATION)) continue;
					u->current_order.SetDecouple(order->GetDecouple());
					u->current_order.SetNumDecouple(order->GetNumDecouple());
					InvalidateVehicleOrder(u, VIWD_MODIFY_ORDERS);
				}
			}
			/* A running train holds a copy of its active order. Update that copy
			 * in simulation scope even when the standalone schedule is edited. */
			if (mof == MOF_COUPLE_SPEED_MIN_MODE || mof == MOF_COUPLE_SPEED_MAX_MODE ||
					mof == MOF_COUPLE_REJECT_SLOWER || mof == MOF_COUPLE_REJECT_FASTER ||
					mof == MOF_COUPLE_SPEED_COMPARATOR1 || mof == MOF_COUPLE_SPEED_COMPARATOR2 || mof == MOF_COUPLE_SPEED_VALUE1 || mof == MOF_COUPLE_SPEED_VALUE2) {
				for (Vehicle *u = ol->GetFirstSharedVehicle(); u != nullptr; u = u->NextShared()) {
					if (sel_ord != u->cur_real_order_index || !u->current_order.IsType(OT_GOTO_COUPLE)) continue;
					u->current_order.SetCoupleRejectSlower(order->GetCoupleRejectSlower());
					u->current_order.SetCoupleRejectFaster(order->GetCoupleRejectFaster());
					for (uint row = 0; row < 2; row++) {
						u->current_order.SetCoupleSpeedComparator(row, order->GetCoupleSpeedComparator(row));
						u->current_order.SetCoupleSpeedValue(row, order->GetCoupleSpeedValue(row));
						u->current_order.SetCoupleSpeedUnit(row, order->GetCoupleSpeedUnit(row));
					}
					InvalidateVehicleOrder(u, VIWD_MODIFY_ORDERS);
				}
			}
			InvalidateStandaloneOrderGUIs();
		}

		/* Update the windows and full load flags, also for vehicles that share the same order list */
		Vehicle *u = is_list ? ol->GetFirstSharedVehicle() : v->FirstShared();
		if (u != nullptr) DeleteOrderWarnings(u);
		for (; u != nullptr; u = u->NextShared()) {
			/* Toggle u->current_order "Full load" flag if it changed.
			 * However, as the same flag is used for depot orders, check
			 * whether we are not going to a depot as there are three
			 * cases where the full load flag can be active and only
			 * one case where the flag is used for depot orders. In the
			 * other cases for the OrderType the flags are not used,
			 * so do not care and those orders should not be active
			 * when this function is called.
			 */
			if (sel_ord == u->cur_real_order_index &&
					(u->current_order.IsType(OT_GOTO_STATION) || u->current_order.IsAnyLoadingType())) {
				if (u->current_order.GetLoadType() != order->GetLoadType()) {
					u->current_order.SetLoadType(order->GetLoadType());
				}
				if (u->current_order.GetUnloadType() != order->GetUnloadType()) {
					u->current_order.SetUnloadType(order->GetUnloadType());
				}
				switch (mof) {
					case MOF_CARGO_TYPE_UNLOAD:
						if (cargo_id == INVALID_CARGO) {
							for (CargoType i{}; i < NUM_CARGO; i++) {
								u->current_order.SetUnloadType(static_cast<OrderUnloadType>(data), i);
							}
						} else {
							u->current_order.SetUnloadType(static_cast<OrderUnloadType>(data), cargo_id);
						}
						break;

					case MOF_CARGO_TYPE_LOAD:
						if (cargo_id == INVALID_CARGO) {
							for (CargoType i{}; i < NUM_CARGO; i++) {
								u->current_order.SetLoadType(static_cast<OrderLoadType>(data), i);
							}
						} else {
							u->current_order.SetLoadType(static_cast<OrderLoadType>(data), cargo_id);
						}
						break;

					default:
						break;
				}
			}
			if (mof == MOF_RV_TRAVEL_DIR && sel_ord == u->cur_real_order_index &&
					(u->current_order.IsType(OT_GOTO_STATION) || u->current_order.IsType(OT_GOTO_WAYPOINT))) {
				u->current_order.SetRoadVehTravelDirection((DiagDirection)data);
			}

			/* Keep the current order of the vehicle in sync with the modified order. */
			if (sel_ord == u->cur_real_order_index &&
					(u->current_order.IsType(OT_GOTO_STATION) || u->current_order.IsAnyLoadingType())) {
				u->current_order.SetDecouple(order->GetDecouple());
				u->current_order.SetNumDecouple(order->GetNumDecouple());
				/* Road vehicle transport: the vehicle acts on the road vehicle transport state of
				 * its current order (see the loading code and the waiting logic), so all of it
				 * has to follow the order the player just changed. */
				u->current_order.GetRVTransportFlagsRef() = order->GetRVTransportFlags();
				u->current_order.GetRVTransportLoadStateRef() = order->GetRVTransportLoadState();
				u->current_order.GetRVTransportCargoModeRef() = order->GetRVTransportCargoMode();
				u->current_order.GetRVTransportCargoRef() = order->GetRVTransportCargo();
				u->current_order.GetRVTransportMinWaitRef() = order->GetRVTransportMinWait();
				u->current_order.GetRVTransportSlotRef() = order->GetRVTransportSlot();
				u->current_order.GetRVTransportSlotGroupRef() = order->GetRVTransportSlotGroup();
				u->current_order.GetRVTransportGroupRef() = order->GetRVTransportGroup();
				u->current_order.GetRVTransportMaxRef() = order->GetRVTransportMax();

				if (IsRVTransportOrderModify(mof) && u->current_order.IsType(OT_LOADING)) {
					u->vehicle_flags.Reset(VehicleFlag::LoadingFinished);
					u->load_unload_ticks = 1;
				}
			}
			if (sel_ord == u->cur_real_order_index && u->current_order.IsType(OT_GOTO_COUPLE)) {
				u->current_order.SetCoupleRejectSlower(order->GetCoupleRejectSlower());
				u->current_order.SetCoupleRejectFaster(order->GetCoupleRejectFaster());
				for (uint row = 0; row < 2; row++) {
					u->current_order.SetCoupleSpeedComparator(row, order->GetCoupleSpeedComparator(row));
					u->current_order.SetCoupleSpeedValue(row, order->GetCoupleSpeedValue(row));
					u->current_order.SetCoupleSpeedUnit(row, order->GetCoupleSpeedUnit(row));
				}
				u->current_order.SetCoupleLoad(order->GetCoupleLoad());
				u->current_order.SetCoupleCargoType(order->GetCoupleCargoType());
				u->current_order.SetNumCouple(order->GetNumCouple());
				u->current_order.SetCoupleSlot(order->GetCoupleSlot());
				u->current_order.SetCoupleSlotGroup(order->GetCoupleSlotGroup());
				u->current_order.SetCoupleGroup(order->GetCoupleGroup());
				u->current_order.SetXData2Low(order->GetXData2Low());
				u->current_order.SetCoupleCheckPoint(order->GetCoupleCheckPoint());
				u->current_order.SetCoupleServiceNumber(order->GetCoupleServiceNumber());
			}
			if (sel_ord == u->cur_real_order_index && u->current_order.IsExternalTripOrder() && mof == MOF_EXTERNAL_RETURN_DEPOT) u->current_order.SetExternalReturnDepot(order->GetExternalReturnDepot());
			if (sel_ord == u->cur_real_order_index && u->current_order.IsType(OT_WAIT_COUPLE) && mof == MOF_WAIT_COUPLE_STATION) {
				u->current_order.SetWaitCoupleStation(order->GetWaitCoupleStation());
				u->SetDestTile(order->HasWaitCoupleStation() ? u->GetOrderStationLocation(order->GetWaitCoupleStation()) : INVALID_TILE);
			}

			if (sel_ord == u->cur_real_order_index && u->current_order.IsType(OT_WAIT_COUPLE) && mof == MOF_WAIT_COUPLE_TRACTION) {
				u->current_order.SetWaitCoupleTraction(order->GetWaitCoupleTraction());
			}
			if (sel_ord == u->cur_real_order_index && u->current_order.IsType(OT_WAIT_COUPLE) && mof == MOF_WAIT_COUPLE_SPLIT_PARTNER) {
				u->current_order.SetRequiresSplitPartner(order->RequiresSplitPartner());
			}
			if (sel_ord == u->cur_real_order_index && u->current_order.IsType(OT_WAIT_COUPLE) && mof == MOF_WAIT_COUPLE_SLOT) {
				u->current_order.SetWaitCoupleSlot(order->GetWaitCoupleSlot());
				/* Resource acquisition is performed in normal train-tick order,
				 * never in a possibly different shared-order traversal order. */
			}
			if (sel_ord == u->cur_real_order_index && u->current_order.IsType(OT_WAIT_COUPLE) && mof == MOF_WAIT_COUPLE_COMPANY) {
				u->current_order.SetWaitCoupleCompanyMask(order->GetWaitCoupleCompanyMask());
			}
			if (sel_ord == u->cur_real_order_index && u->current_order.IsType(OT_WAIT_COUPLE) && mof == MOF_WAIT_COUPLE_PARTNER_SLOT) {
				u->current_order.SetWaitCouplePartnerSlot(order->GetWaitCouplePartnerSlot());
			}
			if (sel_ord == u->cur_real_order_index && u->current_order.IsType(OT_WAIT_COUPLE) && mof == MOF_WAIT_COUPLE_PARTNER_SLOT_GROUP) {
				u->current_order.SetWaitCouplePartnerSlotGroup(order->GetWaitCouplePartnerSlotGroup());
			}
			if (sel_ord == u->cur_real_order_index && u->current_order.IsType(OT_WAIT_COUPLE) &&
					(mof == MOF_WAIT_COUPLE_POWER_MODE || mof == MOF_WAIT_COUPLE_POWER_VALUE)) {
				u->current_order.SetWaitCouplePowerMode(order->GetWaitCouplePowerMode());
				u->current_order.SetWaitCouplePowerValue(order->GetWaitCouplePowerValue());
			}
			if (sel_ord == u->cur_real_order_index && u->current_order.IsType(OT_WAIT_COUPLE) && mof == MOF_WAIT_COUPLE_PARTNER_GROUP) {
				u->current_order.SetWaitCouplePartnerGroup(order->GetWaitCouplePartnerGroup());
			}

			/* Unbunching data is no longer valid. */
			u->ResetDepotUnbunching();

			InvalidateVehicleOrder(u, VIWD_MODIFY_ORDERS);
		}
	}

	return CommandCost();
}

/**
 * Check if an aircraft has enough range for an order list.
 * @param v_new Aircraft to check.
 * @param v_order Vehicle whose orders are being checked.
 * @param orders Order list to check.
 * @return True if the aircraft has enough range for the orders, false otherwise.
 */
static bool CheckAircraftOrderDistance(const Aircraft *v_new, const Vehicle *v_order, const OrderList *orders)
{
	if (orders == nullptr || v_new->acache.cached_max_range == 0) return true;

	/* Iterate over all orders to check the distance between all
	 * 'goto' orders and their respective next order (of any type). */
	for (const Order *o : orders->Orders()) {
		switch (o->GetType()) {
			case OT_GOTO_STATION:
			case OT_GOTO_DEPOT:
			case OT_GOTO_WAYPOINT:
				/* If we don't have a next order, we've reached the end and must check the first order instead. */
				if (GetOrderDistance(o, orders->GetNext(o), v_order, 0, orders) > v_new->acache.cached_max_range_sqr) return false;
				break;

			default: break;
		}
	}

	return true;
}

/** The kinds of road at a depot for road vehicles. Below the ground it has a road of its own, and the land above it says nothing about that. */
static RoadTypes GetRoadTypesOfDepot(const Depot &depot)
{
	if (!depot.IsBuried()) return GetPresentRoadTypes(depot.xy);
	RoadTypes types;
	const auto road = _buried_roads.find({depot.buried_level, depot.xy});
	if (road != _buried_roads.end() && road->second.roadtype < ROADTYPE_END) types.Set(static_cast<RoadType>(road->second.roadtype));
	return types;
}

static void CheckAdvanceVehicleOrdersAfterClone(Vehicle *v, DoCommandFlags flags)
{
	const Company *owner = Company::GetIfValid(v->owner);
	if (!owner || !owner->settings.advance_order_on_clone || !v->IsInDepot()) return;
	/* A depot below the ground counts, and not one that may lie above it. */
	const auto workshop = GetBuriedDepotOf(v);
	if (!workshop.has_value() || (*workshop == DepotID::Invalid() && !IsDepotTile(v->tile))) return;

	std::vector<VehicleOrderID> target_orders;

	const int order_count = v->GetNumOrders();
	if (v->type == VehicleType::Aircraft) {
		for (VehicleOrderID idx = 0; idx < order_count; idx++) {
			const Order *o = v->GetOrder(idx);
			if (o->IsType(OT_GOTO_STATION) && o->GetDestination() == GetStationIndex(v->tile)) {
				target_orders.push_back(idx);
			}
		}
	} else if (*workshop != DepotID::Invalid() || GetDepotVehicleType(v->tile) == v->type) {
		const DestinationID here = *workshop != DepotID::Invalid() ? DestinationID(*workshop) : GetDepotDestinationIndex(v->tile);
		for (VehicleOrderID idx = 0; idx < order_count; idx++) {
			const Order *o = v->GetOrder(idx);
			if (o->IsType(OT_GOTO_DEPOT) && o->GetDestination() == here) {
				target_orders.push_back(idx + 1 < order_count ? idx + 1 : 0);
			}
		}
	}
	if (target_orders.empty()) return;

	VehicleOrderID skip_to = target_orders[v->unitnumber % target_orders.size()];
	Command<Commands::SkipToOrder>::Do(flags, v->index, skip_to);
}

static bool ShouldResetOrderIndicesOnOrderCopy(const OrderList *src, const Vehicle *dst)
{
	const int num_orders = src == nullptr ? 0 : src->GetNumOrders();
	if (dst->GetNumOrders() != num_orders) return true;

	for (int i = 0; i < num_orders; i++) {
		if (!src->GetOrderAt(i)->Equals(*dst->GetOrder(i))) return true;
	}
	return false;
}

/**
 * Create a new player-created order list.
 * @param flags operation to perform
 * @param name the name of the list; may be empty, in which case a default
 *             name is displayed by the GUI (kept empty on purpose so every
 *             client generates it in its own language).
 * @param parent Parent schedule group, or invalid for the root.
 * @param is_group Whether to create a folder instead of an executable list.
 * @return the cost of this operation; result data is the id of the created order list
 */
CommandCost CmdCreateOrderList(DoCommandFlags flags, const std::string &name, OrderListID parent, bool is_group)
{
	if (!Company::IsValidID(_current_company) || !OrderList::CanAllocateItem()) return CMD_ERROR;
	if (Utf8StringLength(name) >= MAX_LENGTH_ORDERLIST_NAME_CHARS || !IsValidScheduleGroup(parent)) return CMD_ERROR;
	OrderListID id = OrderListID::Invalid();
	if (flags.Test(DoCommandFlag::Execute)) {
		OrderList *ol = OrderList::Create();
		ol->SetCompany(_current_company);
		ol->SetName(name);
		ol->SetPublic(false);
		ol->SetIsScheduleGroup(is_group);
		ol->SetScheduleGroup(parent);
		id = ol->index;
		InvalidateStandaloneOrderGUIs();
	}

	CommandCost cost;
	cost.SetResultData(id);
	return cost;
}

/**
 * Rename a player-created order list.
 * @param flags operation to perform
 * @param list_id the id of the order list to rename
 * @param name the new name of the list; empty restores the default display name
 * @return the cost of this operation or an error
 */
CommandCost CmdRenameOrderList(DoCommandFlags flags, OrderListID list_id, const std::string &name)
{
	OrderList *ol = OrderList::GetIfValid(list_id);
	if (ol == nullptr || !ol->IsPlayerCreated()) return CMD_ERROR;
	if (!name.empty() && Utf8StringLength(name) >= MAX_LENGTH_ORDERLIST_NAME_CHARS) return CMD_ERROR;

	CommandCost ret = CheckOwnership(ol->GetCompany());
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		ol->SetName(name);
		InvalidateStandaloneOrderGUIs();
	}
	return CommandCost();
}

/**
 * Delete a player-created order list.
 * @param flags operation to perform
 * @param list_id the id of the order list to delete
 * @return the cost of this operation or an error
 */
CommandCost CmdDeleteOrderList(DoCommandFlags flags, OrderListID list_id)
{
	OrderList *ol = OrderList::GetIfValid(list_id);
	if (ol == nullptr || !ol->IsPlayerCreated()) return CMD_ERROR;
	/* Refuse while vehicles still execute this list. */
	if (ol->GetNumVehicles() != 0) return CommandCost(STR_ERROR_ORDER_LIST_IN_USE);

	CommandCost ret = CheckOwnership(ol->GetCompany());
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		/* Deleting a folder keeps its schedules and subfolders in its parent. */
		for (OrderList *child : OrderList::Iterate()) {
			if (child->GetScheduleGroup() == list_id) child->SetScheduleGroup(ol->GetScheduleGroup());
		}
		/* Vehicles away on an execute-schedule detour may still call this list
		 * home (they are not part of its shared chain). Their home is gone, so
		 * they adopt the list they are currently executing. */
		DetachHomeReferences(ol);

		/* Destinations were never registered for standalone lists; FreeChain's guard
		 * handles clearing without unregistering. We never free via FreeChain(false). */
		ol->FreeChain(true);
		const uint32_t closed_id = list_id.base();
		delete ol;
		CloseWindowById(WindowClass::OrderListEditor, closed_id, false);
		CloseWindowById(WindowClass::OrderListTimetable, closed_id, false);
		InvalidateStandaloneOrderGUIs();
	}
	return CommandCost();
}

/**
 * Change the visibility of a player-created order list.
 * @param flags operation to perform
 * @param list_id the id of the order list
 * @param is_public whether the list becomes public
 * @return the cost of this operation or an error
 */
CommandCost CmdSetOrderListPublic(DoCommandFlags flags, OrderListID list_id, bool is_public)
{
	OrderList *ol = GetStandaloneOrderList(list_id.base());
	if (ol == nullptr) return CMD_ERROR;

	CommandCost ret = CheckOwnership(ol->GetCompany());
	if (ret.Failed()) return ret;

	/* A list in active use by another company's vehicles cannot be hidden from them. */
	if (!is_public && ol->IsPublic() && OrderListIsUsedByOtherCompany(ol)) {
		return CommandCost(STR_ERROR_ORDER_LIST_IN_USE_BY_OTHER_COMPANY);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		if (!is_public && ol->IsPublic()) ResetForeignScheduleReferences(ol);
		ol->SetPublic(is_public);
		InvalidateStandaloneOrderGUIs();
	}
	return CommandCost();
}

/** Move a standalone schedule/folder, rejecting cross-company links and cycles. */
CommandCost CmdMoveOrderListToGroup(DoCommandFlags flags, OrderListID list_id, OrderListID parent)
{
	OrderList *ol = OrderList::GetIfValid(list_id);
	if (ol == nullptr || !ol->IsPlayerCreated() || !IsValidScheduleGroup(parent)) return CMD_ERROR;
	CommandCost ret = CheckOwnership(ol->GetCompany());
	if (ret.Failed()) return ret;
	for (OrderListID ancestor = parent; ancestor != OrderListID::Invalid();) {
		if (ancestor == list_id) return CMD_ERROR;
		ancestor = OrderList::Get(ancestor)->GetScheduleGroup();
	}
	if (flags.Test(DoCommandFlag::Execute)) {
		ol->SetScheduleGroup(parent);
		InvalidateStandaloneOrderGUIs();
	}
	return CommandCost();
}

/**
 * Clone/share/copy an order-list of another vehicle.
 * @param flags operation to perform
 * @param action action to perform
 * @param veh_dst destination vehicle to clone orders to
 * @param veh_src source vehicle to clone orders from, if any (none for CO_UNSHARE)
 * @return the cost of this operation or an error
 */
CommandCost CmdCloneOrder(DoCommandFlags flags, CloneOptions action, VehicleID veh_dst, VehicleID veh_src)
{
	Vehicle *dst = Vehicle::GetIfValid(veh_dst);
	if (dst == nullptr || !IsCompanyBuildableVehicleType(dst) || !dst->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(dst->owner);
	if (ret.Failed()) return ret;

	switch (action) {
		case CO_SHARE_PRIMARY:
		case CO_SHARE: {
			Vehicle *src = Vehicle::GetIfValid(veh_src);

			/* Sanity checks */
			if (src == nullptr || !IsCompanyBuildableVehicleType(src) || !src->IsPrimaryVehicle() || dst->type != src->type || dst == src) return CMD_ERROR;

			ret = CheckOwnership(src->owner);
			if (ret.Failed()) return ret;

			/* Trucks can't share orders with busses (and visa versa) */
			if (src->type == VehicleType::Road && RoadVehicle::From(src)->IsBus() != RoadVehicle::From(dst)->IsBus()) {
				return CMD_ERROR;
			}

			const bool primary = action == CO_SHARE_PRIMARY;
			OrderList *src_orders = primary ? src->GetPrimaryOrderList() : src->orders;
			/* Player-created schedules are never shared as a vehicle's home list. */
			if (primary && src_orders != nullptr && src_orders->IsPlayerCreated()) return CommandCost(STR_ERROR_CAN_T_SHARE_ORDER_LIST);
			VehicleFlags src_flags = src->vehicle_flags;
			if (src_orders != nullptr && src_orders != src->orders) {
				src_flags.Set(VehicleFlag::ScheduledDispatch, src_orders->IsDispatchEnabled());
				src_flags.Set(VehicleFlag::TimetableSeparation, src_orders->IsSeparationEnabled());
			}

			/* Is the vehicle already in the shared list? */
			if (primary ? (src_orders != nullptr && src_orders == dst->orders) : src->FirstShared() == dst->FirstShared()) return CMD_ERROR;

			for (const Order *order : src_orders == nullptr ? OrderIterateWrapper<const Order>(nullptr, nullptr) : std::as_const(*src_orders).Orders()) {
				if (OrderGoesToStation(dst, order)) {
					/* Allow copying unreachable destinations if they were already unreachable for the source.
					 * This is basically to allow cloning / autorenewing / autoreplacing vehicles, while the stations
					 * are temporarily invalid due to reconstruction. */
					const Station *st = Station::GetIfValid(order->GetDestination().ToStationID());
					if (st != nullptr && CanVehicleUseStation(src, st) && !CanVehicleUseStation(dst, st)) {
						return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_COPY_SHARE_ORDER, GetVehicleCannotUseStationReason(dst, st));
					}
				}
				if (OrderGoesToRoadDepot(dst, order)) {
					const Depot *dp = Depot::GetIfValid(order->GetDestination().ToDepotID());
					if (dp != nullptr && (GetRoadTypesOfDepot(*dp) & RoadVehicle::From(dst)->compatible_roadtypes).None()) {
						return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_COPY_SHARE_ORDER, RoadTypeIsTram(RoadVehicle::From(dst)->roadtype) ? STR_ERROR_NO_STOP_COMPATIBLE_TRAM_TYPE : STR_ERROR_NO_STOP_COMPATIBLE_ROAD_TYPE);
					}
				}
			}

			/* Check for aircraft range limits. */
			if (dst->type == VehicleType::Aircraft && !CheckAircraftOrderDistance(Aircraft::From(dst), src, src_orders)) {
				return CommandCost(STR_ERROR_AIRCRAFT_NOT_ENOUGH_RANGE);
			}

			if (src_orders == nullptr && !OrderList::CanAllocateItem()) {
				return CommandCost(STR_ERROR_NO_MORE_SPACE_FOR_ORDERS);
			}

			if (flags.Test(DoCommandFlag::Execute)) {
				/* If the destination vehicle had a OrderList, destroy it.
				 * We reset the order indices, if the new orders are different.
				 * (We mainly do this to keep the order indices valid and in range.) */
				DeleteVehicleOrders(dst, false, ShouldResetOrderIndicesOnOrderCopy(src_orders, dst));
				dst->dispatch_records.clear();

				dst->orders = src_orders;

				/* A source executing a schedule is not in its home list's shared chain. */
				if (src_orders != nullptr && src_orders != src->orders) {
					src_orders->AssignVehicle(dst);
				} else {
					dst->AddToShared(src);
				}
				/* AddToShared may have created a new list when src had none. */
				dst->primary_order = dst->orders->index;
				dst->primary_order_index = INVALID_VEH_ORDER_ID;
				InvalidatePrimaryOrderSharingWindows(dst->primary_order);

				/* Set automation bit if target has it. */
				if (src_flags.Test(VehicleFlag::AutomateTimetable)) {
					dst->vehicle_flags.Set(VehicleFlag::AutomateTimetable);
				} else {
					dst->vehicle_flags.Reset(VehicleFlag::AutomateTimetable);
				}
				/* Set auto separation bit if target has it. */
				if (src_flags.Test(VehicleFlag::TimetableSeparation)) {
					dst->vehicle_flags.Set(VehicleFlag::TimetableSeparation);
				} else {
					dst->vehicle_flags.Reset(VehicleFlag::TimetableSeparation);
				}
				/* Set manual dispatch bit if target has it. */
				if (src_flags.Test(VehicleFlag::ScheduledDispatch)) {
					dst->vehicle_flags.Set(VehicleFlag::ScheduledDispatch);
				} else {
					dst->vehicle_flags.Reset(VehicleFlag::ScheduledDispatch);
				}
				dst->vehicle_flags.Reset(VehicleFlag::AutofillTimetable);
				dst->vehicle_flags.Reset(VehicleFlag::AutofillPreserveWaitTime);

				dst->StopSeparation();

				InvalidateVehicleOrder(dst, VIWD_REMOVE_ALL_ORDERS);
				InvalidateVehicleOrder(src, VIWD_MODIFY_ORDERS);

				InvalidateWindowClassesData(GetWindowClassForVehicleType(dst->type));
				InvalidateWindowClassesData(WindowClass::DepartureBoard);

				CheckAdvanceVehicleOrdersAfterClone(dst, flags);
			}
			break;
		}

		case CO_COPY_PRIMARY:
		case CO_COPY: {
			Vehicle *src = Vehicle::GetIfValid(veh_src);

			/* Sanity checks */
			if (src == nullptr || !IsCompanyBuildableVehicleType(src) || !src->IsPrimaryVehicle() || dst->type != src->type || dst == src) return CMD_ERROR;

			if (!IsInfrastructureSharingEnabled(src->type)) {
				CommandCost ret = CheckOwnership(src->owner);
				if (ret.Failed()) return ret;
			}

			const bool primary = action == CO_COPY_PRIMARY;
			OrderList *src_orders = primary ? src->GetPrimaryOrderList() : src->orders;
			VehicleFlags src_flags = src->vehicle_flags;
			if (src_orders != nullptr && src_orders != src->orders) {
				src_flags.Set(VehicleFlag::ScheduledDispatch, src_orders->IsDispatchEnabled());
				src_flags.Set(VehicleFlag::TimetableSeparation, src_orders->IsSeparationEnabled());
			}

			/* Trucks can't copy all the orders from busses (and visa versa),
			 * and neither can helicopters and aircraft. */
			for (const Order *order : src_orders == nullptr ? OrderIterateWrapper<const Order>(nullptr, nullptr) : std::as_const(*src_orders).Orders()) {
				if (OrderGoesToStation(dst, order)) {
					const Station *st = Station::GetIfValid(order->GetDestination().ToStationID());
					if (st != nullptr && !CanVehicleUseStation(dst, st)) {
						return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_COPY_SHARE_ORDER, GetVehicleCannotUseStationReason(dst, st));
					}
				}
				if (OrderGoesToRoadDepot(dst, order)) {
					const Depot *dp = Depot::GetIfValid(order->GetDestination().ToDepotID());
					if (dp != nullptr && (GetRoadTypesOfDepot(*dp) & RoadVehicle::From(dst)->compatible_roadtypes).None()) {
						return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_COPY_SHARE_ORDER, RoadTypeIsTram(RoadVehicle::From(dst)->roadtype) ? STR_ERROR_NO_STOP_COMPATIBLE_TRAM_TYPE : STR_ERROR_NO_STOP_COMPATIBLE_ROAD_TYPE);
					}
				}
			}

			/* Check for aircraft range limits. */
			if (dst->type == VehicleType::Aircraft && !CheckAircraftOrderDistance(Aircraft::From(dst), src, src_orders)) {
				return CommandCost(STR_ERROR_AIRCRAFT_NOT_ENOUGH_RANGE);
			}

			/* make sure there are orders available */
			if (!OrderList::CanAllocateItem()) {
				return CommandCost(STR_ERROR_NO_MORE_SPACE_FOR_ORDERS);
			}

			if (flags.Test(DoCommandFlag::Execute)) {
				/* Snapshot before deleting destination orders: its old list may be the source's home. */
				const bool reset_order_indices = ShouldResetOrderIndicesOnOrderCopy(src_orders, dst);
				const PassengerTariff tariff = src_orders ? src_orders->passenger_tariff : PassengerTariff{};
			LegacyScheduleFare legacy_fare = src_orders ? src_orders->legacy_schedule_fare : LegacyScheduleFare{};
				std::vector<Order> dst_orders;
				std::vector<DispatchSchedule> dispatch_schedules;
				if (src_orders != nullptr) {
					for (const Order *order : src_orders->Orders()) {
						dst_orders.emplace_back(*order); // clone order
						TraceRestrictRemoveNonOwnedReferencesFromOrder(&dst_orders.back(), dst->owner);
					}
					dispatch_schedules = src_orders->GetScheduledDispatchScheduleSet();
				}

				/* Detach instead of clearing a list still needed by a vehicle executing a schedule. */
				const bool keep_orderlist = dst->orders == nullptr || !OrderListIsSomeonesHome(dst->orders);
				DeleteVehicleOrders(dst, keep_orderlist, reset_order_indices);
				dst->dispatch_records.clear();
				if (dst->orders != nullptr) {
					assert(dst->orders->GetNumOrders() == 0);
					assert(!dst->orders->IsShared());
					delete dst->orders;
					dst->orders = nullptr;
				}
				assert(OrderList::CanAllocateItem());
				dst->orders = OrderList::Create(std::move(dst_orders), dst);
				dst->primary_order = dst->orders->index;
				dst->primary_order_index = INVALID_VEH_ORDER_ID;

				/* Copy over scheduled dispatch data */
				dst->orders->passenger_tariff = tariff;
				dst->orders->legacy_schedule_fare = std::move(legacy_fare);
				dst->orders->GetScheduledDispatchScheduleSet() = std::move(dispatch_schedules);
				for (DispatchSchedule &ds : dst->orders->GetScheduledDispatchScheduleSet()) {
					ds.ResetStateAfterClone();
				}

				dst->orders->SetDispatchEnabled(src_flags.Test(VehicleFlag::ScheduledDispatch));
				dst->orders->SetSeparationEnabled(src_flags.Test(VehicleFlag::TimetableSeparation));

				/* Set automation bit if target has it. */
				if (src_flags.Test(VehicleFlag::AutomateTimetable)) {
					dst->vehicle_flags.Set(VehicleFlag::AutomateTimetable);
					dst->vehicle_flags.Reset(VehicleFlag::AutofillTimetable);
					dst->vehicle_flags.Reset(VehicleFlag::AutofillPreserveWaitTime);
				} else {
					dst->vehicle_flags.Reset(VehicleFlag::AutomateTimetable);
				}
				/* Set auto separation bit if target has it. */
				if (src_flags.Test(VehicleFlag::TimetableSeparation)) {
					dst->vehicle_flags.Set(VehicleFlag::TimetableSeparation);
				} else {
					dst->vehicle_flags.Reset(VehicleFlag::TimetableSeparation);
				}
				/* Set manual dispatch bit if target has it. */
				if (src_flags.Test(VehicleFlag::ScheduledDispatch)) {
					dst->vehicle_flags.Set(VehicleFlag::ScheduledDispatch);
				} else {
					dst->vehicle_flags.Reset(VehicleFlag::ScheduledDispatch);
				}

				InvalidateVehicleOrder(dst, VIWD_REMOVE_ALL_ORDERS);

				InvalidateWindowClassesData(GetWindowClassForVehicleType(dst->type));
				InvalidateWindowClassesData(WindowClass::DepartureBoard);

				CheckAdvanceVehicleOrdersAfterClone(dst, flags);
			}
			break;
		}

		case CO_UNSHARE: return DecloneOrder(dst, flags);
		default: return CMD_ERROR;
	}

	return CommandCost();
}

/**
 * Insert the orders of another vehicle into a vehicle's orders or into a
 * player-created order list.
 * @param flags operation to perform
 * @param target_type whether #target_id names a vehicle or a standalone order list
 * @param target_id destination vehicle or order list id
 * @param veh_src source vehicle to copy orders from
 * @param insert_pos position to insert orders
 * @return the cost of this operation or an error
 */
CommandCost CmdInsertOrdersFromVehicle(DoCommandFlags flags, OrderTargetType target_type, uint32_t target_id, VehicleID veh_src, VehicleOrderID insert_pos)
{
	const bool is_list = target_type == OrderTargetType::OrderList;
	Vehicle *dst = nullptr;
	OrderList *ol = nullptr;
	if (is_list) {
		ol = GetStandaloneOrderList(target_id);
		if (ol == nullptr) return CMD_ERROR;
	} else if (target_type == OrderTargetType::Vehicle) {
		dst = Vehicle::GetIfValid(VehicleID(target_id));
		if (dst == nullptr || !IsCompanyBuildableVehicleType(dst) || !dst->IsPrimaryVehicle()) return CMD_ERROR;
	} else {
		return CMD_ERROR;
	}

	CommandCost ret = CheckOwnership(is_list ? ol->GetCompany() : dst->owner);
	if (ret.Failed()) return ret;

	const Vehicle *src = Vehicle::GetIfValid(veh_src);

	/* Sanity checks */
	if (src == nullptr || !IsCompanyBuildableVehicleType(src) || !src->IsPrimaryVehicle()) return CMD_ERROR;
	if (is_list) {
		/* A schedule cannot import the orders of a vehicle that is running it. */
		if (src->orders == ol) return CMD_ERROR;
	} else if (dst->type != src->type || dst == src || src->FirstShared() == dst->FirstShared()) {
		return CMD_ERROR;
	}

	const VehicleOrderID target_order_count = is_list ? ol->GetNumOrders() : dst->GetNumOrders();
	if (insert_pos > target_order_count) return CMD_ERROR;

	if (!IsInfrastructureSharingEnabled(src->type)) {
		CommandCost ret = CheckOwnership(src->owner);
		if (ret.Failed()) return ret;
	}

	if (src->orders == nullptr || src->GetNumOrders() == 0) return CommandCost();

	if (src->GetNumOrders() + target_order_count > MAX_VEH_ORDER_ID) return CommandCost(STR_ERROR_TOO_MANY_ORDERS);

	const bool target_has_unbunching = is_list ? StandaloneHasUnbunchingOrder(ol) : dst->HasUnbunchingOrder();
	if (target_has_unbunching) {
		if (src->HasFullLoadOrder()) return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_COPY_SHARE_ORDER, STR_ERROR_UNBUNCHING_NO_UNBUNCHING_FULL_LOAD);
		if (src->HasUnbunchingOrder()) return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_COPY_SHARE_ORDER, STR_ERROR_UNBUNCHING_ONLY_ONE_ALLOWED);
		if (src->HasConditionalOrder()) return CommandCost::DualErrorMessage(STR_ERROR_CAN_T_COPY_SHARE_ORDER, STR_ERROR_UNBUNCHING_NO_UNBUNCHING_CONDITIONAL);
	}

	const VehicleOrderID new_orders_start = target_order_count;
	const uint existing_schedule_count = is_list ? ol->GetScheduledDispatchScheduleCount() : ((dst->orders != nullptr) ? dst->orders->GetScheduledDispatchScheduleCount() : 0);

	if (is_list) {
		std::vector<Order> new_orders;
		new_orders.reserve(src->GetNumOrders());
		for (const Order *src_order : src->Orders()) {
			/* Clone order and adjust references to the inserted block. */
			Order order(*src_order);
			TraceRestrictRemoveNonOwnedReferencesFromOrder(&order, ol->GetCompany());
			if (order.IsType(OT_CONDITIONAL)) {
				order.SetConditionSkipToOrder(order.GetConditionSkipToOrder() + new_orders_start);
				if (order.GetConditionVariable() == OrderConditionVariable::DispatchSlot && order.GetConditionDispatchScheduleID() != UINT16_MAX) {
					order.SetConditionDispatchScheduleID(static_cast<uint16_t>(order.GetConditionDispatchScheduleID() + existing_schedule_count));
				}
			}
			if (order.GetDispatchScheduleIndex() >= 0) {
				order.SetDispatchScheduleIndex(order.GetDispatchScheduleIndex() + existing_schedule_count);
			}

			CommandCost ret = ValidateStandaloneNewOrder(order);
			if (ret.Failed()) return ret;

			new_orders.push_back(std::move(order));
		}

		if (flags.Test(DoCommandFlag::Execute)) {
			const std::vector<DispatchSchedule> &src_scheds = src->orders->GetScheduledDispatchScheduleSet();
			std::vector<DispatchSchedule> &dst_scheds = ol->GetScheduledDispatchScheduleSet();
			dst_scheds.reserve(dst_scheds.size() + src_scheds.size());
			for (const DispatchSchedule &src_ds : src_scheds) {
				dst_scheds.push_back(src_ds);
				dst_scheds.back().ResetStateAfterClone();
			}

			for (Order &order : new_orders) {
				ol->InsertOrderAt(std::move(order), ol->GetNumOrders());
			}
			if (insert_pos != new_orders_start) {
				CmdMoveOrder(flags, OrderTargetType::OrderList, ol->index.base(), new_orders_start, insert_pos, static_cast<uint16_t>(new_orders.size()));
			} else {
				StandaloneListInsertUpdateVehicles(ol, new_orders_start);
			}
			InvalidateStandaloneOrderGUIs();
		}
		return CommandCost();
	}

	/* make sure there are orders available */
	if (dst->orders == nullptr && !OrderList::CanAllocateItem()) {
		return CommandCost(STR_ERROR_NO_MORE_SPACE_FOR_ORDERS);
	}

	/* Copy over scheduled dispatch data */
	if (flags.Test(DoCommandFlag::Execute)) {
		if (dst->orders == nullptr) {
			dst->orders = OrderList::Create(nullptr, dst);
			dst->primary_order = dst->orders->index;
		}

		const std::vector<DispatchSchedule> &src_scheds = src->orders->GetScheduledDispatchScheduleSet();
		std::vector<DispatchSchedule> &dst_scheds = dst->orders->GetScheduledDispatchScheduleSet();
		dst_scheds.reserve(dst_scheds.size() + src_scheds.size());
		for (const DispatchSchedule &src_ds : src_scheds) {
			dst_scheds.push_back(src_ds);
			dst_scheds.back().ResetStateAfterClone();
		}
	}

	for (const Order *src_order : src->Orders()) {
		/* Clone order and link in list */
		Order order(*src_order);
		TraceRestrictRemoveNonOwnedReferencesFromOrder(&order, dst->owner);
		if (order.IsType(OT_CONDITIONAL)) {
			order.SetConditionSkipToOrder(order.GetConditionSkipToOrder() + new_orders_start);
			if (order.GetConditionVariable() == OrderConditionVariable::DispatchSlot && order.GetConditionDispatchScheduleID() != UINT16_MAX) {
				order.SetConditionDispatchScheduleID(static_cast<uint16_t>(order.GetConditionDispatchScheduleID() + existing_schedule_count));
			}
		}
		if (order.GetDispatchScheduleIndex() >= 0) {
			order.SetDispatchScheduleIndex(order.GetDispatchScheduleIndex() + existing_schedule_count);
		}

		CommandCost ret = PreInsertOrderCheck(dst, order, {CmdInsertOrderIntlFlag::AllowLoadByCargoType, CmdInsertOrderIntlFlag::NoUnbunchChecks, CmdInsertOrderIntlFlag::NoConditionTargetCheck});
		if (ret.Failed()) {
			if (flags.Test(DoCommandFlag::Execute)) {
				/* Remove partially inserted orders */
				while (dst->GetNumOrders() > new_orders_start) {
					dst->orders->DeleteOrderAt(dst->GetNumOrders() - 1);
				}
			}
			return ret;
		}

		if (flags.Test(DoCommandFlag::Execute)) dst->orders->InsertOrderAt(std::move(order), dst->GetNumOrders());
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		CmdMoveOrder(flags, OrderTargetType::Vehicle, dst->index.base(), new_orders_start, insert_pos, dst->GetNumOrders() - new_orders_start);

		for (Vehicle *u = dst->FirstShared(); u != nullptr; u = u->NextShared()) {
			u->ResetDepotUnbunching();

			InvalidateVehicleOrder(u, VIWD_MODIFY_ORDERS);
		}
		InvalidateWindowClassesData(GetWindowClassForVehicleType(dst->type));
		InvalidateWindowClassesData(WindowClass::DepartureBoard);
	}

	return CommandCost();
}

/**
 * Add/remove refit orders from an order
 * @param flags operation to perform
 * @param veh VehicleIndex of the vehicle having the order
 * @param order_number number of order to modify
 * @param cargo CargoType
 * @return the cost of this operation or an error
 */
CommandCost CmdOrderRefit(DoCommandFlags flags, VehicleID veh, VehicleOrderID order_number, CargoType cargo)
{
	if (cargo >= NUM_CARGO && cargo != CARGO_NO_REFIT && cargo != CARGO_AUTO_REFIT) return CMD_ERROR;

	Vehicle *v = Vehicle::GetIfValid(veh);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	/* Road vehicle transport: the built-in "Vehicles (Car)" cargo is selectable as an order refit
	 * target like any other cargo, and a chain may be converted from normal cargo to road vehicle
	 * transport and back through station/depot orders as well. */
	Order *order = v->GetOrder(order_number);
	if (order == nullptr) return CMD_ERROR;

	if (!order->IsType(OT_GOTO_DEPOT) && !order->IsType(OT_GOTO_STATION)) return CMD_ERROR;

	/* Automatic refit cargo is only supported for goto station orders. */
	if (cargo == CARGO_AUTO_REFIT && !order->IsType(OT_GOTO_STATION) && !order->IsExternalTripOrder()) return CMD_ERROR;

	if (order->GetLoadType() == OrderLoadType::NoLoad) return CMD_ERROR;

	if (flags.Test(DoCommandFlag::Execute)) {
		order->SetRefit(cargo);

		/* Make the depot order an 'always go' order. */
		if (cargo != CARGO_NO_REFIT && order->IsType(OT_GOTO_DEPOT) && !order->IsExternalTripOrder()) {
			order->SetDepotOrderType(OrderDepotTypeFlags{order->GetDepotOrderType()}.Reset(OrderDepotTypeFlag::Service));
			order->SetDepotActionType((OrderDepotActionFlags)(order->GetDepotActionType() & ~(ODATFB_HALT | ODATFB_SELL)));
		}

		for (Vehicle *u = v->FirstShared(); u != nullptr; u = u->NextShared()) {
			/* Update any possible open window of the vehicle */
			InvalidateVehicleOrder(u, VIWD_MODIFY_ORDERS);

			/* If the vehicle has already got the order to modify as the current order, then update the current order as well */
			if (u->cur_real_order_index == order_number && (!order->IsType(OT_GOTO_DEPOT) || u->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders))) {
				u->current_order.SetRefit(cargo);
			}
		}
	}

	return CommandCost();
}


/**
 * Check the orders of a vehicle, to see if there are invalid orders and stuff
 * @param v The vehicle to check.
 */
void CheckOrders(const Vehicle *v)
{
	/* Does the user want us to check things? */
	if (_settings_client.gui.order_review_system == OrderReviewSystem::Off) return;

	/* Ignore crashed vehicles. */
	if (v->vehstatus.Test(VehState::Crashed)) return;

	/* Maybe ignore stopped vehicles. */
	if (_settings_client.gui.order_review_system == OrderReviewSystem::ExcludeStopped && v->vehstatus.Test(VehState::Stopped)) return;

	/* Do nothing if we're not the first vehicle in a share-chain. */
	if (v->FirstShared() != v) return;

	/* Only check every 20 days, so that we don't flood the message log */
	/* The check is skipped entirely in case the current vehicle is virtual (a.k.a a 'template train') */
	if (v->owner == _local_company && v->day_counter % 20 == 0 && !v->IsVirtualOrCarried()) {
		StringID message = INVALID_STRING_ID;

		/* Check the order list */
		int n_st = 0;
		bool has_depot_order = false;
		bool has_execute_schedule_order = false; ///< Any execute-schedule, wait-couple or goto-couple order is present

		for (const Order *order : v->Orders()) {
			/* Dummy order? */
			if (order->IsType(OT_DUMMY)) {
				message = STR_NEWS_VEHICLE_HAS_VOID_ORDER;
				break;
			}
			/* Does station have a load-bay for this vehicle? */
			if (order->IsType(OT_GOTO_STATION)) {
				if (order->IsExternalFlightOrder()) {
					/* An external city is a stop too. Undefined flights are
					 * skipped at runtime, so they don't count as a stop. */
					if (ExternalCity::IsValidID(GetExternalOrderCity(*order))) n_st++;
					continue;
				}
				const Station *st = Station::GetIfValid(order->GetDestination().ToStationID());
				if (st == nullptr || !CanVehicleUseStation(v, st)) {
					message = STR_NEWS_VEHICLE_HAS_INVALID_ENTRY;
				}
				n_st++;
			}
			if (order->IsType(OT_GOTO_DEPOT)) {
				has_depot_order = true;
				/* Surface external trips call at an off-map city as well. */
				if (order->IsExternalTripOrder()) n_st++;
			}
			/* Lists taking part in coupling/dispatching may legitimately have
			 * few station orders; don't complain about those. */
			if (order->IsExecuteScheduleOrder() || order->IsType(OT_WAIT_COUPLE) || order->IsType(OT_GOTO_COUPLE)) {
				has_execute_schedule_order = true;
			}
		}

		/* Check if the last and the first order are the same, and the first order is a go to order */
		if (v->GetNumOrders() > 1 && v->orders->GetFirstOrder()->IsGotoOrder()) {
			const Order *last = v->GetLastOrder();

			if (v->orders->GetFirstOrder()->Equals(*last)) {
				message = STR_NEWS_VEHICLE_HAS_DUPLICATE_ENTRY;
			}
		}

		/* Do we only have 1 station in our order list? */
		if (n_st < 2 && !has_execute_schedule_order && message == INVALID_STRING_ID) message = STR_NEWS_VEHICLE_HAS_TOO_FEW_ORDERS;

#ifdef WITH_ASSERT
		if (v->orders != nullptr) v->orders->DebugCheckSanity();
#endif

		if (message == INVALID_STRING_ID && !has_depot_order && v->type != VehicleType::Aircraft) {
			if (_settings_client.gui.no_depot_order_warn == 1 ||
					(_settings_client.gui.no_depot_order_warn == 2 && _settings_game.difficulty.vehicle_breakdowns != VehicleBreakdowns::None)) {
				message = STR_NEWS_VEHICLE_NO_DEPOT_ORDER;
			}
		}

		/* We don't have a problem */
		if (message == INVALID_STRING_ID) return;

		AddVehicleAdviceNewsItem(AdviceType::Order, GetEncodedString(message, v->index), v->index);
	}
}

static bool _remove_order_from_all_vehicles_batch = false;
std::vector<uint32_t> _remove_order_from_all_vehicles_depots;

static bool IsBatchRemoveOrderDepotRemoved(DestinationID destination)
{
	if (static_cast<size_t>(destination.base() / 32) >= _remove_order_from_all_vehicles_depots.size()) return false;

	return HasBit(_remove_order_from_all_vehicles_depots[destination.base() / 32], destination.base() % 32);
}

enum class OrderDepotDestinationKind : uint8_t { Depot, Hangar };
using OrderDepotDestinationKinds = EnumBitSet<OrderDepotDestinationKind, uint8_t>;

static OrderDepotDestinationKind GetOrderDepotDestinationKind(VehicleType type)
{
	return type == VehicleType::Aircraft ? OrderDepotDestinationKind::Hangar : OrderDepotDestinationKind::Depot;
}

/** Invalidate matching station references without turning a via test into an unrestricted one. */
static bool ClearConditionalStationReferencesIf(Order &order, auto invalid)
{
	if (!order.IsType(OT_CONDITIONAL)) return false;
	const auto condition = order.GetConditionVariable();
	bool changed = false;
	if (ConditionVariableTestsCargoWaitingAmount(condition) && order.HasConditionViaStation() && invalid(order.GetConditionViaStationID())) {
		order.SetConditionViaStationID(StationID::Invalid());
		changed = true;
	}
	if (ConditionVariableHasStationID(condition) && invalid(order.GetConditionStationID())) {
		order.SetConditionStationID(StationID::Invalid());
		changed = true;
	}
	return changed;
}

bool Order::ClearConditionalStationReferences(StationID station)
{
	return station != StationID::Invalid() && ClearConditionalStationReferencesIf(*this, [station](StationID id) { return id == station; });
}

/** Clear optional destinations in place, retaining the rest of the order's policy. */
static bool ClearOptionalOrderStationsIf(Order &order, auto invalid_wait_station, auto invalid_return_airport)
{
	if (order.HasWaitCoupleStation() && invalid_wait_station(order.GetWaitCoupleStation())) {
		order.SetWaitCoupleStation(StationID::Invalid());
		return true;
	}
	if (order.HasExternalFlightReturnAirportField()) {
		const StationID airport = order.GetExternalReturnAirport();
		if (airport != StationID::Invalid() && invalid_return_airport(airport)) {
			order.SetExternalReturnAirport(StationID::Invalid());
			return true;
		}
	}
	return false;
}

static bool ClearRemovedOptionalOrderStations(Order &order, StationID removed)
{
	if (removed == StationID::Invalid()) return false;
	const auto matches = [removed](StationID id) { return id == removed; };
	return ClearOptionalOrderStationsIf(order, matches, matches);
}

/** Keep a void explicit entry and its travel time, but remove its stop and wait time. */
static void VoidDeletedOrderDestination(Order &order)
{
	order.InvalidateGuiOnRemove();
	const bool travel_timetabled = !order.HasNoTimetableTimes() && order.IsTravelTimetabled();
	order.SetWaitTimetabled(false);
	order.SetWaitTime(0);
	order.MakeDummy();
	order.SetTravelTimetabled(travel_timetabled);
}

/** Clean active snapshots separately, then visit every list exactly once, including unattached lists. */
template <typename Match>
static void RemoveOrderDestinations(Match match, StationID removed_station = StationID::Invalid())
{
	std::map<OrderListID, OrderDepotDestinationKinds> depot_kinds;
	for (Vehicle *v : Vehicle::Iterate()) {
		const auto kind = GetOrderDepotDestinationKind(v->type);
		if (match(v->current_order, OrderDepotDestinationKinds{kind}, true)) {
			v->current_order.MakeDummy();
			InvalidateWindowData(WindowClass::VehicleView, v->index);
		} else if (ClearRemovedOptionalOrderStations(v->current_order, removed_station)) {
			if (v->current_order.IsType(OT_WAIT_COUPLE)) v->SetDestTile(INVALID_TILE);
			InvalidateWindowData(WindowClass::VehicleView, v->index);
		} else if (v->current_order.ClearConditionalStationReferences(removed_station)) {
			InvalidateWindowData(WindowClass::VehicleView, v->index);
		}

		if (removed_station != StationID::Invalid() && v->type == VehicleType::Aircraft) {
			Aircraft *a = Aircraft::From(v);
			if (a->external_return_airport == removed_station) {
				a->external_return_airport = StationID::Invalid();
				a->external_return_airport_tile = INVALID_TILE;
			}
		}

		if (v->orders != nullptr) depot_kinds[v->orders->index].Set(kind);
		if (!v->IsExecutingSchedule()) continue;
		depot_kinds[v->primary_order].Set(kind);
		for (uint32_t frame : v->execute_schedule_stack) {
			depot_kinds[OrderListID{uint16_t(frame)}].Set(kind);
		}
	}

	bool any_changed = false;
	for (OrderList *list : OrderList::Iterate()) {
		if (list->IsScheduleGroup() || list->GetNumOrders() == 0) continue;
		/* Aircraft depot orders use the station namespace. Infer the namespace
		 * from active and suspended users. An unattached, untyped list can
		 * contain either kind: do not leave an ambiguous ID live for reuse. */
		auto kinds = OrderDepotDestinationKinds{OrderDepotDestinationKind::Depot, OrderDepotDestinationKind::Hangar};
		if (auto it = depot_kinds.find(list->index); it != depot_kinds.end()) kinds = it->second;

		bool changed = false;
		bool deleted_implicit = false;
		for (VehicleOrderID id = 0; id < list->GetNumOrders();) {
			Order *order = list->GetOrderAt(id);
			if (match(*order, kinds, false)) {
				changed = true;
				if (order->IsType(OT_IMPLICIT)) {
					DeleteOrderFromList(list, id, false);
					deleted_implicit = true;
					continue;
				}

				VoidDeletedOrderDestination(*order);
			} else if (ClearRemovedOptionalOrderStations(*order, removed_station) || order->ClearConditionalStationReferences(removed_station)) {
				changed = true;
			}
			++id;
		}
		if (!changed) continue;
		list->RecalculateDerivedCounters();
		ClearDanglingCoupleCheckPoints(list);
		if (deleted_implicit && list->GetFirstSharedVehicle() != nullptr) DeleteOrderWarnings(list->GetFirstSharedVehicle());
		for (Vehicle *v = list->GetFirstSharedVehicle(); v != nullptr; v = v->NextShared()) {
			v->ResetDepotUnbunching();
			InvalidateVehicleOrder(v, VIWD_MODIFY_ORDERS);
		}
		any_changed = true;
	}

	if (any_changed) {
		InvalidateStandaloneOrderListWindows(); // Also invalidates the destination refcount cache.
		InvalidateWindowClassesData(WindowClass::DepartureBoard);
		/* Orders now reference a different destination set: every cached route
		 * and forecast must be rebuilt, whatever the command type was. */
		PassengerServices::InvalidateStructure();
	}
}

void StartRemoveOrderFromAllVehiclesBatch()
{
	assert(_remove_order_from_all_vehicles_batch == false);
	_remove_order_from_all_vehicles_batch = true;
}

void StopRemoveOrderFromAllVehiclesBatch()
{
	assert(_remove_order_from_all_vehicles_batch == true);
	_remove_order_from_all_vehicles_batch = false;

	if (_remove_order_from_all_vehicles_depots.empty()) return;
	RemoveOrderDestinations([](const Order &order, OrderDepotDestinationKinds kinds, bool snapshot) {
		return order.IsType(OT_GOTO_DEPOT) && (order.IsExternalTripOrder() || kinds.Test(OrderDepotDestinationKind::Depot)) &&
				(snapshot || (order.GetDepotActionType() & ODATFB_NEAREST_DEPOT) == 0) &&
				IsBatchRemoveOrderDepotRemoved(order.GetDestination());
	});
	_remove_order_from_all_vehicles_depots.clear();
}

/**
 * Remove references to a deleted station, waypoint, depot or airport hangar from orders.
 * @param type The type of the order (OT_GOTO_[STATION|DEPOT|WAYPOINT]).
 * @param destination The deleted station, depot or waypoint ID.
 * @param hangar The destination is a StationID and only its hangar was removed.
 */
void RemoveOrderFromAllVehicles(OrderType type, DestinationID destination, bool hangar)
{
	if (destination == ((type == OT_GOTO_DEPOT && !hangar) ? DestinationID(DepotID::Invalid()) : DestinationID(StationID::Invalid()))) return;

	OrderBackup::RemoveOrder(type, destination, hangar);

	const StationID removed_station = type == OT_GOTO_STATION ? destination.ToStationID() : StationID::Invalid();
	if (removed_station != StationID::Invalid()) {
		/* Backups without a shared vehicle hold their own order copies. Keep
		 * those backups if only an optional destination was removed. */
		for (OrderBackup *backup : OrderBackup::Iterate()) {
			for (Order *order : backup->Orders()) ClearRemovedOptionalOrderStations(*order, removed_station);
		}
		/* Coupling target and check point references also point at the station;
		 * clear them before its numeric ID can be reused. */
		ClearCoupleConditionReferences(CoupleReferenceKind::Station, removed_station.base());
	} else if (type == OT_GOTO_WAYPOINT) {
		/* Couple check points may target waypoints in the shared station ID pool. */
		ClearCoupleConditionReferences(CoupleReferenceKind::Waypoint, destination.ToStationID().base());
	}

	if (_remove_order_from_all_vehicles_batch && type == OT_GOTO_DEPOT && !hangar) {
		std::vector<uint32_t> &ids = _remove_order_from_all_vehicles_depots;
		uint32_t word_idx = destination.base() / 32;
		if (word_idx >= ids.size()) ids.resize(word_idx + 1);
		SetBit(ids[word_idx], destination.base() % 32);
		return;
	}

	const Station *airport = (hangar || type == OT_GOTO_STATION) ? Station::GetIfValid(destination.ToStationID()) : nullptr;
	const DepotID legacy_hangar = airport != nullptr && airport->airport.hangar != nullptr ? airport->airport.hangar->index : DepotID::Invalid();
	const Depot *colliding_depot = removed_station != StationID::Invalid() && legacy_hangar == DepotID::Invalid() ? Depot::GetIfValid(destination.ToDepotID()) : nullptr;
	const bool has_ground_depot = colliding_depot != nullptr && IsValidTile(colliding_depot->xy) && IsDepotTile(colliding_depot->xy) && !IsHangarTile(colliding_depot->xy);
	RemoveOrderDestinations([&](const Order &order, OrderDepotDestinationKinds kinds, bool snapshot) {
		const auto order_type = order.GetType();
		if (order_type == OT_GOTO_DEPOT) {
			/* The live copy of a nearest-depot order may already target the removed depot. */
			if (!snapshot && (order.GetDepotActionType() & ODATFB_NEAREST_DEPOT) != 0) return false;
			if (type == OT_GOTO_DEPOT && !hangar) {
				return (order.IsExternalTripOrder() || kinds.Test(OrderDepotDestinationKind::Depot)) && order.GetDestination() == destination;
			}
			if (order.IsExternalTripOrder() || !kinds.Test(OrderDepotDestinationKind::Hangar) || (!hangar && type != OT_GOTO_STATION)) return false;
			/* When a station without a hangar disappears, preserve a same-numbered
			 * real ground depot in an untyped list. If both targets really were
			 * possible, invalidate the ambiguous order rather than let the ID be reused. */
			if (!hangar && has_ground_depot && kinds.Test(OrderDepotDestinationKind::Depot)) return false;
			return order.GetDestination() == destination ||
					(legacy_hangar != DepotID::Invalid() && order.GetDestination() == legacy_hangar && !Station::IsValidID(order.GetDestination().ToStationID()));
		}
		if (hangar || order.GetDestination() != destination) return false;
		if (order_type == OT_LABEL && IsDestinationOrderLabelSubType(order.GetLabelSubType())) return type == OT_GOTO_STATION || type == OT_GOTO_WAYPOINT;
		return (order_type == OT_IMPLICIT ? OT_GOTO_STATION : order_type) == type;
	}, removed_station);
}

/** Clear coupling conditions in one order that refer to a deleted object. */
static bool ClearCoupleConditionReferencesInOrder(Order &order, CoupleReferenceKind kind, uint16_t id)
{
	bool changed = false;
	if (order.IsType(OT_GOTO_COUPLE)) {
		switch (kind) {
			case CoupleReferenceKind::Group:
				if (order.HasCoupleGroup() && order.GetCoupleGroup() == GroupID{id}) {
					order.SetCoupleGroup(GroupID::Invalid());
					changed = true;
				}
				break;
			case CoupleReferenceKind::Slot:
				if (order.HasCoupleSlot() && order.GetCoupleSlot() == TraceRestrictSlotID{id}) {
					order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
					changed = true;
				}
				break;
			case CoupleReferenceKind::SlotGroup:
				if (order.HasCoupleSlotGroup() && order.GetCoupleSlotGroup() == TraceRestrictSlotGroupID{id}) {
					order.SetCoupleSlotGroup(TraceRestrictSlotGroupID::Invalid());
					changed = true;
				}
				break;
			case CoupleReferenceKind::Station:
				if (order.HasCoupleStation() && order.GetCoupleStation() == StationID{id}) {
					order.SetCoupleStation(StationID::Invalid());
					changed = true;
				}
				if (order.HasCoupleCheckPoint() && order.GetCoupleCheckPoint() == StationID{id}) {
					order.SetCoupleCheckPoint(StationID::Invalid());
					changed = true;
				}
				break;
			case CoupleReferenceKind::Waypoint:
				if (order.HasCoupleCheckPoint() && order.GetCoupleCheckPoint() == StationID{id}) {
					order.SetCoupleCheckPoint(StationID::Invalid());
					changed = true;
				}
				break;
		}
	} else if (order.IsType(OT_WAIT_COUPLE)) {
		switch (kind) {
			case CoupleReferenceKind::Group:
				if (order.HasWaitCouplePartnerGroup() && order.GetWaitCouplePartnerGroup() == GroupID{id}) {
					order.SetWaitCouplePartnerGroup(GroupID::Invalid());
					changed = true;
				}
				break;
			case CoupleReferenceKind::Slot:
				if (order.HasWaitCouplePartnerSlot() && order.GetWaitCouplePartnerSlot() == TraceRestrictSlotID{id}) {
					order.SetWaitCouplePartnerSlot(TraceRestrictSlotID::Invalid());
					changed = true;
				}
				break;
			case CoupleReferenceKind::SlotGroup:
				if (order.HasWaitCouplePartnerSlotGroup() && order.GetWaitCouplePartnerSlotGroup() == TraceRestrictSlotGroupID{id}) {
					order.SetWaitCouplePartnerSlotGroup(TraceRestrictSlotGroupID::Invalid());
					changed = true;
				}
				break;
			case CoupleReferenceKind::Station:
				if (order.HasWaitCoupleStation() && order.GetWaitCoupleStation() == StationID{id}) {
					order.SetWaitCoupleStation(StationID::Invalid());
					changed = true;
				}
				break;
			case CoupleReferenceKind::Waypoint:
				break;
		}
	}
	return changed;
}

/**
 * Remove coupling conditions that point to a deleted group, slot, slot group or
 * station from every order carrier: live current orders, order lists and backups.
 * The reference becomes "any" before the object's ID can be reused.
 */
void ClearCoupleConditionReferences(CoupleReferenceKind kind, uint16_t id)
{
	bool any_changed = false;
	for (Vehicle *v : Vehicle::Iterate()) {
		if (ClearCoupleConditionReferencesInOrder(v->current_order, kind, id)) {
			if (kind == CoupleReferenceKind::Station && v->current_order.IsType(OT_WAIT_COUPLE)) v->SetDestTile(INVALID_TILE);
			InvalidateWindowData(WindowClass::VehicleView, v->index);
			any_changed = true;
		}
	}
	for (OrderList *ol : OrderList::Iterate()) {
		if (ol->IsScheduleGroup()) continue;
		bool changed = false;
		for (Order *order : ol->Orders()) changed |= ClearCoupleConditionReferencesInOrder(*order, kind, id);
		if (!changed) continue;
		ol->RecalculateDerivedCounters();
		for (Vehicle *v = ol->GetFirstSharedVehicle(); v != nullptr; v = v->NextShared()) InvalidateVehicleOrder(v, VIWD_MODIFY_ORDERS);
		any_changed = true;
	}
	for (OrderBackup *ob : OrderBackup::Iterate()) {
		for (Order *order : ob->Orders()) ClearCoupleConditionReferencesInOrder(*order, kind, id);
	}
	if (any_changed) {
		ClearOrderDestinationRefcountMap();
		InvalidateStandaloneOrderGUIs();
		InvalidateWindowClassesData(WindowClass::VehicleOrders);
		InvalidateWindowClassesData(WindowClass::VehicleTimetable);
		InvalidateWindowClassesData(WindowClass::DepartureBoard);
	}
}

/**
 * Repair stale station references in unattached lists from saves made before
 * station deletion covered those lists. Once an ID has already been reused by
 * a valid target of the same kind, the save cannot distinguish it from the
 * original target. Do not revisit active lists, live orders or cargo routing.
 */
void RepairDormantOrderStationReferences()
{
	const auto invalid_station = [](StationID id) { return id != StationID::Invalid() && !Station::IsValidID(id); };
	const auto invalid_wait_station = [](StationID id) {
		const Station *st = Station::GetIfValid(id);
		return st == nullptr || !st->facilities.Test(StationFacility::Train);
	};
	const auto invalid_return_airport = [](StationID id) {
		const Station *st = Station::GetIfValid(id);
		return st == nullptr || !st->facilities.Test(StationFacility::Airport);
	};
	bool any_changed = false;
	for (OrderList *list : OrderList::Iterate()) {
		if (list->IsScheduleGroup() || list->GetFirstSharedVehicle() != nullptr) continue;

		bool changed = false;
		bool removed_destination = false;
		for (VehicleOrderID id = 0; id < list->GetNumOrders();) {
			Order *order = list->GetOrderAt(id);
			const StationID dest = order->GetDestination().ToStationID();
			bool invalid_destination = false;
			switch (order->GetType()) {
				case OT_GOTO_STATION:
					/* External flights encode a pseudo-destination, not a regular stop. */
					invalid_destination = !order->IsExternalFlightOrder() && !Station::IsValidID(dest);
					break;
				case OT_IMPLICIT:
					invalid_destination = !Station::IsValidID(dest);
					break;
				case OT_GOTO_WAYPOINT:
					invalid_destination = !Waypoint::IsValidID(dest);
					break;
				case OT_LABEL:
					invalid_destination = IsDestinationOrderLabelSubType(order->GetLabelSubType()) && !BaseStation::IsValidID(dest);
					break;
				default:
					break;
			}

			if (invalid_destination) {
				changed = removed_destination = true;
				if (order->IsType(OT_IMPLICIT)) {
					DeleteOrderFromList(list, id, false);
					continue;
				}
				VoidDeletedOrderDestination(*order);
			} else if (ClearConditionalStationReferencesIf(*order, invalid_station) || ClearOptionalOrderStationsIf(*order, invalid_wait_station, invalid_return_airport)) {
				changed = true;
			}
			++id;
		}
		if (!changed) continue;
		if (removed_destination) ClearDanglingCoupleCheckPoints(list);
		list->RecalculateDerivedCounters();
		any_changed = true;
	}
	if (any_changed) ClearOrderDestinationRefcountMap();
}

/**
 * Checks if a vehicle has a depot in its order list.
 * @return True iff at least one order is a depot order.
 */
bool Vehicle::HasDepotOrder() const
{
	for (const Order *order : this->Orders()) {
		if (order->IsType(OT_GOTO_DEPOT)) return true;
	}

	return false;
}


/**
 * Free a vehicle-owned order list that served as the home of execute-schedule
 * vehicles when the last reference to it is gone.
 * @param home the order list to maybe free
 */
static void FreeOrphanedExecuteScheduleHome(OrderList *home)
{
	if (home == nullptr || home->IsPlayerCreated()) return;
	if (home->GetNumVehicles() != 0) return;
	for (const Vehicle *u : Vehicle::Iterate()) {
		/* A vehicle keeps the list alive whenever it names it as its home, whether or not it
		 * currently has any orders of its own. */
		if (u->primary_order == home->index) return;
	}
	home->FreeChain(false);
}

/** Attach a prepared private active-list copy without discarding execute-schedule context. */
void SetDecoupleWaitOrderList(Vehicle *v, OrderList *orders)
{
	OrderList *old = v->orders;
	const bool executing = v->IsExecutingSchedule();
	const VehicleFlags flags = v->vehicle_flags;
	const int32_t lateness = v->lateness_counter;
	DeleteOrderWarnings(v);
	if (old != nullptr) {
		extern void UpdateDeparturesWindowVehicleFilter(const OrderList *order_list, bool remove);
		UpdateDeparturesWindowVehicleFilter(old, false);
		if (old->IsShared()) {
			v->RemoveFromShared();
		} else {
			old->RemoveVehicle(v);
		}
	}
	v->orders = orders;
	if (!executing) v->primary_order = orders->index;
	orders->Initialize(v);
	v->vehicle_flags = flags;
	v->lateness_counter = lateness;
	FreeOrphanedExecuteScheduleHome(old);
	ClearOrderDestinationRefcountMap();
	InvalidateVehicleOrder(v, VIWD_MODIFY_ORDERS);
}

/**
 * Delete all orders from a vehicle
 * @param v                   Vehicle whose orders to reset
 * @param keep_orderlist      If true, do not free the order list, only empty it.
 * @param reset_order_indices If true, reset cur_implicit_order_index and cur_real_order_index
 *                            and cancel the current full load order (if the vehicle is loading).
 *                            If false, _you_ have to make sure the order indices are valid after
 *                            your messing with them!
 */


void DeleteVehicleOrders(Vehicle *v, bool keep_orderlist, bool reset_order_indices)
{
	const OrderList *home = v->GetPrimaryOrderList();
	const OrderListID home_id = home == nullptr ? OrderListID::Invalid() : home->index;
	v->execute_schedule_stack.clear();
	DeleteOrderWarnings(v);
	InvalidateWindowClassesData(WindowClass::DepartureBoard);

	extern void UpdateDeparturesWindowVehicleFilter(const OrderList *order_list, bool remove);

	/* The vehicle may be away on an execute-schedule detour; in that case
	 * v->orders is the list being executed and the real home list is kept
	 * by primary_order. Drop the detour state first, then clean up the
	 * home list if nothing references it anymore. */
	OrderList *execute_home = nullptr;
	if (v->IsExecutingSchedule()) {
		execute_home = OrderList::GetIfValid(v->primary_order);
		v->primary_order = OrderListID::Invalid();
		v->primary_order_index = INVALID_VEH_ORDER_ID;
	}

	if (v->IsOrderListShared()) {
		/* Remove ourself from the shared order list. */
		UpdateDeparturesWindowVehicleFilter(v->orders, false);
		v->RemoveFromShared();
		v->orders = nullptr;
	} else if (v->orders != nullptr && v->orders->IsPlayerCreated()) {
		/* Only vehicle on a player-created list: detach it without modifying
		 * the list itself. The list is a shared resource and must stay intact. */
		UpdateDeparturesWindowVehicleFilter(v->orders, false);
		v->orders->RemoveVehicle(v);
		v->orders = nullptr;
	} else {
		CloseWindowById(GetWindowClassForVehicleType(v->type), VehicleListIdentifier(VehicleListType::VehicleSharedOrders, v->type, v->owner, v->index).ToWindowNumber());
		if (v->orders != nullptr) {
			if (!keep_orderlist && OrderListIsSomeonesHome(v->orders)) {
				/* The list has to survive: another vehicle, away on an execute-schedule detour, calls
				 * it home and has to resume into it. Emptying or destroying it would strand that
				 * vehicle. Leave the list alone and only detach this vehicle from its chain -- it must
				 * not stay in the chain with no orders, or joining the list later would allocate a
				 * brand new empty list for it. */
				UpdateDeparturesWindowVehicleFilter(v->orders, false);
				v->orders->RemoveVehicle(v);
				v->orders = nullptr;
			} else {
				/* Remove the orders */
				if (!keep_orderlist) UpdateDeparturesWindowVehicleFilter(v->orders, true);
				v->orders->FreeChain(keep_orderlist);
				if (!keep_orderlist) v->orders = nullptr;
			}
		}
	}

	/* Unbunching data is no longer valid. */
	v->ResetDepotUnbunching();

	if (v->orders == nullptr) {
		/* No orders left: the vehicle has no primary order list either. */
		v->primary_order = OrderListID::Invalid();
		v->primary_order_index = INVALID_VEH_ORDER_ID;
	}

	/* The vehicle is gone from the list it was executing; free its old home
	 * list if it was a detached vehicle-owned list nobody references anymore. */
	FreeOrphanedExecuteScheduleHome(execute_home);

	if (reset_order_indices) {
		v->cur_implicit_order_index = v->cur_real_order_index = 0;
		v->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
		if (v->current_order.IsAnyLoadingType()) {
			CancelLoadingDueToDeletedOrder(v);
		}
	}
	InvalidatePrimaryOrderSharingWindows(home_id);
}

/**
 * Delete all orders from a vehicle, without unsharing orders or freeing order lists
 * @param v                   Vehicle whose orders to reset
 * @param reset_order_indices If true, reset cur_implicit_order_index and cur_real_order_index
 *                            and cancel the current full load order (if the vehicle is loading).
 *                            If false, _you_ have to make sure the order indices are valid after
 *                            your messing with them!
 */
static void ClearVehicleOrders(Vehicle *v, bool reset_order_indices = true)
{
	if (v->orders == nullptr) return;

	DeleteOrderWarnings(v->FirstShared());
	InvalidateWindowClassesData(WindowClass::DepartureBoard);
	v->orders->FreeChain(true);

	for (Vehicle *u = v->FirstShared(); u != nullptr; u = u->NextShared()) {
		/* Unbunching data is no longer valid. */
		u->ResetDepotUnbunching();

		if (reset_order_indices) {
			u->cur_implicit_order_index = u->cur_real_order_index = 0;
			u->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
			if (u->current_order.IsAnyLoadingType()) {
				CancelLoadingDueToDeletedOrder(u);
			}
		}
	}
}

/**
 * Clamp the service interval to the correct min/max. The actual min/max values
 * depend on whether it's in days, minutes, or percent.
 * @param interval The proposed service interval.
 * @param ispercent Whether the interval is a percent.
 * @return The service interval clamped to use the chosen units.
 */
uint16_t GetServiceIntervalClamped(int interval, bool ispercent)
{
	/* Service intervals are in percents. */
	if (ispercent) return Clamp(interval, MIN_SERVINT_PERCENT, MAX_SERVINT_PERCENT);

	/* Service intervals are in minutes. */
	if (EconTime::UsingWallclockUnits(_game_mode == GameMode::Menu)) return Clamp(interval, MIN_SERVINT_MINUTES, MAX_SERVINT_MINUTES);

	/* Service intervals are in days. */
	return Clamp(interval, MIN_SERVINT_DAYS, MAX_SERVINT_DAYS);
}

/**
 *
 * Check if a vehicle has any valid orders.
 * @param v The vehicle to check.
 * @return \c false iff there are no valid orders.
 * @note Conditional orders are not considered valid destination orders
 */
static bool CheckForValidOrders(const Vehicle *v)
{
	for (const Order *order : v->Orders()) {
		switch (order->GetType()) {
		case OT_GOTO_STATION:
			if (order->IsExternalFlightOrder() && !ExternalCity::IsValidID(GetExternalOrderCity(*order))) break;
			return true;

		case OT_GOTO_WAYPOINT:
			return true;

			case OT_GOTO_DEPOT:
				if ((order->GetDepotActionType() & ODATFB_NEAREST_DEPOT) == 0) return true;
				break;

			default:
				break;
		}
	}

	return false;
}

/**
 * Compare the variable and value based on the given comparator.
 * @param occ The comparator to use.
 * @param variable The first parameter of the comparison.
 * @param value The second parameter.
 * @return The result of the comparator on the variable and value.
 */
bool OrderConditionCompare(OrderConditionComparator occ, int variable, int value)
{
	switch (occ) {
		case OrderConditionComparator::Equal:      return variable == value;
		case OrderConditionComparator::NotEqual:  return variable != value;
		case OrderConditionComparator::LessThan:   return variable <  value;
		case OrderConditionComparator::LessThanOrEqual: return variable <= value;
		case OrderConditionComparator::MoreThan:   return variable >  value;
		case OrderConditionComparator::MoreThanOrEqual: return variable >= value;
		case OrderConditionComparator::IsTrue:     return variable != 0;
		case OrderConditionComparator::IsFalse:    return variable == 0;
		default: NOT_REACHED();
	}
}

/* Get the number of free (train) platforms in a station.
 * @param st_id The StationID of the station.
 * @return The number of free train platforms.
 */
static uint16_t GetFreeStationPlatforms(StationID st_id)
{
	assert(Station::IsValidID(st_id));
	const Station *st = Station::Get(st_id);
	if (!st->facilities.Test(StationFacility::Train)) return 0;
	uint16_t counter = 0;
	for (TileIndex tile : st->train_station) {
		if (!st->TileBelongsToRailStation(tile)) continue;
		for (Track track : SetTrackBitIterator(GetRailStationPlatformBits(tile))) {
			const RailPlatformPosition start{tile, TrackToTrackdir(track)};
			if (start.Reverse().Next().IsContinuationOf(start)) continue;
			auto p = start;
			while (!HasBit(GetStationReservationTrackBits(p.tile), p.GetTrack())) {
				p = p.Next();
				if (!p.IsContinuationOf(start)) {
					++counter;
					break;
				}
			}
		}
	}
	return counter;
}

bool EvaluateDispatchSlotConditionalOrderVehicleRecord(const Order *order, const LastDispatchRecord &record)
{
	bool value = false;
	switch ((OrderDispatchConditionModes)GB(order->GetConditionValue(), ODCB_MODE_START, ODCB_MODE_COUNT)) {
		case ODCM_FIRST_LAST:
			if (HasBit(order->GetConditionValue(), ODFLCB_LAST_SLOT)) {
				value = HasBit(record.record_flags, LastDispatchRecord::RF_LAST_SLOT);
			} else {
				value = HasBit(record.record_flags, LastDispatchRecord::RF_FIRST_SLOT);
			}
			break;

		case OCDM_TAG: {
			uint8_t tag = (uint8_t)GB(order->GetConditionValue(), ODFLCB_TAG_START, ODFLCB_TAG_COUNT);
			value = HasBit(record.slot_flags, DispatchSlot::SDSF_FIRST_TAG + tag);
			break;
		}

		case OCDM_ROUTE_ID: {
			uint16_t route_id = order->GetXData2Low();
			value = (record.route_id == route_id);
			break;
		}
	}

	return OrderConditionCompare(order->GetConditionComparator(), value ? 1 : 0, 0);
}

const LastDispatchRecord *GetVehicleLastDispatchRecord(const Vehicle *v, uint16_t schedule_index)
{
	auto iter = v->dispatch_records.find(schedule_index);
	if (iter != v->dispatch_records.end()) return &(iter->second);

	return nullptr;
}

OrderConditionEvalResult EvaluateDispatchSlotConditionalOrder(const Order *order, std::span<const DispatchSchedule> schedules, StateTicks state_ticks, GetVehicleLastDispatchRecordFunctor get_vehicle_record)
{
	OrderConditionEvalResult::Type result_type = OrderConditionEvalResult::Type::Certain;

	uint16_t schedule_index = order->GetConditionDispatchScheduleID();
	if (schedule_index >= schedules.size()) return OrderConditionEvalResult(false, result_type);
	const DispatchSchedule &sched = schedules[schedule_index];

	const OrderDispatchConditionSources src = (OrderDispatchConditionSources)GB(order->GetConditionValue(), ODCB_SRC_START, ODCB_SRC_COUNT);
	if (src == ODCS_VEH) {
		/* Don't set predicted for vehicle record tests */

		const LastDispatchRecord *record = get_vehicle_record(schedule_index);
		if (record == nullptr) return OrderConditionEvalResult(OrderConditionCompare(order->GetConditionComparator(), 0, 0), result_type);

		return OrderConditionEvalResult(EvaluateDispatchSlotConditionalOrderVehicleRecord(order, *record), result_type);
	}

	if (sched.GetScheduledDispatch().empty()) return OrderConditionEvalResult(false, result_type);

	result_type = OrderConditionEvalResult::Type::Predicted;

	int32_t offset;
	switch (src) {
		case ODCS_LAST: {
			int32_t last = sched.GetScheduledDispatchLastDispatch();
			if (last == INVALID_SCHEDULED_DISPATCH_OFFSET) {
				/* No last dispatched */
				return OrderConditionEvalResult(OrderConditionCompare(order->GetConditionComparator(), 0, 0), result_type);
			}
			if (last < 0) {
				last += sched.GetScheduledDispatchDuration() * (1 + (-last / sched.GetScheduledDispatchDuration()));
			}
			offset = last % sched.GetScheduledDispatchDuration();
			break;
		}

		case ODCS_NEXT: {
			StateTicks slot = GetScheduledDispatchTime(sched, state_ticks).first;
			if (slot == INVALID_STATE_TICKS) {
				/* No next dispatch */
				return OrderConditionEvalResult(OrderConditionCompare(order->GetConditionComparator(), 0, 0), result_type);
			}
			offset = (slot - sched.GetScheduledDispatchStartTick()).base() % sched.GetScheduledDispatchDuration();
			break;
		}

		default:
			NOT_REACHED();
	}

	bool value = false;
	switch ((OrderDispatchConditionModes)GB(order->GetConditionValue(), ODCB_MODE_START, ODCB_MODE_COUNT)) {
		case ODCM_FIRST_LAST:
			if (HasBit(order->GetConditionValue(), ODFLCB_LAST_SLOT)) {
				value = (offset == (int32_t)sched.GetScheduledDispatch().back().offset);
			} else {
				value = (offset == (int32_t)sched.GetScheduledDispatch().front().offset);
			}
			break;

		case OCDM_TAG: {
			uint8_t tag = (uint8_t)GB(order->GetConditionValue(), ODFLCB_TAG_START, ODFLCB_TAG_COUNT);
			for (const DispatchSlot &slot : sched.GetScheduledDispatch()) {
				if (offset == (int32_t)slot.offset) {
					value = HasBit(slot.flags, DispatchSlot::SDSF_FIRST_TAG + tag);
					break;
				}
			}
			break;
		}

		case OCDM_ROUTE_ID: {
			uint16_t route_id = order->GetXData2Low();
			for (const DispatchSlot &slot : sched.GetScheduledDispatch()) {
				if (offset == (int32_t)slot.offset) {
					value = (slot.route_id == route_id);
					break;
				}
			}
			break;
		}
	}

	return OrderConditionEvalResult(OrderConditionCompare(order->GetConditionComparator(), value ? 1 : 0, 0), result_type);
}

static TraceRestrictVehicleTemporarySlotMembershipState _pco_deferred_slot_membership;
static btree::btree_map<TraceRestrictCounterID, int32_t> _pco_deferred_counter_values;
static btree::btree_map<Order *, int8_t> _pco_deferred_original_percent_cond;

static bool ExecuteVehicleInSlotOrderCondition(const Vehicle *v, TraceRestrictSlot *slot, ProcessConditionalOrderMode mode, bool acquire)
{
	bool occupant;
	if (mode == PCO_DEFERRED && _pco_deferred_slot_membership.IsValid()) {
		occupant = _pco_deferred_slot_membership.IsInSlot(slot->index);
	} else {
		occupant = slot->IsOccupant(v->index);
	}
	if (acquire) {
		if (!occupant && mode == PCO_EXEC) {
			occupant = slot->Occupy(v);
		}
		if (!occupant && mode == PCO_DEFERRED) {
			occupant = slot->OccupyDryRun(v->index);
			if (occupant) {
				_pco_deferred_slot_membership.Initialise(v);
				_pco_deferred_slot_membership.AddSlot(slot->index);
			}
		}
	}
	return occupant;
}

bool EvaluateTimetableStateConditionalOrder(const Order *order, int lateness)
{
	dbg_assert(order->GetConditionVariable() == OrderConditionVariable::Timetable);

	int tt_value = 0;
	switch (static_cast<OrderTimetableConditionMode>(order->GetConditionValue())) {
		case OTCM_LATENESS:
			tt_value = lateness;
			break;

		case OTCM_EARLINESS:
			tt_value = -lateness;
			break;

		default:
			break;
	}

	return OrderConditionCompare(order->GetConditionComparator(), tt_value, order->GetXData());
}

/**
 * Process a conditional order and determine the next order.
 * @param order the order the vehicle currently has
 * @param v the vehicle to update
 * @param mode whether this is a dry-run so do not execute side-effects, or if side-effects are deferred
 * @return index of next order to jump to, or INVALID_VEH_ORDER_ID to use the next order
 */
VehicleOrderID ProcessConditionalOrder(const Order *order, const Vehicle *v, ProcessConditionalOrderMode mode)
{
	if (order->GetType() != OT_CONDITIONAL) return INVALID_VEH_ORDER_ID;

	bool skip_order = false;
	OrderConditionComparator occ = order->GetConditionComparator();
	uint16_t value = order->GetConditionValue();

	auto get_reliability_field = [&]<typename F>(F get_field) -> uint {
		uint field = get_field(v);
		if (v->type != VehicleType::Train || !_settings_game.vehicle.improved_breakdowns || Train::From(v)->tcache.cached_num_engines <= 1) {
			/* Simple case, not a train, not using improved breakdowns, or only one engine. */
			return field;
		}
		for (const Vehicle *u = v->Next(); u != nullptr; u = u->Next()) {
			if (Train::From(u)->IsEngine() || Train::From(u)->IsMultiheaded()) {
				field += get_field(u);
			}
		}
		return field / Train::From(v)->tcache.cached_num_engines;
	};
	auto get_reliability = [&]() -> uint {
		return get_reliability_field([](const Vehicle *u) { return u->reliability; });
	};
	auto get_max_reliability = [&]() -> uint {
		return get_reliability_field([](const Vehicle *u) { return u->GetEngine()->reliability; });
	};

	// OrderConditionCompare ignores the last parameter for occ == OrderConditionComparator::IsTrue or occ == OrderConditionComparator::IsFalse.
	switch (order->GetConditionVariable()) {
		case OrderConditionVariable::LoadPercentage:      skip_order = OrderConditionCompare(occ, CalcPercentVehicleFilled(v, nullptr), value); break;
		case OrderConditionVariable::CargoLoadPercentage: skip_order = OrderConditionCompare(occ, CalcPercentVehicleFilledOfCargo(v, (CargoType)value), order->GetXData()); break;
		case OrderConditionVariable::Reliability:         skip_order = OrderConditionCompare(occ, ToPercent16(get_reliability()), value); break;
		case OrderConditionVariable::MaxReliability:      skip_order = OrderConditionCompare(occ, ToPercent16(get_max_reliability()), value); break;
		case OrderConditionVariable::MaxSpeed:            skip_order = OrderConditionCompare(occ, v->GetDisplayMaxSpeed() * 10 / 16, value); break;
		case OrderConditionVariable::Age:                 skip_order = OrderConditionCompare(occ, DateDeltaToYearDelta(v->age).base(), value); break;
		case OrderConditionVariable::RequiresService:     skip_order = OrderConditionCompare(occ, v->NeedsServicing(),               value); break;
		case OrderConditionVariable::RemainingLifetime:   skip_order = OrderConditionCompare(occ, std::max(DateDeltaToYearDelta(v->max_age - v->age + DAYS_IN_LEAP_YEAR - 1).base(), 0), value); break;
		case OrderConditionVariable::DrivingBackwards:    skip_order = OrderConditionCompare(occ, v->type == VehicleType::Train && (Train::From(v)->tcache.cached_tflags & TCF_NO_DRIVING_CAB), value); break;
		case OrderConditionVariable::DecouplePart: {
			/* Only the front engine carries the decoupled-part marker; any other vehicle type is "not a part". */
			uint8_t part = 0;
			if (v->type == VehicleType::Train) part = Train::From(v)->decouple_part;
			skip_order = OrderConditionCompare(occ, part, value);
			break;
		}
		case OrderConditionVariable::CoupleTargetSlot: {
			if (v->type != VehicleType::Train) break;
			const Train *train = Train::From(v)->Primary();
			const Train *target = Train::GetIfValid(train->couple_target);
			/* No validly claimed waiting train is a definite no, regardless of the comparator. */
			if (target == nullptr || GetCoupleClaimant(target) != train) break;
			const Train *waiting = target->Primary();
			bool has_slot = false;
			if (value == to_underlying(CoupleTargetSlotMode::Slot)) {
				const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(TraceRestrictSlotID{order->GetXDataLow()});
				has_slot = slot != nullptr && slot->IsOccupant(waiting->index);
			} else if (value == to_underlying(CoupleTargetSlotMode::SlotGroup)) {
				const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(TraceRestrictSlotGroupID{order->GetXDataLow()});
				has_slot = sg != nullptr && TraceRestrictIsVehicleInSlotGroup(sg, waiting->owner, waiting);
			} else {
				break;
			}
			skip_order = OrderConditionCompare(occ, has_slot ? 1 : 0, 0);
			break;
		}
		case OrderConditionVariable::Unconditionally:     skip_order = true; break;
		case OrderConditionVariable::CargoWaiting: {
			StationID next_station = order->GetConditionStationID();
			if (Station::IsValidID(next_station)) skip_order = OrderConditionCompare(occ, (Station::Get(next_station)->goods[value].CargoAvailableCount() > 0), value);
			break;
		}
		case OrderConditionVariable::CargoWaitingAmount: {
			StationID next_station = order->GetConditionStationID();
			if (Station::IsValidID(next_station)) {
				if (!order->HasConditionViaStation()) {
					skip_order = OrderConditionCompare(occ, Station::Get(next_station)->goods[value].CargoAvailableCount(), order->GetXDataLow());
				} else {
					const StationID via = order->GetConditionViaStationID();
					/* An invalid via is a deleted destination, not the bucket for unrouted cargo. */
					if (!Station::IsValidID(via)) break;
					skip_order = OrderConditionCompare(occ, Station::Get(next_station)->goods[value].CargoAvailableViaCount(via), order->GetXDataLow());
				}
			}
			break;
		}
		case OrderConditionVariable::CargoWaitingAmountPercentage: {
			StationID next_station = order->GetConditionStationID();
			if (Station::IsValidID(next_station)) {
				const bool refit_mode = HasBit(order->GetXData2(), 16);
				const CargoType cargo = static_cast<CargoType>(value);
				uint32_t waiting;
				if (!order->HasConditionViaStation()) {
					waiting = Station::Get(next_station)->goods[cargo].CargoAvailableCount();
				} else {
					const StationID via = order->GetConditionViaStationID();
					if (!Station::IsValidID(via)) break;
					waiting = Station::Get(next_station)->goods[cargo].CargoAvailableViaCount(via);
				}

				uint32_t veh_capacity = 0;
				for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
					if (u->cargo_type == cargo) {
						veh_capacity += u->cargo_cap;
					} else if (refit_mode) {
						const Engine *e = Engine::Get(u->engine_type);
						if (!e->info.refit_mask.Test(cargo)) {
							continue;
						}

						/* Back up the vehicle's cargo type */
						const CargoType temp_cid = u->cargo_type;
						const uint8_t temp_subtype = u->cargo_subtype;

						const_cast<Vehicle *>(u)->cargo_type = static_cast<CargoType>(value);
						if (e->refit_capacity_values == nullptr || !(e->callbacks_used & SGCU_REFIT_CB_ALL_CARGOES) || cargo == e->GetDefaultCargoType() || (e->type == VehicleType::Aircraft && IsCargoInClass(cargo, CargoClass::Passengers))) {
							/* This can be omitted when the refit capacity values are already determined, and the capacity is definitely from the refit callback */
							const_cast<Vehicle *>(u)->cargo_subtype = GetBestFittingSubType(u, const_cast<Vehicle *>(u), cargo);
						}

						veh_capacity += e->DetermineCapacity(u, nullptr); // special mail handling for aircraft is not required here

						/* Restore the original cargo type */
						const_cast<Vehicle *>(u)->cargo_type = temp_cid;
						const_cast<Vehicle *>(u)->cargo_subtype = temp_subtype;
					}
				}
				uint32_t percentage = order->GetXDataLow();
				uint32_t threshold = static_cast<uint32_t>(((uint64_t)veh_capacity * percentage) / 100);

				skip_order = OrderConditionCompare(occ, waiting, threshold);
			}
			break;
		}
		case OrderConditionVariable::CargoAcceptance: {
			StationID next_station = order->GetConditionStationID();
			if (Station::IsValidID(next_station)) skip_order = OrderConditionCompare(occ, Station::Get(next_station)->goods[value].status.Test(GoodsEntry::State::Acceptance), value);
			break;
		}
		case OrderConditionVariable::SlotOccupancy: {
			TraceRestrictSlotID slot_id{order->GetXDataLow()};
			TraceRestrictSlot* slot = TraceRestrictSlot::GetIfValid(slot_id);
			if (slot != nullptr) {
				size_t count = slot->occupants.size();
				if (mode == PCO_DEFERRED && _pco_deferred_slot_membership.IsValid()) {
					count += _pco_deferred_slot_membership.GetSlotOccupancyDelta(slot_id);
				}
				bool result;
				if (occ == OrderConditionComparator::Equal || occ == OrderConditionComparator::NotEqual) {
					occ = (occ == OrderConditionComparator::Equal) ? OrderConditionComparator::IsTrue : OrderConditionComparator::IsFalse;
					result = (count == 0);
				} else {
					result = (count >= slot->max_occupancy);
				}
				skip_order = OrderConditionCompare(occ, result, value);
			}
			break;
		}
		case OrderConditionVariable::VehicleInSlot: {
			TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(order->GetXData());
			if (slot != nullptr) {
				bool acquire = false;
				if (occ == OrderConditionComparator::Equal || occ == OrderConditionComparator::NotEqual) {
					acquire = true;
					occ = (occ == OrderConditionComparator::Equal) ? OrderConditionComparator::IsTrue : OrderConditionComparator::IsFalse;
				}
				bool occupant = ExecuteVehicleInSlotOrderCondition(v, slot, mode, acquire);
				skip_order = OrderConditionCompare(occ, occupant, value);
			}
			break;
		}
		case OrderConditionVariable::VehicleInSlotGroup: {
			TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(order->GetXData());
			if (sg != nullptr) {
				bool occupant = false;
				if (mode == PCO_EXEC) {
					/* Use vehicle slot membership */
					occupant = TraceRestrictIsVehicleInSlotGroup(sg, v->owner, v);
				} else {
					/* Slow(er) path */
					bool check_owner = (sg->owner != v->owner);
					for (TraceRestrictSlotID slot_id : sg->contained_slots) {
						TraceRestrictSlot *slot = TraceRestrictSlot::Get(slot_id);
						if (check_owner && !slot->flags.Test(TraceRestrictSlot::Flag::Public)) {
							continue;
						}
						if (ExecuteVehicleInSlotOrderCondition(v, slot, mode, false)) {
							occupant = true;
							break;
						}
					}
				}
				skip_order = OrderConditionCompare(occ, occupant, value);
			}
			break;
		}
		case OrderConditionVariable::FreePlatforms: {
			StationID next_station = order->GetConditionStationID();
			if (Station::IsValidID(next_station)) skip_order = OrderConditionCompare(occ, GetFreeStationPlatforms(next_station), value);
			break;
		}
		case OrderConditionVariable::Percent: {
			/* get a non-const reference to the current order */
			Order *ord = const_cast<Order *>(order);
			if (mode == PCO_DEFERRED) {
				_pco_deferred_original_percent_cond.insert({ ord, ord->GetJumpCounter() });
			}
			skip_order = ord->UpdateJumpCounter((uint8_t)value, mode == PCO_DRY_RUN);
			break;
		}
		case OrderConditionVariable::CounterValue: {
			const TraceRestrictCounter* ctr = TraceRestrictCounter::GetIfValid(order->GetXDataHigh());
			if (ctr != nullptr) {
				int32_t value = ctr->value;
				if (mode == PCO_DEFERRED) {
					auto iter = _pco_deferred_counter_values.find(ctr->index);
					if (iter != _pco_deferred_counter_values.end()) value = iter->second;
				}
				skip_order = OrderConditionCompare(occ, value, order->GetXDataLow());
			}
			break;
		}
		case OrderConditionVariable::TimeDate: {
			skip_order = OrderConditionCompare(occ, GetTraceRestrictTimeDateValue(static_cast<TraceRestrictTimeDateValueField>(value)), order->GetXData());
			break;
		}
		case OrderConditionVariable::Timetable: {
			skip_order = EvaluateTimetableStateConditionalOrder(order, v->lateness_counter);
			break;
		}
		case OrderConditionVariable::DispatchSlot: {
			auto get_vehicle_records = [&](uint16_t schedule_index) -> const LastDispatchRecord * {
				return GetVehicleLastDispatchRecord(v, schedule_index);
			};
			skip_order = EvaluateDispatchSlotConditionalOrder(order, v->orders->GetScheduledDispatchScheduleSet(), _state_ticks, get_vehicle_records).GetResult();
			break;
		}
		default: NOT_REACHED();
	}

	return skip_order ? order->GetConditionSkipToOrder() : (VehicleOrderID)INVALID_VEH_ORDER_ID;
}

/* FlushAdvanceOrderIndexDeferred must be called after calling this */
VehicleOrderID AdvanceOrderIndexDeferred(const Vehicle *v, VehicleOrderID index)
{
	const auto num_orders = v->GetNumOrders();
	const uint max_depth = std::min<uint>(32, num_orders);
	uint depth = 0;

	do {
		/* Wrap around. */
		if (index >= num_orders) index = 0;

		const Order *order = v->GetOrder(index);
		assert(order != nullptr);

		switch (order->GetType()) {
			case OT_GOTO_DEPOT:
				if (order->GetDepotOrderType().Test(OrderDepotTypeFlag::Service) && !v->NeedsServicing()) {
					break;
				} else {
					return index;
				}

			case OT_SLOT:
				if (TraceRestrictSlot::IsValidID(order->GetDestination().base())) {
					switch (order->GetSlotSubType()) {
						case OSST_RELEASE:
							_pco_deferred_slot_membership.Initialise(v);
							_pco_deferred_slot_membership.RemoveSlot(order->GetDestination().ToSlotID());
							break;
						case OSST_TRY_ACQUIRE:
							ExecuteVehicleInSlotOrderCondition(v, TraceRestrictSlot::Get(order->GetDestination().base()), PCO_DEFERRED, true);
							break;
					}
				}
				break;

			case OT_SLOT_GROUP:
				switch (order->GetSlotGroupSubType()) {
					case OSGST_RELEASE: {
						const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(order->GetDestination().base());
						if (sg != nullptr) {
							_pco_deferred_slot_membership.Initialise(v);
							bool check_owner = (sg->owner != v->owner);
							for (TraceRestrictSlotID slot_id : sg->contained_slots) {
								if (check_owner && !TraceRestrictSlot::Get(slot_id)->flags.Test(TraceRestrictSlot::Flag::Public)) {
									continue;
								}
								_pco_deferred_slot_membership.RemoveSlot(slot_id);
							}
						}
						break;
					}
				}
				break;

			case OT_COUNTER: {
				const TraceRestrictCounter *ctr = TraceRestrictCounter::GetIfValid(order->GetDestination().base());
				if (ctr != nullptr) {
					auto result = _pco_deferred_counter_values.insert(std::make_pair(ctr->index, ctr->value));
					result.first->second = TraceRestrictCounter::ApplyValue(result.first->second, static_cast<TraceRestrictCounterCondOpField>(order->GetCounterOperation()), order->GetXData());
				}
				break;
			}

			case OT_CONDITIONAL: {
				VehicleOrderID next = ProcessConditionalOrder(order, v, PCO_DEFERRED);
				if (next != INVALID_VEH_ORDER_ID) {
					depth++;
					index = next;
					/* Don't increment next, so no break here. */
					continue;
				}
				break;
			}

			case OT_DUMMY:
			case OT_LABEL:
				break;

			default:
				return index;
		}
		/* Don't increment inside the while because otherwise conditional
		 * orders can lead to an infinite loop. */
		++index;
		depth++;
	} while (depth < max_depth);

	/* Wrap around. */
	if (index >= num_orders) index = 0;

	return index;
}

void FlushAdvanceOrderIndexDeferred(const Vehicle *v, bool apply)
{
	if (apply) {
		_pco_deferred_slot_membership.ApplyToVehicle();
		for (auto item : _pco_deferred_counter_values) {
			TraceRestrictCounter::Get(item.first)->UpdateValue(item.second);
		}
	} else {
		for (auto item : _pco_deferred_original_percent_cond) {
			item.first->SetJumpCounter(item.second);
		}
	}

	_pco_deferred_slot_membership.Clear();
	_pco_deferred_counter_values.clear();
	_pco_deferred_original_percent_cond.clear();
}

/**
 * An executed schedule is entered at its first order and left again after its
 * last one; the leg from the last order back to the first is never driven (the
 * vehicle returns to its home list instead). Timetable the first order's travel
 * as zero so the schedule's timetable can be complete and automatic separation
 * can compute a stable cycle, instead of leaving that field unset forever.
 * The (measured) drive into the first order when the schedule is entered is
 * deliberately not booked: the schedule is shared between vehicles entering it
 * from different places, so a measured value would be overwritten constantly.
 */
static void BookExecutedScheduleStartTravel(OrderList *ol)
{
	if (ol == nullptr || ol->GetNumOrders() == 0) return;
	Order *first = ol->GetOrderAt(0);
	if (first == nullptr || first->IsType(OT_CONDITIONAL) || first->HasNoTimetableTimes() || first->IsTravelTimetabled()) return;

	const int total_delta = -first->GetTravelTime();
	const int timetable_delta = -first->GetTimetabledTravel();
	first->SetTravelTime(0);
	first->SetTravelTimetabled(true);
	ol->UpdateTotalDuration(total_delta);
	ol->UpdateTimetableDuration(timetable_delta);
}

/**
 * A vehicle executing another order list finished one full pass of it: return
 * to its primary list, no matter how deeply the executed schedule was nested.
 * Enclosing schedules are abandoned and resume at the remembered position.
 * @note called from the order index wrap-around handling, so the caller must
 *       cope with the vehicle's order list having changed on return.
 */
void Vehicle::ReturnFromExecuteSchedule()
{
	OrderList *home = OrderList::GetIfValid(this->primary_order);
	VehicleOrderID resume = this->primary_order_index;
	OrderList *target = this->orders;
	/* Finishing any executed schedule returns straight to the primary list,
	 * no matter how deeply nested the schedule was. Enclosing schedules are
	 * abandoned; stale return frames from older semantics are dropped. */
	this->execute_schedule_stack.clear();
	if (home == nullptr || home == target) {
		/* The home list is gone (its deletion should have handled this):
		 * adopt the list we are on as the new home. */
		this->primary_order = target->index;
		this->primary_order_index = INVALID_VEH_ORDER_ID;
		return;
	}

	if (home->GetNumOrders() == 0) {
		/* Nothing to resume into: keep executing the target list until the
		 * home list has orders again. */
		return;
	}

	/* The full pass ends here; make sure the un-driven wrap-around leg of the
	 * executed schedule stays a timetabled zero. */
	BookExecutedScheduleStartTravel(target);

	/* Detach from the target list's shared chain. */
	if (target->IsShared()) {
		this->RemoveFromShared();
	} else {
		target->RemoveVehicle(this);
	}

	/* Re-join the home list. */
	this->orders = home;
	home->AssignVehicle(this);

	/* Dispatch/separation is a property of the list being followed. */
	this->vehicle_flags.Set(VehicleFlag::ScheduledDispatch, home->IsDispatchEnabled());
	this->vehicle_flags.Set(VehicleFlag::TimetableSeparation, home->IsSeparationEnabled());

	/* Resume where we left the home list when we jumped away. */
	if (resume == INVALID_VEH_ORDER_ID || resume >= home->GetNumOrders()) resume = 0;
	this->primary_order_index = INVALID_VEH_ORDER_ID;
	this->primary_order = home->index;
	this->cur_implicit_order_index = resume;
	this->cur_real_order_index = resume;
	this->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
	this->UpdateRealOrderIndex();
	/* The vehicle now travels from the last station of the executed schedule to
	 * the resumed order. Point the timetable at that order so the leg is booked
	 * on arrival; leaving it unset makes UpdateVehicleTimetable() bail out and
	 * the leg would never be timetabled (the main list would stay incomplete). */
	this->cur_timetable_order_index = this->cur_real_order_index;

	this->current_order.Free();
	this->SetDestTile(INVALID_TILE);
	if (!target->IsPlayerCreated()) {
		FreeOrphanedExecuteScheduleHome(target);
	}
	ClearOrderDestinationRefcountMap();
	InvalidateVehicleOrder(this, VIWD_MODIFY_ORDERS);
	InvalidatePrimaryOrderSharingWindows(this->primary_order);
}

/** Resolve a train station for a temporary order without advancing the live order list. */
static bool UpdatePBSStationDestination(Vehicle *v, StationID station)
{
	if (station == v->last_station_visited) v->last_station_visited = StationID::Invalid();
	const Station *st = Station::GetIfValid(station);
	const bool valid = st != nullptr && st->facilities.Test(StationFacility::Train);
	v->SetDestTile(valid ? st->xy : INVALID_TILE);
	return valid;
}

/**
 * Update the vehicle's destination tile from an order.
 * @param order the order the vehicle currently has
 * @param v the vehicle to update
 * @param conditional_depth the depth (amount of steps) to go with conditional orders. This to prevent infinite loops.
 * @param pbs_look_ahead Whether we are forecasting train orders for PBS reservations; only the temporary destination/order may change.
 * @return \c true iff the order is suitable for reversing.
 */
bool UpdateOrderDest(Vehicle *v, const Order *order, int conditional_depth, bool pbs_look_ahead)
{
	if (pbs_look_ahead) {
		/* A probe must never reach the order executor, even in release builds.
		 * In particular, advancing a real index can return from a detour and
		 * detach the train from its current shared-order chain. */
		if (v->type != VehicleType::Train) return false;
		switch (order->GetType()) {
			case OT_GOTO_STATION:
				if (order->IsExternalFlightOrder()) return false;
				return UpdatePBSStationDestination(v, order->GetDestination().ToStationID());
			case OT_WAIT_COUPLE:
			case OT_GOTO_DEPOT:
			case OT_GOTO_WAYPOINT:
				break;
			default:
				return false;
		}
	}

	if (conditional_depth > std::min<int>(64, v->GetNumOrders())) {
		v->current_order.Free();
		v->SetDestTile(INVALID_TILE);
		return false;
	}

	switch (order->GetType()) {
		case OT_GOTO_STATION:
			v->SetDestTile(v->GetOrderStationLocation(order->GetDestination().ToStationID()));
			return true;

		case OT_GOTO_COUPLE: {
			/* No station destination exists until a waiting partner is selected.
			 * Still allow a stopped train to compare both ends using the coupling
			 * destination evaluator instead of silently skipping direction choice. */
			v->SetDestTile(INVALID_TILE);
			if (pbs_look_ahead || v->type != VehicleType::Train) return false;
			if (v->cur_speed == 0) return true;
			const Train *train = Train::From(v);
			if (train->flags.Any({VehicleRailFlag::Reversing, VehicleRailFlag::CoupleDirectionChecked, VehicleRailFlag::JustDecoupled})) return false;
			if (_settings_game.difficulty.train_flip_reverse_allowed == TrainFlipReversingAllowed::EndOfLineOnly || train->GetMovingFront()->track == TRACK_BIT_DEPOT) return false;
			const uint interval = std::max<uint>(1, _settings_game.pf.path_backoff_interval);
			if (_scaled_tick_counter % interval != train->index.base() % interval) return false;
			/* A partner may be selected after departure. Recheck the direction of
			 * a new claim once, on the native retry cadence, rather than driving
			 * away until a line end happens to turn the train around. Spread queries
			 * by vehicle ID; no partner means no extra network search. */
			const Train *target = Train::GetIfValid(train->couple_target);
			return target != nullptr && GetCoupleClaimant(target) == train;
		}

		case OT_WAIT_COUPLE:
			if (order->HasWaitCoupleStation() && Station::IsValidID(order->GetWaitCoupleStation())) {
				if (v->last_station_visited == order->GetWaitCoupleStation() && v->type == VehicleType::Train &&
						v->cur_speed == 0 && GetTrainCouplingStation(Train::From(v)) == order->GetWaitCoupleStation()) {
					v->SetDestTile(INVALID_TILE);
					return false;
				}
				if (pbs_look_ahead) return UpdatePBSStationDestination(v, order->GetWaitCoupleStation());
				v->SetDestTile(v->GetOrderStationLocation(order->GetWaitCoupleStation()));
				return true;
			}
			v->SetDestTile(INVALID_TILE);
			return false;

		case OT_GOTO_DEPOT:
			if (order->GetDepotOrderType().Test(OrderDepotTypeFlag::Service) && !v->NeedsServicing()) {
				if (pbs_look_ahead) return false;
				UpdateVehicleTimetable(v, true);
				v->IncrementRealOrderIndex();
				break;
			}

			if (v->current_order.GetDepotActionType() & ODATFB_NEAREST_DEPOT) {
				/* If the vehicle can't find its destination, delay its next search.
				 * In case many vehicles are in this state, use the vehicle index to spread out pathfinder calls. */
				if (v->dest_tile == INVALID_TILE && (_state_ticks.base() & 0x3F) != (v->index.base() & 0x3F)) {
					if (pbs_look_ahead) return false;
					break;
				}

				/* We need to search for the nearest depot (hangar). */
				ClosestDepot closest_depot = v->FindClosestDepot();

				if (closest_depot.found) {
					/* PBS reservations cannot reverse */
					if (pbs_look_ahead && closest_depot.reverse) return false;

					/* Set the order's destination first: SetDestTile derives the target airport from it. */
					v->current_order.SetDestination(closest_depot.destination);
					/* Pin only the active leg. The timetable keeps its nearest-depot order. */
					if (v->type == VehicleType::Train || v->type == VehicleType::Road) {
						const Depot *closest = Depot::GetIfValid(closest_depot.destination.ToDepotID());
						if (closest != nullptr && closest->IsBuried()) {
							v->current_order.SetDepotActionType(v->current_order.GetDepotActionType() & ~ODATFB_NEAREST_DEPOT);
						}
					}
					v->SetDestTile(closest_depot.location);

					/* If there is no depot in front, reverse automatically (trains only) */
					if (v->type == VehicleType::Train && closest_depot.reverse) Command<Commands::ReverseTrainDirection>::Do(DoCommandFlag::Execute, v->index, false);

					return true;
				}

				/* If there is no depot, we cannot help PBS either. */
				if (pbs_look_ahead) return false;

				UpdateVehicleTimetable(v, true);
				v->IncrementRealOrderIndex();
			} else {
				if (v->type != VehicleType::Aircraft) {
					const Depot *depot = Depot::GetIfValid(order->GetDestination().ToDepotID());
					if (depot == nullptr) {
						/* The destination depot no longer exists. */
						v->SetDestTile(INVALID_TILE);
						if (pbs_look_ahead) return false;
						UpdateVehicleTimetable(v, true);
						v->IncrementRealOrderIndex();
						return false;
					}
					v->SetDestTile(depot->xy);
				} else {
					Aircraft *a = Aircraft::From(v);
					const StationID station_id = GetTargetDestination(a->current_order, true).ToStationID();
					if (a->targetairport != station_id) {
						/* The aircraft is now heading for a different hangar than the next in the orders */
						a->SetDestTile(a->GetOrderStationLocation(station_id));
					}
				}
				return true;
			}
			break;

		case OT_GOTO_WAYPOINT: {
			const Waypoint *wp = Waypoint::GetIfValid(order->GetDestination().ToStationID());
			if (wp == nullptr) {
				/* The destination waypoint no longer exists. */
				v->SetDestTile(INVALID_TILE);
				if (pbs_look_ahead) return false;
				UpdateVehicleTimetable(v, true);
				v->IncrementRealOrderIndex();
				return false;
			}
			v->SetDestTile(wp->xy);
			return true;
		}

		case OT_CONDITIONAL: {
			assert(!pbs_look_ahead);
			VehicleOrderID next_order = ProcessConditionalOrder(order, v);
			if (next_order != INVALID_VEH_ORDER_ID) {
				/* Jump to next_order. cur_implicit_order_index becomes exactly that order,
				 * cur_real_order_index might come after next_order. */
				UpdateVehicleTimetable(v, false);
				v->cur_implicit_order_index = v->cur_real_order_index = next_order;
				v->UpdateRealOrderIndex();
				v->cur_timetable_order_index = v->GetIndexOfOrder(order);

				/* Disable creation of implicit orders.
				 * When inserting them we do not know that we would have to make the conditional orders point to them. */
				if (v->IsGroundVehicle()) {
					v->GetGroundVehicleFlags().Set(GroundVehicleFlag::SuppressImplicitOrders);
				}
			} else {
				v->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
				UpdateVehicleTimetable(v, true);
				v->IncrementRealOrderIndex();
			}
			break;
		}

		case OT_SLOT:
			assert(!pbs_look_ahead);
			if (order->GetDestination().base() != INVALID_TRACE_RESTRICT_SLOT_ID) {
				TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(order->GetDestination().base());
				if (slot != nullptr) {
					switch (order->GetSlotSubType()) {
						case OSST_RELEASE:
							slot->Vacate(v);
							break;
						case OSST_TRY_ACQUIRE:
							slot->Occupy(v);
							break;
					}
				}
			}
			UpdateVehicleTimetable(v, true);
			v->IncrementRealOrderIndex();
			break;

		case OT_SLOT_GROUP:
			assert(!pbs_look_ahead);
			if (order->GetDestination().base() != INVALID_TRACE_RESTRICT_SLOT_GROUP) {
				TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(order->GetDestination().base());
				if (sg != nullptr) {
					switch (order->GetSlotGroupSubType()) {
						case OSGST_RELEASE:
							TraceRestrictVacateSlotGroup(sg, v->owner, v);
							break;
					}
				}
			}
			UpdateVehicleTimetable(v, true);
			v->IncrementRealOrderIndex();
			break;

		case OT_COUNTER:
			assert(!pbs_look_ahead);
			if (order->GetDestination().base() != INVALID_TRACE_RESTRICT_COUNTER_ID) {
				TraceRestrictCounter *ctr = TraceRestrictCounter::GetIfValid(order->GetDestination().base());
				if (ctr != nullptr) {
					ctr->ApplyUpdate(static_cast<TraceRestrictCounterCondOpField>(order->GetCounterOperation()), order->GetXData());
				}
			}
			UpdateVehicleTimetable(v, true);
			v->IncrementRealOrderIndex();
			break;

		case OT_EXECUTE_SCHEDULE:
			assert(!pbs_look_ahead);
			{
				OrderList *target = OrderList::GetIfValid(order->GetDestination().ToOrderListID());
				bool recursive = target != nullptr && v->IsExecutingSchedule() && target->index == v->primary_order;
				for (uint32_t frame : v->execute_schedule_stack) if (target != nullptr && OrderListID{uint16_t(frame)} == target->index) recursive = true;
				if (target != nullptr && target != v->orders && target->GetNumOrders() > 0 && !recursive && v->execute_schedule_stack.size() < 64 && target->IsPlayerCreated() && target->IsVisibleToCompany(v->owner)) {
					/* Executing the list starts at its first order; the leg from
					 * its last order back to the first is never driven (see
					 * BookExecutedScheduleStartTravel). */
					BookExecutedScheduleStartTravel(target);
					/* Execute the target order list: switch this vehicle to it (shared list).
					 * The primary order list is kept as-is; after one full pass of the
					 * target list the vehicle returns to it and resumes where it left. */
					OrderList *home = v->orders;
					if (!v->IsExecutingSchedule()) {
						/* Step past this execute-schedule order; the resulting position
						 * is where execution of our own list resumes after the detour.
						 * This must not be done while already executing a schedule:
						 * stepping past an order at the end of the list would wrap and
						 * return the vehicle home before the jump, so nested jumps at
						 * the end of an executed list would never happen. The wrap is
						 * inert here because the vehicle is not executing a schedule. */
						v->IncrementRealOrderIndex();
						v->primary_order = home->index;
						v->primary_order_index = v->cur_real_order_index;
					}
					/* A nested execute-schedule order leaves the primary list untouched:
					 * finishing any executed list returns straight to the primary list
					 * (see ReturnFromExecuteSchedule), abandoning the enclosing one. */

					/* Remember the home list's dispatch/separation state if it is not
					 * mirrored by the list itself, so we can restore it when returning. */
					if (!home->IsPlayerCreated()) {
						home->SetDispatchEnabled(v->vehicle_flags.Test(VehicleFlag::ScheduledDispatch));
						home->SetSeparationEnabled(v->vehicle_flags.Test(VehicleFlag::TimetableSeparation));
					}

					/* Unlink from our own list's shared chain. The list itself is kept
					 * alive, it is where the vehicle returns to. */
					if (v->IsOrderListShared()) {
						v->RemoveFromShared();
					} else {
						home->RemoveVehicle(v);
					}
					v->orders = target;
					target->AssignVehicle(v);
					if (!home->IsPlayerCreated() && v->primary_order != home->index) {
						FreeOrphanedExecuteScheduleHome(home);
						ClearOrderDestinationRefcountMap();
					}
					/* Adopt the list's dispatch/separation state (shared state). */
					v->vehicle_flags.Set(VehicleFlag::ScheduledDispatch, target->IsDispatchEnabled());
					v->vehicle_flags.Set(VehicleFlag::TimetableSeparation, target->IsSeparationEnabled());
					/* Start at the beginning of the new list. */
					v->cur_implicit_order_index = 0;
					v->cur_real_order_index = 0;
					v->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
					v->UpdateRealOrderIndex();
					v->current_order.Free();
					v->SetDestTile(INVALID_TILE);
					InvalidateVehicleOrder(v, VIWD_MODIFY_ORDERS);
					InvalidatePrimaryOrderSharingWindows(v->primary_order);
				} else {
					UpdateVehicleTimetable(v, true);
					v->IncrementRealOrderIndex();
				}
			}
			break;

		case OT_DUMMY:
		case OT_LABEL:
			assert(!pbs_look_ahead);
			UpdateVehicleTimetable(v, true);
			v->IncrementRealOrderIndex();
			break;

		default:
			v->SetDestTile(INVALID_TILE);
			return false;
	}

	assert(v->cur_implicit_order_index < v->GetNumOrders());
	assert(v->cur_real_order_index < v->GetNumOrders());

	/* Get the current order */
	order = v->GetOrder(v->cur_real_order_index);
	if (order != nullptr && order->IsType(OT_IMPLICIT)) {
		assert(v->GetNumManualOrders() == 0);
		order = nullptr;
	}

	if (order == nullptr) {
		v->current_order.Free();
		v->SetDestTile(INVALID_TILE);
		return false;
	}

	v->current_order = *order;
	return UpdateOrderDest(v, order, conditional_depth + 1, pbs_look_ahead);
}

/** A schedule can select a reversing waypoint while the nose is already on it. */
static bool ArmBuriedWaypointAtCurrentPosition(Vehicle *v)
{
	if (v->type != VehicleType::Train || !v->current_order.IsType(OT_GOTO_WAYPOINT) ||
			!v->current_order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) return false;
	Train *train = Train::From(v);
	if (train->reverse_distance != 0) return false;
	const Train *front = train->GetMovingFront();
	const auto step = GetTrainBuriedPosition(front);
	const auto waypoint = v->current_order.GetDestination().ToStationID();
	if (!step.has_value()) return false;
	const auto platform = GetBuriedPlatformPosition(*step, waypoint.base());
	if (!platform.has_value()) return false;

	const int overhang = (front->gcache.cached_veh_length + !front->IsDrivingBackwards()) / 2;
	const int clearance = std::clamp(GetTileMarginInFrontOfTrain(front) + overhang + 1, 1, int(platform->PieceLength()));
	return HandleRailWaypointEntry(train, waypoint, clearance);
}

/**
 * Handle the orders of a vehicle and determine the next place
 * to go to if needed.
 * @param v the vehicle to do this for.
 * @return true *if* the vehicle is eligible for reversing
 *              (basically only when leaving a station).
 */
bool ProcessOrders(Vehicle *v)
{
	switch (v->current_order.GetType()) {
		case OT_GOTO_DEPOT:
			/* Let a depot order in the orderlist interrupt. */
			if (!v->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders)) return false;
			break;

		case OT_LOADING:
			return false;

		case OT_LOADING_ADVANCE:
			return false;

		case OT_WAITING:
			return false;

		case OT_LEAVESTATION:
			if (v->type != VehicleType::Aircraft) return false;
			break;

		default: break;
	}

	/**
	 * Reversing because of order change is allowed only just after leaving a
	 * station (and the difficulty setting to allowed, of course)
	 * this can be detected because only after OT_LEAVESTATION, current_order
	 * will be reset to nothing. (That also happens if no order, but in that case
	 * it won't hit the point in code where may_reverse is checked)
	 */
	bool may_reverse = v->current_order.IsType(OT_NOTHING) || v->current_order.IsType(OT_GOTO_COUPLE) || v->current_order.IsType(OT_WAIT_COUPLE);
	Vehicle *moving_front = v->GetMovingFront();
	if (ArmBuriedWaypointAtCurrentPosition(v)) return false;
	/* A selected early couple checkpoint must hold before a via order advances.
	 * ProcessOrders also runs from path reservation, outside TrainLocoHandler.
	 * While the train is still braking towards a pass-through checkpoint, keep
	 * the order pending without changing its speed. */
	if (v->type == VehicleType::Train && (v->current_order.IsType(OT_GOTO_WAYPOINT) ||
			(v->current_order.IsType(OT_GOTO_STATION) && (v->current_order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION)))) {
		Train *train = Train::From(v);
		const StationID station = v->current_order.GetDestination().ToStationID();
		const bool at_platform = RailPlatformPosition{moving_front->tile, moving_front->GetVehicleTrackdir()}.IsPlatform() &&
				GetStationIndex(moving_front->tile) == station;
		if (at_platform && TrainShouldStopAtCoupleCheckpoint(train, station)) {
			const bool stopped = train->cur_speed == 0;
			if (TrainShouldWaitForCoupleAtCheckpoint(train, nullptr, station, stopped)) {
				if (stopped) {
					train->cur_speed = 0;
					train->subspeed = 0;
				}
				if (TrainShouldStopAtCoupleCheckpoint(train, station)) return false;
			}
		}
	}

	v->vehicle_flags.Reset(VehicleFlag::ConditionalOrderWait);

	/* Check if we've reached a 'via' destination. */
	if (((v->current_order.IsType(OT_GOTO_STATION) && (v->current_order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION)) ||
			(v->current_order.IsType(OT_GOTO_WAYPOINT) && ((!v->current_order.IsWaitTimetabled() && !v->current_order.GetWaypointFlags().Test(OrderWaypointFlag::Stop)) || v->type != VehicleType::Train))) &&
			([&]() {
				const auto id = v->current_order.GetDestination().ToStationID();
				if (v->type == VehicleType::Train) {
					const auto *part = Train::From(moving_front);
					if (const auto step = GetTrainBuriedPosition(part); step.has_value()) return GetBuriedPlatformPosition(*step, id.base()).has_value();
					const auto *wp = GetTrainBridgeWaypoint(part);
					if (wp != nullptr && wp->index == id) return true;
				}
				return IsTileType(moving_front->tile, TileType::Station) && GetStationIndex(moving_front->tile) == id &&
						(v->type != VehicleType::Train || RailPlatformPosition{moving_front->tile, moving_front->GetVehicleTrackdir()}.IsPlatform());
			})()) {
		v->DeleteUnreachedImplicitOrders();
		/* We set the last visited station here because we do not want
		 * the train to stop at this 'via' station if the next order
		 * is a no-non-stop order; in that case not setting the last
		 * visited station will cause the vehicle to still stop. */
		v->last_station_visited = v->current_order.GetDestination().ToStationID();
		UpdateVehicleTimetable(v, true);
		v->IncrementImplicitOrderIndex();
	}

	/* Get the current order */
	assert(v->cur_implicit_order_index == 0 || v->cur_implicit_order_index < v->GetNumOrders());
	v->UpdateRealOrderIndex();

	const Order *order = v->GetOrder(v->cur_real_order_index);
	if (order != nullptr && order->IsType(OT_IMPLICIT)) {
		assert(v->GetNumManualOrders() == 0);
		order = nullptr;
	}

	/* If no order, do nothing. */
	if (order == nullptr || (v->type == VehicleType::Aircraft && !CheckForValidOrders(v))) {
		if (v->type == VehicleType::Aircraft) {
			/* Aircraft do something vastly different here, so handle separately */
			HandleMissingAircraftOrders(Aircraft::From(v));
			return false;
		}

		v->current_order.Free();
		v->SetDestTile(INVALID_TILE);
		return false;
	}

	/* An external flight with no destination city is a placeholder. Skip it
	 * the same way a slot order with no usable target is ignored: no takeoff,
	 * no waiting for an unreachable boundary. */
	if (v->type == VehicleType::Aircraft && order->IsExternalFlightOrder() &&
			!ExternalCity::IsValidID(GetExternalOrderCity(*order))) {
		v->IncrementImplicitOrderIndex();
		v->current_order.Free();
		v->SetDestTile(INVALID_TILE);
		return ProcessOrders(v);
	}

	/* If it is unchanged, keep it. */
	const Station *ship_dest = (v->type == VehicleType::Ship && order->IsType(OT_GOTO_STATION)) ?
			Station::GetIfValid(order->GetDestination().ToStationID()) : nullptr;
	if (order->Equals(v->current_order) && (v->type == VehicleType::Aircraft || v->dest_tile != INVALID_TILE) &&
			(v->type != VehicleType::Ship || !order->IsType(OT_GOTO_STATION) ||
			 (ship_dest != nullptr && ship_dest->facilities.Test(StationFacility::Dock)))) {
		return false;
	}

	/* A destination-less couple order stays current while its train is stuck.
	 * Reconsider both directions on the native PBS retry cadence, rather than
	 * running the full search every tick between reservation attempts. A new
	 * order (including a waypoint's departure) still gets its immediate check. */
	if (v->type == VehicleType::Train && order->IsType(OT_GOTO_COUPLE) && order->Equals(v->current_order)) {
		const Train *train = Train::From(v);
		/* Equals deliberately ignores extended fields. Do not postpone a real
		 * criteria change while copying the active coupling order. */
		const auto criteria = [](const Order &o) {
			return std::tuple(o.GetCoupleRejectSlower(), o.GetCoupleRejectFaster(), o.HasCoupleCheckPoint(),
					o.GetXData(), o.GetXData2(), o.GetCoupleCargoType(), o.GetNumCouple(),
					o.GetCoupleSpeedComparator(0), o.GetCoupleSpeedValue(0), o.GetCoupleSpeedUnit(0),
					o.GetCoupleSpeedComparator(1), o.GetCoupleSpeedValue(1), o.GetCoupleSpeedUnit(1));
		};
		if (criteria(*order) == criteria(v->current_order) && train->flags.Test(VehicleRailFlag::Stuck) && train->force_proceed == TFP_NONE &&
				train->wait_counter % std::max<uint>(1, _settings_game.pf.path_backoff_interval) != 0) return false;
	}

	/* Otherwise set it, and determine the destination tile. */
	v->current_order = *order;

	InvalidateVehicleOrder(v, VIWD_MODIFY_ORDERS);
	switch (v->type) {
		default:
			NOT_REACHED();

		case VehicleType::Road:
		case VehicleType::Train:
			break;

		case VehicleType::Aircraft:
		case VehicleType::Ship:
			DirtyVehicleListWindowForVehicle(v);
			break;
	}

	const bool has_destination = UpdateOrderDest(v, order);
	if (ArmBuriedWaypointAtCurrentPosition(v)) return false;
	return has_destination && may_reverse;
}

bool Order::UseOccupancyValueForAverage() const
{
	if (this->GetOccupancy() == 0) return false;
	if (this->GetOccupancy() > 1) return true;

	if (this->IsType(OT_GOTO_STATION)) {
		OrderUnloadType unload_type = this->GetUnloadType();
		if ((unload_type == OrderUnloadType::Transfer || unload_type == OrderUnloadType::Unload) && this->GetLoadType() == OrderLoadType::NoLoad) return false;
	}

	return true;
}

/**
 * Check whether the given vehicle should stop at the given station
 * based on this order and the non-stop settings.
 * @param last_station_visited the last visited station.
 * @param station the station to stop at.
 * @param waypoint if station is a waypoint.
 * @return true if the vehicle should stop.
 */
bool Order::ShouldStopAtStation(StationID last_station_visited, StationID station, bool waypoint) const
{
	if (waypoint) return this->IsType(OT_GOTO_WAYPOINT) && this->dest == station && (this->IsWaitTimetabled() || this->GetWaypointFlags().Test(OrderWaypointFlag::Stop));
	if (this->IsType(OT_WAIT_COUPLE) && this->HasWaitCoupleStation()) return this->GetWaitCoupleStation() == station && last_station_visited != station;
	if (this->IsType(OT_LOADING_ADVANCE) && this->dest == station) return true;
	bool is_dest_station = this->IsType(OT_GOTO_STATION) && this->dest == station;

	return (!this->IsType(OT_GOTO_DEPOT) || this->GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders)) &&
			!this->IsType(OT_GOTO_COUPLE) &&
			(last_station_visited != station) && // Do stop only when we've not just been there
			/* Finally do stop when there is no non-stop flag set for this type of station. */
			!(this->GetNonStopType() & (is_dest_station ? ONSF_NO_STOP_AT_DESTINATION_STATION : ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS));
}

/**
 * Check whether the given vehicle should stop at the given station
 * based on this order and the non-stop settings.
 * @param v       the vehicle that might be stopping.
 * @param station the station to stop at.
 * @param waypoint if station is a waypoint.
 * @return true if the vehicle should stop.
 */
bool Order::ShouldStopAtStation(const Vehicle *v, StationID station, bool waypoint) const
{
	return this->ShouldStopAtStation(v->last_station_visited, station, waypoint);
}

/**
 * A vehicle can leave the current station with cargo if:
 * 1. it can load cargo here OR
 * 2a. it could leave the last station with cargo AND
 * 2b. it doesn't have to unload all cargo here.
 * @param has_cargo Whether the vehicle has cargo.
 * @return \c true iff the vehicle can leave.
 */
bool Order::CanLeaveWithCargo(bool has_cargo, CargoType cargo) const
{
	if (this->GetCargoLoadType(cargo) != OrderLoadType::NoLoad) return true;

	if (has_cargo) {
		const OrderUnloadType unload_type = this->GetCargoUnloadType(cargo);
		return !(unload_type == OrderUnloadType::Unload || unload_type == OrderUnloadType::Transfer);
	} else {
		return false;
	}
}

/**
 * Mass change the target of an order.
 * This implemented by adding a new order and if that succeeds deleting the previous one.
 * @param flags operation to perform
 * @param from_dest The destination ID to change from
 * @param vehtype The vehicle type
 * @param order_type The order type
 * @param cargo_filter Cargo filter
 * @param to_dest The destination ID to change to
 * @return the cost of this operation or an error
 */
CommandCost CmdMassChangeOrder(DoCommandFlags flags, DestinationID from_dest, VehicleType vehtype, OrderType order_type, CargoType cargo_filter, DestinationID to_dest)
{
	if (flags.Test(DoCommandFlag::Execute)) {
		for (Vehicle *v : Vehicle::IterateTypeFrontOnly(vehtype)) {
			if (v->IsPrimaryVehicle() && CheckOwnership(v->owner).Succeeded() && VehicleCargoFilter(v, cargo_filter)) {
				uint index = 0;
				for (const Order *order : v->Orders()) {
					if (order->GetDestination() == from_dest && order->IsType(order_type) &&
							!(order_type == OT_GOTO_DEPOT && order->GetDepotActionType() & ODATFB_NEAREST_DEPOT)) {
						Order new_order(*order);
						new_order.SetDestination(to_dest);
						if (CmdInsertOrderIntl(flags, v, index + 1, new_order, {CmdInsertOrderIntlFlag::AllowLoadByCargoType, CmdInsertOrderIntlFlag::AllowDuplicateUnbunch}).Succeeded()) {
							Command<Commands::DeleteOrder>::Do(flags, OrderTargetType::Vehicle, v->index.base(), index);
						}
					}
					index++;
				}
			}
		}
	}
	return CommandCost();
}

void UpdateOrderUIOnDateChange()
{
	SetWindowClassesDirty(WindowClass::VehicleOrders);
	SetWindowClassesDirty(WindowClass::VehicleTimetable);
	SetWindowClassesDirty(WindowClass::ScheduledDispatchSlots);
	InvalidateWindowClassesData(WindowClass::DepartureBoard);
}

const char *GetOrderTypeName(OrderType order_type)
{
	static const char *names[] = {
		"OT_NOTHING",
		"OT_GOTO_STATION",
		"OT_GOTO_DEPOT",
		"OT_LOADING",
		"OT_LEAVESTATION",
		"OT_DUMMY",
		"OT_GOTO_WAYPOINT",
		"OT_CONDITIONAL",
		"OT_IMPLICIT",
		"OT_WAITING",
		"OT_LOADING_ADVANCE",
		"OT_SLOT",
		"OT_COUNTER",
		"OT_LABEL",
		"OT_SLOT_GROUP",
		"OT_GOTO_COUPLE",
		"OT_WAIT_COUPLE",
		"OT_DECOUPLE",
		"OT_EXECUTE_SCHEDULE",
	};
	static_assert(lengthof(names) == OT_END);
	if (order_type < OT_END) return names[order_type];
	return "???";
}

void InsertOrderCmdData::SerialisePayload(BufferSerialisationRef buffer) const
{
	buffer.Send_bool(this->is_list);
	if (this->is_list) {
		buffer.Send_generic(this->list);
	} else {
		buffer.Send_generic(this->veh);
	}
	buffer.Send_generic(this->sel_ord);
	buffer.Send_generic(this->new_order);
	buffer.Send_bool(this->external_flight);
}

bool InsertOrderCmdData::Deserialise(DeserialisationBuffer &buffer, StringValidationSettings default_string_validation)
{
	this->is_list = buffer.Recv_bool();
	if (this->is_list) {
		buffer.Recv_generic(this->list, default_string_validation);
	} else {
		buffer.Recv_generic(this->veh, default_string_validation);
	}
	buffer.Recv_generic(this->sel_ord, default_string_validation);
	buffer.Recv_generic(this->new_order, default_string_validation);
	this->external_flight = buffer.Recv_bool();

	return true;
}

void InsertOrderCmdData::FormatDebugSummary(format_target &output) const
{
	if (this->is_list) {
		output.format("order list {}, {}, order: ", this->list.base(), this->sel_ord);
	} else {
		output.format("vehicle {}, {}, order: ", this->veh.base(), this->sel_ord);
	}

	auto handler = [&]<size_t... Tindices>(std::index_sequence<Tindices...>) {
		output.format(Order::CMD_TUPLE_FMT, std::get<Tindices>(this->new_order)...);
	};
	handler(std::make_index_sequence<std::tuple_size_v<decltype(this->new_order)>>{});
}

void BulkOrderCmdData::SerialisePayload(BufferSerialisationRef buffer) const
{
	buffer.Send_generic(this->veh);
	buffer.Send_buffer(this->cmds);
}

bool BulkOrderCmdData::Deserialise(DeserialisationBuffer &buffer, StringValidationSettings default_string_validation)
{
	buffer.Recv_generic(this->veh, default_string_validation);
	this->cmds = buffer.Recv_buffer();
	if (this->cmds.size() > BULK_ORDER_MAX_CMD_SIZE) return false;
	return true;
}

void BulkOrderCmdData::FormatDebugSummary(format_target &output) const
{
	output.format("{}, {} command bytes", this->veh, this->cmds.size());
}

/**
 * Bulk order operation
 * @param flags Operation to perform.
 * @param cmd_data Command data.
 * @return the cost of this operation or an error
 */
CommandCost CmdBulkOrder(DoCommandFlags flags, const BulkOrderCmdData &cmd_data)
{
	Vehicle *v = Vehicle::GetIfValid(cmd_data.veh);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		InvalidateWindowData(WindowClass::VehicleOrderImportErrors, v->index);

		if (v->orders == nullptr) {
			if (!OrderList::CanAllocateItem()) return CommandCost(STR_ERROR_NO_MORE_SPACE_FOR_ORDERS);
			v->orders = OrderList::Create(nullptr, v);
			v->primary_order = v->orders->index;
		}

		VehicleOrderID insert_pos = INVALID_VEH_ORDER_ID;
		VehicleOrderID modify_pos = INVALID_VEH_ORDER_ID;
		CommandCost last_result = CommandCost();

		uint active_schedule_id = UINT_MAX;
		DispatchSchedule *active_schedule = nullptr;
		uint32_t active_schedule_after_end = 0;
		bool update_active_schedule = false;

		bool dirty_dispatch_windows = false;

		auto flush_active_schedule = [&]() {
			if (update_active_schedule) {
				active_schedule->UpdateScheduledDispatch(nullptr);
				update_active_schedule = false;
				dirty_dispatch_windows = true;
			}
		};

		auto create_error_order = [&]() {
			Order error_order;
			error_order.MakeLabel(OLST_ERROR);
			error_order.SetColour(Colours::Red);
			error_order.SetLabelError(OrderLabelError::ParseError);

			if (modify_pos != INVALID_VEH_ORDER_ID) {
				DeleteOrder(v, modify_pos);
				InsertOrder(v, std::move(error_order), modify_pos);
				modify_pos = INVALID_VEH_ORDER_ID;
			} else {
				if (v->GetNumOrders() < MAX_VEH_ORDER_ID) InsertOrder(v, std::move(error_order), insert_pos);
			}
			last_result = CommandCost();
		};

		DeserialisationBuffer buf(cmd_data.cmds.data(), cmd_data.cmds.size());
		while (buf.CanDeserialiseBytes(1, false)) {
			const BulkOrderOp op = static_cast<BulkOrderOp>(buf.Recv_uint8());
			switch (op) {
				case BulkOrderOp::ClearOrders:
					ClearVehicleOrders(v);
					insert_pos = INVALID_VEH_ORDER_ID;
					modify_pos = INVALID_VEH_ORDER_ID;
					break;

				case BulkOrderOp::Insert: {
					Order new_order{};
					buf.Recv_generic_member_ptrs(new_order, Order::GetCmdRefFields());
					if (buf.error) return CMD_ERROR;
					last_result = CmdInsertOrderIntl(flags, v, insert_pos, new_order, {});
					auto result_pos = last_result.GetResultData<VehicleOrderID>();
					if (last_result.Succeeded() && result_pos.has_value()) {
						modify_pos = *result_pos;
						if (insert_pos != INVALID_VEH_ORDER_ID) insert_pos++;
					} else {
						modify_pos = INVALID_VEH_ORDER_ID;
					}
					break;
				}

				case BulkOrderOp::Modify: {
					ModifyOrderFlags mof;
					uint16_t data;
					CargoType cargo_id;
					std::string text;
					buf.Recv_generic_seq({}, mof, data, cargo_id, text);
					if (buf.error) return CMD_ERROR;
					if (modify_pos != INVALID_VEH_ORDER_ID) {
						last_result = CmdModifyOrder(flags, OrderTargetType::Vehicle, cmd_data.veh.base(), modify_pos, mof, data, cargo_id, text);
					}
					break;
				}

				case BulkOrderOp::SetServiceNumber: {
					uint8_t mode;
					std::string number;
					buf.Recv_generic_seq({}, mode, number);
					if (buf.error) return CMD_ERROR;
					if (modify_pos != INVALID_VEH_ORDER_ID) last_result = CmdSetOrderServiceNumber(flags, OrderTargetType::Vehicle, cmd_data.veh.base(), modify_pos, mode, number);
					break;
				}

				case BulkOrderOp::Refit: {
					CargoType cargo;
					buf.Recv_generic(cargo, {});
					if (buf.error) return CMD_ERROR;
					if (modify_pos != INVALID_VEH_ORDER_ID) {
						last_result = CmdOrderRefit(flags, cmd_data.veh, modify_pos, cargo);
					}
					break;
				}

				case BulkOrderOp::Timetable: {
					ModifyTimetableFlags mtf;
					uint32_t data;
					ModifyTimetableCtrlFlags ctrl_flags;
					buf.Recv_generic_seq({}, mtf, data, ctrl_flags);
					if (buf.error) return CMD_ERROR;
					if (modify_pos != INVALID_VEH_ORDER_ID) {
						last_result = CmdChangeTimetable(flags, OrderTargetType::Vehicle, cmd_data.veh.base(), modify_pos, mtf, data, ctrl_flags);
					}
					break;
				}

				case BulkOrderOp::InsertFail:
					modify_pos = INVALID_VEH_ORDER_ID;
					create_error_order();
					break;

				case BulkOrderOp::ReplaceWithFail:
					if (modify_pos != INVALID_VEH_ORDER_ID) {
						create_error_order();
					}
					break;

				case BulkOrderOp::ReplaceOnFail:
					if (last_result.Failed()) {
						create_error_order();
					}
					break;

				case BulkOrderOp::SeekTo:
					buf.Recv_generic_integer(insert_pos);
					modify_pos = insert_pos;
					if (insert_pos > v->GetNumOrders()) insert_pos = INVALID_VEH_ORDER_ID;
					if (modify_pos >= v->GetNumOrders()) modify_pos = INVALID_VEH_ORDER_ID;
					last_result = CommandCost();
					break;

				case BulkOrderOp::Move: {
					VehicleOrderID from;
					VehicleOrderID to;
					uint16_t count;
					buf.Recv_generic_seq({}, from, to, count);
					if (buf.error) return CMD_ERROR;
					if (count == INVALID_VEH_ORDER_ID) count = v->GetNumOrders() - from;
					last_result = CmdMoveOrder(flags, OrderTargetType::Vehicle, cmd_data.veh.base(), from, to, count);
					insert_pos = INVALID_VEH_ORDER_ID;
					modify_pos = INVALID_VEH_ORDER_ID;
					break;
				}

				case BulkOrderOp::AdjustTravelAfterReverse: {
					VehicleOrderID start;
					uint16_t count;
					buf.Recv_generic_seq({}, start, count);
					if (buf.error) return CMD_ERROR;
					if (count == INVALID_VEH_ORDER_ID) count = v->GetNumOrders() - start;
					if (start < v->GetNumOrders() && start + count <= v->GetNumOrders() && v->GetNumOrders() > 1) {
						std::vector<Order> &orders = v->orders->GetOrderVector();
						AdjustTravelAfterOrderReverse(std::span<Order>(orders).subspan(start, count));
						for (Vehicle *u = v->FirstShared(); u != nullptr; u = u->NextShared()) {
							InvalidateVehicleOrder(u, VIWD_MODIFY_ORDERS);
						}
					}
					insert_pos = INVALID_VEH_ORDER_ID;
					modify_pos = INVALID_VEH_ORDER_ID;
					break;
				}

				case BulkOrderOp::SetRouteOverlayColour: {
					Colours colour;
					buf.Recv_generic_integer(colour);
					if (buf.error) return CMD_ERROR;
					CmdSetRouteOverlayColour(flags, cmd_data.veh, colour);
					break;
				}

				/* Scheduled dispatch opcodes follow */

				case BulkOrderOp::ClearSchedules:
					for (Vehicle *u = v->FirstShared(); u != nullptr; u = u->NextShared()) {
						u->dispatch_records.clear();
					}
					if (v->GetNumOrders() == 0) {
						/* No orders, fast path */
						v->orders->GetScheduledDispatchScheduleSet().clear();
						SchdispatchInvalidateWindows(v);
					} else {
						/* Delete schedules individually, perform order updates */
						for (uint i = v->orders->GetScheduledDispatchScheduleCount(); i > 0; i--) {
							CmdSchDispatchRemoveSchedule(flags, OrderTargetType::Vehicle, cmd_data.veh.base(), i - 1);
						}
					}
					break;

				case BulkOrderOp::AppendSchedule: {
					flush_active_schedule();

					StateTicks start_tick;
					uint32_t duration;
					buf.Recv_generic_seq({}, start_tick, duration);
					if (buf.error) return CMD_ERROR;
					if (CmdSchDispatchAddNewSchedule(flags, OrderTargetType::Vehicle, cmd_data.veh.base(), start_tick, duration).Succeeded()) {
						active_schedule_id = v->orders->GetScheduledDispatchScheduleCount() - 1;
						active_schedule = &v->orders->GetDispatchScheduleByIndex(active_schedule_id);
						active_schedule_after_end = 0;
					} else {
						active_schedule_id = UINT_MAX;
						active_schedule = nullptr;
					}
					break;
				}

				case BulkOrderOp::SelectSchedule: {
					flush_active_schedule();

					buf.Recv_generic_seq({}, active_schedule_id);
					if (buf.error) return CMD_ERROR;
					if (active_schedule_id >= v->orders->GetScheduledDispatchScheduleCount()) {
						active_schedule_id = UINT_MAX;
						active_schedule = nullptr;
					} else {
						active_schedule = &v->orders->GetDispatchScheduleByIndex(active_schedule_id);
						const std::vector<DispatchSlot> &dslist = active_schedule->GetScheduledDispatch();
						active_schedule_after_end = dslist.empty() ? 0 : dslist.back().offset + 1;
					}
					break;
				}

				case BulkOrderOp::SetDispatchEnabled: {
					bool enabled;
					buf.Recv_generic_seq({}, enabled);
					if (buf.error) return CMD_ERROR;
					CmdSchDispatchSetEnabled(flags, OrderTargetType::Vehicle, cmd_data.veh.base(), enabled);
					break;
				}

				case BulkOrderOp::RenameSchedule: {
					std::string text;
					buf.Recv_generic_seq({}, text);
					if (buf.error) return CMD_ERROR;
					if (active_schedule_id != UINT_MAX) {
						CmdSchDispatchRenameSchedule(flags, OrderTargetType::Vehicle, cmd_data.veh.base(), active_schedule_id, text);
					}
					break;
				}

				case BulkOrderOp::RenameScheduleTag: {
					uint16_t tag_id;
					std::string text;
					buf.Recv_generic_seq({}, tag_id, text);
					if (buf.error) return CMD_ERROR;
					if (active_schedule_id != UINT_MAX) {
						CmdSchDispatchRenameTag(flags, OrderTargetType::Vehicle, cmd_data.veh.base(), active_schedule_id, tag_id, text);
					}
					break;
				}

				case BulkOrderOp::EditScheduleRoute: {
					DispatchSlotRouteID route_id;
					std::string text;
					buf.Recv_generic_seq({}, route_id, text);
					if (buf.error) return CMD_ERROR;
					if (active_schedule_id != UINT_MAX) {
						CmdSchDispatchEditRoute(flags, OrderTargetType::Vehicle, cmd_data.veh.base(), active_schedule_id, route_id, text);
					}
					break;
				}

				case BulkOrderOp::SetScheduleMaxDelay: {
					uint32_t delay;
					buf.Recv_generic_seq({}, delay);
					if (buf.error) return CMD_ERROR;
					if (active_schedule_id != UINT_MAX) {
						active_schedule->SetScheduledDispatchDelay(delay);
						dirty_dispatch_windows = true;
					}
					break;
				}

				case BulkOrderOp::SetScheduleReuseSlots: {
					bool reuse;
					buf.Recv_generic_seq({}, reuse);
					if (buf.error) return CMD_ERROR;
					if (active_schedule_id != UINT_MAX) {
						active_schedule->SetScheduledDispatchReuseSlots(reuse);
						dirty_dispatch_windows = true;
					}
					break;
				}

				case BulkOrderOp::AddScheduleSlot:
				case BulkOrderOp::AddScheduleSlotWithFlags: {
					uint32_t offset;
					uint16_t flags = 0;
					DispatchSlotRouteID route_id = 0;
					buf.Recv_generic_seq({}, offset);
					if (op == BulkOrderOp::AddScheduleSlotWithFlags) buf.Recv_generic_seq({}, flags, route_id);
					if (buf.error) return CMD_ERROR;
					if (active_schedule_id != UINT_MAX) {
						std::vector<DispatchSlot> &dslist = active_schedule->GetScheduledDispatchMutable();
						if (offset >= active_schedule_after_end) {
							/* Append to end, fast path */
							dslist.push_back({ offset, flags, route_id });
							active_schedule_after_end = offset + 1;
						} else {
							auto insert_position = std::lower_bound(dslist.begin(), dslist.end(), DispatchSlot{ offset, 0 });
							if (insert_position != dslist.end() && insert_position->offset == offset) {
								insert_position->flags = flags;
								insert_position->route_id = route_id;
							} else {
								dslist.insert(insert_position, { offset, flags, route_id });
							}
						}
						update_active_schedule = true;
					}
					break;
				}

				default:
					return CMD_ERROR;
			}
		}

		flush_active_schedule();
		if (dirty_dispatch_windows) {
			SetTimetableWindowsDirty(v, STWDF_SCHEDULED_DISPATCH);
		}

		if (buf.error) return CMD_ERROR;
	}

	return CommandCost();
}
