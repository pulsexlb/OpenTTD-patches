/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file vehicle.cpp Base implementations of all vehicles. */

#include "stdafx.h"
#include "error.h"
#include "roadveh.h"
#include "ship.h"
#include "spritecache.h"
#include "timetable.h"
#include "viewport_func.h"
#include "news_func.h"
#include "command_func.h"
#include "company_func.h"
#include "train.h"
#include "train_prefetch.h"
#include "aircraft.h"
#include "air.h"
#include "pbs_air.h"
#include "newgrf_debug.h"
#include "newgrf_sound.h"
#include "newgrf_station.h"
#include "newgrf_roadstop.h"
#include "group_gui.h"
#include "strings_func.h"
#include "zoom_func.h"
#include "date_func.h"
#include "vehicle_func.h"
#include "autoreplace_cmd.h"
#include "autoreplace_func.h"
#include "autoreplace_gui.h"
#include "station_base.h"
#include "roadveh_transport.h"
#include "ai/ai.hpp"
#include "depot_func.h"
#include "depot_base.h"
#include "buried_rail_depot.h"
#include "external_city.h"
#include "network/network.h"
#include "core/pool_func.hpp"
#include "economy_base.h"
#include "articulated_vehicles.h"
#include "roadstop_base.h"
#include "core/random_func.hpp"
#include "core/backup_type.hpp"
#include "core/container_func.hpp"
#include "infrastructure_func.h"
#include "order_backup.h"
#include "sound_func.h"
#include "effectvehicle_func.h"
#include "effectvehicle_base.h"
#include "vehiclelist.h"
#include "bridge_map.h"
#include "tunnel_map.h"
#include "depot_map.h"
#include "gamelog.h"
#include "tracerestrict.h"
#include "linkgraph/linkgraph.h"
#include "linkgraph/refresh.h"
#include "framerate_type.h"
#include "blitter/factory.hpp"
#include "tbtr_template_vehicle_func.h"
#include "tbtr_template_vehicle_cmd.h"
#include "string_func.h"
#include "scope_info.h"
#include "debug_settings.h"
#include "network/network_sync.h"
#include "pathfinder/water_regions.h"
#include "event_logs.h"
#include "misc_cmd.h"
#include "train_cmd.h"
#include "vehicle_cmd.h"
#include "tile_cmd.h"
#include "script/api/script_event_types.hpp"
#include "3rdparty/cpp-btree/btree_set.h"
#include "3rdparty/cpp-btree/btree_map.h"
#include "3rdparty/robin_hood/robin_hood.h"

#include "table/strings.h"

#include <algorithm>
#include <vector>

#include "passenger_journey.h"
#include "underground_rail.h"
#include "underground_road.h"
#include "underground_reservation.h"
#include "underground_detector.h"
#include "safeguards.h"

/** @{
 * Number of bits in the hash to use from each vehicle coord. */
static const uint GEN_HASHX_BITS = 6;
static const uint GEN_HASHY_BITS = 6;
/** @} */

/** @{
 * Size of each hash bucket. */
static const uint GEN_HASHX_BUCKET_BITS = 7;
static const uint GEN_HASHY_BUCKET_BITS = 6;
/** @} */

/* Compute hash for vehicle coord */
static inline uint GetViewportHashX(int x)
{
	return GB(x, GEN_HASHX_BUCKET_BITS + ZOOM_BASE_SHIFT, GEN_HASHX_BITS);
}

static inline uint GetViewportHashY(int y)
{
	return GB(y, GEN_HASHY_BUCKET_BITS + ZOOM_BASE_SHIFT, GEN_HASHY_BITS) << GEN_HASHX_BITS;
}

static inline uint GetViewportHash(int x, int y)
{
	return GetViewportHashX(x) + GetViewportHashY(y);
}

/* Maximum size until hash repeats */
//static const uint GEN_HASHX_SIZE = 1 << (GEN_HASHX_BUCKET_BITS + GEN_HASHX_BITS + ZOOM_BASE_SHIFT);
//static const uint GEN_HASHY_SIZE = 1 << (GEN_HASHY_BUCKET_BITS + GEN_HASHY_BITS + ZOOM_BASE_SHIFT);

/* Increments to reach next bucket in hash table */
//static const uint GEN_HASHX_INC = 1;
//static const uint GEN_HASHY_INC = 1 << GEN_HASHX_BITS;

/* Mask to wrap-around buckets */
//static const uint GEN_HASHX_MASK =  (1 << GEN_HASHX_BITS) - 1;
//static const uint GEN_HASHY_MASK = ((1 << GEN_HASHY_BITS) - 1) << GEN_HASHX_BITS;

uint _returned_refit_capacity;        ///< Stores the capacity after a refit operation.
uint16_t _returned_mail_refit_capacity; ///< Stores the mail capacity after a refit operation (Aircraft only).
CargoArray _returned_vehicle_capacities; ///< Stores the cargo capacities after a vehicle build operation


/** The pool with all our precious vehicles. */
VehiclePool _vehicle_pool("Vehicle");
INSTANTIATE_POOL_METHODS(Vehicle)

static btree::btree_set<VehicleID> _vehicles_to_pay_repair;
static btree::btree_set<VehicleID> _vehicles_to_sell;

btree::btree_multimap<VehicleID, PendingSpeedRestrictionChange> _pending_speed_restriction_change_map;

/**
 * Determine shared bounds of all sprites.
 * @param[out] bounds Shared bounds.
 */
Rect16 VehicleSpriteSeq::GetBounds() const
{
	Rect16 bounds;
	bounds.left = bounds.top = bounds.right = bounds.bottom = 0;
	for (uint i = 0; i < this->count; ++i) {
		const Sprite *spr = GetSprite(this->seq[i].sprite, SpriteType::Normal, {});
		if (i == 0) {
			bounds.left = spr->x_offs;
			bounds.top  = spr->y_offs;
			bounds.right  = spr->width  + spr->x_offs - 1;
			bounds.bottom = spr->height + spr->y_offs - 1;
		} else {
			if (spr->x_offs < bounds.left) bounds.left = spr->x_offs;
			if (spr->y_offs < bounds.top)  bounds.top  = spr->y_offs;
			int right  = spr->width  + spr->x_offs - 1;
			int bottom = spr->height + spr->y_offs - 1;
			if (right  > bounds.right)  bounds.right  = right;
			if (bottom > bounds.bottom) bounds.bottom = bottom;
		}
	}
	return bounds;
}

/**
 * Draw the sprite sequence.
 * @param x X position
 * @param y Y position
 * @param default_pal Vehicle palette
 * @param force_pal Whether to ignore individual palettes, and draw everything with \a default_pal.
 */
void VehicleSpriteSeq::Draw(int x, int y, PaletteID default_pal, bool force_pal) const
{
	for (uint i = 0; i < this->count; ++i) {
		PaletteID pal = force_pal || !this->seq[i].pal ? default_pal : this->seq[i].pal;
		DrawSprite(this->seq[i].sprite, pal, x, y);
	}
}

/**
 * Function to tell if a vehicle needs to be autorenewed
 * @param *c The vehicle owner
 * @param use_renew_setting Should the company renew setting be considered?
 * @return true if the vehicle is old enough for replacement
 */
bool Vehicle::NeedsAutorenewing(const Company *c, bool use_renew_setting) const
{
	/* We can always generate the Company pointer when we have the vehicle.
	 * However this takes time and since the Company pointer is often present
	 * when this function is called then it's faster to pass the pointer as an
	 * argument rather than finding it again. */
	dbg_assert(c == Company::Get(this->owner));

	if (use_renew_setting && !c->settings.engine_renew) return false;
	if (this->age - this->max_age < (c->settings.engine_renew_months * 30)) return false;

	/* Only engines need renewing */
	if (this->type == VehicleType::Train && !Train::From(this)->IsEngine()) return false;

	return true;
}

/**
 * Service a vehicle and all subsequent vehicles in the consist
 *
 * @param *v The vehicle or vehicle chain being serviced
 */
void VehicleServiceInDepot(Vehicle *v)
{
	dbg_assert(v != nullptr);
	if (v->type == VehicleType::Train) {
		Train *t = Train::From(v);
		/* Maintenance covers the whole physical chain, which may extend
		 * before the primary vehicle when it is not the chain head. */
		for (Train *u = t->First(); u != nullptr; u = u->Next()) {
			if (u->IsEngine() || u->IsRearDualheaded()) {
				u->flags.Reset({VehicleRailFlag::NeedRepair, VehicleRailFlag::HasHitRoadVehicle, VehicleRailFlag::ConsistBreakdown});
				u->critical_breakdown_count = 0;
				const RailVehicleInfo &rvi = u->GetEngine()->VehInfo<RailVehicleInfo>();
				u->vcache.cached_max_speed = rvi.max_speed;
			}
		}
		/* A wagon can lead a train as well. */
		if (t->IsPrimaryVehicle()) {
			t->flags.Reset(VehicleRailFlag::BreakdownBraking);
			t->flags.Reset(VehicleRailFlagsIsBroken);
			/* Cache recomputation always runs on the chain head. */
			t->First()->ConsistChanged(CCF_REFIT);
		}
	} else if (v->type == VehicleType::Road) {
		RoadVehicle::From(v)->critical_breakdown_count = 0;
	} else if (v->type == VehicleType::Ship) {
		Ship::From(v)->critical_breakdown_count = 0;
	}
	v->vehstatus.Reset(VehState::AircraftBroken);
	v->vehicle_flags.Reset(VehicleFlag::ReplacementPending);
	SetWindowDirty(WindowClass::VehicleDetails, v->index); // ensure that last service date and reliability are updated

	do {
		v->date_of_last_service = EconTime::CurDate();
		v->date_of_last_service_newgrf = CalTime::CurDate();
		if (_settings_game.vehicle.pay_for_repair && v->breakdowns_since_last_service > 0) {
			_vehicles_to_pay_repair.insert(v->index);
		} else {
			v->breakdowns_since_last_service = 0;
		}
		v->reliability = v->GetEngine()->reliability;
		/* Prevent vehicles from breaking down directly after exiting the depot. */
		v->breakdown_chance = 0;
		v->breakdown_ctr = 0;
		v = v->Next();
	} while (v != nullptr && v->HasEngineType());
}

/**
 * Check if the vehicle needs to go to a depot in near future (if a opportunity presents itself) for service or replacement.
 *
 * @see NeedsAutomaticServicing()
 * @return true if the vehicle should go to a depot if a opportunity presents itself.
 */
bool Vehicle::NeedsServicing() const
{
	/* Stopped or crashed vehicles will not move, as such making unmovable
	 * vehicles to go for service is lame. */
	if (this->vehstatus.Any({VehState::Stopped, VehState::Crashed})) return false;

	bool service_not_due;
	/* Service intervals can be measured in different units, which we handle individually. */
	if (this->ServiceIntervalIsPercent()) {
		/* Service interval is in percents, check all engines when using improved breakdowns. */
		const auto interval = this->GetServiceInterval();
		bool is_due = (this->reliability < this->GetEngine()->reliability * (100 - interval) / 100);

		if (!is_due && this->type == VehicleType::Train && _settings_game.vehicle.improved_breakdowns && Train::From(this)->tcache.cached_num_engines > 1) {
			for (const Vehicle *u = this->Next(); u != nullptr; u = u->Next()) {
				if (Train::From(u)->IsEngine() || Train::From(u)->IsMultiheaded()) {
					if (u->reliability < u->GetEngine()->reliability * (100 - interval) / 100) {
						is_due = true;
						break;
					}
				}
			}
		}

		service_not_due = !is_due;
	} else if (EconTime::UsingWallclockUnits()) {
		/* Service interval is in minutes. */
		service_not_due = (this->date_of_last_service + (this->GetServiceInterval() * EconTime::DAYS_IN_ECONOMY_WALLCLOCK_MONTH) >= EconTime::CurDate());
	} else {
		/* Service interval is in days. */
		service_not_due = (this->date_of_last_service + this->GetServiceInterval() >= EconTime::CurDate());
	}

	/* Are we ready for the next service cycle? */
	bool needs_service = true;
	const Company *c = Company::Get(this->owner);
	if (service_not_due
			&& !(this->type == VehicleType::Train && Train::From(this)->flags.Test(VehicleRailFlag::ConsistBreakdown) && Train::From(this)->ConsistNeedsRepair())
			&& !(this->type == VehicleType::Road && RoadVehicle::From(this)->critical_breakdown_count > 0)
			&& !(this->type == VehicleType::Ship && Ship::From(this)->critical_breakdown_count > 0)) {
		needs_service = false;
	}

	if (!needs_service && !this->vehicle_flags.Test(VehicleFlag::ReplacementPending)) {
		return false;
	}

	/* If we're servicing anyway, because we have not disabled servicing when
	 * there are no breakdowns or we are playing with breakdowns, bail out. */
	if (needs_service && (!_settings_game.order.no_servicing_if_no_breakdowns ||
			_settings_game.difficulty.vehicle_breakdowns != VehicleBreakdowns::None)) {
		return true;
	}

	/* Is vehicle old and renewing is enabled */
	if (needs_service && this->NeedsAutorenewing(c, true)) {
		return true;
	}

	if (this->type == VehicleType::Train) {
		const TemplateVehicle *tv = GetTemplateVehicleByGroupIDRecursive(this->group_id);
		if (tv != nullptr) {
			return ShouldServiceTrainForTemplateReplacement(Train::From(this), tv);
		}
	}

	/* Test whether there is some pending autoreplace.
	 * Note: We do this after the service-interval test.
	 * There are a lot more reasons for autoreplace to fail than we can test here reasonably. */
	bool pending_replace = false;
	Money needed_money = c->settings.engine_renew_money;
	if (needed_money > GetAvailableMoney(c->index)) return false;

	for (const Vehicle *v = this; v != nullptr; v = (v->type == VehicleType::Train) ? Train::From(v)->GetNextUnit() : nullptr) {
		bool replace_when_old = false;
		EngineID new_engine = EngineReplacementForCompany(c, v->engine_type, v->group_id, &replace_when_old);

		/* Check engine availability */
		if (new_engine == EngineID::Invalid() || !Engine::Get(new_engine)->company_avail.Test(v->owner)) continue;
		/* Is the vehicle old if we are not always replacing? */
		if (replace_when_old && !v->NeedsAutorenewing(c, false)) continue;

		/* Check refittability */
		CargoTypes available_cargo_types, union_mask;
		GetArticulatedRefitMasks(new_engine, true, &union_mask, &available_cargo_types);

		/* Is this a multi-cargo ship? */
		if (union_mask.Any() && v->type == VehicleType::Ship && v->Next() != nullptr) {
			CargoTypes cargoes{};
			for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
				if (u->cargo_type != INVALID_CARGO && u->GetEngine()->CanCarryCargo()) {
					cargoes.Set(u->cargo_type);
				}
			}
			if (!HasAtMostOneBit(cargoes)) {
				/* Ship has more than one cargo, special handling */
				if (!AutoreplaceMultiPartShipWouldSucceed(new_engine, v, cargoes)) continue;
				union_mask = CargoTypes{};
			}
		}

		/* Is there anything to refit? */
		if (union_mask.Any()) {
			CargoType cargo_type;
			CargoTypes cargo_mask = GetCargoTypesOfArticulatedVehicle(v, &cargo_type);
			if (!HasAtMostOneBit(cargo_mask.base())) {
				CargoTypes new_engine_default_cargoes = GetCargoTypesOfArticulatedParts(new_engine);
				if ((cargo_mask & new_engine_default_cargoes) != cargo_mask) {
					/* We cannot refit to mixed cargoes in an automated way */
					continue;
				}
				/* engine_type is already a mixed cargo type which matches the incoming vehicle by default, no refit required */
			} else {
				/* Did the old vehicle carry anything? */
				if (cargo_type != INVALID_CARGO) {
					/* We can't refit the vehicle to carry the cargo we want */
					if (!available_cargo_types.Test(cargo_type)) continue;
				}
			}
		}

		/* Check money.
		 * We want 2*(the price of the new vehicle) without looking at the value of the vehicle we are going to sell. */
		pending_replace = true;
		needed_money += 2 * Engine::Get(new_engine)->GetCost();
		if (needed_money > GetAvailableMoney(c->index)) return false;
	}

	return pending_replace;
}

/**
 * Check whether the service interval has elapsed, independent of the
 * no-servicing-if-no-breakdowns and breakdowns settings.
 * @return true if the vehicle is due for its periodic service.
 */
bool Vehicle::IsServiceIntervalDue() const
{
	bool service_not_due;
	if (this->ServiceIntervalIsPercent()) {
		service_not_due = (this->reliability >= this->GetEngine()->reliability * (100 - this->GetServiceInterval()) / 100);
	} else if (EconTime::UsingWallclockUnits()) {
		service_not_due = (this->date_of_last_service + (this->GetServiceInterval() * EconTime::DAYS_IN_ECONOMY_WALLCLOCK_MONTH) >= EconTime::CurDate());
	} else {
		service_not_due = (this->date_of_last_service + this->GetServiceInterval() >= EconTime::CurDate());
	}
	return !service_not_due;
}

/**
 * Checks if the current order should be interrupted for a service-in-depot order.
 * @see NeedsServicing()
 * @return true if the current order should be interrupted.
 */
bool Vehicle::NeedsAutomaticServicing() const
{
	if (this->type == VehicleType::Train && _settings_game.vehicle.train_no_depot_temporary_stop) return false;
	if (this->HasDepotOrder()) return false;
	if (this->current_order.IsType(OT_LOADING)) return false;
	if (this->current_order.IsType(OT_LOADING_ADVANCE)) return false;
	if (this->current_order.IsType(OT_WAIT_COUPLE)) return false;
	if (this->current_order.IsType(OT_GOTO_COUPLE)) return false;
	if (this->current_order.IsType(OT_GOTO_DEPOT) && !this->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::Service)) return false;
	return NeedsServicing();
}

uint Vehicle::Crash(bool)
{
	assert(!this->vehstatus.Test(VehState::Crashed));
	assert(this->Previous() == nullptr); // IsPrimaryVehicle fails for free-wagon-chains

	uint pass = 0;
	/* Stop the vehicle. */
	if (this->IsPrimaryVehicle()) {
		this->vehstatus.Set(VehState::Stopped);
	}
	/* crash all wagons, and count passengers */
	for (Vehicle *v = this; v != nullptr; v = v->Next()) {
		/* We do not transfer reserver cargo back, so TotalCount() instead of StoredCount() */
		if (IsCargoInClass(v->cargo_type, CargoClass::Passengers)) pass += v->cargo.TotalCount();
		v->vehstatus.Set(VehState::Crashed);
		v->MarkAllViewportsDirty();
		v->InvalidateImageCache();
	}

	this->StopSeparation();

	/* Dirty some windows */
	InvalidateVehicleListWindows(this->type);
	SetWindowWidgetDirty(WindowClass::VehicleView, this->index, WID_VV_START_STOP);
	SetWindowDirty(WindowClass::VehicleDetails, this->index);
	SetWindowDirty(WindowClass::VehicleDepot, VehicleDepotWindowNumber(this->GetMovingFront()));

	delete this->cargo_payment;
	assert(this->cargo_payment == nullptr); // cleared by ~CargoPayment

	return RandomRange(pass + 1); // Randomise deceased passengers.
}

/**
 * Update cache of whether the vehicle should be drawn (i.e. if it isn't hidden, or it is in a tunnel but being shown transparently)
 * @return whether to show vehicle
 */
void Vehicle::UpdateIsDrawn()
{
	bool drawn = !this->vehstatus.Test(VehState::Hidden);
	if (!drawn && IsTransparencySet(TransparencyOption::Tunnels)) {
		if (this->type == VehicleType::Train) {
			/* Underground parts retain their individual track and direction.
			 * Use the normal shadow sprite, except inside a closed depot. */
			const Train *part = Train::From(this);
			drawn = IsTrainPartInsideRailSpan(part) ||
					(!part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) && IsTrainOnBuriedRail(part));
		} else if (this->type == VehicleType::Road) {
			drawn = RoadVehicle::From(this)->state == RVSB_WORMHOLE;
		}
	}

	AssignBit(this->vcache.cached_veh_flags, VCF_IS_DRAWN, drawn && !this->IsVirtualOrCarried());
}

void UpdateAllVehiclesIsDrawn()
{
	for (Vehicle *v : Vehicle::Iterate()) { v->UpdateIsDrawn(); }
}

/**
 * Displays a "NewGrf Bug" error message for a engine, and pauses the game if not networking.
 * @param engine The engine that caused the problem
 * @param part1  Part 1 of the error message, taking the grfname as parameter 1
 * @param part2  Part 2 of the error message, taking the engine as parameter 2
 * @param bug_type Flag to check and set in grfconfig
 * @param critical Shall the "OpenTTD might crash"-message be shown when the player tries to unpause?
 */
void ShowNewGrfVehicleError(EngineID engine, StringID part1, StringID part2, GRFBug bug_type, bool critical)
{
	const Engine *e = Engine::Get(engine);
	GRFConfig *grfconfig = GetGRFConfig(e->GetGRFID());

	/* Missing GRF. Nothing useful can be done in this situation. */
	if (grfconfig == nullptr) return;

	if (!grfconfig->grf_bugs.Test(bug_type)) {
		grfconfig->grf_bugs.Set(bug_type);
		ShowErrorMessage(GetEncodedString(part1, grfconfig->GetName()),
			GetEncodedString(part2, std::monostate{}, engine), WarningLevel::Critical);
		if (!_networking) Command<Commands::Pause>::Do(DoCommandFlag::Execute, critical ? PauseMode::Error : PauseMode::Normal, true);
	}

	std::array<StringParameter, 2> params = { grfconfig->GetName(), engine };

	std::string log_msg;
	auto log = [&](StringID str) {
		std::string msg = GetStringWithArgs(str, params);
		std::string_view start = strip_leading_colours(msg);
		Debug(grf, 0, "{}", start);
		log_msg += start;
	};

	log(part1);

	log_msg += ", ";

	log(part2);

	AppendSpecialEventsLogEntry(std::move(log_msg));
}

/**
 * Logs a bug in GRF and shows a warning message if this
 * is for the first time this happened.
 * @param u first vehicle of chain
 */
void VehicleLengthChanged(const Vehicle *u)
{
	/* show a warning once for each engine in whole game and once for each GRF after each game load */
	const Engine *engine = u->GetEngine();
	if (engine->grf_prop.grffile == nullptr) {
		// This can be reached if an engine is unexpectedly no longer attached to a GRF at all
		if (GamelogGRFBugReverse({}, engine->grf_prop.local_id)) {
			ShowNewGrfVehicleError(u->engine_type, STR_NEWGRF_BROKEN, STR_NEWGRF_BROKEN_VEHICLE_LENGTH, GRFBug::VehLength, true);
		}
		return;
	}
	GrfID grfid = engine->grf_prop.grfid;
	GRFConfig *grfconfig = GetGRFConfig(grfid);
	if (GamelogGRFBugReverse(grfid, engine->grf_prop.local_id) || !grfconfig->grf_bugs.Test(GRFBug::VehLength)) {
		ShowNewGrfVehicleError(u->engine_type, STR_NEWGRF_BROKEN, STR_NEWGRF_BROKEN_VEHICLE_LENGTH, GRFBug::VehLength, true);
	}
}

/**
 * Vehicle constructor.
 * @param index The index within the vehicle pool.
 * @param type Type of the new vehicle.
 */
Vehicle::Vehicle(VehicleID index, VehicleType type) : VehiclePool::PoolItem<&_vehicle_pool>(index)
{
	this->type               = type;
	this->coord.left         = INVALID_COORD;
	this->group_id           = DEFAULT_GROUP;
	this->fill_percent_te_id = INVALID_TE_ID;
	this->first              = this;
	this->last               = this;
	this->colourmap          = PAL_NONE;
	this->cargo_age_counter  = 1;
	this->last_station_visited = StationID::Invalid();
	this->last_loading_station = StationID::Invalid();
	this->last_loading_tick = StateTicks{0};
	this->cur_image_valid_dir  = Direction::Invalid;
	this->vcache.cached_veh_flags = 0;
}

using VehicleTypeTileHash = robin_hood::unordered_map<TileIndex, VehicleID>;
static VehicleTypeIndexArray<VehicleTypeTileHash> _vehicle_tile_hashes;

/**
 * Returns the first vehicle on a specific location, this should be iterated using Vehicle::HashTileNext.
 * @note Use #GetFirstVehicleOnPos when you have the intention that all vehicles should be iterated over using Vehicle::HashTileNext. The iteration order is deterministic: vehicles on a tile are ordered by ascending VehicleID.
 * @param tile The location on the map
 * @param type The vehicle type
 * @return First vehicle or nullptr.
 */
Vehicle *GetFirstVehicleOnTile(TileIndex tile, VehicleType type)
{
	VehicleTypeTileHash &vhash = _vehicle_tile_hashes[type];

	auto iter = vhash.find(tile);
	if (iter != vhash.end()) {
		return Vehicle::Get(iter->second);
	} else {
		return nullptr;
	}
}

/**
 * Iterator constructor.
 * Find first vehicle near (x, y).
 * @param x The center X-coordinate.
 * @param y The center Y-coordinate.
 * @param max_dist The distance around the center to consider.
 */
VehiclesNearTileXYBaseIterator::VehiclesNearTileXYBaseIterator(int32_t x, int32_t y, uint max_dist, VehicleType veh_type) : veh_type(veh_type)
{
	/* There are no negative tile coordinates */
	this->pos_rect.left = std::max<int>(0, x - max_dist);
	this->pos_rect.right = std::max<int>(0, x + max_dist);
	this->pos_rect.top = std::max<int>(0, y - max_dist);
	this->pos_rect.bottom = std::max<int>(0, y + max_dist);

	/* Hash area to scan */
	this->hxmin = this->hx = this->pos_rect.left / TILE_SIZE;
	this->hxmax = this->pos_rect.right / TILE_SIZE;
	this->hymin = this->hy = this->pos_rect.top / TILE_SIZE;
	this->hymax = this->pos_rect.bottom / TILE_SIZE;

	VehicleTypeTileHash &vhash = _vehicle_tile_hashes[this->veh_type];
	auto iter = vhash.find(TileXY(this->hx, this->hy));
	if (iter != vhash.end()) {
		this->current_veh = Vehicle::Get(iter->second);
	} else {
		this->current_veh = nullptr;
		this->SkipEmptyBuckets();
	}
	this->SkipFalseMatches();
}

/**
 * Advance the internal state to the next potential vehicle.
 */
void VehiclesNearTileXYBaseIterator::Increment()
{
	dbg_assert(this->current_veh != nullptr);
	this->current_veh = this->current_veh->hash_tile_next;
	this->SkipEmptyBuckets();
}

/**
 * Advance the internal state until we reach a non-empty bucket, or the end.
 */
void VehiclesNearTileXYBaseIterator::SkipEmptyBuckets()
{
	while (this->current_veh == nullptr) {
		if (this->hx != this->hxmax) {
			this->hx++;
		} else if (this->hy != this->hymax) {
			this->hx = this->hxmin;
			this->hy++;
		} else {
			return;
		}
		VehicleTypeTileHash &vhash = _vehicle_tile_hashes[this->veh_type];
		auto iter = vhash.find(TileXY(this->hx, this->hy));
		if (iter != vhash.end()) {
			this->current_veh = Vehicle::Get(iter->second);
		} else {
			this->current_veh = nullptr;
		}
	}
}

/**
 * Advance the internal state until it reaches a vehicle within the search area.
 */
void VehiclesNearTileXYBaseIterator::SkipFalseMatches()
{
	while (this->current_veh != nullptr && !this->pos_rect.Contains({this->current_veh->x_pos, this->current_veh->y_pos})) this->Increment();
}

/**
 * Ensure there is no vehicle at the ground at the given position.
 * @param tile Position to examine.
 * @return Succeeded command (ground is free) or failed command (a vehicle is found).
 */
CommandCost EnsureNoVehicleOnGround(TileIndex tile)
{
	if (IsAirportTile(tile)) {
		const int z = GetTileMaxPixelZ(tile);
		for (const Aircraft *v : VehiclesOnTile<VehicleType::Aircraft>(tile)) {
			if (v->subtype == AIR_SHADOW) continue;
			if (v->z_pos > z) continue;

			return CommandCost(STR_ERROR_AIRCRAFT_IN_THE_WAY);
		}
		return CommandCost();
	}

	if (IsTileType(tile, TileType::Railway) || IsLevelCrossingTile(tile) || HasStationTileRail(tile) || IsRailTunnelBridgeTile(tile)) {
		for (const Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
			if (IsTrainInUndergroundLayer(t)) continue;
			return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}
	}
	if (IsTileType(tile, TileType::Road) || IsAnyRoadStopTile(tile) || (IsTileType(tile, TileType::TunnelBridge) && GetTunnelBridgeTransportType(tile) == TransportType::Road)) {
		for (const RoadVehicle *rv : VehiclesOnTile<VehicleType::Road>(tile)) {
			if (rv->buried_level != INT16_MIN) continue;
			return CommandCost(STR_ERROR_ROAD_VEHICLE_IN_THE_WAY);
		}
	}
	if (HasTileWaterClass(tile) || (IsBridgeTile(tile) && GetTunnelBridgeTransportType(tile) == TransportType::Water)) {
		if (GetFirstVehicleOnTile(tile, VehicleType::Ship) != nullptr) {
			return CommandCost(STR_ERROR_SHIP_IN_THE_WAY);
		}
	}

	return CommandCost();
}

/**
 * Ensure there is no aircraft in the way at the given position.
 * @param tile Position to examine.
 * @return Succeeded command (ground is free) or failed command (a vehicle is found).
 */
CommandCost EnsureFreeHangar(TileIndex tile)
{
	int z = GetTileMaxPixelZ(tile) + 1;

	/* Check for aircraft on the hangar tile. */
	for (const Aircraft *a : VehiclesOnTile<VehicleType::Aircraft>(tile)) {
		if (a->subtype == AIR_SHADOW) continue;
		if (a->z_pos > z) continue;
		return CommandCost(STR_ERROR_AIRCRAFT_IN_THE_WAY);
	}

	return CommandCost();
}

bool IsTrainCollidableRoadVehicleOnGround(TileIndex tile)
{
	for (const RoadVehicle *rv : VehiclesOnTile<VehicleType::Road>(tile)) {
		if (rv->buried_level != INT16_MIN) continue;
		if (!_roadtypes_non_train_colliding.Test(rv->roadtype)) return true;
	}

	return false;
}

/**
 * Finds vehicle in tunnel / bridge
 * @param tile first end
 * @param endtile second end
 * @param ignore Ignore this vehicle when searching
 * @param mode Whether to only find vehicles which are passing across the bridge/tunnel or on connecting bridge head track pieces, or only on primary track type pieces
 * @return Succeeded command (if tunnel/bridge is free) or failed command (if a vehicle is using the tunnel/bridge).
 */
CommandCost TunnelBridgeIsFree(TileIndex tile, TileIndex endtile, const Vehicle *ignore, TunnelBridgeIsFreeMode mode)
{
	/* Value v is not safe in MP games, however, it is used to generate a local
	 * error message only (which may be different for different machines).
	 * Such a message does not affect MP synchronisation.
	 */

	const VehicleType type = static_cast<VehicleType>(GetTunnelBridgeTransportType(tile));
	for (TileIndex t : { tile, endtile }) {
		for (const Vehicle *v : VehiclesOnTile(t, type)) {
			if (v == ignore) continue;

			if (type == VehicleType::Train && mode != TBIFM_ALL && IsBridge(t)) {
				TrackBits vehicle_track = Train::From(v)->track;
				if (!(vehicle_track & TRACK_BIT_WORMHOLE)) {
					if (mode == TBIFM_ACROSS_ONLY && !(GetAcrossBridgePossibleTrackBits(t) & vehicle_track)) continue;
					if (mode == TBIFM_PRIMARY_ONLY && !(GetPrimaryTunnelBridgeTrackBits(t) & vehicle_track)) continue;
				}
			}

			return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY + to_underlying(v->type));
		}
	}

	return CommandCost();
}

struct FindTrainClosestToTunnelBridgeEndInfo {
	Train *best;     ///< The currently "best" vehicle we have found.
	int32_t best_pos;
	DiagDirection direction;

	FindTrainClosestToTunnelBridgeEndInfo(DiagDirection direction) : best(nullptr), best_pos(INT32_MIN), direction(direction) {}
};

/** Callback for Has/FindVehicleOnPos to find a train in a signalled tunnel/bridge */
static void FindClosestTrainToTunnelBridgeEndEnum(const Train *t, FindTrainClosestToTunnelBridgeEndInfo *info)
{
	if (IsTrainInUndergroundLayer(t)) return;
	/* Only look for train heads and tails. */
	if (t->Previous() != nullptr && t->Next() != nullptr) return;

	if (t->vehstatus.Test(VehState::Crashed)) return;

	if ((t->track & (TRACK_BIT_HORZ | TRACK_BIT_VERT)) != TRACK_BIT_NONE) {
		/* Check for vehicles on non-across track pieces of custom bridge head */
		if ((GetAcrossTunnelBridgeTrackBits(t->tile) & t->track & TRACK_BIT_ALL) == TRACK_BIT_NONE) return;
	}

	int32_t pos;
	switch (info->direction) {
		default: NOT_REACHED();
		case DiagDirection::NE: pos = -t->x_pos; break; // X: lower is better
		case DiagDirection::SE: pos =  t->y_pos; break; // Y: higher is better
		case DiagDirection::SW: pos =  t->x_pos; break; // X: higher is better
		case DiagDirection::NW: pos = -t->y_pos; break; // Y: lower is better
	}

	/* ALWAYS return the lowest ID (anti-desync!) if the coordinate is the same */
	if (pos > info->best_pos || (pos == info->best_pos && t->Primary()->index < info->best->index)) {
		info->best = t->Primary();
		info->best_pos = pos;
	}
}

Train *GetTrainClosestToTunnelBridgeEnd(TileIndex tile, TileIndex other_tile)
{
	FindTrainClosestToTunnelBridgeEndInfo info(ReverseDiagDir(GetTunnelBridgeDirection(tile)));
	for (const Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
		FindClosestTrainToTunnelBridgeEndEnum(t, &info);
	}
	for (const Train *t : VehiclesOnTile<VehicleType::Train>(other_tile)) {
		FindClosestTrainToTunnelBridgeEndEnum(t, &info);
	}
	return info.best;
}


struct GetAvailableFreeTilesInSignalledTunnelBridgeChecker {
	DiagDirection direction;
	int pos;
	int lowest_seen;
};

static void GetAvailableFreeTilesInSignalledTunnelBridgeEnum(const Train *v, GetAvailableFreeTilesInSignalledTunnelBridgeChecker *checker)
{
	if (IsTrainInUndergroundLayer(v)) return;
	/* Don't look at wagons between front and back of train. */
	if ((v->Previous() != nullptr && v->Next() != nullptr)) return;

	if ((v->track & (TRACK_BIT_HORZ | TRACK_BIT_VERT)) != TRACK_BIT_NONE) {
		/* Check for vehicles on non-across track pieces of custom bridge head */
		if ((GetAcrossTunnelBridgeTrackBits(v->tile) & v->track & TRACK_BIT_ALL) == TRACK_BIT_NONE) return;
	}

	int v_pos;
	switch (checker->direction) {
		default: NOT_REACHED();
		case DiagDirection::NE: v_pos = -v->x_pos + TILE_UNIT_MASK; break;
		case DiagDirection::SE: v_pos =  v->y_pos; break;
		case DiagDirection::SW: v_pos =  v->x_pos; break;
		case DiagDirection::NW: v_pos = -v->y_pos + TILE_UNIT_MASK; break;
	}
	if (v_pos > checker->pos && v_pos < checker->lowest_seen) {
		checker->lowest_seen = v_pos;
	}
}

int GetAvailableFreeTilesInSignalledTunnelBridgeWithStartOffset(TileIndex entrance, TileIndex exit, int offset)
{
	if (offset < 0) offset = 0;
	TileIndex tile = entrance;
	if (offset > 0) tile += offset * TileOffsByDiagDir(GetTunnelBridgeDirection(entrance));
	int free_tiles = GetAvailableFreeTilesInSignalledTunnelBridge(entrance, exit, tile);
	if (free_tiles != INT_MAX && offset > 0) free_tiles += offset;
	return free_tiles;
}

int GetAvailableFreeTilesInSignalledTunnelBridge(TileIndex entrance, TileIndex exit, TileIndex tile)
{
	GetAvailableFreeTilesInSignalledTunnelBridgeChecker checker;
	checker.direction = GetTunnelBridgeDirection(entrance);
	checker.lowest_seen = INT_MAX;
	switch (checker.direction) {
		default: NOT_REACHED();
		case DiagDirection::NE: checker.pos = -(int)(TileX(tile) * TILE_SIZE); break;
		case DiagDirection::SE: checker.pos =       (TileY(tile) * TILE_SIZE); break;
		case DiagDirection::SW: checker.pos =       (TileX(tile) * TILE_SIZE); break;
		case DiagDirection::NW: checker.pos = -(int)(TileY(tile) * TILE_SIZE); break;
	}

	for (const Train *t : VehiclesOnTile<VehicleType::Train>(entrance)) {
		GetAvailableFreeTilesInSignalledTunnelBridgeEnum(t, &checker);
	}
	for (const Train *t : VehiclesOnTile<VehicleType::Train>(exit)) {
		GetAvailableFreeTilesInSignalledTunnelBridgeEnum(t, &checker);
	}

	if (checker.lowest_seen == INT_MAX) {
		/* Remainder of bridge/tunnel is clear */
		return INT_MAX;
	}

	return (checker.lowest_seen - checker.pos) / TILE_SIZE;
}

/**
 * Tests if a vehicle interacts with the specified track bits.
 * All track bits interact except parallel #TRACK_BIT_HORZ or #TRACK_BIT_VERT.
 *
 * @param tile The tile.
 * @param track_bits The track bits.
 * @return \c true if no train that interacts, is found. \c false if a train is found.
 */
CommandCost EnsureNoTrainOnTrackBits(const TileIndex tile, const TrackBits track_bits)
{
	/* Value v is not safe in MP games, however, it is used to generate a local
	 * error message only (which may be different for different machines).
	 * Such a message does not affect MP synchronisation.
	 */
	for (const Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (IsTrainInUndergroundLayer(t)) continue;
		TrackBits rail_bits = track_bits;
		if (rail_bits & TRACK_BIT_WORMHOLE) {
			if (t->track & TRACK_BIT_WORMHOLE) return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
			rail_bits &= ~TRACK_BIT_WORMHOLE;
		} else if (t->track & TRACK_BIT_WORMHOLE) {
			continue;
		}
		if ((t->track != rail_bits) && !TracksOverlap(t->track | rail_bits)) continue;

		return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
	}
	return CommandCost();
}

/** Vehicles on board a carrier retain a location, but do not occupy the track below it.
 * Use the same membership rule for updates, load-time rebuilding and validation. */
static bool IsVehicleExcludedFromTileHash(const Vehicle *v)
{
	return v->type >= VehicleType::CompanyEnd || v->tile == INVALID_TILE || v->IsVirtualOrCarried() ||
			(v->tile == 0 && _settings_game.construction.freeform_edges);
}

void UpdateVehicleTileHash(Vehicle *v, bool remove)
{
	TileIndex old_hash_tile = v->hash_tile_current;
	TileIndex new_hash_tile;

	if (remove || IsVehicleExcludedFromTileHash(v)) {
		new_hash_tile = INVALID_TILE;
	} else {
		new_hash_tile = v->tile;
	}

	if (old_hash_tile == new_hash_tile) return;

	VehicleTypeTileHash &vhash = _vehicle_tile_hashes[v->type];

	/* Remove from the old position in the hash table */
	if (old_hash_tile != INVALID_TILE) {
		if (v->hash_tile_next != nullptr) v->hash_tile_next->hash_tile_prev = v->hash_tile_prev;
		if (v->hash_tile_prev != nullptr) {
			v->hash_tile_prev->hash_tile_next = v->hash_tile_next;
		} else {
			/* This was the first vehicle in the chain */
			if (v->hash_tile_next != nullptr) {
				vhash[old_hash_tile] = v->hash_tile_next->index;
			} else {
				vhash.erase(old_hash_tile);
			}
		}
	}

	/* Insert vehicle into the new tile's list in ascending VehicleID order. */
	if (new_hash_tile != INVALID_TILE) {
		auto res = vhash.insert({ new_hash_tile, v->index });
		if (res.second) {
			/* Insert took place; this is the only vehicle on the tile. */
			v->hash_tile_next = nullptr;
			v->hash_tile_prev = nullptr;
		} else {
			/* Key already existed: find the first vehicle with a higher ID. */
			Vehicle *next = Vehicle::Get(res.first->second);
			if (v->index < next->index) {
				/* New head of the tile list. */
				next->hash_tile_prev = v;
				v->hash_tile_next = next;
				v->hash_tile_prev = nullptr;
				res.first->second = v->index;
			} else {
				Vehicle *prev = nullptr;
				while (next != nullptr && next->index < v->index) {
					prev = next;
					next = next->hash_tile_next;
				}
				v->hash_tile_prev = prev;
				v->hash_tile_next = next;
				prev->hash_tile_next = v;
				if (next != nullptr) next->hash_tile_prev = v;
			}
		}
	}

	/* Remember current hash tile */
	v->hash_tile_current = new_hash_tile;
}

bool ValidateVehicleTileHash(const Vehicle *v)
{
	if (IsVehicleExcludedFromTileHash(v)) {
		return v->hash_tile_current == INVALID_TILE;
	}

	if (v->hash_tile_current != v->tile) return false;

	auto iter = _vehicle_tile_hashes[v->type].find(v->hash_tile_current);
	if (iter == _vehicle_tile_hashes[v->type].end()) return false;

	const Vehicle *prev = nullptr;
	for (const Vehicle *u = Vehicle::GetIfValid(iter->second); u != nullptr; prev = u, u = u->hash_tile_next) {
		if (u->hash_tile_prev != prev) return false;
		if (prev != nullptr && u->index <= prev->index) return false;
		if (u->hash_tile_current != v->hash_tile_current) return false;
		if (u == v) return true;
	}
	if (prev != nullptr && prev->hash_tile_next != nullptr) return false;

	return false;
}

/**
 * Compute a deterministic digest of the tile-hash iteration order across all
 * vehicle types. Tiles are sorted before hashing because unordered_map iteration
 * is not deterministic; within a tile, vehicles are hashed in linked-list order.
 * @return FNV-1a 64-bit digest of the tile hash order.
 */
uint64_t ComputeVehicleTileHashOrderDigest()
{
	uint64_t digest = 14695981039346656037ULL;
	auto feed = [&digest](uint64_t value) {
		for (uint i = 0; i < sizeof(value); ++i) {
			digest ^= (value >> (i * 8)) & 0xFF;
			digest *= 1099511628211ULL;
		}
	};

	for (VehicleType type = VehicleType::Begin; type < VehicleType::CompanyEnd; ++type) {
		const VehicleTypeTileHash &vhash = _vehicle_tile_hashes[type];
		std::vector<TileIndex> tiles;
		tiles.reserve(vhash.size());
		for (const auto &pair : vhash) tiles.push_back(pair.first);
		std::sort(tiles.begin(), tiles.end());

		for (TileIndex tile : tiles) {
			feed(static_cast<uint64_t>(type));
			feed(tile.base());
			auto iter = vhash.find(tile);
			for (const Vehicle *v = Vehicle::GetIfValid(iter->second); v != nullptr; v = v->hash_tile_next) {
				feed(v->index.base());
			}
		}
	}
	return digest;
}

static std::array<Vehicle *, 1 << (GEN_HASHX_BITS + GEN_HASHY_BITS)> _vehicle_viewport_hash{};

static void UpdateVehicleViewportHash(Vehicle *v, int x, int y)
{
	/* If the vehicle did not move and is already in the hash, nothing to do.
	 * Note: the hash position is tracked via the linked-list pointers, not via
	 * v->coord, so interleaved immediate/deferred updates cannot corrupt the
	 * hash (each update removes the vehicle from its actual bucket first). */
	if (v->hash_viewport_prev != nullptr && x == v->coord.left && y == v->coord.top) return;

	/* remove from hash table (based on actual position, not v->coord) */
	if (v->hash_viewport_prev != nullptr) {
		if (v->hash_viewport_next != nullptr) v->hash_viewport_next->hash_viewport_prev = v->hash_viewport_prev;
		*v->hash_viewport_prev = v->hash_viewport_next;
		v->hash_viewport_prev = nullptr;
		v->hash_viewport_next = nullptr;
	}

	/* insert into hash table? */
	if (x != INVALID_COORD) {
		Vehicle **new_hash = &_vehicle_viewport_hash[GetViewportHash(x, y)];
		v->hash_viewport_next = *new_hash;
		if (v->hash_viewport_next != nullptr) v->hash_viewport_next->hash_viewport_prev = &v->hash_viewport_next;
		v->hash_viewport_prev = new_hash;
		*new_hash = v;
	}
}

struct ViewportHashDeferredItem {
	Vehicle *v;
	int new_hash;
	int old_hash;
};
static std::vector<ViewportHashDeferredItem> _viewport_hash_deferred;

static void UpdateVehicleViewportHashDeferred(Vehicle *v, int x, int y)
{
	/* If the vehicle did not move and is already in the hash, nothing to do. */
	if (v->hash_viewport_prev != nullptr && x == v->coord.left && y == v->coord.top) return;

	int new_hash = (x == INVALID_COORD) ? INVALID_COORD : GetViewportHash(x, y);
	_viewport_hash_deferred.push_back({ v, new_hash, INVALID_COORD });
}

static void ProcessDeferredUpdateVehicleViewportHashes()
{
	for (const ViewportHashDeferredItem &item : _viewport_hash_deferred) {
		Vehicle *v = item.v;

		/* remove from hash table (based on actual position, not v->coord) */
		if (v->hash_viewport_prev != nullptr) {
			if (v->hash_viewport_next != nullptr) v->hash_viewport_next->hash_viewport_prev = v->hash_viewport_prev;
			*v->hash_viewport_prev = v->hash_viewport_next;
			v->hash_viewport_prev = nullptr;
			v->hash_viewport_next = nullptr;
		}

		/* insert into hash table? */
		if (item.new_hash != INVALID_COORD) {
			Vehicle **new_hash = &_vehicle_viewport_hash[item.new_hash];
			v->hash_viewport_next = *new_hash;
			if (v->hash_viewport_next != nullptr) v->hash_viewport_next->hash_viewport_prev = &v->hash_viewport_next;
			v->hash_viewport_prev = new_hash;
			*new_hash = v;
		}
	}
	_viewport_hash_deferred.clear();
}

void ResetVehicleHash()
{
	for (Vehicle *v : Vehicle::Iterate()) {
		v->hash_tile_next = nullptr;
		v->hash_tile_prev = nullptr;
		v->hash_tile_current = INVALID_TILE;
		v->hash_viewport_next = nullptr;
		v->hash_viewport_prev = nullptr;
		v->coord.left = INVALID_COORD;
		v->coord.top = INVALID_COORD;
	}
	_vehicle_viewport_hash.fill(nullptr);
	for (VehicleTypeTileHash &vhash : _vehicle_tile_hashes) {
		vhash.clear();
	}
}

void ResetVehicleColourMap()
{
	for (Vehicle *v : Vehicle::Iterate()) { v->colourmap = PAL_NONE; }
}

/**
 * List of vehicles that should check for autoreplace this tick.
 * Mapping of vehicle -> leave depot immediately after autoreplace.
 */
static btree::btree_map<VehicleID, bool> _vehicles_to_autoreplace;

/**
 * List of vehicles that are issued for template replacement this tick.
 */
static btree::btree_set<VehicleID> _vehicles_to_templatereplace;

void InitializeVehicles()
{
	_vehicles_to_autoreplace.clear();
	ResetVehicleHash();
	ResetDisasterVehicleTargeting();
}

uint CountVehiclesInChain(const Vehicle *v)
{
	uint count = 0;
	do count++; while ((v = v->Next()) != nullptr);
	return count;
}

/**
 * Check if a vehicle is counted in num_engines in each company struct
 * @return true if the vehicle is counted in num_engines
 */
bool Vehicle::IsEngineCountable() const
{
	if (!this->IsCompanyStatisticsCountable()) return false;
	switch (this->type) {
		case VehicleType::Aircraft: return Aircraft::From(this)->IsNormalAircraft(); // don't count plane shadows and helicopter rotors
		case VehicleType::Train:
			return !this->IsArticulatedPart() && // tenders and other articulated parts
					!Train::From(this)->IsRearDualheaded(); // rear parts of multiheaded engines
		case VehicleType::Road: return RoadVehicle::From(this)->IsFrontEngine();
		case VehicleType::Ship: return Ship::From(this)->IsPrimaryVehicle();
		default: return false; // Only count company buildable vehicles
	}
}

/**
 * Check whether Vehicle::engine_type has any meaning.
 * @return true if the vehicle has a usable engine type.
 */
bool Vehicle::HasEngineType() const
{
	switch (this->type) {
		case VehicleType::Aircraft: return Aircraft::From(this)->IsNormalAircraft();
		case VehicleType::Train:
		case VehicleType::Road:
		case VehicleType::Ship: return true;
		default: return false;
	}
}

/**
 * Retrieves the engine of the vehicle.
 * @return Engine of the vehicle.
 * @pre HasEngineType() == true
 */
const Engine *Vehicle::GetEngine() const
{
	return Engine::Get(this->engine_type);
}

/**
 * Retrieve the NewGRF the vehicle is tied to.
 * This is the GRF providing the Action 3 for the engine type.
 * @return NewGRF associated to the vehicle.
 */
const GRFFile *Vehicle::GetGRF() const
{
	return this->GetEngine()->GetGRF();
}

/**
 * Retrieve the GRF ID of the NewGRF the vehicle is tied to.
 * This is the GRF providing the Action 3 for the engine type.
 * @return GRF ID of the associated NewGRF.
 */
GrfID Vehicle::GetGRFID() const
{
	return this->GetEngine()->GetGRFID();
}

/**
 * Handle the pathfinding result, especially the lost status.
 * If the vehicle is now lost and wasn't previously fire an
 * event to the AIs and a news message to the user. If the
 * vehicle is not lost anymore remove the news message.
 * @param path_found Whether the vehicle has a path to its destination.
 */
void Vehicle::HandlePathfindingResult(bool path_found)
{
	if (path_found) {
		/* Route found, is the vehicle marked with "lost" flag? */
		if (!this->vehicle_flags.Test(VehicleFlag::PathfinderLost)) return;

		/* Clear the flag as the PF's problem was solved. */
		this->vehicle_flags.Reset(VehicleFlag::PathfinderLost);
		if (this->type == VehicleType::Ship) {
			Ship::From(this)->lost_count = 0;
		}

		SetWindowWidgetDirty(WindowClass::VehicleView, this->index, WID_VV_START_STOP);
		DirtyVehicleListWindowForVehicle(this);

		/* Delete the news item. */
		DeleteVehicleNews(this->index, AdviceType::VehicleLost);
		return;
	}

	if (!this->vehicle_flags.Test(VehicleFlag::PathfinderLost)) {
		SetWindowWidgetDirty(WindowClass::VehicleView, this->index, WID_VV_START_STOP);
		DirtyVehicleListWindowForVehicle(this);
	}

	/* Unbunching data is no longer valid. */
	this->ResetDepotUnbunching();

	if (this->type == VehicleType::Ship) {
		this->vehicle_flags.Set(VehicleFlag::PathfinderLost);
		if (Ship::From(this)->lost_count == 255) return;
		Ship::From(this)->lost_count++;
		if (Ship::From(this)->lost_count != 16) return;
	} else {
		/* Were we already lost? */
		if (this->vehicle_flags.Test(VehicleFlag::PathfinderLost)) return;

		/* It is first time the problem occurred, set the "lost" flag. */
		this->vehicle_flags.Set(VehicleFlag::PathfinderLost);
	}

	/* Notify user about the event. */
	AI::NewEvent(this->owner, new ScriptEventVehicleLost(this->index));
	if (_settings_client.gui.lost_vehicle_warn && this->owner == _local_company) {
		AddVehicleAdviceNewsItem(AdviceType::VehicleLost, GetEncodedString(STR_NEWS_VEHICLE_IS_LOST, this->index), this->index);
	}
}

/** Destroy all stuff that (still) needs the virtual functions to work properly */
void Vehicle::PreDestructor()
{
	if (CleaningPool()) return;
	if (this->type == VehicleType::Train) {
		Train::From(this)->ClearSplitPartner();
		LeaveCoupleSlotQueue(this->index);
		_underground_detector_approaches.erase(this->index);
		/* The vehicle ID is immediately reusable after deletion. Release only
		 * this train's layered claim before another vehicle obtains the ID. */
		const auto claim = _underground_reservations.Claims().find(this->index);
		if (claim != _underground_reservations.Claims().end()) {
			_underground_reservations.ReleaseThrough(this->index, claim->second.route.size());
		}
	}

	/* A trial builds a vehicle and sells it again on this computer alone, as the window for buying does to learn what a refitted one costs.
	 * Tickets and forecasts belong to the world that all computers share: they never knew of such a vehicle, and nothing of theirs may go with it. */
	const bool in_service = this->IsPrimaryVehicle() && BasePersistentStorageArray::AreChangesPersistent();
	if ((this->type == VehicleType::Train || this->type == VehicleType::Aircraft || this->type == VehicleType::Ship) && in_service) {
		for (CargoPacket *packet : CargoPacket::Iterate()) {
			if (packet->ticket.train == this->index) packet->SetPassengerTicket({});
		}
	}
	/* The tick's forecast snapshot names vehicles by pool id. Drop it so a later
	 * sale cannot reuse a schedule built around a departure that no longer exists. */
	if (in_service) PassengerServices::ClearTickTimetable();

	SCOPE_INFO_FMT([this], "Vehicle::PreDestructor: {}", VehicleInfoDumper(this));

	/* RoRo: the road vehicles this vehicle carries are lost together with it, like the wagons of a
	 * crashed train, so that they do not keep pointing at a vehicle which is being destroyed. */
	RVTransportDestroyCarriedVehicles(this);

	/* The queue entry is removed from wherever it actually lives, not only from
	 * the station last_station_visited names: a stranded pointer here outlives
	 * this object, and the pool slot is reused for the next vehicle built, which
	 * the station would then process as if it were loading. */
	this->RemoveFromLoadingQueues();

	if (Station::IsValidID(this->last_station_visited)) {
		Station *st = Station::Get(this->last_station_visited);

		HideFillingPercent(&this->fill_percent_te_id);
		this->CancelReservation(StationID::Invalid(), st);
		delete this->cargo_payment;
		dbg_assert(this->cargo_payment == nullptr); // cleared by ~CargoPayment
	}

	if (this->IsEngineCountable()) {
		GroupStatistics::CountEngine(this, -1);
		if (this->IsPrimaryVehicle() && this->Primary() == this) GroupStatistics::CountVehicle(this, -1);
		GroupStatistics::UpdateAutoreplace(this->owner);

		if (this->owner == _local_company) InvalidateAutoreplaceWindow(this->engine_type, this->group_id);
		DeleteGroupHighlightOfVehicle(this);

		extern void DeleteTraceRestrictSlotHighlightOfVehicle(const Vehicle *v);
		DeleteTraceRestrictSlotHighlightOfVehicle(this);
	}

	Company::Get(this->owner)->freeunits[this->type].ReleaseID(this->unitnumber);

	if (this->type == VehicleType::Aircraft && this->IsPrimaryVehicle()) {
		Aircraft *a = Aircraft::From(this);
		ReleaseAircraftRunway(a);
		ReleaseAircraftTaxiPath(a, false);
	}


	if (this->type == VehicleType::Road && this->IsPrimaryVehicle()) {
		RoadVehicle *v = RoadVehicle::From(this);
		if ((!v->vehstatus.Test(VehState::Crashed) && IsInsideMM(v->state, RVSB_IN_DT_ROAD_STOP, RVSB_IN_DT_ROAD_STOP_END)) || IsInsideMM(v->state, RVSB_IN_ROAD_STOP, RVSB_IN_ROAD_STOP_END)) {
			/* Leave the roadstop (bay or drive-through), when you have not already left it. */
			RoadStop *rs = GetRoadStopForVehicle(v);
			if (rs != nullptr) rs->Leave(v);
		} else if (v->state == RVSB_WORMHOLE && !v->vehstatus.Test(VehState::Crashed)) {
			/* A vehicle sold while serving a stop on a bridge deck. */
			RoadStop *rs = GetRoadStopForVehicle(v);
			if (rs != nullptr) rs->Leave(v);
		}

		ReleaseDisasterVehicleTargetingVehicle(this->index);
	}

	if (this->vehicle_flags.Test(VehicleFlag::HaveSlot)) {
		TraceRestrictRemoveVehicleFromAllSlots(this->index);
		this->vehicle_flags.Reset(VehicleFlag::HaveSlot);
	}
	if (this->type == VehicleType::Train && Train::From(this)->flags.Test(VehicleRailFlag::PendingSpeedRestriction)) {
		_pending_speed_restriction_change_map.erase(this->index);
		Train::From(this)->flags.Reset(VehicleRailFlag::PendingSpeedRestriction);
	}

	if (this->Previous() == nullptr) {
		InvalidateVehicleDepotWindow(this);
	}

	/* Train formation markers may already be cleared by sale or replacement.
	 * Windows are keyed by vehicle ID, not by its current primary role. */
	if (this->type == VehicleType::Train || this->IsPrimaryVehicle()) {
		CloseWindowById(WindowClass::VehicleView, this->index);
		CloseWindowById(WindowClass::VehicleOrders, this->index);
		CloseWindowById(WindowClass::VehicleRefit, this->index);
		CloseWindowById(WindowClass::VehicleDetails, this->index);
		CloseWindowById(WindowClass::VehicleTimetable, this->index);
		CloseWindowById(WindowClass::ScheduledDispatchSlots, this->index);
		CloseWindowById(WindowClass::VehicleCargoTypeLoadOrders, this->index);
		CloseWindowById(WindowClass::VehicleCargoTypeUnloadOrders, this->index);
		CloseWindowById(WindowClass::VehicleRVTransportCriteria, this->index);
		CloseWindowById(WindowClass::VehicleOrderImportErrors, this->index);
	}
	if (this->IsPrimaryVehicle()) {
		SetWindowDirty(WindowClass::Company, this->owner);
	}
	/* A backup can still reference a vehicle whose identity was retired. */
	OrderBackup::ClearVehicle(this);
	InvalidateVehicleListWindows(this->type);

	this->cargo.Truncate();
	DeleteVehicleOrders(this);
	DeleteDepotHighlightOfVehicle(this);

	StopGlobalFollowVehicle(this);
	ChangeVehicleViewports(this->index, VehicleID::Invalid());

	/* sometimes, eg. for disaster vehicles, when company bankrupts, when removing crashed/flooded vehicles,
	 * it may happen that vehicle chain is deleted when visible */
	if (this->IsDrawn()) this->MarkAllViewportsDirty();
}

Vehicle::~Vehicle()
{
	if (CleaningPool()) {
		this->cargo.OnCleanPool();
		return;
	}

	if (this->index == VehicleID::Invalid()) return; // Temporary instances which were never added to the pool

	/* RoRo: drop this vehicle's contribution to the carried-weight reverse index before the
	 * pool id can be handed to another vehicle, otherwise that one would inherit its weight. */
	{
		extern void RVTransportUnlinkCarried(Vehicle *v);
		RVTransportUnlinkCarried(this);
	}

	if (this->type != VehicleType::Effect) InvalidateVehicleTickCaches();

	if (this->type == VehicleType::Disaster) RemoveFromOtherVehicleTickCache(this);

	if (this->breakdowns_since_last_service) _vehicles_to_pay_repair.erase(this->index);

	if (this->type >= VehicleType::CompanyEnd) {
		/* sometimes, eg. for disaster vehicles, when company bankrupts, when removing crashed/flooded vehicles,
		 * it may happen that vehicle chain is deleted when visible.
		 * Do not redo this for vehicle types where it is done in PreDestructor(). */
		if (this->IsDrawn()) this->MarkAllViewportsDirty();
	}

	Vehicle *v = this->Next();
	this->SetNext(nullptr);

	delete v;

	if (this->type < VehicleType::CompanyEnd) UpdateVehicleTileHash(this, true);
	UpdateVehicleViewportHash(this, INVALID_COORD, 0);
	if (this->type != VehicleType::Effect) {
		DeleteVehicleNews(this->index);
		DeleteNewGRFInspectWindow(GetGrfSpecFeature(this->type), this->index.base());
	}
}

/**
 * Vehicle pool is about to be cleaned
 */
void Vehicle::PreCleanPool()
{
	ClearAircraftReservationIndexes();
	_pending_speed_restriction_change_map.clear();
}

/**
 * Adds a vehicle to the list of vehicles that visited a depot this tick
 * @param *v vehicle to add
 */
static void VehicleEnteredDepotThisTick(Vehicle *v)
{
	/* Template Replacement Setup stuff */
	if (GetTemplateIDByGroupIDRecursive(v->group_id) != INVALID_TEMPLATE) {
		/* Vehicle should stop in the depot if it was in 'stopping' state */
		_vehicles_to_templatereplace.insert(v->index);
	}

	/* Vehicle should stop in the depot if it was in 'stopping' state */
	_vehicles_to_autoreplace[v->index] = !v->vehstatus.Test(VehState::Stopped);

	/* We ALWAYS set the stopped state. Even when the vehicle does not plan on
	 * stopping in the depot, so we stop it to ensure that it will not reserve
	 * the path out of the depot before we might autoreplace it to a different
	 * engine. The new engine would not own the reserved path we store that we
	 * stopped the vehicle, so autoreplace can start it again */
	v->vehstatus.Set(VehState::Stopped);
}

template <typename T>
void CallVehicleOnNewDay(Vehicle *v)
{
	T::From(v)->T::OnNewDay();

	/* Vehicle::OnPeriodic is decoupled from Vehicle::OnNewDay at day lengths >= 8 */
	if (DayLengthFactor() < 8) T::From(v)->T::OnPeriodic();
}

/**
 * Increases the day counter for all vehicles and calls 1-day and 32-day handlers.
 * Each tick, it processes vehicles with "index % DAY_TICKS == _date_fract",
 * so each day, all vehicles are processes in DAY_TICKS steps.
 */
static void RunVehicleDayProc()
{
	if (_game_mode != GameMode::Normal) return;

	/* Run the day_proc for every DAY_TICKS vehicle starting at _date_fract. */
	Vehicle *v = nullptr;
	SCOPE_INFO_FMT([&v], "RunVehicleDayProc: {}", VehicleInfoDumper(v));
	for (size_t i = EconTime::CurDateFract(); i < Vehicle::GetPoolSize(); i += DAY_TICKS) {
		v = Vehicle::Get(i);
		if (v == nullptr) continue;

		/* RoRo: a carried road vehicle is frozen (no ageing, depreciation or running costs), but it may
		 * have been on board for so long that the player should be told about it. */
		RVTransportCheckCarriedTooLong(v);
		if ((v->rv_transport_flags & Vehicle::RV_TRANSPORT_CARRIED) != 0) continue;

		/* Call the 32-day callback if needed */
		if ((v->day_counter & 0x1F) == 0 && v->HasEngineType() && (Engine::Get(v->engine_type)->callbacks_used & SGCU_VEHICLE_32DAY_CALLBACK) != 0) {
			uint16_t callback = GetVehicleCallback(CBID_VEHICLE_32DAY_CALLBACK, 0, 0, v->engine_type, v);
			if (callback != CALLBACK_FAILED) {
				if (HasBit(callback, 0)) {
					TriggerVehicleRandomisation(v, VehicleRandomTrigger::Callback32); // Trigger vehicle trigger 10
				}

				/* After a vehicle trigger, the graphics and properties of the vehicle could change.
				 * Note: MarkDirty also invalidates the palette, which is the meaning of bit 1. So, nothing special there. */
				if (callback != 0) v->First()->MarkDirty();

				if (callback & ~3) ErrorUnknownCallbackResult(v->GetGRFID(), CBID_VEHICLE_32DAY_CALLBACK, callback);
			}
		}

		/* This is called once per day for each vehicle, but not in the first tick of the day */
		switch (v->type) {
			case VehicleType::Train:
				CallVehicleOnNewDay<Train>(v);
				break;
			case VehicleType::Road:
				CallVehicleOnNewDay<RoadVehicle>(v);
				break;
			case VehicleType::Ship:
				CallVehicleOnNewDay<Ship>(v);
				break;
			case VehicleType::Aircraft:
				CallVehicleOnNewDay<Aircraft>(v);
				break;
			default:
				break;
		}
	}
}

/**
 * Increases the day counter for all vehicles and calls 1-day and 32-day handlers.
 * Each tick, it processes vehicles with "index % DAY_TICKS == _date_fract",
 * so each day, all vehicles are processes in DAY_TICKS steps.
 */
static void RunVehicleCalendarDayProc()
{
	if (_game_mode != GameMode::Normal) return;

	Vehicle *v = nullptr;
	SCOPE_INFO_FMT([&v], "RunVehicleCalendarDayProc: {}", VehicleInfoDumper(v));
	for (size_t i = CalTime::CurDateFract(); i < Vehicle::GetPoolSize(); i += DAY_TICKS) {
		v = Vehicle::Get(i);
		if (v == nullptr) continue;

		/* This is called once per day for each vehicle, but not in the first tick of the day */
		switch (v->type) {
			case VehicleType::Train:
				AgeVehicle(v);
				break;
			case VehicleType::Road:
				if (v->IsFrontEngine()) AgeVehicle(v);
				break;
			case VehicleType::Ship:
				if (static_cast<Ship *>(v)->IsPrimaryVehicle()) AgeVehicle(v);
				break;
			case VehicleType::Aircraft:
				if (static_cast<Aircraft *>(v)->IsNormalAircraft()) AgeVehicle(v);
				break;
			default:
				break;
		}
	}
}

static void ShowAutoReplaceAdviceMessage(const CommandCost &res, const Vehicle *v)
{
	StringID error_message = res.GetErrorMessage();
	if (error_message == STR_ERROR_AUTOREPLACE_NOTHING_TO_DO || error_message == INVALID_STRING_ID) return;

	if (error_message == STR_ERROR_NOT_ENOUGH_CASH_REQUIRES_CURRENCY) error_message = STR_ERROR_AUTOREPLACE_MONEY_LIMIT;

	EncodedString headline;
	if (error_message == STR_ERROR_TRAIN_TOO_LONG_AFTER_REPLACEMENT) {
		headline = GetEncodedString(error_message, v->index);
	} else {
		headline = GetEncodedString(STR_NEWS_VEHICLE_AUTORENEW_FAILED, v->index, error_message, std::monostate{});
	}

	AddVehicleAdviceNewsItem(AdviceType::AutorenewFailed, std::move(headline), v->index);
}

static std::vector<VehicleID> _train_news_too_heavy_this_tick;

void ShowTrainTooHeavyAdviceMessage(const Vehicle *v)
{
	if (find_index(_train_news_too_heavy_this_tick, v->index) < 0) {
		_train_news_too_heavy_this_tick.push_back(v->index);
		AddNewsItem(GetEncodedString(STR_ERROR_TRAIN_TOO_HEAVY, v->index), NewsType::Advice, NewsStyle::Small, {NewsFlag::InColour, NewsFlag::VehicleParam0}, v->index);
	}
}

bool _tick_caches_valid = false;
bool _tick_effect_veh_cache_valid = false;

std::vector<Train *> _tick_train_front_cache;
/** Previous walk in physical chain order, null-terminated per front. Hints only, never used to drive a train. */
static std::vector<const Train *> _tick_train_prefetch;
static std::vector<Train *> _couple_search_trains;
std::vector<RoadVehicle *> _tick_road_veh_front_cache;
std::vector<Aircraft *> _tick_aircraft_front_cache;
std::vector<Ship *> _tick_ship_front_cache;
std::vector<Vehicle *> _tick_other_veh_cache;

robin_hood::unordered_flat_set<VehicleID> _remove_from_tick_effect_veh_cache;
btree::btree_set<VehicleID> _tick_effect_veh_cache;

void ClearVehicleTickCaches()
{
	_tick_train_front_cache.clear();
	_tick_train_prefetch.clear();
	_couple_search_trains.clear();
	_tick_road_veh_front_cache.clear();
	_tick_aircraft_front_cache.clear();
	_tick_ship_front_cache.clear();
	_tick_other_veh_cache.clear();

	if (!_tick_effect_veh_cache_valid) {
		_tick_effect_veh_cache.clear();
		_remove_from_tick_effect_veh_cache.clear();
	}
}

/**
 * Keep the pool order of every marked train, including a wagon controller
 * behind the physical front. Build this list only for games using coupling.
 * Orders, claims, slots and cargo can all change between queries in one tick.
 *
 * A split or join can invalidate the tick caches while CallVehicleTicks is
 * iterating them. Until their next rebuild, rescan without touching them.
 */
std::span<Train *const> GetCoupleSearchTrains()
{
	if (!_tick_caches_valid || _couple_search_trains.empty()) {
		_couple_search_trains.clear();
		for (Train *train : Train::Iterate()) {
			if (train->IsPrimaryVehicle()) _couple_search_trains.push_back(train);
		}
	}
	return _couple_search_trains;
}

void RemoveFromOtherVehicleTickCache(const Vehicle *v)
{
	for (auto &u : _tick_other_veh_cache) {
		if (u == v) u = nullptr;
	}
}

void RebuildVehicleTickCaches()
{
	ClearVehicleTickCaches();

	for (VehicleID i = VehicleID(0); i < Vehicle::GetPoolSize(); ++i) {
		Vehicle *v = Vehicle::Get(i);
		if (v == nullptr) continue;

#if OTTD_UPPER_TAGGED_PTR
		/* Avoid needing to de-reference v */
		uintptr_t ptr = _vehicle_pool.GetRaw(i.base());
		const VehicleType vtype = VehiclePoolOps::GetVehicleType(ptr);
		const bool is_front = !VehiclePoolOps::IsNonFrontVehiclePtr(ptr);
#else
		const VehicleType vtype = v->type;
		const bool is_front = (v->Previous() == nullptr);
#endif

		switch (vtype) {
			default:
				_tick_other_veh_cache.push_back(v);
				break;

			case VehicleType::Train:
				if (is_front) _tick_train_front_cache.push_back(Train::From(v));
				break;

			case VehicleType::Road:
				/* RoRo: carried road vehicles do not tick at all. */
				if (is_front && !v->IsVirtualOrCarried()) _tick_road_veh_front_cache.push_back(RoadVehicle::From(v));
				break;

			case VehicleType::Aircraft:
				if (is_front) _tick_aircraft_front_cache.push_back(Aircraft::From(v));
				break;

			case VehicleType::Ship:
				if (is_front) _tick_ship_front_cache.push_back(Ship::From(v));
				break;

			case VehicleType::Effect:
				if (!_tick_effect_veh_cache_valid) _tick_effect_veh_cache.insert(_tick_effect_veh_cache.end(), i);
				break;
		}
	}
	_tick_caches_valid = true;
	_tick_effect_veh_cache_valid = true;
}

/**
 * Recompute the pool's front/non-front marker bits for an entire chain after
 * the chain was relinked with direct pointer assignment (which bypasses
 * SetNext()'s marker maintenance). head must be the chain front.
 */
void ResetChainNonFrontMarkers(Vehicle *head)
{
#if OTTD_UPPER_TAGGED_PTR
	bool first = true;
	for (Vehicle *v = head; v != nullptr; v = v->Next()) {
		VehiclePoolOps::SetIsNonFrontVehiclePtr(_vehicle_pool.GetRawRef(v->index.base()), !first);
		first = false;
	}
#else
	/* Markers not used; nothing to do. */
	(void)head;
#endif
}

void ValidateVehicleTickCaches(std::function<void(std::string_view)> log)
{
	const bool effect_veh_was_valid = _tick_effect_veh_cache_valid;
	_tick_effect_veh_cache_valid = false;
	if (!_tick_caches_valid) return;

	auto saved_couple_search_trains = std::move(_couple_search_trains);
	std::vector<Train *> saved_tick_train_front_cache = std::move(_tick_train_front_cache);
	std::vector<RoadVehicle *> saved_tick_road_veh_front_cache = std::move(_tick_road_veh_front_cache);
	std::vector<Aircraft *> saved_tick_aircraft_front_cache = std::move(_tick_aircraft_front_cache);
	std::vector<Ship *> saved_tick_ship_front_cache = std::move(_tick_ship_front_cache);
	std::vector<Vehicle *> saved_tick_other_veh_cache = std::move(_tick_other_veh_cache);
	saved_tick_other_veh_cache.erase(std::remove(saved_tick_other_veh_cache.begin(), saved_tick_other_veh_cache.end(), nullptr), saved_tick_other_veh_cache.end());

	btree::btree_set<VehicleID> saved_tick_effect_veh_cache;
	if (effect_veh_was_valid) {
		saved_tick_effect_veh_cache = std::move(_tick_effect_veh_cache);
		for (VehicleID id : _remove_from_tick_effect_veh_cache) {
			saved_tick_effect_veh_cache.erase(id);
		}
	}

	RebuildVehicleTickCaches();

	format_buffer_sized<128> buffer;
	auto report_error = [&](const char *label) {
		buffer.clear();
		buffer.append("ValidateVehicleTickCaches: cache mismatch: ");
		buffer.append(label);
		log(buffer);
	};
	auto check = [&]<typename T>(const T &saved, const T &orig, const char *label) {
		if (saved != orig) report_error(label);
	};
	if (!saved_couple_search_trains.empty() && !std::ranges::equal(saved_couple_search_trains, GetCoupleSearchTrains())) {
		report_error("Couple search trains");
	}
	check(saved_tick_train_front_cache, _tick_train_front_cache, "Train front");
	check(saved_tick_road_veh_front_cache, _tick_road_veh_front_cache, "Road vehicle front");
	check(saved_tick_aircraft_front_cache, _tick_aircraft_front_cache, "Aircraft front");
	check(saved_tick_ship_front_cache, _tick_ship_front_cache, "Ship front");
	check(saved_tick_other_veh_cache, _tick_other_veh_cache, "Other vehicles");
	if (effect_veh_was_valid) check(saved_tick_effect_veh_cache, _tick_effect_veh_cache, "Effect vehicle");
}

void VehicleTickCargoAging(Vehicle *v)
{
	if (v->vcache.cached_cargo_age_period != 0) {
		v->cargo_age_counter = std::min(v->cargo_age_counter, v->vcache.cached_cargo_age_period);
		if (--v->cargo_age_counter == 0) {
			v->cargo.AgeCargo();
			v->cargo_age_counter = v->vcache.cached_cargo_age_period;
		}
	}
}

void VehicleTickMotion(Vehicle *v, Vehicle *front)
{
	/* Do not play any sound when crashed */
	if (front->vehstatus.Test(VehState::Crashed)) return;

	/* Do not play any sound when in depot or tunnel */
	if (v->vehstatus.Test(VehState::Hidden)) return;

	v->motion_counter += front->IsDrivingBackwards() ? -front->cur_speed : front->cur_speed;
	if (_settings_client.sound.vehicle && _settings_client.music.effect_vol != 0) {
		/* Play a running sound if the motion counter passes 256 (Do we not skip sounds?) */
		if (GB(v->motion_counter, 0, 8) < front->cur_speed) PlayVehicleSound(v, VehicleSoundEvent::Running);

		/* Play an alternating running sound every 16 ticks */
		if (GB(v->tick_counter, 0, 4) == 0) {
			/* Play running sound when speed > 0 and not braking */
			bool running = (front->cur_speed > 0) && !front->vehstatus.Any({VehState::Stopped, VehState::TrainSlowing});
			PlayVehicleSound(v, running ? VehicleSoundEvent::Running16 : VehicleSoundEvent::Stopped16);
		}
	}
}

void CallVehicleTicks()
{
	/* RoRo: the carried-weight reverse index is built by the savegame load path.
	 * A new game never goes through it, so make sure it exists before the first
	 * consist is recomputed. One branch per tick once it is built. */
	{
		extern void RVTransportRebuildWeightIndexIfNeeded();
		RVTransportRebuildWeightIndexIfNeeded();
	}

	RVTransportSetVehicleTick(true);
	_vehicles_to_autoreplace.clear();
	_vehicles_to_templatereplace.clear();
	_vehicles_to_pay_repair.clear();
	_vehicles_to_sell.clear();

	_train_news_too_heavy_this_tick.clear();

	if (TickSkipCounter() == 0) RunVehicleDayProc();

	if (EconTime::UsingWallclockUnits() && !CalTime::IsCalendarFrozen() && CalTime::CurSubDateFract() == 0) {
		RunVehicleCalendarDayProc();
	}

	if (DayLengthFactor() >= 8 && _game_mode == GameMode::Normal) {
		/*
		 * Vehicle::OnPeriodic is decoupled from Vehicle::OnNewDay at day lengths >= 8
		 * Use a fixed interval of 512 ticks (unscaled) instead
		 */

		Vehicle *v = nullptr;
		SCOPE_INFO_FMT([&v], "CallVehicleTicks -> OnPeriodic: {}", VehicleInfoDumper(v));
		for (VehicleID::BaseType i = (VehicleID::BaseType)(_scaled_tick_counter & 0x1FF); i < Vehicle::GetPoolSize(); i += 0x200) {
			v = Vehicle::Get(static_cast<VehicleID>(i));
			if (v == nullptr) continue;
			const bool record_rng = _record_sync_records;
			const uint64_t rng_before = record_rng ? GetGameRandomDrawCount() : 0;
			const uint32_t vehicle_id = v->index.base();

			/* This is called once per day for each vehicle, but not in the first tick of the day */
			switch (v->type) {
				case VehicleType::Train:
					Train::From(v)->Train::OnPeriodic();
					break;
				case VehicleType::Road:
					RoadVehicle::From(v)->RoadVehicle::OnPeriodic();
					break;
				case VehicleType::Ship:
					Ship::From(v)->Ship::OnPeriodic();
					break;
				case VehicleType::Aircraft:
					Aircraft::From(v)->Aircraft::OnPeriodic();
					break;
				default:
					break;
			}
			if (record_rng && GetGameRandomDrawCount() != rng_before) {
				RecordSyncEvent(NSRE_VEH_PERIODIC_RNG, vehicle_id);
			}
		}
	}

	RecordSyncEvent(NSRE_VEH_PERIODIC);

	{
		PerformanceMeasurer framerate(PerformanceElement::GameLoopEconomy);
		Station *si_st = nullptr;
		SCOPE_INFO_FMT([&si_st], "CallVehicleTicks: LoadUnloadStation: {}", StationInfoDumper(si_st));
		/* Platforms whose waiting list changed since the last tick sell first, so a
		 * vehicle arriving now boards a fully priced platform. */
		SellRequestedPassengerTickets();
		const Station *sale = NextPassengerSale();
		for (Station *st : Station::Iterate()) {
			si_st = st;
			LoadUnloadStation(st, st == sale);
		}
	}

	RecordSyncEvent(NSRE_VEH_LOAD_UNLOAD);

	if (!_tick_caches_valid || HasChickenBit(DCBF_VEH_TICK_CACHE)) RebuildVehicleTickCaches();

	if (HasChickenBit(DCBF_WATER_REGION_CLEAR)) {
		DebugInvalidateAllWaterRegions();
	}
	if (HasChickenBit(DCBF_WATER_REGION_INIT_ALL)) {
		DebugInitAllWaterRegions();
	}

	Vehicle *v = nullptr;
	SCOPE_INFO_FMT([&v], "CallVehicleTicks: {}", VehicleInfoDumper(v));
	{
		for (VehicleID id : _remove_from_tick_effect_veh_cache) {
			_tick_effect_veh_cache.erase(id);
		}
		_remove_from_tick_effect_veh_cache.clear();
		for (VehicleID id : _tick_effect_veh_cache) {
			EffectVehicle *u = EffectVehicle::Get(id);
			v = u;
			u->EffectVehicle::Tick();
		}
	}
	if (!_tick_effect_veh_cache.empty()) RecordSyncEvent(NSRE_VEH_EFFECT);
	{
		PerformanceMeasurer framerate(PerformanceElement::GameLoopTrains);
		/* Record the first walk after a cache rebuild instead of walking every chain twice.
		 * A tick can split, join or delete vehicles. Stop using hints as soon as that
		 * invalidates the front cache, and always update the live chain below. */
		const bool record_parts = _tick_train_prefetch.empty();
		auto hint = _tick_train_prefetch.cbegin();
		for (Train *front : _tick_train_front_cache) {
			v = front;
			const bool record_rng = _record_sync_records;
			const uint64_t rng_before = record_rng ? GetGameRandomDrawCount() : 0;
			const uint32_t front_id = front->index.base();
			if (!record_parts && _tick_caches_valid) {
				while (const Train *part = *hint++) {
					/* The next link, tick counter, engine bit and cargo ageing fields are adjacent. */
					PrefetchTrainField(&part->tick_counter);
				}
			}

			if (front->Train::Tick()) {
				Train *leader = front->Primary(); // It has the speed of the train, and need not stand at the head.
				for (Train *u = front; u != nullptr; u = u->Next()) {
					if (record_parts) _tick_train_prefetch.push_back(u);
					u->tick_counter++;
					VehicleTickCargoAging(u);
					if (u->IsEngine() && !(leader->vehstatus.Test(VehState::Stopped) && leader->cur_speed == 0)) VehicleTickMotion(u, leader);
				}
			}
			if (record_parts) _tick_train_prefetch.push_back(nullptr);
			if (record_rng && GetGameRandomDrawCount() != rng_before) {
				RecordSyncEvent(NSRE_VEH_TRAIN_RNG, front_id);
			}
		}
	}
	RecordSyncEvent(NSRE_VEH_TRAIN);
	{
		PerformanceMeasurer framerate(PerformanceElement::GameLoopRoadVehicles);
		for (RoadVehicle *front : _tick_road_veh_front_cache) {
			v = front;
			const bool record_rng = _record_sync_records;
			const uint64_t rng_before = record_rng ? GetGameRandomDrawCount() : 0;
			const uint32_t front_id = front->index.base();
			if (front->RoadVehicle::Tick()) {
				for (RoadVehicle *u = front; u != nullptr; u = u->Next()) {
					u->tick_counter++;
					VehicleTickCargoAging(u);
				}
				if (!front->vehstatus.Test(VehState::Stopped)) VehicleTickMotion(front, front);
			}
			if (record_rng && GetGameRandomDrawCount() != rng_before) {
				RecordSyncEvent(NSRE_VEH_ROAD_RNG, front_id);
			}
		}
	}
	if (!_tick_road_veh_front_cache.empty()) RecordSyncEvent(NSRE_VEH_ROAD);
	{
		PerformanceMeasurer framerate(PerformanceElement::GameLoopAircraft);
		for (Aircraft *front : _tick_aircraft_front_cache) {
			v = front;
			const bool record_rng = _record_sync_records;
			const uint64_t rng_before = record_rng ? GetGameRandomDrawCount() : 0;
			const uint32_t front_id = front->index.base();
			if (front->Aircraft::Tick()) {
				for (Aircraft *u = front; u != nullptr; u = u->Next()) {
					VehicleTickCargoAging(u);
				}
				if (!front->vehstatus.Test(VehState::Stopped)) VehicleTickMotion(front, front);
			}
			if (record_rng && GetGameRandomDrawCount() != rng_before) {
				RecordSyncEvent(NSRE_VEH_AIR_RNG, front_id);
			}
		}
	}
	if (!_tick_aircraft_front_cache.empty()) RecordSyncEvent(NSRE_VEH_AIR);
	{
		PerformanceMeasurer framerate(PerformanceElement::GameLoopShips);
		for (Ship *s : _tick_ship_front_cache) {
			v = s;
			const bool record_rng = _record_sync_records;
			const uint64_t rng_before = record_rng ? GetGameRandomDrawCount() : 0;
			const uint32_t front_id = s->index.base();
			if (s->Ship::Tick()) {
				for (Ship *u = s; u != nullptr; u = u->Next()) {
					VehicleTickCargoAging(u);
				}
				if (!s->vehstatus.Test(VehState::Stopped)) VehicleTickMotion(s, s);
			}
			if (record_rng && GetGameRandomDrawCount() != rng_before) {
				RecordSyncEvent(NSRE_VEH_SHIP_RNG, front_id);
			}
		}
	}
	if (!_tick_ship_front_cache.empty()) RecordSyncEvent(NSRE_VEH_SHIP);
	{
		for (Vehicle *u : _tick_other_veh_cache) {
			if (!u) continue;
			v = u;
			u->Tick();
		}
	}
	v = nullptr;
	if (!_tick_other_veh_cache.empty()) RecordSyncEvent(NSRE_VEH_OTHER);

	/* Handle vehicles marked for immediate sale */
	Backup<CompanyID> sell_cur_company(_current_company, FILE_LINE);
	for (VehicleID index : _vehicles_to_sell) {
		Vehicle *v = Vehicle::Get(index);
		SCOPE_INFO_FMT([v], "CallVehicleTicks: sell: {}", VehicleInfoDumper(v));
		const bool is_train = (v->type == VehicleType::Train);

		sell_cur_company.Change(v->owner);

		int x = v->x_pos;
		int y = v->y_pos;
		int z = v->z_pos;

		CommandCost cost = Command<Commands::SellVehicle>::Do(DoCommandFlag::Execute, v->tile, v->index, SellVehicleFlags::SellChain, ClientID::Invalid);
		v = nullptr;
		if (!cost.Succeeded()) continue;

		if (IsLocalCompany() && cost.Succeeded()) {
			if (cost.GetCost() != 0) {
				ShowCostOrIncomeAnimation(x, y, z, cost.GetCost());
			}
		}

		if (is_train) _vehicles_to_templatereplace.erase(index);
		_vehicles_to_autoreplace.erase(index);
	}
	sell_cur_company.Restore();
	if (!_vehicles_to_sell.empty()) RecordSyncEvent(NSRE_VEH_SELL);

	/* do Template Replacement */
	Backup<CompanyID> tmpl_cur_company(_current_company, FILE_LINE);
	for (VehicleID index : _vehicles_to_templatereplace) {
		Train *t = Train::Get(index);

		SCOPE_INFO_FMT([t], "CallVehicleTicks: template replace: {}", VehicleInfoDumper(t));

		auto it = _vehicles_to_autoreplace.find(index);
		assert(it != _vehicles_to_autoreplace.end());
		if (it->second) t->vehstatus.Reset(VehState::Stopped);
		_vehicles_to_autoreplace.erase(it);

		/* Store the position of the effect as the vehicle pointer will become invalid later */
		int x = t->x_pos;
		int y = t->y_pos;
		int z = t->z_pos;

		tmpl_cur_company.Change(t->owner);


		CommandCost res = Command<Commands::TemplateReplaceVehicle>::Do(DoCommandFlag::Execute, t->index);
		if (auto result_v = res.GetResultData<VehicleID>(); result_v.has_value()) {
			t = Train::Get(*result_v);
		}
		Company *c = Company::Get(_current_company);
		SubtractMoneyFromCompany(c, CommandCost(ExpensesType::NewVehicles, (Money)c->settings.engine_renew_money));
		CommandCost res2 = Command<Commands::AutoreplaceVehicle>::Do(DoCommandFlag::Execute, t->index, true);
		if (auto result_v = res2.GetResultData<VehicleID>(); result_v.has_value()) {
			t = Train::Get(*result_v);
		}
		SubtractMoneyFromCompany(c, CommandCost(ExpensesType::NewVehicles, -(Money)c->settings.engine_renew_money));

		if (!IsLocalCompany()) continue;

		Money total_cost = 0;
		if (res.Succeeded()) total_cost += res.GetCost();
		if (res2.Succeeded()) total_cost += res2.GetCost();

		if (total_cost != 0) {
			ShowCostOrIncomeAnimation(x, y, z, total_cost);
		}

		if (res.Failed()) {
			ShowAutoReplaceAdviceMessage(res, t);
		} else if (res2.Failed()) {
			ShowAutoReplaceAdviceMessage(res2, t);
		}
	}
	tmpl_cur_company.Restore();
	if (!_vehicles_to_templatereplace.empty()) RecordSyncEvent(NSRE_VEH_TBTR);

	/* do Auto Replacement */
	for (auto &it : _vehicles_to_autoreplace) {
		v = Vehicle::Get(it.first);
		/* Autoreplace needs the current company set as the vehicle owner */
		AutoRestoreBackup cur_company(_current_company, v->owner);

		if (v->type == VehicleType::Train) {
			assert(!_vehicles_to_templatereplace.count(v->index));
		}

		/* Start vehicle if we stopped them in VehicleEnteredDepotThisTick()
		 * We need to stop them between VehicleEnteredDepotThisTick() and here or we risk that
		 * they are already leaving the depot again before being replaced. */
		if (it.second) v->vehstatus.Reset(VehState::Stopped);

		/* Store the position of the effect as the vehicle pointer will become invalid later */
		int x = v->x_pos;
		int y = v->y_pos;
		int z = v->z_pos;

		const Company *c = Company::Get(_current_company);
		SubtractMoneyFromCompany(_current_company, CommandCost(ExpensesType::NewVehicles, (Money)c->settings.engine_renew_money));
		CommandCost res = Command<Commands::AutoreplaceVehicle>::Do(DoCommandFlag::Execute, v->index, false);
		SubtractMoneyFromCompany(_current_company, CommandCost(ExpensesType::NewVehicles, -(Money)c->settings.engine_renew_money));

		if (!IsLocalCompany()) continue;

		if (res.Succeeded()) {
			ShowCostOrIncomeAnimation(x, y, z, res.GetCost());
			continue;
		}

		ShowAutoReplaceAdviceMessage(res, v);
	}
	if (!_vehicles_to_autoreplace.empty()) RecordSyncEvent(NSRE_VEH_AUTOREPLACE);

	for (VehicleID index : _vehicles_to_pay_repair) {
		Vehicle *v = Vehicle::Get(index);
		SCOPE_INFO_FMT([v], "CallVehicleTicks: repair: {}", VehicleInfoDumper(v));

		ExpensesType type = ExpensesType::Invalid;
		switch (v->type) {
			case VehicleType::Aircraft:
				type = ExpensesType::AircraftRun;
				break;

			case VehicleType::Train:
				type = ExpensesType::TrainRun;
				break;

			case VehicleType::Ship:
				type = ExpensesType::ShipRun;
				break;

			case VehicleType::Road:
				type = ExpensesType::RoadVehRun;
				break;

			default:
				NOT_REACHED();
		}
		dbg_assert(type != ExpensesType::Invalid);

		Money vehicle_new_value = v->GetEngine()->GetCost();

		// The static cast is to fix compilation on (old) MSVC as the overload for OverflowSafeInt operator / is ambiguous.
		Money repair_cost = (v->breakdowns_since_last_service * vehicle_new_value / static_cast<uint>(_settings_game.vehicle.repair_cost)) + 1;
		if (v->age > v->max_age) repair_cost <<= 1;
		CommandCost cost(type, repair_cost);
		v->Primary()->profit_this_year -= cost.GetCost() << 8;
		SubtractMoneyFromCompany(v->owner, cost);
		if (v->owner == _local_company) {
			ShowCostOrIncomeAnimation(v->x_pos, v->y_pos, v->z_pos, cost.GetCost());
		}
		v->breakdowns_since_last_service = 0;
	}
	if (!_vehicles_to_pay_repair.empty()) RecordSyncEvent(NSRE_VEH_REPAIR);
	RVTransportSetVehicleTick(false);
	_vehicles_to_pay_repair.clear();
}

void RemoveVirtualTrainsOfUser(ClientID user)
{
	if (!_tick_caches_valid || HasChickenBit(DCBF_VEH_TICK_CACHE)) RebuildVehicleTickCaches();

	AutoRestoreBackup cur_company(_current_company, AutoRestoreBackupNoNewValueTag{});
	for (const Train *front : _tick_train_front_cache) {
		if (front->IsVirtual() && front->motion_counter == to_underlying(user)) {
			_current_company = front->owner;
			Command<Commands::DeleteVirtualTrain>::Post(front->index);
		}
	}
}

/**
 * Add vehicle sprite for drawing to the screen.
 * @param v Vehicle to draw.
 * @param draw_hidden Draw a normally hidden vehicle in its visible layer.
 * @param clip Visible portion at the tunnel mouth, or nullptr for a complete sprite.
 */
static void DoDrawVehicle(const Vehicle *v, bool draw_hidden = false, const SubSprite *clip = nullptr)
{
	PaletteID pal = PAL_NONE;

	if (v->vehstatus.Test(VehState::DefaultPalette)) pal = v->vehstatus.Test(VehState::Crashed) ? PALETTE_CRASH : GetVehiclePalette(v);

	/* Check whether the vehicle shall be transparent due to the game state */
	bool shadowed = !draw_hidden && v->vehstatus.Any({VehState::Shadow, VehState::Hidden});

	if (v->type == VehicleType::Effect) {
		/* Check whether the vehicle shall be transparent/invisible due to GUI settings.
		 * However, transparent smoke and bubbles look weird, so always hide them. */
		TransparencyOption to = EffectVehicle::From(v)->GetTransparencyOption();
		if (to != TransparencyOption::Invalid && (IsTransparencySet(to) || IsInvisibilitySet(to))) return;
	}

	{
		Vehicle *v_mutable = const_cast<Vehicle *>(v);
		if (HasBit(v_mutable->vcache.cached_veh_flags, VCF_IMAGE_REFRESH) && v_mutable->cur_image_valid_dir != Direction::Invalid) {
			VehicleSpriteSeq seq;
			v_mutable->GetImage(v_mutable->cur_image_valid_dir, EngineImageType::OnMap, &seq);
			v_mutable->sprite_seq = seq;
			v_mutable->UpdateSpriteSeqBound();
			ClrBit(v_mutable->vcache.cached_veh_flags, VCF_IMAGE_REFRESH);
		}
	}

	ViewportSortableSpriteSpecialFlags special_flags = (!IsValidDirection(v->direction) || IsDiagonalDirection(v->direction)) ? VSSF_NONE : VSSSF_SORT_SPECIAL | VSSSF_SORT_DIAG_VEH;

	StartSpriteCombine();
	for (uint i = 0; i < v->sprite_seq.count; ++i) {
		PaletteID pal2 = v->sprite_seq.seq[i].pal;
		if (!pal2 || v->vehstatus.Test(VehState::Crashed)) pal2 = pal;
		AddSortableSpriteToDraw(v->sprite_seq.seq[i].sprite, pal2, v->x_pos, v->y_pos, v->z_pos, v->bounds, shadowed, clip, special_flags);
	}
	EndSpriteCombine();
}

struct ViewportHashBound {
	int xl, xu, yl, yu;
};

static const int VHB_BASE_MARGIN = 70;

static ViewportHashBound GetViewportHashBound(int l, int r, int t, int b, int x_margin, int y_margin) {
	int xl = (l - ((VHB_BASE_MARGIN + x_margin) * ZOOM_BASE)) >> (7 + ZOOM_BASE_SHIFT);
	int xu = (r + (x_margin * ZOOM_BASE))                     >> (7 + ZOOM_BASE_SHIFT);
	/* compare after shifting instead of before, so that lower bits don't affect comparison result */
	if (xu - xl < (1 << 6)) {
		xl &= 0x3F;
		xu &= 0x3F;
	} else {
		/* scan whole hash row */
		xl = 0;
		xu = 0x3F;
	}

	int yl = (t - ((VHB_BASE_MARGIN + y_margin) * ZOOM_BASE)) >> (6 + ZOOM_BASE_SHIFT);
	int yu = (b + (y_margin * ZOOM_BASE))                     >> (6 + ZOOM_BASE_SHIFT);
	/* compare after shifting instead of before, so that lower bits don't affect comparison result */
	if (yu - yl < (1 << 6)) {
		yl = (yl & 0x3F) << 6;
		yu = (yu & 0x3F) << 6;
	} else {
		/* scan whole column */
		yl = 0;
		yu = 0x3F << 6;
	}
	return { xl, xu, yl, yu };
};

static bool IsRoadVehicleVisibleInCut(const Vehicle *v)
{
	if (!_underground_rail_view || v->type != VehicleType::Road) return false;
	const int16_t level = RoadVehicle::From(v)->buried_level;
	if (level == INT16_MIN || RoadVehicle::From(v)->IsInDepot()) return false;
	if (level == _rail_slice_level) return true;
	/* A vehicle on a ramp is visible from either end, regardless of travel direction. */
	if (std::abs(level - _rail_slice_level) > 1) return false;
	const TileIndex tile = TileVirtXY(v->x_pos, v->y_pos);
	const auto road = FindBuriedRoadOnCut(GetUndergroundViewFloor(_rail_slice_level, tile), tile);
	/* The vehicle stores its entry level, which is the high edge on a descent. */
	return road != _buried_roads.end() && road == FindBuriedRoadTile(level, tile);
}

/** A PXP train changes simulation layer at the tile edge. On the surface,
 * keep drawing the exposed part of the train up to the native tunnel mask.
 * Use the physical position: the train's tile can still be the entry anchor. */
static const SubSprite *GetSurfaceTrainPortalClip(const Vehicle *v)
{
	if (v->type != VehicleType::Train || !v->vehstatus.Test(VehState::Hidden)) return nullptr;
	const Train *part = Train::From(v);
	if (!IsTrainOnBuriedRail(part) || part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) return nullptr;
	const auto portal = GetBuriedRailPortal(TileVirtXY(part->x_pos, part->y_pos));
	if (!portal || part->z_pos != portal->entry_level * int(TILE_HEIGHT) ||
			part->track != TrackToTrackBits(TrackdirToTrack(portal->direction))) return nullptr;

	const DiagDirection dir = TrackdirToExitdir(portal->direction);
	const int pos = (DiagDirToAxis(dir) == Axis::X ? part->x_pos : part->y_pos) & TILE_UNIT_MASK;
	const int frame = (dir == DiagDirection::NE || dir == DiagDirection::NW) ? TILE_SIZE - 1 - pos : pos;
	extern const DiagDirectionIndexArray<uint8_t> _tunnel_visibility_frame;
	if (frame >= _tunnel_visibility_frame[dir]) return nullptr;

	/* The portal overlays the train, but tall sprites can poke through the far
	 * side of the roof. Clip at the back of the opening in projected sprite
	 * coordinates. The viewport retains these pointers until the draw pass. */
	static constexpr int extent = TILE_SIZE;
	static constexpr auto clips = [] {
		std::array<std::array<SubSprite, 2>, 2 * extent + 1> result{};
		for (int offset = -extent; offset <= extent; ++offset) {
			const int centre = 2 * offset;
			result[extent + offset][0] = {INT16_MIN, INT16_MIN, centre + extent / 2 - 1, INT16_MAX};
			result[extent + offset][1] = {centre - extent / 2, INT16_MIN, INT16_MAX, INT16_MAX};
		}
		return result;
	}();
	const int offset = int(part->x_pos & TILE_UNIT_MASK) - int(part->y_pos & TILE_UNIT_MASK);
	return &clips[extent + offset][dir == DiagDirection::SW || dir == DiagDirection::NW];
}

static bool IsTrainVisibleInCut(const Vehicle *v)
{
	if (!_underground_rail_view || v->type != VehicleType::Train || !IsTrainInsideRailTunnel(Train::From(v))) return false;
	if (GetUndergroundDisplayLevel(v->z_pos) == _rail_slice_level || IsFollowedTrainPartOnAdjacentLevel(Train::From(v))) return true;
	const TileIndex tile = TileVirtXY(v->x_pos, v->y_pos);
	const auto [rail, visible] = GetBuriedTrackForView(GetUndergroundViewFloor(_rail_slice_level, tile), tile);
	if (rail == nullptr || visible == TRACK_BIT_NONE) return false;
	const int base = rail->level * int(TILE_HEIGHT);
	return v->z_pos >= base && v->z_pos <= base + GetSlopeMaxPixelZ(GetBuriedRailDisplaySlope(*rail));
}

/** Tunnel transparency is a surface overlay. In a cutaway, only the
 * selected tunnel layer may draw (or pick) a hidden train, in full colour. */
static bool IsVehicleAtViewDepth(const Vehicle *v)
{
	if (!_underground_rail_view) return true;
	if (v->type == VehicleType::Train && v->vehstatus.Test(VehState::Hidden)) return false;
	return v->z_pos <= _rail_slice_level * int(TILE_HEIGHT);
}

template <bool update_vehicles>
void ViewportAddVehiclesIntl(DrawPixelInfo *dpi)
{
	/* The bounding rectangle */
	const int l = dpi->left;
	const int r = dpi->left + dpi->width;
	const int t = dpi->top;
	const int b = dpi->top + dpi->height;

	/* The hash area to scan */
	const ViewportHashBound vhb = GetViewportHashBound(l, r, t, b,
			update_vehicles ? MAX_VEHICLE_PIXEL_X - VHB_BASE_MARGIN : 0, update_vehicles ? MAX_VEHICLE_PIXEL_Y - VHB_BASE_MARGIN : 0);

	const int ul = l - (MAX_VEHICLE_PIXEL_X * ZOOM_BASE);
	const int ur = r + (MAX_VEHICLE_PIXEL_X * ZOOM_BASE);
	const int ut = t - (MAX_VEHICLE_PIXEL_Y * ZOOM_BASE);
	const int ub = b + (MAX_VEHICLE_PIXEL_Y * ZOOM_BASE);

	for (int y = vhb.yl;; y = (y + (1 << 6)) & (0x3F << 6)) {
		for (int x = vhb.xl;; x = (x + 1) & 0x3F) {
			const Vehicle *v = _vehicle_viewport_hash[x + y]; // already masked & 0xFFF

			while (v != nullptr) {

				const SubSprite *portal_clip = _underground_rail_view ? nullptr : GetSurfaceTrainPortalClip(v);
				const bool tunnel_train = portal_clip != nullptr || IsTrainVisibleInCut(v);
				const bool road_cut = IsRoadVehicleVisibleInCut(v);
				/* In a cut, show a buried road vehicle only on its visible road. */
				const bool road_hidden = v->type == VehicleType::Road && RoadVehicle::From(v)->buried_level != INT16_MIN && !road_cut;
				if (road_hidden) { v = v->hash_viewport_next; continue; }
				if (tunnel_train || road_cut || v->IsDrawn()) {
					if (update_vehicles &&
							HasBit(v->vcache.cached_veh_flags, VCF_IMAGE_REFRESH) &&
							ul <= v->coord.right &&
							ut <= v->coord.bottom &&
							ur >= v->coord.left &&
							ub >= v->coord.top) {
						Vehicle *v_mutable = const_cast<Vehicle *>(v);
						switch (v->type) {
							case VehicleType::Train:       Train::From(v_mutable)->UpdateImageStateUsingMapDirection(v_mutable->sprite_seq); break;
							case VehicleType::Road:  RoadVehicle::From(v_mutable)->UpdateImageStateUsingMapDirection(v_mutable->sprite_seq); break;
							case VehicleType::Ship:         Ship::From(v_mutable)->UpdateImageStateUsingMapDirection(v_mutable->sprite_seq); break;
							case VehicleType::Aircraft: Aircraft::From(v_mutable)->UpdateImageStateUsingMapDirection(v_mutable->sprite_seq); break;
							default: break;
						}
						v_mutable->UpdateSpriteSeqBound();
						v_mutable->UpdateViewportDeferred();
					}

					if (l <= v->coord.right &&
							t <= v->coord.bottom &&
							r >= v->coord.left &&
							b >= v->coord.top) {
						if (tunnel_train || road_cut || IsVehicleAtViewDepth(v)) DoDrawVehicle(v, tunnel_train || road_cut, portal_clip);
					}
				}
				v = v->hash_viewport_next;
			}

			if (x == vhb.xu) break;
		}

		if (y == vhb.yu) break;
	}

	if (update_vehicles) ProcessDeferredUpdateVehicleViewportHashes();
}

/**
 * Add the vehicle sprites that should be drawn at a part of the screen.
 * @param dpi Rectangle being drawn.
 * @param update_vehicles Whether to update vehicles around drawing rectangle.
 */
void ViewportAddVehicles(DrawPixelInfo *dpi, bool update_vehicles)
{
	if (update_vehicles) {
		ViewportAddVehiclesIntl<true>(dpi);
	} else {
		ViewportAddVehiclesIntl<false>(dpi);
	}
}

/** Surface maps show trains along visible tunnels. Cutaways keep the selected depth. */
static bool IsVehicleVisibleOnMap(const Vehicle *v)
{
	if (v->type != VehicleType::Train) return !v->vehstatus.Test(VehState::Hidden);

	const Train *part = Train::From(v);
	if (part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) return false;
	if (_underground_rail_view) return IsVehicleAtViewDepth(v) || IsTrainVisibleInCut(v);
	if (!v->vehstatus.Test(VehState::Hidden)) return true;

	/* Hidden suppresses full-size sprites. At map zoom, use each part's
	 * actual tunnel membership, never the head's reservation ahead. */
	return (_settings_client.gui.show_tunnels_on_map && IsTrainInsideRailTunnel(part)) ||
			GetSurfaceTrainPortalClip(v) != nullptr;
}

void ViewportMapDrawVehicles(DrawPixelInfo *dpi, Viewport *vp)
{
	/* The save rectangle */
	const int l = vp->virtual_left;
	const int r = vp->virtual_left + vp->virtual_width;
	const int t = vp->virtual_top;
	const int b = vp->virtual_top + vp->virtual_height;

	/* The hash area to scan */
	const ViewportHashBound vhb = GetViewportHashBound(l, r, t, b, 0, 0);

	Blitter *blitter = BlitterFactory::GetCurrentBlitter();
	for (int y = vhb.yl;; y = (y + (1 << 6)) & (0x3F << 6)) {
		if (vp->map_draw_vehicles_cache.done_hash_bits[y >> 6] != UINT64_MAX) {
			for (int x = vhb.xl;; x = (x + 1) & 0x3F) {
				if (!HasBit(vp->map_draw_vehicles_cache.done_hash_bits[y >> 6], x)) {
					SetBit(vp->map_draw_vehicles_cache.done_hash_bits[y >> 6], x);
					const Vehicle *v = _vehicle_viewport_hash[x + y]; // already masked & 0xFFF

					while (v != nullptr) {
						if (v->type != VehicleType::Effect && !v->vehstatus.Test(VehState::Unclickable) && IsVehicleVisibleOnMap(v)) {
							Point pt = { v->coord.left, v->coord.top };
							if (pt.x >= l && pt.x < r && pt.y >= t && pt.y < b) {
								const int pixel_x = UnScaleByZoomLower(pt.x - l, dpi->zoom);
								const int pixel_y = UnScaleByZoomLower(pt.y - t, dpi->zoom);
								const int pos = pixel_x + (pixel_y) * vp->width;
								SetBit(vp->map_draw_vehicles_cache.vehicle_pixels[pos / VP_BLOCK_BITS], pos % VP_BLOCK_BITS);
							}
						}
						v = v->hash_viewport_next;
					}
				}

				if (x == vhb.xu) break;
			}
		}

		if (y == vhb.yu) break;
	}

	/* The drawing rectangle */
	int mask = ScaleByZoom(-1, vp->zoom);
	const int dl = UnScaleByZoomLower(dpi->left - (vp->virtual_left & mask), dpi->zoom);
	const int dr = UnScaleByZoomLower(dpi->left + dpi->width - (vp->virtual_left & mask), dpi->zoom);
	const int dt = UnScaleByZoomLower(dpi->top - (vp->virtual_top & mask), dpi->zoom);
	const int db = UnScaleByZoomLower(dpi->top + dpi->height - (vp->virtual_top & mask), dpi->zoom);
	int y_ptr = vp->width * dt;
	for (int y = dt; y < db; y++, y_ptr += vp->width) {
		const uint row_start = static_cast<uint>(y_ptr + dl);
		const uint row_end = static_cast<uint>(y_ptr + dr);

		ViewPortBlockT ignore_mask = GetBitMaskSC<ViewPortBlockT>(0, row_start % VP_BLOCK_BITS);
		const ViewPortBlockT *ptr = vp->map_draw_vehicles_cache.vehicle_pixels.data() + (row_start / VP_BLOCK_BITS);
		for (uint block = row_start - (row_start % VP_BLOCK_BITS); block < row_end; block += VP_BLOCK_BITS, ignore_mask = 0, ptr++) {
			const ViewPortBlockT value = *ptr & ~ignore_mask;
			for (uint8_t bit : SetBitIterator(value)) {
				uint pos = block + bit;
				if (pos >= row_end) break;
				blitter->SetPixel32(dpi->dst_ptr, pos - row_start, y - dt, PC_WHITE, Colour(0xFC, 0xFC, 0xFC).data);
			}
		}
	}
}

/**
 * Find the vehicle close to the clicked coordinates.
 * @param vp Viewport clicked in.
 * @param x  X coordinate in the viewport.
 * @param y  Y coordinate in the viewport.
 * @return Closest vehicle, or \c nullptr if none found.
 */
Vehicle *CheckClickOnVehicle(const Viewport *vp, int x, int y)
{
	Vehicle *found = nullptr;
	uint dist, best_dist = UINT_MAX;

	if ((uint)(x -= vp->left) >= (uint)vp->width || (uint)(y -= vp->top) >= (uint)vp->height) return nullptr;

	x = ScaleByZoom(x, vp->zoom) + vp->virtual_left;
	y = ScaleByZoom(y, vp->zoom) + vp->virtual_top;

	/* The hash area to scan */
	const ViewportHashBound vhb = GetViewportHashBound(x, x, y, y, 0, 0);

	for (int hy = vhb.yl;; hy = (hy + (1 << 6)) & (0x3F << 6)) {
		for (int hx = vhb.xl;; hx = (hx + 1) & 0x3F) {
			Vehicle *v = _vehicle_viewport_hash[hx + hy]; // already masked & 0xFFF

			while (v != nullptr) {
				const SubSprite *portal_clip = _underground_rail_view ? nullptr : GetSurfaceTrainPortalClip(v);
				if (!v->vehstatus.Test(VehState::Unclickable) &&
					((IsRoadVehicleVisibleInCut(v) || v->type != VehicleType::Road || RoadVehicle::From(v)->buried_level == INT16_MIN) &&
					(portal_clip != nullptr || IsTrainVisibleInCut(v) || IsRoadVehicleVisibleInCut(v) || (v->IsDrawn() && IsVehicleAtViewDepth(v)))) &&
					x >= v->coord.left && x <= v->coord.right &&
					y >= v->coord.top && y <= v->coord.bottom) {

					if (portal_clip != nullptr) {
						const int dx = x - RemapCoords(v->x_pos, v->y_pos, v->z_pos).x;
						if (dx < portal_clip->left * int(ZOOM_BASE) || dx >= (portal_clip->right + 1) * int(ZOOM_BASE)) {
							v = v->hash_viewport_next;
							continue;
						}
					}
					dist = std::max(
						abs(((v->coord.left + v->coord.right) >> 1) - x),
						abs(((v->coord.top + v->coord.bottom) >> 1) - y)
					);

					if (dist < best_dist) {
						found = v;
						best_dist = dist;
					}
				}
				v = v->hash_viewport_next;
			}

			if (hx == vhb.xu) break;
		}

		if (hy == vhb.yu) break;
	}

	return found;
}

/**
 * Decrease the value of a vehicle.
 * @param v %Vehicle to devaluate.
 */
void DecreaseVehicleValue(Vehicle *v)
{
	v->value -= v->value >> 8;
	SetWindowDirty(WindowClass::VehicleDetails, v->index);
}

using BreakdownChances = std::array<const uint8_t, 4>;
/** The chances for the different types of vehicles to suffer from different types of breakdowns
 * The chance for a given breakdown type n is _breakdown_chances[vehtype][n] - _breakdown_chances[vehtype][n-1] */
static const VehicleTypeIndexArray<BreakdownChances> _breakdown_chances{
	BreakdownChances{ //Trains:
		25,  ///< 10% chance for BREAKDOWN_CRITICAL.
		51,  ///< 10% chance for BREAKDOWN_EM_STOP.
		127, ///< 30% chance for BREAKDOWN_LOW_SPEED.
		255, ///< 50% chance for BREAKDOWN_LOW_POWER.
	},
	BreakdownChances{ //Road Vehicles:
		51,  ///< 20% chance for BREAKDOWN_CRITICAL.
		76,  ///< 10% chance for BREAKDOWN_EM_STOP.
		153, ///< 30% chance for BREAKDOWN_LOW_SPEED.
		255, ///< 40% chance for BREAKDOWN_LOW_POWER.
	},
	BreakdownChances{ //Ships:
		51,  ///< 20% chance for BREAKDOWN_CRITICAL.
		76,  ///< 10% chance for BREAKDOWN_EM_STOP.
		178, ///< 40% chance for BREAKDOWN_LOW_SPEED.
		255, ///< 30% chance for BREAKDOWN_LOW_POWER.
	},
	BreakdownChances{ //Aircraft:
		178, ///< 70% chance for BREAKDOWN_AIRCRAFT_SPEED.
		229, ///< 20% chance for BREAKDOWN_AIRCRAFT_DEPOT.
		255, ///< 10% chance for BREAKDOWN_AIRCRAFT_EM_LANDING.
		255, ///< Aircraft have only 3 breakdown types, so anything above 0% here will cause a crash.
	},
};

/**
 * Determine the type of breakdown a vehicle will have.
 * Results are saved in breakdown_type and breakdown_severity.
 * @param v the vehicle in question.
 * @param r the random number to use. (Note that bits 0..6 are already used)
 */
void DetermineBreakdownType(Vehicle *v, uint32_t r) {
	/* if 'improved breakdowns' is off, just do the classic breakdown */
	if (!_settings_game.vehicle.improved_breakdowns) {
		v->breakdown_type = BREAKDOWN_CRITICAL;
		v->breakdown_severity = 40; //only used by aircraft (321 km/h)
		return;
	}
	uint8_t rand = GB(r, 8, 8);
	const BreakdownChances &breakdown_type_chance = _breakdown_chances[v->type];

	if (v->type == VehicleType::Aircraft) {
		if (rand <= breakdown_type_chance[BREAKDOWN_AIRCRAFT_SPEED]) {
			v->breakdown_type = BREAKDOWN_AIRCRAFT_SPEED;
			/* all speed values here are 1/8th of the real max speed in km/h */
			uint8_t max_speed = std::max(1, std::min(v->vcache.cached_max_speed >> 3, 255));
			uint8_t min_speed = std::max(1, std::min(15 + (max_speed >> 2), v->vcache.cached_max_speed >> 4));
			v->breakdown_severity = min_speed + (((v->reliability + GB(r, 16, 16)) * (max_speed - min_speed)) >> 17);
		} else if (rand <= breakdown_type_chance[BREAKDOWN_AIRCRAFT_DEPOT]) {
			v->breakdown_type = BREAKDOWN_AIRCRAFT_DEPOT;
		} else if (rand <= breakdown_type_chance[BREAKDOWN_AIRCRAFT_EM_LANDING]) {
			/* emergency landings only happen when reliability < 87% */
			if (v->reliability < 0xDDDD) {
				v->breakdown_type = BREAKDOWN_AIRCRAFT_EM_LANDING;
			} else {
				/* try again */
				DetermineBreakdownType(v, Random());
			}
		} else {
			NOT_REACHED();
		}
		return;
	}

	if (rand <= breakdown_type_chance[BREAKDOWN_CRITICAL]) {
		v->breakdown_type = BREAKDOWN_CRITICAL;
	} else if (rand <= breakdown_type_chance[BREAKDOWN_EM_STOP]) {
		/* Non-front engines cannot have emergency stops */
		if (v->type == VehicleType::Train && !(Train::From(v)->IsFrontEngine())) {
			return DetermineBreakdownType(v, Random());
		}
		v->breakdown_type = BREAKDOWN_EM_STOP;
		v->breakdown_delay >>= 2; //emergency stops don't last long (1/4 of normal)
	} else if (rand <= breakdown_type_chance[BREAKDOWN_LOW_SPEED]) {
		v->breakdown_type = BREAKDOWN_LOW_SPEED;
		/* average of random and reliability */
		uint16_t rand2 = (GB(r, 16, 16) + v->reliability) >> 1;
		uint16_t max_speed =
			(v->type == VehicleType::Train) ?
			GetVehicleProperty(v, PROP_TRAIN_SPEED, RailVehInfo(v->engine_type)->max_speed) :
			(v->type == VehicleType::Road ) ?
			GetVehicleProperty(v, PROP_ROADVEH_SPEED, RoadVehInfo(v->engine_type)->max_speed) :
			(v->type == VehicleType::Ship) ?
			GetVehicleProperty(v, PROP_SHIP_SPEED, ShipVehInfo(v->engine_type)->max_speed ) :
			GetVehicleProperty(v, PROP_AIRCRAFT_SPEED, AircraftVehInfo(v->engine_type)->max_speed);
		uint8_t min_speed = std::min(41, max_speed >> 2);
		/* we use the min() function here because we want to use the real value of max_speed for the min_speed calculation */
		max_speed = std::min<uint16_t>(max_speed, 255);
		v->breakdown_severity = Clamp((max_speed * rand2) >> 16, min_speed, max_speed);
	} else if (rand <= breakdown_type_chance[BREAKDOWN_LOW_POWER]) {
		v->breakdown_type = BREAKDOWN_LOW_POWER;
		/** within this type there are two possibilities: (50/50)
		 * power reduction (10-90%), or no power at all */
		if (GB(r, 7, 1)) {
			v->breakdown_severity = Clamp((GB(r, 16, 16) + v->reliability) >> 9, 26, 231);
		} else {
			v->breakdown_severity = 0;
		}
	} else {
		NOT_REACHED();
	}
}

/**
 * Periodic check for a vehicle to maybe break down.
 * @param v The vehicle to consider breaking.
 */
void CheckVehicleBreakdown(Vehicle *v)
{
	/* Vehicles in the menu don't break down. */
	if (_game_mode == GameMode::Menu) return;

	/* If both breakdowns and automatic servicing are disabled, we don't decrease reliability or break down. */
	if (_settings_game.difficulty.vehicle_breakdowns == VehicleBreakdowns::None && _settings_game.order.no_servicing_if_no_breakdowns) return;

	/* With Reduced breakdowns, vehicles (un)loading at stations don't lose reliability. */
	if (_settings_game.difficulty.vehicle_breakdowns != VehicleBreakdowns::Normal && v->First()->current_order.IsType(OT_LOADING)) return;

	/* Decrease reliability. */
	const int rel_old = v->reliability;
	const int reliability_dec = (v->reliability_spd_dec << 5) >> (5 - _settings_game.difficulty.reliability_decay_speed);
	const int rel = Clamp(rel_old - reliability_dec, 0, Engine::Get(v->engine_type)->reliability);
	v->reliability = rel;
	if ((rel_old >> 8) != (rel >> 8)) SetWindowDirty(WindowClass::VehicleDetails, v->Primary()->index);

	/* Some vehicles lose reliability but won't break down. */
	/* Breakdowns are disabled. */
	if (_settings_game.difficulty.vehicle_breakdowns == VehicleBreakdowns::None) return;
	/* The vehicle is already broken down. */
	if (v->breakdown_ctr != 0) return;
	/* The vehicle is stopped or going very slow. */
	if (v->Primary()->cur_speed < 5) return;
	/* The vehicle has been manually stopped. */
	if (v->Primary()->vehstatus.Test(VehState::Stopped)) return;
	/* Aircraft is not flying. */
	if (v->type == VehicleType::Aircraft && (!Aircraft::From(v)->IsNormalAircraft() || !Aircraft::From(v)->IsAircraftFlying())) return;
	/* Not a suitable train engine to break down. */
	if (v->type == VehicleType::Train && !(Train::From(v)->IsFrontEngine()) && !_settings_game.vehicle.improved_breakdowns) return;

	/* Time to consider breaking down. */

	uint32_t r = Random();

	/* Increase chance of failure. */
	int chance = v->breakdown_chance + 1;
	if (Chance16I(1, 25, r)) chance += 25;
	chance = ClampTo<uint8_t>(chance);
	v->breakdown_chance = chance;

	if (_settings_game.vehicle.improved_breakdowns) {
		if (v->type == VehicleType::Train && Train::From(v)->IsMultiheaded()) {
			/* Dual engines have their breakdown chances reduced to 70% of the normal value */
			chance = chance * 7 / 10;
		}
		chance *= v->Primary()->breakdown_chance_factor;
		chance >>= 7;
	}
	/**
	 * Chance is (1 - reliability) * breakdown_setting * breakdown_chance / 10.
	 * breakdown_setting is scaled by 2 to support a value of 1/2 (setting value 64).
	 * Chance is (1 - reliability) * breakdown_scaling_x2 * breakdown_chance / 20.
	 *
	 * At 90% reliabilty, normal setting (2) and average breakdown_chance (128),
	 * a vehicle will break down (on average) every 100 days.
	 * This *should* mean that vehicles break down about as often as (or a little less than) they used to.
	 * However, because breakdowns are no longer by definition a complete stop,
	 * their impact will be significantly less.
	 */
	uint32_t r1 = Random();
	uint32_t breakdown_scaling_x2 = (_settings_game.difficulty.vehicle_breakdowns == VehicleBreakdowns::VeryReduced) ? 1 : (to_underlying(_settings_game.difficulty.vehicle_breakdowns) * 2);
	if ((uint32_t) (0xffff - v->reliability) * breakdown_scaling_x2 * chance > GB(r1, 0, 24) * 10 * 2) {
		uint32_t r2 = Random();
		v->breakdown_ctr = GB(r1, 24, 6) + 0xF;
		if (v->type == VehicleType::Train) Train::From(v)->Primary()->flags.Set(VehicleRailFlag::ConsistBreakdown);
		v->breakdown_delay = GB(r2, 0, 7) + 0x80;
		v->breakdown_chance = 0;
		DetermineBreakdownType(v, r2);
	}
}

/**
 * Handle all of the aspects of a vehicle breakdown
 * This includes adding smoke and sounds, and ending the breakdown when appropriate.
 * @return true iff the vehicle is stopped because of a breakdown
 * @note This function always returns false for aircraft, since these never stop for breakdowns
 */
bool Vehicle::HandleBreakdown()
{
	/* Possible states for Vehicle::breakdown_ctr
	 * 0  - vehicle is running normally
	 * 1  - vehicle is currently broken down
	 * 2  - vehicle is going to break down now
	 * >2 - vehicle is counting down to the actual breakdown event */
	switch (this->breakdown_ctr) {
		case 0:
			return false;

		case 2:
			this->breakdown_ctr = 1;

			if (this->breakdowns_since_last_service != 255) {
				this->breakdowns_since_last_service++;
			}

			if (this->type == VehicleType::Aircraft) {
				this->MarkDirty();
				assert(this->breakdown_type <= BREAKDOWN_AIRCRAFT_EM_LANDING);
				/* Aircraft just need this flag, the rest is handled elsewhere */
				this->vehstatus.Set(VehState::AircraftBroken);
				if(this->breakdown_type == BREAKDOWN_AIRCRAFT_SPEED ||
						(this->current_order.IsType(OT_GOTO_DEPOT) &&
						this->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::Breakdown) &&
						GetTargetAirportIfValid(Aircraft::From(this)) != nullptr)) return false;
			} else if (this->type == VehicleType::Train) {
				Train *t = Train::From(this);
				if (this->breakdown_type == BREAKDOWN_LOW_POWER ||
						this->Primary()->cur_speed <= ((this->breakdown_type == BREAKDOWN_LOW_SPEED) ? this->breakdown_severity : 0)) {
					switch (this->breakdown_type) {
						case BREAKDOWN_RV_CRASH:
							if (_settings_game.vehicle.improved_breakdowns) t->flags.Set(VehicleRailFlag::HasHitRoadVehicle);
						/* FALL THROUGH */
						case BREAKDOWN_CRITICAL:
							if (!PlayVehicleSound(this, VehicleSoundEvent::Breakdown)) {
								SndPlayVehicleFx((_settings_game.game_creation.landscape != LandscapeType::Toyland) ? SND_10_BREAKDOWN_TRAIN_SHIP : SND_3A_BREAKDOWN_TRAIN_SHIP_TOYLAND, this);
							}
							if (!this->vehstatus.Test(VehState::Hidden) && !EngInfo(this->engine_type)->misc_flags.Test(EngineMiscFlag::NoBreakdownSmoke) && this->breakdown_delay > 0) {
								EffectVehicle *u = CreateEffectVehicleRel(this, 4, 4, 5, EV_BREAKDOWN_SMOKE);
								if (u != nullptr) u->animation_state = this->breakdown_delay * 2;
							}
							/* Max Speed reduction*/
							if (_settings_game.vehicle.improved_breakdowns) {
								if (!t->flags.Test(VehicleRailFlag::NeedRepair)) {
									t->flags.Set(VehicleRailFlag::NeedRepair);
									t->critical_breakdown_count = 1;
								} else if (t->critical_breakdown_count != 255) {
									t->critical_breakdown_count++;
								}
								t->First()->ConsistChanged(CCF_TRACK);
							}
						/* FALL THROUGH */
						case BREAKDOWN_EM_STOP:
							CheckBreakdownFlags(t->Primary());
							t->Primary()->flags.Set(VehicleRailFlag::BreakdownStopped);
							break;
						case BREAKDOWN_BRAKE_OVERHEAT:
							CheckBreakdownFlags(t->Primary());
							t->Primary()->flags.Set(VehicleRailFlag::BreakdownStopped);
							break;
						case BREAKDOWN_LOW_SPEED:
							CheckBreakdownFlags(t->Primary());
							t->Primary()->flags.Set(VehicleRailFlag::BreakdownSpeed);
							break;
						case BREAKDOWN_LOW_POWER:
							t->Primary()->flags.Set(VehicleRailFlag::BreakdownPower);
							break;
						default: NOT_REACHED();
					}
					this->Primary()->MarkDirty();
					SetWindowDirty(WindowClass::VehicleView, this->index);
					SetWindowDirty(WindowClass::VehicleDetails, this->index);
				} else {
					this->breakdown_ctr = 2; // wait until slowdown
					this->breakdowns_since_last_service--;
					Train::From(this)->flags.Set(VehicleRailFlag::BreakdownBraking);
					return false;
				}
				if (!this->vehstatus.Test(VehState::Hidden) && (this->breakdown_type == BREAKDOWN_LOW_SPEED || this->breakdown_type == BREAKDOWN_LOW_POWER)
						&& !EngInfo(this->engine_type)->misc_flags.Test(EngineMiscFlag::NoBreakdownSmoke)) {
					EffectVehicle *u = CreateEffectVehicleRel(this, 0, 0, 2, EV_BREAKDOWN_SMOKE); //some grey clouds to indicate a broken engine
					if (u != nullptr) u->animation_state = 25;
				}
			} else {
				switch (this->breakdown_type) {
					case BREAKDOWN_CRITICAL:
						if (!PlayVehicleSound(this, VehicleSoundEvent::Breakdown)) {
							bool train_or_ship = this->type == VehicleType::Train || this->type == VehicleType::Ship;
							SndPlayVehicleFx((_settings_game.game_creation.landscape != LandscapeType::Toyland) ?
								(train_or_ship ? SND_10_BREAKDOWN_TRAIN_SHIP : SND_0F_BREAKDOWN_ROADVEHICLE) :
								(train_or_ship ? SND_3A_BREAKDOWN_TRAIN_SHIP_TOYLAND : SND_35_BREAKDOWN_ROADVEHICLE_TOYLAND), this);
						}
						if (!this->vehstatus.Test(VehState::Hidden) && !EngInfo(this->engine_type)->misc_flags.Test(EngineMiscFlag::NoBreakdownSmoke) && this->breakdown_delay > 0) {
							EffectVehicle *u = CreateEffectVehicleRel(this, 4, 4, 5, EV_BREAKDOWN_SMOKE);
							if (u != nullptr) u->animation_state = this->breakdown_delay * 2;
						}
						if (_settings_game.vehicle.improved_breakdowns) {
							if (this->type == VehicleType::Road) {
								if (RoadVehicle::From(this)->critical_breakdown_count != 255) {
									RoadVehicle::From(this)->critical_breakdown_count++;
								}
							} else if (this->type == VehicleType::Ship) {
								if (Ship::From(this)->critical_breakdown_count != 255) {
									Ship::From(this)->critical_breakdown_count++;
								}
							}
						}
					/* FALL THROUGH */
					case BREAKDOWN_EM_STOP:
						this->cur_speed = 0;
						break;
					case BREAKDOWN_LOW_SPEED:
					case BREAKDOWN_LOW_POWER:
						/* do nothing */
						break;
					default: NOT_REACHED();
				}
				if (!this->vehstatus.Test(VehState::Hidden) &&
						(this->breakdown_type == BREAKDOWN_LOW_SPEED || this->breakdown_type == BREAKDOWN_LOW_POWER) &&
						!EngInfo(this->engine_type)->misc_flags.Test(EngineMiscFlag::NoBreakdownSmoke)) {
					/* Some gray clouds to indicate a broken RV */
					EffectVehicle *u = CreateEffectVehicleRel(this, 0, 0, 2, EV_BREAKDOWN_SMOKE);
					if (u != nullptr) u->animation_state = 25;
				}
				this->Primary()->MarkDirty();
				SetWindowDirty(WindowClass::VehicleView, this->index);
				SetWindowDirty(WindowClass::VehicleDetails, this->index);
				return (this->breakdown_type == BREAKDOWN_CRITICAL || this->breakdown_type == BREAKDOWN_EM_STOP);
			}

			[[fallthrough]];
		case 1:
			/* Aircraft breakdowns end only when arriving at the airport */
			if (this->type == VehicleType::Aircraft) return false;

			/* For trains this function is called twice per tick, so decrease v->breakdown_delay at half the rate */
			if ((this->tick_counter & (this->type == VehicleType::Train ? 3 : 1)) == 0) {
				if (--this->breakdown_delay == 0) {
					this->breakdown_ctr = 0;
					if (this->type == VehicleType::Train) {
						CheckBreakdownFlags(Train::From(this->Primary()));
						this->Primary()->MarkDirty();
						SetWindowDirty(WindowClass::VehicleView, this->Primary()->index);
					} else {
						this->MarkDirty();
						SetWindowDirty(WindowClass::VehicleView, this->index);
					}
				}
			}
			return (this->breakdown_type == BREAKDOWN_CRITICAL || this->breakdown_type == BREAKDOWN_EM_STOP ||
					this->breakdown_type == BREAKDOWN_RV_CRASH || this->breakdown_type == BREAKDOWN_BRAKE_OVERHEAT);

		default:
			if (!this->current_order.IsType(OT_LOADING)) this->breakdown_ctr--;
			return false;
	}
}

/**
 * Update economy age of a vehicle.
 * @param v Vehicle to update.
 */
void EconomyAgeVehicle(Vehicle *v)
{
	/* Stop if a virtual vehicle */
	if (v->IsVirtualOrCarried()) return;

	if (v->economy_age < EconTime::MAX_DATE.AsDelta()) {
		v->economy_age++;
		if (v->IsPrimaryVehicle() && v->economy_age == VEHICLE_PROFIT_MIN_AGE + 1) GroupStatistics::VehicleReachedMinAge(v);
	}
}

/**
 * Update age of a vehicle.
 * @param v Vehicle to update.
 */
void AgeVehicle(Vehicle *v)
{
	/* Stop if a virtual vehicle */
	if (v->IsVirtualOrCarried()) return;

	if (v->age < CalTime::MAX_DATE.AsDelta()) v->age++;

	if (!v->IsPrimaryVehicle() && (v->type != VehicleType::Train || !Train::From(v)->IsEngine())) return;

	CalTime::DateDelta age = v->age - v->max_age;
	for (int i = 0; i <= 4; i++) {
		if (age == CalTime::DateAtStartOfYear(CalTime::Year{i}).AsDelta()) {
			v->reliability_spd_dec <<= 1;
			break;
		}
	}

	SetWindowDirty(WindowClass::VehicleDetails, v->index);

	/* Don't warn if warnings are disabled */
	if (!_settings_client.gui.old_vehicle_warn) return;

	/* Don't warn about vehicles which are non-primary (e.g., part of an articulated vehicle), don't belong to us, are crashed, or are stopped */
	if (v->Previous() != nullptr || v->owner != _local_company || v->vehstatus.Any({VehState::Crashed, VehState::Stopped})) return;

	const Company *c = Company::Get(v->owner);
	/* Don't warn if a renew is active */
	if (c->settings.engine_renew && v->GetEngine()->company_avail.Any()) return;
	/* Don't warn if a replacement is active */
	if (EngineHasReplacementForCompany(c, v->engine_type, v->group_id)) return;

	StringID str;
	if (age == -DAYS_IN_LEAP_YEAR) {
		str = STR_NEWS_VEHICLE_IS_GETTING_OLD;
	} else if (age == 0) {
		str = STR_NEWS_VEHICLE_IS_GETTING_VERY_OLD;
	} else if (age > 0 && (age % DAYS_IN_LEAP_YEAR) == 0) {
		str = STR_NEWS_VEHICLE_IS_GETTING_VERY_OLD_AND;
	} else {
		return;
	}

	AddVehicleAdviceNewsItem(AdviceType::VehicleOld, GetEncodedString(str, v->index), v->index);
}

/**
 * Calculates how full a vehicle is.
 * @param front The front vehicle of the consist to check.
 * @param colour The string to show depending on if we are unloading or loading
 * @return A percentage of how full the Vehicle is.
 *         Percentages are rounded towards 50%, so that 0% and 100% are only returned
 *         if the vehicle is completely empty or full.
 *         This is useful for both display and conditional orders.
 */
uint8_t CalcPercentVehicleFilled(const Vehicle *front, StringID *colour)
{
	int count = RVTransportGetConsistCargoAmount(front);
	int max = 0;
	int cars = 0;
	int unloading = 0;
	bool loading = false;

	bool is_loading = front->current_order.IsType(OT_LOADING);

	/* The station may be nullptr when the (colour) string does not need to be set. */
	const Station *st = Station::GetIfValid(front->last_station_visited);
	assert(colour == nullptr || (st != nullptr && is_loading));

	bool order_no_load = is_loading && (front->current_order.GetLoadType() == OrderLoadType::NoLoad);
	bool order_full_load = is_loading && front->current_order.IsFullLoadOrder();

	/* Count up max and used. The chain may extend before the front vehicle
	 * (e.g. a primary vehicle sitting at the chain tail after a decouple),
	 * so always walk from the physical chain head. */
	for (const Vehicle *v = front->First(); v != nullptr; v = v->Next()) {
		max += v->cargo_cap;
		if (v->cargo_cap != 0 && colour != nullptr) {
			unloading += v->vehicle_flags.Test(VehicleFlag::CargoUnloading) ? 1 : 0;
			loading |= !order_no_load &&
					(order_full_load || st->goods[v->cargo_type].HasRating()) &&
					!front->vehicle_flags.Test(VehicleFlag::LoadingFinished) && !front->vehicle_flags.Test(VehicleFlag::StopLoading);
			cars++;
		}
	}

	if (colour != nullptr) {
		if (unloading == 0 && loading) {
			*colour = STR_PERCENT_UP;
		} else if (unloading == 0 && !loading) {
			*colour = STR_PERCENT_NONE;
		} else if (cars == unloading || !loading) {
			*colour = STR_PERCENT_DOWN;
		} else {
			*colour = STR_PERCENT_UP_DOWN;
		}
	}

	/* Train without capacity */
	if (max == 0) return 100;

	/* Return the percentage */
	if (count * 2 < max) {
		/* Less than 50%; round up, so that 0% means really empty. */
		return CeilDiv(count * 100, max);
	} else {
		/* More than 50%; round down, so that 100% means really full. */
		return (count * 100) / max;
	}
}

uint8_t CalcPercentVehicleFilledOfCargo(const Vehicle *front, CargoType cargo)
{
	int count = RVTransportGetConsistCargoAmount(front, cargo);
	int max = 0;

	/* Count up max and used */
	for (const Vehicle *v = front->First(); v != nullptr; v = v->Next()) {
		if (v->cargo_type != cargo) continue;
		max += v->cargo_cap;
	}

	/* Train without capacity */
	if (max == 0) return 0;

	/* Return the percentage */
	if (count * 2 < max) {
		/* Less than 50%; round up, so that 0% means really empty. */
		return CeilDiv(count * 100, max);
	} else {
		/* More than 50%; round down, so that 100% means really full. */
		return (count * 100) / max;
	}
}

/**
 * A first-stage external portal is a native rail depot near the map edge.
 */
bool Vehicle::IsExternalPortal(TileIndex tile)
{
	if (!IsValidTile(tile)) return false;
	if (IsRoadDepotTile(tile) || IsShipDepotTile(tile)) return Depot::IsExternalConnection(tile);
	if (!IsRailDepotTile(tile)) return false;
	return std::min({TileX(tile), TileY(tile), Map::SizeX() - 1 - TileX(tile), Map::SizeY() - 1 - TileY(tile)}) < 16;
}

bool Vehicle::BeginExternalTrip()
{
	if (!_settings_game.vehicle.external_connections || (this->type != VehicleType::Train && this->type != VehicleType::Road && this->type != VehicleType::Ship) ||
			!this->current_order.IsExternalTripOrder() || !this->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders) ||
			!IsExternalPortal(this->tile) || !IsInfraTileUsageAllowed(this->type, this->owner, this->tile)) return false;
	/* A vehicle may turn through another entrance at a dead end. Only the
	 * explicitly ordered entrance starts the off-map journey, including trains. */
	if (this->dest_tile != this->tile || GetBuriedDepotOf(this) != DepotID::Invalid()) return false;
	/* Ground vehicle parts occupy real tiles and must all have cleared the
	 * entrance. Multipart ships instead have abstract cargo holds without a
	 * tile or depot state; the physical ship represents their location. */
 for (const Vehicle *part = this->First(); part != nullptr; part = this->type == VehicleType::Ship ? nullptr : part->Next()) {
  if (!part->IsInDepot() || part->tile != this->tile) return false;
 }
 if (this->type == VehicleType::Train) {
  Train *train = Train::From(this);
	CancelTrainCoupleCheckpoint(train);
	/* The whole physical train has left the map. Release only the active
	 * automatic-yield detector and its dependent claims, retaining manual slots. */
	if (train->early_route_area != UINT16_MAX) {
		if (TraceRestrictSlot *slot=TraceRestrictSlot::GetIfValid(TraceRestrictSlotID{train->early_route_area});slot!=nullptr) slot->VacateByID(train->index);
	}
	train->early_route.clear();

 }

	const Depot *portal = Depot::GetIfValid(GetDepotIndex(this->tile));
	const ExternalCity *city = portal == nullptr ? nullptr : ExternalCity::GetIfValid(GetExternalCityForEntrance(portal->xy));
	this->external_trip_city = city == nullptr ? ExternalCityID::Invalid() : city->index;
	this->external_entry_tile = this->tile;
	this->external_return_pending = false;
	this->external_exit_depot = this->current_order.GetExternalReturnDepot();
	const Depot *exit = Depot::GetIfValid(this->external_exit_depot);
	this->external_exit_tile = exit == nullptr ? INVALID_TILE : exit->xy;
	this->StartExternalJourney(city);
	return true;
}

void Vehicle::StartExternalJourney(const ExternalCity *city)
{
	this->external_distance_tiles = city == nullptr ? std::max<uint>(1, _settings_game.vehicle.external_trip_distance) : city->distance_tiles;
	this->external_cruise_speed = std::max(1, std::min(this->GetDisplayMaxSpeed(), int(this->current_order.GetMaxSpeed())));
	const uint64_t leg = ExternalTravelTicks(this->external_distance_tiles, this->external_cruise_speed, this->type);
	const uint64_t stop = this->current_order.IsWaitTimetabled() ? this->current_order.GetTimetabledWait() :
		uint64_t(city == nullptr ? _settings_game.vehicle.external_stop_minutes : city->stop_minutes) * std::max<uint>(1, _settings_game.game_time.ticks_per_minute);
	this->external_arrival_tick = _state_ticks + StateTicksDelta{int64_t(leg)};
	this->external_departure_tick = this->external_arrival_tick + StateTicksDelta{int64_t(stop)};
	this->external_return_tick = this->external_departure_tick + StateTicksDelta{int64_t(leg)};
	this->external_arrival_handled = this->external_departure_handled = false;
	this->cur_speed = 0; // Native arrival has put the complete consist inside the depot.
	this->UpdateIsDrawn();
	this->ApplyStationServiceNumber(this->current_order);
	InvalidateWindowClassesData(WindowClass::ExternalEntrance);
	InvalidateWindowData(WindowClass::VehicleView, this->index);
}

uint64_t Vehicle::ExternalTravelTicks(uint16_t distance, uint16_t speed, VehicleType type)
{
	/* A straight native rail tile is 16 diagonal steps of 192 progress units.
	 * Trains advance twice per state tick. Do not equate tiles with kilometres. */
	if (type == VehicleType::Aircraft) return CeilDiv(uint64_t(distance) * TILE_SIZE * 256 * std::max<uint>(1, _settings_game.vehicle.plane_speed), uint64_t(2) * std::max<uint>(1, speed));
	const uint advance = (type == VehicleType::Road || type == VehicleType::Ship) ? GetAdvanceSpeed(2 * uint(speed)) : 2 * GetAdvanceSpeed(speed);
	uint64_t progress = uint64_t(distance) * TILE_SIZE * 192;
	uint64_t rate = std::max(1U, advance);
	if (type == VehicleType::Train && _settings_game.game_time.time_in_minutes) {
		/* Express the native travel time at the default clock rate in game minutes,
		 * then schedule it on the shared game clock. Round only the final deadline. */
		progress *= std::max<uint>(1, _settings_game.game_time.ticks_per_minute);
		rate *= 74;
	}
	return CeilDiv(progress, rate);
}
ExternalTripPhase Vehicle::GetExternalTripPhase() const
{
	const auto *v = this->Primary();
	if (v->external_return_pending) return ExternalTripPhase::Queued;
	if (!v->IsInExternalTrip()) return ExternalTripPhase::None;
	if (v->external_arrival_tick == INVALID_STATE_TICKS) return ExternalTripPhase::Legacy;
	if (_state_ticks < v->external_arrival_tick) return ExternalTripPhase::Outbound;
	if (!v->external_departure_handled) return ExternalTripPhase::Stopped;
	return ExternalTripPhase::Returning;
}
uint16_t Vehicle::GetExternalDisplaySpeed() const
{
	const auto phase = GetExternalTripPhase();
	return phase == ExternalTripPhase::Outbound || phase == ExternalTripPhase::Returning ? this->Primary()->external_cruise_speed : 0;
}

static bool ShouldVehicleContinueWaiting(Vehicle *v);
bool Vehicle::TickExternalTrip()
{
	if (!this->IsInExternalTrip()) return false;
	if (this->external_arrival_tick != INVALID_STATE_TICKS) {
		if (!this->external_arrival_handled && _state_ticks >= this->external_arrival_tick) {
			UpdateVehicleTimetable(this, true);
			this->current_order.MakeWaiting();
			this->current_order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
			this->external_arrival_handled = true;
			ServiceExternalCityVehicle(this, true);
			this->ResetRefitCaps();
			LinkRefresher::Run(this, true, false);
			if (this->current_order.IsWaitTimetabled()) {
				const int64_t wait = std::max<int64_t>(0, int64_t(this->current_order.GetTimetabledWait()) - this->lateness_counter);
				const auto return_leg = this->external_return_tick - this->external_departure_tick;
				this->external_departure_tick = _state_ticks + StateTicksDelta{wait};
				this->external_return_tick = this->external_departure_tick + return_leg;
			}
			InvalidateWindowData(WindowClass::VehicleView, this->index);
			InvalidateWindowClassesData(WindowClass::ExternalEntrance);
		}
		if (this->external_arrival_handled && !this->external_departure_handled) {
			this->current_loading_time++;
			if (_state_ticks >= this->external_departure_tick) {
				ServiceExternalCityVehicle(this, false);
				if (ExternalCityVehicleNeedsFullLoad(this) || ShouldVehicleContinueWaiting(this)) {
					this->external_departure_tick += StateTicksDelta{1};
					this->external_return_tick += StateTicksDelta{1};
					return true;
				}
				if (this->type == VehicleType::Train || this->type == VehicleType::Aircraft || this->type == VehicleType::Ship) {
					const ExternalCity *city = ExternalCity::GetIfValid(this->external_trip_city);
					if (city) ReleaseMissedPassengerTickets(*this, city->market_station);
				}
				this->HandleWaiting(true, false);
				this->external_departure_handled = true;
				InvalidateWindowData(WindowClass::VehicleView, this->index);
				InvalidateWindowClassesData(WindowClass::ExternalEntrance);
			}
		}
	}
	if (_state_ticks < this->external_return_tick) return true;
	if (this->type == VehicleType::Aircraft) {
		/* No usable airport: retry at a bounded, deterministic interval. */
		if (this->external_return_pending && (this->tick_counter & 31) != 0) return true;
		if (!Aircraft::From(this)->ResumeExternalFlight()) { this->external_return_pending = true; return true; }
		this->external_return_tick = this->external_arrival_tick = this->external_departure_tick = INVALID_STATE_TICKS;
		this->external_return_pending = false;
		this->external_trip_city = ExternalCityID::Invalid();
		return true;
	}
	if (this->external_entry_tile == INVALID_TILE) this->external_entry_tile = this->tile;
	/* The complete hidden consist can change entrances while outside the map.
	 * A removed or incompatible return entrance falls back to the original one.
	 * Neither branch reserves track or exposes a vehicle on occupied rail. */
	if (this->type == VehicleType::Train && this->external_exit_depot != DepotID::Invalid()) TransferExternalTrainToEntrance(Train::From(this), this->external_exit_depot, this->external_exit_tile);
	if (this->type == VehicleType::Road && this->external_exit_depot != DepotID::Invalid()) TransferExternalRoadVehicleToEntrance(RoadVehicle::From(this), this->external_exit_depot, this->external_exit_tile);
	if (this->type == VehicleType::Ship && this->external_exit_depot != DepotID::Invalid()) TransferExternalShipToEntrance(Ship::From(this), this->external_exit_depot, this->external_exit_tile);
	this->external_return_pending = true;
	this->external_exit_depot = DepotID::Invalid();
	this->external_exit_tile = INVALID_TILE;
	/* A completed journey does not reserve a vehicle path. The following
	 * normal depot exit obtains its own native signal/PBS permission. */
	this->external_return_tick = INVALID_STATE_TICKS;
	this->external_arrival_tick = this->external_departure_tick = INVALID_STATE_TICKS;
	this->external_trip_city = ExternalCityID::Invalid();
	if (!this->external_departure_handled && this->current_order.IsType(OT_WAITING) && this->current_order.GetDepotExtraFlags().Test(OrderDepotExtraFlag::ExternalTrip)) {
		this->HandleWaiting(true, false);
	}
	InvalidateWindowData(WindowClass::VehicleView, this->index);
	return true;
}

/** Vehicle entirely entered a depot; update state, orders and servicing. */
void VehicleEnterDepot(Vehicle *v)
{
	/* Always work with the primary (consist info carrier) of the vehicle */
	dbg_assert(v == v->Primary());
	const Depot *buried_road = v->type == VehicleType::Road ? GetShelteredBuriedRoadDepot(*RoadVehicle::From(v)) : nullptr;
	const bool buried = (v->type == VehicleType::Train && Train::From(v)->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) || buried_road != nullptr;

	switch (v->type) {
		case VehicleType::Train: {
			Train *t = Train::From(v);
			/* A buried arrival already released its own claim. The surface tile may be unrelated. */
			if (!buried) {
				SetDepotReservation(t->tile, false);
				if (_settings_client.gui.show_track_reservation) MarkTileDirtyByTile(t->tile, VMDF_NOT_MAP_MODE);
				UpdateSignalsOnSegment(t->tile, DiagDirection::Invalid, t->owner);
			}
			t->wait_counter = 0;
			t->force_proceed = TFP_NONE;
			t->First()->ConsistChanged(CCF_ARRANGE);
			t->reverse_distance = 0;
			t->UpdateTrainSpeedAdaptationLimit(0);
			t->lookahead.reset();
			if (!t->vehstatus.Test(VehState::Crashed)) {
				t->crash_anim_pos = 0;
			}
			break;
		}

		case VehicleType::Road:
			break;

		case VehicleType::Ship: {
			Ship *ship = Ship::From(v);
			ship->state = TRACK_BIT_DEPOT;
			ship->UpdateCache();
			ship->UpdateViewport(true, true);
			SetWindowDirty(WindowClass::VehicleDepot, v->tile.base());
			break;
		}

		case VehicleType::Aircraft:
			break;
		default: NOT_REACHED();
	}
	DirtyVehicleListWindowForVehicle(v);

	if (v->type != VehicleType::Train && !buried) {
		/* Trains update the vehicle list when the first unit enters the depot and calls VehicleEnterDepot() when the last unit enters.
		 * We only increase the number of vehicles when the first one enters, so we will not need to search for more vehicles in the depot */
		InvalidateWindowData(WindowClass::VehicleDepot, v->tile.base());
	}
	if (buried) {
		InvalidateVehicleDepotWindow(v);
	} else {
		SetWindowDirty(WindowClass::VehicleDepot, v->tile.base());
		v->vehstatus.Set(VehState::Hidden);
	}
	/* Retain native whole-consist entry/exit without servicing or replacing
	 * a train which is still making its external journey. */
	if (!buried && v->BeginExternalTrip()) return;
    if (v->type == VehicleType::Road && Depot::IsExternalConnection(v->tile) &&
            v->current_order.IsType(OT_GOTO_DEPOT) && v->dest_tile != v->tile) {
        v->cur_speed = 0;
        return; // A turning entrance is not a workshop or an arrival at the ordered city.
    }
	if (v->current_order.IsExternalTripOrder() && Vehicle::IsExternalPortal(v->tile) && v->dest_tile != v->tile) {
		v->cur_speed = 0;
		return; // Keep the scheduled destination; no refit, service or timetable arrival here.
	}
	/* When trains are not allowed to temporarily stop in depots, keep them stopped in the depot
	 * until the player starts them manually. The train is only allowed to drive on if it is passing
	 * through this depot on its way to another one (handled below). */
	if (v->type == VehicleType::Train && _settings_game.vehicle.train_no_depot_temporary_stop) {
		v->vehstatus.Set(VehState::Stopped);
	}
	v->UpdateIsDrawn();
	v->cur_speed = 0;

	VehicleServiceInDepot(v);

	/* Store that the vehicle entered a depot this tick */
	VehicleEnteredDepotThisTick(v);

	/* After a vehicle trigger, the graphics and properties of the vehicle could change. */
	TriggerVehicleRandomisation(v, VehicleRandomTrigger::Depot);
	v->MarkDirty();

	InvalidateWindowData(WindowClass::VehicleView, v->index);

	if (v->current_order.IsType(OT_GOTO_DEPOT)) {
		const Order *real_order = v->GetOrder(v->cur_real_order_index);

		bool wrong_depot;
		if (v->type == VehicleType::Aircraft) {
			wrong_depot = v->current_order.GetDestination() != GetStationIndex(v->tile);
		} else if (v->type == VehicleType::Road) {
			const RoadVehicle *rv = RoadVehicle::From(v);
			const auto *entered_buried = rv->state == RVSB_IN_DEPOT && rv->buried_level != INT16_MIN ? GetShelteredBuriedRoadDepot(*rv) : nullptr;
			const auto *ordered_buried = GetOrderedBuriedRoadDepot(v->current_order);
			wrong_depot = v->dest_tile != v->tile || (entered_buried != nullptr ? ordered_buried != entered_buried : ordered_buried != nullptr);
		} else {
			wrong_depot = v->dest_tile != v->tile || (v->type == VehicleType::Train && buried != (GetOrderedBuriedRailDepot(v->current_order) != nullptr));
		}

		/* Test whether we are heading for this depot. If not, do nothing.
		 * Note: The target depot for nearest-/manual-depot-orders is only updated on junctions, but we want to accept every depot. */
		if (v->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders) &&
				real_order != nullptr && !(real_order->GetDepotActionType() & ODATFB_NEAREST_DEPOT) &&
				wrong_depot) {
			/* We are heading for another depot, keep driving. Do not leave the train stopped here. */
			if (v->type == VehicleType::Train) v->vehstatus.Reset(VehState::Stopped);
			return;
		}

		/* Test whether we are heading for this depot. If not, do nothing. */
		if (v->current_order.GetDepotExtraFlags().Test(OrderDepotExtraFlag::Specific) &&
				wrong_depot) {
			/* We are heading for another depot, keep driving. Do not leave the train stopped here. */
			if (v->type == VehicleType::Train) v->vehstatus.Reset(VehState::Stopped);
			return;
		}

		if (v->current_order.GetDepotActionType() & ODATFB_SELL) {
			_vehicles_to_sell.insert(v->index);
			return;
		}

		if (v->current_order.IsRefit()) {
			/* Road vehicle transport: the built-in "Vehicles (Car)" cargo is a normal cargo as far as
			 * refitting goes, so an order refit to or from it is applied like any other. */
			AutoRestoreBackup cur_company(_current_company, v->owner);
			CommandCost cost = Command<Commands::RefitVehicle>::Do(DoCommandFlag::Execute, v->index, v->current_order.GetRefitCargo(), 0xFF, false, false, 0);

			if (cost.Failed()) {
				_vehicles_to_autoreplace[v->index] = false;
				if (v->owner == _local_company) {
					/* Notify the user that we stopped the vehicle */
					AddVehicleAdviceNewsItem(AdviceType::RefitFailed, GetEncodedString(STR_NEWS_ORDER_REFIT_FAILED, v->index), v->index);
				}
			} else if (cost.GetCost() != 0) {
				v->profit_this_year -= cost.GetCost() << 8;
				if (v->owner == _local_company) {
					ShowCostOrIncomeAnimation(v->x_pos, v->y_pos, v->z_pos, cost.GetCost());
				}
			}
		}

		/* Handle the OrderDepotTypeFlag::PartOfOrders case. If there is a timetabled wait time, hold the train, otherwise skip to the next order.
		Note that if there is a only a travel_time, but no wait_time defined for the order, and the train arrives to the depot sooner as scheduled,
		he doesn't wait in it, as it would in stations. Thus, the original behaviour is maintained if there's no defined wait_time.*/
		if (v->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders)) {
			v->DeleteUnreachedImplicitOrders();
			UpdateVehicleTimetable(v, true);
			if (v->current_order.IsWaitTimetabled() && !(v->current_order.GetDepotActionType() & ODATFB_HALT)) {
				v->current_order.MakeWaiting();
				v->current_order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
				return;
			} else {
				v->IncrementImplicitOrderIndex();
			}
		}

		if (v->current_order.GetDepotActionType() & ODATFB_HALT) {
			/* Vehicles are always stopped on entering depots. Do not restart this one. */
			_vehicles_to_autoreplace[v->index] = false;
			/* Invalidate last_loading_station. As the link from the station
			 * before the stop to the station after the stop can't be predicted
			 * we shouldn't construct it when the vehicle visits the next stop. */
			v->last_loading_station = StationID::Invalid();
			v->vehicle_flags.Reset(VehicleFlag::LastLoadStationSeparate);

			/* Clear unbunching data. */
			v->ResetDepotUnbunching();

			/* Announce that the vehicle is waiting to players and AIs. */
			if (v->owner == _local_company) {
				AddVehicleAdviceNewsItem(AdviceType::VehicleWaiting, GetEncodedString(STR_NEWS_TRAIN_IS_WAITING + to_underlying(v->type), v->index), v->index);
			}
			AI::NewEvent(v->owner, new ScriptEventVehicleWaitingInDepot(v->index));
		}

		/* If we've entered our unbunching depot, record the round trip duration. */
		if (v->current_order.GetDepotActionType() & ODATFB_UNBUNCH && v->unbunch_state != nullptr && v->unbunch_state->depot_unbunching_last_departure != INVALID_STATE_TICKS) {
			Ticks measured_round_trip = (_state_ticks - v->unbunch_state->depot_unbunching_last_departure).AsTicks();
			Ticks &rtt = v->unbunch_state->round_trip_time;
			if (rtt == 0) {
				/* This might be our first round trip. */
				rtt = measured_round_trip;
			} else {
				/* If we have a previous trip, smooth the effects of outlier trip calculations caused by jams or other interference. */
				rtt = Clamp(measured_round_trip, (rtt / 2), ClampTo<Ticks>(rtt * 2));
			}
		}

		v->current_order.MakeDummy();
	}
}

/**
 * Update the vehicle on the viewport, updating the right hash and setting the
 *  new coordinates.
 * @param dirty Mark the (new and old) coordinates of the vehicle as dirty.
 */
void Vehicle::UpdateViewport(bool dirty)
{
	/* Skip updating sprites on dedicated servers without screen */
	if (IsHeadless()) return;

	/* z-bounds are not used. */
	Point pt = RemapCoords(this->x_pos + this->bounds.origin.x + this->bounds.offset.x, this->y_pos + this->bounds.origin.y + this->bounds.offset.y, this->z_pos);
	this->UpdateViewportAt(pt, dirty);
}

/** Reuse the projected sprite origin when the visibility check already computed it. */
void Vehicle::UpdateViewportAt(Point pt, bool dirty)
{
	Rect new_coord = ConvertRect<Rect16, Rect>(this->sprite_seq_bounds);
	new_coord.left   += pt.x;
	new_coord.top    += pt.y;
	new_coord.right  += pt.x + 2 * ZOOM_BASE;
	new_coord.bottom += pt.y + 2 * ZOOM_BASE;

	UpdateVehicleViewportHash(this, new_coord.left, new_coord.top);

	Rect old_coord = this->coord;
	this->coord = new_coord;

	if (dirty) {
		if (old_coord.left == INVALID_COORD) {
			this->MarkAllViewportsDirty();
		} else {
			::MarkAllViewportsDirty(
					std::min(old_coord.left,   this->coord.left),
					std::min(old_coord.top,    this->coord.top),
					std::max(old_coord.right,  this->coord.right),
					std::max(old_coord.bottom, this->coord.bottom),
					VMDF_NOT_LANDSCAPE | (this->type != VehicleType::Effect ? VMDF_NONE : VMDF_NOT_MAP_MODE)
			);
		}
	}
}

void Vehicle::UpdateViewportDeferred()
{
	Rect new_coord = ConvertRect<Rect16, Rect>(this->sprite_seq_bounds);

	Point pt = RemapCoords(this->x_pos + this->bounds.origin.x + this->bounds.offset.x, this->y_pos + this->bounds.origin.y + this->bounds.offset.y, this->z_pos);
	new_coord.left   += pt.x;
	new_coord.top    += pt.y;
	new_coord.right  += pt.x + 2 * ZOOM_BASE;
	new_coord.bottom += pt.y + 2 * ZOOM_BASE;

	UpdateVehicleViewportHashDeferred(this, new_coord.left, new_coord.top);

	this->coord = new_coord;
}

/**
 * Update the position of the vehicle, and update the viewport.
 */
void Vehicle::UpdatePositionAndViewport()
{
	this->UpdatePosition();
	this->UpdateViewport(true);
}

/**
 * Marks viewports dirty where the vehicle's image is.
 */
void Vehicle::MarkAllViewportsDirty() const
{
	::MarkAllViewportsDirty(this->coord.left, this->coord.top, this->coord.right, this->coord.bottom, VMDF_NOT_LANDSCAPE | (this->type != VehicleType::Effect ? VMDF_NONE : VMDF_NOT_MAP_MODE));
}

VehicleOrderID Vehicle::GetFirstWaitingLocation(bool require_wait_timetabled) const
{
	for (int i = 0; i < this->GetNumOrders(); ++i) {
		const Order* order = this->GetOrder(i);

		if (order->IsWaitTimetabled() && !order->IsType(OT_IMPLICIT) && !order->IsType(OT_CONDITIONAL)) {
			return i;
		}
		if (order->IsType(OT_GOTO_STATION)) {
			return (order->IsWaitTimetabled() || !require_wait_timetabled) ? i : INVALID_VEH_ORDER_ID;
		}
	}
	return INVALID_VEH_ORDER_ID;
}

/**
 * Get position information of a vehicle when moving one pixel in the direction it is facing
 * @param v Vehicle to move
 * @return Position information after the move
 */
GetNewVehiclePosResult GetNewVehiclePos(const Vehicle *v)
{
	static constexpr DirectionIndexArray<Coord2D<int8_t>> delta_coord{{{
		{-1, -1}, // N
		{-1, 0}, // NE
		{-1, 1}, // E
		{0, 1}, // SE
		{1, 1}, // S
		{1, 0}, // SW
		{1, -1}, // W
		{0, -1}, // NW
	}}};

	const Coord2D<int8_t> &coord = delta_coord[v->GetMovingDirection()];
	int x = v->x_pos + coord.x;
	int y = v->y_pos + coord.y;

	GetNewVehiclePosResult gp;
	gp.x = x;
	gp.y = y;
	gp.old_tile = v->tile;
	gp.new_tile = TileVirtXY(x, y);
	return gp;
}

static const Direction _new_direction_table[] = {
	Direction::N,  Direction::NW, Direction::W,
	Direction::NE, Direction::SE, Direction::SW,
	Direction::E,  Direction::SE, Direction::S
};

Direction GetDirectionTowards(const Vehicle *v, int x, int y)
{
	int i = 0;

	if (y >= v->y_pos) {
		if (y != v->y_pos) i += 3;
		i += 3;
	}

	if (x >= v->x_pos) {
		if (x != v->x_pos) i++;
		i++;
	}

	Direction dir = v->GetMovingDirection();

	DirDiff dirdiff = DirDifference(_new_direction_table[i], dir);
	if (dirdiff == DirDiff::Same) return dir;
	return ChangeDir(dir, LimitDirDiff(dirdiff));
}

/**
 * Call the tile callback function for a vehicle entering a tile
 * @param v    Vehicle entering the tile
 * @param tile Tile entered
 * @param x    X position
 * @param y    Y position
 * @return Some meta-data over the to be entered tile.
 * @see VehicleEnterTileStates to see what the bits in the return value mean.
 */
VehicleEnterTileStates VehicleEnterTile(Vehicle *v, TileIndex tile, int x, int y)
{
	/* Most tile types have no reaction to a vehicle entering them. */
	VehicleEnterTileProc *proc = _tile_type_procs[GetTileType(tile)]->vehicle_enter_tile_proc;
	if (proc == nullptr) return {};
	return proc(v, tile, x, y);
}

/**
 * Find first unused unit number.
 * This does not mark the unit number as used.
 * @returns First unused unit number.
 */
UnitID FreeUnitIDGenerator::NextID() const
{
	for (auto it = std::begin(this->used_bitmap); it != std::end(this->used_bitmap); ++it) {
		BitmapStorage available = ~(*it);
		if (available == 0) continue;
		return static_cast<UnitID>(std::distance(std::begin(this->used_bitmap), it) * BITMAP_SIZE + FindFirstBit(available) + 1);
	}
	return static_cast<UnitID>(this->used_bitmap.size() * BITMAP_SIZE + 1);
}

/**
 * Use a unit number. If the unit number is not valid it is ignored.
 * @param index Unit number to use.
 * @returns Unit number used.
 */
UnitID FreeUnitIDGenerator::UseID(UnitID index)
{
	if (index == 0 || index == UINT16_MAX) return index;

	index--;

	size_t slot = index / BITMAP_SIZE;
	if (slot >= this->used_bitmap.size()) this->used_bitmap.resize(slot + 1);
	SetBit(this->used_bitmap[index / BITMAP_SIZE], index % BITMAP_SIZE);

	return index + 1;
}

/**
 * Release a unit number. If the unit number is not valid it is ignored.
 * @param index Unit number to release.
 */
void FreeUnitIDGenerator::ReleaseID(UnitID index)
{
	if (index == 0 || index == UINT16_MAX) return;

	index--;

	assert(index / BITMAP_SIZE < this->used_bitmap.size());
	ClrBit(this->used_bitmap[index / BITMAP_SIZE], index % BITMAP_SIZE);
}

/**
 * Get an unused unit number for a vehicle (if allowed).
 * @param type Type of vehicle
 * @return A unused unit number for the given type of vehicle if it is allowed to build one, else \c UINT16_MAX.
 */
UnitID GetFreeUnitNumber(VehicleType type, Owner owner)
{
	/* Check whether it is allowed to build another vehicle. */
	uint max_veh;
	switch (type) {
		case VehicleType::Train:    max_veh = _settings_game.vehicle.max_trains;   break;
		case VehicleType::Road:     max_veh = _settings_game.vehicle.max_roadveh;  break;
		case VehicleType::Ship:     max_veh = _settings_game.vehicle.max_ships;    break;
		case VehicleType::Aircraft: max_veh = _settings_game.vehicle.max_aircraft; break;
		default: NOT_REACHED();
	}

	owner = owner == INVALID_OWNER ? _current_company : owner;

	const Company *c = Company::Get(owner);
	if (c->group_all[type].num_vehicle >= max_veh) return UINT16_MAX; // Currently already at the limit, no room to make a new one.

	return c->freeunits[type].NextID();
}


/**
 * Check whether we can build infrastructure for the given
 * vehicle type. This to disable building stations etc. when
 * you are not allowed/able to have the vehicle type yet.
 * @param type the vehicle type to check this for
 * @param subtype The vehicle's sub to to check this for.
 * @return true if there is any reason why you may build
 *         the infrastructure for the given vehicle type
 */
bool CanBuildVehicleInfrastructure(VehicleType type, RoadTramType subtype)
{
	assert(IsCompanyBuildableVehicleType(type));

	if (!Company::IsValidID(_local_company)) return false;

	UnitID max;
	switch (type) {
		case VehicleType::Train:
			if (!HasAnyRailTypesAvail(_local_company)) return false;
			max = _settings_game.vehicle.max_trains;
			break;
		case VehicleType::Road:
			if (!HasAnyRoadTypesAvail(_local_company, subtype)) return false;
			max = _settings_game.vehicle.max_roadveh;
			break;
		case VehicleType::Ship:     max = _settings_game.vehicle.max_ships; break;
		case VehicleType::Aircraft: max = _settings_game.vehicle.max_aircraft; break;
		default: NOT_REACHED();
	}

	/* We can build vehicle infrastructure when we may build the vehicle type */
	if (max > 0) {
		/* Can we actually build the vehicle type? */
		for (const Engine *e : Engine::IterateType(type)) {
			if (type == VehicleType::Road && GetRoadTramType(e->VehInfo<RoadVehicleInfo>().roadtype) != subtype) continue;
			if (e->company_avail.Test(_local_company)) return true;
		}
		return false;
	}

	/* We should be able to build infrastructure when we have the actual vehicle type */
	for (const Vehicle *v : Vehicle::IterateType(type)) {
		if (type == VehicleType::Road && GetRoadTramType(RoadVehicle::From(v)->roadtype) != subtype) continue;
		if (v->owner == _local_company) return true;
	}

	return false;
}


/**
 * Determines the #LiveryScheme for a vehicle.
 * @param engine_type Engine of the vehicle.
 * @param parent_engine_type Engine of the front vehicle, #EngineID::Invalid() if vehicle is at front itself.
 * @param v the vehicle, \c nullptr if in purchase list etc.
 * @return livery scheme to use.
 */
LiveryScheme GetEngineLiveryScheme(EngineID engine_type, EngineID parent_engine_type, const Vehicle *v)
{
	CargoType cargo_type = v == nullptr ? INVALID_CARGO : v->cargo_type;
	const Engine *e = Engine::Get(engine_type);
	switch (e->type) {
		default: NOT_REACHED();
		case VehicleType::Train:
			if (v != nullptr && parent_engine_type != EngineID::Invalid() && (UsesWagonOverride(v) || (v->IsArticulatedPart() && e->VehInfo<RailVehicleInfo>().railveh_type != RailVehicleType::Wagon))) {
				/* Wagonoverrides use the colour scheme of the front engine.
				 * Articulated parts use the colour scheme of the first part. (Not supported for articulated wagons) */
				engine_type = parent_engine_type;
				e = Engine::Get(engine_type);
				/* Note: Luckily cargo_type is not needed for engines */
			}

			if (!IsValidCargoType(cargo_type)) cargo_type = e->GetDefaultCargoType();
			if (!IsValidCargoType(cargo_type)) cargo_type = GetCargoTypeByLabel(CT_GOODS); // The vehicle does not carry anything, let's pick some freight cargo
			assert(IsValidCargoType(cargo_type));
			if (e->VehInfo<RailVehicleInfo>().railveh_type == RailVehicleType::Wagon) {
				if (!CargoSpec::Get(cargo_type)->is_freight) {
					if (parent_engine_type == EngineID::Invalid()) {
						return LiveryScheme::PassengerWagonSteam;
					} else {
						bool is_mu = EngInfo(parent_engine_type)->misc_flags.Test(EngineMiscFlag::RailIsMU);
						switch (RailVehInfo(parent_engine_type)->engclass) {
							default: NOT_REACHED();
							case EngineClass::Steam: return LiveryScheme::PassengerWagonSteam;
							case EngineClass::Diesel: return is_mu ? LiveryScheme::DMU : LiveryScheme::PassengerWagonDiesel;
							case EngineClass::Electric: return is_mu ? LiveryScheme::EMU : LiveryScheme::PassengerWagonElectric;
							case EngineClass::Monorail: return LiveryScheme::PassengerWagonMonorail;
							case EngineClass::Maglev: return LiveryScheme::PassengerWagonMaglev;
						}
					}
				} else {
					return LiveryScheme::FreightWagon;
				}
			} else {
				bool is_mu = e->info.misc_flags.Test(EngineMiscFlag::RailIsMU);

				switch (e->VehInfo<RailVehicleInfo>().engclass) {
					default: NOT_REACHED();
					case EngineClass::Steam: return LiveryScheme::Steam;
					case EngineClass::Diesel: return is_mu ? LiveryScheme::DMU : LiveryScheme::Diesel;
					case EngineClass::Electric: return is_mu ? LiveryScheme::EMU : LiveryScheme::Electric;
					case EngineClass::Monorail: return LiveryScheme::Monorail;
					case EngineClass::Maglev: return LiveryScheme::Maglev;
				}
			}

		case VehicleType::Road:
			/* Always use the livery of the front */
			if (v != nullptr && parent_engine_type != EngineID::Invalid()) {
				engine_type = parent_engine_type;
				e = Engine::Get(engine_type);
				cargo_type = v->Primary()->cargo_type;
			}
			if (!IsValidCargoType(cargo_type)) cargo_type = e->GetDefaultCargoType();
			if (!IsValidCargoType(cargo_type)) cargo_type = GetCargoTypeByLabel(CT_GOODS); // The vehicle does not carry anything, let's pick some freight cargo
			assert(IsValidCargoType(cargo_type));

			/* Important: Use Tram Flag of front part. Luckily engine_type refers to the front part here. */
			if (e->info.misc_flags.Test(EngineMiscFlag::RoadIsTram)) {
				/* Tram */
				return IsCargoInClass(cargo_type, CargoClass::Passengers) ? LiveryScheme::PassengerTram : LiveryScheme::FreightTram;
			} else {
				/* Bus or truck */
				return IsCargoInClass(cargo_type, CargoClass::Passengers) ? LiveryScheme::Bus : LiveryScheme::Truck;
			}

		case VehicleType::Ship:
			if (!IsValidCargoType(cargo_type)) cargo_type = e->GetDefaultCargoType();
			if (!IsValidCargoType(cargo_type)) cargo_type = GetCargoTypeByLabel(CT_GOODS); // The vehicle does not carry anything, let's pick some freight cargo
			assert(IsValidCargoType(cargo_type));
			return IsCargoInClass(cargo_type, CargoClass::Passengers) ? LiveryScheme::PassengerShip : LiveryScheme::FreightShip;

		case VehicleType::Aircraft:
			switch (e->VehInfo<AircraftVehicleInfo>().subtype) {
				case AIR_HELI: return LiveryScheme::Helicopter;
				case AIR_CTOL: return LiveryScheme::SmallPlane;
				case AIR_CTOL | AIR_FAST: return LiveryScheme::LargePlane;
				default: NOT_REACHED();
			}
	}
}

/**
 * Determines the livery for a vehicle.
 * @param engine_type EngineID of the vehicle
 * @param company Owner of the vehicle
 * @param parent_engine_type EngineID of the front vehicle. VehicleID::Invalid() if vehicle is at front itself.
 * @param v the vehicle. nullptr if in purchase list etc.
 * @param livery_setting The livery settings to use for acquiring the livery information.
 * @param ignore_group Ignore group overrides.
 * @return livery to use
 */
const Livery *GetEngineLivery(EngineID engine_type, CompanyID company, EngineID parent_engine_type, const Vehicle *v, uint8_t livery_setting, bool ignore_group)
{
	const Company *c = Company::Get(company);
	LiveryScheme scheme = LiveryScheme::Default;

	if (livery_setting == LIT_ALL || (livery_setting == LIT_COMPANY && company == _local_company)) {
		if (v != nullptr && !ignore_group) {
			const Group *g = Group::GetIfValid(v->Primary()->group_id);
			if (g != nullptr) {
				/* Traverse parents until we find a livery or reach the top */
				while (!g->livery.in_use.Any({Livery::Flag::Primary, Livery::Flag::Secondary}) && g->parent != GroupID::Invalid()) {
					g = Group::Get(g->parent);
				}
				if (g->livery.in_use.Any({Livery::Flag::Primary, Livery::Flag::Secondary})) return &g->livery;
			}
		}

		/* The default livery is always available for use, but its in_use flag determines
		 * whether any _other_ liveries are in use. */
		if (c->livery[LiveryScheme::Default].in_use.Any({Livery::Flag::Primary, Livery::Flag::Secondary})) {
			/* Determine the livery scheme to use */
			scheme = GetEngineLiveryScheme(engine_type, parent_engine_type, v);
		}
	}

	return &c->livery[scheme];
}


static PaletteID GetEngineColourMap(EngineID engine_type, CompanyID company, EngineID parent_engine_type, const Vehicle *v, bool ignore_group = false)
{
	PaletteID map = (v != nullptr && !ignore_group) ? v->colourmap : PAL_NONE;

	/* Return cached value if any */
	if (map != PAL_NONE) return map;

	const Engine *e = Engine::Get(engine_type);

	/* Check if we should use the colour map callback */
	if (e->info.callback_mask.Test(VehicleCallbackMask::ColourRemap)) {
		uint16_t callback = GetVehicleCallback(CBID_VEHICLE_COLOUR_MAPPING, 0, 0, engine_type, v);
		/* Failure means "use the default two-colour" */
		if (callback != CALLBACK_FAILED) {
			static_assert(PAL_NONE == 0); // Returning 0x4000 (resp. 0xC000) coincidences with default value (PAL_NONE)
			map = GB(callback, 0, 14);
			/* If bit 14 is set, then the company colours are applied to the
			 * map else it's returned as-is. */
			if (!HasBit(callback, 14)) {
				/* Update cache */
				if (v != nullptr) const_cast<Vehicle *>(v)->colourmap = map;
				return map;
			}
		}
	}

	bool twocc = e->info.misc_flags.Test(EngineMiscFlag::Uses2CC);

	if (map == PAL_NONE) map = twocc ? (PaletteID)SPR_2CCMAP_BASE : (PaletteID)PALETTE_RECOLOUR_START;

	/* Spectator has news shown too, but has invalid company ID - as well as dedicated server */
	if (!Company::IsValidID(company)) return map;

	const Livery *livery = GetEngineLivery(engine_type, company, parent_engine_type, v, _settings_client.gui.liveries, ignore_group);

	map += livery->GetRecolourOffset(twocc);

	/* Update cache */
	if (v != nullptr && !ignore_group) const_cast<Vehicle *>(v)->colourmap = map;
	return map;
}

/**
 * Get the colour map for an engine. This used for unbuilt engines in the user interface.
 * @param engine_type ID of engine
 * @param company ID of company
 * @return A ready-to-use palette modifier
 */
PaletteID GetEnginePalette(EngineID engine_type, CompanyID company)
{
	return GetEngineColourMap(engine_type, company, EngineID::Invalid(), nullptr);
}

/**
 * Get the colour map for a vehicle.
 * @param v Vehicle to get colour map for
 * @return A ready-to-use palette modifier
 */
PaletteID GetVehiclePalette(const Vehicle *v)
{
	if (v->IsGroundVehicle()) {
		return GetEngineColourMap(v->engine_type, v->owner, v->GetGroundVehicleCache()->first_engine, v);
	}

	return GetEngineColourMap(v->engine_type, v->owner, EngineID::Invalid(), v);
}

/**
 * Get the uncached colour map for a train, ignoring the vehicle's group.
 * @param v Vehicle to get colour map for
 * @return A ready-to-use palette modifier
 */
PaletteID GetUncachedTrainPaletteIgnoringGroup(const Train *v)
{
	return GetEngineColourMap(v->engine_type, v->owner, v->GetGroundVehicleCache()->first_engine, v, true);
}

/**
 * Delete all implicit orders which were not reached.
 */
void Vehicle::DeleteUnreachedImplicitOrders()
{
	if (this->IsGroundVehicle()) {
		GroundVehicleFlags &gv_flags = this->GetGroundVehicleFlags();
		if (gv_flags.Test(GroundVehicleFlag::SuppressImplicitOrders)) {
			/* Do not delete orders, only skip them */
			gv_flags.Reset(GroundVehicleFlag::SuppressImplicitOrders);
			this->cur_implicit_order_index = this->cur_real_order_index;
			if (this->cur_timetable_order_index != this->cur_real_order_index) {
				Order *real_timetable_order = this->cur_timetable_order_index != INVALID_VEH_ORDER_ID ? this->GetOrder(this->cur_timetable_order_index) : nullptr;
				if (real_timetable_order == nullptr || !real_timetable_order->IsType(OT_CONDITIONAL)) {
					/* Timetable order ID was not the real order or a conditional order, to avoid updating the wrong timetable, just clear the timetable index */
					this->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
				}
			}
			InvalidateVehicleOrder(this, 0);
			return;
		}
	}

	const Order *order = this->GetOrder(this->cur_implicit_order_index);
	while (order != nullptr) {
		if (this->cur_implicit_order_index == this->cur_real_order_index) break;

		if (order->IsType(OT_IMPLICIT)) {
			DeleteOrder(this, this->cur_implicit_order_index);
			/* DeleteOrder does various magic with order_indices, so resync 'order' with 'cur_implicit_order_index' */
		} else {
			/* Skip non-implicit orders, e.g. service-orders */
			this->cur_implicit_order_index++;
		}

		/* Wrap around */
		if (this->cur_implicit_order_index >= this->orders->GetNumOrders()) this->cur_implicit_order_index = 0;

		order = this->GetOrder(this->cur_implicit_order_index);
	}
}

/**
 * Increase capacity for all link stats associated with vehicles in the given consist.
 * @param st Station to get the link stats from.
 * @param front First vehicle in the consist.
 * @param next_station_id Station the consist will be travelling to next.
 */
static void VehicleIncreaseStats(const Vehicle *front)
{
	/* The primary may sit mid-chain or at the physical tail (decoupled parts
	 * driving away reversed), so start at the physical head to cover the
	 * whole consist. */
	for (const Vehicle *v = front->First(); v != nullptr; v = v->Next()) {
		StationID last_loading_station = front->vehicle_flags.Test(VehicleFlag::LastLoadStationSeparate) ? v->last_loading_station : front->last_loading_station;
		StateTicks loading_tick = front->vehicle_flags.Test(VehicleFlag::LastLoadStationSeparate) ? v->last_loading_tick : front->last_loading_tick;
		if (v->refit_cap > 0 &&
				last_loading_station != StationID::Invalid() &&
				last_loading_station != front->last_station_visited &&
				(front->current_order.GetCargoLoadType(v->cargo_type) != OrderLoadType::NoLoad ||
				front->current_order.GetCargoUnloadType(v->cargo_type) != OrderUnloadType::NoUnload)) {
			/* The cargo count can indeed be higher than the refit_cap if
			 * wagons have been auto-replaced and subsequently auto-
			 * refitted to a higher capacity. The cargo gets redistributed
			 * among the wagons in that case.
			 * As usage is not such an important figure anyway we just
			 * ignore the additional cargo then.*/
			EdgeUpdateModes restricted_modes{EdgeUpdateMode::Increase};
			if (v->type == VehicleType::Aircraft) restricted_modes.Set(EdgeUpdateMode::Aircraft);
			IncreaseStats(Station::Get(last_loading_station), v->cargo_type, front->last_station_visited, v->refit_cap,
				std::min<uint>(v->refit_cap, v->cargo.StoredCount()), (_state_ticks - loading_tick).AsTicksT<uint32_t>(), restricted_modes);
		}
	}
}

/**
 * Prepare everything to begin the loading when arriving at a station.
 * @pre IsTileType(this->tile, TileType::Station) || this->type == VehicleType::Ship.
 */
std::string Vehicle::GetActiveServiceNumber() const
{
	if (this->service_number_suppressed) return {};
	if (!this->fixed_service_number.empty()) return std::string(this->fixed_service_number.c_str());
	return this->GetActiveDispatchServiceNumber();
}

std::string Vehicle::GetActiveDispatchServiceNumber() const
{
	if (this->orders == nullptr) return {};
	const LastDispatchRecord *best = nullptr;
	uint schedule = 0;
	for (const auto &[index, record] : this->dispatch_records) {
		if (index >= this->orders->GetScheduledDispatchScheduleCount()) continue;
		if (best == nullptr || record.dispatched > best->dispatched) { best = &record; schedule = index; }
	}
	return best != nullptr && best->route_id != 0 ? std::string(this->orders->GetDispatchScheduleByIndex(schedule).GetSupplementaryName(DispatchSchedule::SupplementaryNameType::RouteID, best->route_id)) : std::string{};
}

std::string Vehicle::GetServiceNumberForDeparture(const Order *target, std::string_view dispatched_number) const
{
	if (this->service_number_suppressed && target != nullptr && target->GetDestination() == this->last_station_visited && (this->current_order.IsAnyLoadingType() || this->current_order.IsType(OT_WAIT_COUPLE))) return {};
	/* An explicit stop setting describes its outbound service, including a future stop. */
	if (target != nullptr && target->IsServiceNumberChangePoint()) {
		if (target->GetServiceNumberMode() == 1) return std::string(target->GetServiceNumber());
		if (target->GetServiceNumberMode() == 2) return std::string(dispatched_number);
	}
	std::string result = this->service_number_suppressed ? std::string{} : (!this->fixed_service_number.empty() ? std::string(this->fixed_service_number.c_str()) : std::string(dispatched_number));
	/* Follow the order segment leading to the target stop, collecting service
	 * numbers on the way. The segment may cross executed schedules: descend on
	 * an execute-schedule order, and when an executed list wraps, return to
	 * the main list at the runtime's resume position (see
	 * ReturnFromExecuteSchedule). Conditional orders stay a hard stop: which
	 * branch the vehicle takes is not predictable here. */
	if (this->orders != nullptr && target != nullptr) {
		const OrderList *home = this->IsExecutingSchedule() ? OrderList::GetIfValid(this->primary_order) : this->orders;
		const OrderList *walk_list = this->orders;
		const Order *o = this->GetOrder(this->cur_implicit_order_index);
		const Order *skip = o;
		const Order *home_resume = nullptr; ///< The execute order in the main list that started the detour.
		bool started_at_target = (o == target);
		int walk_steps = 0;
		for (uint i = 0; o != nullptr && i < 64; ++i) {
			++walk_steps;
			if (o == target && !started_at_target) return result;
			if (o == target && started_at_target && walk_steps > 1) {
				/* The walk started at the target itself: the number in effect
				 * there is the last one collected over a full leading cycle,
				 * not the vehicle's current fallback. */
				return result;
			}
			if (o->IsType(OT_CONDITIONAL)) break;
			if (o->IsExecuteScheduleOrder()) {
				const OrderList *next_list = OrderList::GetIfValid(o->GetDestination().ToOrderListID());
				if (next_list == nullptr || next_list == walk_list || next_list->GetNumOrders() == 0 || !next_list->IsPlayerCreated() || !next_list->IsVisibleToCompany(this->owner)) break;
				if (walk_list == home) home_resume = o;
				walk_list = next_list;
				o = walk_list->GetFirstOrder();
				continue;
			}
			if (o->IsServiceNumberChangePoint() && !(this->service_number_suppressed && o == skip)) {
				if (o->GetServiceNumberMode() == 1) result = o->GetServiceNumber();
				if (o->GetServiceNumberMode() == 2) result = dispatched_number;
			}
			const Order *next = walk_list->GetNext(o);
			if (home != nullptr && walk_list != home && next == walk_list->GetFirstOrder()) {
				/* Wrapped the executed list: return to the main list at the
				 * remembered resume position, whatever the nesting depth. */
				walk_list = home;
				next = home_resume != nullptr ? home->GetNext(home_resume) : home->GetOrderAt(this->primary_order_index);
				if (next == nullptr) break;
			}
			o = next;
		}
	}
	return result;
}

void Vehicle::ApplyStationServiceNumber(const Order &order)
{
	if (this->type != VehicleType::Train || !order.IsServiceNumberChangePoint() || order.GetServiceNumberMode() == 0) return;
	const std::string_view number = order.GetServiceNumberMode() == 1 ? order.GetServiceNumber() : std::string_view{};
	if (!this->service_number_suppressed && std::string_view(this->fixed_service_number) == number) return;
	this->fixed_service_number = number;
	this->service_number_suppressed = false;
	InvalidateWindowClassesData(WindowClass::ExternalEntrance);
	SetWindowDirty(WindowClass::VehicleView, this->index);
	InvalidateWindowClassesData(WindowClass::DepartureBoard);
}

void Vehicle::BeginLoading(bool timetable_arrival_booked)
{
	if (this->type == VehicleType::Train) {
#ifdef WITH_ASSERT
		[[maybe_unused]] TileIndex station_tile = Train::From(this)->GetStationLoadingVehicle()->tile;
		const Train *loading = Train::From(this)->GetStationLoadingVehicle();
		const Station *deck = loading->track == TRACK_BIT_WORMHOLE ? GetBridgePlatform(TileVirtXY(loading->x_pos, loading->y_pos)) : nullptr;
		const auto buried = _buried_tracks.find({GetUndergroundDisplayLevel(loading->z_pos), TileVirtXY(loading->x_pos, loading->y_pos)});
		const bool below = loading->vehstatus.Test(VehState::Hidden) && buried != _buried_tracks.end() && buried->second.facility == this->last_station_visited.base();
		assert_tile(below || IsTileType(station_tile, TileType::Station) || (deck != nullptr && deck->index == this->last_station_visited &&
				deck->train_station.Contains(TileVirtXY(loading->x_pos, loading->y_pos))), station_tile);
#endif
	} else {
		/* A vehicle on buried road stands on a memory-only stop, its map tile is clear ground. */
		const bool buried_stop = this->type == VehicleType::Road && GetRoadStationForVehicle(RoadVehicle::From(this)) != StationID::Invalid();
		assert_tile(IsTileType(this->tile, TileType::Station) || this->type == VehicleType::Ship || buried_stop, this->tile);
	}

	const bool resume_payment = this->type == VehicleType::Train && this->cargo_payment != nullptr;
	bool no_load_prepare = false;
	if (this->current_order.IsType(OT_GOTO_STATION) &&
			this->current_order.GetDestination() == this->last_station_visited) {
		this->DeleteUnreachedImplicitOrders();

		this->ApplyStationServiceNumber(this->current_order);

		/* Now both order indices point to the destination station, and we can start loading */
		this->current_order.MakeLoading(true);
		/* A split part keeping the same arrival has already booked its inbound
		 * leg and dispatch slot. Starting its loading is not another arrival. */
		if (resume_payment) {
			/* This arrival already owns a cargo transaction and its elapsed time. */
		} else if (!timetable_arrival_booked) {
			UpdateVehicleTimetable(this, true);
		} else {
			this->current_order_time = 0;
			this->current_loading_time = 0;
		}

		/* Furthermore add the Non Stop flag to mark that this station
		 * is the actual destination of the vehicle, which is (for example)
		 * necessary to be known for HandleTrainLoading to determine
		 * whether the train is lost or not; not marking a train lost
		 * that arrives at random stations is bad. */
		this->current_order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
	} else if (this->current_order.IsType(OT_LOADING_ADVANCE)) {
		this->current_order.MakeLoading(true);
		this->current_order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
		no_load_prepare = true;
	} else {
		/* We weren't scheduled to stop here. Insert an implicit order
		 * to show that we are stopping here.
		 * While only groundvehicles have implicit orders, e.g. aircraft might still enter
		 * the 'wrong' terminal when skipping orders etc. */
		Order *in_list = this->GetOrder(this->cur_implicit_order_index);
		if (this->IsGroundVehicle() &&
				(in_list == nullptr || !in_list->IsType(OT_IMPLICIT) ||
				in_list->GetDestination() != this->last_station_visited)) {
			bool suppress_implicit_orders = this->GetGroundVehicleFlags().Test(GroundVehicleFlag::SuppressImplicitOrders);
			/* Do not create consecutive duplicates of implicit orders */
			const Order *prev_order = this->cur_implicit_order_index > 0 ? this->GetOrder(this->cur_implicit_order_index - 1) : (this->GetNumOrders() > 1 ? this->GetLastOrder() : nullptr);
			if (prev_order == nullptr ||
					(!prev_order->IsType(OT_IMPLICIT) && !prev_order->IsType(OT_GOTO_STATION)) ||
					prev_order->GetDestination() != this->last_station_visited) {

				/* Prefer deleting implicit orders instead of inserting new ones,
				 * so test whether the right order follows later. In case of only
				 * implicit orders treat the last order in the list like an
				 * explicit one, except if the overall number of orders surpasses
				 * IMPLICIT_ORDER_ONLY_CAP. */
				int target_index = this->cur_implicit_order_index;
				bool found = false;
				while (target_index != this->cur_real_order_index || this->GetNumManualOrders() == 0) {
					const Order *order = this->GetOrder(target_index);
					if (order == nullptr) break; // No orders.
					if (order->IsType(OT_IMPLICIT) && order->GetDestination() == this->last_station_visited) {
						found = true;
						break;
					}
					target_index++;
					if (target_index >= this->orders->GetNumOrders()) {
						if (this->GetNumManualOrders() == 0 &&
								this->GetNumOrders() < IMPLICIT_ORDER_ONLY_CAP) {
							break;
						}
						target_index = 0;
					}
					if (target_index == this->cur_implicit_order_index) break; // Avoid infinite loop.
				}

				if (found) {
					if (suppress_implicit_orders) {
						/* Skip to the found order */
						this->cur_implicit_order_index = target_index;
						InvalidateVehicleOrder(this, 0);
					} else {
						/* Delete all implicit orders up to the station we just reached */
						const Order *order = this->GetOrder(this->cur_implicit_order_index);
						while (!order->IsType(OT_IMPLICIT) || order->GetDestination() != this->last_station_visited) {
							if (order->IsType(OT_IMPLICIT)) {
								DeleteOrder(this, this->cur_implicit_order_index);
								/* DeleteOrder does various magic with order_indices, so resync 'order' with 'cur_implicit_order_index' */
							} else {
								/* Skip non-implicit orders, e.g. service-orders */
								this->cur_implicit_order_index++;
							}

							/* Wrap around */
							if (this->cur_implicit_order_index >= this->orders->GetNumOrders()) this->cur_implicit_order_index = 0;

							order = this->GetOrder(this->cur_implicit_order_index);

							assert(order != nullptr);
						}
					}
				} else if (!suppress_implicit_orders &&
						((this->orders == nullptr ? OrderList::CanAllocateItem() : this->orders->GetNumOrders() < MAX_VEH_ORDER_ID))) {
					/* Insert new implicit order */
					Order implicit_order;
					implicit_order.MakeImplicit(this->last_station_visited);
					InsertOrder(this, std::move(implicit_order), this->cur_implicit_order_index);
					if (this->cur_implicit_order_index > 0) --this->cur_implicit_order_index;

					/* InsertOrder disabled creation of implicit orders for all vehicles with the same implicit order.
					 * Reenable it for this vehicle */
					this->GetGroundVehicleFlags().Reset(GroundVehicleFlag::SuppressImplicitOrders);
				}
			}
		}
		this->current_order.MakeLoading(false);
	}

	if (resume_payment) {
		/* A split can expose a carrier whose station transaction survived the
		 * order change. Keep the staged cargo and the accumulated payment. */
		auto &queue = Station::Get(this->last_station_visited)->loading_vehicles;
		if (std::find(queue.begin(), queue.end(), this) == queue.end()) {
			this->RemoveFromLoadingQueues();
			queue.push_back(this);
		}
		this->cargo_payment->current_station = this->last_station_visited;
	} else if (!no_load_prepare) {
		VehicleIncreaseStats(this);

		PrepareUnload(this);
		/* Tickets for this platform are sold when its waiting list changes, not
		 * when a vehicle arrives. Buses still price their own arrival while loading. */
	}

	DirtyVehicleListWindowForVehicle(this);
	SetWindowWidgetDirty(WindowClass::VehicleView, this->index, WID_VV_START_STOP);
	SetWindowDirty(WindowClass::VehicleDetails, this->index);
	SetWindowDirty(WindowClass::StationView, this->last_station_visited);

	Station::Get(this->last_station_visited)->MarkTilesDirty(true);
	this->cur_speed = 0;
	this->MarkDirty();
}

/**
 * Return all reserved cargo packets to the station and reset all packets
 * staged for transfer.
 * @param next ID of the next station the cargo wants to go to.
 * @param st the station where the reserved packets should go.
 */
void Vehicle::CancelReservation(StationID next, Station *st)
{
	/* Start at the physical head: the primary may sit mid-chain or at the
	 * physical tail of a decoupled part. */
	for (Vehicle *v = this->First(); v != nullptr; v = v->next) {
		VehicleCargoList &cargo = v->cargo;
		if (cargo.ActionCount(VehicleCargoList::MoveToAction::Load) > 0) {
			Debug(misc, 1, "cancelling cargo reservation");
			cargo.Return(UINT_MAX, &st->goods[v->cargo_type].CreateData().cargo, next, v->tile);
		}
		cargo.KeepAll();
	}
}

CargoTypes Vehicle::GetLastLoadingStationValidCargoMask() const
{
	if (!this->vehicle_flags.Test(VehicleFlag::LastLoadStationSeparate)) {
		return (this->last_loading_station != StationID::Invalid()) ? ALL_CARGOTYPES : CargoTypes{};
	} else {
		CargoTypes cargo_mask{};
		/* The primary may sit mid-chain or at the physical tail, so start at
		 * the physical head to cover the whole consist. */
		for (const Vehicle *u = this->First(); u != nullptr; u = u->Next()) {
			if (u->cargo_type < NUM_CARGO && u->last_loading_station != StationID::Invalid()) {
				cargo_mask.Set(u->cargo_type);
			}
		}
		return cargo_mask;
	}
}

/**
 * Remove this vehicle from the loading queue it is registered in.
 *
 * PrepareUnload() registers the vehicle in the station named by its
 * last_station_visited, but that field is not stable for the lifetime of the
 * entry: Train::GetOrderStationLocation() clears it when the next order is for
 * the same station, and a couple, a decouple or a depot rearrangement can move
 * it elsewhere or replace the vehicle as the consist's primary. Removing only
 * the station which last_station_visited names at removal time therefore leaves
 * the entry behind. Such an entry outlives the vehicle, and because the pool
 * reuses the slot, the station then processes whatever vehicle is built there
 * next - which is not loading anywhere and still has the zero
 * load_unload_ticks of a constructed vehicle (see LoadUnloadStation).
 *
 * The station named by last_station_visited is tried first because that is
 * where the entry is in the ordinary case, so the scan only runs when an entry
 * has actually been stranded.
 */
void Vehicle::RemoveFromLoadingQueues()
{
	if (Station::IsValidID(this->last_station_visited) &&
			Station::Get(this->last_station_visited)->RemoveLoadingVehicle(this)) {
		return;
	}

	for (Station *st : Station::Iterate()) {
		st->RemoveLoadingVehicle(this);
	}
}

/**
 * Perform all actions when leaving a station.
 * @pre this->current_order.IsType(OT_LOADING)
 */
void Vehicle::LeaveStation()
{
	if (this->type == VehicleType::Train || this->type == VehicleType::Aircraft || this->type == VehicleType::Ship) {
		ReleaseMissedPassengerTickets(*this, this->last_station_visited);
	}
	if (this->type == VehicleType::Road && RoadVehicle::From(this)->IsBus() &&
			_settings_game.linkgraph.passenger_ticketing && this->cur_real_order_index < this->GetNumOrders()) {
		Order *call = this->GetOrder(this->cur_real_order_index);
		const auto pax = GetCargoTypeByLabel(CT_PASSENGERS);
		if (pax != INVALID_CARGO && call->IsType(OT_GOTO_STATION) && call->GetDestination().ToStationID() == this->last_station_visited &&
				call->GetCargoLoadType(pax) != OrderLoadType::NoLoad) call->RecordBusDeparture(_scaled_tick_counter);
	}
	assert(this->current_order.IsAnyLoadingType());

	delete this->cargo_payment;
	dbg_assert(this->cargo_payment == nullptr); // cleared by ~CargoPayment

	this->vehicle_flags.Reset(VehicleFlag::ConditionalOrderWait);
	this->vehicle_flags.Reset(VehicleFlag::StopLoading);

	TileIndex station_tile = INVALID_TILE;

	if (this->type == VehicleType::Train) {
		station_tile = Train::From(this)->GetStationLoadingVehicle()->tile;
		/* Start at the physical head: the primary may sit mid-chain or at the
		 * physical tail of a decoupled part. */
		for (Train *v = Train::From(this)->First(); v != nullptr; v = v->Next()) {
			v->flags.Reset({VehicleRailFlag::BeyondPlatformEnd, VehicleRailFlag::NotYetInPlatform});
			v->vehicle_flags.Reset(VehicleFlag::CargoUnloading);
		}
	}

	/* Only update the timetable if the vehicle was supposed to stop here. */
	if (this->current_order.GetNonStopType() != ONSF_STOP_EVERYWHERE) UpdateVehicleTimetable(this, false);

	CargoTypes cargoes_can_load_unload = this->current_order.FilterLoadUnloadTypeCargoMask([&](const Order *o, CargoType cargo) {
		return (o->GetCargoLoadType(cargo) != OrderLoadType::NoLoad) || (o->GetCargoUnloadType(cargo) != OrderUnloadType::NoUnload);
	});
	CargoTypes has_cargo_mask = this->GetLastLoadingStationValidCargoMask();
	CargoTypes cargoes_can_leave_with_cargo = FilterCargoMask([&](CargoType cargo) {
		return this->current_order.CanLeaveWithCargo(has_cargo_mask.Test(cargo), cargo);
	}, cargoes_can_load_unload);

	if (cargoes_can_load_unload.Any()) {
		if (cargoes_can_leave_with_cargo.Any()) {
			/* Refresh next hop stats to make sure we've done that at least once
			 * during the stop and that refit_cap == cargo_cap for each vehicle in
			 * the consist. */
			this->ResetRefitCaps();
			LinkRefresher::Run(this, true, false, cargoes_can_leave_with_cargo);
		}

		if (cargoes_can_leave_with_cargo == ALL_CARGOTYPES) {
			/* can leave with all cargoes */

			/* if the vehicle could load here or could stop with cargo loaded set the last loading station */
			this->last_loading_station = this->last_station_visited;
			this->last_loading_tick = _state_ticks;
			this->vehicle_flags.Reset(VehicleFlag::LastLoadStationSeparate);
		} else if (cargoes_can_leave_with_cargo.None()) {
			/* can leave with no cargoes */

			/* if the vehicle couldn't load and had to unload or transfer everything
			 * set the last loading station to invalid as it will leave empty. */
			this->last_loading_station = StationID::Invalid();
			this->vehicle_flags.Reset(VehicleFlag::LastLoadStationSeparate);
		} else {
			/* mix of cargoes loadable or could not leave with all cargoes */

			/* NB: this is saved here as we overwrite it on the first iteration of the loop below */
			StationID head_last_loading_station = this->last_loading_station;
			StateTicks head_last_loading_tick = this->last_loading_tick;
			/* Start at the physical head: the primary may sit mid-chain or at
			 * the physical tail of a decoupled part. */
			for (Vehicle *u = this->First(); u != nullptr; u = u->Next()) {
				StationID last_loading_station = this->vehicle_flags.Test(VehicleFlag::LastLoadStationSeparate) ? u->last_loading_station : head_last_loading_station;
				StateTicks last_loading_tick = this->vehicle_flags.Test(VehicleFlag::LastLoadStationSeparate) ? u->last_loading_tick : head_last_loading_tick;
				if (u->cargo_type < NUM_CARGO && cargoes_can_load_unload.Test(u->cargo_type)) {
					if (cargoes_can_leave_with_cargo.Test(u->cargo_type)) {
						u->last_loading_station = this->last_station_visited;
						u->last_loading_tick = _state_ticks;
					} else {
						u->last_loading_station = StationID::Invalid();
					}
				} else {
					u->last_loading_station = last_loading_station;
					u->last_loading_tick = last_loading_tick;
				}
			}
			this->vehicle_flags.Set(VehicleFlag::LastLoadStationSeparate);
		}
	}

	this->current_order.MakeLeaveStation();
	Station *st = Station::Get(this->last_station_visited);
	this->CancelReservation(StationID::Invalid(), st);
	this->RemoveFromLoadingQueues();

	HideFillingPercent(&this->fill_percent_te_id);
	trip_occupancy = CalcPercentVehicleFilled(this, nullptr);

	if (this->type == VehicleType::Train && !this->vehstatus.Test(VehState::Crashed)) {
		/* Trigger station animation (trains only) */
		if (IsRailStationTile(station_tile)) {
			TriggerStationRandomisation(st, station_tile, StationRandomTrigger::VehicleDeparts);
			TriggerStationAnimation(st, station_tile, StationAnimationTrigger::VehicleDeparts);
		}

		Train *t = Train::From(this);
		t->flags.Set(VehicleRailFlag::LeavingStation);
		if (t->lookahead != nullptr) t->lookahead->zpos_refresh_remaining = 0;
	}
	if (this->type == VehicleType::Road && !this->vehstatus.Test(VehState::Crashed)) {
		/* Trigger road stop animation */
		if (IsStationRoadStopTile(this->tile)) {
			TriggerRoadStopRandomisation(st, this->tile, StationRandomTrigger::VehicleDeparts);
			TriggerRoadStopAnimation(st, this->tile, StationAnimationTrigger::VehicleDeparts);
		}
	}

	if (this->cur_real_order_index < this->GetNumOrders()) {
		Order *real_current_order = this->GetOrder(this->cur_real_order_index);
		if (real_current_order->IsType(OT_GOTO_STATION) && real_current_order->GetDestination() == this->last_station_visited) {
			uint current_occupancy = CalcPercentVehicleFilled(this, nullptr);
			uint old_occupancy = real_current_order->GetOccupancy();
			uint new_occupancy;
			if (old_occupancy == 0) {
				new_occupancy = current_occupancy;
			} else {
				Company *owner = Company::GetIfValid(this->owner);
				uint8_t occupancy_smoothness = owner ? owner->settings.order_occupancy_smoothness : 0;
				// Exponential weighted moving average using occupancy_smoothness
				new_occupancy = (old_occupancy - 1) * occupancy_smoothness;
				new_occupancy += current_occupancy * (100 - occupancy_smoothness);
				new_occupancy += 50; // round to nearest integer percent, rather than just floor
				new_occupancy /= 100;
			}
			if (new_occupancy + 1 != old_occupancy) {
				this->order_occupancy_average = 0;
				real_current_order->SetOccupancy(static_cast<uint8_t>(new_occupancy + 1));
				for (const Vehicle *v = this->FirstShared(); v != nullptr; v = v->NextShared()) {
					SetWindowDirty(WindowClass::VehicleOrders, v->index);
				}
			}
		}
	}

	this->MarkDirty();
}
/**
 * Perform all actions when switching to advancing within a station for loading/unloading
 * @pre this->current_order.IsType(OT_LOADING)
 * @pre this->type == VehicleType::Train
 */
void Vehicle::AdvanceLoadingInStation()
{
	assert(this->current_order.IsType(OT_LOADING));
	dbg_assert(this->type == VehicleType::Train);

	Train::From(this)->flags.Reset(VehicleRailFlag::AdvanceInPlatform);

	for (Train *v = Train::From(this); v != nullptr; v = v->Next()) {
		if (v->flags.Test(VehicleRailFlag::NotYetInPlatform)) {
			v->flags.Reset(VehicleRailFlag::NotYetInPlatform);
		} else {
			v->flags.Set(VehicleRailFlag::BeyondPlatformEnd);
		}
	}

	HideFillingPercent(&this->fill_percent_te_id);
	this->current_order.MakeLoadingAdvance(this->last_station_visited);
	this->current_order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
	if (Train::From(this)->lookahead != nullptr) Train::From(this)->lookahead->zpos_refresh_remaining = 0;
	this->MarkDirty();
}

void Vehicle::RecalculateOrderOccupancyAverage()
{
	uint num_valid = 0;
	uint total = 0;
	uint order_count = this->GetNumOrders();
	for (uint i = 0; i < order_count; i++) {
		const Order *order = this->GetOrder(i);
		uint occupancy = order->GetOccupancy();
		if (occupancy > 0 && order->UseOccupancyValueForAverage()) {
			num_valid++;
			total += (occupancy - 1);
		}
	}
	if (num_valid > 0) {
		this->order_occupancy_average = 16 + ((total + (num_valid / 2)) / num_valid);
	} else {
		this->order_occupancy_average = 1;
	}
}

/**
 * Reset all refit_cap in the consist to cargo_cap.
 */
void Vehicle::ResetRefitCaps()
{
	for (Vehicle *v = this; v != nullptr; v = v->Next()) v->refit_cap = v->cargo_cap;
}

/**
 * Release the vehicle's unit number.
 */
void Vehicle::ReleaseUnitNumber()
{
	if (this->unitnumber != 0) {
		Company::Get(this->owner)->freeunits[this->type].ReleaseID(this->unitnumber);
		this->unitnumber = 0;
	}
}

static bool ShouldVehicleContinueWaiting(Vehicle *v)
{
	if (v->GetNumOrders() < 1) return false;

	/* Rate-limit re-checking of conditional order loop */
	if (v->vehicle_flags.Test(VehicleFlag::ConditionalOrderWait) && v->tick_counter % 32 != 0) return true;

	/* Don't use implicit orders for waiting loops */
	if (v->cur_implicit_order_index < v->GetNumOrders() && v->GetOrder(v->cur_implicit_order_index)->IsType(OT_IMPLICIT)) return false;

	/* If conditional orders lead back to this order, just keep waiting without leaving the order */
	/* Advancing past the end of the list is a normal pass-end wrap, not a
	 * conditional self-loop: without this check a one-order list would always
	 * be treated as "the next order leads back here" and the vehicle would
	 * never depart (and, while executing a schedule, never return home). */
	if (v->cur_implicit_order_index + 1 >= v->GetNumOrders()) return false;
	bool loop = AdvanceOrderIndexDeferred(v, v->cur_implicit_order_index + 1) == v->cur_implicit_order_index;
	FlushAdvanceOrderIndexDeferred(v, loop);
	if (loop) v->vehicle_flags.Set(VehicleFlag::ConditionalOrderWait);
	return loop;
}

/**
 * Handle the loading of the vehicle; when not it skips through dummy
 * orders and does nothing in all other cases.
 * @param mode is the non-first call for this vehicle in this tick?
 */
void Vehicle::HandleLoading(bool mode)
{
	switch (this->current_order.GetType()) {
		case OT_LOADING: {
			TimetableTicks wait_time = std::max<int>(this->current_order.GetTimetabledWait() - this->lateness_counter, 0);

			/* Save time just loading took since that is what goes into the timetable */
			if (!this->vehicle_flags.Test(VehicleFlag::LoadingFinished)) {
				this->current_loading_time = this->current_order_time;
			}

			/* Pay the loading fee for using someone else's station, if appropriate */
			if (!mode && this->type != VehicleType::Train) PayStationSharingFee(this, Station::Get(this->last_station_visited));

			/* Not the first call for this tick, or still loading */
			bool cont_wait = ShouldVehicleContinueWaiting(this);
			if (mode || !this->vehicle_flags.Test(VehicleFlag::LoadingFinished) || (this->current_order_time < wait_time && this->current_order.GetLeaveType() != OLT_LEAVE_EARLY) || cont_wait) {
				if (!mode && this->type == VehicleType::Train && Train::From(this)->flags.Test(VehicleRailFlag::AdvanceInPlatform)) this->AdvanceLoadingInStation();
				return;
			}

			/* RoRo: a vehicle whose order says "wait to be transported" first finishes its normal
			 * loading and unloading like any other vehicle, and then stops here to wait for a
			 * carrier instead of departing. The order is not advanced: it stays the executed one
			 * until the vehicle is picked up by a carrier (which advances it to its "be unloaded
			 * here" order). */
			if ((this->type == VehicleType::Road || this->type == VehicleType::Train) &&
					(this->current_order.GetRVTransportFlags() & ORVTF_OWN_WAIT) != 0) {
				RVTransportSetWaiting(this, true);
				return;
			}
			if (this->type == VehicleType::Train && TrainShouldWaitForCoupleAtCheckpoint(Train::From(this))) return;

			this->LeaveStation();

			/* Only advance to next order if we just loaded at the current one */
			const Order *order = this->GetOrder(this->cur_implicit_order_index);
			if (order == nullptr ||
					(!order->IsType(OT_IMPLICIT) && !order->IsType(OT_GOTO_STATION)) ||
					order->GetDestination() != this->last_station_visited) {
				return;
			}
			break;
		}

		case OT_DUMMY: break;

		default: return;
	}

	/* Skip decouple orders when advancing (they are handled at the station). */
	const Order *decouple_order = this->GetOrder(this->cur_implicit_order_index);
	if (decouple_order != nullptr && decouple_order->IsType(OT_DECOUPLE)) this->IncrementImplicitOrderIndex();

	this->IncrementImplicitOrderIndex();
}

/**
 * Handle the waiting time everywhere else as in stations (basically in depot but, eventually, also elsewhere ?)
 * Function is called when order's wait_time is defined.
 * @param stop_waiting should we stop waiting (or definitely avoid) even if there is still time left to wait ?
 * @param process_orders whether to call ProcessOrders when exiting a waiting order
 */
void Vehicle::HandleWaiting(bool stop_waiting, bool process_orders)
{
	switch (this->current_order.GetType()) {
		case OT_WAITING: {
			if (this->type == VehicleType::Train && !stop_waiting && TrainShouldWaitForCoupleAtCheckpoint(Train::From(this))) return;
			uint wait_time = std::max<int>(this->current_order.GetTimetabledWait() - this->lateness_counter, 0);
			/* Vehicles holds on until waiting Timetabled time expires. */
			if (!stop_waiting && this->current_order_time < wait_time && this->current_order.GetLeaveType() != OLT_LEAVE_EARLY) {
				return;
			}
			if (!stop_waiting && process_orders && ShouldVehicleContinueWaiting(this)) {
				return;
			}

			/* When wait_time is expired, we move on. */
			this->vehicle_flags.Reset(VehicleFlag::ConditionalOrderWait);
			UpdateVehicleTimetable(this, false);
			this->IncrementImplicitOrderIndex();
			this->current_order.MakeDummy();
			if (this->type == VehicleType::Train) Train::From(this)->force_proceed = TFP_NONE;
			if (process_orders) ProcessOrders(this);
			break;
		}

		default:
			return;
	}
}

/**
 * Check if the current vehicle has a full load order.
 * @return true Iff this vehicle has a full load order.
 */
bool Vehicle::HasFullLoadOrder() const
{
	for (const Order *o : this->Orders()) {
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
 * Check if the current vehicle has a conditional order.
 * @return true Iff this vehicle has a conditional order.
 */
bool Vehicle::HasConditionalOrder() const
{
	for (const Order *o : this->Orders()) {
		if (o->IsType(OT_CONDITIONAL)) return true;
	}
	return false;
}

/**
 * Check if the current vehicle has an unbunching order.
 * @return true Iff this vehicle has an unbunching order.
 */
bool Vehicle::HasUnbunchingOrder() const
{
	for (const Order *o : this->Orders()) {
		if (o->IsType(OT_GOTO_DEPOT) && o->GetDepotActionType() & ODATFB_UNBUNCH) return true;
	}
	return false;
}

/**
 * Check if the previous order is a depot unbunching order.
 * @param v The vehicle to consider.
 * @return \c true iff the previous order is a depot order with the unbunch flag.
 */
static bool PreviousOrderIsUnbunching(const Vehicle *v)
{
	/* If we are headed for the first order, we must wrap around back to the last order. */
	bool is_first_order = (v->GetOrder(v->cur_implicit_order_index) == v->GetFirstOrder());
	const Order *previous_order = (is_first_order) ? v->GetLastOrder() : v->GetOrder(v->cur_implicit_order_index - 1);

	if (previous_order == nullptr || !previous_order->IsType(OT_GOTO_DEPOT)) return false;
	return (previous_order->GetDepotActionType() & ODATFB_UNBUNCH) != 0;
}

/**
 * Leave an unbunching depot and calculate the next departure time for shared order vehicles.
 */
void Vehicle::LeaveUnbunchingDepot()
{
	/* Don't do anything if this is not our unbunching order. */
	if (!PreviousOrderIsUnbunching(this)) return;

	if (this->unbunch_state == nullptr) this->unbunch_state.reset(new VehicleUnbunchState());

	/* Set the start point for this round trip time. */
	this->unbunch_state->depot_unbunching_last_departure = _state_ticks;

	/* Tell the timetable we are now "on time." */
	this->lateness_counter = 0;
	SetWindowDirty(WindowClass::VehicleTimetable, this->index);

	/* Find the average travel time of vehicles that we share orders with. */
	int num_vehicles = 0;
	Ticks total_travel_time = 0;

	Vehicle *u = this->FirstShared();
	for (; u != nullptr; u = u->NextShared()) {
		/* Ignore vehicles that are manually stopped or crashed. */
		if (u->vehstatus.Any({VehState::Stopped, VehState::Crashed})) continue;

		num_vehicles++;
		if (u->unbunch_state != nullptr) total_travel_time += u->unbunch_state->round_trip_time;
	}

	/* Make sure we cannot divide by 0. */
	num_vehicles = std::max(num_vehicles, 1);

	/* Calculate the separation by finding the average travel time, then calculating equal separation (minimum 1 tick) between vehicles. */
	Ticks separation = std::max((total_travel_time / num_vehicles / num_vehicles), 1);
	StateTicks next_departure = _state_ticks + separation;

	/* Set the departure time of all vehicles that we share orders with. */
	u = this->FirstShared();
	for (; u != nullptr; u = u->NextShared()) {
		/* Ignore vehicles that are manually stopped or crashed. */
		if (u->vehstatus.Any({VehState::Stopped, VehState::Crashed})) continue;

		if (u->unbunch_state == nullptr) u->unbunch_state.reset(new VehicleUnbunchState());
		u->unbunch_state->depot_unbunching_next_departure = next_departure;
		SetWindowDirty(WindowClass::VehicleView, u->index);
	}
}

/**
 * Check whether a vehicle inside a depot is waiting for unbunching.
 * @return True if the vehicle must continue waiting, or false if it may try to leave the depot.
 */
bool Vehicle::IsWaitingForUnbunching() const
{
	assert(this->IsInDepot());

	/* Don't bother if there are no vehicles sharing orders. */
	if (!this->IsOrderListShared()) return false;

	/* Don't do anything if there aren't enough orders. */
	if (this->GetNumOrders() <= 1) return false;

	/* Don't do anything if this is not our unbunching order. */
	if (!PreviousOrderIsUnbunching(this)) return false;

	return (this->unbunch_state != nullptr) && (this->unbunch_state->depot_unbunching_next_departure > _state_ticks);
};

/**
 * Send this vehicle to the depot using the given command(s).
 * @param flags   the command flags (like execute and such).
 * @param command the command to execute.
 * @param specific_depot Tile of a specific depot.
 * @param workshop Validated underground destination, distinct from a depot at the same surface tile.
 * @return the cost of the depot action.
 */
CommandCost Vehicle::SendToDepot(DoCommandFlags flags, DepotCommandFlags command, TileIndex specific_depot, DepotID workshop)
{
	if (this->IsInExternalTrip()) return CommandCost(STR_EXTERNAL_TRIP_LOCKED);
	CommandCost ret = CheckOwnership(this->owner);
	if (ret.Failed()) return ret;

	/* A cross-company coupled train may not be sold as a whole by one of the
	 * companies. Reject the sell order up front so it cannot be accepted here
	 * and then fail only when the train arrives in the depot. */
	if (this->type == VehicleType::Train && command.Test(DepotCommandFlag::Sell) && !command.Test(DepotCommandFlag::Cancel)) {
		for (const Vehicle *v = this->First(); v != nullptr; v = v->Next()) {
			CommandCost owner_ret = CheckOwnership(v->owner);
			if (owner_ret.Failed()) return owner_ret;
		}
	}

	if (this->vehstatus.Test(VehState::Crashed)) return CMD_ERROR;
	if (this->IsStoppedInDepot()) {
		if (command.Test(DepotCommandFlag::Sell) && !command.Test(DepotCommandFlag::Cancel) &&
				(!command.Test(DepotCommandFlag::Specific) || (specific_depot == this->tile && GetBuriedDepotOf(this) == workshop))) {
			/* Sell vehicle immediately */

			if (flags.Test(DoCommandFlag::Execute)) {
				int x = this->x_pos;
				int y = this->y_pos;
				int z = this->z_pos;

				CommandCost cost = Command<Commands::SellVehicle>::Do(flags, this->tile, this->index, SellVehicleFlags::SellChain, ClientID::Invalid);
				if (cost.Succeeded()) {
					if (IsLocalCompany()) {
						if (cost.GetCost() != 0) {
							ShowCostOrIncomeAnimation(x, y, z, cost.GetCost());
						}
					}
					SubtractMoneyFromCompany(_current_company, cost);
				}
			}
			return CommandCost();
		}
		return CMD_ERROR;
	}

	/* No matter why we're headed to the depot, unbunching data is no longer valid. */
	if (flags.Test(DoCommandFlag::Execute)) this->ResetDepotUnbunching();

	Order depot_order = this->current_order;
	auto cancel_order = [&]() {
		if (flags.Test(DoCommandFlag::Execute)) {
			/* If the orders to 'goto depot' are in the orders list (forced servicing),
			 * then skip to the next order; effectively cancelling this forced service */
			if (this->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders)) this->IncrementRealOrderIndex();

			if (this->IsGroundVehicle()) {
				this->GetGroundVehicleFlags().Set(GroundVehicleFlag::SuppressImplicitOrders);
			}

			/* We don't cancel a breakdown-related goto depot order, we only change whether to halt or not */
			if (this->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::Breakdown)) {
				this->current_order.SetDepotActionType(this->current_order.GetDepotActionType() == ODATFB_HALT ? ODATF_SERVICE_ONLY : ODATFB_HALT);
			} else {
				this->StopSeparation();

				this->current_order.MakeDummy();
				InvalidateWindowData(WindowClass::VehicleView, this->index);
			}

			/* prevent any attempt to update timetable for current order, as actual travel time will be incorrect due to depot command */
			this->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
		}
	};

	if (command.Test(DepotCommandFlag::Cancel)) {
		if (depot_order.IsType(OT_GOTO_DEPOT)) {
			cancel_order();
			return CommandCost();
		} else {
			return CMD_ERROR;
		}
	}

	if (depot_order.IsType(OT_GOTO_DEPOT) && !command.Test(DepotCommandFlag::Specific)) {
		bool halt_in_depot = (depot_order.GetDepotActionType() & ODATFB_HALT) != 0;
		bool sell_in_depot = (depot_order.GetDepotActionType() & ODATFB_SELL) != 0;
		if (command.Test(DepotCommandFlag::Service) == halt_in_depot || command.Test(DepotCommandFlag::Sell) != sell_in_depot) {
			/* We called with a different DepotCommandFlag::Service or DepotCommandFlag::Sell setting.
			 * Now we change the setting to apply the new one and let the vehicle head for the same depot.
			 * Note: the if is (true for requesting service == true for ordered to stop in depot)          */
			if (flags.Test(DoCommandFlag::Execute)) {
				if (!this->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::Breakdown)) this->current_order.SetDepotOrderType({});
				this->current_order.SetDepotActionType(command.Test(DepotCommandFlag::Sell) ? ODATFB_HALT | ODATFB_SELL : (command.Test(DepotCommandFlag::Service) ? ODATF_SERVICE_ONLY : ODATFB_HALT));
				this->StopSeparation();
				InvalidateWindowData(WindowClass::VehicleView, this->index);
			}
			return CommandCost();
		}

		if (command.Test(DepotCommandFlag::DontCancel)) return CMD_ERROR; // Requested no cancellation of depot orders
		cancel_order();
		return CommandCost();
	}

	ClosestDepot closest_depot;
	static const VehicleTypeIndexArray<const StringID> no_depot = {STR_ERROR_UNABLE_TO_FIND_ROUTE_TO, STR_ERROR_UNABLE_TO_FIND_LOCAL_DEPOT, STR_ERROR_UNABLE_TO_FIND_LOCAL_DEPOT, STR_ERROR_UNABLE_TO_FIND_LOCAL_HANGAR};
	if (workshop != DepotID::Invalid()) {
		closest_depot = ClosestDepot(specific_depot, DestinationID(workshop), false);
	} else if (command.Test(DepotCommandFlag::Specific)) {
		if (!(IsValidTile(specific_depot) && IsDepotTile(specific_depot) && GetDepotVehicleType(specific_depot) == this->type &&
				IsInfraTileUsageAllowed(this->type, this->owner, specific_depot))) {
			return CommandCost(no_depot[this->type]);
		}
		if ((this->type == VehicleType::Road && (GetPresentRoadTypes(specific_depot) & RoadVehicle::From(this)->compatible_roadtypes).None()) ||
				(this->type == VehicleType::Train && !Train::From(this)->compatible_railtypes.Test(GetRailType(specific_depot)))) {
			return CommandCost(no_depot[this->type]);
		}
		closest_depot.location = specific_depot;
		closest_depot.destination = (this->type == VehicleType::Aircraft) ? DestinationID(GetStationIndex(specific_depot)) : DestinationID(GetDepotIndex(specific_depot));
		closest_depot.reverse = false;
	} else {
		closest_depot = this->FindClosestDepot();
		if (!closest_depot.found) return CommandCost(no_depot[this->type]);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		if (this->type == VehicleType::Train) CancelTrainCoupleCheckpoint(Train::From(this));
		if (this->current_order.IsAnyLoadingType()) this->LeaveStation();
		if (this->current_order.IsType(OT_WAITING)) this->HandleWaiting(true);

		if (this->type == VehicleType::Train) {
			for (Train *v = Train::From(this); v != nullptr; v = v->Next()) {
				v->flags.Reset(VehicleRailFlag::BeyondPlatformEnd);
			}
		}

		if (this->IsGroundVehicle() && this->GetNumManualOrders() > 0) {
			this->GetGroundVehicleFlags().Set(GroundVehicleFlag::SuppressImplicitOrders);
		}

		this->SetDestTile(closest_depot.location);
		this->current_order.MakeGoToDepot(closest_depot.destination, {});
		if (command.Test(DepotCommandFlag::Sell)) {
			this->current_order.SetDepotActionType(ODATFB_HALT | ODATFB_SELL);
		} else if (!command.Test(DepotCommandFlag::Service)) {
			this->current_order.SetDepotActionType(ODATFB_HALT);
		}
		if (command.Test(DepotCommandFlag::Specific)) {
			this->current_order.SetDepotExtraFlags({OrderDepotExtraFlag::Specific});
		}
		InvalidateWindowData(WindowClass::VehicleView, this->index);

		/* Prevent any attempt to update timetable for current order, as actual travel time will be incorrect due to depot command. */
		this->cur_timetable_order_index = INVALID_VEH_ORDER_ID;

		/* If there is no depot in front and the train is not already reversing, reverse automatically (trains only) */
		if (this->type == VehicleType::Train && (closest_depot.reverse != Train::From(this)->flags.Test(VehicleRailFlag::Reversing))) {
			Command<Commands::ReverseTrainDirection>::Do(DoCommandFlag::Execute, this->index, false);
		}
	}

	return CommandCost();

}

/**
 * Update the cached visual effect.
 * @param allow_power_change true if the wagon-is-powered-state may change.
 */
void Vehicle::UpdateVisualEffect(bool allow_power_change)
{
	bool powered_before = HasBit(this->vcache.cached_vis_effect, VE_DISABLE_WAGON_POWER);
	const Engine *e = this->GetEngine();

	/* Evaluate properties */
	uint8_t visual_effect;
	switch (e->type) {
		case VehicleType::Train: visual_effect = e->VehInfo<RailVehicleInfo>().visual_effect; break;
		case VehicleType::Road:  visual_effect = e->VehInfo<RoadVehicleInfo>().visual_effect; break;
		case VehicleType::Ship:  visual_effect = e->VehInfo<ShipVehicleInfo>().visual_effect; break;
		default:        visual_effect = 1 << VE_DISABLE_EFFECT;  break;
	}

	/* Check powered wagon / visual effect callback */
	if (e->info.callback_mask.Test(VehicleCallbackMask::VisualEffect)) {
		uint16_t callback = GetVehicleCallback(CBID_VEHICLE_VISUAL_EFFECT, 0, 0, this->engine_type, this);

		if (callback != CALLBACK_FAILED) {
			if (callback >= 0x100 && e->GetGRF()->grf_version >= 8) ErrorUnknownCallbackResult(e->GetGRFID(), CBID_VEHICLE_VISUAL_EFFECT, callback);

			callback = GB(callback, 0, 8);
			/* Avoid accidentally setting 'visual_effect' to the default value
			 * Since bit 6 (disable effects) is set anyways, we can safely erase some bits. */
			if (callback == VE_DEFAULT) {
				assert(HasBit(callback, VE_DISABLE_EFFECT));
				SB(callback, VE_TYPE_START, VE_TYPE_COUNT, 0);
			}
			visual_effect = callback;
		}
	}

	/* Apply default values */
	if (visual_effect == VE_DEFAULT ||
			(!HasBit(visual_effect, VE_DISABLE_EFFECT) && GB(visual_effect, VE_TYPE_START, VE_TYPE_COUNT) == VE_TYPE_DEFAULT)) {
		/* Only train engines have default effects.
		 * Note: This is independent of whether the engine is a front engine or articulated part or whatever. */
		if (e->type != VehicleType::Train || e->VehInfo<RailVehicleInfo>().railveh_type == RailVehicleType::Wagon || !IsInsideMM(e->VehInfo<RailVehicleInfo>().engclass, EngineClass::Steam, EngineClass::Monorail)) {
			if (visual_effect == VE_DEFAULT) {
				visual_effect = 1 << VE_DISABLE_EFFECT;
			} else {
				SetBit(visual_effect, VE_DISABLE_EFFECT);
			}
		} else {
			if (visual_effect == VE_DEFAULT) {
				/* Also set the offset */
				visual_effect = (VE_OFFSET_CENTRE - (e->VehInfo<RailVehicleInfo>().engclass == EngineClass::Steam ? 4 : 0)) << VE_OFFSET_START;
			}
			SB(visual_effect, VE_TYPE_START, VE_TYPE_COUNT, to_underlying(e->VehInfo<RailVehicleInfo>().engclass) - to_underlying(EngineClass::Steam) + VE_TYPE_STEAM);
		}
	}

	this->vcache.cached_vis_effect = visual_effect;

	if (!allow_power_change && powered_before != HasBit(this->vcache.cached_vis_effect, VE_DISABLE_WAGON_POWER)) {
		ToggleBit(this->vcache.cached_vis_effect, VE_DISABLE_WAGON_POWER);
		ShowNewGrfVehicleError(this->engine_type, STR_NEWGRF_BROKEN, STR_NEWGRF_BROKEN_POWERED_WAGON, GRFBug::VehPoweredWagon, false);
	}
}

/** Vehicle smoke effect position offsets. */
static constexpr DirectionIndexArray<int8_t> _vehicle_smoke_pos{
	1, 1, 1, 0, -1, -1, -1, 0
};

/**
 * Call CBID_VEHICLE_SPAWN_VISUAL_EFFECT and spawn requested effects.
 * @param v Vehicle to create effects for.
 */
static void SpawnAdvancedVisualEffect(const Vehicle *v)
{
	uint16_t callback = GetVehicleCallback(CBID_VEHICLE_SPAWN_VISUAL_EFFECT, 0, Random(), v->engine_type, v);
	if (callback == CALLBACK_FAILED) return;

	uint count = GB(callback, 0, 2);
	bool auto_center = HasBit(callback, 13);
	bool auto_rotate = !HasBit(callback, 14);

	int8_t l_center = 0;
	if (auto_center) {
		/* For road vehicles: Compute offset from vehicle position to vehicle center */
		if (v->type == VehicleType::Road) l_center = -(int)(VEHICLE_LENGTH - RoadVehicle::From(v)->gcache.cached_veh_length) / 2;
	} else {
		/* For trains: Compute offset from vehicle position to sprite position */
		if (v->type == VehicleType::Train) l_center = (VEHICLE_LENGTH - Train::From(v)->gcache.cached_veh_length) / 2;
	}

	Direction l_dir = v->direction;
	if ((v->type == VehicleType::Train && Train::From(v)->flags.Test(VehicleRailFlag::Flipped))
			|| (v->type == VehicleType::Ship && Ship::From(v)->flags.Test(VehicleShipFlag::SecondEndFacingForward))) l_dir = ReverseDir(l_dir);
	Direction t_dir = ChangeDir(l_dir, DirDiff::Right90);

	int8_t x_center = _vehicle_smoke_pos[l_dir] * l_center;
	int8_t y_center = _vehicle_smoke_pos[t_dir] * l_center;

	for (uint i = 0; i < count; i++) {
		uint32_t reg = GetRegister(0x100 + i);
		uint type = GB(reg,  0, 8);
		int8_t x    = GB(reg,  8, 8);
		int8_t y    = GB(reg, 16, 8);
		int8_t z    = GB(reg, 24, 8);

		if (auto_rotate) {
			int8_t l = x;
			int8_t t = y;
			x = _vehicle_smoke_pos[l_dir] * l + _vehicle_smoke_pos[t_dir] * t;
			y = _vehicle_smoke_pos[t_dir] * l - _vehicle_smoke_pos[l_dir] * t;
		}

		if (type >= 0xF0) {
			switch (type) {
				case 0xF1: CreateEffectVehicleRel(v, x_center + x, y_center + y, z, EV_STEAM_SMOKE); break;
				case 0xF2: CreateEffectVehicleRel(v, x_center + x, y_center + y, z, EV_DIESEL_SMOKE); break;
				case 0xF3: CreateEffectVehicleRel(v, x_center + x, y_center + y, z, EV_ELECTRIC_SPARK); break;
				case 0xFA: CreateEffectVehicleRel(v, x_center + x, y_center + y, z, EV_BREAKDOWN_SMOKE_AIRCRAFT); break;
				default: break;
			}
		}
	}
}

int ReversingDistanceTargetSpeed(const Train *v);

/**
 * Test if a bridge is above a vehicle.
 * @param v Vehicle to test.
 * @return true iff a bridge is above the vehicle.
 */
static bool IsBridgeAboveVehicle(const Vehicle *v)
{
	if (!IsBridgeAbove(v->tile)) return false;

	if (IsBridgeTile(v->tile)) {
		/* If the vehicle is 'on' a bridge tile, check the real position of the vehicle. If it's different then the
		 * vehicle is on the middle of the bridge, which cannot have a bridge above. */
		TileIndex tile = TileVirtXY(v->x_pos, v->y_pos);
		if (tile != v->tile) return false;
	}
	return true;
}


/** Models for spawning visual effects. */
enum class VisualEffectSpawnModel : uint8_t {
	None = 0, ///< No visual effect
	Steam, ///< Steam model
	Diesel, ///< Diesel model
	Electric, ///< Electric model

	End, ///< End marker.
};

/**
 * Draw visual effects (smoke and/or sparks) for a vehicle chain.
 * @param max_speed The speed as limited by underground and orders, UINT_MAX if not already known
 * @pre this->IsPrimaryVehicle()
 */
void Vehicle::ShowVisualEffect(uint max_speed) const
{
	dbg_assert(this->IsPrimaryVehicle());
	bool sound = false;

	/* Do not show any smoke when:
	 * - vehicle smoke is disabled by the player
	 * - the vehicle is slowing down or stopped (by the player)
	 * - the vehicle is moving very slowly
	 */
	if (_settings_game.vehicle.smoke_amount == 0 ||
			this->vehstatus.Any({VehState::TrainSlowing, VehState::Stopped}) ||
			this->cur_speed < 2) {
		return;
	}

	if (max_speed == UINT_MAX) max_speed = this->GetCurrentMaxSpeed();

	if (this->type == VehicleType::Train) {
		const Train *t = Train::From(this);
		const Train *moving_front = t->GetMovingFront();
		TileIndex front_tile = moving_front->tile;
		/* For trains, do not show any smoke when:
		 * - the train is reversing
		 * - the train is exceeding the max speed
		 * - is entering a station with an order to stop there and its speed is equal to maximum station entering speed
		 * - is approaching a reversing point and its speed is equal to maximum approach speed
		 */
		if (t->flags.Test(VehicleRailFlag::Reversing) ||
				t->cur_speed > max_speed ||
				(HasStationTileRail(front_tile) && t->IsFrontEngine() && t->current_order.ShouldStopAtStation(t, GetStationIndex(front_tile), IsRailWaypoint(front_tile)) &&
				t->cur_speed >= max_speed) ||
				(t->reverse_distance >= 1 && (int)t->cur_speed >= ReversingDistanceTargetSpeed(t))) {
			return;
		}
	}

	const Vehicle *v = this;

	do {
		bool advanced = HasBit(v->vcache.cached_vis_effect, VE_ADVANCED_EFFECT);
		int effect_offset = GB(v->vcache.cached_vis_effect, VE_OFFSET_START, VE_OFFSET_COUNT) - VE_OFFSET_CENTRE;
		VisualEffectSpawnModel effect_model = VisualEffectSpawnModel::None;
		if (advanced) {
			effect_offset = VE_OFFSET_CENTRE;
			effect_model = static_cast<VisualEffectSpawnModel>(GB(v->vcache.cached_vis_effect, 0, VE_ADVANCED_EFFECT));
			if (effect_model >= VisualEffectSpawnModel::End) effect_model = VisualEffectSpawnModel::None; // unknown spawning model
		} else {
			effect_model = static_cast<VisualEffectSpawnModel>(GB(v->vcache.cached_vis_effect, VE_TYPE_START, VE_TYPE_COUNT));
			assert(to_underlying(effect_model) != to_underlying(VE_TYPE_DEFAULT)); // should have been resolved by UpdateVisualEffect
			static_assert(to_underlying(VisualEffectSpawnModel::Steam) == to_underlying(VE_TYPE_STEAM));
			static_assert(to_underlying(VisualEffectSpawnModel::Diesel) == to_underlying(VE_TYPE_DIESEL));
			static_assert(to_underlying(VisualEffectSpawnModel::Electric) == to_underlying(VE_TYPE_ELECTRIC));
		}

		/* Show no smoke when:
		 * - Smoke has been disabled for this vehicle
		 * - The vehicle is not visible
		 * - The vehicle is under a bridge
		 * - The vehicle is on a depot tile
		 * - The vehicle is on a tunnel tile
		 * - The vehicle is a train engine that is currently unpowered */
		if (effect_model == VisualEffectSpawnModel::None ||
				v->vehstatus.Test(VehState::Hidden) ||
				IsBridgeAboveVehicle(v) ||
				IsDepotTile(v->tile) ||
				IsTunnelTile(v->tile) ||
				(v->type == VehicleType::Train &&
				!HasPowerOnRail(Train::From(v)->railtypes, GetTileRailTypeByTrackBit(v->tile, Train::From(v)->track)))) {
			if (HasBit(v->vcache.cached_veh_flags, VCF_LAST_VISUAL_EFFECT)) break;
			continue;
		}

		EffectVehicleType evt = EV_END;
		switch (effect_model) {
			case VisualEffectSpawnModel::Steam:
				/* Steam smoke - amount is gradually falling until vehicle reaches its maximum speed, after that it's normal.
				 * Details: while vehicle's current speed is gradually increasing, steam plumes' density decreases by one third each
				 * third of its maximum speed spectrum. Steam emission finally normalises at very close to vehicle's maximum speed.
				 * REGULATION:
				 * - instead of 1, 4 / 2^smoke_amount (max. 2) is used to provide sufficient regulation to steam puffs' amount. */
				if (GB(v->tick_counter, 0, ((4 >> _settings_game.vehicle.smoke_amount) + ((this->cur_speed * 3) / max_speed))) == 0) {
					evt = EV_STEAM_SMOKE;
				}
				break;

			case VisualEffectSpawnModel::Diesel: {
				/* Diesel smoke - thicker when vehicle is starting, gradually subsiding till it reaches its maximum speed
				 * when smoke emission stops.
				 * Details: Vehicle's (max.) speed spectrum is divided into 32 parts. When max. speed is reached, chance for smoke
				 * emission erodes by 32 (1/4). For trains, power and weight come in handy too to either increase smoke emission in
				 * 6 steps (1000HP each) if the power is low or decrease smoke emission in 6 steps (512 tonnes each) if the train
				 * isn't overweight. Power and weight contributions are expressed in a way that neither extreme power, nor
				 * extreme weight can ruin the balance (e.g. FreightWagonMultiplier) in the formula. When the vehicle reaches
				 * maximum speed no diesel_smoke is emitted.
				 * REGULATION:
				 * - up to which speed a diesel vehicle is emitting smoke (with reduced/small setting only until 1/2 of max_speed),
				 * - in Chance16 - the last value is 512 / 2^smoke_amount (max. smoke when 128 = smoke_amount of 2). */
				int power_weight_effect = 0;
				if (v->type == VehicleType::Train) {
					power_weight_effect = (32 >> (Train::From(this)->gcache.cached_power >> 10)) - (32 >> (Train::From(this)->gcache.cached_weight >> 9));
				}
				if (this->cur_speed < (max_speed >> (2 >> _settings_game.vehicle.smoke_amount)) &&
						Chance16((64 - ((this->cur_speed << 5) / max_speed) + power_weight_effect), (512 >> _settings_game.vehicle.smoke_amount))) {
					evt = EV_DIESEL_SMOKE;
				}
				break;
			}

			case VisualEffectSpawnModel::Electric:
				/* Electric train's spark - more often occurs when train is departing (more load)
				 * Details: Electric locomotives are usually at least twice as powerful as their diesel counterparts, so spark
				 * emissions are kept simple. Only when starting, creating huge force are sparks more likely to happen, but when
				 * reaching its max. speed, quarter by quarter of it, chance decreases until the usual 2,22% at train's top speed.
				 * REGULATION:
				 * - in Chance16 the last value is 360 / 2^smoke_amount (max. sparks when 90 = smoke_amount of 2). */
				if (GB(v->tick_counter, 0, 2) == 0 &&
						Chance16((6 - ((this->cur_speed << 2) / max_speed)), (360 >> _settings_game.vehicle.smoke_amount))) {
					evt = EV_ELECTRIC_SPARK;
				}
				break;

			default:
				NOT_REACHED();
		}

		if (evt != EV_END && advanced) {
			sound = true;
			SpawnAdvancedVisualEffect(v);
		} else if (evt != EV_END) {
			sound = true;

			/* The effect offset is relative to a point 4 units behind the vehicle's
			 * front (which is the center of an 8/8 vehicle). Shorter vehicles need a
			 * correction factor. */
			if (v->type == VehicleType::Train) effect_offset += (VEHICLE_LENGTH - Train::From(v)->gcache.cached_veh_length) / 2;

			int x = _vehicle_smoke_pos[v->direction] * effect_offset;
			int y = _vehicle_smoke_pos[ChangeDir(v->direction, DirDiff::Right90)] * effect_offset;

			if ((v->type == VehicleType::Train && Train::From(v)->flags.Test(VehicleRailFlag::Flipped))
					|| (v->type == VehicleType::Ship && Ship::From(v)->flags.Test(VehicleShipFlag::SecondEndFacingForward))) {
				x = -x;
				y = -y;
			}

			CreateEffectVehicleRel(v, x, y, 10, evt);
		}

		if (HasBit(v->vcache.cached_veh_flags, VCF_LAST_VISUAL_EFFECT)) break;
	} while ((v = v->Next()) != nullptr);

	if (sound) PlayVehicleSound(this, VehicleSoundEvent::VisualEffect);
}

/**
 * Set the next vehicle of this vehicle.
 * @param next the next vehicle. nullptr removes the next vehicle.
 */
void Vehicle::SetNext(Vehicle *next)
{
	dbg_assert(this != next);

	if (this->next != nullptr) {
		/* We had an old next vehicle. Update the first and previous pointers */
		for (Vehicle *v = this->next; v != nullptr; v = v->Next()) {
			v->first = this->next;
		}
		this->next->previous = nullptr;
#if OTTD_UPPER_TAGGED_PTR
		VehiclePoolOps::SetIsNonFrontVehiclePtr(_vehicle_pool.GetRawRef(this->next->index.base()), false);
#endif
	}

	this->next = next;

	if (this->next != nullptr) {
		/* A new next vehicle. Update the first and previous pointers */
		if (this->next->previous != nullptr) this->next->previous->next = nullptr;
		this->next->previous = this;
#if OTTD_UPPER_TAGGED_PTR
		VehiclePoolOps::SetIsNonFrontVehiclePtr(_vehicle_pool.GetRawRef(this->next->index.base()), true);
#endif
		for (Vehicle *v = this->next; v != nullptr; v = v->Next()) {
			v->first = this->first;
		}
	}

	/* Update last vehicle of the entire chain. */
	Vehicle *new_last = this;
	while (new_last->Next() != nullptr) new_last = new_last->Next();
	for (Vehicle *v = this->first; v!= nullptr; v = v->Next()) {
		v->last = new_last;
	}
}

/**
 * Gets the running cost of a vehicle that can be used in string processing.
 * @return the vehicle's running cost
 */
Money Vehicle::GetDisplayRunningCost() const
{
	Money cost = this->GetRunningCost() >> 8;
	if (_settings_client.gui.show_running_costs_calendar_year) cost *= DayLengthFactor();
	return cost;
}

/**
 * Stop vehicle separation.
 */
void Vehicle::StopSeparation()
{
	this->vehicle_flags.Reset(VehicleFlag::SeparationActive);
	if (this->vehicle_flags.Test(VehicleFlag::TimetableSeparation)) {
		this->vehicle_flags.Reset(VehicleFlag::TimetableStarted);
		this->lateness_counter = 0;
	}
}

/** Find a logical shared-order member without relying on the active list's shared chain. */
const Vehicle *Vehicle::GetOtherPrimarySharedVehicle() const
{
	const OrderList *home = this->GetPrimaryOrderList();
	if (home == nullptr) return nullptr;
	for (const Vehicle *v = home->GetFirstSharedVehicle(); v != nullptr; v = v->NextShared()) {
		if (v != this && v->type == this->type && v->owner == this->owner && v->IsPrimaryVehicle() && v->GetPrimaryOrderList() == home) return v;
	}
	for (const Vehicle *v : Vehicle::Iterate()) {
		if (v != this && v->type == this->type && v->owner == this->owner && v->IsPrimaryVehicle() && v->primary_order == home->index) return v;
	}
	return nullptr;
}

/**
 * Adds this vehicle to a shared vehicle chain.
 * @param shared_chain a vehicle of the chain with shared vehicles.
 * @pre !this->IsOrderListShared()
 */
void Vehicle::AddToShared(Vehicle *shared_chain)
{
	dbg_assert(this->previous_shared == nullptr && this->next_shared == nullptr);

	if (shared_chain->orders == nullptr) {
		dbg_assert(shared_chain->previous_shared == nullptr);
		dbg_assert(shared_chain->next_shared == nullptr);
		this->orders = shared_chain->orders = OrderList::Create(nullptr, shared_chain);
	}

	this->next_shared     = shared_chain->next_shared;
	this->previous_shared = shared_chain;

	shared_chain->next_shared = this;

	if (this->next_shared != nullptr) this->next_shared->previous_shared = this;

	shared_chain->orders->AddVehicle(this);
}

/**
 * Removes the vehicle from the shared order list.
 */
void Vehicle::RemoveFromShared()
{
	/* Remember if we were first and the old window number before RemoveVehicle()
	 * as this changes first if needed. */
	bool were_first = (this->FirstShared() == this);
	VehicleListIdentifier vli(VehicleListType::VehicleSharedOrders, this->type, this->owner, this->FirstShared()->index);

	this->orders->RemoveVehicle(this);

	if (!were_first) {
		/* We are not the first shared one, so only relink our previous one. */
		this->previous_shared->next_shared = this->NextShared();
	}

	if (this->next_shared != nullptr) this->next_shared->previous_shared = this->previous_shared;


	if (this->orders->GetNumVehicles() == 1) InvalidateVehicleOrder(this->FirstShared(), VIWD_MODIFY_ORDERS);

	if (this->orders->GetNumVehicles() == 1 && !_settings_client.gui.enable_single_veh_shared_order_gui) {
		/* When there is only one vehicle, remove the shared order list window. */
		CloseWindowById(GetWindowClassForVehicleType(this->type), vli.ToWindowNumber());
	} else if (were_first) {
		/* If we were the first one, update to the new first one.
		 * Note: FirstShared() is already the new first */
		InvalidateWindowData(GetWindowClassForVehicleType(this->type), vli.ToWindowNumber(), this->FirstShared()->index.base() | (1U << 31));
	}

	this->next_shared     = nullptr;
	this->previous_shared = nullptr;

	this->StopSeparation();
}

template <typename T, typename U>
void DumpVehicleFlagsGeneric(const Vehicle *v, T dump, U dump_header)
{
	if (v->IsGroundVehicle()) {
		dump_header("st:", "subtype:");
		dump('F', "GVSF_FRONT",            HasBit(v->subtype, GVSF_FRONT));
		dump('A', "GVSF_ARTICULATED_PART", HasBit(v->subtype, GVSF_ARTICULATED_PART));
		dump('W', "GVSF_WAGON",            HasBit(v->subtype, GVSF_WAGON));
		dump('E', "GVSF_ENGINE",           HasBit(v->subtype, GVSF_ENGINE));
		dump('f', "GVSF_FREE_WAGON",       HasBit(v->subtype, GVSF_FREE_WAGON));
		dump('M', "GVSF_MULTIHEADED",      HasBit(v->subtype, GVSF_MULTIHEADED));
		dump('V', "GVSF_VIRTUAL",          HasBit(v->subtype, GVSF_VIRTUAL));
	}
	dump_header("vs:", "vehstatus:");
	dump('H', "Hidden",                     v->vehstatus.Test(VehState::Hidden));
	dump('S', "Stopped",                    v->vehstatus.Test(VehState::Stopped));
	dump('U', "Unclickable",                v->vehstatus.Test(VehState::Unclickable));
	dump('D', "DefaultPalette",             v->vehstatus.Test(VehState::DefaultPalette));
	dump('s', "TrainSlowing",               v->vehstatus.Test(VehState::TrainSlowing));
	dump('X', "Shadow",                     v->vehstatus.Test(VehState::Shadow));
	dump('B', "AircraftBroken",             v->vehstatus.Test(VehState::AircraftBroken));
	dump('C', "Crashed",                    v->vehstatus.Test(VehState::Crashed));
	dump_header("vf:", "vehicle_flags:");
	dump('F', "LoadingFinished",            v->vehicle_flags.Test(VehicleFlag::LoadingFinished));
	dump('U', "CargoUnloading",             v->vehicle_flags.Test(VehicleFlag::CargoUnloading));
	dump('P', "BuiltAsPrototype",           v->vehicle_flags.Test(VehicleFlag::BuiltAsPrototype));
	dump('T', "TimetableStarted",           v->vehicle_flags.Test(VehicleFlag::TimetableStarted));
	dump('A', "AutofillTimetable",          v->vehicle_flags.Test(VehicleFlag::AutofillTimetable));
	dump('w', "AutofillPreserveWaitTime",   v->vehicle_flags.Test(VehicleFlag::AutofillPreserveWaitTime));
	dump('S', "StopLoading",                v->vehicle_flags.Test(VehicleFlag::StopLoading));
	dump('L', "PathfinderLost",             v->vehicle_flags.Test(VehicleFlag::PathfinderLost));
	dump('c', "ServiceIntervalIsCustom",    v->vehicle_flags.Test(VehicleFlag::ServiceIntervalIsCustom));
	dump('p', "ServiceIntervalIsPercent",   v->vehicle_flags.Test(VehicleFlag::ServiceIntervalIsPercent));
	dump('B', "DrivingBackwards",           v->vehicle_flags.Test(VehicleFlag::DrivingBackwards));
	dump('z', "SeparationActive",           v->vehicle_flags.Test(VehicleFlag::SeparationActive));
	dump('D', "ScheduledDispatch",          v->vehicle_flags.Test(VehicleFlag::ScheduledDispatch));
	dump('x', "LastLoadStationSeparate",    v->vehicle_flags.Test(VehicleFlag::LastLoadStationSeparate));
	dump('s', "TimetableSeparation",        v->vehicle_flags.Test(VehicleFlag::TimetableSeparation));
	dump('a', "AutomateTimetable",          v->vehicle_flags.Test(VehicleFlag::AutomateTimetable));
	dump('Q', "HaveSlot",                   v->vehicle_flags.Test(VehicleFlag::HaveSlot));
	dump('W', "ConditionalOrderWait",       v->vehicle_flags.Test(VehicleFlag::ConditionalOrderWait));
	dump('r', "ReplacementPending",         v->vehicle_flags.Test(VehicleFlag::ReplacementPending));
	dump_header("vcf:", "cached_veh_flags:");
	dump('l', "VCF_LAST_VISUAL_EFFECT",     HasBit(v->vcache.cached_veh_flags, VCF_LAST_VISUAL_EFFECT));
	dump('z', "VCF_GV_ZERO_SLOPE_RESIST",   HasBit(v->vcache.cached_veh_flags, VCF_GV_ZERO_SLOPE_RESIST));
	dump('d', "VCF_IS_DRAWN",               HasBit(v->vcache.cached_veh_flags, VCF_IS_DRAWN));
	dump('t', "VCF_REDRAW_ON_TRIGGER",      HasBit(v->vcache.cached_veh_flags, VCF_REDRAW_ON_TRIGGER));
	dump('s', "VCF_REDRAW_ON_SPEED_CHANGE", HasBit(v->vcache.cached_veh_flags, VCF_REDRAW_ON_SPEED_CHANGE));
	dump('R', "VCF_IMAGE_REFRESH",          HasBit(v->vcache.cached_veh_flags, VCF_IMAGE_REFRESH));
	dump('N', "VCF_IMAGE_REFRESH_NEXT",     HasBit(v->vcache.cached_veh_flags, VCF_IMAGE_REFRESH_NEXT));
	dump('c', "VCF_IMAGE_CURVATURE",        HasBit(v->vcache.cached_veh_flags, VCF_IMAGE_CURVATURE));
	if (v->IsGroundVehicle()) {
		GroundVehicleFlags gv_flags = v->GetGroundVehicleFlags();
		dump_header("gvf:", "GroundVehicleFlags:");
		dump('u', "GoingUp",                gv_flags.Test(GroundVehicleFlag::GoingUp));
		dump('d', "GoingDown",              gv_flags.Test(GroundVehicleFlag::GoingDown));
		dump('s', "SuppressImplicitOrders", gv_flags.Test(GroundVehicleFlag::SuppressImplicitOrders));
		dump('c', "Chunnel",                gv_flags.Test(GroundVehicleFlag::Chunnel));
	}
	if (v->type == VehicleType::Train) {
		const Train *t = Train::From(v);
		dump_header("tf:", "train flags:");
		dump('R', "Reversing",                   t->flags.Test(VehicleRailFlag::Reversing));
		dump('W', "WaitingRestriction",          t->flags.Test(VehicleRailFlag::WaitingRestriction));
		dump('P', "PoweredWagon",                t->flags.Test(VehicleRailFlag::PoweredWagon));
		dump('r', "Flipped",                     t->flags.Test(VehicleRailFlag::Flipped));
		dump('h', "HasHitRoadVehicle",           t->flags.Test(VehicleRailFlag::HasHitRoadVehicle));
		dump('e', "AllowedOnNormalRail",         t->flags.Test(VehicleRailFlag::AllowedOnNormalRail));
		dump('q', "Reversed",                    t->flags.Test(VehicleRailFlag::Reversed));
		dump('s', "Stuck",                       t->flags.Test(VehicleRailFlag::Stuck));
		dump('L', "LeavingStation",              t->flags.Test(VehicleRailFlag::LeavingStation));
		dump('b', "BreakdownBraking",            t->flags.Test(VehicleRailFlag::BreakdownBraking));
		dump('p', "BreakdownPower",              t->flags.Test(VehicleRailFlag::BreakdownPower));
		dump('v', "BreakdownSpeed",              t->flags.Test(VehicleRailFlag::BreakdownSpeed));
		dump('z', "BreakdownStopped",            t->flags.Test(VehicleRailFlag::BreakdownStopped));
		dump('F', "NeedRepair",                  t->flags.Test(VehicleRailFlag::NeedRepair));
		dump('B', "BeyondPlatformEnd",           t->flags.Test(VehicleRailFlag::BeyondPlatformEnd));
		dump('Y', "NotYetInPlatform",            t->flags.Test(VehicleRailFlag::NotYetInPlatform));
		dump('A', "AdvanceInPlatform",           t->flags.Test(VehicleRailFlag::AdvanceInPlatform));
		dump('K', "ConsistBreakdown",            t->flags.Test(VehicleRailFlag::ConsistBreakdown));
		dump('J', "ConsistSpeedReduction",       t->flags.Test(VehicleRailFlag::ConsistSpeedReduction));
		dump('X', "PendingSpeedRestriction",     t->flags.Test(VehicleRailFlag::PendingSpeedRestriction));
		dump('c', "SpeedAdaptationExempt",       t->flags.Test(VehicleRailFlag::SpeedAdaptationExempt));
	}
	if (v->type == VehicleType::Road) {
		const RoadVehicle *rv = RoadVehicle::From(v);
		dump_header("rvf:", "road vehicle flags:");
		dump('L', "RVF_ON_LEVEL_CROSSING",             HasBit(rv->rvflags, RVF_ON_LEVEL_CROSSING));
	}
}

void Vehicle::DumpVehicleFlags(format_target &buffer, bool include_tile) const
{
	bool first_header = true;
	auto dump = [&](char c, const char *name, bool flag) {
		if (flag) buffer.push_back(c);
	};
	auto dump_header = [&](const char* header, const char *header_long) {
		if (first_header) {
			first_header = false;
		} else {
			buffer.append(", ");
		}
		buffer.append(header);
	};
	if (!this->IsGroundVehicle()) {
		buffer.format("st: {:X}", this->subtype);
		first_header = false;
	}
	DumpVehicleFlagsGeneric(this, dump, dump_header);
	if (this->type == VehicleType::Train) {
		const Train *t = Train::From(this);
		buffer.format(", trk: 0x{:02X}", (uint)t->track);
		if (t->reverse_distance > 0) buffer.format(", rev: {}", t->reverse_distance);
	} else if (this->type == VehicleType::Road) {
		const RoadVehicle *r = RoadVehicle::From(this);
		buffer.format(", rvs: {:X}, rvf: {:X}", r->state, r->frame);
	}
	if (include_tile) {
		buffer.append(", [");
		DumpTileInfo(buffer, this->tile);
		buffer.push_back(']');
		TileIndex vtile = TileVirtXY(this->x_pos, this->y_pos);
		if (this->tile != vtile) buffer.format(", VirtXYTile: {:X} ({} x {})", vtile, TileX(vtile), TileY(vtile));
	}
	if (this->cargo_payment) buffer.append(", CP");
}


void Vehicle::DumpVehicleFlagsMultiline(format_target &buffer, const char *base_indent, const char *extra_indent) const
{
	auto dump = [&](char c, const char *name, bool flag) {
		if (flag) buffer.format("{}{}{}\n", base_indent, extra_indent, name);
	};
	auto dump_header = [&](const char* header, const char *header_long) {
		buffer.format("{}{}\n", base_indent, header_long);
	};
	if (!this->IsGroundVehicle()) {
		buffer.format("{}subtype: {:X}\n", base_indent, this->subtype);
	}
	DumpVehicleFlagsGeneric(this, dump, dump_header);
	if (this->type == VehicleType::Train) {
		const Train *t = Train::From(this);
		buffer.format("{}track: 0x{:02X}\n", base_indent, (uint)t->track);
		if (t->reverse_distance > 0) buffer.format("{}reverse_distance: {}\n", base_indent, t->reverse_distance);
	} else if (this->type == VehicleType::Road) {
		const RoadVehicle *r = RoadVehicle::From(this);
		buffer.format("{}RV state: {:X}\n{}RV frame: {:X}\n", base_indent, r->state, base_indent, r->frame);
	}
	if (this->cargo_payment) buffer.format("{}cargo_payment present\n", base_indent);
}

void VehiclesYearlyLoop()
{
	for (Vehicle *v : Vehicle::IterateFrontOnly()) {
		if (v->IsPrimaryVehicle()) {
			/* show warning if vehicle is not generating enough income last 2 years (corresponds to a red icon in the vehicle list) */
			Money profit = v->GetDisplayProfitThisYear();
			if (v->economy_age >= VEHICLE_PROFIT_MIN_AGE && profit < 0) {
				if (_settings_client.gui.vehicle_income_warn && v->owner == _local_company) {
					AddVehicleAdviceNewsItem(AdviceType::VehicleUnprofitable,
						GetEncodedString(EconTime::UsingWallclockUnits() ? STR_NEWS_VEHICLE_UNPROFITABLE_PERIOD : STR_NEWS_VEHICLE_UNPROFITABLE_YEAR, v->index, profit),
						v->index);
				}
				AI::NewEvent(v->owner, new ScriptEventVehicleUnprofitable(v->index));
			}

			v->profit_last_year = v->profit_this_year;
			v->profit_lifetime += v->profit_this_year;
			v->profit_this_year = 0;
			SetWindowDirty(WindowClass::VehicleDetails, v->index);
		}
	}
	GroupStatistics::UpdateProfits();
	SetWindowClassesDirty(WindowClass::TrainList);
	SetWindowClassesDirty(WindowClass::TraceRestrictSlots);
	SetWindowClassesDirty(WindowClass::ShipList);
	SetWindowClassesDirty(WindowClass::RoadVehicleList);
	SetWindowClassesDirty(WindowClass::AircraftList);
}


/**
 * Can this station be used by the given engine type?
 * @param engine_type the type of vehicles to test
 * @param st the station to test for
 * @return true if and only if the vehicle of the type can use this station.
 * @note For road vehicles the Vehicle is needed to determine whether it can
 *       use the station. This function will return true for road vehicles
 *       when at least one of the facilities is available.
 */
bool CanVehicleUseStation(EngineID engine_type, const Station *st)
{
	const Engine *e = Engine::GetIfValid(engine_type);
	dbg_assert(e != nullptr);

	switch (e->type) {
		case VehicleType::Train:
			return st->facilities.Test(StationFacility::Train);

		case VehicleType::Road:
			/* For road vehicles we need the vehicle to know whether it can actually
			 * use the station, but if it doesn't have facilities for RVs it is
			 * certainly not possible that the station can be used. */
			return st->facilities.Any({StationFacility::BusStop, StationFacility::TruckStop});

		case VehicleType::Ship:
			return st->facilities.Test(StationFacility::Dock);

		case VehicleType::Aircraft:
			if (!st->facilities.Test(StationFacility::Airport)) return false;
			if (st->airport.type == AT_OILRIG && e->VehInfo<AircraftVehicleInfo>().subtype == AIR_HELICOPTER) return true;

			/* Aircraft of any air type may use any airport; the air type only affects
			 * surface looks and taxi speed, not whether a vehicle can dock. Physical
			 * requirements (runway for planes, apron/helipad for helicopters) still apply. */
			if (e->VehInfo<AircraftVehicleInfo>().subtype & AIR_CTOL) return st->airport.HasLandingRunway();

			return !st->airport.aprons.empty() ||
					(e->VehInfo<AircraftVehicleInfo>().subtype == AIR_HELICOPTER && (!st->airport.helipads.empty() || !st->airport.heliports.empty()));

		default:
			return false;
	}
}

/**
 * Can this station be used by the given vehicle?
 * @param v the vehicle to test
 * @param st the station to test for
 * @return true if and only if the vehicle can use this station.
 */
bool CanVehicleUseStation(const Vehicle *v, const Station *st)
{
	if (v->type == VehicleType::Road) return st->GetPrimaryRoadStop(RoadVehicle::From(v)) != nullptr;

	return CanVehicleUseStation(v->engine_type, st);
}

/**
 * Get reason string why this station can't be used by the given vehicle.
 * @param v The vehicle to test.
 * @param st The station to test for.
 * @return The string explaining why the vehicle cannot use the station.
 */
StringID GetVehicleCannotUseStationReason(const Vehicle *v, const Station *st)
{
	switch (v->type) {
		case VehicleType::Train:
			return STR_ERROR_NO_RAIL_STATION;

		case VehicleType::Road: {
			const RoadVehicle *rv = RoadVehicle::From(v);
			RoadStop *rs = st->GetPrimaryRoadStop(rv->IsBus() ? RoadStopType::Bus : RoadStopType::Truck);

			StringID err = rv->IsBus() ? STR_ERROR_NO_BUS_STATION : STR_ERROR_NO_TRUCK_STATION;

			for (; rs != nullptr; rs = rs->next) {
				/* Articulated vehicles cannot use bay road stops, only drive-through. Make sure the vehicle can actually use this bay stop */
				if (HasTileAnyRoadType(rs->RoadTile(), rv->compatible_roadtypes) && !rs->IsDeckStop() && IsBayRoadStopTile(rs->xy) && rv->HasArticulatedPart()) {
					err = STR_ERROR_NO_STOP_ARTICULATED_VEHICLE;
					continue;
				}

				/* Bay stop errors take precedence, but otherwise the vehicle may not be compatible with the roadtype/tramtype of this station tile.
				 * We give bay stop errors precedence because they are usually a bus sent to a tram station or vice versa. */
				if (!HasTileAnyRoadType(rs->RoadTile(), rv->compatible_roadtypes) && err != STR_ERROR_NO_STOP_ARTICULATED_VEHICLE) {
					err = RoadTypeIsRoad(rv->roadtype) ? STR_ERROR_NO_STOP_COMPATIBLE_ROAD_TYPE : STR_ERROR_NO_STOP_COMPATIBLE_TRAM_TYPE;
					continue;
				}
			}

			return err;
		}

		case VehicleType::Ship:
			return STR_ERROR_NO_DOCK;

		case VehicleType::Aircraft:
			if (!st->facilities.Test(StationFacility::Airport)) return STR_ERROR_NO_AIRPORT;
			if (v->GetEngine()->VehInfo<AircraftVehicleInfo>().subtype & AIR_CTOL) {
				return STR_ERROR_AIRPORT_NO_PLANES;
			} else {
				return STR_ERROR_AIRPORT_NO_HELICOPTERS;
			}

		default:
			return INVALID_STRING_ID;
	}
}

/**
 * Calculates the set of vehicles that will be affected by a given selection.
 * @param[in,out] set Set of affected vehicles.
 * @param v First vehicle of the selection.
 * @param num_vehicles Number of vehicles in the selection (not counting articulated parts).
 *   UINT8_MAX selects the entire physical consist, including vehicles before \a v.
 * @pre \a set must be empty.
 * @post \a set will contain the vehicles that will be refitted.
 */
void GetVehicleSet(VehicleSet &set, Vehicle *v, uint8_t num_vehicles)
{
	if (v->type == VehicleType::Train) {
		/* 'Everything' covers the whole physical chain; the primary may sit
		 * mid-chain, so the vehicles before the selection start must be included too. */
		if (num_vehicles == UINT8_MAX) v = v->First();

		Train *u = Train::From(v);
		/* Only include whole vehicles, so start at the first chain member of the
		 * unit. GetFirstEnginePart() cannot be used here: it answers through
		 * unit_main, and a reversed unit stores its base behind its articulated
		 * parts, so it would return a vehicle that sits after the clicked one.
		 * The walk below would then stop immediately, leaving the unit split. */
		u = u->GetUnitChainFront();

		/* Include num_vehicles vehicles, not counting articulated parts */
		for (; u != nullptr && num_vehicles > 0; num_vehicles--) {
			/* Stop at the end of this unit rather than at the first vehicle which
			 * is not an articulated part: the base of a reversed unit sits at the
			 * tail, so the flag marks a boundary in the middle of the unit. */
			Train *unit_last = u->GetUnitChainLast();
			for (;;) {
				/* Include current vehicle in the selection. */
				include(set, u->index);

				/* If the vehicle is multiheaded, add the other part too. */
				if (u->IsMultiheaded() && u->other_multiheaded_part != nullptr) include(set, u->other_multiheaded_part->index);

				const bool at_unit_end = (u == unit_last);
				u = u->Next();
				if (at_unit_end || u == nullptr) break;
			}
		}
	}
}

void DumpVehicleStats(struct format_target &buffer)
{
	struct vtypestats {
		uint count[2] = { 0, 0 };

		bool IsEmpty() const { return (count[0] | count[1]) == 0; }

		vtypestats &operator+=(const vtypestats &other)
		{
			this->count[0] += other.count[0];
			this->count[1] += other.count[1];
			return *this;
		}
	};
	struct cstats {
		VehicleTypeIndexArray<vtypestats, VehicleType::End> vstats{};
		vtypestats virt_train;
		vtypestats template_train;
	};
	std::map<Owner, cstats> cstatmap;

	std::array<uint, 8> sprite_seq_sizes{};

	for (const Vehicle *v : Vehicle::Iterate()) {
		cstats &cs = cstatmap[v->owner];
		vtypestats &vs = ((v->type == VehicleType::Train) && Train::From(v)->IsVirtual()) ? cs.virt_train : cs.vstats[v->type];
		vs.count[v->Previous() != nullptr ? 1 : 0]++;

		if (v->sprite_seq.count < sprite_seq_sizes.size()) sprite_seq_sizes[v->sprite_seq.count]++;
	}

	for (const TemplateVehicle *tv : TemplateVehicle::Iterate()) {
		cstats &cs = cstatmap[tv->owner];
		cs.template_train.count[tv->Prev() != nullptr ? 1 : 0]++;
	}

	auto print_stats = [&](const cstats &cs, bool show_non_company) {
		auto line = [&](const vtypestats &vs, const char *type) {
			if (vs.count[0] || vs.count[1]) {
				buffer.format("  {:10}: primary: {:5}, secondary: {:5}\n", type, vs.count[0], vs.count[1]);
			}
		};
		line(cs.vstats[VehicleType::Train], "train");
		line(cs.vstats[VehicleType::Road], "road");
		line(cs.vstats[VehicleType::Ship], "ship");
		line(cs.vstats[VehicleType::Aircraft], "aircraft");
		if (show_non_company) {
			line(cs.vstats[VehicleType::Effect], "effect");
			line(cs.vstats[VehicleType::Disaster], "disaster");
		}
		line(cs.virt_train, "virt train");
		line(cs.template_train, "tmpl train");
		buffer.push_back('\n');
	};

	cstats totals{};
	for (auto &it : cstatmap) {
		buffer.format("{}: ", it.first);
		AppendStringInPlace(buffer, STR_COMPANY_NAME, it.first);
		buffer.push_back('\n');
		print_stats(it.second, false);

		for (VehicleType vt = VehicleType::Begin; vt != VehicleType::End; vt++) {
			totals.vstats[vt] += it.second.vstats[vt];
		}
		totals.virt_train += it.second.virt_train;
		totals.template_train += it.second.template_train;
	}
	buffer.append("Totals\n");
	print_stats(totals, true);
	buffer.format("Total vehicles: {}\n", Vehicle::GetNumItems());

	buffer.append("Sprite seq sizes:\n");
	for (size_t i = 0; i < sprite_seq_sizes.size(); i++) {
		if (sprite_seq_sizes[i] > 0) buffer.format("  {}: {}\n", i, sprite_seq_sizes[i]);
	}
}

void AdjustVehicleStateTicksBase(StateTicksDelta delta)
{
	for (Vehicle *v : Vehicle::Iterate()) {
		if (v->timetable_start != 0) v->timetable_start += delta;
		if (v->last_loading_tick != 0) v->last_loading_tick += delta;
		if (v->external_return_tick != INVALID_STATE_TICKS) v->external_return_tick += delta;
		if (v->external_arrival_tick != INVALID_STATE_TICKS) v->external_arrival_tick += delta;
		if (v->external_departure_tick != INVALID_STATE_TICKS) v->external_departure_tick += delta;
		if (v->unbunch_state != nullptr) {
			if (v->unbunch_state->depot_unbunching_last_departure != INVALID_STATE_TICKS) v->unbunch_state->depot_unbunching_last_departure += delta;
			if (v->unbunch_state->depot_unbunching_next_departure != INVALID_STATE_TICKS) v->unbunch_state->depot_unbunching_next_departure += delta;
		}
		for (auto &it : v->dispatch_records) {
			it.second.dispatched += delta;
		}
	}

	for (OrderList *order_list : OrderList::Iterate()) {
		for (DispatchSchedule &ds : order_list->GetScheduledDispatchScheduleSet()) {
			ds.SetScheduledDispatchStartTick(ds.GetScheduledDispatchStartTick() + delta);
		}
	}

	for (OrderBackup *ob : OrderBackup::Iterate()) {
		for (auto &it : ob->dispatch_records) {
			it.second.dispatched += delta;
		}
	}
}

void ShiftVehicleDates(EconTime::DateDelta interval)
{
	for (Vehicle *v : Vehicle::Iterate()) {
		v->date_of_last_service = std::max<EconTime::Date>(v->date_of_last_service + interval, EconTime::Date{0});
	}
	/* date_of_last_service_newgrf is not updated here as it must stay stable
	 * for vehicles outside of a depot. */
}

/**
 * Calculates the maximum weight of the ground vehicle when loaded.
 * @return Weight in tonnes
 */
uint32_t Vehicle::GetDisplayMaxWeight() const
{
	uint32_t max_weight = 0;

	for (const Vehicle *u = this; u != nullptr; u = u->Next()) {
		max_weight += u->GetMaxWeight();
	}

	return max_weight;
}

/**
 * Calculates the minimum power-to-weight ratio using the maximum weight of the ground vehicle
 * @return power-to-weight ratio in 10ths of hp(I) per tonne
 */
uint32_t Vehicle::GetDisplayMinPowerToWeight() const
{
	uint32_t max_weight = GetDisplayMaxWeight();
	if (max_weight == 0) return 0;
	return GetGroundVehicleCache()->cached_power * 10u / max_weight;
}

/**
 * Checks if two vehicle chains have the same list of engines.
 * @param v1 First vehicle chain.
 * @param v2 Second vehicle chain.
 * @return True if same, false if different.
 */
bool VehiclesHaveSameEngineList(const Vehicle *v1, const Vehicle *v2)
{
	while (true) {
		if (v1 == nullptr && v2 == nullptr) return true;
		if (v1 == nullptr || v2 == nullptr) return false;
		if (v1->GetEngine() != v2->GetEngine()) return false;
		v1 = v1->GetNextVehicle();
		v2 = v2->GetNextVehicle();
	}
}

/**
 * Checks if two vehicles have the same list of orders.
 * @param v1 First vehicles.
 * @param v2 Second vehicles.
 * @param primary Compare home lists instead of active schedules.
 * @return True if same, false if different.
 */
bool VehiclesHaveSameOrderList(const Vehicle *v1, const Vehicle *v2, bool primary)
{
	const OrderList *orders1 = primary ? v1->GetPrimaryOrderList() : v1->orders;
	const OrderList *orders2 = primary ? v2->GetPrimaryOrderList() : v2->orders;
	const Order *o1 = orders1 == nullptr ? nullptr : orders1->GetOrderAt(0);
	const Order *o2 = orders2 == nullptr ? nullptr : orders2->GetOrderAt(0);
	while (true) {
		if (o1 == nullptr && o2 == nullptr) return true;
		if (o1 == nullptr || o2 == nullptr) return false;
		if (!o1->Equals(*o2)) return false;
		o1 = orders1->GetNextNoWrap(o1);
		o2 = orders2->GetNextNoWrap(o2);
	}
}

/** Vehicle sub-coordinate data for moving into a new tile. */
struct VehicleSubcoordData : Coord2D<uint8_t> {
	Direction dir = Direction::Invalid; ///< new direction.
};

/**
 * Table of subtile coordinates and direction for each combination of chosen track and tile enter direction.
 * Combinations that are not possible result in Direction::Invalid.
 */
static constexpr DiagDirectionIndexArray<TrackIndexArray<VehicleSubcoordData>> _vehicle_subcoord{{{
	{{{ // NE
		{{15, 8}, Direction::NE}, // TRACK_X
		{}, // TRACK_Y
		{}, // TRACK_UPPER
		{{15, 8}, Direction::E}, // TRACK_LOWER
		{{15, 7}, Direction::N}, // TRACK_LEFT
		{}, // TRACK_RIGHT
	}}},
	{{{ // SE
		{}, // TRACK_X
		{{8, 0}, Direction::SE}, // TRACK_Y
		{{7, 0}, Direction::E}, // TRACK_UPPER
		{}, // TRACK_LOWER
		{{8, 0}, Direction::S}, // TRACK_LEFT
		{}, // TRACK_RIGHT
	}}},
	{{{ // SW
		{{0, 8}, Direction::SW}, // TRACK_X
		{}, // TRACK_Y
		{{0, 7}, Direction::W}, // TRACK_UPPER
		{}, // TRACK_LOWER
		{}, // TRACK_LEFT
		{{0, 8}, Direction::S}, // TRACK_RIGHT
	}}},
	{{{ // NW
		{}, // TRACK_X
		{{8, 15}, Direction::NW}, // TRACK_Y
		{}, // TRACK_UPPER
		{{8, 15}, Direction::W}, // TRACK_LOWER
		{}, // TRACK_LEFT
		{{7, 15}, Direction::N}, // TRACK_RIGHT
	}}},
}}};

/**
 * Lookup new subposition coordinates and direction to use when entering a new tile, applying the subcoordinates to the vehicle position result.
 * @param gp new vehicle position result to apply subcoordinates to.
 * @param enterdir the enter direction for the tile.
 * @param track The chosen track for the tile.
 * @return the new vehicle direction.
 */
Direction VehicleEnterTileCoordinates(GetNewVehiclePosResult &gp, DiagDirection enterdir, Track track)
{
	const VehicleSubcoordData &b = _vehicle_subcoord[enterdir][track];
	gp.x = (gp.x & ~TILE_UNIT_MASK) | b.x;
	gp.y = (gp.y & ~TILE_UNIT_MASK) | b.y;
	return b.dir;
}
