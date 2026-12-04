/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file order_base.h Base class for orders. */

#ifndef ORDER_BASE_H
#define ORDER_BASE_H

#include "passenger_fare.h"
#include "legacy_passenger_fare.h"
#include "order_type.h"
#include "core/pool_type.hpp"
#include "core/bitmath_func.hpp"
#include "cargo_type.h"
#include "depot_type.h"
#include "direction_type.h"
#include "station_type.h"
#include "station_container.h"
#include "tile_type.h"
#include "vehicle_type.h"
#include "group_type.h"
#include "cargotype.h"
#include "company_type.h"
#include "date_type.h"
#include "gfx_type.h"
#include "sl/saveload_common_type.h"

#include "core/tinystring_type.hpp"
#include <functional>
#include <memory>
#include <string_view>
#include <vector>
#include "3rdparty/cpp-btree/btree_map.h"

using OrderPool = Pool<OrderPoolItem, OrderID, 256>;
using OrderListPool = Pool<OrderList, OrderListID, 128>;
extern OrderPool _order_pool;
extern OrderListPool _orderlist_pool;
extern btree::btree_map<uint32_t, uint32_t> _order_destination_refcount_map;
extern bool _order_destination_refcount_map_valid;

static const StationID ORDER_NO_VIA_STATION{0xFFFE};

inline uint32_t OrderDestinationRefcountMapKey(DestinationID dest, CompanyID cid, OrderType order_type, VehicleType veh_type)
{
	static_assert(sizeof(dest) == 2);
	static_assert(OT_END <= 32);
	return (((uint32_t) dest.base()) << 16) | (((uint32_t) cid.base()) << 8) | (((uint32_t) order_type) << 3) | (uint8_t) ((uint32_t) veh_type);
}

void IntialiseOrderDestinationRefcountMap();

template <typename F> void IterateOrderRefcountMapForDestinationID(DestinationID dest, F handler)
{
	/* Execute-schedule changes invalidate this derived cache; reads must rebuild it. */
	if (!_order_destination_refcount_map_valid) IntialiseOrderDestinationRefcountMap();
	for (auto lb = _order_destination_refcount_map.lower_bound(OrderDestinationRefcountMapKey(dest, (CompanyID) 0, (OrderType) 0, (VehicleType) 0)); lb != _order_destination_refcount_map.end(); ++lb) {
		if (GB(lb->first, 16, 16) != dest) return;
		if (lb->second && !handler((CompanyID) GB(lb->first, 8, 8), (OrderType) GB(lb->first, 3, 5), (VehicleType) GB(lb->first, 0, 3), lb->second)) return;
	}
}

void ClearOrderDestinationRefcountMap();

/*
 * xflags bits:
 * Bit 0:    OT_CONDITIONAL and OT_GOTO_DEPOT: IsWaitTimetabled(): Depot: wait is timetabled, conditional: branch travel time
 * Bit 1:    IsWaitFixed(): Wait time fixed
 * Bits 2-3: GetLeaveType(): Order leave type
 * Bit 4:    IsTravelFixed(): Travel time fixed
 * Bits 5-7: GetRoadVehTravelDirection(): Road vehicle travel direction
 */
/*
 * xdata users:
 * OT_COUNTER: Counter operation value (not counter ID)
 * OrderConditionVariable::SlotOccupancy, OrderConditionVariable::VehicleInSlot: Trace restrict slot ID
 * OrderConditionVariable::VehicleInSlotGroup: Trace restrict slot group ID
 * OrderConditionVariable::CounterValue: Bits 0-15: Counter comparison value, Bits 16-31: Counter ID
 * OrderConditionVariable::Timetable: Timetable lateness/earliness
 * OrderConditionVariable::TimeDate: Time/date
 * OrderConditionVariable::CargoWaitingAmount: Bits 0-15: Cargo quantity comparison value, Bits 16-31: Via station ID + 2
 * OrderConditionVariable::CargoWaitingAmountPercentage: Bits 0-15: Cargo quantity comparison value, Bits 16-31: Via station ID + 2
 * OrderConditionVariable::CargoLoadPercentage: Cargo percentage comparison value
 * OrderConditionVariable::DispatchSlot: Bits 0-15: Dispatch schedule ID
 * OrderConditionVariable::Percent: Bits 0-7: Jump counter
 * OT_GOTO_COUPLE: Bits 0-15: Trace restrict slot ID to couple with (0xFFFF = any), Bits 16-31: Trace restrict slot group ID to couple with (0xFFFF = any)
 * OT_DECOUPLE: Bit 16: First part may leave the decouple station in the same direction as the other part,
 *              Bit 17: Second part may leave the decouple station in the same direction as the other part
 */
/*
 * xdata2 users:
 * OrderConditionVariable::CargoWaiting: Bits 0-15: Station ID to test + 1
 * OrderConditionVariable::CargoAcceptance: Bits 0-15: Station ID to test + 1
 * OrderConditionVariable::FreePlatforms: Bits 0-15: Station ID to test + 1
 * OrderConditionVariable::CargoWaitingAmount: Bits 0-15: Station ID to test + 1
 * OrderConditionVariable::CargoWaitingAmountPercentage: Bits 0-15: Station ID to test + 1, Bit 16: Refit mode
 * OrderConditionVariable::DispatchSlot: OCDM_ROUTE_ID: Bits 0-15: Route ID
 * OT_GOTO_COUPLE: Bits 0-15: Couple station ID + 1 (0 = any), Bits 16-31: Vehicle group ID + 1 (0 = any)
 */

struct OrderExtraInfo {
	uint64_t last_bus_departure = 0; ///< Simulation tick of departure at this directional call.
	uint32_t bus_headway = 0; ///< Smoothed observed interval between buses at this call.
	TileIndex fare_from = INVALID_TILE, fare_to = INVALID_TILE;
	uint32_t fare_tiles = 0;
	uint8_t external_cargo_flags = 0; ///< Independent of depot action bits; retained during external waiting.
	TinyString station_service_number{};
	uint8_t station_service_mode = 0; ///< 0: unchanged, 1: manual, 2: dispatch.
	TinyString couple_service_number{}; ///< Service number the waiting train must have (empty = any).

	uint8_t cargo_type_flags[NUM_CARGO] = {}; ///< Load/unload types for each cargo type.
	uint32_t xdata = 0;                       ///< Extra arbitrary data
	uint32_t xdata2 = 0;                      ///< Extra arbitrary data
	uint16_t dispatch_index = 0;              ///< Scheduled dispatch index + 1
	uint8_t xflags = 0;                       ///< Extra flags
	uint8_t colour = 0;                       ///< Order colour + 1
	uint8_t rv_transport_flags = 0;           ///< Road vehicle transport (RoRo): load/unload flags for this station order.
	uint8_t rv_transport_max = 0;             ///< Road vehicle transport (RoRo): maximum number of road vehicles to load (0 = unlimited).
	uint8_t rv_transport_load_state = 0;      ///< Road vehicle transport (RoRo): candidate load state criterion (RVTransportLoadState).
	uint8_t rv_transport_cargo_mode = 0;      ///< Road vehicle transport (RoRo): candidate cargo criterion (RVTransportCargoMode).
	uint8_t rv_transport_cargo = 0;           ///< Road vehicle transport (RoRo): cargo of the cargo criterion.
	uint16_t rv_transport_min_wait = 0;       ///< Road vehicle transport (RoRo): minimum days the candidate must have been waiting (0 = no minimum).
	uint16_t rv_transport_slot = 0;           ///< Road vehicle transport (RoRo): trace restrict slot the candidate must hold, slot id + 1 (0 = any).
	uint16_t rv_transport_slot_group = 0;    ///< Road vehicle transport (RoRo): trace restrict slot group the candidate must hold a slot of, group id + 1 (0 = any).
	uint16_t rv_transport_group = 0;         ///< Road vehicle transport (RoRo): vehicle group the candidate must belong to, group id + 1 (0 = any).
	uint16_t rv_transport_dest_station = 0;   ///< Reserved: a dropped criterion ("the first station the candidate declares for unloading"), kept so that savegames written with feature version 2 still load.
	uint16_t wait_couple_slot = 0;           ///< Wait-for-couple: trace restrict slot the approaching train must hold, slot id + 1 (0 = any).
	uint16_t wait_couple_slot_group = 0;     ///< Wait-for-couple: trace restrict slot group the approaching train must hold a slot of, group id + 1 (0 = any).
	WaitCouplePowerMode wait_couple_power_mode = WaitCouplePowerMode::Any;
	bool wait_couple_split_partner = false;
	uint16_t wait_couple_power_hp = 0;
	uint16_t wait_couple_group = 0;          ///< Wait-for-couple: vehicle group the approaching train must belong to, group id + 1 (0 = any).
};

namespace upstream_sl {
	SaveLoadTable GetOrderDescription();
	SaveLoadTable GetOrderListDescription();
	template <typename T>
	class SlOrders;
	class SlVehicleCommon;
	class SlVehicleDisaster;
}

/* If you change this, keep in mind that it is saved in 3 places:
 * - Load_ORDR, all the global orders
 * - Vehicle -> current_order
 * - REF_ORDER
 */
struct Order {
private:
	friend NamedSaveLoadTable GetVehicleDescription(VehicleType vt);      ///< Saving and loading the current order of vehicles.
	friend void Load_VEHS();                                              ///< Loading of ancient vehicles.
	friend NamedSaveLoadTable GetOrderDescription();                      ///< Saving and loading of orders.
	friend struct OrderExtraDataStructHandler;                            ///< Saving and loading of orders.
	friend struct VehicleOrderExtraDataStructHandler;                     ///< Saving and loading of orders.
	friend upstream_sl::SaveLoadTable upstream_sl::GetOrderDescription(); ///< Saving and loading of orders.
	template <typename T>
	friend class upstream_sl::SlOrders;
	friend upstream_sl::SlVehicleCommon;
	friend upstream_sl::SlVehicleDisaster;
	friend void Load_ORDX();                                             ///< Saving and loading of orders.
	friend void Load_VEOX();                                             ///< Saving and loading of orders.

	std::unique_ptr<OrderExtraInfo> extra; ///< Extra order info

	uint16_t flags{};              ///< Load/unload types, depot order/action types.
	DestinationID dest{};          ///< The destination of the order.
	uint16_t type{};                ///< The type of order + non-stop flags
	CargoType refit_cargo{};       ///< Refit CargoType
	uint8_t decouple_flags{};      ///< Couple/decouple types and count.
	uint8_t occupancy{};           ///< Estimate of vehicle occupancy on departure, for the current order, 0 indicates invalid, 1 - 101 indicate 0 - 100%

	TimetableTicks wait_time{};    ///< How long in ticks to wait at the destination.
	TimetableTicks travel_time{};  ///< How long in ticks the journey to this destination should take.
	uint16_t couple_speed_value1{}; ///< First coupling speed threshold in its recorded display units.
	uint16_t couple_speed_value2{}; ///< Second coupling speed threshold in its recorded display units.
	uint8_t couple_speed_unit1{1}; ///< First threshold unit code (metric by default).
	uint8_t couple_speed_unit2{1}; ///< Second threshold unit code (metric by default).
	uint8_t couple_speed_comparator1{}; ///< First threshold comparator (0 = disabled).
	uint8_t couple_speed_comparator2{}; ///< Second threshold comparator (0 = disabled).
	uint16_t max_speed{};          ///< How fast the vehicle may go on the way to the destination.

public:
	uint8_t GetServiceNumberMode() const { return this->extra ? this->extra->station_service_mode : 0; }
	bool IsServiceNumberChangePoint() const { return this->IsExternalTripOrder() || this->IsType(OT_GOTO_WAYPOINT) || (this->IsType(OT_GOTO_STATION) && !(this->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION)); }
	std::string_view GetServiceNumber() const { return this->extra ? std::string_view(this->extra->station_service_number) : std::string_view{}; }
	void SetServiceNumber(uint8_t mode, std::string_view number)
	{
		if (mode == 0 && !this->extra) return;
		this->CheckExtraInfoAlloced();
		this->extra->station_service_mode = mode;
		this->extra->station_service_number = number;
	}

	/** Get the service number a coupling partner must have; empty means no restriction. */
	std::string_view GetCoupleServiceNumber() const { return this->extra ? std::string_view(this->extra->couple_service_number) : std::string_view{}; }

	/** Does this couple order restrict coupling to a specific service number? */
	bool HasCoupleServiceNumber() const { return !this->GetCoupleServiceNumber().empty(); }

	/** Set the required service number of the coupling partner; an empty string clears it. */
	void SetCoupleServiceNumber(std::string_view number)
	{
		if (number.empty() && !this->extra) return;
		this->CheckExtraInfoAlloced();
		this->extra->couple_service_number = number;
	}
private:
	void AllocExtraInfo();
	void DeAllocExtraInfo();

	inline void CheckExtraInfoAlloced()
	{
		if (!this->extra) this->AllocExtraInfo();
	}

	inline uint8_t GetXFlags() const
	{
		return this->extra != nullptr ? this->extra->xflags : 0;
	}

	inline uint8_t &GetXFlagsRef()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->xflags;
	}

public:
	/**
	 * Move the per-cargo load/unload flags of one cargo slot to another one.
	 * @param from The cargo slot to move the flags from.
	 * @param to The cargo slot to move the flags to.
	 */
	inline void MoveCargoTypeFlags(CargoType from, CargoType to)
	{
		if (!this->extra) return;
		this->extra->cargo_type_flags[to] = this->extra->cargo_type_flags[from];
		this->extra->cargo_type_flags[from] = 0;
	}

	DepotID GetExternalReturnDepot() const { const uint16_t value = this->GetXData() & 0xFFFF; return value == 0 ? DepotID::Invalid() : DepotID{uint16_t(value - 1)}; }
	void SetExternalReturnDepot(DepotID id) { this->SetXDataLow(id == DepotID::Invalid() ? 0 : uint16_t(id.base() + 1)); }

	inline uint32_t GetXData() const
	{
		return this->extra != nullptr ? this->extra->xdata : 0;
	}

	inline uint16_t GetXDataLow() const
	{
		return (uint16_t)GB(this->GetXData(), 0, 16);
	}

	inline uint16_t GetXDataHigh() const
	{
		return (uint16_t)GB(this->GetXData(), 16, 16);
	}

	inline uint32_t &GetXDataRef()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->xdata;
	}

	inline void SetXDataLow(uint16_t data)
	{
		SB(this->GetXDataRef(), 0, 16, data);
	}

	inline void SetXDataHigh(uint16_t data)
	{
		SB(this->GetXDataRef(), 16, 16, data);
	}

	/** Road vehicle transport (RoRo): get load/unload flags of this station order. */
	inline uint8_t GetRVTransportFlags() const
	{
		return this->extra != nullptr ? this->extra->rv_transport_flags : 0;
	}

	/** Road vehicle transport (RoRo): writable reference to load/unload flags. */
	inline uint8_t &GetRVTransportFlagsRef()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->rv_transport_flags;
	}

	/** Road vehicle transport (RoRo): candidate load state criterion (RVTransportLoadState). */
	inline uint8_t GetRVTransportLoadState() const
	{
		return this->extra != nullptr ? this->extra->rv_transport_load_state : 0;
	}

	/** Road vehicle transport (RoRo): writable reference to the load state criterion. */
	inline uint8_t &GetRVTransportLoadStateRef()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->rv_transport_load_state;
	}

	/** Road vehicle transport (RoRo): candidate cargo criterion (RVTransportCargoMode). */
	inline uint8_t GetRVTransportCargoMode() const
	{
		return this->extra != nullptr ? this->extra->rv_transport_cargo_mode : 0;
	}

	/** Road vehicle transport (RoRo): writable reference to the cargo criterion mode. */
	inline uint8_t &GetRVTransportCargoModeRef()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->rv_transport_cargo_mode;
	}

	/** Road vehicle transport (RoRo): cargo of the cargo criterion. */
	inline uint8_t GetRVTransportCargo() const
	{
		return this->extra != nullptr ? this->extra->rv_transport_cargo : 0;
	}

	/** Road vehicle transport (RoRo): writable reference to the cargo of the cargo criterion. */
	inline uint8_t &GetRVTransportCargoRef()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->rv_transport_cargo;
	}

	/** Road vehicle transport (RoRo): minimum waiting time (in days) of a candidate, 0 = no minimum. */
	inline uint16_t GetRVTransportMinWait() const
	{
		return this->extra != nullptr ? this->extra->rv_transport_min_wait : 0;
	}

	/** Road vehicle transport (RoRo): writable reference to the minimum waiting time. */
	inline uint16_t &GetRVTransportMinWaitRef()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->rv_transport_min_wait;
	}

	/** Road vehicle transport (RoRo): trace restrict slot the candidate must hold ("路签"), slot id + 1 (0 = any). */
	inline uint16_t GetRVTransportSlot() const
	{
		return this->extra != nullptr ? this->extra->rv_transport_slot : 0;
	}

	/** Road vehicle transport (RoRo): writable reference to the trace restrict slot criterion. */
	inline uint16_t &GetRVTransportSlotRef()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->rv_transport_slot;
	}

	/** Road vehicle transport (RoRo): trace restrict slot group the candidate must hold a slot of ("路签组"), group id + 1 (0 = any). */
	inline uint16_t GetRVTransportSlotGroup() const
	{
		return this->extra != nullptr ? this->extra->rv_transport_slot_group : 0;
	}

	/** Road vehicle transport (RoRo): writable reference to the trace restrict slot group criterion. */
	inline uint16_t &GetRVTransportSlotGroupRef()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->rv_transport_slot_group;
	}

	/** Road vehicle transport (RoRo): vehicle group the candidate must belong to ("载具组"), group id + 1 (0 = any). */
	inline uint16_t GetRVTransportGroup() const
	{
		return this->extra != nullptr ? this->extra->rv_transport_group : 0;
	}

	/** Road vehicle transport (RoRo): writable reference to the vehicle group criterion. */
	inline uint16_t &GetRVTransportGroupRef()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->rv_transport_group;
	}

	/** Road vehicle transport (RoRo): most road vehicles this order may load in one visit (0 = no limit). */
	inline uint8_t GetRVTransportMax() const
	{
		return this->extra != nullptr ? this->extra->rv_transport_max : 0;
	}

	/** Road vehicle transport (RoRo): writable reference to the per-visit load limit. */
	inline uint8_t &GetRVTransportMaxRef()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->rv_transport_max;
	}

	inline uint32_t GetXData2() const
	{
		return this->extra != nullptr ? this->extra->xdata2 : 0;
	}

	inline uint16_t GetXData2Low() const
	{
		return (uint16_t)GB(this->GetXData2(), 0, 16);
	}

	inline uint16_t GetXData2High() const
	{
		return (uint16_t)GB(this->GetXData2(), 16, 16);
	}

	inline uint32_t &GetXData2Ref()
	{
		this->CheckExtraInfoAlloced();
		return this->extra->xdata2;
	}

	inline void SetXData2Low(uint16_t data)
	{
		SB(this->GetXData2Ref(), 0, 16, data);
	}

	inline void SetXData2High(uint16_t data)
	{
		SB(this->GetXData2Ref(), 16, 16, data);
	}

	inline uint16_t GetRawFlags() const
	{
		return this->flags;
	}

	Order() : flags(0), refit_cargo(CARGO_NO_REFIT), max_speed(UINT16_MAX) {}
	Order(uint16_t type, uint16_t flags, DestinationID dest) : flags(flags), dest(dest), type(type), refit_cargo(CARGO_NO_REFIT), occupancy(0), wait_time(0), travel_time(0), max_speed(UINT16_MAX) {}
	~Order() {}

	Order(const Order& other)
	{
		this->AssignOrder(other);
	}

	Order(Order&& other) = default;

	inline Order& operator=(Order const& other)
	{
		this->AssignOrder(other);
		return *this;
	}

	static constexpr auto GetCmdRefFields() { return std::make_tuple(&Order::type, &Order::flags, &Order::dest, &Order::couple_speed_value1, &Order::couple_speed_value2, &Order::couple_speed_unit1, &Order::couple_speed_unit2, &Order::couple_speed_comparator1, &Order::couple_speed_comparator2); }
	static constexpr char CMD_TUPLE_FMT[] = "t: {:X}, f: {:X}, d: {}, coupling speeds: {}, {}, units: {}, {}, comparators: {}, {}";

	/**
	 * Check whether this order is of the given type.
	 * @param type the type to check against.
	 * @return true if the order matches.
	 */
	inline bool IsType(OrderType type) const { return this->GetType() == type; }

	/**
	 * Check whether this order is either of OT_LOADING or OT_LOADING_ADVANCE.
	 * @return true if the order matches.
	 */
	inline bool IsAnyLoadingType() const { return this->GetType() == OT_LOADING || this->GetType() == OT_LOADING_ADVANCE; }

	/**
	 * Get the type of order of this order.
	 * @return the order type.
	 */
	inline OrderType GetType() const { return (OrderType)GB(this->type, 0, 5); }

	void InvalidateGuiOnRemove();
	void Free();

	/**
	 * Convert the order type field from the layout used by savegames which store it in a single
	 * byte, i.e. savegames which do not have the XSLFI_ORDER_DECOUPLE feature.
	 */
	void ConvertLegacyTypeLayout();

	void MakeGoToStation(StationID destination);
	void MakeGoToDepot(DestinationID destination, OrderDepotTypeFlags order, OrderNonStopFlags non_stop_type = ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS, OrderDepotActionFlags action = ODATF_SERVICE_ONLY, CargoType cargo = CARGO_NO_REFIT);
	void MakeGoToWaypoint(StationID destination);
	bool IsBuriedDepotVisit() const { return IsType(OT_GOTO_WAYPOINT) && GetWaypointFlags().Test(OrderWaypointFlag::DepotVisit); }
	void RouteToBuriedDepot(StationID facility);
	void RestoreDepotVisit();
	void MakeLoading(bool ordered);
	void MakeLeaveStation();
	void MakeDecouple();
	void MakeGoToCouple();
	void MakeWaitCouple();
	void MakeDummy();
	void MakeConditional(VehicleOrderID order);
	void MakeImplicit(StationID destination);
	void MakeWaiting();
	void MakeLoadingAdvance(StationID destination);
	void MakeReleaseSlot();
	void MakeTryAcquireSlot();
	void MakeReleaseSlotGroup();
	void MakeChangeCounter();
	void MakeLabel(OrderLabelSubType subtype);
	void MakeExecuteSchedule();

	/**
	 * Is this a 'goto' order with a real destination?
	 * @return True if the type is either #OT_GOTO_WAYPOINT, #OT_GOTO_DEPOT or #OT_GOTO_STATION.
	 */
	inline bool IsGotoOrder() const
	{
		return this->IsType(OT_GOTO_WAYPOINT) || this->IsType(OT_GOTO_DEPOT) || this->IsType(OT_GOTO_STATION);
	}

	/**
	 * Is this an order with a BaseStation destination?
	 * @return True if the type is either #OT_IMPLICIT, #OT_GOTO_STATION or #OT_GOTO_WAYPOINT.
	 */
	inline bool IsBaseStationOrder() const
	{
		return this->IsType(OT_IMPLICIT) || this->IsType(OT_GOTO_STATION) || this->IsType(OT_GOTO_WAYPOINT);
	}

	/**
	 * Gets the destination of this order.
	 * @pre IsType(OT_GOTO_WAYPOINT) || IsType(OT_GOTO_DEPOT) || IsType(OT_GOTO_STATION) || IsSlotCounterOrder() || IsType(OT_LABEL).
	 * @return the destination of the order.
	 */
	inline DestinationID GetDestination() const { return this->dest; }

	/**
	 * Sets the destination of this order.
	 * @param destination the new destination of the order.
	 * @pre IsType(OT_GOTO_WAYPOINT) || IsType(OT_GOTO_DEPOT) || IsType(OT_GOTO_STATION) || IsSlotCounterOrder() || IsType(OT_LABEL).
	 */
	inline void SetDestination(DestinationID destination) { this->dest = destination; }

	/**
	 * Is this order a refit order.
	 * @pre IsType(OT_GOTO_DEPOT) || IsType(OT_GOTO_STATION)
	 * @return true if a refit should happen.
	 */
	inline bool IsRefit() const { return this->refit_cargo < NUM_CARGO || this->refit_cargo == CARGO_AUTO_REFIT; }

	/**
	 * Is this order a auto-refit order.
	 * @pre IsType(OT_GOTO_DEPOT) || IsType(OT_GOTO_STATION)
	 * @return true if a auto-refit should happen.
	 */
	inline bool IsAutoRefit() const { return this->refit_cargo == CARGO_AUTO_REFIT; }

	/**
	 * Get the cargo to to refit to.
	 * @pre IsType(OT_GOTO_DEPOT) || IsType(OT_GOTO_STATION)
	 * @return the cargo type.
	 */
	inline CargoType GetRefitCargo() const { return this->refit_cargo; }

	void SetRefit(CargoType cargo);

	/**
	 * Does the couple order have a specific cargo type?
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @return true if a specific cargo type is set.
	 */
	inline bool HasCoupleCargoType() const { return this->refit_cargo < NUM_CARGO; }

	/**
	 * Get the cargo type to couple with.
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @return the cargo type.
	 */
	inline CargoType GetCoupleCargoType() const { return this->refit_cargo; }

	/**
	 * Set the cargo type to couple with.
	 * @pre IsType(OT_GOTO_COUPLE)
	 */
	inline void SetCoupleCargoType(CargoType cargo) { this->refit_cargo = cargo; }

	/**
	 * Does the couple order restrict coupling to a specific trace restrict slot?
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @return true if a specific slot is set.
	 */
	inline bool HasCoupleSlot() const { return this->GetCoupleSlot() != TraceRestrictSlotID::Invalid(); }

	/**
	 * Get the trace restrict slot the train must couple with.
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @return the slot, or #TraceRestrictSlotID::Invalid() if unrestricted.
	 */
	inline TraceRestrictSlotID GetCoupleSlot() const
	{
		if (this->extra == nullptr) return TraceRestrictSlotID::Invalid();
		return TraceRestrictSlotID((uint16_t)GB(this->extra->xdata, 0, 16));
	}

	/**
	 * Set the trace restrict slot the train must couple with.
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @param slot the slot, or #TraceRestrictSlotID::Invalid() for any slot.
	 */
	inline void SetCoupleSlot(TraceRestrictSlotID slot) { SB(this->GetXDataRef(), 0, 16, slot.base()); }

	/**
	 * Does the couple order restrict coupling to a specific trace restrict slot group?
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @return true if a specific slot group is set.
	 */
	inline bool HasCoupleSlotGroup() const { return this->GetCoupleSlotGroup() != TraceRestrictSlotGroupID::Invalid(); }

	/**
	 * Get the trace restrict slot group the train must couple with.
	 * Stored as group ID + 1 with 0 meaning "any": the field is 0 when never set, and 0 is also a
	 * valid (the first) slot group ID, so a raw-ID convention would make every unset order demand
	 * slot group 0.
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @return the slot group, or #TraceRestrictSlotGroupID::Invalid() if unrestricted.
	 */
	inline TraceRestrictSlotGroupID GetCoupleSlotGroup() const
	{
		uint16_t raw = (this->extra != nullptr) ? (uint16_t)GB(this->extra->xdata, 16, 16) : 0;
		if (raw == 0) return TraceRestrictSlotGroupID::Invalid();
		return TraceRestrictSlotGroupID((uint16_t)(raw - 1));
	}

	/**
	 * Set the trace restrict slot group the train must couple with.
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @param group the slot group, or #TraceRestrictSlotGroupID::Invalid() for any slot group.
	 */
	inline void SetCoupleSlotGroup(TraceRestrictSlotGroupID group) { SB(this->GetXDataRef(), 16, 16, group == TraceRestrictSlotGroupID::Invalid() ? 0 : group.base() + 1); }

	/**
	 * Does the couple order restrict coupling to a specific vehicle group?
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @return true if a specific vehicle group is set.
	 */
	inline bool HasCoupleGroup() const { return this->GetXData2High() != 0; }

	/**
	 * Get the vehicle group the train to couple with must belong to.
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @return the group, or #GroupID::Invalid() if unrestricted.
	 */
	inline GroupID GetCoupleGroup() const
	{
		if (!this->HasCoupleGroup()) return GroupID::Invalid();
		return GroupID{(uint16_t)(this->GetXData2High() - 1)};
	}

	/**
	 * Set the vehicle group the train to couple with must belong to.
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @param group the group, or #GroupID::Invalid() for any group.
	 */
	inline void SetCoupleGroup(GroupID group) { this->SetXData2High(group == GroupID::Invalid() ? 0 : group.base() + 1); }

	/**
	 * Does the couple order restrict coupling to a specific station?
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @return true if a specific station is set.
	 */
	inline bool HasCoupleStation() const { return this->GetXData2Low() != 0; }

	/**
	 * Get the station the train must couple at.
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @return the station, or #StationID::Invalid() if unrestricted.
	 */
	inline StationID GetCoupleStation() const
	{
		if (!this->HasCoupleStation()) return StationID::Invalid();
		return StationID{(uint16_t)(this->GetXData2Low() - 1)};
	}

	/**
	 * Set the station the train must couple at.
	 * @pre IsType(OT_GOTO_COUPLE)
	 * @param station the station, or #StationID::Invalid() for any station.
	 */
	inline void SetCoupleStation(StationID station) { this->SetXData2Low(station == StationID::Invalid() ? 0 : station.base() + 1); }
	/** Optional station or waypoint where an approaching train checks for a matching partner before continuing its schedule. */
	inline bool HasCoupleCheckPoint() const { return this->IsType(OT_GOTO_COUPLE) && HasBit(this->GetXFlags(), 6); }
	inline StationID GetCoupleCheckPoint() const { return this->HasCoupleCheckPoint() ? this->GetDestination().ToStationID() : StationID::Invalid(); }
	inline void SetCoupleCheckPoint(StationID station) { AssignBit(this->GetXFlagsRef(), 6, station != StationID::Invalid()); this->SetDestination(station); }

	/**
	 * Update the jump_counter of this order.
	 * @param percent the jump chance in %.
	 * @param dry_run whether this is a dry-run, so do not execute side-effects
	 * @return whether to jump or not.
	 * @pre IsType(OT_CONDITIONAL) && this->GetConditionVariable() == OrderConditionVariable::Percent.
	 */
	bool UpdateJumpCounter(uint8_t percent, bool dry_run);

	/**
	 * Is this order a OrderLoadType::FullLoad or OrderLoadType::FullLoadAny?
	 * @return true iff the order is a full load or full load any order.
	 */
	inline bool IsFullLoadOrder() const
	{
		return IsFullLoadOrderLoadType(this->GetLoadType());
	}

	/**
	 * How must the consist be loaded?
	 * @return The way to load the vehicle.
	 */
	inline OrderLoadType GetLoadType() const
	{
		if (this->HasExternalCargoPolicy()) return static_cast<OrderLoadType>(GB(this->extra ? this->extra->external_cargo_flags : 0, 4, 3));
		return static_cast<OrderLoadType>(GB(this->flags, 4, 3));
	}

	/**
	 * How must the consist be loaded for this type of cargo?
	 * @pre GetLoadType() == OrderLoadType::CargoTypeLoad
	 * @param cargo_id The cargo type index.
	 * @return The load type for this cargo.
	 */
	inline OrderLoadType GetCargoLoadTypeRaw(CargoType cargo_id) const
	{
		assert(cargo_id < NUM_CARGO);
		if (!this->extra) return OrderLoadType::LoadIfPossible;
		return static_cast<OrderLoadType>(GB(this->extra->cargo_type_flags[cargo_id], 4, 4));
	}

	/**
	 * How must the consist be loaded for this type of cargo?
	 * @param cargo_id The cargo type index.
	 * @return The load type for this cargo.
	 */
	inline OrderLoadType GetCargoLoadType(CargoType cargo_id) const
	{
		assert(cargo_id < NUM_CARGO);
		OrderLoadType olf = this->GetLoadType();
		if (olf == OrderLoadType::CargoTypeLoad) olf = this->GetCargoLoadTypeRaw(cargo_id);
		return olf;
	}

	/**
	 * How must the consist be unloaded?
	 * @return The way to unload the vehicle.
	 */
	inline OrderUnloadType GetUnloadType() const
	{
		if (this->HasExternalCargoPolicy()) return static_cast<OrderUnloadType>(GB(this->extra ? this->extra->external_cargo_flags : 0, 0, 3));
		return static_cast<OrderUnloadType>(GB(this->flags, 0, 3));
	}

	/**
	 * How must the consist be unloaded for this type of cargo?
	 * @pre GetUnloadType() == OrderUnloadType::CargoTypeUnload
	 * @param cargo_id The cargo type index.
	 * @return The unload type for this cargo.
	 */
	inline OrderUnloadType GetCargoUnloadTypeRaw(CargoType cargo_id) const
	{
		assert(cargo_id < NUM_CARGO);
		if (!this->extra) return OrderUnloadType::UnloadIfPossible;
		return static_cast<OrderUnloadType>(GB(this->extra->cargo_type_flags[cargo_id], 0, 4));
	}

	/**
	 * How must the consist be unloaded for this type of cargo?
	 * @param cargo_id The cargo type index.
	 * @return The unload type for this cargo.
	 */
	inline OrderUnloadType GetCargoUnloadType(CargoType cargo_id) const
	{
		assert(cargo_id < NUM_CARGO);
		OrderUnloadType ouf = this->GetUnloadType();
		if (ouf == OrderUnloadType::CargoTypeUnload) ouf = this->GetCargoUnloadTypeRaw(cargo_id);
		return ouf;
	}

	template <typename F> CargoTypes FilterLoadUnloadTypeCargoMask(F filter_func, CargoTypes cargo_mask = ALL_CARGOTYPES)
	{
		if ((this->GetLoadType() == OrderLoadType::CargoTypeLoad) || (this->GetUnloadType() == OrderUnloadType::CargoTypeUnload)) {
			CargoTypes output_mask = cargo_mask;
			for (CargoType cargo : cargo_mask) {
				if (!filter_func(this, cargo)) output_mask.Reset(cargo);
			}
			return output_mask;
		} else {
			return filter_func(this, cargo_mask.FindFirstBit()) ? cargo_mask : CargoTypes{};
		}
	}

	/**
	 * At which stations must we stop?
	 * @return Which stations to stop at.
	 */
	inline OrderNonStopFlags GetNonStopType() const { return (OrderNonStopFlags)GB(this->type, 7, 2); }
	/**
	 * Where must we stop at the platform?
	 * @return Where at the platform to stop.
	 */
	inline OrderStopLocation GetStopLocation() const { return static_cast<OrderStopLocation>(GB(this->type, 5, 2)); }
	/**
	 * What caused us going to the depot?
	 * @return The reason to go to the depot.
	 */
	inline OrderDepotTypeFlags GetDepotOrderType() const { return static_cast<OrderDepotTypeFlags>(GB(this->flags, 0, 3)); }
	/**
	 * What are we going to do when in the depot.
	 * @return What to do in the depot.
	 */
	inline OrderDepotActionFlags GetDepotActionType() const { return (OrderDepotActionFlags)GB(this->flags, 3, 4); }
	/** Extra depot flags. */
	inline OrderDepotExtraFlags GetDepotExtraFlags() const { return static_cast<OrderDepotExtraFlags>(GB(this->flags, 8, 8)); }
	bool HasExternalFlightPolicy() const { return this->extra != nullptr && HasBit(this->extra->external_cargo_flags, 7); }
	bool IsExternalFlightOrder() const { return this->IsType(OT_GOTO_STATION) && this->HasExternalFlightPolicy(); }
	bool HasExternalFlightReturnAirportField() const { return this->IsExternalFlightOrder() || (this->IsType(OT_WAITING) && this->HasExternalFlightPolicy()); }
	void MakeExternalFlight(StationID station = StationID::Invalid()) { this->MakeGoToStation(station); this->SetStopLocation(OrderStopLocation::FarEnd); this->SetExternalReturnAirport(StationID::Invalid()); SetBit(this->extra->external_cargo_flags, 7); }
	void SetExternalReturnAirport(StationID airport) { this->SetExternalReturnDepot(DepotID{airport.base()}); }
	StationID GetExternalReturnAirport() const
	{
		const StationID airport{this->GetExternalReturnDepot().base()};
		/* Older flight orders inherited the couple-slot sentinel (xdata 0xFFFF).
		 * It is outside the station pool and means the original departure airport. */
		return airport < StationID::End() ? airport : StationID::Invalid();
	}
	bool HasExternalCargoPolicy() const { return this->IsExternalFlightOrder() || (this->IsType(OT_WAITING) && this->HasExternalFlightPolicy()) || ((this->IsType(OT_GOTO_DEPOT) || this->IsType(OT_WAITING)) && this->GetDepotExtraFlags().Test(OrderDepotExtraFlag::ExternalTrip)); }
	bool IsExternalTripOrder() const { return this->IsExternalFlightOrder() || (this->IsType(OT_GOTO_DEPOT) && this->GetDepotExtraFlags().Test(OrderDepotExtraFlag::ExternalTrip)); }
	/** What waypoint flags? */
	inline OrderWaypointFlags GetWaypointFlags() const { return static_cast<OrderWaypointFlags>(GB(this->flags, 0, 3)); }

	/**
	 * What variable do we have to compare?
	 * @return The variable of the comparison.
	 */
	inline OrderConditionVariable GetConditionVariable() const { return static_cast<OrderConditionVariable>(GB(this->dest.value, 11, 5)); }

	/**
	 * What is the comparator to use?
	 * @return The comparator for the comparison.
	 */
	inline OrderConditionComparator GetConditionComparator() const { return static_cast<OrderConditionComparator>(GB(this->type, 9, 3)); }

	/**
	 * Get the order to skip to.
	 * @return The sub-order to skip to.
	 */
	inline VehicleOrderID GetConditionSkipToOrder() const { return this->flags; }

	/**
	 * Get the value to base the skip on.
	 * @return The value to compare the variable against.
	 */
	inline uint16_t GetConditionValue() const { return GB(this->dest.value, 0, 11); }
	/** Are we going to decouple? */
	inline OrderDecoupleFlags GetDecouple() const { return (OrderDecoupleFlags)GB(this->decouple_flags, 0, 1); }
	/** How many wagons are we keeping */
	inline uint8_t GetNumDecouple() const { return GB(this->decouple_flags, 1, 7); }
	/** What kind of train are we looking for */
	inline OrderCoupleFlags GetCoupleLoad() const { return (OrderCoupleFlags)GB(this->flags, 0, 3); }
	/** Does the consist take over the waiting consist's schedule at coupling? */
	inline bool GetCoupleUseWaitingSchedule() const { return HasBit(this->flags, 3); }
	/** Set whether the consist takes over the waiting consist's schedule at coupling. */
	inline void SetCoupleUseWaitingSchedule(bool on) { SB(this->flags, 3, 1, on ? 1 : 0); }
	/** Reject partners whose maximum speed is higher than the approaching train. */
	inline bool GetCoupleRejectSlower() const { return HasBit(this->flags, 4); }
	inline void SetCoupleRejectSlower(bool on) { SB(this->flags, 4, 1, on ? 1 : 0); }
	/** Reject partners whose maximum speed is lower than the approaching train. */
	inline bool GetCoupleRejectFaster() const { return HasBit(this->flags, 5); }
	inline void SetCoupleRejectFaster(bool on) { SB(this->flags, 5, 1, on ? 1 : 0); }
	/** Optional speed criteria: 0 disables the row, 1..6 map to numeric OrderConditionComparator values + 1. */
	inline uint8_t GetCoupleSpeedComparator(uint row) const { assert(row < 2); return row == 0 ? this->couple_speed_comparator1 : this->couple_speed_comparator2; }
	inline void SetCoupleSpeedComparator(uint row, uint8_t value) { assert(row < 2 && value <= 6); (row == 0 ? this->couple_speed_comparator1 : this->couple_speed_comparator2) = value; }
	inline uint16_t GetCoupleSpeedValue(uint row) const { assert(row < 2); return row == 0 ? this->couple_speed_value1 : this->couple_speed_value2; }
	inline void SetCoupleSpeedValue(uint row, uint16_t value) { assert(row < 2); (row == 0 ? this->couple_speed_value1 : this->couple_speed_value2) = value; }
	inline uint8_t GetCoupleSpeedUnit(uint row) const { assert(row < 2); return row == 0 ? this->couple_speed_unit1 : this->couple_speed_unit2; }
	inline void SetCoupleSpeedUnit(uint row, uint8_t value) { assert(row < 2 && value < 6); (row == 0 ? this->couple_speed_unit1 : this->couple_speed_unit2) = value; }
	/** Source of the minimum (row 0) or maximum (row 1) waiting-train speed. */
	inline CoupleSpeedBoundMode GetCoupleSpeedBoundMode(uint row) const
	{
		if (this->GetCoupleSpeedComparator(row) != 0) return CoupleSpeedBoundMode::Manual;
		return (row == 0 ? this->GetCoupleRejectFaster() : this->GetCoupleRejectSlower()) ? CoupleSpeedBoundMode::OwnMax : CoupleSpeedBoundMode::Disabled;
	}
	/** Update both representations together; keep saved manual values and units. */
	inline void SetCoupleSpeedBoundMode(uint row, CoupleSpeedBoundMode mode)
	{
		assert(row < 2);
		this->SetCoupleSpeedComparator(row, mode == CoupleSpeedBoundMode::Manual ? to_underlying(row == 0 ? OrderConditionComparator::MoreThanOrEqual : OrderConditionComparator::LessThanOrEqual) + 1 : 0);
		if (row == 0) this->SetCoupleRejectFaster(mode == CoupleSpeedBoundMode::OwnMax);
		else this->SetCoupleRejectSlower(mode == CoupleSpeedBoundMode::OwnMax);
	}
	/** How many wagons are we taking */
	inline uint8_t GetNumCouple() const { return GB(this->decouple_flags, 1, 7); }
	/** What orders should first part get */
	inline OrderDecoupleOrdersFlags GetDecoupleFirstOrdersType() const
	{
		auto type = (OrderDecoupleOrdersFlags)GB(this->flags, 0, 3);
		/* Clamp legacy (ODOF_INHERIT_ORDERS == 2) and out-of-range values. */
		if (type == (OrderDecoupleOrdersFlags)2 || type >= ODOF_END) return ODOF_KEEP_ORDERS;
		return type;
	}
	/** What orders should second part get */
	inline OrderDecoupleOrdersFlags GetDecoupleSecondOrdersType() const
	{
		auto type = (OrderDecoupleOrdersFlags)GB(this->flags, 4, 3);
		if (type == (OrderDecoupleOrdersFlags)2 || type >= ODOF_END) return ODOF_KEEP_ORDERS;
		return type;
	}
	/** Get counter for the 'jump xx% of times' option */
	inline int8_t GetJumpCounter() const { return GB(this->GetXData(), 0, 8); }
	/** Get counter operation */
	inline uint8_t GetCounterOperation() const { return GB(this->flags, 0, 8); }
	/** Get condition station ID */
	inline StationID GetConditionStationID() const { return (StationID)(this->GetXData2Low() - 1); }
	/** Has condition via station ID */
	inline bool HasConditionViaStation() const { return this->GetXDataHigh() != 0; }
	/** Get condition via station ID */
	inline StationID GetConditionViaStationID() const { return (StationID)(this->GetXDataHigh() - 2); }
	/** Get condition dispatch scheduled ID */
	inline uint16_t GetConditionDispatchScheduleID() const { return this->GetXDataLow(); }

	/**
	 * Set how the consist must be loaded.
	 * @param load_type The new load type, i.e. whether to load.
	 */
	inline void SetLoadType(OrderLoadType load_type)
	{
		if (this->HasExternalCargoPolicy()) { this->CheckExtraInfoAlloced(); SB(this->extra->external_cargo_flags, 4, 3, to_underlying(load_type)); return; }
		SB(this->flags, 4, 3, to_underlying(load_type));
	}

	/**
	 * Set how the consist must be loaded for this type of cargo.
	 * @pre GetLoadType() == OrderLoadType::CargoTypeLoad
	 * @param load_type The load type.
	 * @param cargo_id The cargo type index.
	 */
	inline void SetLoadType(OrderLoadType load_type, CargoType cargo_id)
	{
		assert(cargo_id < NUM_CARGO);
		this->CheckExtraInfoAlloced();
		SB(this->extra->cargo_type_flags[cargo_id], 4, 4, to_underlying(load_type));
	}

	/**
	 * Set how the consist must be unloaded.
	 * @param unload_type The new unload type, i.e. whether to unload.
	 */
	inline void SetUnloadType(OrderUnloadType unload_type)
	{
		if (this->HasExternalCargoPolicy()) { this->CheckExtraInfoAlloced(); SB(this->extra->external_cargo_flags, 0, 3, to_underlying(unload_type)); return; }
		SB(this->flags, 0, 3, to_underlying(unload_type));
	}

	/**
	 * Set how the consist must be unloaded for this type of cargo.
	 * @pre GetUnloadType() == OrderUnloadType::CargoTypeUnload
	 * @param unload_type The unload type.
	 * @param cargo_id The cargo type index.
	 */
	inline void SetUnloadType(OrderUnloadType unload_type, CargoType cargo_id)
	{
		assert(cargo_id < NUM_CARGO);
		this->CheckExtraInfoAlloced();
		SB(this->extra->cargo_type_flags[cargo_id], 0, 4, to_underlying(unload_type));
	}

	/**
	 * Set whether we must stop at stations or not.
	 * @param non_stop_type The new non stop type, i.e. where to stop.
	 */
	inline void SetNonStopType(OrderNonStopFlags non_stop_type) { SB(this->type, 7, 2, non_stop_type); }
	/**
	 * Set where we must stop at the platform.
	 * @param stop_location The location to stop at.
	 */
	inline void SetStopLocation(OrderStopLocation stop_location) { SB(this->type, 5, 2, to_underlying(stop_location)); }
	/**
	 * Set the cause to go to the depot.
	 * @param depot_order_type The reason to go to the depot.
	 */
	inline void SetDepotOrderType(OrderDepotTypeFlags depot_order_type) { SB(this->flags, 0, 3, depot_order_type.base()); }
	/**
	 * Set what we are going to do in the depot.
	 * @param depot_service_type What to do in the depot.
	 */
	inline void SetDepotActionType(OrderDepotActionFlags depot_service_type) { SB(this->flags, 3, 4, depot_service_type); }
	/** Set what we are going to do in the depot. */
	inline void SetDepotExtraFlags(OrderDepotExtraFlags depot_extra_flags) { SB(this->flags, 8, 8, depot_extra_flags.base()); }
	/** Set waypoint flags. */
	inline void SetWaypointFlags(OrderWaypointFlags waypoint_flags) { SB(this->flags, 0, 3, waypoint_flags.base()); }

	/**
	 * Set variable we have to compare.
	 * @param condition_variable The new variable to compare on.
	 */
	inline void SetConditionVariable(OrderConditionVariable condition_variable) { SB(this->dest.value, 11, 5, to_underlying(condition_variable)); }

	/**
	 * Set the comparator to use.
	 * @param condition_comparator The new comparator to compare with.
	 */
	inline void SetConditionComparator(OrderConditionComparator condition_comparator) { SB(this->type, 9, 3, to_underlying(condition_comparator)); }

	/**
	 * Get the order to skip to.
	 * @param order_id The new order to skip to.
	 */
	inline void SetConditionSkipToOrder(VehicleOrderID order_id) { this->flags = order_id; }

	/**
	 * Set the value to base the skip on.
	 * @param value The new value to compare against.
	 */
	inline void SetConditionValue(uint16_t value) { SB(this->dest.value, 0, 11, value); }
	/** Set whether we must decouple or not */
	inline void SetDecouple(uint8_t value) { SB(this->decouple_flags, 0, 1, value); }
	/** Set how many units to keep */
	inline void SetNumDecouple(uint8_t value) { SB(this->decouple_flags, 1, 7, value); }
	/** Set for how full train we should look for */
	inline void SetCoupleLoad(OrderCoupleFlags load_type) { SB(this->flags, 0, 3, to_underlying(load_type)); }
	/** Set how many units to take */
	inline void SetNumCouple(uint8_t value) { SB(this->decouple_flags, 1, 7, value); }
	/** A wait-for-couple order can travel to a station before it starts holding. The flag keeps old saves' unused destination field inert. */
	inline bool HasWaitCoupleStation() const { return this->IsType(OT_WAIT_COUPLE) && HasBit(this->GetXFlags(), 6); }
	inline StationID GetWaitCoupleStation() const { return this->HasWaitCoupleStation() ? this->GetDestination().ToStationID() : StationID::Invalid(); }
	inline void SetWaitCoupleStation(StationID station) { AssignBit(this->GetXFlagsRef(), 6, station != StationID::Invalid()); this->SetDestination(station); }
	/** Waiting-order traction filter: 0 any, 1 steam, 2 diesel, 3 electric. */
	inline uint8_t GetWaitCoupleTraction() const { return GB(this->GetXData2(), 30, 2); }
	inline void SetWaitCoupleTraction(uint8_t traction) { SB(this->GetXData2Ref(), 30, 2, traction); }
	inline bool RequiresSplitPartner() const { return this->IsType(OT_WAIT_COUPLE) && this->extra && this->extra->wait_couple_split_partner; }
	inline void SetRequiresSplitPartner(bool value)
	{
		if (!this->extra && !value) return;
		this->CheckExtraInfoAlloced();
		this->extra->wait_couple_split_partner = value;
	}
	/** Optional acquire-before-wait/return-after-couple slot. The flag keeps old unused data inert. */
	inline TraceRestrictSlotID GetWaitCoupleSlot() const { return this->IsType(OT_WAIT_COUPLE) && HasBit(this->GetXFlags(), 7) ? TraceRestrictSlotID{this->GetXData2Low()} : TraceRestrictSlotID::Invalid(); }
	inline void SetWaitCoupleSlot(TraceRestrictSlotID slot) { AssignBit(this->GetXFlagsRef(), 7, slot != TraceRestrictSlotID::Invalid()); this->SetXData2Low(slot.base()); }
	/** Zero allows any company; otherwise the stored value is the company ID plus one. */
	inline uint8_t GetWaitCoupleCompany() const { return GB(this->GetXData2(), 16, 8); }
	inline void SetWaitCoupleCompany(uint8_t company) { SB(this->GetXData2Ref(), 16, 8, company); this->GetXDataRef() = 0; }
	/** Bitmask for multi-company restrictions; old single-company orders need no migration. Zero means unrestricted. */
	inline uint16_t GetWaitCoupleCompanyMask() const
	{
		if (HasBit(this->GetXData(), 31)) return GB(this->GetXData(), 0, 15);
		const uint8_t legacy = this->GetWaitCoupleCompany();
		return legacy == 0 ? 0 : legacy <= MAX_COMPANIES ? (1U << (legacy - 1)) : 0;
	}
	inline void SetWaitCoupleCompanyMask(uint16_t mask) { this->SetWaitCoupleCompany(0); this->GetXDataRef() = (1U << 31) | (mask & 0x7FFF); }

	/** Does the wait-for-couple order require the approaching train to hold a specific trace restrict slot? */
	inline bool HasWaitCouplePartnerSlot() const { return this->extra != nullptr && this->extra->wait_couple_slot != 0; }

	/**
	 * Get the trace restrict slot the approaching train must hold.
	 * @return the slot, or #TraceRestrictSlotID::Invalid() if unrestricted.
	 */
	inline TraceRestrictSlotID GetWaitCouplePartnerSlot() const
	{
		if (!this->HasWaitCouplePartnerSlot()) return TraceRestrictSlotID::Invalid();
		return TraceRestrictSlotID{static_cast<uint16_t>(this->extra->wait_couple_slot - 1)};
	}

	/**
	 * Require the approaching train to hold a trace restrict slot.
	 * @param slot the slot, or #TraceRestrictSlotID::Invalid() for any slot.
	 */
	inline void SetWaitCouplePartnerSlot(TraceRestrictSlotID slot)
	{
		if (slot == TraceRestrictSlotID::Invalid() && !this->extra) return;
		this->CheckExtraInfoAlloced();
		this->extra->wait_couple_slot = slot == TraceRestrictSlotID::Invalid() ? 0 : slot.base() + 1;
	}

	/** Does the wait-for-couple order require the approaching train to hold a slot of a specific slot group? */
	inline bool HasWaitCouplePartnerSlotGroup() const { return this->extra != nullptr && this->extra->wait_couple_slot_group != 0; }

	/**
	 * Get the trace restrict slot group the approaching train must hold a slot of.
	 * @return the slot group, or #TraceRestrictSlotGroupID::Invalid() if unrestricted.
	 */
	inline TraceRestrictSlotGroupID GetWaitCouplePartnerSlotGroup() const
	{
		if (!this->HasWaitCouplePartnerSlotGroup()) return TraceRestrictSlotGroupID::Invalid();
		return TraceRestrictSlotGroupID{static_cast<uint16_t>(this->extra->wait_couple_slot_group - 1)};
	}

	/**
	 * Require the approaching train to hold a slot of a trace restrict slot group.
	 * @param group the slot group, or #TraceRestrictSlotGroupID::Invalid() for any slot group.
	 */
	inline void SetWaitCouplePartnerSlotGroup(TraceRestrictSlotGroupID group)
	{
		if (group == TraceRestrictSlotGroupID::Invalid() && !this->extra) return;
		this->CheckExtraInfoAlloced();
		this->extra->wait_couple_slot_group = group == TraceRestrictSlotGroupID::Invalid() ? 0 : group.base() + 1;
	}

	WaitCouplePowerMode GetWaitCouplePowerMode() const { return this->extra ? this->extra->wait_couple_power_mode : WaitCouplePowerMode::Any; }
	uint16_t GetWaitCouplePowerValue() const { return this->extra ? this->extra->wait_couple_power_hp : 0; }
	void SetWaitCouplePowerMode(WaitCouplePowerMode mode)
	{
		if (!this->extra && mode == WaitCouplePowerMode::Any) return;
		this->CheckExtraInfoAlloced();
		this->extra->wait_couple_power_mode = mode;
	}
	void SetWaitCouplePowerValue(uint16_t hp)
	{
		if (!this->extra && hp == 0) return;
		this->CheckExtraInfoAlloced();
		this->extra->wait_couple_power_hp = hp;
	}
	bool MatchesWaitCouplePower(uint32_t hp) const
	{
		switch (this->GetWaitCouplePowerMode()) {
			case WaitCouplePowerMode::Any: return true;
			case WaitCouplePowerMode::Greater: return hp > this->GetWaitCouplePowerValue();
			case WaitCouplePowerMode::Less: return hp < this->GetWaitCouplePowerValue();
			case WaitCouplePowerMode::Equal: return hp == this->GetWaitCouplePowerValue();
			default: return false;
		}
	}

	/** Does the wait-for-couple order require the approaching train to belong to a specific vehicle group? */
	inline bool HasWaitCouplePartnerGroup() const { return this->extra != nullptr && this->extra->wait_couple_group != 0; }

	/**
	 * Get the vehicle group the approaching train must belong to.
	 * @return the group, or #GroupID::Invalid() if unrestricted.
	 */
	inline GroupID GetWaitCouplePartnerGroup() const
	{
		if (!this->HasWaitCouplePartnerGroup()) return GroupID::Invalid();
		return GroupID{static_cast<uint16_t>(this->extra->wait_couple_group - 1)};
	}

	/**
	 * Require the approaching train to belong to a vehicle group.
	 * @param group the group, or #GroupID::Invalid() for any group.
	 */
	inline void SetWaitCouplePartnerGroup(GroupID group)
	{
		if (group == GroupID::Invalid() && !this->extra) return;
		this->CheckExtraInfoAlloced();
		this->extra->wait_couple_group = group == GroupID::Invalid() ? 0 : group.base() + 1;
	}
	/** Set what orders first part should get */
	inline void SetDecoupleFirstOrdersType(OrderDecoupleOrdersFlags orders_type) { SB(this->flags, 0, 3, to_underlying(orders_type)); }
	/** Set what orders second part should get */
	inline void SetDecoupleSecondOrdersType(OrderDecoupleOrdersFlags orders_type) { SB(this->flags, 4, 3, to_underlying(orders_type)); }
	/* The same-direction-exit bits live in xdata (bits 16/17) and not in flags,
	 * because only the low 8 bits of flags are persisted in savegames. */
	/** May the first part leave the decouple station in the same direction as the other part (OT_DECOUPLE only)? */
	inline bool GetDecoupleFirstSameDirExit() const { return HasBit(this->GetXData(), 16); }
	/** Set whether the first part may leave the decouple station in the same direction as the other part. */
	inline void SetDecoupleFirstSameDirExit(bool on) { SB(this->GetXDataRef(), 16, 1, on ? 1 : 0); }
	/** May the second part leave the decouple station in the same direction as the other part (OT_DECOUPLE only)? */
	inline bool GetDecoupleSecondSameDirExit() const { return HasBit(this->GetXData(), 17); }
	/** Set whether the second part may leave the decouple station in the same direction as the other part. */
	inline void SetDecoupleSecondSameDirExit(bool on) { SB(this->GetXDataRef(), 17, 1, on ? 1 : 0); }
	/** Opt in to keeping inherited lateness on schedule change (OT_DECOUPLE only); default is reset. */
	inline bool GetDecoupleKeepLateness(bool first) const { return HasBit(this->GetXData(), first ? 18 : 19); }
	inline void SetDecoupleKeepLateness(bool first, bool on) { SB(this->GetXDataRef(), first ? 18 : 19, 1, on ? 1 : 0); }
	/** Get the schedule the first part adopts after decoupling (ODOF_EXECUTE_SCHEDULE and ODOF_LOAD_AND_SCHEDULE only). */
	inline OrderListID GetDecoupleFirstScheduleID() const { return OrderListID{(uint16_t)this->GetXData()}; }
	/** Set the schedule the first part adopts after decoupling. */
	inline void SetDecoupleFirstScheduleID(OrderListID id) { SB(this->GetXDataRef(), 0, 16, id.base()); }
	/** Get the schedule the second part adopts after decoupling (ODOF_EXECUTE_SCHEDULE and ODOF_LOAD_AND_SCHEDULE only). */
	inline OrderListID GetDecoupleSecondScheduleID() const { return OrderListID{(uint16_t)this->GetXData2Low()}; }
	/** Set the schedule the second part adopts after decoupling. */
	inline void SetDecoupleSecondScheduleID(OrderListID id) { this->SetXData2Low(id.base()); }
	/** Set counter for the 'jump xx% of times' option */
	inline void SetJumpCounter(int8_t jump_counter) { SB(this->GetXDataRef(), 0, 8, jump_counter); }
	/** Set counter operation */
	inline void SetCounterOperation(uint8_t op) { SB(this->flags, 0, 8, op); }
	/** Set condition station ID */
	inline void SetConditionStationID(StationID st) { this->SetXData2Low(st + 1); }
	/** Set condition via station ID */
	inline void SetConditionViaStationID(StationID st) { this->SetXDataHigh(st + 2); }
	bool ClearConditionalStationReferences(StationID station);
	/** Clear condition via station ID */
	inline void ClearConditionViaStation() { this->SetXDataHigh(0); }
	/** Set condition dispatch scheduled ID */
	inline void SetConditionDispatchScheduleID(uint16_t slot) { this->SetXDataLow(slot); }

	/* As conditional orders write their "skip to" order all over the flags, we cannot check the
	 * flags to find out if timetabling is enabled. However, as conditional orders are never
	 * autofilled we can be sure that any non-zero values for their wait_time and travel_time are
	 * explicitly set (but travel_time is actually unused for conditionals). */

	inline bool IsSlotCounterOrder() const { return this->IsType(OT_COUNTER) || this->IsType(OT_SLOT) || this->IsType(OT_SLOT_GROUP); }
	inline bool IsExecuteScheduleOrder() const { return this->IsType(OT_EXECUTE_SCHEDULE); }

	/** Does this order not have any associated travel or wait times */
	inline bool HasNoTimetableTimes() const { return this->IsSlotCounterOrder() || this->IsType(OT_LABEL) || this->IsExecuteScheduleOrder() || this->IsType(OT_DECOUPLE) || this->IsType(OT_WAIT_COUPLE); }

	/**
	 * Does this order have an explicit wait time set?
	 * @return \c true iff the wait time has been set.
	 */
	inline bool IsWaitTimetabled() const
	{
		if (this->HasNoTimetableTimes()) return true;
		return (this->IsType(OT_CONDITIONAL) || this->IsType(OT_GOTO_DEPOT)) ? HasBit(this->GetXFlags(), 0) : HasBit(this->flags, 3);
	}

	/**
	 * Does this order have an explicit travel time set?
	 * @return \c true iff the travel time has been set.
	 */
	inline bool IsTravelTimetabled() const
	{
		if (this->HasNoTimetableTimes()) return true;
		return this->IsType(OT_CONDITIONAL) ? this->travel_time > 0 : HasBit(this->flags, 7);
	}

	/**
	 * Get the time in ticks a vehicle should wait at the destination or 0 if it's not timetabled.
	 * @return The wait time when explicitly timetabled, otherwise \c 0.
	 */
	inline TimetableTicks GetTimetabledWait() const { return this->IsWaitTimetabled() ? this->wait_time : 0; }
	/**
	 * Get the time in ticks a vehicle should take to reach the destination or 0 if it's not timetabled.
	 * @return The travel time when explicitly timetabled, otherwise \c 0.
	 */
	inline TimetableTicks GetTimetabledTravel() const { return this->IsTravelTimetabled() ? this->travel_time : 0; }
	/**
	 * Get the time in ticks a vehicle will probably wait at the destination (timetabled or not).
	 * @return The raw wait time.
	 */
	inline TimetableTicks GetWaitTime() const { return this->wait_time; }
	/**
	 * Get the time in ticks a vehicle will probably take to reach the destination (timetabled or not).
	 * @return The raw travel time.
	 */
	inline uint32_t GetBusHeadway() const { return this->extra ? this->extra->bus_headway : 0; }
	void RecordBusDeparture(uint64_t tick);
	void RecordFareDistance(TileIndex from, TileIndex to, uint tiles);
	uint FareDistanceFrom(TileIndex from, TileIndex to) const { return this->extra && this->extra->fare_from == from && this->extra->fare_to == to ? this->extra->fare_tiles : 0; }

	inline TimetableTicks GetTravelTime() const { return this->travel_time; }

	/**
	 * Get the maximum speed in km-ish/h a vehicle is allowed to reach on the way to the
	 * destination.
	 * @return maximum speed.
	 */
	inline uint16_t GetMaxSpeed() const { return this->max_speed; }

	/**
	 * Set if the wait time is explicitly timetabled (unless the order is conditional).
	 * @param timetabled Whether the conditional order's wait time is explicitly timetabled.
	 */
	inline void SetWaitTimetabled(bool timetabled)
	{
		if (this->HasNoTimetableTimes()) return;
		/* Coupling orders have no wait time of their own; flags bit 3 stores the
		 * "use the waiting consist's schedule" option for them. */
		if (this->IsType(OT_GOTO_COUPLE)) return;
		if (this->IsType(OT_CONDITIONAL) || this->IsType(OT_GOTO_DEPOT)) {
			if (this->extra == nullptr && !timetabled) return;
			AssignBit(this->GetXFlagsRef(), 0, timetabled);
		} else {
			AssignBit(this->flags, 3, timetabled);
		}
	}

	/**
	 * Set if the travel time is explicitly timetabled (unless the order is conditional).
	 * @param timetabled Whether the conditional order's travel time is explicitly timetabled.
	 */
	inline void SetTravelTimetabled(bool timetabled)
	{
		if (!this->IsType(OT_CONDITIONAL) && !this->HasNoTimetableTimes()) AssignBit(this->flags, 7, timetabled);
	}

	/**
	 * Set the time in ticks to wait at the destination.
	 * @param time Time to set as wait time.
	 */
	inline void SetWaitTime(TimetableTicks time) { this->wait_time = time;  }

	/**
	 * Set the time in ticks to take for travelling to the destination.
	 * @param time Time to set as travel time.
	 */
	inline void SetTravelTime(TimetableTicks time) { this->travel_time = time; }

	/**
	 * Set the maximum speed in km-ish/h a vehicle is allowed to reach on the way to the
	 * destination.
	 * @param speed Speed to be set.
	 */
	inline void SetMaxSpeed(uint16_t speed) { this->max_speed = speed; }

	/** Does this order have a fixed wait time? */
	inline bool IsWaitFixed() const { return HasBit(this->GetXFlags(), 1); }

	/** Set if the wait time is fixed */
	inline void SetWaitFixed(bool fixed)
	{
		if (fixed != this->IsWaitFixed()) AssignBit(this->GetXFlagsRef(), 1, fixed);
	}

	/** Does this order have a fixed travel time? */
	inline bool IsTravelFixed() const { return HasBit(this->GetXFlags(), 4); }

	/** Set if the travel time is fixed */
	inline void SetTravelFixed(bool fixed)
	{
		if (!this->IsType(OT_CONDITIONAL) && fixed != IsTravelFixed()) AssignBit(this->GetXFlagsRef(), 4, fixed);
	}

	/** Get the leave type */
	inline OrderLeaveType GetLeaveType() const { return (OrderLeaveType)GB(this->GetXFlags(), 2, 2); }

	/** Set the leave type */
	inline void SetLeaveType(OrderLeaveType leave_type)
	{
		if (leave_type != this->GetLeaveType()) SB(this->GetXFlagsRef(), 2, 2, leave_type);
	}

	/** Get the road vehicle travel direction */
	inline DiagDirection GetRoadVehTravelDirection() const { return (DiagDirection)((GB(this->GetXFlags(), 5, 3) - 1) & 0xFF); }

	/** Set the road vehicle travel direction */
	inline void SetRoadVehTravelDirection(DiagDirection dir)
	{
		if (dir != this->GetRoadVehTravelDirection()) SB(this->GetXFlagsRef(), 5, 3, (to_underlying(dir) + 1) & 0x7);
	}

	/**
	 * Get the occupancy value
	 * @return occupancy
	 */
	inline uint8_t GetOccupancy() const { return this->occupancy; }

	/**
	 * Set the occupancy value
	 * @param occupancy The occupancy to set
	 */
	inline void SetOccupancy(uint8_t occupancy) { this->occupancy = occupancy; }

	bool UseOccupancyValueForAverage() const;

	bool ShouldStopAtStation(StationID last_station_visited, StationID station, bool waypoint) const;
	bool ShouldStopAtStation(const Vehicle *v, StationID station, bool waypoint) const;
	bool CanLeaveWithCargo(bool has_cargo, CargoType cargo) const;

	TileIndex GetLocation(const Vehicle *v, bool airport = false) const;
	TileIndex GetAuxiliaryLocation(bool secondary = false) const;

	/**
	 * Checks if travel_time and wait_time apply to this order and if they are timetabled.
	 * @return \c true iff the travel and wait time are timetabled whenever possible.
	 */
	inline bool IsCompletelyTimetabled() const
	{
		if (!this->IsTravelTimetabled() && !this->IsType(OT_CONDITIONAL)) return false;
		if (!this->IsWaitTimetabled() && this->IsType(OT_GOTO_STATION) &&
				!(this->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION)) {
			return false;
		}
		return true;
	}

	inline int GetDispatchScheduleIndex() const
	{
		return this->extra != nullptr ? (int)this->extra->dispatch_index - 1 : -1;
	}

	inline void SetDispatchScheduleIndex(int schedule_index)
	{
		if (schedule_index != this->GetDispatchScheduleIndex()) {
			this->CheckExtraInfoAlloced();
			this->extra->dispatch_index = (uint16_t)(schedule_index + 1);
		}
	}

	inline bool IsScheduledDispatchOrder(bool require_wait_timetabled) const
	{
		return this->extra != nullptr && this->extra->dispatch_index > 0 && (!require_wait_timetabled || this->IsWaitTimetabled());
	}

	/** Get order colour */
	inline Colours GetColour() const
	{
		uint8_t value = this->extra != nullptr ? this->extra->colour : 0;
		return (Colours)(value - 1);
	}

	/** Set order colour */
	inline void SetColour(Colours colour)
	{
		if (colour != this->GetColour()) {
			this->CheckExtraInfoAlloced();
			this->extra->colour = ((uint8_t)colour) + 1;
		}
	}

	inline OrderSlotSubType GetSlotSubType() const
	{
		return (OrderSlotSubType)GB(this->flags, 0, 8);
	}

	inline OrderSlotGroupSubType GetSlotGroupSubType() const
	{
		return (OrderSlotGroupSubType)GB(this->flags, 0, 8);
	}

	inline OrderLabelSubType GetLabelSubType() const
	{
		return (OrderLabelSubType)GB(this->flags, 0, 8);
	}

	inline void SetLabelSubType(OrderLabelSubType subtype)
	{
		SB(this->flags, 0, 8, subtype);
	}

	inline OrderLabelError GetLabelError() const
	{
		assert(this->GetLabelSubType() == OLST_ERROR);
		return (OrderLabelError)this->dest.base();
	}

	inline void SetLabelError(OrderLabelError err)
	{
		assert(this->GetLabelSubType() == OLST_ERROR);
		this->dest = DestinationID{to_underlying(err)};
	}

	const char *GetLabelText() const;
	void SetLabelText(std::string_view text);

	void AssignOrder(const Order &other);
	bool Equals(const Order &other) const;
	bool IsDerivedFrom(const Order &other) const;

	uint16_t MapOldOrder() const;
	void ConvertFromOldSavegame();
};

struct OrderPoolItem : OrderPool::PoolItem<&_order_pool> {
	Order order{};
	OrderPoolItem *next = nullptr; ///< Pointer to next order. If nullptr, end of list
	uint32_t next_ref = 0;

	/** Make sure the item isn't zeroed. */
	OrderPoolItem(OrderID index) : PoolItemBase(index) {}
	/** Make sure the right destructor is called as well! */
	~OrderPoolItem() {}
};

void InsertOrder(Vehicle *v, Order &&new_o, VehicleOrderID sel_ord);
void SetDecoupleWaitOrderList(Vehicle *v, OrderList *orders);
void DeleteOrder(Vehicle *v, VehicleOrderID sel_ord);

struct CargoMaskedStationIDVector {
	CargoTypes cargo_mask;
	StationIDVector station;

	CargoMaskedStationIDVector(CargoTypes cargo_mask)
			: cargo_mask(cargo_mask) {}

	CargoMaskedStationIDVector(CargoTypes cargo_mask, StationIDVector station)
			: cargo_mask(cargo_mask), station(station) {}
};

struct CargoStationIDVectorSet {
private:
	CargoMaskedStationIDVector first;
	std::vector<CargoMaskedStationIDVector> more;

public:
	CargoStationIDVectorSet()
			: first(ALL_CARGOTYPES) {}

	const StationIDVector& Get(CargoType cargo) const
	{
		if (first.cargo_mask.Test(cargo)) return first.station;
		for (size_t i = 0; i < more.size(); i++) {
			if (more[i].cargo_mask.Test(cargo)) return more[i].station;
		}
		NOT_REACHED();
	}

	void FillNextStoppingStation(const Vehicle *v, const OrderList *o, const Order *first = nullptr, uint hops = 0);
};

template <typename F> CargoTypes FilterCargoMask(F filter_func, CargoTypes cargo_mask = ALL_CARGOTYPES)
{
	CargoTypes output_mask = cargo_mask;
	for (CargoType cargo : cargo_mask) {
		if (!filter_func(cargo)) output_mask.Reset(cargo);
	}
	return output_mask;
}

template <typename T, typename F> T CargoMaskValueFilter(CargoTypes &cargo_mask, F filter_func)
{
	CargoType first_cargo_id = cargo_mask.FindFirstBit();
	T value = filter_func(first_cargo_id);
	CargoTypes other_cargo_mask = cargo_mask;
	other_cargo_mask.Reset(first_cargo_id);
	for (CargoType cargo : other_cargo_mask) {
		if (value != filter_func(cargo)) cargo_mask.Reset(cargo);
	}
	return value;
}

struct DispatchSlot {
	uint32_t offset = 0;
	uint16_t flags = 0;
	DispatchSlotRouteID route_id = 0;

	bool operator<(const DispatchSlot &other) const
	{
		return this->offset < other.offset;
	}

	/**
	 * Flag bit numbers for scheduled_dispatch_flags
	 */
	enum ScheduledDispatchSlotFlags {
		SDSF_REUSE_SLOT                           = 0,  ///< Allow this slot to be used more than once
		SDSF_FIRST_TAG                            = 8,  ///< First tag flag
		SDSF_LAST_TAG                             = 11, ///< Last tag flag
	};

	static constexpr uint16_t PERMITTED_FLAG_MASK = GetBitMaskSC<uint16_t>(SDSF_REUSE_SLOT, 1) |
			GetBitMaskFL<uint16_t>(SDSF_FIRST_TAG, SDSF_LAST_TAG);
};

struct DispatchSchedule {
	static constexpr uint DEPARTURE_TAG_COUNT = 4;

	struct PositionBackup {
		StateTicks scheduled_dispatch_start_tick;
		int32_t scheduled_dispatch_last_dispatch;
	};

	enum class SupplementaryNameType : uint16_t {
		DepartureTag = 0, ///< Departure slot tag
		RouteID      = 1, ///< Route ID
	};

	static inline uint32_t SupplementaryNameKey(SupplementaryNameType name_type, uint16_t id)
	{
		return (static_cast<uint32_t>(to_underlying(name_type)) << 16) | id;
	}

	static inline SupplementaryNameType TypeFromSupplementaryNameKey(uint32_t key)
	{
		return static_cast<SupplementaryNameType>(key >> 16);
	}

	static inline uint16_t IDFromSupplementaryNameKey(uint32_t key)
	{
		return static_cast<uint16_t>(key & 0xFFFF);
	}

private:
	friend NamedSaveLoadTable GetDispatchScheduleDescription();         ///< Saving and loading of dispatch schedules

	std::vector<DispatchSlot> scheduled_dispatch;                       ///< Scheduled dispatch slots
	StateTicks scheduled_dispatch_start_tick = StateTicks{-1};          ///< Scheduled dispatch start tick
	uint32_t scheduled_dispatch_duration = 0;                           ///< Scheduled dispatch duration
	int32_t scheduled_dispatch_last_dispatch = INVALID_SCHEDULED_DISPATCH_OFFSET; ///< Last vehicle dispatched offset
	int32_t scheduled_dispatch_max_delay = 0;                           ///< Maximum allowed delay
	uint8_t scheduled_dispatch_flags = 0;                               ///< Flags

	std::string name;                                                   ///< Name of dispatch schedule
	btree::btree_map<uint32_t, std::string> supplementary_names;        ///< Supplementary name strings

	/**
	 * Flag bit numbers for scheduled_dispatch_flags
	 */
	enum ScheduledDispatchFlags {
		SDF_REUSE_SLOTS                           = 0,  ///< Allow each dispatch slot to be used more than once
	};

public:
	/**
	 * Get the vector of all scheduled dispatch slot
	 * @return  first scheduled dispatch
	 */
	inline const std::vector<DispatchSlot> &GetScheduledDispatch() const { return this->scheduled_dispatch; }
	inline std::vector<DispatchSlot> &GetScheduledDispatchMutable() { return this->scheduled_dispatch; }

	void SetScheduledDispatch(std::vector<DispatchSlot> dispatch_list);
	void AddScheduledDispatch(uint32_t offset, uint16_t slot_flags, DispatchSlotRouteID route_id);
	void RemoveScheduledDispatch(uint32_t offset);
	void ResortDispatchOffsets();
	uint32_t AdjustScheduledDispatchOffset(uint32_t offset, int32_t adjust) const;
	void AdjustScheduledDispatch(int32_t adjust);
	void ClearScheduledDispatch() { this->scheduled_dispatch.clear(); }
	bool UpdateScheduledDispatchToDate(StateTicks now);
	void UpdateScheduledDispatch(const Vehicle *v);

	/**
	 * Set the scheduled dispatch duration, in scaled tick
	 * @param  duration  New duration
	 */
	inline void SetScheduledDispatchDuration(uint32_t duration) { this->scheduled_dispatch_duration = duration; }

	/**
	 * Get the scheduled dispatch duration, in scaled tick
	 * @return  scheduled dispatch duration
	 */
	inline uint32_t GetScheduledDispatchDuration() const { return this->scheduled_dispatch_duration; }

	/**
	 * Set the scheduled dispatch start
	 * @param  start_ticks New start ticks
	 */
	inline void SetScheduledDispatchStartTick(StateTicks start_tick)
	{
		this->scheduled_dispatch_start_tick = start_tick;
	}

	/**
	 * Get the scheduled dispatch start date, in absolute scaled tick
	 * @return  scheduled dispatch start date
	 */
	inline StateTicks GetScheduledDispatchStartTick() const { return this->scheduled_dispatch_start_tick; }

	/**
	 * Whether the scheduled dispatch setting is valid
	 * @return  scheduled dispatch start date fraction
	 */
	inline bool IsScheduledDispatchValid() const { return this->scheduled_dispatch_duration > 0; }

	/**
	 * Set the scheduled dispatch last dispatch offset, in scaled tick
	 * @param  duration  New last dispatch offset
	 */
	inline void SetScheduledDispatchLastDispatch(int32_t offset) { this->scheduled_dispatch_last_dispatch = offset; }

	/**
	 * Get the scheduled dispatch last dispatch offset, in scaled tick
	 * @return  scheduled dispatch last dispatch
	 */
	inline int32_t GetScheduledDispatchLastDispatch() const { return this->scheduled_dispatch_last_dispatch; }

	/**
	 * Set the scheduled dispatch maximum allowed delay, in scaled tick
	 * @param  delay  New maximum allow delay
	 */
	inline void SetScheduledDispatchDelay(int32_t delay) { this->scheduled_dispatch_max_delay = delay; }

	/**
	 * Get whether to re-use dispatch slots
	 * @return  whether dispatch slots are re-used
	 */
	inline bool GetScheduledDispatchReuseSlots() const { return HasBit(this->scheduled_dispatch_flags, SDF_REUSE_SLOTS); }

	/**
	 * Set whether to re-use dispatch slots
	 * @param  delay  New maximum allow delay
	 */
	inline void SetScheduledDispatchReuseSlots(bool reuse_slots) { AssignBit(this->scheduled_dispatch_flags, SDF_REUSE_SLOTS, reuse_slots); }

	/**
	 * Get the scheduled dispatch maximum allowed delay, in scaled ticks
	 * @return  scheduled dispatch last dispatch
	 */
	inline int32_t GetScheduledDispatchDelay() const { return this->scheduled_dispatch_max_delay; }

	/**
	 * Reset any state which should be cleared when cloning the schedule, e.g. to another vehicle.
	 */
	inline void ResetStateAfterClone()
	{
		this->SetScheduledDispatchLastDispatch(INVALID_SCHEDULED_DISPATCH_OFFSET);
		this->UpdateScheduledDispatch(nullptr);
	}

	inline PositionBackup BackupPosition() const
	{
		return PositionBackup{ this->scheduled_dispatch_start_tick, this->scheduled_dispatch_last_dispatch };
	}

	inline void RestorePosition(PositionBackup backup)
	{
		this->scheduled_dispatch_start_tick = backup.scheduled_dispatch_start_tick;
		this->scheduled_dispatch_last_dispatch = backup.scheduled_dispatch_last_dispatch;
	}

	inline std::string &ScheduleName() { return this->name; }
	inline const std::string &ScheduleName() const { return this->name; }

	std::string_view GetSupplementaryName(SupplementaryNameType name_type, uint16_t id) const;
	void SetSupplementaryName(SupplementaryNameType name_type, uint16_t id, std::string name);
	bool RemoveSupplementaryName(SupplementaryNameType name_type, uint16_t id);
	btree::btree_map<uint32_t, std::string> &GetSupplementaryNameMap() { return this->supplementary_names; }
	const btree::btree_map<uint32_t, std::string> &GetSupplementaryNameMap() const { return this->supplementary_names; }

	template <typename F>
	void IterateRouteIDNames(F handler) const
	{
		const auto &names = this->supplementary_names;
		auto iter = names.lower_bound(SupplementaryNameKey(DispatchSchedule::SupplementaryNameType::RouteID, 1));
		for (; iter != names.end() && DispatchSchedule::TypeFromSupplementaryNameKey(iter->first) == DispatchSchedule::SupplementaryNameType::RouteID; ++iter) {
			uint16_t route_id = DispatchSchedule::IDFromSupplementaryNameKey(iter->first);
			if (route_id >= INVALID_DISPATCH_SLOT_ROUTE_ID) break;
			handler(static_cast<DispatchSlotRouteID>(route_id), iter->second);
		}
	}

	std::vector<std::pair<DispatchSlotRouteID, std::string_view>> GetSortedRouteIDNames() const;

	bool HasSupplementaryNameOfType(SupplementaryNameType name_type) const
	{
		auto iter = this->supplementary_names.lower_bound(SupplementaryNameKey(name_type, 0));
		return iter != this->supplementary_names.end() && TypeFromSupplementaryNameKey(iter->first) == name_type;
	}
};

static_assert(DispatchSchedule::DEPARTURE_TAG_COUNT == 1 + (DispatchSlot::SDSF_LAST_TAG - DispatchSlot::SDSF_FIRST_TAG));

/**
 * Iterator to iterate orders
 * Does not support deletion/inserting orders
 */
template <typename T>
struct OrderIterator {
private:
	T *ptr;

public:
	typedef Order value_type;
	typedef Order *pointer;
	typedef Order &reference;
	typedef size_t difference_type;
	typedef std::forward_iterator_tag iterator_category;

	explicit OrderIterator(T *ptr) : ptr(ptr) {}

	bool operator==(const OrderIterator &other) const { return this->ptr == other.ptr; }
	T * operator*() const { return this->ptr; }

	OrderIterator & operator++()
	{
		this->ptr++;
		return *this;
	}
};

/**
 * Iterable ensemble of contiguous orders
 */
template <typename T>
struct OrderIterateWrapper {
private:
	T *begin_ptr;
	T *end_ptr;

public:
	OrderIterateWrapper(T *begin_ptr, T *end_ptr) : begin_ptr(begin_ptr), end_ptr(end_ptr) {}
	OrderIterator<T> begin() { return OrderIterator<T>(this->begin_ptr); }
	OrderIterator<T> end() { return OrderIterator<T>(this->end_ptr); }
	bool empty() { return this->begin_ptr == this->end_ptr; }
};

/**
 * Shared order list linking together the linked list of orders and the list
 *  of vehicles sharing this order list.
 */
struct OrderList : OrderListPool::PoolItem<&_orderlist_pool> {
private:
	friend void AfterLoadVehiclesPhase1(bool part_of_load); ///< For instantiating the shared vehicle chain
	friend NamedSaveLoadTable GetOrderListDescription(); ///< Saving and loading of order lists.
	friend upstream_sl::SaveLoadTable upstream_sl::GetOrderListDescription(); ///< Saving and loading of order lists.
	template <typename T>
	friend class upstream_sl::SlOrders;
	friend void Ptrs_ORDL(); ///< Saving and loading of order lists.

	std::vector<Order> orders;        ///< Order list.

	Colours route_overlay_colour = Colours::White;

	std::string name{};               ///< Name of the order list. Empty for vehicle-owned order lists.
	bool is_schedule_group = false;   ///< A folder in the standalone schedule manager, never an executable list.
	OrderListID schedule_group = OrderListID::Invalid(); ///< Parent folder; invalid means ungrouped.
	Owner company = INVALID_OWNER;    ///< Company owning this player-created order list. INVALID_OWNER for vehicle-owned order lists.
	bool is_public = false;           ///< Whether this player-created order list is public.
	bool dispatch_enabled = false;    ///< Whether scheduled dispatch is enabled (mirrors VehicleFlag::ScheduledDispatch).
	bool separation_enabled = false;  ///< Whether auto timetable separation is enabled (mirrors VehicleFlag::TimetableSeparation).

	VehicleOrderID num_manual_orders = 0; ///< NOSAVE: How many manually added orders are there in the list.
	uint num_vehicles = 0;                ///< NOSAVE: Number of vehicles that share this order list.
	Vehicle *first_shared = nullptr;      ///< NOSAVE: pointer to the first vehicle in the shared order chain.

	Ticks timetable_duration{};           ///< NOSAVE: Total timetabled duration of the order list.
	Ticks total_duration{};               ///< NOSAVE: Total (timetabled or not) duration of the order list.

	std::vector<DispatchSchedule> dispatch_schedules{}; ///< Scheduled dispatch schedules

public:
	/**
	 * Default constructor producing an invalid order list.
	 * @param index index of the list within the order list pool
	 */
	OrderList(OrderListID index) : PoolItemBase(index) {}

	/**
	 * Create an order list with the order for the given vehicle.
	 * @param index index of the list within the order list pool
	 * @param order Rvalue reference to the order.
	 * @param v any vehicle using this orderlist
	 */
	OrderList(OrderListID index, OrderPoolItem *chain, Vehicle *v) : PoolItemBase(index)
	{
		for (OrderPoolItem *o = chain; o != nullptr; o = o->next) {
			this->orders.emplace_back(std::move(o->order)); // Move order contents into vector
		}
		this->Initialize(v);
	}

	/**
	 * Create an order list with the given single order for the given vehicle.
	 *  @param order single order to use
	 *  @param v any vehicle using this orderlist
	 */
	OrderList(OrderListID index, Order &&order, Vehicle *v) : PoolItemBase(index)
	{
		this->orders.emplace_back(std::move(order)); // Move order contents into vector
		this->Initialize(v);
	}

	/**
	 * Create an order list with the given order vector for the given vehicle.
	 *  @param order single order to use
	 *  @param v any vehicle using this orderlist
	 */
	OrderList(OrderListID index, std::vector<Order> &&orders, Vehicle *v) : PoolItemBase(index)
	{
		this->orders = std::move(orders);
		this->Initialize(v);
	}

	/** Destructor. Invalidates OrderList for re-usage by the pool. */
	~OrderList() {}

	PassengerTariff passenger_tariff{}; ///< Shared by services sold against this specific plan.
	LegacyScheduleFare legacy_schedule_fare;
	static void PostDestructor(size_t index);

	void CopyOrderListContents(const OrderList &other);

	void Initialize(Vehicle *v);

	/**
	 * Recompute the derived counters of a player-created order list that has no
	 * vehicles. Such lists are never passed to #Initialize, so after loading a
	 * savegame their manual order count and durations would stay zero otherwise.
	 */
	void InitializePlayerCreated();

	/**
	 * Recompute the counters derived from the orders that are never saved: the number of manual
	 * orders and the timetable/total durations. Needed for order lists that have no vehicles, as
	 * those are never passed to #Initialize. Without it #num_manual_orders stays zero and
	 * #SkipToNextRealOrderIndex degenerates to always using order 0.
	 */
	void RecalculateDerivedCounters();

	void RecalculateTimetableDuration();

	/**
	 * Get the first order of the order chain.
	 * @return the first order of the chain.
	 */
	inline const Order *GetFirstOrder() const { return this->orders.empty() ? nullptr : &(this->orders.front()); }
	inline Order *GetFirstOrder() { return const_cast<Order *>(const_cast<const OrderList *>(this)->GetFirstOrder()); }

	/**
	 * Get a certain order of the order chain.
	 * @param index zero-based index of the order.
	 * @return the order at position index.
	 */
	const Order *GetOrderAt(VehicleOrderID index) const
	{
		if (index >= this->orders.size()) return nullptr;
		return &(this->orders[index]);
	}
	inline Order *GetOrderAt(VehicleOrderID index) { return const_cast<Order *>(const_cast<const OrderList *>(this)->GetOrderAt(index)); }

	/**
	 * Get the index of an order of the order chain, or INVALID_VEH_ORDER_ID.
	 * @param order order to get the index of.
	 * @return the position index of the given order, or INVALID_VEH_ORDER_ID.
	 */
	VehicleOrderID GetIndexOfOrder(const Order *order) const
	{
		if (order >= this->orders.data() && order < this->orders.data() + this->orders.size()) {
			return order - this->orders.data();
		}
		return INVALID_VEH_ORDER_ID;
	}

	std::vector<Order> &GetOrderVector() { return this->orders; }
	const std::vector<Order> &GetOrderVector() const { return this->orders; }

	/**
	 * Get the last order of the order chain.
	 * @return the last order of the chain.
	 */
	inline const Order *GetLastOrder() const { return this->orders.empty() ? nullptr : &(this->orders.back()); }

	/**
	 * Get the order after the given one or the first one, if the given one is the
	 * last one.
	 * @param cur Order to find the next one for.
	 * @return Next order.
	 */
	inline const Order *GetNext(const Order *curr) const
	{
		curr++;
		if (curr == this->orders.data() + this->orders.size()) curr = this->orders.data();
		return curr;
	}

	/**
	 * Get the order after the given one or nullptr, if the given one is the
	 * last one.
	 * @param curr Order to find the next one for.
	 * @return Next order.
	 */
	inline const Order *GetNextNoWrap(const Order *curr) const
	{
		curr++;
		if (curr == this->orders.data() + this->orders.size()) curr = nullptr;
		return curr;
	}

	void AdvanceOrderWithIndex(const Order *&order, VehicleOrderID &index) const
	{
		order++;
		if (order == this->orders.data() + this->orders.size()) {
			order = this->orders.data();
			index = 0;
		} else {
			index++;
		}
	}

	/**
	 * Get number of orders in the order list.
	 * @return number of orders in the chain.
	 */
	inline VehicleOrderID GetNumOrders() const { return static_cast<VehicleOrderID>(this->orders.size()); }

	/**
	 * Get number of manually added orders in the order list.
	 * @return number of manual orders in the chain.
	 */
	inline VehicleOrderID GetNumManualOrders() const { return this->num_manual_orders; }

	CargoMaskedStationIDVector GetNextStoppingStation(const Vehicle *v, CargoTypes cargo_mask, const Order *first = nullptr, uint hops = 0, bool in_target = false) const;
	std::vector<const Order *> GetNextStoppingOrder(const Vehicle *v, const Order *first = nullptr, uint hops = 0) const;
	const Order *GetNextDecisionNode(const Order *next, uint hops, CargoTypes &cargo_mask, bool external_markets = false) const;

	void InsertOrderAt(Order &&new_order, VehicleOrderID index);
	void DeleteOrderAt(VehicleOrderID index);
	void MoveOrders(VehicleOrderID from, VehicleOrderID to, uint16_t count);

	/**
	 * Is this a shared order list?
	 * @return whether this order list is shared among multiple vehicles
	 */
	inline bool IsShared() const { return this->num_vehicles > 1; };

	/**
	 * Get the first vehicle of this vehicle chain.
	 * @return the first vehicle of the chain.
	 */
	inline Vehicle *GetFirstSharedVehicle() const { return this->first_shared; }

	/**
	 * Return the number of vehicles that share this orders list
	 * @return the count of vehicles that use this shared orders list
	 */
	inline uint GetNumVehicles() const { return this->num_vehicles; }

	/**
	 * Adds the given vehicle to this shared order list.
	 * @note This is supposed to be called after the vehicle has been inserted
	 *       into the shared vehicle chain.
	 * @param v vehicle to add to the list
	 */
	inline void AddVehicle([[maybe_unused]] Vehicle *v) { ++this->num_vehicles; }

	/**
	 * Make the given vehicle follow this order list, inserting it into this list's shared chain.
	 * The vehicle must have been removed from its previous list first.
	 * @param v vehicle to add
	 */
	void AssignVehicle(Vehicle *v);

	void RemoveVehicle(Vehicle *v);

	bool IsCompleteTimetable() const;

	/**
	 * Gets the total duration of the vehicles timetable or INVALID_TICKS is the timetable is not complete.
	 * @return total timetable duration or INVALID_TICKS for incomplete timetables
	 */
	inline Ticks GetTimetableTotalDuration() const { return this->IsCompleteTimetable() ? this->timetable_duration : INVALID_TICKS; }

	/**
	 * Gets the known duration of the vehicles timetable even if the timetable is not complete.
	 * @return known timetable duration
	 */
	inline Ticks GetTimetableDurationIncomplete() const { return this->timetable_duration; }

	/**
	 * Gets the known duration of the vehicles orders, timetabled or not.
	 * @return  known order duration.
	 */
	inline Ticks GetTotalDuration() const { return this->total_duration; }

	/**
	 * Must be called if an order's timetable is changed to update internal book keeping.
	 * @param delta By how many ticks has the timetable duration changed
	 */
	void UpdateTimetableDuration(Ticks delta) { this->timetable_duration += delta; }

	/**
	 * Must be called if an order's timetable is changed to update internal book keeping.
	 * @param delta By how many ticks has the total duration changed
	 */
	void UpdateTotalDuration(Ticks delta) { this->total_duration += delta; }

	void FreeChain(bool keep_orderlist = false);

	/**
	 * Check the internal consistency of the order list and report every
	 * inconsistency through the given callback instead of aborting.
	 * @param log Callback receiving a description of each inconsistency.
	 */
	void CheckSanity(const std::function<void(std::string_view)> &log) const;

#ifdef WITH_ASSERT
	void DebugCheckSanity() const;
#endif

	inline std::vector<DispatchSchedule> &GetScheduledDispatchScheduleSet() { return this->dispatch_schedules; }
	inline const std::vector<DispatchSchedule> &GetScheduledDispatchScheduleSet() const { return this->dispatch_schedules; }

	inline uint GetScheduledDispatchScheduleCount() const { return (uint)this->dispatch_schedules.size(); }

	inline DispatchSchedule &GetDispatchScheduleByIndex(uint index) { return this->dispatch_schedules[index]; }
	inline const DispatchSchedule &GetDispatchScheduleByIndex(uint index) const { return this->dispatch_schedules[index]; }

	Colours GetRouteOverlayColour() const
	{
		return this->route_overlay_colour;
	}

	void SetRouteOverlayColour(Colours colour)
	{
		this->route_overlay_colour = colour;
	}

	/**
	 * Is this a player-created order list (not owned by a specific vehicle)?
	 * A player-created order list has a company set, and is not subject to
	 * the normal order list lifecycle (it is not freed when the last vehicle
	 * using it is deleted). The name may still be empty; it will be shown
	 * as the default name then.
	 * @return whether this order list is player-created
	 */
	inline bool IsPlayerCreated() const { return this->company != INVALID_OWNER; }
	inline bool IsScheduleGroup() const { return this->is_schedule_group; }
	inline void SetIsScheduleGroup(bool is_group) { this->is_schedule_group = is_group; }
	inline OrderListID GetScheduleGroup() const { return this->schedule_group; }
	inline void SetScheduleGroup(OrderListID parent) { this->schedule_group = parent; }


	inline const std::string &GetName() const { return this->name; }
	inline void SetName(const std::string &name) { this->name = name; }

	inline Owner GetCompany() const { return this->company; }
	inline void SetCompany(Owner owner) { this->company = owner; }

	inline bool IsPublic() const { return this->is_public; }
	inline void SetPublic(bool is_public) { this->is_public = is_public; }

	inline bool IsDispatchEnabled() const { return this->dispatch_enabled; }
	inline void SetDispatchEnabled(bool enabled) { this->dispatch_enabled = enabled; }

	inline bool IsSeparationEnabled() const { return this->separation_enabled; }
	inline void SetSeparationEnabled(bool enabled) { this->separation_enabled = enabled; }

	/**
	 * Is this order list visible to the given company (either owned by them or public)?
	 * @param owner company to check visibility for
	 * @return whether the order list is visible to the company
	 */
	inline bool IsVisibleToCompany(Owner owner) const
	{
		return this->IsPlayerCreated() && !this->IsScheduleGroup() && (this->company == owner || this->is_public);
	}

	/**
	 * Returns an iterable ensemble of orders
	 * @return an iterable ensemble of orders
	 */
	OrderIterateWrapper<const Order> Orders(VehicleOrderID from = 0) const { return OrderIterateWrapper<const Order>(this->orders.data() + from, this->orders.data() + this->orders.size()); }
	OrderIterateWrapper<Order> Orders(VehicleOrderID from = 0) { return OrderIterateWrapper<Order>(this->orders.data() + from, this->orders.data() + this->orders.size()); }
};

void UpdateOrderUIOnDateChange();
bool AreScheduleGroupsValid();

#endif /* ORDER_BASE_H */
