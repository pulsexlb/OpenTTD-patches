/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file vehicle_cmd.cpp Commands for vehicles. */

#include "stdafx.h"
#include "depot_func.h"
#include "roadveh.h"
#include "roadveh_transport.h"
#include "news_func.h"
#include "airport.h"
#include "command_func.h"
#include "company_func.h"
#include "train.h"
#include "aircraft.h"
#include "pbs_air.h"
#include "newgrf_text.h"
#include "vehicle_func.h"
#include "string_func.h"
#include "depot_map.h"
#include "vehiclelist.h"
#include "engine_func.h"
#include "articulated_vehicles.h"
#include "autoreplace_cmd.h"
#include "autoreplace_gui.h"
#include "group.h"
#include "group_cmd.h"
#include "order_backup.h"
#include "order_cmd.h"
#include "infrastructure_func.h"
#include "ship.h"
#include "newgrf.h"
#include "company_base.h"
#include "core/random_func.hpp"
#include "vehicle_cmd.h"
#include "train_cmd.h"
#include "underground_rail.h"
#include "waypoint_base.h"
#include "buried_rail_depot.h"
#include "underground_road.h"
#include "depot_base.h"
#include "rail.h"
#include "tbtr_template_vehicle.h"
#include "tbtr_template_vehicle_cmd.h"
#include "tbtr_template_vehicle_func.h"
#include "scope.h"

#include "widgets/vehicle_widget.h"

#include "table/strings.h"

#include "safeguards.h"

/**
 * @name Tables used to find the right error message for a certain vehicle type.
 * @see vehicle_func.h
 * @{
 */
/** When can't buy such vehicle. */
VehicleTypeIndexArray<const StringID> _veh_build_msg_table = {
	STR_ERROR_CAN_T_BUY_TRAIN,
	STR_ERROR_CAN_T_BUY_ROAD_VEHICLE,
	STR_ERROR_CAN_T_BUY_SHIP,
	STR_ERROR_CAN_T_BUY_AIRCRAFT,
};

/** When can't sell such vehicle. */
VehicleTypeIndexArray<const StringID> _veh_sell_msg_table = {
	STR_ERROR_CAN_T_SELL_TRAIN,
	STR_ERROR_CAN_T_SELL_ROAD_VEHICLE,
	STR_ERROR_CAN_T_SELL_SHIP,
	STR_ERROR_CAN_T_SELL_AIRCRAFT,
};

/** When can't sell all vehicles in depot. */
VehicleTypeIndexArray<const StringID> _veh_sell_all_msg_table = {
	STR_ERROR_CAN_T_SELL_ALL_TRAIN,
	STR_ERROR_CAN_T_SELL_ALL_ROAD_VEHICLE,
	STR_ERROR_CAN_T_SELL_ALL_SHIP,
	STR_ERROR_CAN_T_SELL_ALL_AIRCRAFT,
};

/** When can't autoreplace such vehicle. */
VehicleTypeIndexArray<const StringID> _veh_autoreplace_msg_table = {
	STR_ERROR_CAN_T_AUTOREPLACE_TRAIN,
	STR_ERROR_CAN_T_AUTOREPLACE_ROAD_VEHICLE,
	STR_ERROR_CAN_T_AUTOREPLACE_SHIP,
	STR_ERROR_CAN_T_AUTOREPLACE_AIRCRAFT,
};

/** When can't refit such vehicle. */
VehicleTypeIndexArray<const StringID> _veh_refit_msg_table = {
	STR_ERROR_CAN_T_REFIT_TRAIN,
	STR_ERROR_CAN_T_REFIT_ROAD_VEHICLE,
	STR_ERROR_CAN_T_REFIT_SHIP,
	STR_ERROR_CAN_T_REFIT_AIRCRAFT,
};

/** When can't send to depot such vehicle. */
VehicleTypeIndexArray<const StringID> _send_to_depot_msg_table = {
	STR_ERROR_CAN_T_SEND_TRAIN_TO_DEPOT,
	STR_ERROR_CAN_T_SEND_ROAD_VEHICLE_TO_DEPOT,
	STR_ERROR_CAN_T_SEND_SHIP_TO_DEPOT,
	STR_ERROR_CAN_T_SEND_AIRCRAFT_TO_HANGAR,
};
/** @} */


CommandCost CmdBuildRailVehicle(TileIndex tile, DoCommandFlags flags, const Engine *e, Vehicle **v, const BuriedTrack *depot);
CommandCost CmdBuildRoadVehicle(TileIndex tile, DoCommandFlags flags, const Engine *e, Vehicle **v, const BuriedRoad *buried = nullptr);
CommandCost CmdBuildShip       (TileIndex tile, DoCommandFlags flags, const Engine *e, Vehicle **v);
CommandCost CmdBuildAircraft   (TileIndex tile, DoCommandFlags flags, const Engine *e, Vehicle **v);
static CommandCost GetRefitCost(const Vehicle *v, EngineID engine_type, CargoType new_cid, uint8_t new_subtype, bool *auto_refit_allowed);

/**
 * Build a vehicle.
 * @param flags for command
 * @param tile tile of depot where the vehicle is built
 * @param eid vehicle type being built.
 * @param use_free_vehicles use free vehicles when building the vehicle.
 * @param cargo refit cargo type.
 * @param client_id User
 * @return the cost of this operation or an error
 */
static CommandCost BuildVehicleAtDepot(DoCommandFlags flags, TileIndex tile, EngineID eid, bool use_free_vehicles, CargoType cargo, ClientID client_id, const BuriedTrack *buried, const BuriedRoad *buried_road = nullptr)
{
	/* Elementary check for valid location. */
	if (buried == nullptr && buried_road == nullptr && !IsDepotTile(tile)) return CMD_ERROR;

	const VehicleType type = buried != nullptr ? VehicleType::Train : buried_road != nullptr ? VehicleType::Road : GetDepotVehicleType(tile);
	const Owner depot_owner = buried != nullptr ? static_cast<Owner>(buried->owner) : buried_road != nullptr ? static_cast<Owner>(buried_road->owner) : GetTileOwner(tile);
	if (depot_owner != _current_company) {
		if (!IsInfrastructureSharingEnabled(type)) return CommandCost(STR_ERROR_CANT_PURCHASE_OTHER_COMPANY_DEPOT);
	}

	/* Validate the engine type. */
	if (!IsEngineBuildable(eid, type, _current_company)) return CommandCost(STR_ERROR_RAIL_VEHICLE_NOT_AVAILABLE + to_underlying(type));

	/* Validate the cargo type. */
	if (cargo >= NUM_CARGO && cargo != INVALID_CARGO) return CMD_ERROR;

	const Engine *e = Engine::Get(eid);
	CommandCost value(ExpensesType::NewVehicles, e->GetCost());

	/* Engines without valid cargo should not be available */
	CargoType default_cargo = e->GetDefaultCargoType();
	if (default_cargo == INVALID_CARGO) return CMD_ERROR;

	bool refitting = cargo != INVALID_CARGO && cargo != default_cargo;

	/* Check whether the number of vehicles we need to build can be built according to pool space.
	 * If 2 + MAX_ARTICULATED_PARTS are available, then there's no need to call CountArticulatedParts, which is potentially expensive. */
	if (!Vehicle::CanAllocateItem(2 + MAX_ARTICULATED_PARTS)) {
		uint num_vehicles;
		switch (type) {
			case VehicleType::Train:    num_vehicles = (e->VehInfo<RailVehicleInfo>().railveh_type == RailVehicleType::Multihead ? 2 : 1) + CountArticulatedParts(eid); break;
			case VehicleType::Road:     num_vehicles = 1 + CountArticulatedParts(eid); break;
			case VehicleType::Ship:     num_vehicles = 1 + CountArticulatedParts(eid); break;
			case VehicleType::Aircraft: num_vehicles = e->VehInfo<AircraftVehicleInfo>().subtype & AIR_CTOL ? 2 : 3; break;
			default: NOT_REACHED(); // Safe due to IsDepotTile()
		}
		if (!Vehicle::CanAllocateItem(num_vehicles)) return CommandCost(STR_ERROR_TOO_MANY_VEHICLES_IN_GAME);
	}

	/* Check whether we can allocate a unit number. Autoreplace does not allocate
	 * an unit number as it will (always) reuse the one of the replaced vehicle
	 * and (train) wagons don't have an unit number in any scenario. */
	UnitID unit_num = (flags.Test(DoCommandFlag::QueryCost) || flags.Test(DoCommandFlag::AutoReplace) || (type == VehicleType::Train && e->VehInfo<RailVehicleInfo>().railveh_type == RailVehicleType::Wagon)) ? 0 : GetFreeUnitNumber(type);
	if (unit_num == UINT16_MAX) return CommandCost(STR_ERROR_TOO_MANY_VEHICLES_IN_GAME);

	/* If we are refitting we need to temporarily purchase the vehicle to be able to
	 * test it. */
	DoCommandFlags subflags = flags;
	if (refitting && !flags.Test(DoCommandFlag::Execute)) subflags.Set({DoCommandFlag::Execute, DoCommandFlag::AutoReplace});

	/* Vehicle construction needs random bits, so we have to save the random
	 * seeds to prevent desyncs. */
	SavedRandomSeeds saved_seeds;
	SaveRandomSeeds(&saved_seeds);

	Vehicle *v = nullptr;
	switch (type) {
		case VehicleType::Train:    value.AddCost(CmdBuildRailVehicle(tile, subflags, e, &v, buried)); break;
		case VehicleType::Road:     value.AddCost(CmdBuildRoadVehicle(tile, subflags, e, &v, buried_road)); break;
		case VehicleType::Ship:     value.AddCost(CmdBuildShip       (tile, subflags, e, &v)); break;
		case VehicleType::Aircraft: value.AddCost(CmdBuildAircraft   (tile, subflags, e, &v)); break;
		default: NOT_REACHED(); // Safe due to IsDepotTile()
	}

	if (value.Succeeded()) {
		if (subflags.Test(DoCommandFlag::Execute)) {
			v->unitnumber = unit_num;
			v->value      = value.GetCost();
			value.SetResultData(v->index);
		}

		if (refitting) {
			/* Refit only one vehicle. If we purchased an engine, it may have gained free wagons.
			 * For ships try to refit all parts. */
			value.AddCost(CmdRefitVehicle(flags, v->index, cargo, 0, false, false, (v->type == VehicleType::Ship) ? 0 : 1));
		} else {
			/* Fill in non-refitted capacities */
			if (e->type == VehicleType::Train || e->type == VehicleType::Road || e->type == VehicleType::Ship) {
				_returned_vehicle_capacities = GetCapacityOfArticulatedParts(eid);
				_returned_refit_capacity = _returned_vehicle_capacities[default_cargo];
				_returned_mail_refit_capacity = 0;
			} else {
				_returned_refit_capacity = e->GetDisplayDefaultCapacity(&_returned_mail_refit_capacity);
				_returned_vehicle_capacities.Clear();
				_returned_vehicle_capacities[default_cargo] = _returned_refit_capacity;
				CargoType mail = GetCargoTypeByLabel(CT_MAIL);
				if (IsValidCargoType(mail)) _returned_vehicle_capacities[mail] = _returned_mail_refit_capacity;
			}
		}

		if (flags.Test(DoCommandFlag::Execute)) {
			if (type == VehicleType::Train && use_free_vehicles && !flags.Test(DoCommandFlag::AutoReplace) && Train::From(v)->IsEngine()) {
				/* Move any free wagons to the new vehicle. */
				NormalizeTrainVehInDepot(Train::From(v));
			}

			InvalidateVehicleDepotWindow(v);
			InvalidateVehicleListWindows(type);
			SetWindowDirty(WindowClass::Company, _current_company);
			if (IsLocalCompany()) {
				InvalidateAutoreplaceWindow(v->engine_type, v->group_id); // updates the auto replace window (must be called before incrementing num_engines)
			}
		}

		if (subflags.Test(DoCommandFlag::Execute)) {
			GroupStatistics::CountEngine(v, 1);
			GroupStatistics::UpdateAutoreplace(_current_company);

			if (v->IsPrimaryVehicle()) {
				GroupStatistics::CountVehicle(v, 1);
				if (!subflags.Test(DoCommandFlag::AutoReplace)) OrderBackup::Restore(v, client_id);
			}

			Company::Get(v->owner)->freeunits[v->type].UseID(v->unitnumber);
		}


		/* If we are not in DoCommandFlag::Execute undo everything */
		if (flags != subflags) {
			Command<Commands::SellVehicle>::Do(DoCommandFlag::Execute, v->tile, v->index, SellVehicleFlags::None, ClientID::Invalid);
		}
	}

	/* Only restore if we actually did some refitting */
	if (flags != subflags) RestoreRandomSeeds(saved_seeds);

	return value;
}

/** Re-resolve the target on every peer, including during cost queries. */
CommandCost CmdBuildBuriedRailVehicle(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop, EngineID eid, bool use_free_vehicles, CargoType cargo, ClientID client_id)
{
	const auto *depot = FindBuriedRailDepot(tile, level);
	if (depot == nullptr || depot->index != workshop) return CMD_ERROR;
	const auto &rail = _buried_tracks.at({level, tile});
	if (rail.depot != depot->index.base() || rail.portal_mouth || rail.uphill != DiagDirection::Invalid ||
			rail.depot_facing >= DiagDirection::End) return CMD_ERROR;
	if (rail.bits != TrackToTrackBits(DiagDirToDiagTrack(rail.depot_facing)) ||
			GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail.label)) == INVALID_RAILTYPE) return CMD_ERROR;
	return BuildVehicleAtDepot(flags, tile, eid, use_free_vehicles, cargo, client_id, &rail, nullptr);
}

CommandCost CmdBuildBuriedRoadVehicle(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop, EngineID eid, bool use_free_vehicles, CargoType cargo, ClientID client_id)
{
	const auto *depot = FindBuriedRoadDepot(tile, level);
	if (depot == nullptr || depot->index != workshop) return CMD_ERROR;
	const auto it = _buried_roads.find({level, tile});
	if (it == _buried_roads.end() || !it->second.IsDepot() || it->second.depot != workshop.base() ||
			it->second.depot_facing >= DiagDirection::End) return CMD_ERROR;
	return BuildVehicleAtDepot(flags, tile, eid, use_free_vehicles, cargo, client_id, nullptr, &it->second);
}

/** Both replacement mechanisms must buy on the same layer as the source, including cost queries. */
CommandCost BuildReplacementAtDepot(DoCommandFlags flags, const Vehicle &source, EngineID engine)
{
	if (source.type == VehicleType::Train) {
		const Train *part = Train::From(&source);
		if (part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
			const auto *depot = GetShelteredBuriedRailDepot(*part);
			if (depot == nullptr) return CMD_ERROR;
			return Command<Commands::BuildBuriedRailVehicle>::Do(flags, depot->xy, depot->buried_level, depot->index, engine, false, INVALID_CARGO, ClientID::Invalid);
		}
	} else if (source.type == VehicleType::Road) {
		if (const auto *depot = GetShelteredBuriedRoadDepot(*RoadVehicle::From(&source)); depot != nullptr) {
			return Command<Commands::BuildBuriedRoadVehicle>::Do(flags, depot->xy, depot->buried_level, depot->index, engine, false, INVALID_CARGO, ClientID::Invalid);
		}
	}
	return Command<Commands::BuildVehicle>::Do(flags, source.tile, engine, false, INVALID_CARGO, ClientID::Invalid);
}

CommandCost CmdBuildVehicle(DoCommandFlags flags, TileIndex tile, EngineID eid, bool use_free_vehicles, CargoType cargo, ClientID client_id)
{
	return BuildVehicleAtDepot(flags, tile, eid, use_free_vehicles, cargo, client_id, nullptr, nullptr);
}

CommandCost CmdSellRailWagon(DoCommandFlags flags, Vehicle *t, bool sell_chain, bool backup_order, ClientID user);

/**
 * Sell a vehicle.
 * @param flags for command.
 * @param tile tile on which the vehicle being sold is (for validation).
 * @param v_id vehicle ID being sold.
 * @param sell_chain sell the vehicle and all vehicles following it in the chain.
 * @param backup_order make a backup of the vehicle's order (if an engine).
 * @param client_id User.
 * @return the cost of this operation or an error.
 */
CommandCost CmdSellVehicle(DoCommandFlags flags, TileIndex tile, VehicleID v_id, SellVehicleFlags sell_flags, ClientID client_id)
{
	Vehicle *v = Vehicle::GetIfValid(v_id);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v)) return CMD_ERROR;
	if (v->tile != tile) return CMD_ERROR;

	Vehicle *front = v->Primary();
	if (front == nullptr || front->First() != v->First()) return CMD_ERROR;

	/* The vehicle the user picked must belong to the current company. The
	 * sold chain is checked again in CmdSellRailWagon(), as it may contain
	 * vehicles of other companies after a cross-company coupling. */
	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	if (HasFlag(sell_flags, SellVehicleFlags::VirtualOnly) != HasBit(front->subtype, GVSF_VIRTUAL)) return CMD_ERROR;

	if (front->vehstatus.Test(VehState::Crashed)) return CommandCost(STR_ERROR_VEHICLE_IS_DESTROYED);

	/* RoRo: a carried road vehicle cannot be sold, and a carrier must not be sold while it carries road vehicles. */
	if ((front->rv_transport_flags & Vehicle::RV_TRANSPORT_CARRIED) != 0) return CommandCost(STR_ERROR_RV_TRANSPORT_CANNOT_SELL_CARRIED);
	if (RVTransportCountOnCarrier(front) > 0) return CommandCost(STR_ERROR_RV_TRANSPORT_CANNOT_SELL_CARRIER);

	/* Do this check only if the vehicle to be moved is non-virtual */
	if (!HasFlag(sell_flags, SellVehicleFlags::VirtualOnly) && !front->IsStoppedInDepot()) return CommandCost(STR_ERROR_TRAIN_MUST_BE_STOPPED_INSIDE_DEPOT + to_underlying(front->type));

	if (v->type == VehicleType::Train) {
		ret = CmdSellRailWagon(flags, v, HasFlag(sell_flags, SellVehicleFlags::SellChain), HasFlag(sell_flags, SellVehicleFlags::BackupOrder), client_id);
	} else {
		ret = CommandCost(ExpensesType::NewVehicles, -front->value);

		if (flags.Test(DoCommandFlag::Execute)) {
			if (front->IsPrimaryVehicle() && HasFlag(sell_flags, SellVehicleFlags::BackupOrder)) OrderBackup::Backup(front, client_id);
			delete front;
		}
	}

	return ret;
}

CommandCost CmdSellVirtualVehicle(DoCommandFlags flags, VehicleID v_id, SellVehicleFlags sell_flags, ClientID client_id)
{
	Train *v = Train::GetIfValid(v_id);
	if (v == nullptr || !v->IsVirtual()) return CMD_ERROR;

	return CmdSellVehicle(flags, v->tile, v_id, sell_flags | SellVehicleFlags::VirtualOnly, client_id);
}

/**
 * Helper to run the refit cost callback.
 * @param v The vehicle we are refitting, can be nullptr.
 * @param engine_type Which engine to refit
 * @param new_cargo_type Cargo type we are refitting to.
 * @param new_subtype New cargo subtype.
 * @param[out] auto_refit_allowed The refit is allowed as an auto-refit.
 * @return Price for refitting
 */
static int GetRefitCostFactor(const Vehicle *v, EngineID engine_type, CargoType new_cargo_type, uint8_t new_subtype, bool *auto_refit_allowed)
{
	/* Prepare callback param with info about the new cargo type. */
	const Engine *e = Engine::Get(engine_type);

	/* Is this vehicle a NewGRF vehicle? */
	if (e->GetGRF() != nullptr && (e->callbacks_used & SGCU_VEHICLE_REFIT_COST) != 0) {
		const CargoSpec *cs = CargoSpec::Get(new_cargo_type);
		uint32_t param1 = (cs->classes.base() << 16) | (new_subtype << 8) | e->GetGRF()->cargo_map[new_cargo_type];

		uint16_t cb_res = GetVehicleCallback(CBID_VEHICLE_REFIT_COST, param1, 0, engine_type, v);
		if (cb_res != CALLBACK_FAILED) {
			*auto_refit_allowed = HasBit(cb_res, 14);
			int factor = GB(cb_res, 0, 14);
			if (factor >= 0x2000) factor -= 0x4000; // Treat as signed integer.
			return factor;
		}
	}

	*auto_refit_allowed = e->info.refit_cost == 0;
	return (v == nullptr || v->cargo_type != new_cargo_type) ? e->info.refit_cost : 0;
}

/**
 * Learn the price of refitting a certain engine
 * @param v The vehicle we are refitting, can be nullptr.
 * @param engine_type Which engine to refit
 * @param new_cargo_type Cargo type we are refitting to.
 * @param new_subtype New cargo subtype.
 * @param[out] auto_refit_allowed The refit is allowed as an auto-refit.
 * @return Price for refitting
 */
static CommandCost GetRefitCost(const Vehicle *v, EngineID engine_type, CargoType new_cargo_type, uint8_t new_subtype, bool *auto_refit_allowed)
{
	ExpensesType expense_type;
	const Engine *e = Engine::Get(engine_type);
	Price base_price;
	int cost_factor = GetRefitCostFactor(v, engine_type, new_cargo_type, new_subtype, auto_refit_allowed);
	switch (e->type) {
		case VehicleType::Ship:
			base_price = Price::BuildVehicleShip;
			expense_type = ExpensesType::ShipRun;
			break;

		case VehicleType::Road:
			base_price = Price::BuildVehicleRoad;
			expense_type = ExpensesType::RoadVehRun;
			break;

		case VehicleType::Aircraft:
			base_price = Price::BuildVehicleAircraft;
			expense_type = ExpensesType::AircraftRun;
			break;

		case VehicleType::Train:
			base_price = (e->VehInfo<RailVehicleInfo>().railveh_type == RailVehicleType::Wagon) ? Price::BuildVehicleWagon : Price::BuildVehicleTrain;
			cost_factor <<= 1;
			expense_type = ExpensesType::TrainRun;
			break;

		default: NOT_REACHED();
	}
	if (cost_factor < 0) {
		return CommandCost(expense_type, -GetPrice(base_price, -cost_factor, e->GetGRF(), -10));
	} else {
		return CommandCost(expense_type, GetPrice(base_price, cost_factor, e->GetGRF(), -10));
	}
}

/** Helper structure for RefitVehicle() */
struct RefitResult {
	Vehicle *v;         ///< Vehicle to refit
	uint capacity;      ///< New capacity of vehicle
	uint mail_capacity; ///< New mail capacity of aircraft
	uint8_t subtype;       ///< cargo subtype to refit to
};

/**
 * Refits a vehicle (chain).
 * This is the vehicle-type independent part of the CmdRefitXXX functions.
 * @param v            The vehicle to refit.
 * @param only_this    Whether to only refit this vehicle, or to check the rest of them.
 * @param num_vehicles Number of vehicles to refit (not counting articulated parts). Zero means the whole chain.
 * @param new_cargo_type Cargotype to refit to
 * @param new_subtype  Cargo subtype to refit to. 0xFF means to try keeping the same subtype according to GetBestFittingSubType().
 * @param flags        Command flags
 * @param auto_refit   Refitting is done as automatic refitting outside a depot.
 * @return Refit cost.
 */
static CommandCost RefitVehicle(Vehicle *v, bool only_this, uint8_t num_vehicles, CargoType new_cargo_type, uint8_t new_subtype, DoCommandFlags flags, bool auto_refit)
{
	CommandCost cost(v->GetExpenseType(false));
	uint total_capacity = 0;
	uint total_mail_capacity = 0;
	num_vehicles = num_vehicles == 0 ? UINT8_MAX : num_vehicles;
	_returned_vehicle_capacities.Clear();

	VehicleSet vehicles_to_refit;
	if (!only_this) {
		GetVehicleSet(vehicles_to_refit, v, num_vehicles);
		/* In this case, we need to check the whole chain. */
		v = v->First();
	}

	std::vector<RefitResult> refit_result;

	v->InvalidateNewGRFCacheOfChain();
	uint8_t actual_subtype = new_subtype;
	for (; v != nullptr; v = (only_this ? nullptr : v->Next())) {
		/* Reset actual_subtype for every new vehicle */
		if (!v->IsArticulatedPart()) actual_subtype = new_subtype;

		if (v->type == VehicleType::Train && std::ranges::find(vehicles_to_refit, v->index) == vehicles_to_refit.end() && !only_this) continue;

		const Engine *e = v->GetEngine();
		if (!e->CanCarryCargo()) continue;

		/* If the vehicle is not refittable, or does not allow automatic refitting,
		 * count its capacity nevertheless if the cargo matches */
		bool refittable = e->info.refit_mask.Test(new_cargo_type) && (!auto_refit || e->info.misc_flags.Test(EngineMiscFlag::AutoRefit));
		/* Road vehicle transport: the dedicated vehicle transport cargoes may only be chosen when
		 * the "carrier parts" setting lets this engine become a carrier part, independent of what
		 * the (engine-level) refit mask offers. */
		if ((new_cargo_type == RV_TRANSPORT_CARGO_SLOT || new_cargo_type == RAIL_TRANSPORT_CARGO_SLOT) &&
				!RVTransportEngineMayBeRefitToVehicles(e)) {
			refittable = false;
		}
		if (!refittable && v->cargo_type != new_cargo_type) {
			uint amount = e->DetermineCapacity(v, nullptr);
			if (amount > 0) _returned_vehicle_capacities[v->cargo_type] += amount;
			continue;
		}

		/* Determine best fitting subtype if requested */
		if (actual_subtype == 0xFF) {
			actual_subtype = GetBestFittingSubType(v, v, new_cargo_type);
		}

		/* Back up the vehicle's cargo type */
		CargoType temp_cargo_type = v->cargo_type;
		uint8_t temp_subtype = v->cargo_subtype;
		if (refittable) {
			v->cargo_type = new_cargo_type;
			v->cargo_subtype = actual_subtype;
		}

		uint16_t mail_capacity = 0;
		uint amount = e->DetermineCapacity(v, &mail_capacity);
		total_capacity += amount;
		/* mail_capacity will always be zero if the vehicle is not an aircraft. */
		total_mail_capacity += mail_capacity;

		_returned_vehicle_capacities[new_cargo_type] += amount;
		CargoType mail = GetCargoTypeByLabel(CT_MAIL);
		if (IsValidCargoType(mail)) _returned_vehicle_capacities[mail] += mail_capacity;

		if (!refittable) continue;

		/* Restore the original cargo type */
		v->cargo_type = temp_cargo_type;
		v->cargo_subtype = temp_subtype;

		bool auto_refit_allowed;
		CommandCost refit_cost = GetRefitCost(v, v->engine_type, new_cargo_type, actual_subtype, &auto_refit_allowed);
		if (auto_refit && !flags.Test(DoCommandFlag::QueryCost) && !auto_refit_allowed) {
			/* Sorry, auto-refitting not allowed, subtract the cargo amount again from the total.
			 * When querying cost/capacity (for example in order refit GUI), we always assume 'allowed'.
			 * It is not predictable. */
			total_capacity -= amount;
			total_mail_capacity -= mail_capacity;

			if (v->cargo_type == new_cargo_type) {
				/* Add the old capacity nevertheless, if the cargo matches */
				total_capacity += v->cargo_cap;
				if (v->type == VehicleType::Aircraft) total_mail_capacity += v->Next()->cargo_cap;
			}
			continue;
		}
		cost.AddCost(std::move(refit_cost));

		/* Record the refitting.
		 * Do not execute the refitting immediately, so DetermineCapacity and GetRefitCost do the same in test and exec run.
		 * (weird NewGRFs)
		 * Note:
		 *  - If the capacity of vehicles depends on other vehicles in the chain, the actual capacity is
		 *    set after RefitVehicle() via ConsistChanged() and friends. The estimation via _returned_refit_capacity will be wrong.
		 *  - We have to call the refit cost callback with the pre-refit configuration of the chain because we want refit and
		 *    autorefit to behave the same, and we need its result for auto_refit_allowed.
		 */
		refit_result.emplace_back(v, amount, mail_capacity, actual_subtype);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		/* Store the result */
		for (RefitResult &result : refit_result) {
			Vehicle *u = result.v;
			u->refit_cap = (u->cargo_type == new_cargo_type) ? std::min<uint16_t>(result.capacity, u->refit_cap) : 0;
			if (u->cargo.TotalCount() > u->refit_cap) u->cargo.Truncate(u->cargo.TotalCount() - u->refit_cap);
			u->cargo_type = new_cargo_type;
			u->cargo_cap = result.capacity;
			u->cargo_subtype = result.subtype;
			if (u->type == VehicleType::Aircraft) {
				Vehicle *w = u->Next();
				assert(w != nullptr);
				w->refit_cap = std::min<uint16_t>(w->refit_cap, result.mail_capacity);
				w->cargo_cap = result.mail_capacity;
				if (w->cargo.TotalCount() > w->refit_cap) w->cargo.Truncate(w->cargo.TotalCount() - w->refit_cap);
			}
		}
	}

	refit_result.clear();
	_returned_refit_capacity = total_capacity;
	_returned_mail_refit_capacity = total_mail_capacity;
	return cost;
}

/**
 * Refits a vehicle to the specified cargo type.
 * @param flags type of operation
 * @param veh_id vehicle ID to refit
 * @param new_cargo_type New cargo type to refit to.
 * @param new_subtype New cargo subtype to refit to. 0xFF means to try keeping the same subtype according to GetBestFittingSubType().
 * @param auto_refit Automatic refitting.
 * @param only_this Refit only this vehicle. Used only for cloning vehicles.
 * @param num_vehicles Number of vehicles to refit (not counting articulated parts). Zero means all vehicles.
 *                     Only used if "refit only this vehicle" is false.
 * @return the cost of this operation or an error
 */
CommandCost CmdRefitVehicle(DoCommandFlags flags, VehicleID veh_id, CargoType new_cid, uint8_t new_subtype, bool auto_refit, bool only_this, uint8_t num_vehicles)
{
	Vehicle *v = Vehicle::GetIfValid(veh_id);
	if (v == nullptr) return CMD_ERROR;

	/* Don't allow disasters and sparks and such to be refitted.
	 * We cannot check for IsPrimaryVehicle as autoreplace also refits in free wagon chains. */
	if (!IsCompanyBuildableVehicleType(v->type)) return CMD_ERROR;
	const Vehicle *primary = v->Primary();
	const bool external_refit = auto_refit && primary->GetExternalTripPhase() == ExternalTripPhase::Stopped &&
			primary->external_arrival_handled && primary->current_order.HasExternalCargoPolicy() &&
			primary->current_order.IsRefit() && primary->current_order.GetLoadType() != OrderLoadType::NoLoad &&
			(primary->current_order.IsAutoRefit() || primary->current_order.GetRefitCargo() == new_cid);
	if (v->IsInExternalTrip() && !external_refit) return CommandCost(STR_EXTERNAL_TRIP_LOCKED);

	Vehicle *front = v->First();

	bool is_virtual_train = v->type == VehicleType::Train && Train::From(front)->IsVirtual();
	bool free_wagon = v->type == VehicleType::Train && Train::From(front)->IsFreeWagon(); // used by autoreplace/renew

	if (is_virtual_train) {
		CommandCost ret = CheckOwnership(front->owner);
		if (ret.Failed()) return ret;
	} else {
		CommandCost ret = CheckVehicleControlAllowed(v);
		if (ret.Failed()) return ret;
	}

	/* Don't allow shadows and such to be refitted. */
	if (v != front && (v->type == VehicleType::Aircraft)) return CMD_ERROR;

	/* Allow auto-refitting only during loading and normal refitting only in a depot. */
	if (!is_virtual_train) {
		if (!flags.Test(DoCommandFlag::QueryCost) && // used by the refit GUI, including the order refit GUI.
				!free_wagon && // used by autoreplace/renew
				/* The current order is primary-hosted (see #ProcessOrders), while front is the
				 * physical chain head, which is not the primary when the engine is not at the head
				 * of the consist. Asking the head would report a stale order and reject a refit which
				 * is perfectly legal here; the physical caches further down do need the head. */
				(!auto_refit || (!front->Primary()->current_order.IsType(OT_LOADING) && !external_refit)) && // refit inside stations
				!front->IsStoppedInDepot()) { // refit inside depots
			return CommandCost(STR_ERROR_TRAIN_MUST_BE_STOPPED_INSIDE_DEPOT + to_underlying(front->type));
		}
	}

	if (front->vehstatus.Test(VehState::Crashed)) return CommandCost(STR_ERROR_VEHICLE_IS_DESTROYED);

	/* Check cargo */
	if (new_cid >= NUM_CARGO) return CMD_ERROR;

	/* For aircraft there is always only one. */
	only_this |= front->type == VehicleType::Aircraft || (front->type == VehicleType::Ship && num_vehicles == 1);

	CommandCost cost = RefitVehicle(v, only_this, num_vehicles, new_cid, new_subtype, flags, auto_refit);
	if (is_virtual_train && !flags.Test(DoCommandFlag::QueryCost)) cost.MultiplyCost(0);

	if (flags.Test(DoCommandFlag::Execute)) {
		/* Update the cached variables */
		switch (v->type) {
			case VehicleType::Train:
				Train::From(front)->ConsistChanged(auto_refit ? CCF_AUTOREFIT : CCF_REFIT);
				break;
			case VehicleType::Road:
				RoadVehUpdateCache(RoadVehicle::From(front), auto_refit);
				if (_settings_game.vehicle.roadveh_acceleration_model != AccelerationModel::Original) RoadVehicle::From(front)->CargoChanged();
				break;

			case VehicleType::Ship:
				v->InvalidateNewGRFCacheOfChain();
				Ship::From(front)->UpdateCache();
				break;

			case VehicleType::Aircraft:
				v->InvalidateNewGRFCacheOfChain();
				UpdateAircraftCache(Aircraft::From(v), true);
				break;

			default: NOT_REACHED();
		}
		front->MarkDirty();

		if (!free_wagon) {
			InvalidateWindowData(WindowClass::VehicleDetails, front->index);
			InvalidateVehicleListWindows(v->type);
		}
		/* virtual vehicles get their cargo changed by the TemplateCreateWindow, so set this dirty instead of a depot window */
		if (HasBit(front->subtype, GVSF_VIRTUAL)) {
			SetWindowClassesDirty(WindowClass::TemplateReplacementCreateTemplate);
		} else {
			SetWindowDirty(WindowClass::VehicleDepot, VehicleDepotWindowNumber(front));
		}
	} else {
		/* Always invalidate the cache; querycost might have filled it. */
		v->InvalidateNewGRFCacheOfChain();
	}

	return cost;
}

/**
 * Evaluate the CBID_VEHICLE_START_STOP_CHECK NewGRF callback for a consist.
 * The callback is evaluated on the primary vehicle, so for hypothetical
 * couple/decouple results this must be the would-be front engine.
 * @param v the (would-be) primary vehicle of the consist
 * @return failed when the NewGRF forbids starting/stopping the consist
 */
CommandCost CheckVehicleStartStopCallback(const Vehicle *v)
{
	/* Check if this vehicle can be started/stopped. Failure means 'allow'. */
	uint16_t callback = GetVehicleCallback(CBID_VEHICLE_START_STOP_CHECK, 0, 0, v->engine_type, v);
	StringID error = STR_NULL;
	if (callback != CALLBACK_FAILED) {
		if (v->GetGRF()->grf_version < 8) {
			/* 8 bit result 0xFF means 'allow' */
			if (callback < 0x400 && GB(callback, 0, 8) != 0xFF) error = GetGRFStringID(v->GetGRF(), GRFSTR_MISC_GRF_TEXT + callback);
		} else {
			if (callback < 0x400) {
				error = GetGRFStringID(v->GetGRF(), GRFSTR_MISC_GRF_TEXT + callback);
			} else {
				switch (callback) {
					case 0x400: // allow
						break;

					case 0x40F:
						error = GetGRFStringID(v->GetGRFID(), static_cast<GRFStringID>(GetRegister(0x100)));
						break;

					default: // unknown reason -> disallow
						error = STR_ERROR_INCOMPATIBLE_RAIL_TYPES;
						break;
				}
			}
		}
	}
	if (error != STR_NULL) return CommandCost(error);
	return CommandCost();
}

/**
 * Start/Stop a vehicle
 * @param flags type of operation
 * @param veh_id vehicle to start/stop, don't forget to change CcStartStopVehicle if you modify this!
 * @param evaluate_startstop_cb Shall the start/stop newgrf callback be evaluated (only valid with DoCommandFlag::AutoReplace for network safety)
 * @return the cost of this operation or an error
 */
CommandCost CmdStartStopVehicle(DoCommandFlags flags, VehicleID veh_id, bool evaluate_startstop_cb)
{
	/* Disable the effect of evaluate_startstop_cb, when DoCommandFlag::AutoReplace is not set */
	if (!flags.Test(DoCommandFlag::AutoReplace)) evaluate_startstop_cb = true;

	Vehicle *v = Vehicle::GetIfValid(veh_id);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;
	if (v->IsInExternalTrip()) return CommandCost(STR_EXTERNAL_TRIP_LOCKED);

	CommandCost ret = CheckVehicleControlAllowed(v);
	if (ret.Failed()) return ret;

	if (v->vehstatus.Test(VehState::Crashed)) return CommandCost(STR_ERROR_VEHICLE_IS_DESTROYED);

	switch (v->type) {
		case VehicleType::Train:
			if (v->vehstatus.Test(VehState::Stopped) && Train::From(v)->gcache.cached_power == 0 && !Train::From(v)->IsFrontWagon()) return CommandCost(STR_ERROR_TRAIN_START_NO_POWER);
			break;

		case VehicleType::Ship:
		case VehicleType::Road:
			break;

		case VehicleType::Aircraft: {
			Aircraft *a = Aircraft::From(v);
			/* cannot stop airplane when in flight, or when taking off / landing */
			if (a->IsAircraftFlying()) return CommandCost(STR_ERROR_AIRCRAFT_IS_IN_FLIGHT);
			break;
		}

		default: return CMD_ERROR;
	}

	if (evaluate_startstop_cb) {
		CommandCost ret_cb = CheckVehicleStartStopCallback(v);
		if (ret_cb.Failed()) return ret_cb;
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		if (v->IsStoppedInDepot() && !flags.Test(DoCommandFlag::AutoReplace)) DeleteVehicleNews(veh_id, AdviceType::VehicleWaiting);

		v->StopSeparation();

		v->vehstatus.Flip(VehState::Stopped);
		if (v->type == VehicleType::Road) {
			if (!RoadVehicle::From(v)->IsRoadVehicleOnLevelCrossing()) v->cur_speed = 0;
		} else if (v->type != VehicleType::Train) {
			v->cur_speed = 0; // trains can stop 'slowly'
		}
		if (v->type == VehicleType::Aircraft && v->vehstatus.Test(VehState::Stopped)) StopAircraftTaxiTraffic(Aircraft::From(v));
		if (v->type == VehicleType::Train && !v->vehstatus.Test(VehState::Stopped) && v->cur_speed == 0 && Train::From(v)->lookahead != nullptr) {
			/* Starting train from stationary with a lookahead, refresh it */
			Train::From(v)->lookahead.reset();
			FillTrainReservationLookAhead(Train::From(v));
		}

		/* Unbunching data is no longer valid. */
		v->ResetDepotUnbunching();

		/* Prevent any attempt to update timetable for current order if now stopped in depot. */
		if (v->IsStoppedInDepot() && !flags.Test(DoCommandFlag::AutoReplace)) {
			v->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
		}

		v->MarkDirty();
		SetWindowWidgetDirty(WindowClass::VehicleView, v->index, WID_VV_START_STOP);
		if (v->type == VehicleType::Train && Train::From(v->GetMovingFront())->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
			InvalidateVehicleDepotWindow(v->GetMovingFront());
		} else {
			SetWindowDirty(WindowClass::VehicleDepot, v->GetMovingFront()->tile.base());
		}
		DirtyVehicleListWindowForVehicle(v);
		InvalidateWindowData(WindowClass::VehicleView, v->index);
	}
	return CommandCost();
}

static CommandCost StartStopVehicleList(DoCommandFlags flags, const VehicleList &list, bool do_start, bool vehicle_list_window)
{
	for (const Vehicle *v : list) {
		if (v->vehstatus.Test(VehState::Stopped) != do_start) continue;

		if (!vehicle_list_window && !v->IsChainInDepot()) continue;

		/* Just try and don't care if some vehicle's can't be stopped. */
		Command<Commands::StartStopVehicle>::Do(flags, v->index, false);
	}

	return CommandCost();
}

/**
 * Starts or stops a lot of vehicles
 * @param flags for command type
 * @param tile Tile of the depot where the vehicles are started/stopped (only used for depots)
 * @param do_start set = start vehicles, unset = stop vehicles
 * @param vehicle_list_window if set, then it's a vehicle list window, not a depot and Tile is ignored in this case
 * @param vli VehicleListIdentifier
 * @param cid Cargo filter (or CargoFilterCriteria::CF_ANY) (only used for vehicle list windows)
 * @return the cost of this operation or an error
 */
CommandCost CmdMassStartStopVehicle(DoCommandFlags flags, TileIndex tile, bool do_start, bool vehicle_list_window, VehicleListIdentifier vli, CargoType cargo_filter)
{
	VehicleList list;

	if (!IsCompanyBuildableVehicleType(vli.vtype)) return CMD_ERROR;

	if (vehicle_list_window) {
		if (!GenerateVehicleSortList(&list, vli, cargo_filter)) return CMD_ERROR;
	} else {
		if (!IsDepotTile(tile)) return CMD_ERROR;
		/* Get the list of vehicles in the depot */
		BuildDepotVehicleList(vli.vtype, tile, &list, nullptr);
	}

	return StartStopVehicleList(flags, list, do_start, vehicle_list_window);
}

CommandCost CmdBuriedDepotStartStop(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop, bool do_start)
{
	const auto *depot = FindBuriedRailDepot(tile, level);
	if (depot == nullptr || depot->index != workshop || !IsInfraUsageAllowed(VehicleType::Train, _current_company, GetDepotOwner(*depot))) return CMD_ERROR;
	const auto identity = ResolveRailDepotIdentity(tile, level);
	if (!identity) return CMD_ERROR;
	VehicleList list;
	BuildRailDepotVehicleList(*identity, &list, nullptr);
	return StartStopVehicleList(flags, list, do_start, false);
}

CommandCost CmdBuriedRoadDepotStartStop(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop, bool do_start)
{
	const auto *depot = FindBuriedRoadDepot(tile, level);
	if (depot == nullptr || depot->index != workshop || !IsInfraUsageAllowed(VehicleType::Road, _current_company, GetDepotOwner(*depot))) return CMD_ERROR;
	VehicleList list;
	BuildBuriedDepotVehicleList(*depot, &list, nullptr);
	return StartStopVehicleList(flags, list, do_start, false);
}

static CommandCost SellDepotVehicleList(DoCommandFlags flags, const VehicleList &list)
{
	CommandCost cost(ExpensesType::NewVehicles);
	/* Capture IDs before deletion; each entry represents a whole physical chain. */
	std::vector<VehicleID> ids;
	for (const Vehicle *v : list) {
		const Vehicle *head = v->type == VehicleType::Train ? v->First() : v;
		if (std::find(ids.begin(), ids.end(), head->index) == ids.end()) ids.push_back(head->index);
	}
	CommandCost last_error = CMD_ERROR;
	bool had_success = false;
	for (VehicleID id : ids) {
		const Vehicle *v = Vehicle::GetIfValid(id);
		if (v == nullptr || v->owner != _current_company) continue;
		CommandCost ret = Command<Commands::SellVehicle>::Do(flags, v->tile, v->index, SellVehicleFlags::SellChain, ClientID::Invalid);
		if (ret.Succeeded()) {
			cost.AddCost(ret.GetCost());
			had_success = true;
		} else {
			last_error = std::move(ret);
		}
	}

	return had_success ? cost : last_error;
}

/**
 * Sells all vehicles in a depot
 * @param flags type of operation
 * @param tile Tile of the depot where the depot is
 * @param vehicle_type Vehicle type
 * @return the cost of this operation or an error
 */
CommandCost CmdDepotSellAllVehicles(DoCommandFlags flags, TileIndex tile, VehicleType vehicle_type)
{
	VehicleList list;

	if (!IsCompanyBuildableVehicleType(vehicle_type)) return CMD_ERROR;
	if (!IsDepotTile(tile)) return CMD_ERROR;

	/* Get the list of vehicles in the depot */
	BuildDepotVehicleList(vehicle_type, tile, &list, &list);

	return SellDepotVehicleList(flags, list);
}

CommandCost CmdBuriedDepotSellAll(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop)
{
	const auto *depot = FindBuriedRailDepot(tile, level);
	if (depot == nullptr || depot->index != workshop || !IsInfraUsageAllowed(VehicleType::Train, _current_company, GetDepotOwner(*depot))) return CMD_ERROR;
	const auto identity = ResolveRailDepotIdentity(tile, level);
	if (!identity) return CMD_ERROR;
	VehicleList list;
	BuildRailDepotVehicleList(*identity, &list, &list);
	return SellDepotVehicleList(flags, list);
}

CommandCost CmdBuriedRoadDepotSellAll(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop)
{
	const auto *depot = FindBuriedRoadDepot(tile, level);
	if (depot == nullptr || depot->index != workshop || !IsInfraUsageAllowed(VehicleType::Road, _current_company, GetDepotOwner(*depot))) return CMD_ERROR;
	VehicleList list;
	BuildBuriedDepotVehicleList(*depot, &list, &list);
	return SellDepotVehicleList(flags, list);
}

static CommandCost AutoreplaceDepotList(DoCommandFlags flags, const VehicleList &list)
{
	CommandCost cost(ExpensesType::NewVehicles);
	/* A template may consume another row as a donor. Re-resolve each
	 * original ID before processing it, never follow a stale pointer. */
	std::vector<VehicleID> ids;
	for (const Vehicle *v : list) ids.push_back(v->index);
	for (VehicleID id : ids) {
		const Vehicle *v = Vehicle::GetIfValid(id);
		if (v == nullptr || v->owner != _current_company || (!v->IsPrimaryVehicle() && !(v->type == VehicleType::Train && Train::From(v)->First()->IsFreeWagon()))) continue;
		/* Ensure that the vehicle completely in the depot */
		if (!v->IsChainInDepot()) continue;

		if (v->type == VehicleType::Train) {
			CommandCost ret = Command<Commands::TemplateReplaceVehicle>::Do(flags, v->index);
			if (ret.Succeeded()) cost.AddCost(ret.GetCost());
			if (auto result_v = ret.GetResultData<VehicleID>(); result_v.has_value()) {
				v = Vehicle::Get(*result_v);
			}
		}

		CommandCost ret = Command<Commands::AutoreplaceVehicle>::Do(flags, v->index, false);

		if (ret.Succeeded()) cost.AddCost(ret.GetCost());
	}
	return cost;
}

CommandCost CmdBuriedDepotMassAutoReplace(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop)
{
	const auto *depot = FindBuriedRailDepot(tile, level);
	if (depot == nullptr || depot->index != workshop || !IsInfraUsageAllowed(VehicleType::Train, _current_company, GetDepotOwner(*depot))) return CMD_ERROR;
	const auto identity = ResolveRailDepotIdentity(tile, level);
	if (!identity) return CMD_ERROR;
	VehicleList list;
	BuildRailDepotVehicleList(*identity, &list, &list, true);
	return AutoreplaceDepotList(flags, list);
}

CommandCost CmdBuriedRoadDepotMassAutoReplace(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop)
{
	const auto *depot = FindBuriedRoadDepot(tile, level);
	if (depot == nullptr || depot->index != workshop || !IsInfraUsageAllowed(VehicleType::Road, _current_company, GetDepotOwner(*depot))) return CMD_ERROR;
	VehicleList list;
	BuildBuriedDepotVehicleList(*depot, &list, &list, true);
	return AutoreplaceDepotList(flags, list);
}

/**
 * Autoreplace all vehicles in the depot
 * @param flags type of operation
 * @param tile Tile of the depot where the vehicles are
 * @param vehicle_type Type of vehicle
 * @return the cost of this operation or an error
 */
CommandCost CmdDepotMassAutoReplace(DoCommandFlags flags, TileIndex tile, VehicleType vehicle_type)
{
	VehicleList list;

	if (!IsCompanyBuildableVehicleType(vehicle_type)) return CMD_ERROR;
	if (!IsDepotTile(tile) || !IsInfraUsageAllowed(vehicle_type, _current_company, GetTileOwner(tile))) return CMD_ERROR;

	/* Get the list of vehicles in the depot */
	BuildDepotVehicleList(vehicle_type, tile, &list, &list, true);
	return AutoreplaceDepotList(flags, list);
}

/**
 * Test if a name is unique among vehicle names.
 * @param name Name to test.
 * @return True if the name is unique.
 */
bool IsUniqueVehicleName(std::string_view name)
{
	for (const Vehicle *v : Vehicle::Iterate()) {
		if (!v->name.empty() && v->name == name) return false;
	}

	return true;
}

/**
 * Clone the custom name of a vehicle, adding or incrementing a number.
 * @param src Source vehicle, with a custom name.
 * @param dst Destination vehicle.
 */
static void CloneVehicleName(const Vehicle *src, Vehicle *dst)
{
	std::string new_name = src->name.c_str();

	if (!std::isdigit(*new_name.rbegin())) {
		// No digit at the end, so start at number 1 (this will get incremented to 2)
		new_name += " 1";
	}

	int max_iterations = 1000;
	do {
		size_t pos = new_name.length() - 1;
		// Handle any carrying
		for (; pos != std::string::npos && new_name[pos] == '9'; --pos) {
			new_name[pos] = '0';
		}

		if (pos != std::string::npos && std::isdigit(new_name[pos])) {
			++new_name[pos];
		} else {
			new_name[++pos] = '1';
			new_name.push_back('0');
		}
		--max_iterations;
	} while(max_iterations > 0 && !IsUniqueVehicleName(new_name));

	if (max_iterations > 0) {
		dst->name = new_name;
	}

	/* All done. If we didn't find a name, it'll just use its default. */
}

/**
 * Change a flag of a template vehicle.
 * @param flags type of operation
 * @param template_id the template vehicle's index
 * @param change_flag the flag to change
 * @param set whether to set or clear the flag
 * @return the cost of this operation or an error
 */
CommandCost CmdChangeFlagTemplateReplace(DoCommandFlags flags, TemplateID template_id, TemplateReplacementFlag change_flag, bool set)
{
	TemplateVehicle *tv = TemplateVehicle::GetIfValid(template_id);

	if (tv == nullptr) return CMD_ERROR;
	CommandCost ret = CheckOwnership(tv->owner);
	if (ret.Failed()) return ret;

	switch (change_flag) {
		case TemplateReplacementFlag::ReuseDepotVehicles:
		case TemplateReplacementFlag::KeepRemaining:
		case TemplateReplacementFlag::RefitAsTemplate:
		case TemplateReplacementFlag::ReplaceOldOnly:
			break;

		default:
			return CMD_ERROR;
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		switch (change_flag) {
			case TemplateReplacementFlag::ReuseDepotVehicles:
				if (tv->IsSetReuseDepotVehicles() != set) {
					tv->SetReuseDepotVehicles(set);
				}
				break;

			case TemplateReplacementFlag::KeepRemaining:
				if (tv->IsSetKeepRemainingVehicles() != set) {
					tv->SetKeepRemainingVehicles(set);
				}
				break;

			case TemplateReplacementFlag::RefitAsTemplate:
				if (tv->IsSetRefitAsTemplate() != set) {
					tv->SetRefitAsTemplate(set);
					MarkTrainsUsingTemplateAsPendingTemplateReplacement(tv);
				}
				break;

			case TemplateReplacementFlag::ReplaceOldOnly:
				if (tv->IsReplaceOldOnly() != set) {
					tv->SetReplaceOldOnly(set);
					MarkTrainsUsingTemplateAsPendingTemplateReplacement(tv);
				}
				break;

			default:
				return CMD_ERROR;
		}
		InvalidateWindowClassesData(WindowClass::TemplateReplacementGuiMain);
	}

	return CommandCost();
}

/**
 * Rename a template vehicle.
 * @param flags type of operation
 * @param template_id the template vehicle's index
 * @param name new name
 * @return the cost of this operation or an error
 */
CommandCost CmdRenameTemplateReplace(DoCommandFlags flags, TemplateID template_id, const std::string &name)
{
	TemplateVehicle *template_vehicle = TemplateVehicle::GetIfValid(template_id);

	if (template_vehicle == nullptr) return CMD_ERROR;
	CommandCost ret = CheckOwnership(template_vehicle->owner);
	if (ret.Failed()) return ret;

	bool reset = name.empty();

	if (!reset) {
		if (Utf8StringLength(name) >= MAX_LENGTH_GROUP_NAME_CHARS) return CMD_ERROR;
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		/* Assign the new one */
		if (reset) {
			template_vehicle->name.clear();
		} else {
			template_vehicle->name = name;
		}

		InvalidateWindowClassesData(WindowClass::TemplateReplacementGuiMain);
	}

	return CommandCost();
}

/**
 * Create a virtual train from a template vehicle.
 * @param flags type of operation
 * @param template_id template ID
 * @param client client ID
 * @return the cost of this operation or an error
 */
CommandCost CmdVirtualTrainFromTemplate(DoCommandFlags flags, TemplateID template_id, ClientID client)
{
	TemplateVehicle *tv = TemplateVehicle::GetIfValid(template_id);

	if (tv == nullptr) return CMD_ERROR;
	CommandCost ret = CheckOwnership(tv->owner);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		StringID err = INVALID_STRING_ID;
		Train *train = VirtualTrainFromTemplateVehicle(tv, err, client);

		if (train == nullptr) {
			return CommandCost(err);
		}

		CommandCost cost;
		cost.SetResultData(train->index);
		return cost;
	}

	return CommandCost();
}

/** Purchased identity, including both halves of a dual-headed purchase. */
static const Train *SourceUnitMain(const Train *part)
{
	if (part->IsRearDualheaded() && part->other_multiheaded_part != nullptr) return part->other_multiheaded_part;
	return Train::From(part->GetUnitMain());
}

static const TemplateVehicle *SourceUnitMain(const TemplateVehicle *part) { return part->GetUnitMain(); }
static bool SourcePartReversed(const Train *part) { return part->flags.Test(VehicleRailFlag::Flipped); }
static bool SourcePartReversed(const TemplateVehicle *part) { return HasBit(part->ctrl_flags, TVCF_REVERSED); }
static bool CopyBuildReversedAllowed(const Train *source, Train *main)
{
	return !TestVehicleBuildProbability(source, BuildProbabilityType::Reversed).has_value() &&
		!TestVehicleBuildProbability(main, BuildProbabilityType::Reversed).has_value();
}
static bool CopyBuildReversedAllowed(const TemplateVehicle *, Train *) { return true; }

template <typename T>
static std::vector<const T *> SourcePurchasedUnits(const T *head)
{
	std::vector<const T *> units;
	if (head == nullptr || head->First() == nullptr) return units;
	const T *root = head->First();
	std::vector<const T *> members;
	for (const T *part = root; part != nullptr; part = part->Next()) members.push_back(part);
	for (const T *part : members) {
		const T *main = SourceUnitMain(part);
		/* Reject unresolved/orphan parts and references outside this physical
		 * chain before buying anything, including in release builds. */
		if (main == nullptr || std::find(members.begin(), members.end(), main) == members.end() ||
				main->First() != root || main->IsArticulatedPart() || main->IsRearDualheaded() || SourceUnitMain(main) != main) return {};
		if (std::find(units.begin(), units.end(), main) == units.end()) units.push_back(main);
	}
	return units;
}

/** Callback ordinals are base first, followed by articulated members. Physical
 * order can be the reverse; the rear dual half has its own role, not an ordinal. */
template <typename T>
static std::vector<const T *> CanonicalSourceMembers(const T *main)
{
	std::vector<const T *> members;
	for (const T *part = main->First(); part != nullptr; part = part->Next()) {
		if (SourceUnitMain(part) == main && !part->IsRearDualheaded()) members.push_back(part);
	}
	if (!members.empty() && members.front() != main) std::reverse(members.begin(), members.end());
	return members;
}

template <typename T>
struct ClonedTrainUnit {
	const T *source;
	Train *main;
	std::vector<Train *> members; // canonical ordinal order, rear dual half excluded
};

template <typename T>
static std::optional<ClonedTrainUnit<T>> MapClonedTrainUnit(const T *source, Train *main, std::vector<std::pair<const T *, Train *>> &mapping, bool virtual_train)
{
	if (source == nullptr || main == nullptr) return std::nullopt;
	main = Train::From(main->GetUnitMain());
	if (main == nullptr || main->IsArticulatedPart() || main->IsRearDualheaded()) return std::nullopt;
	ClonedTrainUnit<T> unit{source, main, {}};
	const auto old_members = CanonicalSourceMembers(source);
	if (old_members.empty() || old_members.front() != source) return std::nullopt;
	for (const Train *part : CanonicalSourceMembers(main)) unit.members.push_back(const_cast<Train *>(part));
	if (unit.members.empty() || unit.members.front() != main) return std::nullopt;
	for (size_t ordinal = 0; ordinal < unit.members.size(); ordinal++) {
		/* Extra callback parts inherit from this unit's final ordinal, never
		 * consume the first member of the following purchase. */
		const T *old = old_members[std::min(ordinal, old_members.size() - 1)];
		Train *part = unit.members[ordinal];
		mapping.emplace_back(old, part);
		if (virtual_train) {
			part->cargo_type = old->cargo_type;
			part->cargo_subtype = old->cargo_subtype;
			part->flags.Set(VehicleRailFlag::Flipped, SourcePartReversed(old));
		} else if (CopyBuildReversedAllowed(source, main)) {
			part->flags.Set(VehicleRailFlag::Flipped, SourcePartReversed(old));
		}
	}
	if (main->IsMultiheaded() && main->other_multiheaded_part != nullptr) {
		for (const T *old = source->First(); old != nullptr; old = old->Next()) {
			if (SourceUnitMain(old) != source || !old->IsRearDualheaded()) continue;
			Train *rear = main->other_multiheaded_part;
			mapping.emplace_back(old, rear);
			if (virtual_train) {
				rear->cargo_type = old->cargo_type;
				rear->cargo_subtype = old->cargo_subtype;
				rear->flags.Set(VehicleRailFlag::Flipped, SourcePartReversed(old));
			} else if (CopyBuildReversedAllowed(old, rear)) {
				rear->flags.Set(VehicleRailFlag::Flipped, SourcePartReversed(old));
			}
			break;
		}
	}
	return unit;
}

template <typename T>
static std::vector<Train *> ClonedTrainLayout(const T *source, const std::vector<ClonedTrainUnit<T>> &units)
{
	std::vector<Train *> layout;
	std::vector<const T *> emitted;
	for (const T *part = source->First(); part != nullptr; part = part->Next()) {
		const T *main = SourceUnitMain(part);
		auto unit = std::find_if(units.begin(), units.end(), [main](const auto &u) { return u.source == main; });
		if (unit == units.end()) return {};
		if (part->IsRearDualheaded()) {
			if (unit->main->other_multiheaded_part != nullptr) layout.push_back(unit->main->other_multiheaded_part);
		} else if (std::find(emitted.begin(), emitted.end(), main) == emitted.end()) {
			emitted.push_back(main);
			if (part == main) {
				layout.insert(layout.end(), unit->members.begin(), unit->members.end());
			} else {
				layout.insert(layout.end(), unit->members.rbegin(), unit->members.rend());
			}
		}
	}
	return layout;
}

/** Reuse the same physical-token layout algorithm for active replacement. */
CommandCost BuildTemplateTrainLayout(const TemplateVehicle *tv, const TemplateTrainMapping &bindings, std::vector<Train *> &members)
{
	members.clear();
	if (tv == nullptr) return CMD_ERROR;
	auto purchased = SourcePurchasedUnits(tv);
	if (purchased.empty() || bindings.size() != purchased.size()) return CMD_ERROR;
	std::vector<ClonedTrainUnit<TemplateVehicle>> units;
	std::vector<Train *> seen;
	for (const TemplateVehicle *source : purchased) {
		auto binding = std::find_if(bindings.begin(), bindings.end(), [source](const auto &b) { return b.first == source; });
		if (binding == bindings.end() || binding->second == nullptr) return CMD_ERROR;
		Train *main = binding->second;
		if (main->IsArticulatedPart() || main->IsRearDualheaded() || main->GetUnitMain() != main || main->engine_type != source->engine_type || std::find(seen.begin(), seen.end(), main) != seen.end()) return CMD_ERROR;
		seen.push_back(main);
		ClonedTrainUnit<TemplateVehicle> unit{source, main, {}};
		for (const Train *part : CanonicalSourceMembers(main)) unit.members.push_back(const_cast<Train *>(part));
		if (unit.members.empty()) return CMD_ERROR;
		units.push_back(std::move(unit));
	}
	members = ClonedTrainLayout(tv, units);
	if (members.empty()) return CMD_ERROR;
	std::vector<Train *> unique;
	for (Train *part : members) {
		if (part == nullptr || std::find(unique.begin(), unique.end(), part) != unique.end()) { members.clear(); return CMD_ERROR; }
		unique.push_back(part);
	}
	for (const auto &unit : units) {
		if (unit.main->IsMultiheaded() && (unit.main->other_multiheaded_part == nullptr || std::find(unique.begin(), unique.end(), unit.main->other_multiheaded_part) == unique.end())) { members.clear(); return CMD_ERROR; }
	}
	return CommandCost();
}

/** Cleanup by live physical roots: native moves may have joined or split units. */
static void DeleteNewTrainUnits(const std::vector<VehicleID> &ids, DoCommandFlags flags, bool virtual_train)
{
	std::vector<VehicleID> roots;
	for (VehicleID id : ids) {
		Train *unit = Train::GetIfValid(id);
		if (unit == nullptr) continue;
		VehicleID root = unit->First()->index;
		if (std::find(roots.begin(), roots.end(), root) == roots.end()) roots.push_back(root);
	}
	for (VehicleID root : roots) {
		Train *head = Train::GetIfValid(root);
		if (head == nullptr) continue;
		std::vector<Train *> members;
		bool only_new = true;
		for (Train *part = head->First(); part != nullptr; part = part->Next()) {
			members.push_back(part);
			only_new &= std::find(ids.begin(), ids.end(), part->index) != ids.end();
		}
		/* Never let failure cleanup sell an existing depot vehicle, even if a
		 * preceding native operation unexpectedly attached it to a new unit. */
		if (!only_new || members.empty()) continue;
		if (virtual_train) {
			CmdDeleteVirtualTrain(flags, root);
			continue;
		}
		if (head->IsRearDualheaded() || head->GetUnitChainFront()->IsRearDualheaded()) {
			Train *primary = head->Primary();
			auto front = std::find_if(members.begin(), members.end(), [](Train *part) {
				return !part->IsRearDualheaded() && !part->IsArticulatedPart() && part->GetUnitMain() == part;
			});
			if (front == members.end()) continue;
			/* The entire new chain is being discarded. Rotate its physical
			 * members without attachment callbacks or native world movement;
			 * CmdSellRailWagon rejects a rear dual half as its sale anchor. */
			std::rotate(members.begin(), front, members.end());
			for (size_t i = 0; i < members.size(); i++) {
				members[i]->SetNextRaw(i + 1 < members.size() ? members[i + 1] : nullptr);
				members[i]->SetPreviousRaw(i > 0 ? members[i - 1] : nullptr);
				members[i]->SetFirst(members.front());
				members[i]->SetLast(members.back());
			}
			head = members.front();
			BindTrainPrimary(head, primary);
		}
		DoCommandFlags cleanup_flags = flags;
		cleanup_flags.Set(DoCommandFlag::AutoReplace);
		Command<Commands::SellVehicle>::Do(cleanup_flags, head->tile, head->index, SellVehicleFlags::SellChain, ClientID::Invalid);
	}
}

template <typename T>
static Train *BuildVirtualTrainFromSource(const T *source, const T *source_primary, StringID &err, ClientID user,
		std::vector<std::pair<const T *, Train *>> *output_mapping = nullptr)
{
	auto purchased = SourcePurchasedUnits(source);
	if (purchased.empty()) { err = STR_ERROR_CAN_T_BUY_TRAIN; return nullptr; }
	std::vector<ClonedTrainUnit<T>> units;
	std::vector<std::pair<const T *, Train *>> mapping;
	std::vector<VehicleID> built;
	Train *tail = nullptr;
	Train *primary = nullptr;
	for (const T *src : purchased) {
		Train *main = BuildVirtualRailVehicle(src->engine_type, err, user, true);
		if (main == nullptr) { DeleteNewTrainUnits(built, DoCommandFlag::Execute, true); return nullptr; }
		for (Train *part = main->First(); part != nullptr; part = part->Next()) {
			if (SourceUnitMain(part) == main) built.push_back(part->index);
		}
		auto unit = MapClonedTrainUnit(src, main, mapping, true);
		if (!unit.has_value()) { DeleteNewTrainUnits(built, DoCommandFlag::Execute, true); err = STR_ERROR_CAN_T_BUY_TRAIN; return nullptr; }
		units.push_back(std::move(*unit));
		if (source_primary != nullptr && src == SourceUnitMain(source_primary)) {
			for (const auto &[old, member] : mapping) if (old == source_primary && primary == nullptr) primary = member;
			if (primary == nullptr) primary = main;
		}
		if (tail != nullptr) {
			CommandCost result = CmdMoveRailVehicle({DoCommandFlag::Execute, DoCommandFlag::AutoReplace}, main->index, tail->index, MoveRailVehicleFlags::Virtual | MoveRailVehicleFlags::MoveChain);
			if (result.Failed()) {
				err = result.GetErrorMessage();
				DeleteNewTrainUnits(built, DoCommandFlag::Execute, true);
				return nullptr;
			}
		}
		tail = main;
	}
	if (units.empty()) return nullptr;
	if (primary == nullptr) primary = units.front().main;
	auto layout = ClonedTrainLayout(source, units);
	CommandCost result = RebuildTrainDepotLayout(layout, primary);
	if (result.Failed()) {
		err = result.GetErrorMessage();
		DeleteNewTrainUnits(built, DoCommandFlag::Execute, true);
		return nullptr;
	}
	layout.front()->ConsistChanged(CCF_ARRANGE);
	if (output_mapping != nullptr) *output_mapping = std::move(mapping);
	InvalidateVehicleTickCaches();
	return layout.front();
}

Train *VirtualTrainFromTemplateVehicle(const TemplateVehicle *tv, StringID &err, ClientID user, TemplateTrainMapping *mapping)
{
	if (tv == nullptr) return nullptr;
	tv = tv->First();
	assert(tv->owner == _current_company);
	return BuildVirtualTrainFromSource(tv, tv->Primary(), err, user, mapping);
}

/** Create a virtual copy of the entire physical train, retaining its primary. */
CommandCost CmdVirtualTrainFromTrain(DoCommandFlags flags, VehicleID vehicle_id, ClientID client)
{
	Train *train = Train::GetIfValid(vehicle_id);
	if (train == nullptr) return CMD_ERROR;
	CommandCost ret = CheckOwnership(train->owner);
	if (ret.Failed()) return ret;
	for (const Train *part = train->First(); part != nullptr; part = part->Next()) {
		ret = CheckOwnership(part->owner);
		if (ret.Failed()) return ret;
	}
	if (flags.Test(DoCommandFlag::Execute)) {
		StringID err = INVALID_STRING_ID;
		Train *head = BuildVirtualTrainFromSource(train->First(), train->Primary(), err, client);
		if (head == nullptr) return CommandCost(err);
		CommandCost cost;
		cost.SetResultData(head->index);
		return cost;
	}
	return CommandCost();
}

/**
 * Delete a virtual train
 * @param flags type of operation
 * @param vehicle_id the vehicle's index
 * @return the cost of this operation or an error
 */
CommandCost CmdDeleteVirtualTrain(DoCommandFlags flags, VehicleID vehicle_id)
{
	Train *train = Train::GetIfValid(vehicle_id);

	if (train == nullptr || !train->IsVirtual()) {
		return CMD_ERROR;
	}

	CommandCost ret = CheckOwnership(train->owner);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		delete train->First();
	}

	return CommandCost();
}

/**
 * Replace a template vehicle with another one based on a virtual train.
 * @param flags type of operation
 * @param template_id the template vehicle's index
 * @param virtual_train_id the virtual train's index
 * @return the cost of this operation or an error
 */
CommandCost CmdReplaceTemplateVehicle(DoCommandFlags flags, TemplateID template_id, VehicleID virtual_train_id)
{
	TemplateVehicle *template_vehicle = TemplateVehicle::GetIfValid(template_id);
	Train *train = Train::GetIfValid(virtual_train_id);
	if (train == nullptr || !train->IsVirtual()) return CMD_ERROR;
	train = train->First();

	CommandCost ret = CheckOwnership(train->owner);
	if (ret.Failed()) return ret;
	if (template_vehicle != nullptr) {
		ret = CheckOwnership(template_vehicle->owner);
		if (ret.Failed()) return ret;
	}

	if (!TemplateVehicle::CanAllocateItem(CountVehiclesInChain(train))) {
		return CMD_ERROR;
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		TemplateID old_ID = INVALID_TEMPLATE;

		bool restore_flags = false;
		bool reuse_depot_vehicles = false;
		bool keep_remaining_vehicles = false;
		bool refit_as_template = true;
		bool replace_old_only = false;
		std::string name;

		if (template_vehicle != nullptr) {
			old_ID = template_vehicle->index;
			restore_flags = true;
			reuse_depot_vehicles = template_vehicle->reuse_depot_vehicles;
			keep_remaining_vehicles = template_vehicle->keep_remaining_vehicles;
			refit_as_template = template_vehicle->refit_as_template;
			replace_old_only = template_vehicle->replace_old_only;
			name = std::move(template_vehicle->name);
			delete template_vehicle;
			template_vehicle = nullptr;
		}

		template_vehicle = TemplateVehicleFromVirtualTrain(train);

		if (restore_flags) {
			template_vehicle->reuse_depot_vehicles = reuse_depot_vehicles;
			template_vehicle->keep_remaining_vehicles = keep_remaining_vehicles;
			template_vehicle->refit_as_template = refit_as_template;
			template_vehicle->replace_old_only = replace_old_only;
			template_vehicle->name = std::move(name);
		}

		/* Make sure our replacements still point to the correct thing. */
		if (old_ID != INVALID_TEMPLATE && old_ID != template_vehicle->index) {
			bool reindex = false;
			for (auto &it : _template_replacements) {
				if (it.second == old_ID) {
					it.second = template_vehicle->index;
					reindex = true;
				}
			}
			if (reindex) {
				ReindexTemplateReplacements();
				MarkTrainsUsingTemplateAsPendingTemplateReplacement(template_vehicle);
			}
		} else if (template_vehicle->NumGroupsUsingTemplate() > 0) {
			MarkTrainsUsingTemplateAsPendingTemplateReplacement(template_vehicle);
		}

		InvalidateWindowClassesData(WindowClass::TemplateReplacementGuiMain);
	}

	return CommandCost();
}

/**
 * Clone a vehicle to create a template vehicle.
 * @param flags type of operation
 * @param veh_id the original vehicle's index
 * @return the cost of this operation or an error
 */
CommandCost CmdTemplateVehicleFromTrain(DoCommandFlags flags, VehicleID veh_id)
{
	Train *clicked = Train::GetIfValid(veh_id);
	if (clicked == nullptr) return CMD_ERROR;

	clicked = clicked->First();
	CommandCost ownership = CheckOwnership(clicked->owner);
	if (ownership.Failed()) return ownership;

	uint len = CountVehiclesInChain(clicked);
	if (!TemplateVehicle::CanAllocateItem(len)) {
		return CMD_ERROR;
	}

	auto purchased = SourcePurchasedUnits(clicked);
	if (purchased.empty()) return CMD_ERROR;
	for (const Train *v : purchased) {
		const Engine *e = Engine::GetIfValid(v->engine_type);
		if (e == nullptr || e->type != VehicleType::Train) {
			return CommandCost(STR_ERROR_RAIL_VEHICLE_NOT_AVAILABLE + to_underlying(VehicleType::Train));
		}
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		TemplateVehicleFromVirtualTrain(clicked);

		InvalidateWindowClassesData(WindowClass::TemplateReplacementGuiMain);
	}

	return CommandCost();
}

/**
 * Delete a template vehicle.
 * @param flags type of operation
 * @param template_id the template vehicle's index
 * @return the cost of this operation or an error
 */
CommandCost CmdDeleteTemplateVehicle(DoCommandFlags flags, TemplateID template_id)
{
	/* Identify template to delete */
	TemplateVehicle *del = TemplateVehicle::GetIfValid(template_id);

	if (del == nullptr) return CMD_ERROR;
	CommandCost ret = CheckOwnership(del->owner);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		/* Remove corresponding template replacements if existing */
		RemoveTemplateReplacementsReferencingTemplate(del->index);
		delete del;

		InvalidateWindowClassesData(WindowClass::TemplateReplacementCreateTemplate, 0);
		InvalidateWindowClassesData(WindowClass::TemplateReplacementGuiMain);
	}

	return CommandCost();
}

/**
 * Issues a template replacement for a vehicle group
 * @param flags type of operation
 * @param group_id the group index
 * @param template_id the template vehicle's index
 * @return the cost of this operation or an error
 */
CommandCost CmdIssueTemplateReplacement(DoCommandFlags flags, GroupID group_id, TemplateID template_id)
{
	Group *g = Group::GetIfValid(group_id);
	if (g == nullptr || g->owner != _current_company) return CMD_ERROR;

	TemplateVehicle *tv = TemplateVehicle::GetIfValid(template_id);
	if (tv == nullptr) return CMD_ERROR;
	CommandCost ret = CheckOwnership(tv->owner);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		IssueTemplateReplacement(group_id, template_id);
		InvalidateWindowClassesData(WindowClass::TemplateReplacementGuiMain);
	}

	return CommandCost();
}

/**
 * Deletes a template replacement from a vehicle group
 * @param flags type of operation
 * @param group_id the group index
 * @param text unused
 * @return the cost of this operation or an error
 */
CommandCost CmdDeleteTemplateReplacement(DoCommandFlags flags, GroupID group_id)
{
	Group *g = Group::GetIfValid(group_id);
	if (g == nullptr || g->owner != _current_company) return CMD_ERROR;

	if (flags.Test(DoCommandFlag::Execute)) {
		RemoveTemplateReplacement(group_id);
		InvalidateWindowClassesData(WindowClass::TemplateReplacementGuiMain);
	}

	return CommandCost();
}


/**
 * Clone a vehicle. If it is a train, it will clone all the cars too
 * @param flags type of operation
 * @param tile tile of the depot where the cloned vehicle is build
 * @param veh_id the original vehicle's index
 * @param share_orders shared orders, else copied orders
 * @return the cost of this operation or an error
 */
/** Clone purchases once, then map their callback members into source physical
 * order. Source identity resources are only ever read, never transferred. */
static CommandCost CloneTrain(DoCommandFlags flags, TileIndex tile, Train *clicked, bool share_orders, const Depot *workshop = nullptr)
{
	Train *source = clicked->First();
	Train *source_primary = source->Primary();
	if (source_primary == nullptr || !source_primary->IsPrimaryVehicle()) return CMD_ERROR;
	CommandCost ret = CheckOwnership(clicked->owner);
	if (ret.Failed()) return ret;
	/* Crash animation and tail-first cleanup run on the physical head. */
	if (source->vehstatus.Test(VehState::Crashed) && source->crash_anim_pos >= 4400) return CommandCost(STR_ERROR_VEHICLE_IS_DESTROYED);
	for (const Train *part = source; part != nullptr; part = part->Next()) {
		ret = CheckOwnership(part->owner);
		if (ret.Failed()) return ret;
		if (part->IsMultiheaded() && (part->other_multiheaded_part == nullptr ||
				part->other_multiheaded_part->First() != source || part->other_multiheaded_part->other_multiheaded_part != part)) return CMD_ERROR;
	}
	if (GetFreeUnitNumber(VehicleType::Train, source_primary->owner) == UINT16_MAX) return CommandCost(STR_ERROR_TOO_MANY_VEHICLES_IN_GAME);
	if (!flags.Test(DoCommandFlag::Execute) && !Vehicle::CanAllocateItem(CountVehiclesInChain(source))) return CommandCost(STR_ERROR_TOO_MANY_VEHICLES_IN_GAME);

	auto purchased = SourcePurchasedUnits(source);
	if (purchased.empty()) return CMD_ERROR;
	CommandCost total_cost(ExpensesType::NewVehicles);
	std::vector<ClonedTrainUnit<Train>> units;
	std::vector<std::pair<const Train *, Train *>> mapping;
	std::vector<VehicleID> built;
	Train *tail = nullptr;
	Train *mapped_primary = nullptr;
	for (const Train *src : purchased) {
		DoCommandFlags build_flags = flags;
		/* Clone construction must not absorb existing free wagons. The clone's
		 * one number is allocated locally after assembling its final identity. */
		build_flags.Set(DoCommandFlag::AutoReplace);
		CommandCost cost = workshop == nullptr ?
				Command<Commands::BuildVehicle>::Do(build_flags, tile, src->engine_type, false, INVALID_CARGO, ClientID::Invalid) :
				Command<Commands::BuildBuriedRailVehicle>::Do(build_flags, tile, workshop->buried_level, workshop->index, src->engine_type, false, INVALID_CARGO, ClientID::Invalid);
		if (cost.Failed()) { DeleteNewTrainUnits(built, flags, false); return cost; }
		total_cost.AddCost(cost.GetCost());
		if (!flags.Test(DoCommandFlag::Execute)) {
			for (const Train *part = source; part != nullptr; part = part->Next()) {
				if (SourceUnitMain(part) != src) continue;
				const Engine *e = part->GetEngine();
				CargoType initial_cargo = e->CanCarryCargo() ? e->GetDefaultCargoType() : INVALID_CARGO;
				if (part->cargo_type != initial_cargo && initial_cargo != INVALID_CARGO) {
					bool dummy;
					total_cost.AddCost(GetRefitCost(nullptr, part->engine_type, part->cargo_type, part->cargo_subtype, &dummy));
				}
			}
			continue;
		}
		auto id = cost.GetResultData<VehicleID>();
		if (!id.has_value()) { DeleteNewTrainUnits(built, flags, false); return CMD_ERROR; }
		Train *main = Train::Get(*id);
		for (Train *part = main->First(); part != nullptr; part = part->Next()) {
			if (SourceUnitMain(part) == main) built.push_back(part->index);
		}
		auto unit = MapClonedTrainUnit(src, main, mapping, false);
		if (!unit.has_value()) { DeleteNewTrainUnits(built, flags, false); return CMD_ERROR; }
		units.push_back(std::move(*unit));
		if (std::any_of(mapping.begin(), mapping.end(), [source_primary](const auto &m) { return m.first == source_primary; })) {
			/* A controller may be hosted on a physical part. Preserve that exact
			 * role when available; if callbacks removed it, use its new base. */
			for (const auto &[old, member] : mapping) if (old == source_primary && mapped_primary == nullptr) mapped_primary = member;
		} else if (src == SourceUnitMain(source_primary)) {
			mapped_primary = main;
		}
		if (tail != nullptr) {
			/* Retain native depot, ownership, attachment and length checks before
			 * asking the transactional layout helper to restore physical order. */
			CommandCost move = Command<Commands::MoveRailVehicle>::Do(flags, main->index, tail->index, MoveRailVehicleFlags::MoveChain);
			if (move.Failed()) { DeleteNewTrainUnits(built, flags, false); return move; }
		}
		tail = main;
	}
	if (!flags.Test(DoCommandFlag::Execute)) return total_cost;
	if (mapped_primary == nullptr) { DeleteNewTrainUnits(built, flags, false); return CMD_ERROR; }

	auto layout = ClonedTrainLayout(source, units);
	Train *temporary_primary = tail->First()->Primary();
	if (temporary_primary->IsPrimaryVehicle()) GroupStatistics::CountVehicle(temporary_primary, -1);
	ret = RebuildTrainDepotLayout(layout, mapped_primary);
	if (ret.Failed()) {
		if (temporary_primary->IsPrimaryVehicle()) GroupStatistics::CountVehicle(temporary_primary, 1);
		DeleteNewTrainUnits(built, flags, false);
		return ret;
	}
	GroupStatistics::CountVehicle(mapped_primary, 1);
	/* Every allocated number here belongs to a newly constructed clone. Do
	 * not copy the source number or invoke destructive source identity moves. */
	Company *company = Company::Get(mapped_primary->owner);
	for (Train *part : layout) {
		if (part == mapped_primary || part->unitnumber == 0) continue;
		company->freeunits[VehicleType::Train].ReleaseID(part->unitnumber);
		part->unitnumber = 0;
	}
	if (mapped_primary->unitnumber == 0) {
		/* GetFreeUnitNumber checks the count before this clone is registered. */
		GroupStatistics::CountVehicle(mapped_primary, -1);
		UnitID number = GetFreeUnitNumber(VehicleType::Train, mapped_primary->owner);
		GroupStatistics::CountVehicle(mapped_primary, 1);
		if (number == UINT16_MAX) { DeleteNewTrainUnits(built, flags, false); return CommandCost(STR_ERROR_TOO_MANY_VEHICLES_IN_GAME); }
		mapped_primary->unitnumber = company->freeunits[VehicleType::Train].UseID(number);
	}
	mapped_primary->service_interval = source_primary->service_interval;
	mapped_primary->SetServiceIntervalIsCustom(source_primary->ServiceIntervalIsCustom());
	mapped_primary->SetServiceIntervalIsPercent(source_primary->ServiceIntervalIsPercent());

	for (const auto &[old, part] : mapping) {
		uint8_t subtype = GetBestFittingSubType(old, part, old->cargo_type);
		if (part->cargo_type == old->cargo_type && part->cargo_subtype == subtype) continue;
		CommandCost cost = Command<Commands::RefitVehicle>::Do(flags, part->index, old->cargo_type, subtype, false, true, 0);
		if (cost.Succeeded()) total_cost.AddCost(cost.GetCost());
	}
	Train *head = layout.front();
	head->ConsistChanged(CCF_ARRANGE);
	if (!head->CanConsistChange(CCF_ARRANGE)) {
		DeleteNewTrainUnits(built, flags, false);
		return CMD_ERROR;
	}
	if (head->gcache.cached_total_length > _settings_game.vehicle.max_train_length * TILE_SIZE) {
		DeleteNewTrainUnits(built, flags, false);
		return CommandCost(STR_ERROR_TRAIN_TOO_LONG);
	}
	ret = Command<Commands::CloneOrder>::Do(flags, share_orders ? CO_SHARE_PRIMARY : CO_COPY_PRIMARY, mapped_primary->index, source_primary->index);
	if (ret.Failed()) { DeleteNewTrainUnits(built, flags, false); return ret; }
	if (!CheckCompanyHasMoney(total_cost)) { DeleteNewTrainUnits(built, flags, false); return total_cost; }
	const Company *owner = Company::GetIfValid(_current_company);
	if (share_orders || owner == nullptr || owner->settings.copy_clone_add_to_group) {
		ret = Command<Commands::AddVehicleToGroup>::Do(flags, source_primary->group_id, mapped_primary->index, false);
		if (ret.Failed()) { DeleteNewTrainUnits(built, flags, false); return ret; }
	}
	if (!source_primary->name.empty()) CloneVehicleName(source_primary, mapped_primary);
	InvalidateVehicleDepotWindow(mapped_primary);
	total_cost.SetResultData(mapped_primary->index);
	return total_cost;
}

CommandCost CmdCloneBuriedRailVehicle(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop, VehicleID veh_id, bool share_orders)
{
	const auto *depot = FindBuriedRailDepot(tile, level);
	auto *clicked = Train::GetIfValid(veh_id);
	if (depot == nullptr || depot->index != workshop || clicked == nullptr) return CMD_ERROR;
	return CloneTrain(flags, tile, clicked, share_orders, depot);
}

static CommandCost CloneVehicleAt(DoCommandFlags flags, TileIndex tile, VehicleID veh_id, bool share_orders, const Depot *buried_road)
{
	Vehicle *clicked = Vehicle::GetIfValid(veh_id);
	if (clicked != nullptr && clicked->type == VehicleType::Train) return CloneTrain(flags, tile, Train::From(clicked), share_orders);
	CommandCost total_cost(ExpensesType::NewVehicles);

	Vehicle *v = Vehicle::GetIfValid(veh_id);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;
	Vehicle *v_front = v;
	Vehicle *v_head = v->First();
	Vehicle *w = nullptr;
	Vehicle *w_front = nullptr;
	Vehicle *w_head = nullptr;
	Vehicle *w_rear = nullptr;

	/*
	 * v_front is the primary vehicle in the original chain (it may sit mid-chain)
	 * v_head is the physical head of the original chain; it may differ from v_front
	 * v is the car/vehicle of the original vehicle that is currently being copied
	 * w_front is the clone of the primary vehicle
	 * w_head is the physical head of the cloned chain
	 * w is the car/vehicle currently being cloned
	 * w_rear is the rear end of the cloned train. It's used to add more cars and is only used by trains
	 */

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	/* Crashed trains can only be cloned before cleanup begins. */
	if (v->type == VehicleType::Train && (!v->IsFrontEngine() || (Train::From(v)->vehstatus.Test(VehState::Crashed) && Train::From(v)->crash_anim_pos >= 4400))) {
		return CommandCost(STR_ERROR_VEHICLE_IS_DESTROYED);
	}

	/* check that we can allocate enough vehicles */
	if (!flags.Test(DoCommandFlag::Execute)) {
		int veh_counter = 0;
		v = v_head;
		do {
			veh_counter++;
		} while ((v = v->Next()) != nullptr);

		if (!Vehicle::CanAllocateItem(veh_counter)) {
			return CommandCost(STR_ERROR_TOO_MANY_VEHICLES_IN_GAME);
		}
	}

	v = v_head;

	do {
		if (v->type == VehicleType::Train && Train::From(v)->IsRearDualheaded()) {
			/* we build the rear ends of multiheaded trains with the front ones */
			continue;
		}

		/* In case we're building a multi headed vehicle and the maximum number of
		 * vehicles is almost reached (e.g. max trains - 1) not all vehicles would
		 * be cloned. When the non-primary engines were build they were seen as
		 * 'new' vehicles whereas they would immediately be joined with a primary
		 * engine. This caused the vehicle to be not build as 'the limit' had been
		 * reached, resulting in partially build vehicles and such. */
		DoCommandFlags build_flags = flags;
		if (flags.Test(DoCommandFlag::Execute) && v != v_front) build_flags.Set(DoCommandFlag::AutoReplace);

		CommandCost cost = buried_road == nullptr ?
				Command<Commands::BuildVehicle>::Do(build_flags, tile, v->engine_type, false, INVALID_CARGO, ClientID::Invalid) :
				Command<Commands::BuildBuriedRoadVehicle>::Do(build_flags, tile, buried_road->buried_level, buried_road->index,
						v->engine_type, false, INVALID_CARGO, ClientID::Invalid);

		if (cost.Failed()) {
			/* Can't build a part, then sell the stuff we already made; clear up the mess */
			if (w_head != nullptr) Command<Commands::SellVehicle>::Do(flags, w_head->tile, w_head->index, SellVehicleFlags::SellChain, ClientID::Invalid);
			return cost;
		}

		total_cost.AddCost(cost.GetCost());

		if (flags.Test(DoCommandFlag::Execute)) {
			auto veh_id = cost.GetResultData<VehicleID>();
			if (!veh_id.has_value()) return CMD_ERROR;
			w = Vehicle::Get(*veh_id);
			if (w_head == nullptr) w_head = w;

			if (v->type == VehicleType::Train && Train::From(v)->flags.Test(VehicleRailFlag::Flipped)) {
				/* Only copy the reverse state if neither old or new vehicle implements reverse-on-build probability callback. */
				if (!TestVehicleBuildProbability(v, BuildProbabilityType::Reversed).has_value() &&
					!TestVehicleBuildProbability(w, BuildProbabilityType::Reversed).has_value()) {
					Train::From(w)->flags.Set(VehicleRailFlag::Flipped);
				}
			}

			if (v->type == VehicleType::Train) {
				if (v != v_front) {
					if (w_rear != nullptr) {
						/* a unit behind the primary (or between the chain head and the
						 * primary); add this unit to the end of the train */
						CommandCost result = Command<Commands::MoveRailVehicle>::Do(flags, w->index, w_rear->index, MoveRailVehicleFlags::MoveChain);
						if (result.Failed()) {
							/* The train can't be joined to make the same consist as the original.
							 * Sell what we already made (clean up) and return an error.           */
							Command<Commands::SellVehicle>::Do(flags, w_head->tile, w_head->index, SellVehicleFlags::SellChain, ClientID::Invalid);
							Command<Commands::SellVehicle>::Do(flags, w->tile,       w->index,       SellVehicleFlags::SellChain, ClientID::Invalid);
							return result; // return error and the message returned from Commands::MoveRailVehicle
						}
					}
					/* else: the very first unit of the head section; it stays a separate
					 * train until the primary's clone couples it to the rest below. */
				} else {
					/* this is the clone of the primary; when vehicles ahead of it were
					 * cloned already, couple it after them so the physical head of the
					 * clone stays ahead of the clone's primary, like the original. */
					if (w_rear != nullptr) {
						CommandCost result = Command<Commands::MoveRailVehicle>::Do(flags, w->index, w_rear->index, MoveRailVehicleFlags::MoveChain);
						if (result.Failed()) {
							Command<Commands::SellVehicle>::Do(flags, w_head->tile, w_head->index, SellVehicleFlags::SellChain, ClientID::Invalid);
							Command<Commands::SellVehicle>::Do(flags, w->tile,       w->index,       SellVehicleFlags::SellChain, ClientID::Invalid);
							return result;
						}
					}
					w_front = w;
					w->service_interval = v->service_interval;
					w->SetServiceIntervalIsCustom(v->ServiceIntervalIsCustom());
					w->SetServiceIntervalIsPercent(v->ServiceIntervalIsPercent());
				}
			} else {
				/* not a train. */
				w_front = w;
				w->service_interval = v->service_interval;
				w->SetServiceIntervalIsCustom(v->ServiceIntervalIsCustom());
				w->SetServiceIntervalIsPercent(v->ServiceIntervalIsPercent());
			}
			w_rear = w; // trains needs to know the last car in the train, so they can add more in next loop
		}
	} while (v->type == VehicleType::Train && (v = v->GetNextVehicle()) != nullptr);

	if (flags.Test(DoCommandFlag::Execute)) {
		/* for trains this needs to be the front engine due to the callback function */
		total_cost.SetResultData(w_front->index);

		/* Coupling above re-materialises the clone's primary onto the first engine
		 * of the chain. Pin it back to the clone of the original primary so the
		 * clone carries its consist info on the same vehicle as the original. */
		if (v_head != v_front) {
			for (Vehicle *u = w_head; u != nullptr; u = u->Next()) u->SetPrimary(w_front);
			if (Train::From(v_front)->IsFrontEngine()) Train::From(w_front)->SetFrontEngine();
		}
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		/* for trains this needs to be the front engine due to the callback function */
		total_cost.SetResultData(w_front->index);
	}

	const Company *owner = Company::GetIfValid(_current_company);
	if ((flags.Test(DoCommandFlag::Execute)) && (share_orders || owner == nullptr || owner->settings.copy_clone_add_to_group)) {
		/* Cloned vehicles belong to the same group */
		Command<Commands::AddVehicleToGroup>::Do(flags, v_front->group_id, w_front->index, false);
	}


	/* Take care of refitting. */
	w = w_head;
	v = v_head;

	/* Both building and refitting are influenced by newgrf callbacks, which
	 * makes it impossible to accurately estimate the cloning costs. In
	 * particular, it is possible for engines of the same type to be built with
	 * different numbers of articulated parts, so when refitting we have to
	 * loop over real vehicles first, and then the articulated parts of those
	 * vehicles in a different loop. */
	do {
		do {
			if (flags.Test(DoCommandFlag::Execute)) {
				assert(w != nullptr);

				/* Find out what's the best sub type */
				uint8_t subtype = GetBestFittingSubType(v, w, v->cargo_type);
				if (w->cargo_type != v->cargo_type || w->cargo_subtype != subtype) {
					CommandCost cost = Command<Commands::RefitVehicle>::Do(flags, w->index, v->cargo_type, subtype, false, true, 0);
					if (cost.Succeeded()) total_cost.AddCost(cost.GetCost());
				}

				if (w->IsGroundVehicle() && w->HasArticulatedPart()) {
					w = w->GetNextArticulatedPart();
				} else {
					break;
				}
			} else {
				const Engine *e = v->GetEngine();
				CargoType initial_cargo = (e->CanCarryCargo() ? e->GetDefaultCargoType() : INVALID_CARGO);

				if (v->cargo_type != initial_cargo && initial_cargo != INVALID_CARGO) {
					bool dummy;
					total_cost.AddCost(GetRefitCost(nullptr, v->engine_type, v->cargo_type, v->cargo_subtype, &dummy));
				}
			}

			if (v->IsGroundVehicle() && v->HasArticulatedPart()) {
				v = v->GetNextArticulatedPart();
			} else {
				break;
			}
		} while (v != nullptr);

		if ((flags.Test(DoCommandFlag::Execute)) && (v->type == VehicleType::Train || v->type == VehicleType::Ship)) w = w->GetNextVehicle();
	} while ((v->type == VehicleType::Train || v->type == VehicleType::Ship) && (v = v->GetNextVehicle()) != nullptr);

	if (flags.Test(DoCommandFlag::Execute)) {
		/*
		 * Set the orders of the vehicle. Cannot do it earlier as we need
		 * the vehicle refitted before doing this, otherwise the moved
		 * cargo types might not match (passenger vs non-passenger)
		 */
		CommandCost result = Command<Commands::CloneOrder>::Do(flags, (share_orders ? CO_SHARE_PRIMARY : CO_COPY_PRIMARY), w_front->index, v_front->index);
		if (result.Failed()) {
			/* The vehicle has already been bought, so now it must be sold again. */
			Command<Commands::SellVehicle>::Do(flags, w_head->tile, w_head->index, SellVehicleFlags::SellChain, ClientID::Invalid);
			return result;
		}

		/* Now clone the vehicle's name, if it has one. */
		if (!v_front->name.empty()) CloneVehicleName(v_front, w_front);

		/* Since we can't estimate the cost of cloning a vehicle accurately we must
		 * check whether the company has enough money manually. */
		if (!CheckCompanyHasMoney(total_cost)) {
			/* The vehicle has already been bought, so now it must be sold again. */
			Command<Commands::SellVehicle>::Do(flags, w_head->tile, w_head->index, SellVehicleFlags::SellChain, ClientID::Invalid);
			return total_cost;
		}
	}

	return total_cost;
}

/**
 * Clone a vehicle from a template.
 * @param flags type of operation
 * @param template_id the original template vehicle's index
 * @return the cost of this operation or an error
 */
CommandCost CmdCloneVehicle(DoCommandFlags flags, TileIndex tile, VehicleID veh_id, bool share_orders)
{
	return CloneVehicleAt(flags, tile, veh_id, share_orders, nullptr);
}

CommandCost CmdCloneBuriedRoadVehicle(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop, VehicleID veh_id, bool share_orders)
{
	const auto *depot = FindBuriedRoadDepot(tile, level);
	const auto *clicked = RoadVehicle::GetIfValid(veh_id);
	if (depot == nullptr || depot->index != workshop || clicked == nullptr) return CMD_ERROR;
	if (!IsInfraUsageAllowed(VehicleType::Road, _current_company, GetDepotOwner(*depot))) return CMD_ERROR;
	return CloneVehicleAt(flags, tile, veh_id, share_orders, depot);
}

/** Keep the depot identity through virtual assembly, refitting and actual purchase. */
static CommandCost CloneVehicleFromTemplateAt(DoCommandFlags flags, TileIndex tile, TemplateID template_id, const Depot *workshop)
{
	TemplateVehicle *tv = TemplateVehicle::GetIfValid(template_id);

	if (tv == nullptr) {
		return CMD_ERROR;
	}

	CommandCost ret = CheckOwnership(tv->owner);
	if (ret.Failed()) return ret;

	/* Vehicle construction needs random bits, so we have to save the random
	 * seeds to prevent desyncs. */
	SavedRandomSeeds saved_seeds;
	SaveRandomSeeds(&saved_seeds);

	auto guard = scope_guard([&]() {
		if (!flags.Test(DoCommandFlag::Execute)) RestoreRandomSeeds(saved_seeds);
	});

	ret = Command<Commands::VirtualTrainFromTemplate>::Do(DoCommandFlag::Execute, tv->index, ClientID::Invalid);
	if (ret.Failed()) return ret;

	auto result_v = ret.GetResultData<VehicleID>();
	if (!result_v.has_value()) return CMD_ERROR;

	Train *virt = Train::Get(*result_v);

	auto cleanup = scope_guard([&]() { delete virt->First(); });
	if (workshop != nullptr) {
		return Command<Commands::CloneBuriedRailVehicle>::Do(flags, tile, workshop->buried_level, workshop->index, *result_v, false);
	}
	return Command<Commands::CloneVehicle>::Do(flags, tile, *result_v, false);
}

CommandCost CmdCloneVehicleFromTemplate(DoCommandFlags flags, TileIndex tile, TemplateID template_id)
{
	return CloneVehicleFromTemplateAt(flags, tile, template_id, nullptr);
}

CommandCost CmdCloneBuriedRailVehicleFromTemplate(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop, TemplateID template_id)
{
	const auto *depot = FindBuriedRailDepot(tile, level);
	if (depot == nullptr || depot->index != workshop) return CMD_ERROR;
	if (!IsInfraUsageAllowed(VehicleType::Train, _current_company, GetDepotOwner(*depot))) return CMD_ERROR;
	return CloneVehicleFromTemplateAt(flags, tile, template_id, depot);
}

/**
 * Send all vehicles of type to depots
 * @param flags   the flags used for DoCommand()
 * @param depot_flags depot command flags
 * @param vli     identifier of the vehicle list
 * @param cid Cargo filter (or CargoFilterCriteria::CF_ANY)
 * @return 0 for success and CMD_ERROR if no vehicle is able to go to depot
 */
static CommandCost SendAllVehiclesToDepot(DoCommandFlags flags, DepotCommandFlags depot_flags, const VehicleListIdentifier &vli, const CargoType cid)
{
	VehicleList list;

	if (!GenerateVehicleSortList(&list, vli, cid)) return CMD_ERROR;

	/* Send all the vehicles to a depot */
	bool had_success = false;
	for (uint i = 0; i < list.size(); i++) {
		const Vehicle *v = list[i];
		CommandCost ret = Command<Commands::SendVehicleToDepot>::Do(flags, v->index, depot_flags, {});

		if (ret.Succeeded()) {
			had_success = true;

			/* Return 0 if DoCommandFlag::Execute is not set this is a valid goto depot command)
			 * In this case we know that at least one vehicle can be sent to a depot
			 * and we will issue the command. We can now safely quit the loop, knowing
			 * it will succeed at least once. With DoCommandFlag::Execute we really need to send them to the depot */
			if (!flags.Test(DoCommandFlag::Execute)) break;
		}
	}

	return had_success ? CommandCost() : CMD_ERROR;
}

/**
 * Send a vehicle to the depot.
 * @param flags for command type
 * @param veh_id vehicle ID to send to the depot
 * @param depot_cmd DEPOT_ flags (see vehicle_type.h)
 * @param p2 packed VehicleListIdentifier, or specific depot tile
 * @param text unused
 * @return the cost of this operation or an error
 */
CommandCost CmdSendVehicleToDepot(DoCommandFlags flags, VehicleID veh_id, DepotCommandFlags depot_cmd, TileIndex specific_depot)
{
	Vehicle *v = Vehicle::GetIfValid(veh_id);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v)) return CMD_ERROR;
	if (!v->IsPrimaryVehicle()) return CMD_ERROR;

	return v->SendToDepot(flags, depot_cmd, specific_depot);
}

/** The selected cut plane is local GUI state. Recheck the identity, access
 * and track at the explicit level on every peer before changing orders. */
CommandCost CmdSendTrainToBuriedDepot(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop, VehicleID veh_id, bool service)
{
	Train *train = Train::GetIfValid(veh_id);
	if (train == nullptr || !train->IsPrimaryVehicle() || train->IsVirtualOrCarried()) return CMD_ERROR;
	const auto *depot = FindBuriedRailDepot(tile, level);
	if (depot == nullptr || depot->index != workshop) return CMD_ERROR;
	const auto &rail = _buried_tracks.at({level, tile});
	if (!IsInfraUsageAllowed(VehicleType::Train, train->owner, GetDepotOwner(*depot))) return CMD_ERROR;
	const RailType type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail.label));
	if (type == INVALID_RAILTYPE || !train->compatible_railtypes.Test(type)) return CommandCost(STR_ERROR_UNABLE_TO_FIND_ROUTE_TO);
	DepotCommandFlags command{DepotCommandFlag::Specific};
	if (service) command.Set(DepotCommandFlag::Service);
	return train->SendToDepot(flags, command, tile, workshop);
}

CommandCost CmdSendRoadVehicleToBuriedDepot(DoCommandFlags flags, TileIndex tile, int16_t level, DepotID workshop, VehicleID veh_id, bool service)
{
	RoadVehicle *rv = RoadVehicle::GetIfValid(veh_id);
	if (rv == nullptr || !rv->IsPrimaryVehicle() || rv->IsVirtualOrCarried()) return CMD_ERROR;
	const auto *depot = FindBuriedRoadDepot(tile, level);
	if (depot == nullptr || depot->index != workshop) return CMD_ERROR;
	const auto it = _buried_roads.find({level, tile});
	if (it == _buried_roads.end() || !it->second.IsDepot() || it->second.depot != workshop.base() ||
			it->second.depot_facing >= DiagDirection::End) return CMD_ERROR;
	if (!IsInfraUsageAllowed(VehicleType::Road, rv->owner, GetDepotOwner(*depot))) return CMD_ERROR;
	const RoadType rt = static_cast<RoadType>(it->second.roadtype);
	if (rt >= ROADTYPE_END || !rv->compatible_roadtypes.Test(rt)) return CommandCost(STR_ERROR_UNABLE_TO_FIND_ROUTE_TO);
	DepotCommandFlags command{DepotCommandFlag::Specific};
	if (service) command.Set(DepotCommandFlag::Service);
	return rv->SendToDepot(flags, command, tile, workshop);
}

/**
 * Send a vehicle to the depot.
 * @param flags for command type
 * @param depot_cmd DEPOT_ flags (see vehicle_type.h)
 * @param vli VehicleListIdentifier
 * @param cid Cargo filter (or CargoFilterCriteria::CF_ANY)
 * @return the cost of this operation or an error
 */
CommandCost CmdMassSendVehicleToDepot(DoCommandFlags flags, DepotCommandFlags depot_cmd, VehicleListIdentifier vli, CargoType cargo_filter)
{
	if ((depot_cmd & DepotCommandFlags{DepotCommandFlag::Service, DepotCommandFlag::Cancel, DepotCommandFlag::Sell}) != depot_cmd) return CMD_ERROR;
	if (!depot_cmd.Test(DepotCommandFlag::Cancel)) depot_cmd.Set(DepotCommandFlag::DontCancel);
	return SendAllVehiclesToDepot(flags, depot_cmd, vli, cargo_filter);
}

/** Select a fixed train service number; empty restores dispatch-slot numbering. */
CommandCost CmdSetVehicleServiceNumber(DoCommandFlags flags, VehicleID veh_id, const std::string &text)
{
	Vehicle *v = Vehicle::GetIfValid(veh_id);
	if (v == nullptr || v->type != VehicleType::Train || !v->IsPrimaryVehicle()) return CMD_ERROR;
	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;
	if (Utf8StringLength(text) >= MAX_LENGTH_VEHICLE_NAME_CHARS) return CMD_ERROR;
	if (flags.Test(DoCommandFlag::Execute)) {
		v->fixed_service_number = text;
		v->service_number_suppressed = false;
		InvalidateWindowData(WindowClass::VehicleTimetable, v->index);
		InvalidateWindowClassesData(WindowClass::DepartureBoard);
		SetWindowDirty(WindowClass::VehicleView, v->index);
	}
	return CommandCost();
}

/**
 * Give a custom name to your vehicle
 * @param flags type of operation
 * @param veh_id vehicle ID to name
 * @param text the new name or an empty string when resetting to the default
 * @return the cost of this operation or an error
 */
CommandCost CmdRenameVehicle(DoCommandFlags flags, VehicleID veh_id, const std::string &text)
{
	Vehicle *v = Vehicle::GetIfValid(veh_id);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	bool reset = text.empty();

	if (!reset) {
		if (Utf8StringLength(text) >= MAX_LENGTH_VEHICLE_NAME_CHARS) return CMD_ERROR;
		if (!flags.Test(DoCommandFlag::AutoReplace) && !IsUniqueVehicleName(text)) return CommandCost(STR_ERROR_NAME_MUST_BE_UNIQUE);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		if (reset) {
			v->name.clear();
		} else {
			v->name = text;
		}
		InvalidateWindowClassesData(GetWindowClassForVehicleType(v->type), 1);
		InvalidateWindowClassesData(WindowClass::DepartureBoard);
		MarkWholeScreenDirty();
	}

	return CommandCost();
}


/**
 * Change the service interval of a vehicle
 * @param flags type of operation
 * @param veh_id vehicle ID that is being service-interval-changed
 * @param serv_int new service interval
 * @param is_custom service interval is custom flag
 * @param is_percent service interval is percentage flag
 * @return the cost of this operation or an error
 */
CommandCost CmdChangeServiceInt(DoCommandFlags flags, VehicleID veh_id, uint16_t serv_int, bool is_custom, bool is_percent)
{
	Vehicle *v = Vehicle::GetIfValid(veh_id);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	const Company *company = Company::Get(v->owner);
	is_percent = is_custom ? is_percent : company->settings.vehicle.servint_ispercent;

	if (is_custom) {
		if (serv_int != GetServiceIntervalClamped(serv_int, is_percent)) return CMD_ERROR;
	} else {
		serv_int = CompanyServiceInterval(company, v->type);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		v->SetServiceInterval(serv_int);
		v->SetServiceIntervalIsCustom(is_custom);
		v->SetServiceIntervalIsPercent(is_percent);
		SetWindowDirty(WindowClass::VehicleDetails, v->index);
	}

	return CommandCost();
}
