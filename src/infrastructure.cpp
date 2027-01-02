/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file infrastructure.cpp Implementation of infrastructure sharing */

#include "stdafx.h"
#include "infrastructure_func.h"
#include "train.h"
#include "aircraft.h"
#include "roadveh.h"
#include "error.h"
#include "vehicle_func.h"
#include "station_base.h"
#include "depot_base.h"
#include "pbs.h"
#include "signal_func.h"
#include "window_func.h"
#include "gui.h"
#include "pathfinder/yapf/yapf_cache.h"
#include "company_base.h"
#include "string_func.h"
#include "scope_info.h"
#include "order_dest_func.h"
#include "strings_func.h"
#include "scope.h"
#include "underground_rail.h"
#include "underground_reservation.h"
#include "buried_rail_depot.h"
#include "underground_road.h"
#include "waypoint_base.h"

#include "table/strings.h"

/**
 * Helper function for transferring sharing fees
 * @param v The vehicle involved
 * @param infra_owner The owner of the infrastructure
 * @param cost Amount to transfer as money fraction (shifted 8 bits to the left)
 */
void PaySharingFee(Vehicle *v, Owner infra_owner, Money cost)
{
	Company *c = Company::Get(v->owner);
	if (!_settings_game.economy.sharing_payment_in_debt) {
		/* Do not allow fee payment to drop (money - loan) below 0. */
		cost = std::min(cost, (c->money - c->current_loan) << 8);
		if (cost <= 0) return;
	}
	v->profit_this_year -= cost;
	SubtractMoneyFromCompanyFract(v->owner, CommandCost(ExpensesType::SharingCost, cost));
	SubtractMoneyFromCompanyFract(infra_owner, CommandCost(ExpensesType::SharingRevenue, -cost));
}

/**
 * Pay the fee for spending a single tick inside a station.
 * @param v The vehicle that is using the station.
 * @param st The station that it uses.
 */
void PayStationSharingFee(Vehicle *v, const Station *st)
{
	if (v->owner == st->owner || st->owner == OWNER_NONE || v->type == VehicleType::Train) return;
	Money cost = _settings_game.economy.sharing_fee[to_underlying(v->type)];
	PaySharingFee(v, st->owner, (cost << 8) / DAY_TICKS);
}

/** Underground vehicles can have a storage tile unrelated to the physical rail. */
static Owner GetTrainInfrastructureOwner(const Train *train)
{
	/* The sharing-off preflight temporarily disables permissions. Resolve
	 * the physical owner without relying on the access-checked depot lookup. */
	if (train->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
		const auto rail = _buried_tracks.find({static_cast<int16_t>(train->z_pos / int(TILE_HEIGHT)), train->tile});
		if (rail != _buried_tracks.end()) return Owner{rail->second.owner};
	}
	if (IsTrainOnBuriedRail(train)) {
		const auto rail = FindBuriedTile(GetUndergroundDisplayLevel(train->z_pos), TileVirtXY(train->x_pos, train->y_pos));
		if (rail != _buried_tracks.end()) return Owner{rail->second.owner};
	}
	return GetTileOwner(train->tile);
}

/**
 * Pay the daily fee for trains on foreign tracks.
 * @param v The vehicle to pay the fee for.
 */
void PayDailyTrackSharingFee(Train *v)
{
	const Owner owner = GetTrainInfrastructureOwner(v);
	if (owner == v->owner || !Company::IsValidID(owner)) return;
	Money cost = _settings_game.economy.sharing_fee[to_underlying(VehicleType::Train)] << 8;
	/* Cost is calculated per 1000 tonnes */
	cost = (cost * v->gcache.cached_weight) / 1000;
	/* Only pay the required fraction */
	cost = (cost * v->running_ticks) / DAY_TICKS;
	if (cost != 0) PaySharingFee(v, owner, cost);
}

/**
 * Check whether a vehicle is in an allowed position.
 * @param v     The vehicle to check.
 * @param owner Owner whose infrastructure is not allowed, because the company will be removed. Ignored if INVALID_OWNER.
 * @return      True if the vehicle is completely in an allowed position.
 */
static bool VehiclePositionIsAllowed(const Vehicle *v, Owner owner = INVALID_OWNER)
{
	switch (v->type) {
		case VehicleType::Train:
			if (Train::From(v)->IsVirtualOrCarried()) return true;
			for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
				if (!IsValidTile(u->tile)) continue;
				const auto *part = Train::From(u);
				if (part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) || IsTrainOnBuriedRail(part)) {
					const Owner rail_owner = GetTrainInfrastructureOwner(part);
					if (rail_owner == owner || !IsInfraUsageAllowed(VehicleType::Train, v->owner, rail_owner)) return false;
				} else if (!IsInfraTileUsageAllowed(VehicleType::Train, v->owner, u->tile) || GetTileOwner(u->tile) == owner) {
					return false;
				}
			}
			return true;
		case VehicleType::Road:
			for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
				if (!IsValidTile(u->tile)) continue;
				const RoadVehicle *rv = RoadVehicle::From(u);
				if (rv->buried_level != INT16_MIN) {
					const auto road = FindBuriedRoadTile(rv->buried_level, u->tile);
					if (road == _buried_roads.end()) return false;
					const Owner road_owner = static_cast<Owner>(road->second.owner);
					if (road_owner == owner || !IsInfraUsageAllowed(VehicleType::Road, v->owner, road_owner)) return false;
					continue;
				}
				if (IsRoadDepotTile(u->tile) || IsBayRoadStopTile(u->tile)) {
					if (!IsInfraTileUsageAllowed(VehicleType::Road, v->owner, u->tile) || GetTileOwner(u->tile) == owner) return false;
				}
			}
			return true;
		case VehicleType::Ship:
			if (!IsValidTile(v->tile)) return true;
			if (IsShipDepotTile(v->tile) && v->IsStoppedInDepot()) {
				if (!IsInfraTileUsageAllowed(VehicleType::Ship, v->owner, v->tile) || GetTileOwner(v->tile) == owner) return false;
			}
			return true;
		case VehicleType::Aircraft: {
			const Aircraft *a = Aircraft::From(v);
			if (!a->IsAircraftFlying() && Station::IsValidID(a->targetairport)) {
				Owner station_owner = Station::Get(a->targetairport)->owner;
				if (!IsInfraUsageAllowed(VehicleType::Aircraft, a->owner, station_owner) || station_owner == owner) return false;
			}
			return true;
		}
		default: return true;
	}
}

/**
 * Check whether an order has a destination that is allowed.
 * I.e. it refers to a station/depot/waypoint the vehicle is allowed to visit.
 * @param order The order to check
 * @param v     The vehicle this order belongs to.
 * @param owner Owner whose infrastructure is not allowed, because the company will be removed. Ignored if INVALID_OWNER.
 * @return      True if the order has an allowed destination.
 */
static bool OrderDestinationIsAllowed(const Order *order, const Vehicle *v, Owner owner = INVALID_OWNER)
{
	Owner dest_owner;
	switch (order->GetType()) {
		case OT_IMPLICIT:
		case OT_GOTO_STATION:
		case OT_GOTO_WAYPOINT: {
			const BaseStation *dest = BaseStation::GetIfValid(order->GetDestination().ToStationID());
			/* A vanished destination cannot block company removal. */
			if (dest == nullptr) return true;
			dest_owner = dest->owner;
			break;
		}
		case OT_GOTO_DEPOT:
			if ((order->GetDepotActionType() & ODATFB_NEAREST_DEPOT) != 0) return true;
			if (v->type == VehicleType::Aircraft) {
				const Depot *hangar = GetOrderHangar(*order);
				if (hangar == nullptr) return true;
				dest_owner = GetTileOwner(hangar->xy);
			} else {
				const Depot *depot = Depot::GetIfValid(order->GetDestination().ToDepotID());
				if (depot == nullptr) return true;
				if (depot->IsBuried()) {
					if (GetOrderedBuriedRailDepot(*order) == nullptr && GetOrderedBuriedRoadDepot(*order) == nullptr) return true;
					dest_owner = GetDepotOwner(*depot);
				} else {
					dest_owner = GetTileOwner(depot->xy);
				}
			}
			break;
		case OT_LOADING_ADVANCE:
		case OT_LOADING:
			dest_owner = Station::Get(v->last_station_visited)->owner;
			break;
		default:
			return true;
	}
	return dest_owner != owner && IsInfraUsageAllowed(v->type, v->owner, dest_owner);
}

/**
 * Sell a vehicle, no matter where it may be.
 * @param v The vehicle to sell
 * @param give_money Do we actually need to give money to the vehicle owner?
 */
static void RemoveAndSellVehicle(Vehicle *v, bool give_money)
{
	assert(v->Previous() == nullptr);

	if (give_money) {
		/* compute total value and give that to the owner */
		Money value = 0;
		for (Vehicle *u = v->First(); u != nullptr; u = u->Next()) {
			value += u->value;
		}
		SubtractMoneyFromCompany(v->owner, CommandCost(ExpensesType::NewVehicles, -value));
	}

	/* take special measures for trains, but not when sharing is disabled or when the train is a free wagon chain */
	if (IsInfrastructureSharingEnabled(VehicleType::Train) && v->type == VehicleType::Train && v->IsPrimaryVehicle() && !Train::From(v)->IsVirtual()) {
 		DeleteVisibleTrain(Train::From(v));
	} else {
		delete v;
	}
}

void ConsoleRemoveVehicle(VehicleID id)
{
	Vehicle *v = Vehicle::GetIfValid(id);
	if (v->Previous() != nullptr) return;
	/* It is no command, but it changes the world as one does. */
	BasePersistentStorageArray::SwitchMode(PSM_ENTER_COMMAND);
	RemoveAndSellVehicle(v, false);
	BasePersistentStorageArray::SwitchMode(PSM_LEAVE_COMMAND);
}

/**
 * Check all path reservations, and reserve a new path if the current path is invalid.
 */
static void FixAllReservations()
{
	/* if this function is called, we can safely assume that sharing of rails is being switched off */
	assert(!IsInfrastructureSharingEnabled(VehicleType::Train));
	for (Train *v : Train::IterateFrontOnly()) {
		if (!v->IsPrimaryVehicle() || v->vehstatus.Test(VehState::Crashed) || v->IsVirtualOrCarried()) continue;
		/* It might happen that the train reserved additional tracks,
		 * but FollowTrainReservation can't detect those because they are no longer reachable.
		 * detect this by first finding the end of the reservation,
		 * then switch sharing on and try again. If these two ends differ,
		 * unreserve the path, switch sharing off and try to reserve a new path */
		PBSTileInfo end_tile_info = FollowTrainReservation(v, nullptr, { FollowTrainReservationFlag::IgnoreLookahead, FollowTrainReservationFlag::OkayUnused });

		/* first do a quick test to determine whether the next tile has any reservation at all */
		TileIndex next_tile = end_tile_info.tile + TileOffsByDiagDir(TrackdirToExitdir(end_tile_info.trackdir));
		/* If the next tile doesn't have a reservation at all, the reservation surely ends here. Thus all is well */
		if (GetReservedTrackbits(next_tile) == TRACK_BIT_NONE) continue;

		/* change sharing setting temporarily */
		_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)] = true;
		PBSTileInfo end_tile_info2 = FollowTrainReservation(v, nullptr, { FollowTrainReservationFlag::IgnoreLookahead, FollowTrainReservationFlag::OkayUnused });
		/* if these two reservation ends differ, unreserve the path and try to reserve a new path */
		if (end_tile_info.tile != end_tile_info2.tile || end_tile_info.trackdir != end_tile_info2.trackdir) {
			FreeTrainTrackReservation(v);
			_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)] = false;
			TryPathReserve(v, true);
		} else {
			_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)] = false;
		}
	}
}

/**
 * Check if a sharing change is possible.
 * If vehicles are still on others' infrastructure or using others' stations,
 * The change is not possible and false is returned.
 * @param type The type of vehicle whose setting will be changed.
 * @param new_value True if sharing will become enabled.
 * @return True if the change can take place, false otherwise.
 */
bool CheckSharingChangePossible(VehicleType type, bool new_value)
{
	if (_game_mode == GameMode::Menu) return true;

	if (type != VehicleType::Aircraft) YapfNotifyTrackLayoutChange(INVALID_TILE, INVALID_TRACK);
	/* Only do something when sharing is being disabled */
	if (!_settings_game.economy.infrastructure_sharing[to_underlying(type)] || new_value) return true;

	_settings_game.economy.infrastructure_sharing[to_underlying(type)] = false;
	auto guard = scope_guard([type]() {
		_settings_game.economy.infrastructure_sharing[to_underlying(type)] = true;
	});

	StringID error_message = STR_NULL;
	for (Vehicle *v : Vehicle::IterateTypeFrontOnly(type)) {
		if (v->IsVirtualOrCarried()) continue;

		/* Check vehicle positiion */
		if (!VehiclePositionIsAllowed(v)) {
			error_message = STR_CONFIG_SETTING_SHARING_USED_BY_VEHICLES;
			/* Break immediately, this error message takes precedence over the others. */
			break;
		}

		/* Check current order */
		if (!OrderDestinationIsAllowed(&v->current_order, v)) {
			error_message = STR_CONFIG_SETTING_SHARING_ORDERS_TO_OTHERS;
		}

		/* Check order list */
		if (v->FirstShared() != v) continue;
		for(const Order *o : v->Orders()) {
			if (!OrderDestinationIsAllowed(o, v)) {
				error_message = STR_CONFIG_SETTING_SHARING_ORDERS_TO_OTHERS;
			}
		}
	}

	/* An active underground path can enter a shared workshop before
	 * the first vehicle reaches foreign infrastructure. */
	if (type == VehicleType::Train && error_message == STR_NULL) {
		for (const auto &[id, claim] : _underground_reservations.Claims()) {
			const Train *train = Train::GetIfValid(id);
			if (train == nullptr) continue;
			for (size_t i = claim.first; i < claim.route.size(); ++i) {
				const auto &step = claim.route[i];
				const auto rail = FindBuriedTile(std::min(step.entry_level, step.exit_level), step.tile);
				if (!IsBuriedPortal(step) && rail == _buried_tracks.end()) continue;
				const Owner owner = IsBuriedPortal(step) ? GetTileOwner(step.tile) : Owner{rail->second.owner};
				if (!IsInfraUsageAllowed(type, train->owner, owner)) {
					error_message = STR_CONFIG_SETTING_SHARING_USED_BY_VEHICLES;
					break;
				}
			}
			if (error_message != STR_NULL) break;
		}
	}

	if (type == VehicleType::Train && _settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
		for (Train *v : Train::IterateFrontOnly()) {
			if (!v->IsPrimaryVehicle() || v->vehstatus.Test(VehState::Crashed) || v->IsVirtualOrCarried()) continue;
			/* It might happen that the train reserved additional tracks,
			 * but FollowTrainReservation can't detect those because they are no longer reachable.
			 * detect this by first finding the end of the reservation,
			 * then switch sharing on and try again. If these two ends differ,
			 * disallow changing the sharing state */
			PBSTileInfo end_tile_info = FollowTrainReservation(v, nullptr, { FollowTrainReservationFlag::IgnoreLookahead, FollowTrainReservationFlag::OkayUnused });

			/* first do a quick test to determine whether the next tile has any reservation at all */
			TileIndex next_tile = end_tile_info.tile + TileOffsByDiagDir(TrackdirToExitdir(end_tile_info.trackdir));
			/* If the next tile doesn't have a reservation at all, the reservation surely ends here. Thus all is well */
			if (GetReservedTrackbits(next_tile) == TRACK_BIT_NONE) continue;

			/* change sharing setting temporarily */
			_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)] = true;
			PBSTileInfo end_tile_info2 = FollowTrainReservation(v, nullptr, { FollowTrainReservationFlag::IgnoreLookahead, FollowTrainReservationFlag::OkayUnused });
			_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)] = false;

			/* if these two reservation ends differ, disallow changing the sharing state */
			if (end_tile_info.tile != end_tile_info2.tile || end_tile_info.trackdir != end_tile_info2.trackdir) {
				error_message = STR_CONFIG_SETTING_SHARING_USED_BY_VEHICLES;
				break;
			}
		}
	}

	if (error_message != STR_NULL) {
		ShowErrorMessage(GetEncodedString(error_message), {}, WarningLevel::Error);
		return false;
	}

	if (type == VehicleType::Train) FixAllReservations();

	return true;
}

/** Whether a step of a way below the ground lies on something that goes with a company: its track, its depot or its mouth. */
static bool GoesWithCompany(const UndergroundRouteStep &step, Owner owner)
{
	if (IsBuriedPortal(step)) return GetTileOwner(step.tile) == owner;
	const auto rail = FindBuriedTile(std::min(step.entry_level, step.exit_level), step.tile);
	return rail != _buried_tracks.end() && rail->second.owner == owner.base();
}

/**
 * A train of another company can have booked or planned its way below the ground over what goes with this one.
 * @param v The first vehicle of the train.
 * @param owner The company that goes.
 * @return Whether the train has to go as well.
 */
bool HandleRemovedWayBelowGround(Vehicle &v, Owner owner)
{
	if (v.type != VehicleType::Train || !IsInfrastructureSharingEnabled(VehicleType::Train)) return false;
	const VehicleID leader = Train::From(&v)->Primary()->index;
	const auto &claims = _underground_reservations.Claims();
	for (auto it = claims.find(leader); it != claims.end(); it = claims.find(leader)) {
		const auto &claim = it->second;
		size_t i = claim.first;
		while (i < claim.route.size() && !GoesWithCompany(claim.route[i], owner)) ++i;
		if (i == claim.route.size()) return false;
		/* Like surface PBS, realistic braking cannot shorten a committed
		 * reservation. Never sell for a merely planned, unreserved step. */
		if (i < claim.end && _settings_game.vehicle.train_braking_model == TBM_REALISTIC) return true;
		Train::From(&v)->Primary()->lookahead.reset();

		if (i >= claim.end) {
			_underground_reservations.DropPlan(leader);
			return false;
		}
		/* Physical occupants were handled by VehiclePositionIsAllowed. Ahead of the train,
		 * keep the intact reserved prefix but discard any stale plan. */
		if (i > claim.first) {
			_underground_reservations.TrimTo(leader, i - 1);
			return false;
		}
		/* A train that has not come in yet has lost its way in, and what lies behind that is of no use to it. */
		const auto is_on_its_way = [&v, &claim]() {
			for (const Vehicle *u = v.First(); u != nullptr; u = u->Next()) {
				if (std::any_of(claim.route.begin() + claim.first, claim.route.begin() + claim.end, [u](const UndergroundRouteStep &step) { return step.MatchesPosition(TileVirtXY(u->x_pos, u->y_pos), u->z_pos); })) return true;
			}
			return false;
		};
		if (!is_on_its_way()) {
			_underground_reservations.ReleaseThrough(leader, claim.route.size());
			return false;
		}
		/* At the trailing edge, release only the vanished piece, and look on. */
		const size_t first = claim.first;
		_underground_reservations.ReleaseThrough(leader, i + 1 < claim.end ? i + 1 : claim.route.size());
		if (const auto left = claims.find(leader); left != claims.end() && left->second.first <= first) return false;
	}
	return false;
}

/**
 * Handle the removal (through reset_company or bankruptcy) of a company.
 * i.e. remove all vehicles owned by that company or on its infrastructure,
 * and delete all now-invalid orders.
 * @param Owner the company to be removed.
 */
void HandleSharingCompanyDeletion(Owner owner)
{
	YapfNotifyTrackLayoutChange(INVALID_TILE, INVALID_TRACK);

	Vehicle *si_v = nullptr;
	SCOPE_INFO_FMT([&si_v], "HandleSharingCompanyDeletion: veh: {}", VehicleInfoDumper(si_v));
	for (Vehicle *v : Vehicle::IterateFrontOnly()) {
		si_v = v;
		if (!IsCompanyBuildableVehicleType(v)) continue;
		/* vehicle position */
		if (v->owner == owner || !VehiclePositionIsAllowed(v, owner) || HandleRemovedWayBelowGround(*v, owner)) {
			RemoveAndSellVehicle(v, v->owner != owner);
			continue;
		}
		/* current order */
		if (!OrderDestinationIsAllowed(&v->current_order, v, owner)) {
			if (v->current_order.IsAnyLoadingType()) {
				v->LeaveStation();
			} else {
				v->current_order.MakeDummy();
			}
			SetWindowDirty(WindowClass::VehicleView, v->index);
		}

		/* order list */
		if (v->FirstShared() != v) continue;

		RemoveVehicleOrdersIf(v, [&](const Order *o) {
			if (o->GetType() == OT_GOTO_DEPOT && (o->GetDepotActionType() & ODATFB_NEAREST_DEPOT) != 0) return false;
			return !OrderDestinationIsAllowed(o, v, owner);
		});
	}

	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && IsInfrastructureSharingEnabled(VehicleType::Train)) {
		for (TileIndex t(0); t < Map::Size(); t++) {
			switch (GetTileType(t)) {
				case TileType::Railway:
				case TileType::Road:
				case TileType::Station:
				case TileType::TunnelBridge:
					if (GetTileOwner(t) == owner) {
						TrackBits bits = GetReservedTrackbits(t);
						if (bits != TRACK_BIT_NONE) {
							/* Vehicles of this company and vehicles physically on tiles of this company have all been removed, but this tile is still reserved.
							 * The reservation may belong to a train of another company which is still on another company's infrastructure, remove it.
							 */
							for (Track track : SetTrackBitIterator(bits)) {
								Train *v = GetTrainForReservation(t, track);
								if (v != nullptr) RemoveAndSellVehicle(v->First(), v->owner != owner); // The one that leads it can stand further back.
							}
						}
					}
					break;

				default:
					break;
			}
		}

	}
}

/**
 * Update all block signals on the map.
 * To be called after the setting for sharing of rails changes.
 * @param owner Owner whose signals to update. If INVALID_OWNER, update everything.
 */
void UpdateAllBlockSignals(Owner owner)
{
	Owner last_owner = INVALID_OWNER;
	auto check_owner = [&](Owner track_owner) -> bool {
		if (owner != INVALID_OWNER && track_owner != owner) return true;

		if (!IsOneSignalBlock(track_owner, last_owner)) {
			/* Cannot update signals of two different companies in one run,
			 * if these signal blocks are not joined */
			UpdateSignalsInBuffer();
			last_owner = track_owner;
		}
		return false;
	};
	TileIndex tile(0);
	do {
		if (IsTileType(tile, TileType::Railway) && HasSignals(tile)) {
			Owner track_owner = GetTileOwner(tile);
			if (check_owner(track_owner)) continue;
			for (Track track : SetTrackBitIterator(GetTrackBits(tile))) {
				if (IsSignalPresent(tile, SignalOnTrack(track))) AddTrackToSignalBuffer(tile, track, track_owner);
			}
		} else if (IsLevelCrossingTile(tile) && (owner == INVALID_OWNER || GetTileOwner(tile) == owner)) {
			UpdateLevelCrossing(tile);
		} else if (IsTunnelBridgeWithSignalSimulation(tile)) {
			Owner track_owner = GetTileOwner(tile);
			if (check_owner(track_owner)) continue;
			if (IsTunnelBridgeSignalSimulationExit(tile)) {
				AddSideToSignalBuffer(tile, DiagDirection::Invalid, track_owner);
			}
			if (_extra_aspects > 0 && IsTunnelBridgeSignalSimulationEntrance(tile) && GetTunnelBridgeEntranceSignalState(tile) == SignalState::Green) {
				SetTunnelBridgeEntranceSignalAspect(tile, 0);
				UpdateAspectDeferred(tile, GetTunnelBridgeEntranceTrackdir(tile));
			}
		}
	} while (++tile != Map::Size());

	UpdateSignalsInBuffer();
	FlushDeferredAspectUpdates();
}
