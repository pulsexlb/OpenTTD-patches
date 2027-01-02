/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file train_cmd.cpp Handling of trains. */

#include "stdafx.h"
#include "depot_func.h"
#include "passenger_journey.h"
#include "depot_base.h"
#include <map>
#include <set>
#include <unordered_set>
#include "error.h"
#include "articulated_vehicles.h"
#include "command_func.h"
#include "pathfinder/yapf/yapf.hpp"
#include "news_func.h"
#include "company_func.h"
#include "newgrf_sound.h"
#include "newgrf_text.h"
#include "strings_func.h"
#include "viewport_func.h"
#include "vehicle_func.h"
#include "sound_func.h"
#include "ai/ai.hpp"
#include "game/game.hpp"
#include "newgrf_station.h"
#include "rail_platform_geometry.h"
#include "effectvehicle_func.h"
#include "network/network.h"
#include "network/network_sync.h"
#include "core/random_func.hpp"
#include "company_base.h"
#include "group.h"
#include "newgrf.h"
#include "roadveh_transport.h"
#include "infrastructure_func.h"
#include "order_backup.h"
#include "zoom_func.h"
#include "newgrf_debug.h"
#include "framerate_type.h"
#include "tracerestrict.h"
#include "tracerestrict_overtaking.h"
#include "tracerestrict_early_route.h"
#include "tbtr_template_vehicle_func.h"
#include "autoreplace_func.h"
#include "engine_func.h"
#include "bridge_signal_map.h"
#include "tunnelbridge.h"
#include "scope_info.h"
#include "scope.h"
#include "core/checksum_func.hpp"
static void AdvanceWagonsAfterCouple(Train *v);
static void MoveTrainToPosition(Train *v, int x, int y, Trackdir facing = INVALID_TRACKDIR);
static bool RepairVehicleTrackBit(Train *w, const Train *hint);
static void RespaceVehicleTo(Train *v, const Train *target, int offset);
static bool ChainOnRail(Train *head);
static bool TryTrainCouple(Train *v, Train *u, const std::function<bool()> &commit_footprint = {});
static void AdoptCoupleWaitingSchedule(Train *v, Train *u);
void FollowPassengerScheduleAfterRejoin(VehicleID previous, const Train *successor);
static bool CheckTrainCollision(Train *moving_front);
static void TrialReverseChainOrder(Train *head);
#include "debug_dbg_assert.h"
#include "debug_settings.h"
#include "train_settings.h"
#include "train_speed_adaptation.h"
#include "event_logs.h"
#include "misc_cmd.h"
#include "tile_cmd.h"
#include "train_cmd.h"
#include "train_prefetch.h"
#include "waypoint_func.h"
#include "vehicle_cmd.h"
#include "tbtr_template_vehicle_cmd.h"
#include "script/api/script_event_types.hpp"
#include "3rdparty/cpp-btree/btree_map.h"
#include "3rdparty/robin_hood/robin_hood.h"

#include "widgets/vehicle_widget.h"

#include "table/strings.h"
#include "table/train_cmd.h"

static Train *GetClaimedCoupleTarget(const Train *moving);

#include "buried_rail_depot.h"
#include "underground_reservation.h"
#include "underground_rail.h"
#include "debug_port/train_data.h"
#include "underground_detector.h"
#include "safeguards.h"

extern btree::btree_multimap<VehicleID, PendingSpeedRestrictionChange> _pending_speed_restriction_change_map;

enum {
	REALISTIC_BRAKING_MIN_SPEED = 5,
};

enum ChooseTrainTrackLookAheadStateFlags {
	CTTLASF_STOP_FOUND       = 0,         ///< Stopping destination found
	CTTLASF_REVERSE_FOUND    = 1,         ///< Reverse destination found
	CTTLASF_NO_RES_VEH_TILE  = 2,         ///< Do not reserve the vehicle tile
};

struct ChooseTrainTrackLookAheadState {
	uint          order_items_start = 0;  ///< Order items start for VehicleOrderSaver
	uint16_t      flags = 0;              ///< Flags
	DestinationID reverse_dest = 0;       ///< Reverse station ID when CTTLASF_REVERSE_FOUND is set
};

/** Flags for ChooseTrainTrack */
enum ChooseTrainTrackFlags {
	CTTF_NONE                   = 0,      ///< No flags
	CTTF_FORCE_RES              = 0x01,   ///< Force a reservation to be made
	CTTF_MARK_STUCK             = 0x02,   ///< The train has to be marked as stuck when needed
	CTTF_NON_LOOKAHEAD          = 0x04,   ///< Any lookahead should not be used, if necessary reset the lookahead state
	CTTF_NO_LOOKAHEAD_VALIDATE  = 0x08,   ///< Don't validate the lookahead state as it has already been done
};
DECLARE_ENUM_AS_BIT_SET(ChooseTrainTrackFlags)

/** Result flags for ChooseTrainTrack */
enum ChooseTrainTrackResultFlags {
	CTTRF_NONE                  = 0,      ///< No flags
	CTTRF_RESERVATION_MADE      = 0x01,   ///< A reservation was made
	CTTRF_REVERSE_AT_SIGNAL     = 0x02,   ///< Reverse at signal
};
DECLARE_ENUM_AS_BIT_SET(ChooseTrainTrackResultFlags)

struct ChooseTrainTrackResult {
	Track track;
	ChooseTrainTrackResultFlags ctt_flags;
};

btree::btree_map<SignalSpeedKey, SignalSpeedValue> _signal_speeds;

static void TryLongReserveChooseTrainTrackFromReservationEnd(Train *v, bool no_reserve_vehicle_tile = false, bool passed_signal = false);
static ChooseTrainTrackResult ChooseTrainTrack(Train *v, TileIndex tile, DiagDirection enterdir, TrackBits tracks, ChooseTrainTrackFlags flags, ChooseTrainTrackLookAheadState lookahead_state = {});
static bool TrainApproachingLineEnd(Train *moving_front, bool signal, bool reverse);
static bool TrainCheckIfLineEnds(Train *moving_front, bool reverse, bool retry_pbs);
static bool TrainCanLeaveTile(const Train *moving_front);
static inline bool CheckCompatibleRail(const Train *v, TileIndex tile, DiagDirection enterdir, bool check_railtype);
int ReversingDistanceTargetSpeed(const Train *v);
bool TrainController(Train *v, Vehicle *nomove, bool reverse = true); // Also used in vehicle_sl.cpp.
static TileIndex TrainApproachingCrossingTile(const Train *v);
static void CheckIfTrainNeedsService(Train *v);
static void CheckNextTrainTile(Train *moving_front);
static bool IsHoldingForCouple(const Train *train);
static void TrainEnterStation(Train *v, StationID station);
static void ReverseTrainDirection(Train *consist, bool during_split = false);
static void UnreserveBridgeTunnelTile(TileIndex tile);
static bool CheckTrainStayInWormHolePathReserve(Train *consist, Train *moving_front, TileIndex tile, bool approaching = false);
static bool AllLayeredSurfaceStepsBlocked(const Train *consist, TileIndex from, TileIndex to);

static constexpr uint16_t SPEED_ADAPTATION_MIN_SPEED = 50;

/** Return the scaled date ticks by which the speed restriction
 *  at the current position of the train is going to be invalid */
static StateTicks GetSpeedRestrictionTimeout(const Train *t)
{
	if (t->cur_speed < SPEED_ADAPTATION_MIN_SPEED) return _state_ticks;
	const int64_t look_ahead_distance = Clamp(t->cur_speed / 16, 4, 12); // In tiles, varying between 4 and 12 depending on current speed

	/* This assumes travel along the X or Y map axis, not diagonally. See GetAdvanceDistance, GetAdvanceSpeed. */
	const int64_t ticks_per_tile = (192 * 16 * 4 / 3) / t->cur_speed;

	const int64_t ticks = ticks_per_tile * look_ahead_distance;

	return _state_ticks + ticks;
}

/** Removes all speed restrictions from all signals */
void ClearAllSignalSpeedRestrictions()
{
	_signal_speeds.clear();
}

void AdjustAllSignalSpeedRestrictionTickValues(StateTicksDelta delta)
{
	for (auto &it : _signal_speeds) {
		it.second.time_stamp += delta;
	}
}

/** Removes all speed restrictions which have passed their timeout from all signals */
void ClearOutOfDateSignalSpeedRestrictions()
{
	for (auto key_value_pair = _signal_speeds.begin(); key_value_pair != _signal_speeds.end(); ) {
		if (key_value_pair->second.IsOutOfDate()) {
			key_value_pair = _signal_speeds.erase(key_value_pair);
		} else {
			++key_value_pair;
		}
	}
}

inline void ClearLookAheadIfInvalid(Train *v)
{
	if (v->lookahead != nullptr && !ValidateLookAhead(v)) v->lookahead.reset();
}

/** Initial x subtile coordinate of rail vehicles for each direction. */
static constexpr DiagDirectionIndexArray<uint8_t> _vehicle_initial_x_fract{10, 8, 4,  8};
/** Initial y subtile coordinate of rail vehicles for each direction. */
static constexpr DiagDirectionIndexArray<uint8_t> _vehicle_initial_y_fract{ 8, 4, 8, 10};

/** @copydoc IsValidImageIndex */
template <>
bool IsValidImageIndex<VehicleType::Train>(uint8_t image_index)
{
	return image_index < lengthof(_engine_sprite_base);
}


/**
 * Return the cargo weight multiplier to use for a rail vehicle
 * @param cargo Cargo type to get multiplier for
 * @return Cargo weight multiplier
 */
uint8_t FreightWagonMult(CargoType cargo)
{
	if (!CargoSpec::Get(cargo)->is_freight) return 1;
	return _settings_game.vehicle.freight_trains;
}

/** Checks if lengths of all rail vehicles are valid. If not, shows an error message. */
void CheckTrainsLengths()
{
	/* Temporarily disabled: NewGRF callback-evaluated cached_veh_length can
	 * differ by 1 pixel between continuous play and post-load recalculation,
	 * causing false positive "length invalid" warnings for Primary != First
	 * trains. Re-enable once the evaluation timing is fully consistent. */
	return;

	bool first = true;

	for (const Train *v : Train::IterateFrontOnly()) {
		if (!v->vehstatus.Test(VehState::Crashed) && !v->IsVirtual()) {
			for (const Train *u = v->GetMovingFront(), *w = v->GetMovingNext(); w != nullptr; u = w, w = w->GetMovingNext()) {
				if (u->track != TRACK_BIT_DEPOT) {
					if ((w->track != TRACK_BIT_DEPOT &&
							std::max(abs(u->x_pos - w->x_pos), abs(u->y_pos - w->y_pos)) != u->CalcNextVehicleOffset()) ||
							(w->track == TRACK_BIT_DEPOT && TicksToLeaveDepot(u) <= 0)) {
						ShowErrorMessage(GetEncodedString(STR_BROKEN_VEHICLE_LENGTH, v->index, v->owner), {}, WarningLevel::Critical);

						if (!_networking && first) {
							first = false;
							Command<Commands::Pause>::Post(PauseMode::Error, true);
						}
						/* Break so we warn only once for each train. */
						break;
					}
				}
			}
		}
	}
}

/**
 * Checks the breakdown flags (VehicleRailFlags 9-12) and sets the correct value in the first vehicle of the consist.
 * This function is generally only called to check if a flag may be cleared.
 * @param v the front engine
 * @param flags bitmask of the flags to check.
 */
void CheckBreakdownFlags(Train *v)
{
	dbg_assert(v->IsPrimaryVehicle());
	/* clear the flags we're gonna check first, we'll set them again later (if applicable) */
	v->flags.Reset(VehicleRailFlag::BreakdownBraking);
	v->flags.Reset(VehicleRailFlagsIsBroken);

	for (const Train *w = v->First(); w != nullptr; w = w->Next()) {
		if (w->IsEngine() || w->IsMultiheaded()) {
			if (w->breakdown_ctr == 2) {
				v->flags.Set(VehicleRailFlag::BreakdownBraking);
			} else if (w->breakdown_ctr == 1) {
				switch (w->breakdown_type) {
					case BREAKDOWN_CRITICAL:
					case BREAKDOWN_RV_CRASH:
					case BREAKDOWN_EM_STOP:
						v->flags.Set(VehicleRailFlag::BreakdownStopped);
						break;

					case BREAKDOWN_LOW_SPEED:
						v->flags.Set(VehicleRailFlag::BreakdownSpeed);
						break;

					case BREAKDOWN_LOW_POWER:
						v->flags.Set(VehicleRailFlag::BreakdownPower);
						break;
				}
			}
		}
	}
}

/**
 * Recompute the breakdown bookkeeping of a resulting consist part.
 *
 * #VehicleRailFlag::ConsistBreakdown is set wherever a breakdown starts
 * (Vehicle::HandleBreakdown) and gates the whole breakdown handling in
 * TrainLocoHandler, and the stop/speed/power flags are only ever recomputed by
 * #CheckBreakdownFlags, which is reached only from Vehicle::HandleBreakdown.
 * Consist surgery (see #SplitOrders) moves vehicles -- and the primary that
 * carries all of this -- between the two parts, so both have to be recomputed
 * for each part afterwards. Without it the part that keeps a broken engine never
 * processes the breakdown (gate unset, so the counter and the breakdown delay
 * are never advanced and BreakdownBraking is never cleared), while the part that
 * lost it keeps a stale BreakdownSpeed and is displayed as broken down.
 *
 * @param part The primary vehicle of the resulting part.
 */
static void RefreshConsistBreakdownState(Train *part)
{
	bool broken = false;
	for (Train *w = part->First(); w != nullptr; w = w->Next()) {
		if (w->breakdown_ctr != 0 && (w->IsEngine() || w->IsMultiheaded())) {
			broken = true;
			break;
		}
	}
	part->flags.Set(VehicleRailFlag::ConsistBreakdown, broken);
	if (part->IsPrimaryVehicle()) CheckBreakdownFlags(part);
}

uint16_t GetTrainVehicleMaxSpeed(const Train *u, const RailVehicleInfo &rvi_u, const Train *front)
{
	const uint16_t base_speed = GetVehicleProperty(u, PROP_TRAIN_SPEED, rvi_u.max_speed);
	uint16_t speed = base_speed;
	if (u->flags.Test(VehicleRailFlag::NeedRepair) && front->IsFrontEngine()) {
		for (uint i = 0; i < u->critical_breakdown_count; i++) {
			speed = std::min<uint16_t>(speed - (speed / (front->tcache.cached_num_engines + 2)) + 1, speed);
		}
	}

	/* clamp speed to be no less than lower of 5mph and 1/8 of base speed */
	speed = std::max<uint16_t>(speed, std::min<uint16_t>(5, (base_speed + 7) >> 3));

	if (u->flags.Test(VehicleRailFlag::HasHitRoadVehicle) && front->IsFrontEngine()) {
		speed = std::min<uint16_t>(speed, 30);
	}
	return speed;
}

/**
 * Recalculates the cached stuff of a train. Should be called each time a vehicle is added
 * to/removed from the chain, and when the game is loaded.
 * Note: this needs to be called too for 'wagon chains' (in the depot, without an engine)
 * @param allowed_changes Stuff that is allowed to change.
 */
	bool Train::CanConsistChange(ConsistChangeFlags allowed_changes) const
{
	for (const Train *u = this; u != nullptr; u = u->Next()) {
		const Engine *e_u = u->GetEngine();
		const RailVehicleInfo *rvi_u = RailVehInfo(u->engine_type);

		if (!allowed_changes.Test(ConsistChangeFlag::Capacity)) {
			/* Verify capacity hasn't changed. */
			if (e_u->DetermineCapacity(u) != u->cargo_cap) return false;
		}

		if (!allowed_changes.Test(ConsistChangeFlag::Length)) {
			/* Verify length hasn't changed. */
			uint16_t veh_len = CALLBACK_FAILED;
			if (e_u->GetGRF() != nullptr && e_u->GetGRF()->grf_version >= 8) {
				/* Use callback 36 */
				veh_len = GetVehicleProperty(u, PROP_TRAIN_SHORTEN_FACTOR, CALLBACK_FAILED);

				if (veh_len != CALLBACK_FAILED && veh_len >= VEHICLE_LENGTH) {
					ErrorUnknownCallbackResult(e_u->GetGRFID(), CBID_VEHICLE_LENGTH, veh_len);
				}
			} else if (e_u->info.callback_mask.Test(VehicleCallbackMask::Length)) {
				/* Use callback 11 */
				veh_len = GetVehicleCallback(CBID_VEHICLE_LENGTH, 0, 0, u->engine_type, u);
			}
			if (veh_len == CALLBACK_FAILED) veh_len = rvi_u->shorten_factor;
			veh_len = VEHICLE_LENGTH - Clamp(veh_len, 0, VEHICLE_LENGTH - 1);

			if (veh_len != u->gcache.cached_veh_length) return false;
		}
	}
	return true;
}

static void RecoverLegacyEmptyArticulatedCapacity(Train *head)
{
	/* PXP unit-main saves through v4 can contain an empty three-part wagon
	 * with a stale capacity on its end spacer instead of its middle part. The
	 * unit references themselves are valid. Recover only the exact 0,0,C ->
	 * 0,C,0 permutation, using the unchanged GRF, after callback caches have
	 * been rebuilt. Do not generalise this into permission to change capacity
	 * on load: occupied units, changed totals and other layouts must still
	 * report the native NewGRF error. No cargo is moved or discarded here. */
	for (Train *base = head; base != nullptr; base = base->Next()) {
		if (!base->IsWagon() || base->IsArticulatedPart() || base->IsMultiheaded() ||
				!base->HasUnitMain() || base->GetUnitMain() != base || !base->IsDrivingBackwards()) continue;
		Train *middle = base->Next();
		Train *end = middle == nullptr ? nullptr : middle->Next();
		if (middle == nullptr || end == nullptr || base->GetUnitChainFront() != base || base->GetUnitChainLast() != end) continue;
		if (!middle->IsArticulatedPart() || !end->IsArticulatedPart()) continue;
		bool uniform_empty = true;
		for (const Train *part : {base, middle, end}) {
			if (part->GetUnitMain() != base || part->engine_type != base->engine_type ||
					part->cargo_type != base->cargo_type || part->cargo_subtype != base->cargo_subtype ||
					part->cargo.TotalCount() != 0) uniform_empty = false;
		}
		if (!uniform_empty || base->cargo_cap != 0 || middle->cargo_cap != 0 || end->cargo_cap == 0) continue;
		const GRFConfig *config = GetGRFConfig(base->GetGRFID());
		if (config == nullptr || config->status != GRFStatus::Activated || config->flags.Test(GRFConfigFlag::Compatible)) continue;
		const Engine *engine = base->GetEngine();
		const uint16_t expected_middle = engine->DetermineCapacity(middle);
		if (engine->DetermineCapacity(base) != 0 || engine->DetermineCapacity(end) != 0 || expected_middle != end->cargo_cap) continue;
		middle->cargo_cap = expected_middle;
		end->cargo_cap = 0;
		std::swap(middle->refit_cap, end->refit_cap);
		Debug(sl, 1, "Recovered empty articulated capacity permutation for unit {} ({} passengers/cargo units)", base->index, expected_middle);
	}
}

void Train::ConsistChanged(ConsistChangeFlags allowed_changes)
{
	/* Formation changes invalidate only the plan, never the owned PBS path.
	 * Save/load length reconstruction must preserve a joining client's plan. */
	if (allowed_changes.Test(ConsistChangeFlag::Length) && allowed_changes.Test(ConsistChangeFlag::Capacity)) this->early_route.clear();
	uint16_t max_speed = UINT16_MAX;

	dbg_assert(this->IsFreeWagon() || this->Primary()->IsPrimaryVehicle() || this->IsPrimaryVehicle());

	const RailVehicleInfo *rvi_v = RailVehInfo(this->engine_type);
	EngineID first_engine = this->IsFrontEngine() ? this->engine_type : EngineID::Invalid();
	if (first_engine == EngineID::Invalid()) {
		/* In a reversed/part-first chain the consist's front engine (the
		 * primary) may sit at the tail. Wagons before it still need the front
		 * engine for wagon-override/livery resolution, otherwise NewGRF
		 * intermediate vehicles lose their custom sprites. */
		const Train *prim = Train::From(this->Primary());
		if (prim != nullptr && prim->IsEngine()) first_engine = prim->engine_type;
	}
	this->gcache.cached_total_length = 0;
	this->compatible_railtypes = {};
	this->tcache.cached_num_engines = 0;

	bool train_can_tilt = true;
	bool speed_varies_by_railtype = false;
	int16_t min_curve_speed_mod = INT16_MAX;

	const bool driving_backwards = this->vehicle_flags.Test(VehicleFlag::DrivingBackwards);

	Direction normalised_direction = Direction::Invalid;
	if (allowed_changes.Test(ConsistChangeFlag::DepotDirection)) {
		normalised_direction = DiagDirToDir(this->GetDepotFacing());
		if (driving_backwards) normalised_direction = ReverseDir(normalised_direction);
	}

	/* Track the first member in the direction of travel for each unit.
	 * Include implicit main vehicles and use the head's direction throughout:
	 * the individual driving flags are not normalised yet. */
	robin_hood::unordered_flat_map<const Vehicle *, const Train *> unit_starts;
	std::vector<EngineID> block_engines;
	size_t pos = 0;
	for (const Train *f = this; f != nullptr; f = f->Next(), ++pos) {
		if (driving_backwards) {
			unit_starts[f->GetUnitMain()] = f;
		} else {
			unit_starts.emplace(f->GetUnitMain(), f);
		}

		/* Resolve each dual-headed span once. Either half can come first.
		 * Overlapping spans keep the first matching engine in chain order. */
		if (!f->IsMultiheaded() || !f->IsEngine() || f->other_multiheaded_part == nullptr) continue;
		const Train *r = f->other_multiheaded_part;
		if (r->First() != this) continue;

		size_t rear = 0;
		const Train *w = this;
		while (w != nullptr && w != r) {
			w = w->Next();
			++rear;
		}
		if (w == nullptr) continue;
		const auto [start, end] = std::minmax(pos, rear);
		if (block_engines.size() <= end) block_engines.resize(end + 1, EngineID::Invalid());
		for (size_t i = start; i <= end; ++i) {
			if (block_engines[i] == EngineID::Invalid()) block_engines[i] = f->engine_type;
		}
	}

	pos = 0;
	for (Train *u = this; u != nullptr; u = u->Next(), ++pos) {
		const RailVehicleInfo *rvi_u = RailVehInfo(u->engine_type);

		u->vehicle_flags.Set(VehicleFlag::DrivingBackwards, driving_backwards);

		/* Set TCF_MOVING_UNIT_START flags according to movement direction. */
		const bool unit_start = (!u->HasUnitMain() || u->IsMultiheaded()) ?
				!u->IsArticulatedPart() : unit_starts.at(u->GetUnitMain()) == u;
		u->tcache.cached_tflags = unit_start ? TCF_MOVING_UNIT_START : TCF_NONE;

		/* Normalise direction of all train parts. */
		if (allowed_changes.Test(ConsistChangeFlag::DepotDirection)) {
			u->direction = normalised_direction;
		}

		/* Check the this->first cache. */
		dbg_assert_msg(u->First() == this, "u: {}, this: {}",
				VehicleInfoDumper(u), VehicleInfoDumper(this));

		/* update the 'first engine' */
		EngineID veh_first_engine = first_engine;
		if (pos < block_engines.size() && block_engines[pos] != EngineID::Invalid()) veh_first_engine = block_engines[pos];
		if (u->IsArticulatedPart()) {
			const Train *main = Train::From(u->GetUnitMain());
			if (main != nullptr && main != u && main->IsEngine()) veh_first_engine = main->engine_type;
		}
		u->gcache.first_engine = (this == u && u->IsEngine()) ? EngineID::Invalid() : veh_first_engine;

		u->railtypes = rvi_u->railtypes;

		if (u->IsEngine()) first_engine = u->engine_type;

		/* Set user defined data to its default value */
		u->tcache.user_def_data = rvi_u->user_def_data;
		this->InvalidateNewGRFCache();
		u->InvalidateNewGRFCache();
	}

	for (Train *u = this; u != nullptr; u = u->Next()) {
		/* Update user defined data (must be done before other properties) */
		u->tcache.user_def_data = GetVehicleProperty(u, PROP_TRAIN_USER_DATA, u->tcache.user_def_data);
		this->InvalidateNewGRFCache();
		u->InvalidateNewGRFCache();

		if (!u->IsArticulatedPart()) {
			if (u->IsEngine() || u->IsMultiheaded()) {
				this->tcache.cached_num_engines++;
			}
		}
	}

	if (allowed_changes.Test(ConsistChangeFlag::RecoverLegacyEmptyCapacity)) RecoverLegacyEmptyArticulatedCapacity(this);

	Vehicle *last_vis_effect = this;
	bool capacity_changed = false;
	for (Train *u = this; u != nullptr; u = u->Next()) {
		const Engine *e_u = u->GetEngine();
		const RailVehicleInfo &rvi_u = e_u->VehInfo<RailVehicleInfo>();

		if (!e_u->info.misc_flags.Test(EngineMiscFlag::RailTilts)) train_can_tilt = false;
		if (e_u->callbacks_used & SGCU_CB36_SPEED_RAILTYPE) speed_varies_by_railtype = true;
		min_curve_speed_mod = std::min(min_curve_speed_mod, u->GetCurveSpeedModifier());

		/* Cache wagon override sprite group. nullptr is returned if there is none */
		u->tcache.cached_override = GetWagonOverrideSpriteSet(u->engine_type, u->cargo_type, u->gcache.first_engine);

		/* Reset colour map */
		u->colourmap = PAL_NONE;

		/* Update powered-wagon-status and visual effect */
		u->UpdateVisualEffect(true);
		ClrBit(u->vcache.cached_veh_flags, VCF_LAST_VISUAL_EFFECT);
		if (!(HasBit(u->vcache.cached_vis_effect, VE_ADVANCED_EFFECT) && GB(u->vcache.cached_vis_effect, 0, VE_ADVANCED_EFFECT) == 0 /* VisualEffectSpawnModel::None */)) last_vis_effect = u;

		if (rvi_v->pow_wag_power != 0 && rvi_u.railveh_type == RailVehicleType::Wagon &&
				UsesWagonOverride(u) && !HasBit(u->vcache.cached_vis_effect, VE_DISABLE_WAGON_POWER)) {
			/* wagon is powered */
			u->flags.Set(VehicleRailFlag::PoweredWagon); // cache 'powered' status
		} else {
			u->flags.Reset(VehicleRailFlag::PoweredWagon);
		}

		if (!u->IsArticulatedPart()) {
			/* Do not count powered wagons for the compatible railtypes, as wagons always
			   have railtype normal */
			if (rvi_u.power > 0) {
				this->compatible_railtypes.Set(GetAllPoweredRailTypes(u->railtypes));
			}

			/* Some electric engines can be allowed to run on normal rail. It happens to all
			 * existing electric engines when elrails are disabled and then re-enabled */
			if (u->flags.Test(VehicleRailFlag::AllowedOnNormalRail)) {
				u->railtypes.Set(RAILTYPE_RAIL);
				u->compatible_railtypes.Set(RAILTYPE_RAIL);
			}

			/* max speed is the minimum of the speed limits of all vehicles in the consist */
			if ((rvi_u.railveh_type != RailVehicleType::Wagon || _settings_game.vehicle.wagon_speed_limits) && !UsesWagonOverride(u)) {
				uint16_t speed = GetTrainVehicleMaxSpeed(u, rvi_u, this);
				if (speed != 0) max_speed = std::min(speed, max_speed);
			}
		}

		uint16_t new_cap = e_u->DetermineCapacity(u);
		if (allowed_changes.Test(ConsistChangeFlag::Capacity)) {
			/* Layout trials may update caches, but must never discard cargo. */
			if (!allowed_changes.Test(ConsistChangeFlag::CheckOnly)) {
				if (u->cargo.TotalCount() > new_cap) u->cargo.Truncate(u->cargo.TotalCount() - new_cap);
				u->refit_cap = std::min(new_cap, u->refit_cap);
				if (u->cargo_cap != new_cap) capacity_changed = true;
				u->cargo_cap = new_cap;
			}
		} else {
			/* Verify capacity hasn't changed. */
			if (new_cap != u->cargo_cap) ShowNewGrfVehicleError(u->engine_type, STR_NEWGRF_BROKEN, STR_NEWGRF_BROKEN_CAPACITY, GRFBug::VehCapacity, true);
		}
		u->vcache.cached_cargo_age_period = GetVehicleProperty(u, PROP_TRAIN_CARGO_AGE_PERIOD, e_u->info.cargo_age_period);

		/* check the vehicle length (callback) */
		uint16_t veh_len = CALLBACK_FAILED;
		if (e_u->GetGRF() != nullptr && e_u->GetGRF()->grf_version >= 8) {
			/* Use callback 36 */
			veh_len = GetVehicleProperty(u, PROP_TRAIN_SHORTEN_FACTOR, CALLBACK_FAILED);

			if (veh_len != CALLBACK_FAILED && veh_len >= VEHICLE_LENGTH) {
				ErrorUnknownCallbackResult(e_u->GetGRFID(), CBID_VEHICLE_LENGTH, veh_len);
			}
		} else if (e_u->info.callback_mask.Test(VehicleCallbackMask::Length)) {
			/* Use callback 11 */
			veh_len = GetVehicleCallback(CBID_VEHICLE_LENGTH, 0, 0, u->engine_type, u);
		}
		if (veh_len == CALLBACK_FAILED) veh_len = rvi_u.shorten_factor;
		veh_len = VEHICLE_LENGTH - Clamp(veh_len, 0, VEHICLE_LENGTH - 1);

		if (allowed_changes.Test(ConsistChangeFlag::Length)) {
			/* Update vehicle length. */
			u->gcache.cached_veh_length = veh_len;
		} else {
			/* Verify length hasn't changed. */
			if (veh_len != u->gcache.cached_veh_length) VehicleLengthChanged(u);
		}

		this->gcache.cached_total_length += u->gcache.cached_veh_length;
		this->InvalidateNewGRFCache();
		u->InvalidateNewGRFCache();
	}
	SetBit(last_vis_effect->vcache.cached_veh_flags, VCF_LAST_VISUAL_EFFECT);

	/* store consist weight/max speed in cache */
	this->vcache.cached_max_speed = max_speed;
	this->tcache.cached_tflags |= (train_can_tilt ? TCF_TILT : TCF_NONE) | (speed_varies_by_railtype ? TCF_SPD_RAILTYPE : TCF_NONE);
	this->tcache.cached_curve_speed_mod = min_curve_speed_mod;
	this->tcache.cached_max_curve_speed = this->GetCurveSpeedLimit();

	/* Restrict speed when the end of the chain that currently leads has no
	 * driving cab. With Primary != First the chain head can be a wagon, so
	 * forward-driven trains need this check as much as reversed ones. */
	{
		const Train *leader = driving_backwards ? this->Last() : this->First();
		if (!leader->CanLeadTrain()) {
			this->tcache.cached_tflags |= TCF_NO_DRIVING_CAB;
		}
	}

	extern std::array<RailTypes, 3> _railtypes_acceleration_type_masks;
	uint8_t accel_type = 3;
	for (uint8_t i = 0; i < 3; i++) {
		if (_railtypes_acceleration_type_masks[i].All(this->compatible_railtypes)) {
			accel_type = i;
			break;
		}
	}
	this->tcache.SetCachedAccelType(accel_type);

	/* recalculate cached weights and power too (we do this *after* the rest, so it is known which wagons are powered and need extra weight added) */
	this->CargoChanged();

	if (capacity_changed) {
		/* Runtime consist surgery changed passenger capacity without a command clear. */
		if (this->Primary() != nullptr) PassengerSeatInventory::InvalidateVehicle(this->Primary()->index);
		PassengerSeatInventory::InvalidateVehicle(this->index);
	}

	this->UpdateAcceleration();
	if (this->IsFrontEngine()) {
		if (!HasBit(this->subtype, GVSF_VIRTUAL)) SetWindowDirty(WindowClass::VehicleDetails, this->index);
		InvalidateWindowData(WindowClass::VehicleRefit, this->index, VIWD_CONSIST_CHANGED);
		InvalidateWindowData(WindowClass::VehicleOrders, this->index, VIWD_CONSIST_CHANGED);
		InvalidateNewGRFInspectWindow(GrfSpecFeature::Trains, this->index.base());

		/* If the consist is changed while in a depot, the vehicle view window must be invalidated to update the availability of refitting. */
		InvalidateWindowData(WindowClass::VehicleView, this->index, VIWD_CONSIST_CHANGED);
	}
	this->BroadcastConsistCaches();
}

/**
 * Broadcast the consist-level caches to every vehicle of the chain. They
 * are computed on the chain head, but any vehicle (e.g. a primary vehicle
 * that is not the chain head) may read its own copies at any time.
 */
void Train::BroadcastConsistCaches()
{
	for (Train *u = this->Next(); u != nullptr; u = u->Next()) {
		u->compatible_railtypes = this->compatible_railtypes;
		u->vcache.cached_max_speed = this->vcache.cached_max_speed;
		u->gcache.cached_weight = this->gcache.cached_weight;
		u->gcache.cached_max_te = this->gcache.cached_max_te;
		u->gcache.cached_axle_resistance = this->gcache.cached_axle_resistance;
		u->gcache.cached_max_track_speed = this->gcache.cached_max_track_speed;
		u->gcache.cached_power = this->gcache.cached_power;
		u->gcache.cached_air_drag = this->gcache.cached_air_drag;
		u->gcache.cached_total_length = this->gcache.cached_total_length;
		u->acceleration = this->acceleration;
		/* cached_tflags also carries the per-vehicle TCF_MOVING_UNIT_START bit, which
		 * ConsistChanged() computed for every vehicle individually right before this
		 * broadcast. Keep each vehicle's own value and only take the consist-wide bits
		 * (tilt, railtype speed, driving cab, acceleration type) from the head; copying
		 * the head's tflags wholesale wipes the unit starts of every other vehicle,
		 * which makes station servicing treat the whole chain as one articulated unit. */
		u->tcache.cached_tflags = static_cast<TrainCacheFlags>(
				(u->tcache.cached_tflags & TCF_MOVING_UNIT_START) |
				(this->tcache.cached_tflags & ~TCF_MOVING_UNIT_START));
		u->tcache.cached_num_engines = this->tcache.cached_num_engines;
		u->tcache.cached_centre_mass = this->tcache.cached_centre_mass;
		u->tcache.cached_braking_length = this->tcache.cached_braking_length;
		u->tcache.cached_deceleration = this->tcache.cached_deceleration;
		u->tcache.cached_uncapped_decel = this->tcache.cached_uncapped_decel;
		u->tcache.cached_curve_speed_mod = this->tcache.cached_curve_speed_mod;
		u->tcache.cached_max_curve_speed = this->tcache.cached_max_curve_speed;
	}
}

/** Distance in movement steps from the entry of a screen-horizontal or screen-vertical track piece. */
int GetTrainStraightTrackOffset(Direction dir, int x_pos, int y_pos)
{
	const int x = x_pos & TILE_UNIT_MASK;
	const int y = y_pos & TILE_UNIT_MASK;
	switch (dir) {
		case Direction::N: return (23 - x - y) / 2;
		case Direction::E: return (8 - x + y) / 2;
		case Direction::S: return (x + y - 7) / 2;
		case Direction::W: return (8 - y + x) / 2;
		default: NOT_REACHED();
	}
}

/** Distance ahead of the vehicle nose to the exit edge of its current track piece. */
int GetTileMarginInFrontOfTrain(const Train *v, int x_pos, int y_pos, Direction vdir)
{
	uint8_t rounding = v->IsDrivingBackwards() ? 0 : 1;
	if (IsDiagonalDirection(vdir)) {
		DiagDirection dir = DirToDiagDir(vdir);
		int offset = ((DiagDirToAxis(dir) == Axis::X) ? x_pos : y_pos) & 0xF;
		return ((dir == DiagDirection::SE || dir == DiagDirection::SW) ? TILE_SIZE - 1 - offset : offset) - ((v->gcache.cached_veh_length + rounding) / 2);
	} else {
		return TILE_SIZE / 2 - 1 - GetTrainStraightTrackOffset(vdir, x_pos, y_pos) - (v->gcache.cached_veh_length + rounding) / 2;
	}
}

int GetTileMarginInFrontOfTrain(const Train *v, int x_pos, int y_pos)
{
	return GetTileMarginInFrontOfTrain(v, x_pos, y_pos, v->GetMovingDirection());
}

/**
 * Get the stop location of (the center) of the front vehicle of a train at
 * a platform of a station.
 *
 * See also wrapper without x_pos, y_pos in train.h
 *
 * @param station_id     the ID of the station where we're stopping
 * @param tile           the tile where the vehicle currently is
 * @param v              the vehicle to get the stop location of
 * @param update_train_state whether the state of the train v may be changed
 * @param station_ahead  'return' the amount of 1/16th tiles in front of the train
 * @param station_length 'return' the station length in 1/16th tiles
 * @return the location, calculated from the begin of the station to stop at.
 */
/** Select the stop mode from the order being evaluated; geometry belongs to First(). */
static OrderStopLocation GetTrainOrderStopLocation(const Order &order, DestinationID dest)
{
	if (order.IsType(OT_GOTO_STATION) && order.GetDestination() == dest) return order.GetStopLocation();
	if (order.IsType(OT_LOADING_ADVANCE) && order.GetDestination() == dest) return OrderStopLocation::Through;
	if (order.IsType(OT_GOTO_WAYPOINT) && order.GetDestination() == dest) return OrderStopLocation::FarEnd;
	return OrderStopLocation::Middle;
}

int GetTrainStopLocation(StationID station_id, TileIndex tile, Train *v, bool update_train_state, int *station_ahead, int *station_length, Trackdir td)
{
	Train *front = v->First();
	const int piece_length = IsDiagonalRailStationTile(tile) ? TILE_SIZE / 2 : TILE_SIZE;
	if (IsRailWaypoint(tile)) {
		*station_ahead = *station_length = TILE_SIZE;
	} else {
		const RailPlatformPosition position{tile, td == INVALID_TRACKDIR ? v->GetVehicleTrackdir() : td};
		*station_ahead = GetRailPlatformLengthAhead(position);
		*station_length = *station_ahead + GetRailPlatformLengthAhead(position.Reverse()) - piece_length;
	}

	/* Default to the middle of the station for stations stops that are not in
	 * the order list like intermediate stations when non-stop is disabled */
	OrderStopLocation osl = GetTrainOrderStopLocation(v->Primary()->current_order, station_id);
	int overhang = front->gcache.cached_total_length - *station_length;
	int adjust = 0;
	if (osl == OrderStopLocation::Through && overhang > 0) {
		for (Train *u = front; u != nullptr; u = u->Next()) {
			/* Passengers may not be through-loaded */
			if (u->cargo_cap > 0 && IsCargoInClass(u->cargo_type, CargoClass::Passengers)) {
				osl = OrderStopLocation::FarEnd;
				break;
			}
		}
	}
	if (osl == OrderStopLocation::Through && overhang > 0) {
		/* The train is longer than the station, and we can run through the station to load/unload */
		bool advance_beyond_platform_end = false;
		if (update_train_state) {
			/* Only advance beyond platform end if there is at least one vehicle with capacity in the active part of the train.
			 * This avoids the entire train being beyond the platform end. */
			for (Train *u = v; u != nullptr; u = u->GetMovingNext()) {
				if (u->cargo_cap != 0) {
					advance_beyond_platform_end = true;
					break;
				}
			}
		}
		for (Train *u = v; u != nullptr; u = u->GetMovingNext()) {
			if (advance_beyond_platform_end && overhang > 0 && !u->flags.Test(VehicleRailFlag::BeyondPlatformEnd) && u->IsMovingUnitStart()) {
				bool skip = true;
				Train *part = u;
				do {
					if (part->cargo_cap != 0) {
						skip = false;
						break;
					}
					part = part->GetMovingNext();
				} while (part != nullptr && !part->IsMovingUnitStart());
				if (skip) {
					/* Skip the whole unit. */
					part = u;
					do {
						part->flags.Set(VehicleRailFlag::BeyondPlatformEnd);
						part = part->GetMovingNext();
					} while (part != nullptr && !part->IsMovingUnitStart());
				}
			}
			if (u->flags.Test(VehicleRailFlag::BeyondPlatformEnd)) {
				overhang -= u->gcache.cached_veh_length;
				adjust += u->gcache.cached_veh_length;
			} else {
				break;
			}
		}
		for (Train *u = v->GetMovingFront(); u != v; u = u->GetMovingNext()) overhang -= u->gcache.cached_veh_length; // only advance until rear of train is in platform
		if (overhang < 0) adjust += overhang;
	} else if (overhang >= 0) {
		/* The train is longer than the station, make it stop at the far end of the platform */
		osl = OrderStopLocation::FarEnd;
	}

	/* The stop location of the FRONT! of the train */
	int stop;
	switch (osl) {
		default: NOT_REACHED();

		case OrderStopLocation::NearEnd:
			stop = front->gcache.cached_total_length;
			break;

		case OrderStopLocation::Middle:
			stop = *station_length - (*station_length - front->gcache.cached_total_length) / 2;
			break;

		case OrderStopLocation::FarEnd:
		case OrderStopLocation::Through:
			stop = *station_length;
			break;
	}

	/* Subtract half the front vehicle length of the train so we get the real
	 * stop location of the train. */
	uint8_t rounding = v->IsDrivingBackwards() ? 2 : 1;
	int result = stop - ((v->gcache.cached_veh_length + rounding) / 2) + adjust;

	if (osl == OrderStopLocation::Through && v != v->GetMovingFront()) {
		/* Check front of train for obstructions */

		Train *moving_front = v->GetMovingFront();

		if (TrainCanLeaveTile(moving_front)) {
			/* Determine the non-diagonal direction in which we will exit this tile */
			DiagDirection dir = VehicleExitDir(moving_front->GetMovingDirection(), moving_front->track);
			/* Calculate next tile */
			TileIndex next_tile = moving_front->tile + TileOffsByDiagDir(dir);

			/* Determine the track status on the next tile */
			TrackdirBits trackdirbits = GetTileTrackdirBits(next_tile, TransportType::Rail, 0, ReverseDiagDir(dir)) & DiagdirReachesTrackdirs(dir);

			/* mask unreachable track bits if we are forbidden to do 90deg turns */
			TrackBits bits = TrackdirBitsToTrackBits(trackdirbits);
			if (_settings_game.pf.forbid_90_deg) {
				bits &= ~TrackCrossesTracks(FindFirstTrack(moving_front->track));
			}

			if (bits == TRACK_BIT_NONE || !CheckCompatibleRail(front, next_tile, dir, true) || IsRailDepotTile(next_tile) ||
					(KillFirstBit(trackdirbits) == TRACKDIR_BIT_NONE && HasOnewaySignalBlockingTrackdir(next_tile, FindFirstTrackdir(trackdirbits)))) {
				/* next tile is an effective dead end */
				int current_platform_remaining = *station_ahead - piece_length + GetTileMarginInFrontOfTrain(v);
				uint8_t rounding = v->IsDrivingBackwards() ? 2 : 1;
				int limit = GetTileMarginInFrontOfTrain(moving_front) + (*station_length - current_platform_remaining) - ((v->gcache.cached_veh_length + rounding) / 2);
				result = std::min(limit, result);
			}
		}
	}

	return result;
}


/**
 * Computes train speed limit caused by curves
 * @return imposed speed limit
 */
uint16_t Train::GetCurveSpeedLimit() const
{
	dbg_assert(this->First() == this);

	static const int absolute_max_speed = UINT16_MAX;
	int max_speed = absolute_max_speed;

	if (_settings_game.vehicle.train_acceleration_model == AccelerationModel::Original) return max_speed;

	int curvecount[2] = {0, 0};

	/* first find the curve speed limit */
	int numcurve = 0;
	int sum = 0;
	int pos = 0;
	int lastpos = -1;
	for (const Train *u = this; u->Next() != nullptr; u = u->Next(), pos += u->gcache.cached_veh_length) {
		Direction this_dir = u->direction;
		Direction next_dir = u->Next()->direction;

		DirDiff dirdiff = DirDifference(this_dir, next_dir);
		if (dirdiff == DirDiff::Same) continue;

		if (dirdiff == DirDiff::Left45) curvecount[0]++;
		if (dirdiff == DirDiff::Right45) curvecount[1]++;
		if (dirdiff == DirDiff::Left45 || dirdiff == DirDiff::Right45) {
			if (lastpos != -1) {
				numcurve++;
				sum += pos - lastpos;
				if (pos - lastpos <= static_cast<int>(VEHICLE_LENGTH) && max_speed > 88) {
					max_speed = 88;
				}
			}
			lastpos = pos;
		}

		/* if we have a 90 degree turn, fix the speed limit to 60 */
		if (dirdiff == DirDiff::Left90 || dirdiff == DirDiff::Right90) {
			max_speed = 61;
		}
	}

	if (numcurve > 0 && max_speed > 88) {
		if (curvecount[0] == 1 && curvecount[1] == 1) {
			max_speed = absolute_max_speed;
		} else {
			sum = CeilDiv(sum, VEHICLE_LENGTH);
			sum /= numcurve;
			max_speed = 232 - (13 - Clamp(sum, 1, 12)) * (13 - Clamp(sum, 1, 12));
		}
	}

	if (max_speed != absolute_max_speed) {
		/* Apply the current railtype's curve speed advantage */
		const RailTypeInfo *rti = GetRailTypeInfo(this->GetRunningRailType());
		max_speed += (max_speed / 2) * rti->curve_speed;

		if (this->tcache.cached_tflags & TCF_TILT) {
			/* Apply max_speed bonus of 20% for a tilting train */
			max_speed += max_speed / 5;
		}

		/* Apply max_speed modifier (cached value is fixed-point binary with 8 fractional bits)
		 * and clamp the result to an acceptable range. */
		max_speed += (max_speed * this->tcache.cached_curve_speed_mod) / 256;
		max_speed = Clamp(max_speed, 2, absolute_max_speed);
	}

	return static_cast<uint16_t>(max_speed);
}

void AdvanceOrderIndex(const Vehicle *v, VehicleOrderID &index)
{
	int depth = 0;

	do {
		/* Wrap around. */
		if (index >= v->GetNumOrders()) index = 0;

		const Order *order = v->GetOrder(index);
		dbg_assert(order != nullptr);

		switch (order->GetType()) {
			case OT_GOTO_DEPOT:
				/* Skip service in depot orders when the train doesn't need service. */
				if ((order->GetDepotOrderType().Test(OrderDepotTypeFlag::Service)) && !v->NeedsServicing()) break;
				[[fallthrough]];
			case OT_GOTO_STATION:
			case OT_GOTO_WAYPOINT:
				return;
			case OT_CONDITIONAL: {
				VehicleOrderID next = ProcessConditionalOrder(order, v, PCO_DRY_RUN);
				if (next != INVALID_VEH_ORDER_ID) {
					depth++;
					index = next;
					/* Don't increment next, so no break here. */
					continue;
				}
				break;
			}
			default:
				break;
		}
		/* Don't increment inside the while because otherwise conditional
		 * orders can lead to an infinite loop. */
		++index;
		depth++;
	} while (depth < v->GetNumOrders());

	/* Wrap around. */
	if (index >= v->GetNumOrders()) index = 0;
}

/** Platform position selected by the order before adjusting for the leading part. */
static int GetOrderedPlatformStop(const Train *v, const Order *order, int station_length, DestinationID dest)
{
	/* Lookahead may already be evaluating a later order. */
	OrderStopLocation osl = GetTrainOrderStopLocation(*order, dest);
	const Train *front = v->First();

	int overhang = front->gcache.cached_total_length - station_length;
	int adjust = 0;
	if (osl == OrderStopLocation::Through && overhang > 0) {
		for (const Train *u = front; u != nullptr; u = u->Next()) {
			/* Passengers may not be through-loaded */
			if (u->cargo_cap > 0 && IsCargoInClass(u->cargo_type, CargoClass::Passengers)) {
				osl = OrderStopLocation::FarEnd;
				break;
			}
		}
	}
	if (osl == OrderStopLocation::Through && overhang > 0) {
		/* The train is longer than the station, and we can run through the station to load/unload */
		const Train *moving_front = v->GetMovingFront();

		/* Check whether the train has already reached the platform and set VehicleRailFlag::BeyondPlatformEnd on the front part */
		if (moving_front->flags.Test(VehicleRailFlag::BeyondPlatformEnd)) {
			/* Compute how much of the train should stop beyond the station, using already set flags */
			int beyond = 0;
			for (const Train *u = moving_front; u != nullptr && u->flags.Test(VehicleRailFlag::BeyondPlatformEnd); u = u->GetMovingNext()) {
				beyond += u->gcache.cached_veh_length;
			}
			/* Adjust for the remaining amount of train being less than the station length */
			int overshoot = station_length - std::min(front->gcache.cached_total_length - beyond, station_length);
			adjust = beyond - overshoot;
		} else {
			/* Train hasn't reached the platform yet, or no advancing has occurred, use predictive mode */
			for (const Train *u = moving_front; u != nullptr; u = u->GetMovingNext()) {
				if (overhang > 0 && u->IsMovingUnitStart()) {
					bool skip = true;
					const Train *part = u;
					do {
						if (part->cargo_cap != 0) {
							skip = false;
							break;
						}
						part = part->GetMovingNext();
					} while (part != nullptr && !part->IsMovingUnitStart());
					if (skip) {
						/* Skip the whole unit. */
						part = u;
						do {
							overhang -= part->gcache.cached_veh_length;
							adjust += part->gcache.cached_veh_length;
							part = part->GetMovingNext();
						} while (part != nullptr && !part->IsMovingUnitStart());
						continue;
					}
				}
				break;
			}
			if (overhang < 0) adjust += overhang;
		}
	} else if (overhang >= 0) {
		/* The train is longer than the station, make it stop at the far end of the platform */
		osl = OrderStopLocation::FarEnd;
	}

	int stop;
	switch (osl) {
		default: NOT_REACHED();

		case OrderStopLocation::NearEnd:
			stop = front->gcache.cached_total_length;
			break;

		case OrderStopLocation::Middle:
			stop = station_length - (station_length - front->gcache.cached_total_length) / 2;
			break;

		case OrderStopLocation::FarEnd:
		case OrderStopLocation::Through:
			stop = station_length;
			break;
	}

	return stop + adjust;
}

int PredictStationStoppingLocation(const Train *v, const Order *order, int station_length, DestinationID dest)
{
	int stop = GetOrderedPlatformStop(v, order, station_length, dest);

	/* Preserve the existing advisory target for ordinary, unit-first stock.
	 * Part-first/rear-first or extended-length fronts need the upstream centre
	 * correction to avoid overshooting the actual platform stop. Applying it
	 * to ordinary stock changes arrival/exit reservation timing and can make
	 * a stopping train reverse towards a detour instead of its forward exit. */
	const Train *moving_front = v->GetMovingFront();
	if (moving_front->IsArticulatedPart() || moving_front->IsRearDualheaded() ||
			moving_front->gcache.cached_veh_length > VEHICLE_LENGTH) {
		uint8_t rounding = moving_front->IsDrivingBackwards() ? 2 : 1;
		stop -= (moving_front->gcache.cached_veh_length + rounding) / 2;
	}

	/* Only the advisory target needs the extra pixel when reversing. */
	return stop - (v->IsDrivingBackwards() ? 1 : 0);
}

TrainDecelerationStats::TrainDecelerationStats(const Train *t, int z_pos)
{
	this->deceleration_x2 = 2 * t->tcache.cached_deceleration;
	this->uncapped_deceleration_x2 = 2 * t->tcache.cached_uncapped_decel;
	this->z_pos = z_pos;
	this->t = t;
}

static int64_t GetRealisticBrakingDistanceForSpeed(const TrainDecelerationStats &stats, int start_speed, int end_speed, int z_delta)
{
	/* v^2 = u^2 + 2as */

	auto sqr = [](int64_t speed) -> int64_t { return speed * speed; };

	int64_t ke_delta = sqr(start_speed) - sqr(end_speed);

	int64_t dist = ke_delta / stats.deceleration_x2;

	if (z_delta < 0 && _settings_game.vehicle.train_acceleration_model != AccelerationModel::Original) {
		/* descending */
		/* (5/18) is due to KE being in km/h derived units instead of m/s */
		int64_t slope_dist = (ke_delta - (z_delta * ((400 * 5) / 18) * _settings_game.vehicle.train_slope_steepness)) / stats.uncapped_deceleration_x2;
		dist = std::max<int64_t>(dist, slope_dist);
	}
	return dist;
}

static int GetRealisticBrakingSpeedForDistance(const TrainDecelerationStats &stats, int distance, int end_speed, int z_delta)
{
	/* v^2 = u^2 + 2as */

	auto sqr = [](int64_t speed) -> int64_t { return speed * speed; };

	int64_t target_ke = sqr(end_speed);
	int64_t speed_sqr = target_ke + ((int64_t)stats.deceleration_x2 * (int64_t)distance);

	if (speed_sqr <= REALISTIC_BRAKING_MIN_SPEED * REALISTIC_BRAKING_MIN_SPEED) return REALISTIC_BRAKING_MIN_SPEED;

	if (z_delta < 0 && _settings_game.vehicle.train_acceleration_model != AccelerationModel::Original) {
		/* descending */
		/* (5/18) is due to KE being in km/h derived units instead of m/s */
		int64_t sloped_ke = target_ke + (z_delta * ((400 * 5) / 18) * _settings_game.vehicle.train_slope_steepness);
		int64_t slope_speed_sqr = sloped_ke + ((int64_t)stats.uncapped_deceleration_x2 * (int64_t)distance);
		if (slope_speed_sqr < speed_sqr &&
				_settings_game.vehicle.train_acceleration_model == AccelerationModel::Realistic && stats.t->GetAccelerationType() != VehicleAccelerationModel::Maglev) {
			/* calculate speed at which braking would be sufficient */

			uint weight = stats.t->gcache.cached_weight;
			int64_t power_w = (stats.t->gcache.cached_power * 746ll) + (stats.t->tcache.cached_braking_length * (int64_t)RBC_BRAKE_POWER_PER_LENGTH);
			int64_t min_braking_force = (stats.t->tcache.cached_braking_length * (int64_t)RBC_BRAKE_FORCE_PER_LENGTH) + stats.t->gcache.cached_axle_resistance + (weight * 16);

			/* F = (7/8) * (F_min + ((power_w * 18) / (5 * v)))
			 * v^2 = sloped_ke + F * s / (4 * m)
			 * let k = sloped_ke + ((7 * F_min * s) / (8 * 4 * m))
			 * v^3 - k * v - (7 * 18 * power_w * s) / (5 * 8 * 4 * m) = 0
			 * v^3 + p * v + q = 0
			 *   where: p = -k
			 *          q = -(7 * 18 * power_w * s) / (5 * 8 * 4 * m)
			 *
			 * v = cbrt(-q / 2 + sqrt((q^2 / 4) - (k^3 / 27))) + cbrt(-q / 2 - sqrt((q^2 / 4) - (k^3 / 27)))
			 * let r = - q / 2 = (7 * 9 * power_w * s) / (5 * 8 * 4 * m)
			 * let l = k / 3
			 * v = cbrt(r + sqrt(r^2 - l^3)) + cbrt(r - sqrt(r^2 - l^3))
			 */
			int64_t l = (sloped_ke + ((7 * min_braking_force * (int64_t)distance) / (8 * weight))) / 3;
			int64_t r = (7 * 9 * power_w * (int64_t)distance) / (160 * weight);
			int64_t sqrt_factor = (r * r) - (l * l * l);
			if (sqrt_factor >= 0) {
				int64_t part = (int64_t)IntSqrt64(sqrt_factor);
				int32_t v_calc = IntCbrt(r + part);
				int cb2 = r - part;
				if (cb2 > 0) {
					v_calc += IntCbrt(cb2);
				} else if (cb2 < 0) {
					v_calc -= IntCbrt(-cb2);
				}
				int64_t v_calc_sq = sqr(v_calc);
				if (v_calc_sq < speed_sqr && v_calc_sq > slope_speed_sqr) {
					return std::max((int)REALISTIC_BRAKING_MIN_SPEED, v_calc);
				}
			}
		}
		speed_sqr = std::min<int64_t>(speed_sqr, slope_speed_sqr);
	}
	if (speed_sqr <= REALISTIC_BRAKING_MIN_SPEED * REALISTIC_BRAKING_MIN_SPEED) return REALISTIC_BRAKING_MIN_SPEED;
	if (speed_sqr > UINT_MAX) speed_sqr = UINT_MAX;

	return IntSqrt((uint) speed_sqr);
}

void LimitSpeedFromLookAhead(int &max_speed, const TrainDecelerationStats &stats, int current_position, int position, int end_speed, int z_delta)
{
	if (position <= current_position) {
		max_speed = std::min(max_speed, std::max(15, end_speed));
	} else if (end_speed < max_speed) {
		int64_t distance = GetRealisticBrakingDistanceForSpeed(stats, max_speed, end_speed, z_delta);
		if (distance + current_position > position) {
			/* Speed is too fast, we would overshoot */
			if (z_delta < 0 && (position - current_position) < stats.t->gcache.cached_total_length) {
				int effective_length = std::min<int>(stats.t->gcache.cached_total_length, stats.t->tcache.cached_centre_mass * 2);
				if ((position - current_position) < effective_length) {
					/* Reduce z delta near target to compensate for target z not taking into account that z varies across the whole train */
					z_delta = (z_delta * (position - current_position)) / effective_length;
				}
			}
			max_speed = std::min(max_speed, GetRealisticBrakingSpeedForDistance(stats, position - current_position, end_speed, z_delta));
		}
	}
}

static void ApplyLookAheadItem(const Train *v, const TrainReservationLookAheadItem &item, int &max_speed, int &advisory_max_speed,
		VehicleOrderID &current_order_index, const Order *&order, StationID &last_station_visited, const TrainDecelerationStats &stats, int current_position)
{
	auto limit_speed = [&](int position, int end_speed, int z) {
		LimitSpeedFromLookAhead(max_speed, stats, current_position, position, end_speed, z - stats.z_pos);
		advisory_max_speed = std::min(advisory_max_speed, max_speed);
	};
	auto limit_advisory_speed = [&](int position, int end_speed, int z) {
		LimitSpeedFromLookAhead(advisory_max_speed, stats, current_position, position, end_speed, z - stats.z_pos);
	};

	switch (item.type) {
		case TRLIT_STATION: {
			const StationID st = static_cast<StationID>(item.data_id);
			if (order->ShouldStopAtStation(last_station_visited, st, Waypoint::GetIfValid(st) != nullptr) || TrainShouldStopAtCoupleCheckpoint(v, st)) {
				limit_advisory_speed(item.start + PredictStationStoppingLocation(v, order, item.end - item.start, st), 0, item.z_pos);
				last_station_visited = st;
			} else if (order->IsType(OT_GOTO_WAYPOINT) && order->GetDestination() == st && order->GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) {
				limit_advisory_speed(item.start + v->gcache.cached_total_length, 0, item.z_pos);
				if (order->IsWaitTimetabled()) last_station_visited = st;
			}
			if (order->IsBaseStationOrder() && order->GetDestination() == st && v->GetNumOrders() > 0) {
				current_order_index++;
				AdvanceOrderIndex(v, current_order_index);
				order = v->GetOrder(current_order_index);
				uint16_t order_max_speed = order->GetMaxSpeed();
				if (order_max_speed < UINT16_MAX) limit_advisory_speed(item.start, order_max_speed, item.z_pos);
			}
			break;
		}

		case TRLIT_REVERSE:
			limit_advisory_speed(item.start + v->gcache.cached_total_length, 0, item.z_pos);
			break;

		case TRLIT_TRACK_SPEED:
			limit_speed(item.start, item.data_id, item.z_pos);
			break;

		case TRLIT_SPEED_RESTRICTION:
			if (item.data_id > 0) limit_advisory_speed(item.start, item.data_id, item.z_pos);
			break;

		case TRLIT_SIGNAL:
			if (_settings_game.vehicle.realistic_braking_aspect_limited == TRBALM_ON &&
					(v->lookahead->lookahead_end_position == item.start || v->lookahead->lookahead_end_position == item.start + 1)) {
				limit_advisory_speed(item.start, 0, item.z_pos);
			}
			break;

		case TRLIT_CURVE_SPEED:
			if (_settings_game.vehicle.train_acceleration_model != AccelerationModel::Original) limit_speed(item.start, item.data_id, item.z_pos);
			break;

		case TRLIT_SPEED_ADAPTATION:
			break;
	}
}

static int CoupleJointOffset(uint8_t front_len, uint8_t back_len, bool front_driving_backwards);

static void AdvanceLookAheadPosition(Train *v)
{
	v->lookahead->current_position++;
	if (v->lookahead->zpos_refresh_remaining > 0) v->lookahead->zpos_refresh_remaining--;

	if (v->lookahead->current_position > v->lookahead->reservation_end_position + 8 && v->track != TRACK_BIT_DEPOT) {
		/* Beyond end of lookahead, delete it, it will be recreated later with a new reservation */
		v->lookahead.reset();
		return;
	}

	if (unlikely(v->lookahead->current_position >= (1 << 30))) {
		/* Prevent signed overflow by rebasing all position values */
		const int32_t old_position = v->lookahead->current_position;
		v->lookahead->current_position = 0;
		v->lookahead->reservation_end_position -= old_position;
		v->lookahead->lookahead_end_position -= old_position;
		v->lookahead->next_extend_position -= old_position;
		for (TrainReservationLookAheadItem &item : v->lookahead->items) {
			item.start -= old_position;
			item.end -= old_position;
		}
		for (TrainReservationLookAheadCurve &curve : v->lookahead->curves) {
			curve.position -= old_position;
		}
	}

	while (!v->lookahead->items.empty() && v->lookahead->items.front().end < v->lookahead->current_position) {
		if (v->lookahead->items.front().type == TRLIT_STATION) {
			int trim_position = v->lookahead->current_position - 4;
			for (const Train *u = v->GetMovingFront(); u != nullptr; u = u->GetMovingNext()) {
				if (u->flags.Test(VehicleRailFlag::BeyondPlatformEnd)) {
					trim_position -= u->gcache.cached_veh_length;
				} else {
					break;
				}
			}
			if (v->lookahead->items.front().end >= trim_position) break;
		}
		v->lookahead->items.pop_front();
	}

	if (v->lookahead->current_position == v->lookahead->next_extend_position) {
		SetTrainReservationLookaheadEnd(v);

		/* This may clear the lookahead if it has become invalid */
		TryLongReserveChooseTrainTrackFromReservationEnd(v, true);
		if (v->lookahead == nullptr) return;

		v->lookahead->SetNextExtendPositionIfUnset();
	}
}

/** Maximum speeds for train that is broken down or approaching line end */
static const uint16_t _breakdown_speeds[16] = {
	225, 210, 195, 180, 165, 150, 135, 120, 105, 90, 75, 60, 45, 30, 15, 15
};

/** Resolve a layered station or through route from a native reservation boundary. */
static std::vector<UndergroundRouteStep> GetBuriedRouteFromBoundary(const Train *train, TileIndex tile, Trackdir td, TileIndex mouth)
{
	auto route = UndergroundStationApproach(train, tile, td);
	if (!route.empty()) return route;
	if (!CanUseUndergroundEntrance(train, mouth)) return {};
	const TileIndex exit = PlanUndergroundExit(train, mouth, route);
	if (exit == INVALID_TILE) return {};
	AddUndergroundPortalSteps(route, mouth, exit);
	return route;
}

static constexpr uint RESERVATION_RETRY_TICKS = 16;

/* Use the order carrier's identity even when the leading vehicle is a wagon. */
#define DebugBuriedTrain(train, level, format_string, ...) do { \
	if (GetDebugLevel(DebugLevelID::buried) >= (level)) { \
		const Train *buried_primary = (train)->Primary(); \
		DebugIntl(DebugLevelID::buried, level, FMT_STRING("unit={} company={} veh={} " format_string), \
				buried_primary->unitnumber, buried_primary->owner, buried_primary->index __VA_OPT__(,) __VA_ARGS__); \
	} \
} while (false)

/** Sample repeated waits without storing or changing any simulation state. */
static bool SampleBuriedWait(const Train *primary)
{
	return primary->tick_counter % 128 == 0;
}

static void DebugBuriedPortalWait(const Train *front, std::string_view reason, TileIndex mouth, TileIndex surface, Trackdir td)
{
	if (GetDebugLevel(DebugLevelID::buried) < 2) return;
	const Train *primary = front->Primary();
	if (!SampleBuriedWait(primary)) return;
	DebugBuriedTrain(primary, 2, "buried-rail: portal wait reason={} portal={} surface={} at=({},{},{}) td={} order={} destination={} wait_counter={}",
			reason, mouth, surface, front->x_pos, front->y_pos, front->z_pos, static_cast<int>(td),
			static_cast<int>(primary->current_order.GetType()), primary->current_order.GetDestination().base(), primary->wait_counter);
}

/** A native tunnel block is a head flag, with or without simulated signals.
 * A stale single-ended flag from an earlier path attempt or an older save
 * must not block an adjacent layered exit forever. Only clear it when no
 * train is on either end/inside and no reservation owner can be resolved. */
static bool TryClearOrphanedNativeTunnelReservation(TileIndex tile)
{
	if (!IsRailTunnelBridgeTile(tile) || !IsTunnel(tile) || !HasTunnelReservation(tile)) return false;
	const TileIndex other = GetOtherTunnelBridgeEnd(tile);
	if (HasTunnelReservation(other)) return false;

	const TrackBits reserved = GetTunnelBridgeReservationTrackBits(tile);
	if (reserved == TRACK_BIT_NONE) return false;
	const Track track = FindFirstTrack(reserved);

	for (const Train *part : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (!part->IsVirtualOrCarried()) return false;
	}
	for (const Train *part : VehiclesOnTile<VehicleType::Train>(other)) {
		if (!part->IsVirtualOrCarried()) return false;
	}
	for (const Train *part : Train::Iterate()) {
		if ((part->track & TRACK_BIT_WORMHOLE) && (part->tile == tile || part->tile == other)) return false;
	}
	if (GetTrainForReservation(tile, track) != nullptr) return false;

	UnreserveRailTrack(tile, track);
	return true;
}

/** Travel allowed between retries, in map movement units. */
static int ReservationRetryMargin(const Train *train)
{
	return TILE_SIZE + 2 * RESERVATION_RETRY_TICKS * Train::GetAdvanceSpeed(train->cur_speed) / 192;
}

/** The nose can already overhang the tile containing the vehicle centre.
 * Keep that signed offset when adding the lengths of the following pieces. */
static int BuriedTrackMargin(const Train *front, const UndergroundRouteStep &step)
{
	return std::min(GetTileMarginInFrontOfTrain(front), ExtraplanarTrackLength(step) - 1);
}

/** A signal on the same map tile at another depth, or facing the other way,
 * conveys no information about this directed route. */
static std::optional<uint8_t> BuriedSignalStyle(const UndergroundRouteStep &step)
{
	return ExtraplanarSignalStyle(step);
}

static void MarkBuriedExitSignalsDirty(VehicleID owner)
{
	if (!_underground_rail_view) return;
	const auto claim = GetExtraplanarReservations().Claims().find(owner);
	if (claim != GetExtraplanarReservations().Claims().end()) {
		MarkPreviousBuriedSignalsDirty(claim->second.route, claim->second.first, claim->second.end);
	}
}

/** Match the physical portal on the route, including its height. The same
 * tile and direction can also occur on a track below the entrance. */
static bool MatchesBuriedEntrance(const UndergroundRouteStep &step, TileIndex mouth, Trackdir approach)
{
	return step.tile == mouth && IsBuriedPortal(step) &&
			TrackdirToExitdir(step.direction) == TrackdirToExitdir(approach);
}

static void AddBuriedLookAheadSignal(TrainReservationLookAhead &ahead, const UndergroundRouteStep &step, int position, uint8_t style)
{
	uint16_t flags = GetSignalLookAheadFlags(style);
	SetBit(flags, TRSLAI_BURIED);
	/* Buried combined heads currently show shunt until a normal aspect is proved. */
	if (HasBit(flags, TRSLAI_COMBINED)) SetBit(flags, TRSLAI_COMBINED_SHUNT);
	const auto offset = position - ahead.RealEndPosition();
	const auto z = step.entry_level * TILE_HEIGHT;
	ahead.AddSignal(0, offset, z, flags);
	if (_settings_game.vehicle.train_speed_adaptation) {
		ahead.AddSpeedAdaptation(step.tile, GetBuriedSignalSpeedKey(std::min(step.entry_level, step.exit_level), TrackdirToTrack(step.direction)), offset, z);
	}
}

/** Carry directed indications into the native lookahead when it follows
 * a proven underground crossing onto its committed surface continuation. */
void AddBookedUndergroundLookAhead(TrainReservationLookAhead &ahead, const Train *train, TileIndex tile, Trackdir td, uint length,
		const std::function<void(const UndergroundRouteStep &)> &visit)
{
	/* Preserve the original distance estimate for callers without a matching claim. */
	const auto estimate = [&]() { ahead.reservation_end_position += length * TILE_SIZE; };
	if (train == nullptr) return estimate();
	const auto found = GetExtraplanarReservations().Claims().find(train->Primary()->index);
	if (found == GetExtraplanarReservations().Claims().end()) return estimate();
	const auto &path = found->second;
	const auto end = path.route.begin() + path.end;
	const TileIndex entrance = GetUndergroundApproach(tile, td);
	const auto first = std::find_if(path.route.begin() + path.first, end, [&](const auto &step) {
		return MatchesBuriedEntrance(step, entrance, td);
	});
	if (end - first < length) return estimate();
	for (auto it = first; it != first + length; ++it) {
		visit(*it);
		if (const auto style = BuriedSignalStyle(*it)) {
			AddBuriedLookAheadSignal(ahead, *it, ahead.RealEndPosition(), *style);
			/* The preceding train can clear after the last sighting. Schedule
			 * newly acquired signals exactly as on the surface. */
			ahead.SetNextExtendPositionIfUnset();
		}
		ahead.reservation_end_position += ExtraplanarTrackLength(*it);
	}
}

/** Reconstruct the last observed head on this route when handing a claim to
 * native lookahead. Only the subsequently committed prefix supplies braking room. */
static void AddPreviousBuriedSignal(TrainReservationLookAhead &ahead, const UndergroundRouteStep *begin, const UndergroundRouteStep *here, int position)
{
	for (auto step = here; step != begin;) {
		--step;
		/* A retained tail claim can precede this tunnel across native rail.
		 * This list does not contain the gap or its signal indications. */
		if (!ContinuesExtraplanarRoute(*step, *(step + 1))) return;
		position -= ExtraplanarTrackLength(*step);
		if (const auto style = BuriedSignalStyle(*step)) {
			AddBuriedLookAheadSignal(ahead, *step, position, *style);
			return;
		}
	}
}

static int64_t BuriedReservationRetryDistance(const Train *train, int front_z, int lowest_z)
{
	const auto braking_distance = train->UsingRealisticBraking() ?
			GetRealisticBrakingDistanceForSpeed(TrainDecelerationStats(train, front_z),
					train->cur_speed, 0, std::min(0, lowest_z - front_z)) : 0;
	return braking_distance + ReservationRetryMargin(train);
}

static Train *GetValidCoupleClaimant(const Train *carrier);

static bool HasBuriedRailStationOrder(const Order &order, const Train *train)
{
	if (order.IsBaseStationOrder() || (order.IsType(OT_WAIT_COUPLE) && order.HasWaitCoupleStation())) return true;
	if (train == nullptr || !order.IsType(OT_GOTO_COUPLE)) return false;
	const Train *primary = train->Primary();
	const Train *target = Train::GetIfValid(primary->couple_target);
	if (target == nullptr) return false;
	return (IsTrainOnBuriedRail(target) || IsTrainOnBuriedRail(primary->GetMovingFront())) &&
			GetValidCoupleClaimant(const_cast<Train *>(target->Primary())) == primary;
}

static bool HasBuriedRailStationOrder(const Train *train)
{
	return HasBuriedRailStationOrder(train->current_order, train);
}

/** A stopped train one step from a portal whose current order cannot be
 * reached through that mouth. This is a dead end, not a signal wait. */
static bool IsStuckAtUnreachableBuriedEntrance(const Train *train)
{
	if (!HasBuriedRailStationOrder(train)) return false;
	const Order &order = train->current_order;
	if (!order.IsBaseStationOrder()) return false;
	const auto *station = BaseStation::GetIfValid(order.GetDestination().ToStationID());
	/* Underground destinations and unsupported order shapes are left to the
	 * regular planner: a signal program may be holding their route. */
	if (station == nullptr || station->buried_level != INT16_MIN) return false;
	const Train *front = train->GetMovingFront();
	if (front->track == TRACK_BIT_DEPOT || IsTrainOnBuriedRail(front)) return false;
	const Trackdir td = front->GetVehicleTrackdir();
	if (!IsValidTrackdir(td)) return false;
	const TileIndex mouth = AddTileIndexDiffCWrap(front->tile, TileIndexDiffCByDiagDir(TrackdirToExitdir(td)));
	if (!IsValidTile(mouth) || !HasExtraplanarPortal(mouth) ||
			FindExtraplanarPortalApproach(front->tile, td) != mouth || !CanUseExtraplanarEntrance(train, mouth)) return false;
	return !BuriedEntranceHasSurfaceExitRoute(train, mouth);
}

/** A stored train does not occupy the surface depot door. Keep blocking
 * the exit while any part of another consist is still entering or leaving. */
static bool HasBuriedExitConflict(const Train *train, TileIndex tile, Track track)
{
	if (!IsRailDepotTile(tile)) return HasForeignConsistOnTile(train, tile, track);
	for (const Train *part : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (IsTrainInUndergroundLayer(part)) continue;
		if (part->Primary() != train->Primary() && !part->IsChainInDepot()) return true;
	}
	return false;
}

/** Whether any free-looking surface continuation from an exit can still reach
 * the current order. A genuine no-route result is different from a temporary
 * reservation conflict: only the former justifies reversing at the outlet. */
static bool BuriedExitHasOnwardRoute(const Train *train, TileIndex next_tile, TrackdirBits next_tds)
{
	bool unknown = false;
	for (Trackdir next_td : SetTrackdirBitIterator(next_tds)) {
		const auto onward = YapfTrainPlanRouteForReachability(train, next_tile, next_td, std::max(1u, _settings_game.pf.yapf.max_search_nodes));
		if (onward.destination_cost >= 0 && (onward.complete || onward.reason == YapfRailRouteReason::UnsupportedReverse)) return true;
		/* Only a real NoPath result proves that this continuation is absent.
		 * Incomplete searches and unsupported order/target shapes are unknown. */
		if (onward.reason != YapfRailRouteReason::NoPath) unknown = true;
	}
	return unknown;
}

/** Extend native PBS from the physical mouth at the end of a booked underground block. */
bool ReserveBuriedExitAhead(Train *train, const UndergroundRouteStep *here, const UndergroundRouteStep *mouth, bool required, std::optional<int> surface_distance, bool *exit_unreachable)
{
	const Train *front = train->GetMovingFront();
	if ((!required && !train->UsingRealisticBraking()) || train->lookahead || train->reverse_distance != 0 ||
			train->flags.Test(VehicleRailFlag::Reversing) || (!required && !HasBuriedRailStationOrder(train) &&
					!train->current_order.IsType(OT_GOTO_DEPOT) && !train->current_order.IsType(OT_NOTHING))) return false;
	const TileIndex mouth_tile = mouth->tile;
	const auto outward = GetExtraplanarPortalOutwardDir(mouth->tile);
	if (outward == DiagDirection::Invalid || TrackdirToExitdir(mouth->direction) != outward) return false;

	const int distance_to_piece_end = surface_distance.value_or(BuriedTrackMargin(front, *here));
	int distance = distance_to_piece_end;
	int lowest_z = front->z_pos;
	bool route_has_signal = false;
	for (auto piece = here; piece <= mouth; ++piece) {
		/* A claim can span several tunnels. Any intervening surface distance
		 * must come from the owned surface approach to this tunnel. */
		if (piece != here && !ContinuesExtraplanarRoute(*std::prev(piece), *piece)) return false;
		const auto level = std::min(piece->entry_level, piece->exit_level);
		lowest_z = std::min(lowest_z, level * int(TILE_HEIGHT));
		const auto *rail = FindExtraplanarRailPieceConst(level, piece->tile);
		if (rail != nullptr && rail->facility != UINT16_MAX) {
			const auto id = StationID{rail->facility};
			const auto *station = BaseStation::GetIfValid(id);
			/* An ordered stop or reversal can replace the booked path at this facility. */
			if (station != nullptr && train->current_order.ShouldStopAtStation(train, id, Waypoint::IsExpected(station))) return false;
			if (train->current_order.IsType(OT_GOTO_WAYPOINT) && train->current_order.GetDestination() == id &&
					train->current_order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) return false;
		}
		if (piece != here) distance += ExtraplanarTrackLength(*piece);
		if (BuriedSignalStyle(*piece)) route_has_signal = true;
	}
	/* Without a buried signal the mouth is not a stopping point: reserve the
	 * surface continuation as soon as the route is known, like a normal train
	 * reserving to the first signal beyond the tunnel. Keep the braking-range
	 * delay when a buried signal can stop the train before the mouth. */
	if (!required && route_has_signal && distance > BuriedReservationRetryDistance(train, front->z_pos, lowest_z)) return false;

	CFollowTrackRail track(train);
	if (!track.FollowFromUndergroundExit(mouth->tile, outward)) return false;
	bool surface_occupied = false;
	for (const Train *part : VehiclesOnTile<VehicleType::Train>(track.new_tile)) {
		if (!part->IsVirtualOrCarried()) {
			surface_occupied = true;
			break;
		}
	}
	if (!surface_occupied) {
		for (Trackdir next_td : SetTrackdirBitIterator(track.new_td_bits)) {
			const TileIndex next_tile = TileAddByDiagDir(track.new_tile, TrackdirToExitdir(next_td));
			if (!IsRailTunnelBridgeTile(next_tile)) continue;
			TryClearOrphanedNativeTunnelReservation(next_tile);
		}
	}
	TrackBits tracks = TRACK_BIT_NONE;
	const TrackBits existing = GetReservedTrackbits(track.new_tile);
	for (Track candidate : SetTrackBitIterator(TrackdirBitsToTrackBits(track.new_td_bits))) {
		if (!TrackOverlapsTracks(existing, candidate) && !HasBuriedExitConflict(train, track.new_tile, candidate)) {
			tracks |= TrackToTrackBits(candidate);
		}
	}
	if (tracks == TRACK_BIT_NONE) return false;

	auto &ahead = train->lookahead;
	ahead = std::make_unique<TrainReservationLookAhead>();
	ahead->reservation_end_tile = mouth->tile;
	ahead->reservation_end_trackdir = mouth->direction;
	ahead->reservation_end_z = mouth->exit_level * int(TILE_HEIGHT);
	ahead->reservation_end_position = distance;
	ahead->lookahead_end_position = distance;
	ahead->cached_zpos = train->CalculateOverallZPos();
	ahead->speed_restriction = train->speed_restriction;
	ahead->flags.Set(TrainReservationLookAheadFlag::BuriedExitApproach);
	if (train->UsingRealisticBraking()) {
		/* The signal and reservation positions share the nose as their origin,
		 * including when the first underground piece is still ahead of it. */
		int position = distance_to_piece_end - ExtraplanarTrackLength(*here);
		if (_settings_game.vehicle.realistic_braking_aspect_limited == TRBALM_ON && _extra_aspects != 0) {
			ahead->lookahead_end_position = 0;
			AddPreviousBuriedSignal(*ahead, GetExtraplanarReservations().Claims().at(train->index).route.data(), here, position);
		}
		for (auto piece = here; piece <= mouth; ++piece) {
			if (const auto style = BuriedSignalStyle(*piece)) AddBuriedLookAheadSignal(*ahead, *piece, position, *style);
			position += ExtraplanarTrackLength(*piece);
		}
		ahead->SetNextExtendPosition();
	}
	PortalExitReservationAttempt attempt(train);
	ChooseTrainTrackLookAheadState lookahead_state;
	/* On a bridge the vehicle tile may still name a cleared entrance.
	 * Under a depot the same XY may belong to unrelated surface rail. */
	if (front->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) ||
			((front->track & TRACK_BIT_WORMHOLE) && IsRailBridgeHeadTile(front->tile))) {
		SetBit(lookahead_state.flags, CTTLASF_NO_RES_VEH_TILE);
	}
	const auto result = ChooseTrainTrack(train, track.new_tile, outward, tracks, CTTF_FORCE_RES | CTTF_NO_LOOKAHEAD_VALIDATE, lookahead_state);
	const bool reserved = (result.ctt_flags & CTTRF_RESERVATION_MADE) && IsValidTrack(result.track) &&
			HasTrack(tracks, result.track) && HasReservedTracks(track.new_tile, TrackToTrackBits(result.track));
	if (!reserved) {
		if (exit_unreachable != nullptr) *exit_unreachable = !BuriedExitHasOnwardRoute(train, track.new_tile, track.new_td_bits);
		ahead.reset();
		return false;
	}
	attempt.Commit();
	/* Native PBS just acquired this particular free rail. Record ownership
	 * independently of whether a braking preview was constructed. */
	GetExtraplanarReservations().SetJoinedExit(train->index, mouth_tile);
	MarkBuriedExitSignalsDirty(train->index);
	if (!train->UsingRealisticBraking()) {
		/* Only the native request needs the temporary outlet origin. */
		ahead.reset();
		return true;
	}
	if (ahead && ahead->reservation_end_tile == mouth_tile) FillTrainReservationLookAhead(train);
	if (ahead && ahead->reservation_end_tile == mouth_tile) ahead.reset();
	return true;
}

/** A physical signal at an outlet authorises entry to the surface block. */
bool ReserveBuriedPortalExitSignal(VehicleID id, const UndergroundRouteStep &step, bool must_join)
{
	if (!IsBuriedPortalExit(step) || (!must_join && !BuriedSignalStyle(step))) return true;
	Train *train = Train::Get(id);
	const Train *front = train->GetMovingFront();
	const auto &claim = GetExtraplanarReservations().Claims().at(id);
	const auto reserved = std::span(claim.route).subspan(claim.first, claim.end - claim.first);
	const auto tile = TileVirtXY(front->x_pos, front->y_pos);
	const auto head = std::ranges::find_if(reserved, [=](const auto &piece) { return piece.MatchesPosition(tile, front->z_pos); });
	const auto &ahead = train->lookahead;
	bool connected_approach = false;
	/* Native PBS may have booked the link without an exit-approach flag.
	 * Use the actual directed connection to carry its distance forward. */
	if (head != reserved.end() && ahead && IsValidTrackdir(ahead->reservation_end_trackdir)) {
		const auto td = ahead->reservation_end_trackdir;
		const auto entrance = GetUndergroundApproach(ahead->reservation_end_tile, td);
		const auto entry = std::find_if(std::next(head), reserved.end(), [&](const auto &piece) {
			return MatchesBuriedEntrance(piece, entrance, td);
		});
		if (entry != reserved.end()) {
			const auto &exit = *std::prev(entry);
			connected_approach = IsBuriedPortalExit(exit) && claim.HasJoinedExit(exit.tile) &&
					BuriedExitReservationPassesThroughTrackdir(train, ahead->reservation_end_tile, td, exit.tile);
		}
	}
	if (head == reserved.end() || connected_approach) {
		/* Take the distance to this entrance from the committed native reservation.
		 * The nose may still be in the preceding tunnel. */
		const bool booked_approach = ahead && IsValidTrackdir(ahead->reservation_end_trackdir) &&
				(!must_join || connected_approach || TrainReservationPassesThroughTrackdir(train, ahead->reservation_end_tile, ahead->reservation_end_trackdir));
		if (!booked_approach && !must_join) return false;
		const auto approach_tile = booked_approach ? ahead->reservation_end_tile : front->tile;
		const auto approach_td = booked_approach ? ahead->reservation_end_trackdir : front->GetVehicleTrackdir();
		if (!IsValidTrackdir(approach_td)) return false;
		const TileIndex entrance = GetUndergroundApproach(approach_tile, approach_td);
		const auto first = std::ranges::find_if(reserved, [&](const auto &piece) {
			return MatchesBuriedEntrance(piece, entrance, approach_td);
		});
		if (first == reserved.end() || (&reserved.back() + 1 != &step && &reserved.back() != &step)) return false;
		for (auto it = first; it != reserved.end() && &*it != &step; ++it) {
			const auto &next = std::next(it) == reserved.end() ? step : *std::next(it);
			if (!ContinuesExtraplanarRoute(*it, next) || (!must_join && it->direction != step.direction)) return false;
		}
		const int approach_distance = booked_approach ? std::max(0, ahead->reservation_end_position - ahead->current_position) :
				std::max(0, GetTileMarginInFrontOfTrain(front));
		auto approach = std::move(train->lookahead);
		const bool booked = ReserveBuriedExitAhead(train, &*first, &step, true, approach_distance + ExtraplanarTrackLength(*first));
		train->lookahead = std::move(approach);
		return must_join ? booked : claim.HasJoinedExit(step.tile);
	}
	if (must_join) {
		auto previous = std::move(train->lookahead);
		if (ReserveBuriedExitAhead(train, &*head, &step, true)) return true;
		train->lookahead = std::move(previous);
		return false;
	}
	/* Discard the first preview if it only reaches the underground entry. */
	if (train->lookahead && !train->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach)) train->lookahead.reset();
	return ReserveBuriedExitAhead(train, &*head, &step, true);
}

/** Preserve the buried position while all usable exit tracks are occupied. */
static bool IsBuriedExitOccupied(const Train *train, const UndergroundRouteStep &mouth, TileIndex next)
{
	const auto exitdir = TrackdirToExitdir(mouth.direction);
	const auto status = GetTileTrackStatus(next, TransportType::Rail, 0, ReverseDiagDir(exitdir));
	const auto tracks = status.trackdirs & DiagdirReachesTrackdirs(exitdir);
	if (tracks == TRACKDIR_BIT_NONE) return false;
	for (Trackdir td : SetTrackdirBitIterator(tracks)) {
		if (!HasBuriedExitConflict(train, next, TrackdirToTrack(td))) return false;
	}
	return true;
}

/** Reject even a hidden vehicle, a detached part, a live lookahead or a
 * link from another layer before releasing an apparently disconnected run. */
static bool HasLiveReservationReference(const std::set<TileIndex> &checked)
{
	for (const auto &[id, path] : GetExtraplanarReservations().Claims()) {
		if (checked.contains(path.joined_exit) || std::ranges::any_of(path.earlier_exits,
				[&](TileIndex mouth) { return checked.contains(mouth); })) return true;
		for (size_t i = path.first; i < path.end; ++i) {
			const auto &step = path.route[i];
			if (checked.contains(step.tile) && IsBuriedPortal(step)) return true;
		}
	}
	for (const Train *part : Train::Iterate()) {
		if (checked.contains(part->tile) || checked.contains(TileVirtXY(part->x_pos, part->y_pos)) ||
				(part->lookahead && checked.contains(part->lookahead->reservation_end_tile))) return true;
	}
	return false;
}

/** Trace a reservation starting on a plain PBS signal just outside a free
 * portal. A turnout is followed only along its uniquely reserved track.
 * No release is made until both ends, every vehicle and each join are checked. */
static void RecoverDetachedSignalRoute(const Train *train, const UndergroundRouteStep &exit, TileIndex first)
{
	const Trackdir initial = exit.direction;
	const Track first_track = TrackdirToTrack(initial);
	if (GetTrackBits(first) != TrackToTrackBits(first_track) || IsRestrictedSignal(first) ||
			!IsPbsSignal(GetSignalType(first, first_track))) return;

	std::vector<std::pair<TileIndex, Trackdir>> segment;
	std::set<TileIndex> checked{exit.tile};
	TileIndex tile = first;
	Trackdir td = initial;
	CFollowTrackRail follower(train);
	for (;;) {
		const Track tr = TrackdirToTrack(td);
		if (!checked.insert(tile).second || checked.size() > 65) return;
		if (!IsPlainRailTile(tile) && !IsRailWaypointTile(tile)) return;
		if (tile != first && IsPlainRailTile(tile) && HasSignals(tile)) return;
		if (GetReservedTrackbits(tile) != TrackToTrackBits(tr) || GetTrainForReservation(tile, tr) != nullptr) return;
		segment.emplace_back(tile, td);
		if (!follower.Follow(tile, td) || follower.tiles_skipped != 0 ||
				follower.new_tile != TileAddByDiagDir(tile, TrackdirToExitdir(td))) return;
		const TileIndex next = follower.new_tile;
		if (!IsPlainRailTile(next) && !IsRailWaypointTile(next)) return;
		if (GetReservedTrackbits(next) == TRACK_BIT_NONE) {
			if (!checked.insert(next).second) return;
			break;
		}
		const auto booked = follower.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(next));
		if (!HasExactlyOneBit(booked)) return;
		tile = next;
		td = FindFirstTrackdir(booked);
	}

	if (HasLiveReservationReference(checked)) return;
	for (const auto &[booked_tile, direction] : segment) UnreserveRailTrack(booked_tile, TrackdirToTrack(direction));
	for (Trackdir signal : {initial, ReverseTrackdir(initial)}) {
		if (!HasSignalOnTrackdir(first, signal)) continue;
		SetSignalStateByTrackdir(first, signal, SignalState::Red);
		MarkSingleSignalDirty(first, signal);
		if (_extra_aspects > 0) PropagateAspectChange(first, signal, 0);
	}
}

/** Recover detached surface PBS left by older portal transactions. The plain
 * prefix and signed route checks both require an unbooked portal and a free
 * far boundary, and verify physical occupancy before releasing any rail. */
void RecoverDetachedPortalPrefix(const Train *train)
{
	const auto found = GetExtraplanarReservations().Claims().find(train->index);
	if (found == GetExtraplanarReservations().Claims().end()) return;
	const auto &claim = found->second;
	if (claim.end == 0 || claim.end + 1 != claim.route.size()) return;
	const auto &exit = claim.route.back();
	const auto *front = train->GetMovingFront();
	if (!IsBuriedPortalExit(exit) || !IsTrainOnBuriedRail(front) ||
			!claim.route[claim.end - 1].MatchesPosition(TileVirtXY(front->x_pos, front->y_pos), front->z_pos)) return;
	const Track track = TrackdirToTrack(exit.direction);
	if (!IsDiagonalTrack(track) || GetReservedTrackbits(exit.tile) != TRACK_BIT_NONE || IsRailTunnelBridgeTile(exit.tile) ||
			TrackOverlapsTracks(GetExtraplanarReservations().GetReservedTracks(exit.tile, exit.exit_level), track)) return;
	CFollowTrackRail follower(train);
	if (!follower.FollowFromUndergroundExit(exit.tile, TrackdirToExitdir(exit.direction)) ||
			follower.new_td_bits != TrackdirToTrackdirBits(exit.direction)) return;
	if (IsPlainRailTile(follower.new_tile) && HasSignals(follower.new_tile)) {
		RecoverDetachedSignalRoute(train, exit, follower.new_tile);
		return;
	}
	std::vector<TileIndex> segment;
	std::vector<TileIndex> boundary;
	TileIndex tile = follower.new_tile;
	while (IsPlainRailTile(tile) && !HasSignals(tile) && GetReservedTrackbits(tile) == TrackToTrackBits(track)) {
		if (segment.size() == 64 || GetTrainForReservation(tile, track) != nullptr) return;
		const auto branch = GetTrackBits(tile) & ~TrackToTrackBits(track);
		if (branch != TRACK_BIT_NONE) {
			/* A turnout may carry a detached straight booking. Prove that
			 * its side connection carries no reservation into the turnout. */
			if (!HasExactlyOneBit(branch) || IsDiagonalTrack(FindFirstTrack(branch))) return;
			for (auto td : SetTrackdirBitIterator(TrackBitsToTrackdirBits(branch))) {
				if (DiagDirToAxis(TrackdirToExitdir(td)) == DiagDirToAxis(TrackdirToExitdir(exit.direction))) continue;
				CFollowTrackRail side(train);
				if (!side.Follow(tile, td) || side.tiles_skipped != 0 || !IsPlainRailTile(side.new_tile) ||
						HasSignals(side.new_tile) || (side.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(side.new_tile))) != TRACKDIR_BIT_NONE) return;
				boundary.push_back(side.new_tile);
			}
		}
		segment.push_back(tile);
		if (!follower.Follow(tile, exit.direction) || !HasTrackdir(follower.new_td_bits, exit.direction)) return;
		tile = TileAddByDiagDir(tile, TrackdirToExitdir(exit.direction));
		if (tile != follower.new_tile && !follower.is_station) return;
	}
	const bool rail_facility = IsTileType(tile, TileType::Station) && HasStationRail(tile) && GetRailStationTrack(tile) == track;
	/* A free turnout cuts the reservation on every branch. Only the straight
	 * rails collected before it can be released. */
	const bool free_rail_boundary = IsPlainRailTile(tile) && !HasSignals(tile) && HasTrack(GetTrackBits(tile), track);
	if (segment.empty() || (!free_rail_boundary && !rail_facility) ||
			GetReservedTrackbits(tile) != TRACK_BIT_NONE) return;
	boundary.push_back(tile);
	if (rail_facility) {
		/* Native PBS may follow an entire platform in one step. Check the
		 * complete platform, including its far end, before treating it as a cut. */
		for (;;) {
			const TileIndex next = TileAddByDiagDir(boundary.back(), TrackdirToExitdir(exit.direction));
			if (!IsTileType(next, TileType::Station) || !HasStationRail(next) ||
					GetStationIndex(next) != GetStationIndex(tile) || GetRailStationTrack(next) != track) break;
			if (boundary.size() == 64 || GetReservedTrackbits(next) != TRACK_BIT_NONE) return;
			boundary.push_back(next);
		}
	}
	/* Verify both possible origins. A valid reservation cannot jump the free
	 * rail at the far end or cross the unbooked mouth at the near end. */
	for (const auto &[owner, path] : GetExtraplanarReservations().Claims()) {
		if (path.HasJoinedExit(exit.tile)) return;
	}
	const auto touches = [&](TileIndex t) {
		return t == exit.tile || std::ranges::find(boundary, t) != boundary.end() || std::ranges::find(segment, t) != segment.end();
	};
	for (const Train *part : Train::Iterate()) {
		if (touches(part->tile) || touches(TileVirtXY(part->x_pos, part->y_pos)) ||
				(part->lookahead && touches(part->lookahead->reservation_end_tile))) return;
	}
	for (const TileIndex t : segment) UnreserveRailTrack(t, track);
	Debug(yapf, 3, "Recovered detached surface PBS at underground exit {}: {} rails to free boundary {}", exit.tile, segment.size(), tile);
}

/** Check braking room from the actual nose to the end of the booked path. */
static bool HasReservationBrakingRoom(const Train *train, int margin = 24)
{
	const auto &ahead = *train->lookahead;
	const TrainDecelerationStats stats(train, ahead.cached_zpos);
	int delta_z = ahead.reservation_end_z - stats.z_pos;
	delta_z += delta_z >> 2;
	const auto braking_distance = GetRealisticBrakingDistanceForSpeed(stats, train->cur_speed, 0, delta_z);
	if (DebugPort::collecting) DebugPort::ObserveRoom(train->index.base(), ahead.reservation_end_position - ahead.current_position, braking_distance, margin);
	return ahead.reservation_end_position - ahead.current_position > braking_distance + margin;
}

/** Look up the actual directed piece, not the logical portal anchor. */
static auto FindTrainBuriedStep(const Train *part, std::vector<UndergroundRouteStep>::const_iterator begin,
		std::vector<UndergroundRouteStep>::const_iterator end, bool allow_reversed = false)
{
	const TileIndex here = TileVirtXY(part->x_pos, part->y_pos);
	const Trackdir direction = part->GetVehicleTrackdir();
	auto fallback = end;
	bool ambiguous = false;
	for (auto it = end; it != begin; ) {
		--it;
		if (!it->MatchesPosition(here, part->z_pos)) continue;
		if (it->direction == direction || (allow_reversed && IsValidTrackdir(direction) && it->direction == ReverseTrackdir(direction))) return it;
		/* Old saves did not update the track bits on buried turns. The pose can
		 * recover an unambiguous piece, but it cannot choose between parallel rails. */
		if (TrackdirToDirection(it->direction) != part->GetMovingDirection()) continue;
		if (fallback == end) {
			fallback = it;
		} else if (it->direction != fallback->direction || it->entry_level != fallback->entry_level || it->exit_level != fallback->exit_level) {
			ambiguous = true;
		}
	}
	return ambiguous ? end : fallback;
}

std::optional<UndergroundRouteStep> GetTrainBuriedPosition(const Train *part)
{
	if (!IsTrainOnBuriedRail(part)) return std::nullopt;
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto claim = claims.find(part->Primary()->index);
	if (claim == claims.end()) return std::nullopt;
	const auto &path = claim->second;
	const auto end = path.route.begin() + path.end;
	const auto piece = FindTrainBuriedStep(part, path.route.begin() + path.first, end);
	if (piece == end) return std::nullopt;
	return *piece;
}

/** Check physical connectivity, not whether the next block can be booked. */
static bool HasBuriedRailBeyond(const UndergroundRouteStep &step)
{
	const DiagDirection travel = TrackdirToExitdir(step.direction);
	const TileIndex next = AddTileIndexDiffCWrap(step.tile, TileIndexDiffCByDiagDir(travel));
	if (!IsValidTile(next)) return false;
	const UndergroundRouteStep mouth{next, DiagDirToDiagTrackdir(travel), step.exit_level, step.exit_level};
	if (IsBuriedPortalExit(mouth)) return true;
	const auto *rail = FindExtraplanarRailPieceConst(step.exit_level, next);
	return rail != nullptr && (rail->bits & DiagdirReachesTracks(travel)) != TRACK_BIT_NONE;
}

/** Complete a scheduled runout at a physical line end or recover the leftover
 * buffer margin of an older countdown after the rear has passed the waypoint. */
static bool FinishBuriedWaypointRunoutAtBoundary(Train *train)
{
	const Train *front = train->GetMovingFront();
	if (GetTileMarginInFrontOfTrain(front) > 0) return false;

	const Order *order = train->GetOrder(train->cur_real_order_index);
	if (!train->current_order.IsType(OT_WAITING) && !train->current_order.IsType(OT_GOTO_WAYPOINT)) {
		/* An untimed waypoint order in an older save could already have advanced. */
		if (train->GetNumOrders() < 2) return false;
		const auto previous = train->cur_real_order_index == 0 ? train->GetNumOrders() - 1 : train->cur_real_order_index - 1;
		order = train->GetOrder(previous);
	}
	if (order == nullptr || !order->IsType(OT_GOTO_WAYPOINT) || !order->GetWaypointFlags().Test(OrderWaypointFlag::Reverse) ||
			order->GetDestination() != train->last_station_visited) return false;

	const auto &path = GetExtraplanarReservations().Claims().at(train->index);
	const auto begin = path.route.begin() + path.first, end = path.route.begin() + path.end;
	if (FindTrainBuriedStep(front, begin, end) != std::prev(end)) return false;
	const auto tail = FindTrainBuriedStep(train->GetMovingBack(), begin, end);
	if (tail == end) return false;
	if (!HasBuriedRailBeyond(*std::prev(end))) {
		/* Ground trains complete the turn at a buffer even if some runout
		 * remains. Keep the occupied underground footprint through the turn. */
		for (const Train *part = train->First(); part != nullptr; part = part->Next()) {
			if (!IsTrainOnBuriedRail(part)) return false;
		}
		DebugBuriedTrain(train, 1, "buried-reverse: finished waypoint={} at physical line end ({},{},{}) with {} runout steps left",
				order->GetDestination(), front->x_pos, front->y_pos, front->z_pos, train->reverse_distance - 1);
		train->reverse_distance = 1;
		return true;
	}

	const int overhang = (front->gcache.cached_veh_length + !front->IsDrivingBackwards()) / 2;
	if (train->reverse_distance - 1 > overhang) return false;
	const auto is_waypoint = [&](const auto &step) { return GetBuriedPlatformPosition(step, order->GetDestination().base()).has_value(); };
	if (is_waypoint(*tail) || std::none_of(path.route.begin(), tail, is_waypoint)) return false;

	DebugBuriedTrain(train, 1, "buried-reverse: recovered waypoint={} at ({},{},{}) with {} pixels of buffer margin",
			order->GetDestination(), front->x_pos, front->y_pos, front->z_pos, train->reverse_distance - 1);
	train->reverse_distance = 1;
	return true;
}

/** Only a facing signal, never a portal, grade or the end of a plan. */
static bool EndsBeforeBuriedSignal(const auto &path)
{
	return path.end < path.route.size() && BuriedSignalStyle(path.route[path.end]).has_value();
}

static bool LookAheadJoinsBuriedEntry(const TrainReservationLookAhead &ahead, const UndergroundRouteStep &entry)
{
	return IsValidTrackdir(ahead.reservation_end_trackdir) &&
			MatchesBuriedEntrance(entry, GetUndergroundApproach(ahead.reservation_end_tile, ahead.reservation_end_trackdir),
					ahead.reservation_end_trackdir);
}

static const TraceRestrictProgram *BuriedProgramFacing(const UndergroundRouteStep &step);
static std::optional<int> BuriedLongReserveSighting(const Train *train, const auto &path, size_t index, int max_distance, std::optional<uint8_t> passed = std::nullopt);

/** Moving trains close to their next signal get the same retry opportunity as
 * on plain rail, even when the previous attempt was blocked by another train.
 * Count only the connected booked pieces, never the gap between two tunnels. */
static bool ApproachingBuriedSignal(const Train *train, const auto &path)
{
	if (!train->UsingRealisticBraking() || train->cur_speed == 0 || train->reverse_distance != 0 ||
			train->flags.Any({VehicleRailFlag::Stuck, VehicleRailFlag::Reversing}) || !EndsBeforeBuriedSignal(path) ||
			BuriedProgramFacing(path.route[path.end]) != nullptr) return false;

	const Train *front = train->GetMovingFront();
	const bool buried = IsTrainOnBuriedRail(front);
	int distance = 0;
	for (size_t i = path.end; i > path.first && distance <= 24 + int(TILE_SIZE) / 2; --i) {
		const auto &step = path.route[i - 1];
		if (!ContinuesExtraplanarRoute(step, path.route[i])) return false;
		if (buried && step.MatchesPosition(TileVirtXY(front->x_pos, front->y_pos), front->z_pos) &&
				step.direction == front->GetVehicleTrackdir()) {
			return distance + BuriedTrackMargin(front, step) <= 24;
		}
		distance += ExtraplanarTrackLength(step);
		if (IsBuriedPortal(step)) {
			if (IsBuriedPortalExit(step) || (i >= path.first + 2 && IsChainedExtraplanarPortalExit(path.route, i - 2))) continue;
			const auto &ahead = train->lookahead;
			return !buried && ahead && distance + std::max(0, ahead->reservation_end_position - ahead->current_position) <= 24 &&
					LookAheadJoinsBuriedEntry(*ahead, step);
		}
	}
	return false;
}

/** A retained second crossing is not braking room until the native link
 * has actually been restored. Look for an unjoined outlet near the nose,
 * not at the end of the second crossing. Never trim the existing claim. */
static void RetryBuriedPortalLink(Train *train, const Train *front, const auto &path)
{
	if (train->lookahead || !train->UsingRealisticBraking() || train->cur_speed == 0 ||
			train->flags.Test(VehicleRailFlag::Stuck) || path.joined_exit != INVALID_TILE ||
			path.end != path.route.size() || path.first + 1 >= path.end) return;

	const auto begin = path.route.begin() + path.first;
	const auto end = path.route.end();
	/* The first held piece may still be under the tail. Bound the scan
	 * by the consist length plus the close-approach window. */
	const size_t scan = (train->gcache.cached_total_length + 24) / (TILE_SIZE / 2) + 2;
	const auto limit = begin + std::min<size_t>(end - begin - 1, scan);
	const auto exit = FindExtraplanarSurfaceExit(path.route, begin, limit);
	if (exit == limit || !IsBuriedPortal(*std::next(exit)) || IsBuriedPortalExit(*std::next(exit))) return;
	const auto physical = FindTrainBuriedStep(front, begin, std::next(exit));
	if (physical == std::next(exit) || physical->direction != front->GetVehicleTrackdir()) return;
	ReserveBuriedExitAhead(train, &*physical, &*exit);
}

static std::optional<bool> BuriedLongReserveDecision(const Train *train, const auto &path, size_t first, bool passed_signal = false);

/** Periodic retries are not new indications. Where the booked prefix can
 * be projected, apply the same sighting limit as on a signal pass. Keep
 * the normal retry for nearby signals, stopped trains and special routes. */
static bool MayRetryBuriedBlock(const Train *train, const auto &path, size_t first, int distance)
{
	if (distance <= 24 || !train->UsingRealisticBraking() || train->cur_speed == 0 ||
			_settings_game.vehicle.realistic_braking_aspect_limited != TRBALM_ON || _extra_aspects == 0 ||
			!EndsBeforeBuriedSignal(path) || IsBuriedPortal(path.route[path.end]) ||
			BuriedProgramFacing(path.route[path.end]) != nullptr) return true;

	return BuriedLongReserveDecision(train, path, first).value_or(true);
}

static bool ExtendBuriedSignalBlocks(Train *train);

/** Reversing keeps only the footprint. A lost or unassigned train
 * must book the new direction before it can move off a portal. */
static void ReverseAtBuriedBoundary(Train *train)
{
	const bool was_reversed = train->flags.Test(VehicleRailFlag::Reversed);
	ReverseTrainDirection(train);
	if (train->flags.Test(VehicleRailFlag::Reversed) == was_reversed) return;
	if (train->current_order.IsType(OT_NOTHING) || train->current_order.IsBaseStationOrder()) ReplanBuriedSuffix(train, true);
}

/** Build the next underground block on simulation ticks, even when a train
 * is at rest at its last reserved pixel. Speed/UI queries remain read-only. */
static bool WaitAtBuriedSignal(Train *train, bool *signal_wait = nullptr)
{
	const Train *front = train->GetMovingFront();
	if (!IsTrainOnBuriedRail(front)) return false;
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto it = claims.find(train->index);
	if (it == claims.end()) return true;
	if (WaitForBuriedWaypointRoute(train)) return true;
	if (signal_wait != nullptr) {
		RetryBuriedPortalLink(train, front, it->second);
		if (!claims.contains(train->index)) return true;
	}
	const auto here = TileVirtXY(front->x_pos, front->y_pos);
	const bool exit_approach = train->lookahead && train->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach);
	if ((train->tick_counter & 7) == 0 && train->lookahead &&
			(exit_approach || claims.at(train->index).joined_exit != INVALID_TILE) &&
			!HasReservationBrakingRoom(train, ReservationRetryMargin(train))) {
		bool can_extend = exit_approach;
		if (!can_extend) {
			/* Only extend native lookahead that leads off the nose's next outlet. */
			const auto &path = claims.at(train->index);
			const auto end = path.route.begin() + path.end;
			const auto physical = FindTrainBuriedStep(front, path.route.begin() + path.first, end);
			const auto exit = FindExtraplanarSurfaceExit(path.route, physical, end);
			can_extend = exit != end && BuriedReservationReachesLookAhead(train, exit->tile);
		}
		if (can_extend) TryLongReserveChooseTrainTrackFromReservationEnd(train, true);
	}
	if (!claims.contains(train->index)) return true;
	/* A stuck train is normally only re-examined from the 20-tick PBS retry,
	 * whose phase can never reach the 16-tick modulo below. Run the periodic
	 * work on the retry itself as well, instead of depending on absolute phase. */
	const bool stuck_retry = train->flags.Test(VehicleRailFlag::Stuck) && train->wait_counter != 0 &&
			_settings_game.pf.path_backoff_interval != 0 &&
			train->wait_counter % _settings_game.pf.path_backoff_interval == 0;
	/* At a real red signal the stopped train retries on PBS backoff, not
	 * additionally on a movement update between two such retries. */
	const bool waiting_signal = train->flags.Test(VehicleRailFlag::Stuck) && EndsBeforeBuriedSignal(claims.at(train->index));
	const bool near_signal = signal_wait != nullptr && ApproachingBuriedSignal(train, claims.at(train->index));
	const auto next_tile = [&](const UndergroundRouteStep &step) {
		const auto delta = TileIndexDiffCByDiagDir(TrackdirToExitdir(step.direction));
		return TileVirtXY(front->x_pos + delta.x, front->y_pos + delta.y);
	};
	/* The coupling planner requires a stopped train. At an exhausted waypoint
	 * route, give it a first attempt at rest before starting PBS backoff.
	 * Never truncate a moving approach or cross an unreserved signal. */
	bool start_couple = false;
	if (signal_wait != nullptr && train->current_order.IsType(OT_GOTO_COUPLE) && train->reverse_distance == 0 &&
			!train->flags.Any({VehicleRailFlag::Stuck, VehicleRailFlag::Reversing})) {
		const auto &path = claims.at(train->index);
		const auto &last = path.route.back();
		if (path.end == path.route.size() && !IsBuriedPortal(last) && last.MatchesPosition(here, front->z_pos) &&
				(train->cur_speed == 0 || next_tile(last) != here) && GetClaimedCoupleTarget(train) != nullptr) {
			train->cur_speed = 0;
			train->subspeed = 0;
			start_couple = true;
		}
	}
	if (start_couple || stuck_retry || near_signal || (!waiting_signal && (train->tick_counter % RESERVATION_RETRY_TICKS) == 0)) {
		bool needs_following_block = false;
		bool found_front = false;
		{
			const auto &path = claims.at(train->index);
			const auto end = path.route.begin() + path.end;
			const auto &boundary = *std::prev(end);
			const auto retry_distance = BuriedReservationRetryDistance(train, front->z_pos, boundary.exit_level * int(TILE_HEIGHT));
			const auto scan_tiles = train->UsingRealisticBraking() ? std::max<int64_t>(3, retry_distance / (TILE_SIZE / 2) + 2) : 16;
			const auto begin = end - std::min<size_t>(path.end - path.first, scan_tiles);
			const auto physical = FindTrainBuriedStep(front, begin, end);
			if (physical != end) {
				found_front = true;
				int distance = BuriedTrackMargin(front, *physical);
				for (auto step = std::next(physical); step != end; ++step) distance += ExtraplanarTrackLength(*step);
				/* Two crossings share one claim, but the surface link is
				 * stored only in the native preview. Count it once before
				 * asking for another block in the later crossing. */
				const auto exit = FindExtraplanarSurfaceExit(path.route, physical, end);
				if (exit != end && std::next(exit) != end && train->lookahead && train->UsingRealisticBraking()) {
					const auto &ahead = *train->lookahead;
					int suffix = 0;
					for (auto it = end; it != std::next(exit);) {
						const auto &step = *--it;
						suffix += ExtraplanarTrackLength(step);
						if (!IsBuriedPortal(step)) continue;
						if (LookAheadJoinsBuriedEntry(ahead, step)) {
							distance = std::max(distance, ahead.reservation_end_position - ahead.current_position + suffix);
						}
						break;
					}
				}
				needs_following_block = near_signal || !train->UsingRealisticBraking() || distance <= retry_distance;
				/* An early rebuild can move the visible braking target back
				 * to an unseen intermediate signal. Let its sighting trigger
				 * the request if we can still brake safely at that point. */
				if (needs_following_block && !near_signal && !train->lookahead && path.end < path.route.size()) {
					const auto index = physical - path.route.begin();
					const auto sighting = BuriedLongReserveSighting(train, path, index, distance);
					needs_following_block = !(sighting && *sighting > 24 &&
							distance - (*sighting - 24) > retry_distance - ReservationRetryMargin(train)) &&
							MayRetryBuriedBlock(train, path, index, distance);
				}
				/* Recover a repeat order left at the old stopping boundary. */
				if (train->cur_speed == 0 && physical + 1 == end && path.end == path.route.size() &&
						train->current_order.IsType(OT_GOTO_STATION) && train->GetNumOrders() >= 2 &&
						train->last_station_visited == StationID::Invalid()) {
					const auto id = train->current_order.GetDestination().ToStationID();
					const Order *previous = train->GetOrder(train->cur_real_order_index == 0 ? train->GetNumOrders() - 1 : train->cur_real_order_index - 1);
					if (GetBuriedPlatformPosition(*physical, id.base()).has_value() && previous != nullptr &&
							previous->IsType(OT_GOTO_STATION) && previous->GetDestination() == id &&
							train->current_order.ShouldStopAtStation(train, id, false)) {
						train->last_station_visited = id;
						if (Company::Get(train->owner)->settings.remain_if_next_order_same_station) {
							TrainEnterStation(train, id);
							return true;
						}
					}
				}
				if (exit != end) ReserveBuriedExitAhead(train, &*physical, &*exit);
			} else if (train->UsingRealisticBraking() && !train->lookahead && begin != path.route.begin() + path.first) {
				/* A long unsignalled crossing may already own the outlet while
				 * the nose is outside the braking scan. Retry it without treating
				 * the intervening mouth as a stop or retrying a near request twice. */
				const auto far_front = FindTrainBuriedStep(front, path.route.begin() + path.first, begin);
				if (far_front != begin) {
					const auto exit = FindExtraplanarSurfaceExit(path.route, far_front, end);
					if (exit != end) ReserveBuriedExitAhead(train, &*far_front, &*exit);
				}
			}
		}
		if (!claims.contains(train->index)) return true;
		if (found_front) {
			const bool depot = train->current_order.IsType(OT_GOTO_DEPOT);
			const bool couple = train->current_order.IsType(OT_GOTO_COUPLE);
			const bool base_order = HasBuriedRailStationOrder(train);
			const bool unassigned = train->current_order.IsType(OT_NOTHING) && train->GetNumOrders() == 0;
			const auto &prior = claims.at(train->index);
			const auto last = prior.route.back();
			/* If a signal on the first interior tile changed after booking,
			 * an approach ending on the entrance has no stored suffix. */
			const bool suffix_retry = prior.suffix_discarded ||
					((base_order || unassigned) && IsBuriedPortal(last) && !IsBuriedPortalExit(last));
			if (train->reverse_distance > 1 && train->cur_speed == 0 && prior.end == prior.route.size() && !IsBuriedPortal(last)) {
				if (FinishBuriedWaypointRunoutAtBoundary(train)) return true;
				ReplanBuriedSuffix(train);
			} else if (train->reverse_distance == 0 && ((couple && train->cur_speed == 0) ||
					(prior.end == prior.route.size() && (suffix_retry ?
							(!IsBuriedPortalExit(last) && (depot || base_order || unassigned)) :
							(!IsBuriedPortal(last) && (depot || base_order)))))) {
				const auto target = train->current_order.GetDestination().ToStationID();
				const auto *workshop = depot ? GetOrderedBuriedRailDepot(train->current_order) : nullptr;
				const bool at_workshop = workshop != nullptr && last.tile == workshop->xy &&
						last.entry_level == workshop->buried_level && last.exit_level == workshop->buried_level;
				if (!at_workshop && (couple || depot || (suffix_retry && unassigned) || !GetBuriedPlatformPosition(last, target.base()).has_value() || train->last_station_visited == target)) {
					ReplanBuriedSuffix(train, start_couple);
				}
			}
			/* Redirection can replace the entire reserved range. Reacquire it. */
			if (!claims.contains(train->index)) return true;
			const auto &updated = claims.at(train->index);
			if (updated.end < updated.route.size()) {
				if (needs_following_block && !ExtendBuriedSignalBlocks(train)) ReplanBlockedUndergroundSignal(train);
			} else if (train->reverse_distance == 0 && train->cur_speed == 0 && here == updated.route.back().tile &&
					!IsBuriedPortalExit(updated.route.back()) &&
					!train->flags.Any({VehicleRailFlag::JustDecoupled, VehicleRailFlag::SameDirDecouplePending})) {
				const bool want_reverse = base_order ? ShouldReverseForBuriedStation(train) : ShouldReverseAtBuriedDeadEnd(train);
				if (want_reverse) {
					ReverseAtBuriedBoundary(train);
					return true;
				}
			}
		}
	}
	const auto current = claims.find(train->index);
	if (current == claims.end()) return true;
	const auto &path = current->second;
	const auto &boundary = path.route[path.end - 1];
	if (!boundary.MatchesPosition(here, front->z_pos)) return false;
	const auto next = next_tile(boundary);
	if (next == here) return false;
	if (IsBuriedPortal(boundary)) {
		if (!IsBuriedPortalExit(boundary) || IsChainedExtraplanarPortalExit(path.route, path.end - 1)) {
			/* A chained outlet is an interior portal pair, not a surface one.
			 * Wait like any other block boundary and let the retry path extend. */
			return false;
		}
		if (train->cur_speed != 0) return false;
		if (path.HasJoinedExit(here)) {
			const bool blocked = AllLayeredSurfaceStepsBlocked(train, here, next);
			if (blocked) DebugBuriedPortalWait(front, "exit-surface-blocked", here, next, boundary.direction);
			return blocked;
		}
		if (!train->UsingRealisticBraking()) return false;
		bool exit_unreachable = false;
		const bool reserved = ReserveBuriedExitAhead(train, &boundary, &boundary, true, {}, &exit_unreachable);
		if (!reserved) {
			/* A temporary surface conflict keeps waiting; an outlet that cannot
			 * reach the current order is a dead end and must be reversed out of,
			 * otherwise the train would hold here forever. */
			if (exit_unreachable && train->reverse_distance == 0 && !train->flags.Test(VehicleRailFlag::Reversing) &&
					((train->tick_counter % RESERVATION_RETRY_TICKS) == 0 || stuck_retry)) {
				const bool want_reverse = HasBuriedRailStationOrder(train) ?
						ShouldReverseForBuriedStation(train) : ShouldReverseAtBuriedDeadEnd(train);
				if (want_reverse) {
					ReverseAtBuriedBoundary(train);
					return true;
				}
			}
		}
		return !reserved;
	}
	if (signal_wait != nullptr && EndsBeforeBuriedSignal(path)) {
		/* As on surface rail, reaching the final pixel is not yet an
		 * attempt to cross. TrainController checks the actual move below. */
		if (train->cur_speed != 0) return false;
		*signal_wait = true;
	}
	if (train->cur_speed == 0 && SampleBuriedWait(train)) {
		DebugBuriedTrain(train, 2, "buried-rail: waiting at ({},{},{}) td={} order={} destination={} reverse_distance={} reserved={}/{} wait_counter={}",
				front->x_pos, front->y_pos, front->z_pos, static_cast<int>(boundary.direction), static_cast<int>(train->current_order.GetType()),
				train->current_order.GetDestination().base(), train->reverse_distance, path.end, path.route.size(), train->wait_counter);
	}
	return true;
}

/** A legacy cabless consist can turn in place on a straight, level stretch of its
 * committed route if both ends stay at exactly the same positions. */
static bool CanRestoreBuriedCab(const Train *consist)
{
	const Train *front = consist->GetMovingFront(), *back = consist->GetMovingBack();
	const auto claim = GetExtraplanarReservations().Claims().find(consist->index);
	if (!IsTrainOnBuriedRail(front) || claim == GetExtraplanarReservations().Claims().end() ||
			front->gcache.cached_veh_length != back->gcache.cached_veh_length) return false;
	const int dx = back->x_pos - front->x_pos, dy = back->y_pos - front->y_pos;
	if ((dx == 0) == (dy == 0)) return false;
	const int sx = (dx > 0) - (dx < 0), sy = (dy > 0) - (dy < 0);
	const auto &path = claim->second;
	const auto end = path.route.begin() + path.end;
	auto piece = std::find_if(path.route.begin() + path.first, end, [&](const auto &step) { return step.MatchesPosition(TileVirtXY(back->x_pos, back->y_pos), back->z_pos); });
	for (; piece != end; ++piece) {
		const auto heading = TileIndexDiffCByDiagDir(TrackdirToExitdir(piece->direction));
		if (piece->entry_level != piece->exit_level || piece->entry_level * int(TILE_HEIGHT) != front->z_pos ||
				TrackdirToTrack(piece->direction) != (dx == 0 ? TRACK_Y : TRACK_X) || heading.x != -sx || heading.y != -sy) return false;
		if (piece->tile == TileVirtXY(front->x_pos, front->y_pos)) break;
	}
	if (piece == end) return false;
	int space = 0;
	for (const Train *v = back; v != nullptr; v = v->GetMovingPrev()) {
		if (!IsTrainInsideRailTunnel(v) || v->tile != front->tile || v->direction != front->direction || v->IsDrivingBackwards() != front->IsDrivingBackwards() ||
				v->z_pos != front->z_pos || v->gv_flags.Any({GroundVehicleFlag::GoingUp, GroundVehicleFlag::GoingDown})) return false;
		const Train *next = v->GetMovingPrev();
		if (next == nullptr) break;
		const int gap = next->CalcNextVehicleOffset();
		if (v->x_pos - next->x_pos != sx * gap || v->y_pos - next->y_pos != sy * gap) return false;
		space += CoupleJointOffset(v->gcache.cached_veh_length, next->gcache.cached_veh_length, !v->IsDrivingBackwards());
	}
	return space == std::max(abs(dx), abs(dy));
}

/** Whether full flipping should restore a driving cab before normal travel. */
bool Train::NeedsCabFlip() const
{
	const Train *consist = this;
	if (_settings_game.difficulty.train_flip_reverse_allowed != TrainFlipReversingAllowed::All ||
			!(consist->tcache.cached_tflags & TCF_NO_DRIVING_CAB) || !consist->GetMovingBack()->CanLeadTrain() ||
			consist->current_order.IsType(OT_GOTO_COUPLE) || consist->current_order.IsAnyLoadingType() ||
			IsHoldingForCouple(consist) || consist->flags.Test(VehicleRailFlag::Reversing)) return false;
	if (IsTrainInsideRailTunnel(consist->GetMovingFront())) return CanRestoreBuriedCab(consist);
	for (const Train *u = consist->First(); u != nullptr; u = u->Next()) {
		if ((u->track & (TRACK_BIT_WORMHOLE | TRACK_BIT_DEPOT)) || IsTrainInsideRailTunnel(u)) return false;
	}
	return true;
}

/**
 * Calculates the maximum speed information of the vehicle under its current conditions.
 * @return Maximum speed information of the vehicle.
 */
/** Physical stop on a buried or bridge platform, measured from its start. */
static int GetPlatformStopOffset(const Train *front, const BaseStation *st, int platform_length, const Order *order)
{
	/* Match GetTrainStopLocation: apply the centre correction once. Including
	 * the lookahead margin would leave the tail of an exact-fit train outside. */
	const int stop = GetOrderedPlatformStop(front->Primary(), order, platform_length, st->index);
	return stop - (front->gcache.cached_veh_length + (front->IsDrivingBackwards() ? 2 : 1)) / 2;
}

/** Distance from a position on the platform axis to the ordered stopping point. */
static int PlatformStopDistanceAt(const Train *front, const BaseStation *st, const TileArea &a, DiagDirection dir, int position)
{
	const bool axis_x = DiagDirToAxis(dir) == Axis::X;
	const bool increasing = dir == DiagDirection::SW || dir == DiagDirection::SE;
	const int begin = (axis_x ? TileX(a.tile) : TileY(a.tile)) * TILE_SIZE;
	const int length = (axis_x ? a.w : a.h) * TILE_SIZE;
	const int stop = GetPlatformStopOffset(front, st, length, &front->Primary()->current_order);
	const int offset = std::clamp(stop, 0, length - 1);
	return increasing ? begin + offset - position : position - (begin + length - 1 - offset);
}

/** How far the vehicle has travelled through the directed rail piece. */
static int GetBuriedPieceProgress(const Train *front, Trackdir td)
{
	if (IsDiagonalTrackdir(td)) {
		const DiagDirection dir = TrackdirToExitdir(td);
		const int offset = ((DiagDirToAxis(dir) == Axis::X) ? front->x_pos : front->y_pos) & TILE_UNIT_MASK;
		return (dir == DiagDirection::SE || dir == DiagDirection::SW) ? offset : int(TILE_SIZE) - 1 - offset;
	}
	return GetTrainStraightTrackOffset(TrackdirToDirection(td), front->x_pos, front->y_pos);
}

/** Distance from the nose to the ordered stopping point, in pixels. */
static std::optional<int> LayeredStationStopDistance(const Train *front)
{
	if (front->track != TRACK_BIT_WORMHOLE && !IsTrainOnExtraplanarRail(front) && !front->vehstatus.Test(VehState::Hidden)) return {};
	const Train *train = front->Primary();
	if (train->current_order.IsType(OT_GOTO_COUPLE) || !HasBuriedRailStationOrder(train)) return {};
	if (IsTrainOnBuriedRail(front) && train->current_order.IsType(OT_GOTO_WAYPOINT) &&
			train->current_order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) return {};
	const BaseStation *st = BaseStation::GetIfValid(train->current_order.GetDestination().ToStationID());
	if (st == nullptr || (!train->current_order.ShouldStopAtStation(train, st->index, Waypoint::IsExpected(st)) &&
			!TrainShouldStopAtCoupleCheckpoint(train, st->index))) return {};

	if (IsTrainOnBuriedRail(front)) {
		const auto piece = GetTrainBuriedPosition(front);
		if (!piece.has_value()) return {};
		const uint16_t facility = st->index.base();
		const auto pos = GetBuriedPlatformPosition(*piece, facility);
		if (!pos.has_value()) return {};
		const int level = piece->entry_level;
		const int ahead = GetBuriedPlatformLengthAhead(level, *pos, facility);
		const int length = GetBuriedPlatformLength(level, *pos, facility);
		const int progress = GetBuriedPieceProgress(front, pos->td);
		return ahead - progress - (length - GetPlatformStopOffset(front, st, length, &train->current_order));
	}

	/* Bridge decks are straight runs of full tiles, so the deck rectangle is exact. */
	const TileArea a = GetLayeredRailPlatformArea(front, st, true);
	if (a.IsEmpty()) return {};
	const auto dir = DirToDiagDir(front->GetMovingDirection());
	return PlatformStopDistanceAt(front, st, a, dir, DiagDirToAxis(dir) == Axis::X ? front->x_pos : front->y_pos);
}

/** Verify the committed connections between the physical tunnel and the
 * preview's entrance. An intermediate tunnel contributes signals to the
 * native preview, but its local speed restrictions and stops are evaluated
 * by buried braking. Keep the nearer horizon if that evaluation is needed. */
static bool HasBrakingLinkToBuriedEntry(const auto &path,
		std::vector<UndergroundRouteStep>::const_iterator physical, std::vector<UndergroundRouteStep>::const_iterator entry,
		int limit)
{
	auto exit = FindExtraplanarSurfaceExit(path.route, physical, entry);
	while (exit != entry && path.HasJoinedExit(exit->tile)) {
		const auto next = std::next(exit);
		if (next == entry) return true;
		if (!IsBuriedPortal(*next) || IsBuriedPortalExit(*next)) return false;
		exit = FindExtraplanarSurfaceExit(path.route, next, entry);
		if (exit == entry) return false;
		for (auto step = next; step <= exit; ++step) {
			if (step->direction != next->direction) return false;
			const auto *rail = FindExtraplanarRailPiece(*step);
			if (rail != nullptr && rail->HasFacility()) return false;
			if (const auto *prog = BuriedProgramFacing(*step); prog != nullptr && (prog->actions_used_flags & TRPAUF_SPEED_RESTRICTION)) return false;
			const auto portal = GetExtraplanarPortalInfo(step->tile);
			const uint32_t label = rail != nullptr ? rail->label :
					(portal.has_value() ? portal->rail_label : 0);
			const RailType type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(label));
			if (type == INVALID_RAILTYPE) return false;
			const uint16_t speed = GetRailTypeInfo(type)->max_speed;
			if (speed != 0 && speed < limit) return false;
		}
	}
	return false;
}

/** A saved, detached reservation can fill the entire surface link between
 * two mouths. There is no free surface tile at which prefix recovery can
 * stop. Only the two unclaimed mouths can prove this isolated case. */
static void RecoverDetachedPortalLink(const UndergroundRouteStep &exit, TileIndex first)
{
	if (PortalExitReservationAttempt::IsActive() || IsRailTunnelBridgeTile(exit.tile)) return;
	const Track track = TrackdirToTrack(exit.direction);
	if (!IsDiagonalTrack(track) || !HasExtraplanarPortal(exit.tile)) return;
	const TrackBits bits = TrackToTrackBits(track);
	const auto direction = TrackdirToExitdir(exit.direction);
	if (GetUndergroundApproach(first, ReverseTrackdir(exit.direction)) != exit.tile) return;

	std::vector<TileIndex> link;
	TileIndex tile = first;
	while (IsPlainRailTile(tile)) {
		if (link.size() >= 64 || HasSignals(tile) || GetTrackBits(tile) != bits ||
				GetReservedTrackbits(tile) != bits || GetTrainForReservation(tile, track) != nullptr) return;
		link.push_back(tile);
		tile = TileAddByDiagDir(tile, direction);
	}
	if (link.empty() || GetUndergroundApproach(link.back(), exit.direction) != tile) return;
	for (TileIndex mouth : {exit.tile, tile}) {
		const auto portal = GetBuriedRailPortal(mouth);
		if (!portal || GetReservedTrackbits(mouth) != TRACK_BIT_NONE ||
				GetExtraplanarReservations().GetReservedTracks(mouth, portal->entry_level) != TRACK_BIT_NONE) return;
		const auto *rail = GetExtraplanarRailPieceExact(portal->entry_level, mouth);
		if (rail != nullptr && (rail->signals != 0 || rail->signal_programs[track] != 0)) return;
	}
	for (const auto &[id, path] : GetExtraplanarReservations().Claims()) {
		if (path.HasJoinedExit(exit.tile) || path.HasJoinedExit(tile)) return;
		for (size_t i = path.first; i < path.end; ++i) {
			if (path.route[i].tile == exit.tile || path.route[i].tile == tile) return;
		}
	}
	const auto touches = [&](TileIndex t) {
		return t == exit.tile || t == tile || std::ranges::find(link, t) != link.end();
	};
	for (const Train *part : Train::Iterate()) {
		if (touches(part->tile) || touches(TileVirtXY(part->x_pos, part->y_pos)) ||
				(part->lookahead && touches(part->lookahead->reservation_end_tile))) return;
	}
	for (const auto t : link) UnreserveRailTrack(t, track);
}

static bool TryReserveBuriedEntry(Train *train, TileIndex tile, Trackdir td, bool approaching)
{
	const auto mouth = GetUndergroundApproach(tile, td);
	if (mouth == INVALID_TILE) return false;
	const Track track = TrackdirToTrack(td);
	if (IsPlainRailTile(tile)) {
		if (HasOnewaySignalBlockingTrackdir(tile, td) || (HasSignalOnTrack(tile, track) &&
				(IsRestrictedSignal(tile) || (!IsPbsSignal(GetSignalType(tile, track)) &&
				GetSignalStateByTrackdir(tile, td) != SignalState::Green)))) return false;
	} else if (IsRailDepotTile(tile)) {
		/* Only the departing train may reserve directly from the depot door. */
		if (approaching || train->tile != tile || train->GetMovingFront()->track != TRACK_BIT_DEPOT) return false;
	} else {
		/* A through platform or an unsignalled span can end immediately at
		 * a portal. Join before the nose arrives only when native PBS proves
		 * that this exact directed endpoint belongs to the approaching train. */
		const Train *front = train->GetMovingFront();
		if (TileVirtXY(front->x_pos, front->y_pos) != tile || front->GetVehicleTrackdir() != td) {
			if (!approaching || train->lookahead == nullptr || train->lookahead->reservation_end_tile != tile ||
					train->lookahead->reservation_end_trackdir != td || !HasReservedTracks(tile, TrackToTrackBits(track)) ||
					GetTrainForReservation(tile, track) != train || !TrainReservationPassesThroughTrackdir(train, tile, td)) return false;
		}
		if (IsRailStationTile(tile)) {
			if (GetRailStationTrack(tile) != track || train->current_order.ShouldStopAtStation(train,
					GetStationIndex(tile), IsRailWaypointTile(tile))) return false;
		} else if (!IsRailTunnelBridgeTile(tile) || IsTunnelBridgeWithSignalSimulation(tile) ||
				GetTunnelBridgeExitTrackdir(tile) != td) return false;
	}

	/* An unassigned train can already be standing at a portal, or
	 * inherit a reservation ending immediately before it on load. Use
	 * the same directed safe-position search as on ordinary track. */
	if (CanUseUndergroundEntrance(train, mouth) && HasExtraplanarRailBeyondPortal(mouth) &&
			(train->current_order.IsType(OT_NOTHING) || (train->current_order.IsBaseStationOrder() &&
			train->vehicle_flags.Test(VehicleFlag::PathfinderLost) && FindUndergroundConnections(mouth).exits.empty())) &&
			UndergroundStationApproach(train, tile, td).empty()) {
		if (approaching && (!HasReservedTracks(tile, TrackToTrackBits(track)) ||
				!TrainReservationPassesThroughTrackdir(train, tile, td) || FindForeignTrainOnReservation(train) != nullptr)) return false;
		if (!YapfTrainFindNearestSafeTile(train, tile, td, false)) return false;
		if (approaching) FillTrainReservationLookAhead(train);
		return true;
	}

	auto route = UndergroundStationApproach(train, tile, td);
	const bool reaches_order = !route.empty();
	if (!reaches_order) route = GetBuriedRouteFromBoundary(train, tile, td, mouth);
	if (route.empty()) return false;
	size_t needed = 0;
	bool needs_outlet = false;
	if (!reaches_order && !GetExtraplanarReservations().HasEntryWaitingPosition(route, train->gcache.cached_total_length)) {
		if (approaching) {
			const auto previous = GetExtraplanarReservations().Claims().find(train->index);
			const auto *ahead = train->lookahead.get();
			/* Native PBS can already include the surface continuation of
			 * a booked outlet without setting BuriedExitApproach. Check the
			 * committed, directed connection to this entrance before deciding
			 * to wait for a later retry at the braking boundary. */
			const bool from_previous_outlet = ahead != nullptr &&
					(ahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach) ||
							(ahead->reservation_end_tile == tile && ahead->reservation_end_trackdir == td &&
									previous != GetExtraplanarReservations().Claims().end() &&
									previous->second.end == previous->second.route.size() &&
									previous->second.HasJoinedExit(previous->second.route.back().tile) &&
									BuriedExitReservationPassesThroughTrackdir(train, tile, td, previous->second.route.back().tile)));
			/* A short block can require booking through to the next outlet.
			 * The reservation transaction handles ordinary slot rules while
			 * extending from the preceding outlet. */
			uint length = 0;
			for (size_t i = 0; i < route.size(); ++i) {
				if (BuriedSignalStyle(route[i])) {
					if (length >= train->gcache.cached_total_length) { needed = i; break; }
					if (const auto *program = BuriedProgramFacing(route[i]); program != nullptr &&
							(!from_previous_outlet || (program->actions_used_flags & ~(TRPAUF_SLOT_ACQUIRE | TRPAUF_SLOT_CONDITIONALS)) != 0)) return false;
				}
				length += ExtraplanarTrackLength(route[i]);
			}
			if (needed == 0) {
				if (train->lookahead == nullptr || !IsBuriedPortalExit(route.back()) || (!HasBuriedRailStationOrder(train) && !train->current_order.IsType(OT_GOTO_DEPOT))) return false;
				/* A clear, unsignalled crossing is part of the surface block.
				 * Retry on the ordinary PBS cadence even before braking range.
				 * Do not advance a controlled signal's slot or aspect checks. */
				if (!from_previous_outlet && HasReservationBrakingRoom(train, ReservationRetryMargin(train)) &&
						(train->tick_counter % RESERVATION_RETRY_TICKS != 0 ||
						std::ranges::any_of(route, [](const auto &piece) {
							return BuriedSignalStyle(piece) || BuriedProgramFacing(piece) != nullptr;
						}))) return false;
				/* The native preview follows every bend of a booked crossing.
				 * Only extend the curved case across unsignalled, unprogrammed rail. */
				const auto mouth_info = GetExtraplanarPortalInfo(mouth);
				const bool curved = std::ranges::any_of(route, [&](const auto &piece) { return piece.direction != route.front().direction; });
				if (!mouth_info.has_value() || std::ranges::any_of(route, [&](const auto &piece) {
					const auto *rail = FindExtraplanarRailPiece(piece);
					return (curved && (BuriedSignalStyle(piece) || BuriedProgramFacing(piece) != nullptr)) ||
							(rail != nullptr && (rail->HasFacility() || rail->label != mouth_info->rail_label));
				})) return false;
				needed = route.size();
				needs_outlet = true;
			}
			if (!GetExtraplanarReservations().IsFree(std::span(route).first(needed))) return false;
		} else if (IsBuriedPortalExit(route.back()) &&
				std::ranges::none_of(route, [](const auto &piece) {
					return BuriedSignalStyle(piece) || BuriedProgramFacing(piece) != nullptr;
				})) {
			/* A retry with the nose at the entrance (including a depot
			 * departure) needs the same continuation as an advance request. */
			needed = route.size();
			needs_outlet = true;
		}
		const auto &exit = route.back();
		if (needs_outlet && IsSafeWaitingPosition(train, exit.tile, exit.direction, false, _settings_game.pf.forbid_90_deg)) {
			/* A real PBS signal immediately beyond the mouth can protect it. */
			if (!IsWaitingPositionFree(train, exit.tile, exit.direction, _settings_game.pf.forbid_90_deg)) return false;
			needs_outlet = false;
		}
		/* A train that cannot fit before an interior signal must not enter
		 * towards a surface approach already booked in the opposite direction. */
		CFollowTrackRail follower(train);
		if (IsBuriedPortalExit(exit) && follower.FollowFromUndergroundExit(exit.tile, TrackdirToExitdir(exit.direction))) {
			if (approaching && needs_outlet && (train->tick_counter & 63) == 0 &&
					GetReservedTrackbits(follower.new_tile) != TRACK_BIT_NONE) {
				RecoverDetachedPortalLink(exit, follower.new_tile);
			}
			auto candidates = SetTrackdirBitIterator(follower.new_td_bits);
			if (std::none_of(candidates.begin(), candidates.end(), [&](Trackdir next) {
				const Track track = TrackdirToTrack(next);
				return !TrackOverlapsTracks(GetReservedTrackbits(follower.new_tile), track) && !HasBuriedExitConflict(train, follower.new_tile, track);
			})) return false;
		}
		}

	TraceRestrictSlotReservation slots(train->index);
	const auto owned = GetExtraplanarReservations().Claims().find(train->index);
	bool cancel_couple_contact = false;
	if (train->current_order.IsType(OT_GOTO_COUPLE) && IsCoupleTargetBuried(train)) {
		Train *target = Train::GetIfValid(train->Primary()->couple_target);
		if (target == nullptr) return false;
		const VehicleID moving = train->index;
		if (!GetExtraplanarReservations().AuthorizeCoupleContact(moving, target->Primary()->index, route.back())) return false;
		cancel_couple_contact = true;
	}
	const auto cancel_contact = scope_guard([&]() {
		if (cancel_couple_contact) GetExtraplanarReservations().CancelCoupleContact(train->index);
	});
	const bool reserved = owned == GetExtraplanarReservations().Claims().end() ?
			GetExtraplanarReservations().TryReserve(train->index, route) :
			IsBuriedPortalExit(owned->second.route.back()) && GetExtraplanarReservations().TryReserveFollowingPortal(train->index, route);
	if (reserved && needed != 0) {
		const auto &claim = GetExtraplanarReservations().Claims().at(train->index);
		const size_t end = claim.route.size() - route.size() + needed;
		while (claim.end < end) {
			if (!GetExtraplanarReservations().ExtendAtSignal(train->index)) break;
		}
		if (needs_outlet && claim.end == end && !claim.HasJoinedExit(route.back().tile)) {
			auto approach = std::move(train->lookahead);
			const int to_entry = approaching && approach ? std::max(0, approach->reservation_end_position - approach->current_position) :
					std::max(0, GetTileMarginInFrontOfTrain(train->GetMovingFront()));
			const int distance = to_entry + ExtraplanarTrackLength(route.front());
			ReserveBuriedExitAhead(train, &claim.route[end - route.size()], &claim.route[end - 1], true, distance);
			if (approach) train->lookahead = std::move(approach);
		}
		/* A long unsignalled crossing is not a waiting block. Commit the
		 * approach only with its directed continuation, regardless of grade
		 * or available braking distance. Preserve earlier claims on failure. */
		if (claim.end < end || (needs_outlet && !claim.HasJoinedExit(route.back().tile))) {
			if (owned == GetExtraplanarReservations().Claims().end()) GetExtraplanarReservations().ReleaseThrough(train->index, route.size());
			else GetExtraplanarReservations().RollbackFollowingPortal(train->index, route.size());
			return false;
		}
		if (needs_outlet) FillTrainReservationLookAhead(train);
	}
	if (reserved) {
		AnnounceBuriedPortalReservation(train, route.front());
		slots.Commit(train);
	}
	if (reserved && reaches_order) train->HandlePathfindingResult(true);
	if (reserved) cancel_couple_contact = false;
	return reserved;
}

static void ExtendBuriedEntryLookAhead(Train *train)
{
	if (!train->UsingRealisticBraking() || train->lookahead == nullptr ||
			train->reverse_distance != 0 || train->flags.Test(VehicleRailFlag::Reversing)) return;
	const Train *front = train->GetMovingFront();
	const auto found = GetExtraplanarReservations().Claims().find(train->index);
	/* Keep the rear's previous tunnel reservation when the front approaches
	 * another portal across a short surface link. Append the next block
	 * through the same directed entrance and native PBS checks. */
	const bool has_claim = found != GetExtraplanarReservations().Claims().end();
	const auto &preview = *train->lookahead;
	const auto mouth = IsValidTrackdir(preview.reservation_end_trackdir) ?
			GetUndergroundApproach(preview.reservation_end_tile, preview.reservation_end_trackdir) : INVALID_TILE;
	if (mouth == INVALID_TILE) return;
	const auto matches_entry = [&](const auto &step) {
		return MatchesBuriedEntrance(step, mouth, preview.reservation_end_trackdir);
	};
	const bool next_portal = has_claim && found->second.end == found->second.route.size() &&
			IsBuriedPortalExit(found->second.route.back()) &&
			std::none_of(found->second.route.begin() + found->second.first, found->second.route.end(), matches_entry);
	if ((IsTrainOnExtraplanarRail(front) || front->vehstatus.Test(VehState::Hidden)) && !preview.flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach)) {
		if (IsTrainOnBuriedRail(front)) {
			/* Native PBS can already own the surface link beyond the current
			 * tunnel without setting BuriedExitApproach. Verify the directed
			 * route from the nose's outlet before appending the next tunnel. */
			if (!next_portal) return;
			const auto &path = found->second;
			const auto end = path.route.end();
			const auto tile = TileVirtXY(front->x_pos, front->y_pos);
			const auto physical = std::find_if(path.route.begin() + path.first, end, [&](const auto &step) {
				return step.MatchesPosition(tile, front->z_pos) && step.direction == front->GetVehicleTrackdir();
			});
			const auto exit = FindExtraplanarSurfaceExit(path.route, physical, end);
			if (exit == end || !BuriedReservationReachesLookAhead(train, exit->tile)) return;
		} else if (!IsTrainInsideRailTunnel(front)) {
			return;
		}
	}
	if (!has_claim || next_portal) {
		/* Join the owned surface path to a real underground stop or signal
		 * boundary before braking for the end of the surface reservation. */
		const auto &ahead = *train->lookahead;
		const auto td = ahead.reservation_end_trackdir;
		const auto tile = ahead.reservation_end_tile;
		const bool unassigned = train->current_order.IsType(OT_NOTHING);
		if ((!unassigned && !HasBuriedRailStationOrder(train) && !train->current_order.IsType(OT_GOTO_DEPOT)) || !IsValidTrackdir(td) ||
				GetUndergroundApproach(tile, td) == INVALID_TILE ||
				!HasReservedTracks(tile, TrackToTrackBits(TrackdirToTrack(td)))) return;
		/* Keep a nearer ordered stop ahead of the portal on the native
		 * path; that stop can change both the order and the direction. */
		for (const auto &item : ahead.items) {
			if (item.type == TRLIT_STATION && item.end > ahead.current_position &&
					item.end <= ahead.reservation_end_position &&
					train->current_order.ShouldStopAtStation(train, StationID{static_cast<StationID::BaseType>(item.data_id)}, false)) return;
		}
		if (unassigned && train->tick_counter % RESERVATION_RETRY_TICKS != 0) return;
		if (!TryReserveBuriedEntry(train, tile, td, true) && !unassigned && !HasReservationBrakingRoom(train, ReservationRetryMargin(train))) {
			/* Book the tunnel and its surface continuation in one native PBS
			 * transaction while the train still has room to brake. */
			const TileIndex mouth = GetUndergroundApproach(tile, td);
			PBSTileInfo reserved;
			bool path_found = false;
			YapfTrainChooseTrack(train, mouth, TrackdirToExitdir(td), TRACK_BIT_NONE, path_found, true, &reserved, nullptr);
			if (reserved.okay) FillTrainReservationLookAhead(train);
		}
		return;
	}
	const auto &path = found->second;
	const auto booked_end = path.route.begin() + path.end;
	const auto entry = std::find_if(path.route.begin() + path.first, booked_end, matches_entry);
	if (entry == booked_end) return;
	/* Include the remaining surface approach when deciding whether to renew
	 * the first underground blocks. A native reservation may reach the
	 * portal long before the train needs to brake for an underground signal. */
	const auto &ahead = *train->lookahead;
	int distance = std::max(0, ahead.reservation_end_position - ahead.current_position);
	int lowest_z = front->z_pos;
	for (auto it = entry; it != booked_end; ++it) {
		const auto &step = *it;
		distance += ExtraplanarTrackLength(step);
		lowest_z = std::min(lowest_z, std::min(step.entry_level, step.exit_level) * int(TILE_HEIGHT));
	}
	/* Keep programmed signals on the normal passage and retry path. */
	const auto retry = BuriedReservationRetryDistance(train, front->z_pos, lowest_z);
	if (distance > retry) {
		/* A short surface link can end at the first signal in the next
		 * tunnel. Request only its final outlet block while the preceding aspect
		 * is still visible if waiting for the next indication would force
		 * braking at the join. The normal aspect calculation still applies. */
		if (_settings_game.vehicle.realistic_braking_aspect_limited != TRBALM_ON || _extra_aspects == 0 ||
				!ahead.flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach) ||
				path.end + 1 != path.route.size() || !IsBuriedPortalExit(path.route.back()) ||
				ahead.lookahead_end_position < ahead.reservation_end_position ||
				ahead.next_extend_position <= ahead.current_position ||
				ahead.reservation_end_position - ahead.next_extend_position > retry) return;
		const bool visible = std::ranges::any_of(ahead.items, [&](const auto &item) {
			return item.type == TRLIT_SIGNAL && HasBit(item.data_aux, TRSLAI_BURIED) &&
					item.start >= ahead.current_position && item.start <= ahead.current_position + 24;
		});
		if (!visible) return;
	}
	if (path.end < path.route.size()) {
		if (BuriedProgramFacing(path.route[path.end]) != nullptr ||
				(distance <= retry && !MayRetryBuriedBlock(train, path, entry - path.route.begin(), distance)) ||
				!ExtendBuriedSignalBlocks(train)) return;
		const auto &claims = GetExtraplanarReservations().Claims();
		const auto next = claims.find(train->index);
		if (next == claims.end()) return;
		const auto &updated = next->second;
		if (updated.end == updated.route.size() && !updated.route.empty() && updated.HasJoinedExit(updated.route.back().tile)) FillTrainReservationLookAhead(train);
	} else if (IsBuriedPortalExit(path.route.back()) && !path.HasJoinedExit(path.route.back().tile) &&
			(HasBuriedRailStationOrder(train) || train->current_order.IsType(OT_GOTO_DEPOT) || train->current_order.IsType(OT_NOTHING)) &&
			(train->tick_counter % RESERVATION_RETRY_TICKS) == 0) {
		/* A tunnel can already be booked to its outlet. In normal
		 * braking mode, ordinary signals inside this owned block do not
		 * prevent requesting the next surface block. Leave programmed
		 * signals, legacy portals and aspect-limited previews on their
		 * existing path. */
		const auto mouth_info = GetExtraplanarPortalInfo(mouth);
		const bool curved = std::any_of(entry, booked_end, [&](const auto &step) { return step.direction != entry->direction; });
		const bool plain = mouth_info.has_value() && std::all_of(entry, booked_end, [&](const auto &step) {
			const auto *rail = FindExtraplanarRailPiece(step);
			if (curved && (BuriedSignalStyle(step) || BuriedProgramFacing(step) != nullptr)) return false;
			if (BuriedSignalStyle(step) && (_settings_game.vehicle.realistic_braking_aspect_limited != TRBALM_OFF ||
					IsExtraplanarPortal(step) || BuriedProgramFacing(step) != nullptr)) return false;
			return rail == nullptr || (!rail->HasFacility() &&
					rail->label == mouth_info->rail_label);
		});
		if (plain) {
			const int to_entry = std::max(0, ahead.reservation_end_position - ahead.current_position) + ExtraplanarTrackLength(*entry);
			auto approach = std::move(train->lookahead);
			ReserveBuriedExitAhead(train, &*entry, &path.route.back(), false, to_entry);
			train->lookahead = std::move(approach);
			if (path.HasJoinedExit(path.route.back().tile)) {
				FillTrainReservationLookAhead(train);
				return;
			}
		}
		PBSTileInfo reserved;
		bool path_found = false;
		YapfTrainChooseTrack(train, mouth, TrackdirToExitdir(entry->direction), TRACK_BIT_NONE, path_found, true, &reserved, nullptr);
		if (reserved.okay) FillTrainReservationLookAhead(train);
	}
}

/** Follow only via points actually booked in this direction. Start the
 * platform search after the last such point, not on an earlier visit. */
static const Order *GetBuriedApproachOrder(const Train *train, auto &first, const auto end)
{
	const Order *order = &train->current_order;
	VehicleOrderID index = train->cur_real_order_index;
	uint remaining = train->GetNumOrders();
	while (order->IsType(OT_GOTO_WAYPOINT)) {
		const auto id = order->GetDestination().ToStationID();
		if (order->GetWaypointFlags().Test(OrderWaypointFlag::Reverse) || order->ShouldStopAtStation(train, id, true) ||
				(order == &train->current_order && TrainShouldStopAtCoupleCheckpoint(train, id))) break;
		first = std::find_if(first, end, [&](const auto &step) { return GetBuriedPlatformPosition(step, id.base()).has_value(); });
		if (first == end) return nullptr;
		++first;
		order = NextBuriedViaOrder(train, *order, index, remaining);
		if (order == nullptr || !order->IsBaseStationOrder()) return nullptr;
	}
	return order;
}

static bool ApplyBuriedBrakingHorizon(const Train *train, int &limit, bool from_surface = false, bool stop_at_exit = true, int *strict_limit = nullptr)
{
	const Train *front = train->GetMovingFront();
	if (!from_surface && !IsTrainOnExtraplanarRail(front) && !front->vehstatus.Test(VehState::Hidden)) return false;
	const auto claim = GetExtraplanarReservations().Claims().find(train->index);
	if (claim == GetExtraplanarReservations().Claims().end()) return false;
	const auto &path = claim->second;
	const auto begin = path.route.begin() + path.first;
	const auto end = path.route.begin() + path.end;
	auto here = begin;
	int distance;
	if (from_surface) {
		const auto &ahead = *train->lookahead;
		/* Continue the native braking distance only where this train's surface
		 * and underground reservations meet on the same directed rail. */
		here = std::find_if(begin, end, [&](const auto &step) { return LookAheadJoinsBuriedEntry(ahead, step); });
		if (here == end) return false;
		if ((IsTrainOnExtraplanarRail(front) || front->vehstatus.Test(VehState::Hidden)) && !ahead.flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach)) {
			if (IsTrainOnBuriedRail(front)) {
				const auto tile = TileVirtXY(front->x_pos, front->y_pos);
				const auto physical = std::find_if(begin, here, [&](const auto &step) {
					return step.MatchesPosition(tile, front->z_pos) && step.direction == front->GetVehicleTrackdir();
				});
				/* The native preview can end at the next entrance while the nose is
				 * still in the preceding tunnel. Use it only when that mouth owns
				 * the committed surface connection to this particular entrance. */
				if (!HasBrakingLinkToBuriedEntry(path, physical, here, limit)) {
					return ApplyBuriedBrakingHorizon(train, limit);
				}
				/* Evaluate local speed limits and ordered stops before using the next
				 * tunnel's horizon. The native view already carries the signals
				 * through this committed crossing. */
				ApplyBuriedBrakingHorizon(train, limit, false, false);
			} else if (!IsTrainInsideRailTunnel(front)) {
				return false;
			}
		}
		distance = std::max(0, ahead.reservation_end_position - ahead.current_position) + TILE_SIZE;
	} else {
		here = FindTrainBuriedStep(front, begin, end);
		if (here == end) return false;
		distance = BuriedTrackMargin(front, *here);
	}
	if (IsBuriedPortalExit(*here) && !IsChainedExtraplanarPortalExit(path.route, here - path.route.begin())) {
		if (stop_at_exit) LimitSpeedFromLookAhead(limit, TrainDecelerationStats(train, front->z_pos), 0, distance, 0, 0);
		return true;
	}
	int lowest_z = front->z_pos;
	/* At most two half-tile steps per tile of the braking horizon below. */
	auto first_stop = here;
	const auto *order = GetBuriedApproachOrder(train, first_stop, here + std::min<size_t>(end - here, 1 + 2 * 64));
	const BaseStation *station = order == nullptr || order->IsType(OT_GOTO_COUPLE) ? nullptr :
			(HasBuriedRailStationOrder(*order, train) ? BaseStation::GetIfValid(order->GetDestination().ToStationID()) : nullptr);
	if (station != nullptr && ((order->IsType(OT_GOTO_WAYPOINT) && order->GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) ||
			(!order->ShouldStopAtStation(train, station->index, Waypoint::IsExpected(station)) &&
					(order != &train->current_order || !TrainShouldStopAtCoupleCheckpoint(train, station->index))) ||
			LayeredStationStopDistance(front).has_value())) station = nullptr;
	int stop_distance = INT_MAX;
	const TrainDecelerationStats stats(train, front->z_pos);
	const bool read_signals = stop_at_exit && _settings_game.vehicle.realistic_braking_aspect_limited == TRBALM_ON && _extra_aspects != 0;
	TrainReservationLookAhead signal_view{};
	if (read_signals) {
		const int position = distance - ExtraplanarTrackLength(*here);
		if (!from_surface) AddPreviousBuriedSignal(signal_view, path.route.data(), &*here, position);
		if (const auto style = BuriedSignalStyle(*here)) AddBuriedLookAheadSignal(signal_view, *here, position, *style);
	}
	/* Measure from the nose, including the remaining usable part of the
	 * current tile. Cap work on long uninterrupted straight lines. */
	uint32_t previous_label = 0;
	auto it = std::next(here);
	for (; it != end && distance < 64 * int(TILE_SIZE); ++it) {
		const int level = std::min(it->entry_level, it->exit_level);
		if (read_signals) {
			if (const auto style = BuriedSignalStyle(*it)) AddBuriedLookAheadSignal(signal_view, *it, distance, *style);
		}
		lowest_z = std::min(lowest_z, level * int(TILE_HEIGHT));
		const auto *rail = GetExtraplanarRailPieceExact(level, it->tile);
		const auto portal = rail == nullptr ? GetExtraplanarPortalInfo(it->tile) : std::nullopt;
		const auto label = rail != nullptr ? rail->label :
				(portal.has_value() ? portal->rail_label : 0);
		if (label != 0 && label != previous_label) {
			const RailType type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(label));
			if (type != INVALID_RAILTYPE && GetRailTypeInfo(type)->max_speed != 0) {
				LimitSpeedFromLookAhead(limit, stats, 0, distance, GetRailTypeInfo(type)->max_speed, lowest_z - front->z_pos);
			}
		}
		previous_label = label;
		if (const auto *prog = BuriedProgramFacing(*it); prog != nullptr && (prog->actions_used_flags & TRPAUF_SPEED_RESTRICTION)) {
			TraceRestrictProgramInput input(it->tile, it->direction, &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
			assert(rail != nullptr);
			input.buried_signal_owner = static_cast<Owner>(rail->owner);
			input.buried_signal_level = level;
			TraceRestrictProgramResult out;
			prog->Execute(train, input, out);
			if ((out.flags & TRPRF_SPEED_RESTRICTION_SET) && out.speed_restriction != 0) LimitSpeedFromLookAhead(limit, stats, 0, distance, out.speed_restriction, lowest_z - front->z_pos);
		}
		if (station != nullptr && it >= first_stop) {
			/* Same platform walk as the arrival test: braking aims at the point
			 * where the nose will have to stop, not at a tile rectangle. */
			const uint16_t facility = station->index.base();
			const RailPlatformPosition entry{it->tile, it->direction};
			if (IsBuriedPlatformPosition(level, entry, facility)) {
				const int ahead = GetBuriedPlatformLengthAhead(level, entry, facility);
				const int length = GetBuriedPlatformLength(level, entry, facility);
				const int stop = GetPlatformStopOffset(front, station, length, order);
				/* The nose enters this piece at progress 0. */
				stop_distance = distance + ahead - (length - stop);
				station = nullptr;
			}
		}
		distance += IsDiagonalTrackdir(it->direction) ? TILE_SIZE : TILE_SIZE / 2;
		if (IsBuriedPortalExit(*it) && !IsChainedExtraplanarPortalExit(path.route, it - path.route.begin())) break;
	}
	const bool end_is_boundary = it == end || (stop_at_exit && IsBuriedPortalExit(*it));
	/* The entry approach is still supervised by its native signal list. Until
	 * the driver sees a directed buried signal, there is no new indication to
	 * replace it. A red / unreserved block remains a physical stopping boundary
	 * independently of this signal observation. */
	if (!signal_view.items.empty() && signal_view.items.front().start <= 24) {
		signal_view.reservation_end_position = distance;
		const int horizon = AdvanceTrainReservationLookaheadEnd(signal_view, 0, false);
		if (horizon < distance) LimitSpeedFromLookAhead(limit, stats, 0, horizon, 0, lowest_z - stats.z_pos);
	}
	if (strict_limit != nullptr && it == end && EndsBeforeBuriedSignal(path)) {
		/* Even without a surface preview the end of PBS authority is
		 * binding. Keep nearby station stops and sight limits advisory. */
		LimitSpeedFromLookAhead(*strict_limit, stats, 0, distance, 0, lowest_z - front->z_pos);
		limit = std::min(limit, *strict_limit);
		if (stop_distance < distance) LimitSpeedFromLookAhead(limit, stats, 0, stop_distance, 0, lowest_z - front->z_pos);
	} else if (end_is_boundary || stop_distance != INT_MAX) {
		LimitSpeedFromLookAhead(limit, stats, 0, end_is_boundary ? std::min(distance, stop_distance) : stop_distance, 0, lowest_z - front->z_pos);
	}
	return true;
}

/** Losing the claim also removes the normal last-tile coupling speed limit.
 * During the abort, brake to a stand one step short of physical contact. The
 * old endpoint may already have been reassigned, removed or turned around. */
static int CancelledCoupleSpeedLimit(const Train *train)
{
	const Train *front = train->GetMovingFront();
	if (IsTrainOnBuriedRail(front)) return INT_MAX; // Shared steps have their own contact stop.
	const TileIndexDiffC step = TileIndexDiffCByDir(front->GetMovingDirection());
	int gap = TILE_SIZE + 1;
	for (const Train *part : VehiclesNearTileXY<VehicleType::Train>(front->x_pos, front->y_pos, TILE_SIZE + VEHICLE_LENGTH)) {
		if (part->Primary() == train || part->track == TRACK_BIT_DEPOT || part->IsVirtual() ||
				IsTrainOnBuriedRail(part) || abs(front->z_pos - part->z_pos) > 5) continue;
		const int dx = part->x_pos - front->x_pos, dy = part->y_pos - front->y_pos;
		if (dx * step.x + dy * step.y <= 0) continue;
		const int reach = CoupleJointOffset(front->gcache.cached_veh_length, part->gcache.cached_veh_length, front->IsDrivingBackwards());
		const int across = dx * step.y - dy * step.x;
		if (across * across > reach * reach * (step.x * step.x + step.y * step.y)) continue;
		gap = std::min(gap, std::max(abs(dx), abs(dy)) - reach);
	}
	if (gap > static_cast<int>(TILE_SIZE)) return INT_MAX;
	if (gap <= 1) return 0;
	return train->UsingRealisticBraking() ? (gap - 1) * 4 : _breakdown_speeds[TILE_SIZE - (gap - 1)];
}

Train::MaxSpeedInfo Train::GetCurrentMaxSpeedInfoInternal(bool update_state) const
{
	int max_speed = _settings_game.vehicle.train_acceleration_model == AccelerationModel::Original ?
			this->gcache.cached_max_track_speed :
			std::min<int>(this->tcache.cached_max_curve_speed, this->gcache.cached_max_track_speed);

	auto *trace = update_state && DebugPort::collecting ? &DebugPort::ObserveSpeed(this->index.base(), this->cur_speed,
			max_speed < this->gcache.cached_max_track_speed ? "curve" : "track") : nullptr;
	if (trace != nullptr) trace->Note(trace->strict_source, max_speed, max_speed);
	if (this->current_order.IsType(OT_LOADING_ADVANCE)) max_speed = std::min<int>(max_speed, _settings_game.vehicle.through_load_speed_limit);
	if (trace != nullptr) trace->Note("through_loading", max_speed, max_speed);

	/* If the leading end of the train has no driving cab, restrict its speed. */
	if (this->tcache.cached_tflags & TCF_NO_DRIVING_CAB) {
		constexpr int BACKWARDS_NO_CAB_SPEED_LIMIT = 32;
		max_speed = std::min<int>(max_speed, BACKWARDS_NO_CAB_SPEED_LIMIT);
	}
	if (trace != nullptr) trace->Note("no_cab", max_speed, max_speed);

	if (auto remaining = LayeredStationStopDistance(this->GetMovingFront()); remaining && *remaining >= 0) {
		if (this->UsingRealisticBraking()) {
			const TrainDecelerationStats stats(this, this->GetMovingFront()->z_pos);
			max_speed = std::min(max_speed, *remaining > 0 ? GetRealisticBrakingSpeedForDistance(stats, *remaining, 0, 0) : 0);
		} else {
			max_speed = std::min(max_speed, 4 + 2 * *remaining);
		}
	}
	if (trace != nullptr) trace->Note("layered_station", max_speed, max_speed);
	if (this->NeedsCabFlip()) max_speed = 0;
	if (trace != nullptr) trace->Note("cab_flip", max_speed, max_speed);

	int advisory_max_speed = max_speed;

	/* Braking for a coupling approach: decelerate so the leading end reaches
	 * the contact point of the waiting train at crawl speed; the actual stop
	 * to zero happens on physical contact. */
	if (this->current_order.IsType(OT_GOTO_COUPLE)) {
		/* The booked route can lead right up to an occupied vehicle. Losing
		 * contact permission must not turn that route into an open line. */
		const Train *tgt = GetClaimedCoupleTarget(this);
		bool target_ok = tgt != nullptr && !tgt->Primary()->vehstatus.Test(VehState::Stopped)
				&& IsTrainCouplingAllowed(this->owner, tgt->owner);
		if (!target_ok) {
			if (update_state && this->couple_target != VehicleID::Invalid()) {
				CancelTrainCoupleCheckpoint(const_cast<Train *>(this));
			}
		} else {
			const Train *mf = this->GetMovingFront();
			int centre_dist = std::max(abs(mf->x_pos - tgt->x_pos), abs(mf->y_pos - tgt->y_pos));
			int joint_offset = CoupleJointOffset(mf->gcache.cached_veh_length, tgt->gcache.cached_veh_length, mf->IsDrivingBackwards());
			int gap = std::max(0, centre_dist - joint_offset);
			if (gap > 0) {
				constexpr int COUPLE_CRAWL_SPEED = 5;
				int allowed;
				if (this->UsingRealisticBraking()) {
					TrainDecelerationStats stats(this, this->z_pos);
					if (stats.deceleration_x2 == 0) {
						/* Wagon-headed consists carry no cached realistic deceleration
						 * (UpdateAcceleration skips non-front-engine heads); approximate
						 * with the power-derived value used by the original model. */
						uint16_t fallback = Clamp((this->acceleration * 7) / 2, 1, 200);
						stats.deceleration_x2 = 2 * fallback;
						stats.uncapped_deceleration_x2 = 2 * fallback;
					}
					allowed = GetRealisticBrakingSpeedForDistance(stats, gap, COUPLE_CRAWL_SPEED, tgt->z_pos - this->z_pos);
				} else {
					/* Original model: vanilla only slows down within the final tile
					 * of approach via the _breakdown_speeds step table, with the
					 * current speed clamped directly like TrainApproachingLineEnd. */
					allowed = max_speed;
					if (gap <= TILE_SIZE) {
						uint idx = Clamp<uint>(TILE_SIZE - gap, 0, 15);
						uint16_t break_speed = _breakdown_speeds[idx];
						if (update_state && break_speed < this->cur_speed) {
							const_cast<Train *>(this)->vehstatus.Set(VehState::TrainSlowing);
							const_cast<Train *>(this)->cur_speed = break_speed;
						}
						max_speed = std::min(max_speed, static_cast<int>(break_speed));
						allowed = max_speed;
					}
				}

				/* Realistic braking only: within four tiles blend in a linear
				 * ramp (crawl + 4 per world unit of gap). Its slope exceeds the
				 * steepest descent of the physics curve, so the envelope
				 * min(physics, ramp) is continuous: the physics value governs
				 * until the crossover (~gap 27), then the ramp monotonically
				 * brings the leading end to crawl speed at contact. */
				if (this->UsingRealisticBraking() && gap <= TILE_SIZE * 4) {
					int near_spd = std::max(COUPLE_CRAWL_SPEED, gap * 4);
					allowed = std::min(allowed, near_spd);
					/* Direct clamp as a safety net; with the continuous envelope
					 * it only ever trims a small residual per tick. */
					if (update_state && near_spd < this->cur_speed) {
						const_cast<Train *>(this)->vehstatus.Set(VehState::TrainSlowing);
						const_cast<Train *>(this)->cur_speed = near_spd;
					}
				}

				max_speed = std::min(max_speed, allowed);
				advisory_max_speed = std::min(advisory_max_speed, allowed);

			}
		}
	}

	if (this->flags.Test(VehicleRailFlag::CoupleApproachBraking)) {
		const int limit = CancelledCoupleSpeedLimit(this);
		max_speed = std::min(max_speed, limit);
		advisory_max_speed = std::min(advisory_max_speed, limit);
		if (update_state && limit < this->cur_speed) {
			Train *train = const_cast<Train *>(this);
			train->vehstatus.Set(VehState::TrainSlowing);
			train->cur_speed = limit;
		}
	}

	if (trace != nullptr) trace->Note("coupling", max_speed, advisory_max_speed);
	if (_settings_game.vehicle.train_acceleration_model == AccelerationModel::Realistic && this->lookahead == nullptr) {
		Train *v_platform = const_cast<Train *>(this->GetStationLoadingVehicle());
		if (v_platform == nullptr) v_platform = const_cast<Train *>(this->First());
		TileIndex platform_tile = v_platform->tile;
		if (RailPlatformPosition{platform_tile, v_platform->GetVehicleTrackdir()}.IsPlatform()) {
			StationID sid = GetStationIndex(platform_tile);
			if (this->current_order.ShouldStopAtStation(this, sid, IsRailWaypoint(platform_tile)) || TrainShouldStopAtCoupleCheckpoint(this, sid)) {
				int station_ahead;
				int station_length;
				int stop_at = GetTrainStopLocation(sid, platform_tile, v_platform, update_state, &station_ahead, &station_length);

				/* The distance to go is whatever is still ahead of the train minus the
				 * distance from the train's stop location to the end of the platform */
				int distance_to_go = CeilDiv(std::max(0, station_ahead - station_length + stop_at), TILE_SIZE);

				if (distance_to_go > 0) {
					if (this->UsingRealisticBraking()) {
						advisory_max_speed = std::min(advisory_max_speed, 15 * distance_to_go);
					} else {
						int st_max_speed = 120;

						int delta_v = this->cur_speed / (distance_to_go + 1);
						if (max_speed > (this->cur_speed - delta_v)) {
							st_max_speed = this->cur_speed - (delta_v / 10);
						}

						st_max_speed = std::max(st_max_speed, 25 * distance_to_go);
						max_speed = std::min(max_speed, st_max_speed);
					}
				}
			}
		}
	}

	if (trace != nullptr) trace->Note("station", max_speed, advisory_max_speed);
	if (this->flags.Test(VehicleRailFlag::ConsistSpeedReduction)) {
		bool has_speed_reduction = false;
		for (const Train *u = this->First(); u != nullptr; u = u->Next()) {
			if (u->track == TRACK_BIT_DEPOT) {
				if (!u->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) && Depot::IsExternalConnection(u->tile)) continue;
				has_speed_reduction = true;
				if (_settings_game.vehicle.train_acceleration_model == AccelerationModel::Realistic) {
					max_speed = std::min<int>(max_speed, _settings_game.vehicle.rail_depot_speed_limit);
					if (trace != nullptr) trace->Note("depot", max_speed, advisory_max_speed);
				}
				continue;
			}

			/* Vehicle is on the middle part of a bridge. */
			if (u->track & TRACK_BIT_WORMHOLE && !u->vehstatus.Test(VehState::Hidden)) {
				has_speed_reduction = true;
				max_speed = std::min<int>(max_speed, GetBridgeSpec(GetBridgeType(u->tile))->speed);
				if (trace != nullptr) trace->Note("bridge", max_speed, advisory_max_speed);
			}
		}
		if (update_state) const_cast<Train *>(this)->flags.Set(VehicleRailFlag::ConsistSpeedReduction, has_speed_reduction);
	}

	advisory_max_speed = std::min<int>(advisory_max_speed, this->current_order.GetMaxSpeed());
	if (trace != nullptr) trace->Note("order", max_speed, advisory_max_speed);
	if (this->flags.Test(VehicleRailFlag::BreakdownSpeed)) {
		advisory_max_speed = std::min<int>(advisory_max_speed, this->GetBreakdownSpeed());
	}
	if (trace != nullptr) trace->Note("breakdown", max_speed, advisory_max_speed);
	if (this->speed_restriction != 0) {
		advisory_max_speed = std::min<int>(advisory_max_speed, this->speed_restriction);
	}
	if (trace != nullptr) trace->Note("restriction", max_speed, advisory_max_speed);
	if (this->signal_speed_restriction != 0 && _settings_game.vehicle.train_speed_adaptation && !this->flags.Test(VehicleRailFlag::SpeedAdaptationExempt)) {
		advisory_max_speed = std::min<int>(advisory_max_speed, this->signal_speed_restriction);
	}
	if (trace != nullptr) trace->Note("signal_adaptation", max_speed, advisory_max_speed);
	if (this->reverse_distance >= 1) {
		advisory_max_speed = std::min<int>(advisory_max_speed, ReversingDistanceTargetSpeed(this));
	}

	if (trace != nullptr) trace->Note("reverse", max_speed, advisory_max_speed);
	if (this->UsingRealisticBraking()) {
		if (this->lookahead != nullptr) {
			if (update_state && this->lookahead->zpos_refresh_remaining == 0) {
				this->lookahead->cached_zpos = this->CalculateOverallZPos();
				this->lookahead->zpos_refresh_remaining = this->GetZPosCacheUpdateInterval();
			}
			TrainDecelerationStats stats(this, this->lookahead->cached_zpos);
			if (this->lookahead->flags.Test(TrainReservationLookAheadFlag::DepotEnd)) {
				if (!Depot::IsExternalConnection(this->lookahead->reservation_end_tile)) {
					LimitSpeedFromLookAhead(max_speed, stats, this->lookahead->current_position, this->lookahead->reservation_end_position - TILE_SIZE,
							_settings_game.vehicle.rail_depot_speed_limit, this->lookahead->reservation_end_z - stats.z_pos);
				}
			} else if (!ApplyBuriedBrakingHorizon(this, max_speed, true)) {
				LimitSpeedFromLookAhead(max_speed, stats, this->lookahead->current_position, this->lookahead->reservation_end_position,
						0, this->lookahead->reservation_end_z - stats.z_pos);
				if (trace != nullptr) trace->Note("pbs_end", max_speed, advisory_max_speed);
			}
			advisory_max_speed = std::min(advisory_max_speed, max_speed);
			if (trace != nullptr) {
				trace->Note(this->lookahead->flags.Test(TrainReservationLookAheadFlag::DepotEnd) ? "depot_approach" : "buried_horizon", max_speed, trace->advisory);
				trace->Note(trace->strict_source, max_speed, advisory_max_speed);
			}
			VehicleOrderID current_order_index = this->cur_real_order_index;
			const Order *order = &(this->current_order);
			StationID last_station_visited = this->last_station_visited;
			for (const TrainReservationLookAheadItem &item : this->lookahead->items) {
				ApplyLookAheadItem(this, item, max_speed, advisory_max_speed, current_order_index, order, last_station_visited, stats, this->lookahead->current_position);
				if (trace != nullptr && (trace->strict != max_speed || trace->advisory != advisory_max_speed)) {
					const char *source = "lookahead";
					switch (item.type) {
						case TRLIT_STATION: source = "station"; break;
						case TRLIT_REVERSE: source = "reverse"; break;
						case TRLIT_TRACK_SPEED: source = "track_ahead"; break;
						case TRLIT_SPEED_RESTRICTION: source = "restriction_ahead"; break;
						case TRLIT_SIGNAL: source = "signal_sight"; break;
						case TRLIT_CURVE_SPEED: source = "curve_ahead"; break;
						default: break;
					}
					trace->Note(source, max_speed, advisory_max_speed);
				}
			}
			if (this->lookahead->flags.Test(TrainReservationLookAheadFlag::ApplyAdvisory)) {
				max_speed = std::min(max_speed, advisory_max_speed);
				if (trace != nullptr) trace->Note(trace->advisory_source, max_speed, advisory_max_speed);
			}
		} else if (!ApplyBuriedBrakingHorizon(this, advisory_max_speed, false, true, &max_speed)) {
			advisory_max_speed = std::min(advisory_max_speed, 30);
			if (trace != nullptr) trace->Note("no_lookahead", max_speed, advisory_max_speed);
		}
	}

	if (trace != nullptr) trace->Note("buried_horizon", max_speed, advisory_max_speed);
	return { max_speed, advisory_max_speed };
}

/**
 * Whether a consist has any part imposing the depot or bridge speed reduction.
 * Must stay in sync with GetMissingTrainConsistFlags() in cachecheck.cpp and
 * the scan in GetCurrentMaxSpeedInfoInternal().
 */
bool Train::ConsistNeedsSpeedReduction() const
{
	for (const Train *u = this->First(); u != nullptr; u = u->Next()) {
		/* External connections use depot track bits without imposing a depot speed limit. */
		if (u->track == TRACK_BIT_DEPOT) {
			if (u->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) || !Depot::IsExternalConnection(u->tile)) return true;
			continue;
		}
		if ((u->track & TRACK_BIT_WORMHOLE) && !u->vehstatus.Test(VehState::Hidden)) return true;
	}
	return false;
}

void Train::RefreshConsistSpeedReductionFlag()
{
	Train *primary = this->Primary();
	if (primary != nullptr) primary->flags.Set(VehicleRailFlag::ConsistSpeedReduction, this->ConsistNeedsSpeedReduction());
}

/**
 * Calculates the maximum speed of the vehicle under its current conditions.
 * @return Maximum speed of the vehicle.
 */
int Train::GetCurrentMaxSpeed() const
{
	MaxSpeedInfo info = this->GetCurrentMaxSpeedInfo();
	int max_speed = std::min(info.strict_max_speed, info.advisory_max_speed);

	/* Unpowered front wagons should not drive too fast. */
	if (this->IsFrontWagon() && !this->flags.Test(VehicleRailFlag::PoweredWagon)) max_speed = std::min(max_speed, 50);

	return max_speed;
}

uint32_t Train::CalculateOverallZPos() const
{
	if (likely(HasBit(this->vcache.cached_veh_flags, VCF_GV_ZERO_SLOPE_RESIST))) {
		return this->z_pos;
	} else {
		int64_t sum = 0;
		for (const Train *u = this; u != nullptr; u = u->Next()) {
			sum += ((int)u->z_pos * (int)u->tcache.cached_veh_weight);
		}
		return sum / this->gcache.cached_weight;
	}
}

static bool IsTrainOnNonRealisticBrakingTrack(const Train *t)
{
	extern RailTypes _railtypes_non_realistic_braking;
	if (likely(!t->compatible_railtypes.Any(_railtypes_non_realistic_braking))) return false;
	if (_railtypes_non_realistic_braking.All(t->railtypes)) return true;
	return GetRailTypeInfo(t->GetRunningRailType())->ctrl_flags.Test(RailTypeCtrlFlag::NoRealisticBraking);
}

/** Update acceleration of the train from the cached power and weight. */
void Train::UpdateAcceleration()
{
	dbg_assert(this->IsFrontEngine() || this->IsFrontWagon() || this->IsFreeWagon());

	uint power = this->gcache.cached_power;
	uint weight = this->gcache.cached_weight;
	assert(weight != 0);
	this->acceleration = Clamp(power / weight * 4, 1, 255);

	/* Aggregate caches belong to the physical head, which may be an articulated
	 * part. Engine identity and orders remain on the primary behind it. */
	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && !IsTrainOnNonRealisticBrakingTrack(this) &&
			this->Primary()->IsPrimaryVehicle() && (this->Primary()->IsFrontEngine() || power != 0)) {
		this->tcache.cached_tflags |= TCF_RL_BRAKING;
		switch (_settings_game.vehicle.train_acceleration_model) {
			default: NOT_REACHED();
			case AccelerationModel::Original:
				this->tcache.cached_uncapped_decel = this->tcache.cached_deceleration = Clamp((this->acceleration * 7) / 2, 1, 200);
				this->tcache.cached_braking_length = this->gcache.cached_total_length;
				break;

			case AccelerationModel::Realistic: {
				VehicleAccelerationModel acceleration_type = this->GetAccelerationType();
				bool maglev = (acceleration_type == VehicleAccelerationModel::Maglev);
				int64_t power_w = power * 746ll;

				/* Increase the effective length used for brake force/power value when using the freight weight multiplier */
				uint length = this->gcache.cached_total_length;
				if (_settings_game.vehicle.freight_trains > 1) {
					uint adjust = (_settings_game.vehicle.freight_trains - 1);
					for (const Train *u = this; u != nullptr; u = u->Next()) {
						if (u->cargo_cap > 0 && CargoSpec::Get(u->cargo_type)->is_freight) {
							length += ((u->gcache.cached_veh_length * adjust) + 1) / 2;
						}
					}
					length = Clamp<uint>(length, 0, UINT16_MAX);
				}
				this->tcache.cached_braking_length = length;

				int64_t min_braking_force = (int64_t)length * (int64_t)RBC_BRAKE_FORCE_PER_LENGTH;
				if (!maglev) {
					/* From GroundVehicle::GetAcceleration()
					 * force = power * 18 / (speed * 5);
					 * resistance += (area * this->gcache.cached_air_drag * speed * speed) / 1000;
					 *
					 * let:
					 * F = force + resistance
					 * P = power
					 * v = speed
					 * d = area * this->gcache.cached_air_drag / 1000
					 *
					 * F = (18 P / 5 v) + d v^2
					 * Minimum occurs at d F / d v = 0
					 * This is v^3 = 9 P / 5 d
					 * If d == 0 or v > max v, evaluate at max v
					 */
					int evaluation_speed = this->vcache.cached_max_speed;
					int area = 14;
					int64_t power_b = power_w + ((int64_t)length * RBC_BRAKE_POWER_PER_LENGTH);
					if (this->gcache.cached_air_drag > 0) {
						uint64_t v_3 = 1800 * (uint64_t)power_b / (area * this->gcache.cached_air_drag);
						evaluation_speed = std::min<int>(evaluation_speed, IntCbrt(v_3));
					}
					if (evaluation_speed > 0) {
						min_braking_force += power_b * 18 / (evaluation_speed * 5);
						min_braking_force += (area * this->gcache.cached_air_drag * evaluation_speed * evaluation_speed) / 1000;
					}

					min_braking_force += this->gcache.cached_axle_resistance;
					int rolling_friction = 16; // 16 is the minimum value of v->GetRollingFriction() for a moving vehicle
					min_braking_force += weight * rolling_friction;
				} else {
					/* From GroundVehicle::GetAcceleration()
					 * Braking force does not decrease with speed,
					 * therefore air drag can be omitted.
					 * There is no rolling/axle drag. */
					min_braking_force += power_w / 25;
				}
				min_braking_force -= (min_braking_force >> 3); // Slightly underestimate braking for defensive driving purposes
				this->tcache.cached_uncapped_decel = Clamp(min_braking_force / (weight * 4), 1, UINT16_MAX);
				this->tcache.cached_deceleration = Clamp(this->tcache.cached_uncapped_decel, 1, GetTrainRealisticBrakingTargetDecelerationLimit(acceleration_type));
				break;
			}
		}
	} else {
		this->tcache.cached_tflags &= ~TCF_RL_BRAKING;
		this->tcache.cached_deceleration = 0;
		this->tcache.cached_uncapped_decel = 0;
		this->tcache.cached_braking_length = this->gcache.cached_total_length;
	}

	if (_settings_game.vehicle.improved_breakdowns) {
		if (_settings_game.vehicle.train_acceleration_model == AccelerationModel::Original) {
			this->breakdown_chance_factor = std::max(128 * 3 / (this->tcache.cached_num_engines + 2), 5);
		}
	}
}

bool Train::ConsistNeedsRepair() const
{
	if (!this->flags.Test(VehicleRailFlag::ConsistBreakdown)) return false;

	for (const Train *u = this; u != nullptr; u = u->Next()) {
		if (u->flags.Test(VehicleRailFlag::NeedRepair)) return true;
	}
	return false;
}

/**
 * Get the offset for train image when it is used as cursor.
 * @return The offset in horizontal direction.
 */
int Train::GetCursorImageOffset() const
{
	if (this->gcache.cached_veh_length != 8 && this->flags.Test(VehicleRailFlag::Flipped) && !EngInfo(this->engine_type)->misc_flags.Test(EngineMiscFlag::RailFlips)) {
		int reference_width = TRAININFO_DEFAULT_VEHICLE_WIDTH;

		const Engine *e = this->GetEngine();
		if (e->GetGRF() != nullptr && IsCustomVehicleSpriteNum(e->VehInfo<RailVehicleInfo>().image_index)) {
			reference_width = e->GetGRF()->traininfo_vehicle_width;
		}

		return ScaleSpriteTrad((this->gcache.cached_veh_length - (int)VEHICLE_LENGTH) * reference_width / (int)VEHICLE_LENGTH);
	}
	return 0;
}

/**
 * Get the width of a train vehicle image in the GUI.
 * @param offset Additional offset for positioning the sprite; set to nullptr if not needed
 * @return Width in pixels
 */
int Train::GetDisplayImageWidth(Point *offset) const
{
	int reference_width = TRAININFO_DEFAULT_VEHICLE_WIDTH;
	int vehicle_pitch = 0;

	const Engine *e = this->GetEngine();
	if (e->GetGRF() != nullptr && IsCustomVehicleSpriteNum(e->VehInfo<RailVehicleInfo>().image_index)) {
		reference_width = e->GetGRF()->traininfo_vehicle_width;
		vehicle_pitch = e->GetGRF()->traininfo_vehicle_pitch;
	}

	if (offset != nullptr) {
		if (this->flags.Test(VehicleRailFlag::Flipped) && !EngInfo(this->engine_type)->misc_flags.Test(EngineMiscFlag::RailFlips)) {
			offset->x = ScaleSpriteTrad(((int)this->gcache.cached_veh_length - (int)VEHICLE_LENGTH / 2) * reference_width / (int)VEHICLE_LENGTH);
		} else {
			offset->x = ScaleSpriteTrad(reference_width) / 2;
		}
		offset->y = ScaleSpriteTrad(vehicle_pitch);
	}
	return ScaleSpriteTrad(this->gcache.cached_veh_length * reference_width / VEHICLE_LENGTH);
}

static SpriteID GetDefaultTrainSprite(uint8_t spritenum, Direction direction)
{
	dbg_assert(IsValidImageIndex<VehicleType::Train>(spritenum));
	return ((to_underlying(direction) + _engine_sprite_add[spritenum]) & _engine_sprite_and[spritenum]) + _engine_sprite_base[spritenum];
}

/**
 * Get the sprite to display the train.
 * @param direction Direction of view/travel.
 * @param image_type Visualisation context.
 * @param result Sprite sequence to add the to be drawn sprites to.
 */
void Train::GetImage(Direction direction, EngineImageType image_type, VehicleSpriteSeq *result) const
{
	uint8_t spritenum = this->spritenum;

	if (this->flags.Test(VehicleRailFlag::Flipped)) direction = ReverseDir(direction);

	if (IsCustomVehicleSpriteNum(spritenum)) {
		if (spritenum == CUSTOM_VEHICLE_SPRITENUM_REVERSED) direction = ReverseDir(direction);
		GetCustomVehicleSprite(this, direction, image_type, result);
		if (result->IsValid()) return;

		/* Some NewGRFs only define one facing for intermediate vehicles. Try
		 * the opposite direction before falling back to the default sprite,
		 * otherwise those vehicles lose their custom style entirely. */
		VehicleSpriteSeq retry;
		GetCustomVehicleSprite(this, ReverseDir(direction), image_type, &retry);
		if (retry.IsValid()) {
			*result = retry;
			return;
		}

		spritenum = this->GetEngine()->original_image_index;
	}

	dbg_assert(IsValidImageIndex<VehicleType::Train>(spritenum));
	SpriteID sprite = GetDefaultTrainSprite(spritenum, direction);

	if (this->cargo.StoredCount() >= this->cargo_cap / 2U) sprite += _wagon_full_adder[spritenum];

	/* RoRo: a part which carries road vehicles is drawn as if it were fully loaded.
	 * (Only while the master switch is on, so the vehicle pool scan is skipped when the feature is off.) */
	if (this->cargo_cap > 0 && _settings_game.vehicle.rv_transport_enabled && RVTransportPartHoldsRoadVehicles(this)) sprite += _wagon_full_adder[spritenum];

	result->Set(sprite);
}

static void GetRailIcon(EngineID engine, bool rear_head, int &y, EngineImageType image_type, VehicleSpriteSeq *result)
{
	const Engine *e = Engine::Get(engine);
	Direction dir = rear_head ? Direction::E : Direction::W;
	uint8_t spritenum = e->VehInfo<RailVehicleInfo>().image_index;

	if (IsCustomVehicleSpriteNum(spritenum)) {
		GetCustomVehicleIcon(engine, dir, image_type, result);
		if (result->IsValid()) {
			if (e->GetGRF() != nullptr) {
				y += ScaleSpriteTrad(e->GetGRF()->traininfo_vehicle_pitch);
			}
			return;
		}

		spritenum = Engine::Get(engine)->original_image_index;
	}

	if (rear_head) spritenum++;

	result->Set(GetDefaultTrainSprite(spritenum, Direction::W));
}

void DrawTrainEngine(int left, int right, int preferred_x, int y, EngineID engine, PaletteID pal, EngineImageType image_type)
{
	const GRFFile *grf = Engine::Get(engine)->GetGRF();
	int vehicle_width = ScaleSpriteTrad(grf == nullptr ? TRAININFO_DEFAULT_VEHICLE_WIDTH : grf->traininfo_vehicle_width);

	if (RailVehInfo(engine)->railveh_type == RailVehicleType::Multihead) {
		int yf = y;
		int yr = y;

		VehicleSpriteSeq seqf, seqr;
		GetRailIcon(engine, false, yf, image_type, &seqf);
		GetRailIcon(engine, true, yr, image_type, &seqr);

		Rect16 rectf = seqf.GetBounds();
		Rect16 rectr = seqr.GetBounds();

		preferred_x = SoftClamp(preferred_x,
				left - UnScaleGUI(rectf.left) + vehicle_width / 2,
				right - UnScaleGUI(rectr.right) - (vehicle_width - vehicle_width / 2));

		seqf.Draw(preferred_x - vehicle_width / 2, yf, pal, pal == PALETTE_CRASH);
		seqr.Draw(preferred_x + (vehicle_width - vehicle_width / 2), yr, pal, pal == PALETTE_CRASH);
	} else {
		VehicleSpriteSeq seq;
		GetRailIcon(engine, false, y, image_type, &seq);

		Rect16 rect = seq.GetBounds();
		preferred_x = SoftClamp(preferred_x,
				left - UnScaleGUI(rect.left),
				right - UnScaleGUI(rect.right));

		seq.Draw(preferred_x, y, pal, pal == PALETTE_CRASH);
	}
}

/**
 * Get the size of the sprite of a train sprite heading west, or both heads (used for lists).
 * @param engine The engine to get the sprite from.
 * @param[out] width The width of the sprite.
 * @param[out] height The height of the sprite.
 * @param[out] xoffs Number of pixels to shift the sprite to the right.
 * @param[out] yoffs Number of pixels to shift the sprite downwards.
 * @param image_type Context the sprite is used in.
 */
void GetTrainSpriteSize(EngineID engine, uint &width, uint &height, int &xoffs, int &yoffs, EngineImageType image_type)
{
	int y = 0;

	VehicleSpriteSeq seq;
	GetRailIcon(engine, false, y, image_type, &seq);

	Rect rect = ConvertRect<Rect16, Rect>(seq.GetBounds());

	width  = UnScaleGUI(rect.Width());
	height = UnScaleGUI(rect.Height());
	xoffs  = UnScaleGUI(rect.left);
	yoffs  = UnScaleGUI(rect.top);

	if (RailVehInfo(engine)->railveh_type == RailVehicleType::Multihead) {
		const GRFFile *grf = Engine::Get(engine)->GetGRF();
		int vehicle_width = ScaleSpriteTrad(grf == nullptr ? TRAININFO_DEFAULT_VEHICLE_WIDTH : grf->traininfo_vehicle_width);

		GetRailIcon(engine, true, y, image_type, &seq);
		rect = ConvertRect<Rect16, Rect>(seq.GetBounds());

		/* Calculate values relative to an imaginary center between the two sprites. */
		width = vehicle_width + UnScaleGUI(rect.right) - xoffs;
		height = std::max<uint>(height, UnScaleGUI(rect.Height()));
		xoffs  = xoffs - vehicle_width / 2;
		yoffs  = std::min(yoffs, UnScaleGUI(rect.top));
	}
}

/** Both a ground depot and a buried workshop can have the same XY and pixel height. */
static bool SameDepotLayer(const Train &a, const Train &b)
{
	return a.z_pos == b.z_pos && a.flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) == b.flags.Test(VehicleRailFlag::ShelteredInBuriedDepot);
}

/**
 * Build a railroad wagon.
 * @param tile     tile of the depot where rail-vehicle is built.
 * @param flags    type of operation.
 * @param e        the engine to build.
 * @param[out] ret the vehicle that has been built.
 * @return the cost of this operation or an error.
 */
static void MaterialiseTrainPrimary(Train *head);

static void PlaceNewTrainInWorkshop(Train *first)
{
	for (Train *part = first; part != nullptr; part = part->Next()) {
		part->x_pos = TileX(part->tile) * TILE_SIZE + TILE_SIZE / 2;
		part->y_pos = TileY(part->tile) * TILE_SIZE + TILE_SIZE / 2;
		part->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
		part->UpdatePosition();
	}
}

static CommandCost CmdBuildRailWagon(TileIndex tile, DoCommandFlags flags, const Engine *e, Vehicle **ret, const BuriedTrack *depot)
{
	const RailVehicleInfo *rvi = &e->VehInfo<RailVehicleInfo>();

	/* Check that the wagon can drive on the track in question */
	if (!IsCompatibleRail(rvi->railtypes, (depot == nullptr ? GetRailType(tile) : GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(depot->label))))) return CommandCost(STR_ERROR_DEPOT_HAS_WRONG_RAIL_TYPE);

	if (flags.Test(DoCommandFlag::Execute)) {
		Train *v = Train::Create();
		*ret = v;
		v->spritenum = rvi->image_index;

		v->engine_type = e->index;
		v->gcache.first_engine = EngineID::Invalid(); // needs to be set before first callback

		DiagDirection dir = (depot == nullptr ? GetRailDepotDirection(tile) : depot->depot_facing);

		v->direction = DiagDirToDir(dir);
		v->tile = tile;

		int x = TileX(tile) * TILE_SIZE | _vehicle_initial_x_fract[dir];
		int y = TileY(tile) * TILE_SIZE | _vehicle_initial_y_fract[dir];

		v->x_pos = x;
		v->y_pos = y;
		v->z_pos = depot == nullptr ? GetSlopePixelZ(x, y, true) : depot->level * int(TILE_HEIGHT);
		v->owner = _current_company;
		v->track = TRACK_BIT_DEPOT;
		v->vehstatus = {VehState::Hidden, VehState::DefaultPalette};
		v->reverse_distance = 0;
		v->speed_restriction = 0;
		v->signal_speed_restriction = 0;

		v->SetWagon();

		v->SetFreeWagon();
		InvalidateWindowData(WindowClass::VehicleDepot, v->tile.base());

		v->cargo_type = e->GetDefaultCargoType();
		assert(IsValidCargoType(v->cargo_type));
		v->cargo_cap = rvi->capacity;
		v->refit_cap = 0;

		v->railtypes = rvi->railtypes;
		v->flags.Set(VehicleRailFlag::AllowedOnNormalRail, _settings_game.vehicle.disable_elrails && rvi->intended_railtypes.Test(RAILTYPE_ELECTRIC));

		v->date_of_last_service = EconTime::CurDate();
		v->date_of_last_service_newgrf = CalTime::CurDate();
		v->build_year = CalTime::CurYear();
		v->sprite_seq.Set(SPR_IMG_QUERY);
		v->random_bits = Random();

		v->group_id = DEFAULT_GROUP;

		auto prob = TestVehicleBuildProbability(v, BuildProbabilityType::Reversed);
		if (prob.has_value()) v->flags.Set(VehicleRailFlag::Flipped, prob.value());
		AddArticulatedParts(v);

		if (depot != nullptr) {
			PlaceNewTrainInWorkshop(v);
		} else {
			v->UpdatePosition();
		}
		v->First()->ConsistChanged(CCF_ARRANGE);
		UpdateTrainGroupID(v->First());

		CheckConsistencyOfArticulatedVehicle(v);

		if (!flags.Test(DoCommandFlag::AutoReplace)) {
			/* Try to connect the vehicle to one of free chains of wagons. */
			std::vector<Train *> candidates;
			for (Train *w = Train::From(GetFirstVehicleOnTile(tile, VehicleType::Train)); w != nullptr; w = w->HashTileNext()) {
				if (w->IsFreeWagon() &&                          ///< A free wagon chain
						w->engine_type == e->index &&            ///< Same type
						w->track == TRACK_BIT_DEPOT && SameDepotLayer(*w, *v) &&
						w->Primary() != v &&                       ///< Don't connect to ourself
						!w->vehstatus.Test(VehState::Crashed) && ///< Not crashed/flooded
						w->owner == v->owner) {                  ///< Same owner
					candidates.push_back(w);
				}
			}
			std::sort(candidates.begin(), candidates.end(), [](const Train *a, const Train *b) {
				return a->index < b->index;
			});
			for (Train *w : candidates) {
				if (Command<Commands::MoveRailVehicle>::Do(DoCommandFlag::Execute, v->index, w->Last()->index, MoveRailVehicleFlags::MoveChain).Succeeded()) {
					/* The built wagon joined an existing chain: unify primaries
					 * onto that chain's info carrier. Standalone wagons keep
					 * primary == nullptr so Primary() keeps falling back to
					 * First(). */
					MaterialiseTrainPrimary(v->First());
					break;
				}
			}
		}

		InvalidateVehicleTickCaches();
	}

	return CommandCost();
}

/**
 * Move all free vehicles in the depot to the train.
 * @param u The train to move the free vehicles to.
 */
void NormalizeTrainVehInDepot(const Train *u)
{
	assert(u->IsEngine());
	std::vector<Train *> candidates;
	for (Train *v = Train::From(GetFirstVehicleOnTile(u->tile, VehicleType::Train)); v != nullptr; v = v->HashTileNext()) {
		if (v->IsFreeWagon() &&
				v->track == TRACK_BIT_DEPOT && SameDepotLayer(*v, *u) &&
				v->owner == u->owner) {
			candidates.push_back(v);
		}
	}
	std::sort(candidates.begin(), candidates.end(), [](const Train *a, const Train *b) {
		return a->index < b->index;
	});
	for (Train *v : candidates) {
		if (Command<Commands::MoveRailVehicle>::Do(DoCommandFlag::Execute, v->index, u->index, MoveRailVehicleFlags::MoveChain).Failed()) {
			break;
		}
	}
}

static void AddRearEngineToMultiheadedTrain(Train *v)
{
	Train *u = Train::Create();
	v->value >>= 1;
	u->value = v->value;
	u->direction = v->direction;
	u->owner = v->owner;
	u->tile = v->tile;
	u->x_pos = v->x_pos;
	u->y_pos = v->y_pos;
	u->z_pos = v->z_pos;
	u->track = TRACK_BIT_DEPOT;
	u->vehstatus = v->vehstatus;
	u->vehstatus.Reset(VehState::Stopped);
	u->spritenum = v->spritenum + 1;
	u->cargo_type = v->cargo_type;
	u->cargo_subtype = v->cargo_subtype;
	u->cargo_cap = v->cargo_cap;
	u->refit_cap = v->refit_cap;
	u->railtypes = v->railtypes;
	u->flags.Set(VehicleRailFlag::AllowedOnNormalRail, _settings_game.vehicle.disable_elrails && RailVehInfo(v->engine_type)->intended_railtypes.Test(RAILTYPE_ELECTRIC));
	u->engine_type = v->engine_type;
	u->reliability = v->reliability;
	u->reliability_spd_dec = v->reliability_spd_dec;
	u->date_of_last_service = v->date_of_last_service;
	u->date_of_last_service_newgrf = v->date_of_last_service_newgrf;
	u->build_year = v->build_year;
	u->sprite_seq.Set(SPR_IMG_QUERY);
	u->random_bits = Random();
	v->SetMultiheaded();
	u->SetMultiheaded();
	if (v->IsVirtual()) u->SetVirtual();
	v->SetNext(u);
	auto prob = TestVehicleBuildProbability(u, BuildProbabilityType::Reversed);
	if (prob.has_value()) u->flags.Set(VehicleRailFlag::Flipped, prob.value());
	u->UpdatePosition();

	/* Now we need to link the front and rear engines together */
	v->other_multiheaded_part = u;
	u->other_multiheaded_part = v;
	v->SetUnitMain(v);
	u->SetUnitMain(v);
}

/**
 * Build a railroad vehicle.
 * @param tile     tile of the depot where rail-vehicle is built.
 * @param flags    type of operation.
 * @param e        the engine to build.
 * @param[out] ret the vehicle that has been built.
 * @return the cost of this operation or an error.
 */
CommandCost CmdBuildRailVehicle(TileIndex tile, DoCommandFlags flags, const Engine *e, Vehicle **ret, const BuriedTrack *depot)
{
	const RailVehicleInfo *rvi = &e->VehInfo<RailVehicleInfo>();

	if (rvi->railveh_type == RailVehicleType::Wagon) return CmdBuildRailWagon(tile, flags, e, ret, depot);

	/* Check if depot and new engine uses the same kind of tracks *
	 * We need to see if the engine got power on the tile to avoid electric engines in non-electric depots */
	if (!HasPowerOnRail(rvi->railtypes, (depot == nullptr ? GetRailType(tile) : GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(depot->label))))) return CommandCost(STR_ERROR_DEPOT_HAS_WRONG_RAIL_TYPE);

	if (flags.Test(DoCommandFlag::Execute)) {
		DiagDirection dir = (depot == nullptr ? GetRailDepotDirection(tile) : depot->depot_facing);
		int x = TileX(tile) * TILE_SIZE + _vehicle_initial_x_fract[dir];
		int y = TileY(tile) * TILE_SIZE + _vehicle_initial_y_fract[dir];

		Train *v = Train::Create();
		*ret = v;
		v->direction = DiagDirToDir(dir);
		v->tile = tile;
		v->owner = _current_company;
		v->x_pos = x;
		v->y_pos = y;
		v->z_pos = depot == nullptr ? GetSlopePixelZ(x, y, true) : depot->level * int(TILE_HEIGHT);
		v->track = TRACK_BIT_DEPOT;
		v->flags.Set(VehicleRailFlag::ConsistSpeedReduction);
		v->vehstatus = {VehState::Hidden, VehState::Stopped, VehState::DefaultPalette};
		v->spritenum = rvi->image_index;
		v->cargo_type = e->GetDefaultCargoType();
		assert(IsValidCargoType(v->cargo_type));
		v->cargo_cap = rvi->capacity;
		v->refit_cap = 0;
		v->last_station_visited = StationID::Invalid();
		v->last_loading_station = StationID::Invalid();
		v->reverse_distance = 0;
		v->speed_restriction = 0;
		v->signal_speed_restriction = 0;

		v->engine_type = e->index;
		v->gcache.first_engine = EngineID::Invalid(); // needs to be set before first callback

		v->reliability = e->reliability;
		v->reliability_spd_dec = e->reliability_spd_dec;
		v->max_age = e->GetLifeLengthInDays();

		v->railtypes = rvi->railtypes;
		v->flags.Set(VehicleRailFlag::AllowedOnNormalRail, _settings_game.vehicle.disable_elrails && rvi->intended_railtypes.Test(RAILTYPE_ELECTRIC));

		v->SetServiceInterval(Company::Get(_current_company)->settings.vehicle.servint_trains);
		v->date_of_last_service = EconTime::CurDate();
		v->date_of_last_service_newgrf = CalTime::CurDate();
		v->build_year = CalTime::CurYear();
		v->sprite_seq.Set(SPR_IMG_QUERY);
		v->random_bits = Random();

		if (e->flags.Test(EngineFlag::ExclusivePreview)) v->vehicle_flags.Set(VehicleFlag::BuiltAsPrototype);
		v->SetServiceIntervalIsPercent(Company::Get(_current_company)->settings.vehicle.servint_ispercent);
		v->vehicle_flags.Set(VehicleFlag::AutomateTimetable, Company::Get(_current_company)->settings.vehicle.auto_timetable_by_default);
		v->vehicle_flags.Set(VehicleFlag::TimetableSeparation, Company::Get(_current_company)->settings.vehicle.auto_separation_by_default);

		v->group_id = DEFAULT_GROUP;

		v->SetFrontEngine();
		v->SetEngine();

		auto prob = TestVehicleBuildProbability(v, BuildProbabilityType::Reversed);
		if (prob.has_value()) v->flags.Set(VehicleRailFlag::Flipped, prob.value());
		v->UpdatePosition();

		if (rvi->railveh_type == RailVehicleType::Multihead) {
			AddRearEngineToMultiheadedTrain(v);
		} else {
			AddArticulatedParts(v);
		}

		if (depot != nullptr) PlaceNewTrainInWorkshop(v);
		v->ConsistChanged(CCF_ARRANGE);
		MaterialiseTrainPrimary(v->First());
		UpdateTrainGroupID(v);

		CheckConsistencyOfArticulatedVehicle(v);

		InvalidateVehicleTickCaches();
	}

	return CommandCost();
}

static std::vector<Train *> FindGoodVehiclePosList(const Train *src)
{
	EngineID eng = src->engine_type;
	TileIndex tile = src->tile;

	std::vector<Train *> candidates;

	for (Train *dst = Train::From(GetFirstVehicleOnTile(tile, VehicleType::Train)); dst != nullptr; dst = dst->HashTileNext()) {
		if (dst->IsFreeWagon() && !dst->vehstatus.Test(VehState::Crashed) && dst->owner == src->owner &&
				SameDepotLayer(*dst, *src)) {
			/* check so all vehicles in the line have the same engine. */
			Train *t = dst;
			while (t->engine_type == eng) {
				t = t->Next();
				if (t == nullptr) {
					candidates.push_back(dst);
					break;
				}
			}
		}
	}

	std::sort(candidates.begin(), candidates.end(), [](const Train *a, const Train *b) {
		return a->index < b->index;
	});

	return candidates;
}

/** Helper type for lists/vectors of trains */
struct TrainList : std::vector<Train *> {
	struct State {
		Train *vehicle;
		Vehicle *unit_main;
		Train *primary;
		uint8_t subtype;
		Direction direction;
		bool driving_backwards;
	};
	std::vector<State> states;
	void RestoreState() const
	{
		for (const State &s : this->states) {
			s.vehicle->SetUnitMain(s.unit_main);
			s.vehicle->SetPrimary(s.primary);
			s.vehicle->subtype = s.subtype;
			s.vehicle->direction = s.direction;
			s.vehicle->vehicle_flags.Set(VehicleFlag::DrivingBackwards, s.driving_backwards);
		}
	}
};

/**
 * Make a backup of a train into a train list.
 * @param list to make the backup in
 * @param t    the train to make the backup of
 */
static void MakeTrainBackup(TrainList &list, Train *t)
{
	for (; t != nullptr; t = t->Next()) {
		list.push_back(t);
		list.states.push_back({t, t->HasUnitMain() ? t->GetUnitMain() : nullptr, t->Primary(), t->subtype,
				t->direction, t->vehicle_flags.Test(VehicleFlag::DrivingBackwards)});
	}
}

/**
 * Fully rebuild a chain from a backup list, detaching a stale predecessor and
 * terminating the restored tail so that both chains' First/Last caches recover.
 * @param list the complete chain, in order, to rebuild.
 */
static void RestoreChainFromList(const TrainList &list)
{
	/* No train, nothing to do. */
	if (list.empty()) return;

	/* Detach the head from any stale predecessor (e.g. the other trial chain
	 * still pointing at it). */
	if (list.front()->Previous() != nullptr) list.front()->Previous()->SetNext(nullptr);

	Train *prev = nullptr;
	for (Train *t : list) {
		if (prev != nullptr) prev->SetNext(t);
		prev = t;
	}
	/* Terminate the tail: it may still point into the other trial chain. */
	prev->SetNext(nullptr);
	list.RestoreState();
}

/** Restore a complete train using the same explicit-tail recovery as coupling trials. */
static void RestoreTrainBackup(TrainList &list)
{
	RestoreChainFromList(list);
}

/**
 * Resolve a vehicle of a train chain to the complete chain-order run of its
 * multi-part unit.
 *
 * Membership comes from unit_main, which is the only thing that distinguishes
 * two adjacent units. Chain order alone cannot: an ordinary wagon behind an
 * articulated one has articulated parts in front of it, and they are not its
 * own. Members of one unit are always contiguous, so the run is the maximal
 * neighbourhood of v agreeing on unit_main.
 *
 * The base itself also carries unit_main (self-referencing) or none, which
 * means the same, so a base-first and a part-first layout both resolve to the
 * same run. An ordinary wagon and each half of a dual-headed locomotive are a
 * run of their own: neither ever has articulated parts.
 *
 * @param v The vehicle to resolve.
 * @param[out] first Set to the first chain member of the run.
 * @param[out] last  Set to the last chain member of the run.
 */
static void GetChainUnitRun(Train *v, Train *&first, Train *&last)
{
	first = v->GetUnitChainFront();
	last = v->GetUnitChainLast();

	/* Parts that name no base (an old save, or a freshly split block) belong to
	 * the vehicle in front of them, as in the original game. Behind a unit that
	 * stores its base last, or behind half of a dual-headed locomotive, they are
	 * a run of their own: taking only that base along would tear its unit. */
	auto nameless = [](const Train *t) { return t != nullptr && t->IsArticulatedPart() && !t->HasUnitMain(); };
	auto single = [](const Train *t) { return !t->IsArticulatedPart() && !t->IsMultiheaded() && t->GetUnitChainFront() == t; };
	while (nameless(first) && first->Previous() != nullptr && (nameless(first->Previous()) || single(first->Previous()))) {
		first = Train::From(first->Previous());
	}
	if (v->IsMultiheaded()) return;
	while (nameless(last->Next())) last = Train::From(last->Next());
}

/**
 * Resolve the block that has to move together when a vehicle is dragged.
 *
 * A dual-headed locomotive is one vehicle: dragging either half must take both
 * halves, plus the wagons that vanilla keeps between them. Detaching only the
 * clicked half leaves the other half in the source chain; NormaliseDualHeads()
 * then steals it across chains, which produces a split pair and a headless
 * remainder chain in the depot.
 *
 * This is deliberately separate from GetChainUnitRun(). That one keeps vanilla
 * single-part semantics for dual-headed halves on the DESTINATION side, so
 * wagons can still be dropped between the two halves.
 */
static void GetMoveUnitRun(Train *v, Train *&first, Train *&last)
{
	GetChainUnitRun(v, first, last);
	if (!v->IsMultiheaded() || v->other_multiheaded_part == nullptr) return;
	Train *other = v->other_multiheaded_part;
	if (other->First() != v->First()) return; // Already split; leave it to NormaliseDualHeads().

	/* Take the chain-order extremes of the two halves -- a reversed locomotive
	 * stores its rear half in front of the front half, and the wagons between
	 * them belong to the block too. */
	Train *lo = nullptr;
	Train *hi = nullptr;
	for (Train *w = v->First(); w != nullptr; w = w->Next()) {
		if (w == v || w == other) {
			if (lo == nullptr) lo = w;
			hi = w;
		}
	}
	if (lo != nullptr && hi != nullptr) {
		first = lo;
		last = hi;
	}
}

/**
 * Remove the given wagon from its consist.
 * @param part the part of the train to remove.
 * @param chain whether to remove the whole chain.
 * @param block_last if set, detach the inclusive range [part .. block_last]
 *                   as one chain (a whole dual-headed locomotive).
 */
static void RemoveFromConsist(Train *part, bool chain = false, Train *block_last = nullptr)
{
	if (block_last != nullptr) {
		/* Detach the whole pre-resolved block. The vehicles in front of it must
		 * point past it, and the block must become a chain of its own. */
		if (part->Previous() != nullptr) part->Previous()->SetNext(block_last->Next());
		part->SetPreviousRaw(nullptr);
		block_last->SetNext(nullptr);
		/* SetNext() only rewrites the caches of the vehicles that stayed
		 * behind. Rebase the detached block too: a drop into an empty depot
		 * slot never calls InsertInConsist(), so nothing else would fix its
		 * First()/Last() and they would still name the old chain. */
		for (Train *w = part; ; w = w->Next()) {
			w->SetFirst(part);
			w->SetLast(block_last);
			if (w == block_last) break;
		}
		return;
	}
	/* Removing (or moving) any member of a multi-part unit removes the complete
	 * unit. A reversed unit stores its base at the tail, so the run has to be
	 * resolved in chain order; walking only towards the tail from the selected
	 * vehicle would leave the other members behind. An ordinary wagon goes the
	 * same way: the articulated parts next to it are those of its neighbour. */
	if (!chain) {
		Train *first;
		Train *last;
		GetChainUnitRun(part, first, last);
		/* Detach the whole block: the part in front of it must point past it and
		 * the block must be a chain of its own, or the insert would keep the old
		 * predecessor and orphan the vehicles ahead of the block. */
		if (first->Previous() != nullptr) first->Previous()->SetNext(last->Next());
		first->SetPreviousRaw(nullptr);
		last->SetNext(nullptr);
		return;
	}

	/* We're moving several vehicles, find the last one in the chain. */
	Train *tail = part;
	while (tail->Next() != nullptr) tail = tail->Next();

	/* Unlink at the front, but make it point to the next
	 * vehicle after the to be remove part. */
	if (part->Previous() != nullptr) part->Previous()->SetNext(tail->Next());

	/* Unlink at the back */
	tail->SetNext(nullptr);
}

/**
 * Inserts a chain into the train at dst.
 * @param dst   the place where to append after.
 * @param chain the chain to actually add.
 * @note Neither side has to be free of articulated parts. A part-first chain is
 *       a legal layout (ReverseTrainNoSwapVehicles() produces it), so the chain
 *       may start with an articulated part and dst may be followed by one.
 */
static void InsertInConsist(Train *dst, Train *chain)
{
	assert(dst != nullptr && chain != nullptr);

	if (chain->Previous() == dst) return;

	chain->Last()->SetNext(dst->Next());
	dst->SetNext(chain);

	/* The splice can leave a member naming a unit that no longer shares this
	 * chain. Drop those pointers now that both sides have their final chain: an
	 * orphan member is its own unit, which keeps every walk inside the chain. */
	Train *head = chain->First();
	for (Train *t = head; t != nullptr; t = t->Next()) {
		if (t->HasUnitMain() && t->GetUnitMain()->First() != head) t->SetUnitMain(nullptr);
	}
}

/**
 * Normalise the dual heads in the train, i.e. if one is
 * missing move that one to this train.
 * @param t the train to normalise.
 * @param pull_in_free_cars Whether free cars between the front half and the
 *                          next engine are pulled inside the dual-head block
 *                          (vanilla depot semantics). Must be false while
 *                          coupling: the absorbed consist's wagons belong
 *                          outside the block and pulling them in corrupts a
 *                          consist that is not safely stopped in a depot.
 * @param other_head The head of the other train that is being arranged. The half that is
 *                   missing here may lead that one; then the vehicle behind it does.
 */
static void NormaliseDualHeads(Train *t, bool pull_in_free_cars, Train **other_head)
{
	/* An articulated engine that was turned round begins with its parts, and nothing goes in between them. */
	auto starts_engine = [](const Train *v) { return v->IsEngine() || (v->IsArticulatedPart() && Train::From(v->GetUnitMain())->IsEngine()); };
	for (; t != nullptr; t = t->GetNextVehicle()) {
		if (!t->IsMultiheaded() || !t->IsEngine()) continue;
		Train *other = t->other_multiheaded_part;
		if (other == nullptr) continue;
		/* Coupling/decoupling keeps a same-chain dual-head pair exactly as it
		 * is, including a reversed rear-first pair and wagons wrapped between
		 * the halves; moving the rear there would undo the orientation.
		 * Depot moves (pull_in_free_cars) must NOT skip: vanilla re-inserts the
		 * rear half after the free cars so they end up inside the dual-head
		 * block. That also repairs chains which were built with the wagons
		 * behind the rear half. A reversed rear-first pair is still left alone
		 * even in a depot, so its orientation is not flipped back. */
		if (other->First() == t->First()) {
			if (!pull_in_free_cars) continue;
			bool rear_before_front = false;
			for (Train *w = other; w != nullptr; w = w->Next()) {
				if (w == t) { rear_before_front = true; break; }
			}
			if (rear_before_front) continue;
		}

		/* Make sure that there are no free cars before next engine.
		 * With pull_in_free_cars the walk overshoots the other dual-head half
		 * (the rear half carries no engine flag), so the rear half is
		 * re-inserted right before the next engine and any free cars in
		 * between end up inside the dual-head block. Without it the walk
		 * stops at the rear half and the surrounding cars keep their place. */
		/* A dual-headed half of a DIFFERENT locomotive is a hard boundary: rear
		 * halves are not engines, so without this check the walk crosses into
		 * the next locomotive and separates two dual-headed engines sharing a
		 * consist. Only our own rear half may be crossed. */
		Train *u;
		for (u = t; u->Next() != nullptr && !starts_engine(u->Next()) &&
				(pull_in_free_cars
					? (u->Next() == t->other_multiheaded_part || !u->Next()->IsMultiheaded())
					: u->Next() != t->other_multiheaded_part);
				u = u->Next()) {}

		if (u == t->other_multiheaded_part) continue;

		if (*other_head == t->other_multiheaded_part) *other_head = t->other_multiheaded_part->Next();

		/* Remove the part from the 'wrong' train */
		RemoveFromConsist(t->other_multiheaded_part);
		/* And add it to the 'right' train */
		InsertInConsist(u, t->other_multiheaded_part);
	}
}

/**
 * Check/validate whether we may actually build a new train.
 * @note All vehicles are/were 'heads' of their chains.
 * @param original_dst The original destination chain.
 * @param dst          The destination chain after constructing the train.
 * @param original_src The original source chain.
 * @param src          The source chain after constructing the train.
 * @return possible error of this command.
 */
static CommandCost CheckNewTrain(Train *original_dst, Train *dst, Train *original_src, Train *src)
{
	/* Proposed chains may not have numbers yet, and a retained controller can
	 * sit behind the physical head. Count identities, not head unit numbers. */
	auto count_proposed = [](const Train *head) {
		if (head == nullptr || head->IsVirtual()) return 0;
		const Train *primary = head->Primary();
		for (const Train *u = head; u != nullptr; u = u->Next()) {
			if (u->IsEngine() || (u == primary && u->IsPrimaryVehicle())) return 1;
		}
		return 0;
	};
	auto count_original = [](const Train *head) {
		return head != nullptr && !head->IsVirtual() && head->Primary()->IsPrimaryVehicle() ? 1 : 0;
	};
	if (count_proposed(src) + count_proposed(dst) - count_original(original_src) - count_original(original_dst) <= 0) return CommandCost();

	/* Get a free unit number and check whether it's within the bounds.
	 * There will always be a maximum of one new train. */
	/* Pass the owner explicitly: consist surgery such as decoupling also runs
	 * outside command context, where _current_company is not usable. */
	Train *proposed = src != nullptr ? src : dst;
	Owner owner = proposed != nullptr ? proposed->Primary()->owner : _current_company;
	if (GetFreeUnitNumber(VehicleType::Train, owner) != UINT16_MAX) return CommandCost();

	return CommandCost(STR_ERROR_TOO_MANY_VEHICLES_IN_GAME);
}

/**
 * Check whether the train parts can be attached.
 * @param t the train to check
 * @return possible error of this command.
 */
static CommandCost CheckTrainAttachment(Train *t)
{
	/* No multi-part train, no need to check. */
	if (t == nullptr || t->Next() == nullptr || (!t->IsEngine() && t->IsStoppedInDepot())) return CommandCost();

	/* The maximum length for a train. For each part we decrease this by one
	 * and if the result is negative the train is simply too long. */
	int allowed_len = _settings_game.vehicle.max_train_length * TILE_SIZE - t->gcache.cached_veh_length;

	/* For free-wagon chains, check if they are within the max_train_length limit. */
	if (!t->IsEngine()) {
		t = t->Next();
		while (t != nullptr) {
			allowed_len -= t->gcache.cached_veh_length;

			t = t->Next();
		}

		if (allowed_len < 0) return CommandCost(STR_ERROR_TRAIN_TOO_LONG);
		return CommandCost();
	}

	Train *head = t;
	Train *prev = t;

	/* Break the prev -> t link so it always holds within the loop. */
	t = t->Next();
	prev->SetNext(nullptr);

	/* Make sure the cache is cleared. */
	head->InvalidateNewGRFCache();

	while (t != nullptr) {
		allowed_len -= t->gcache.cached_veh_length;

		Train *next = t->Next();

		/* Unlink the to-be-added piece; it is already unlinked from the previous
		 * part due to the fact that the prev -> t link is broken. */
		t->SetNext(nullptr);

		/* Don't check callback for articulated or rear dual headed parts */
		if (!t->IsArticulatedPart() && !t->IsRearDualheaded()) {
			/* Back up and clear the first_engine data to avoid using wagon override group */
			EngineID first_engine = t->gcache.first_engine;
			t->gcache.first_engine = EngineID::Invalid();

			/* We don't want the cache to interfere. head's cache is cleared before
			 * the loop and after each callback does not need to be cleared here. */
			t->InvalidateNewGRFCache();

			uint16_t callback = GetVehicleCallbackParent(CBID_TRAIN_ALLOW_WAGON_ATTACH, 0, 0, head->engine_type, t, head);

			/* Restore original first_engine data */
			t->gcache.first_engine = first_engine;

			/* We do not want to remember any cached variables from the test run */
			t->InvalidateNewGRFCache();
			head->InvalidateNewGRFCache();

			if (callback != CALLBACK_FAILED) {
				/* A failing callback means everything is okay */
				StringID error = STR_NULL;

				if (head->GetGRF()->grf_version < 8) {
					if (callback == 0xFD) error = STR_ERROR_INCOMPATIBLE_RAIL_TYPES;
					if (callback  < 0xFD) error = GetGRFStringID(head->GetGRF(), GRFSTR_MISC_GRF_TEXT + callback);
					if (callback >= 0x100) ErrorUnknownCallbackResult(head->GetGRFID(), CBID_TRAIN_ALLOW_WAGON_ATTACH, callback);
				} else {
					if (callback < 0x400) {
						error = GetGRFStringID(head->GetGRF(), GRFSTR_MISC_GRF_TEXT + callback);
					} else {
						switch (callback) {
							case 0x400: // allow if railtypes match (always the case for OpenTTD)
							case 0x401: // allow
								break;

							case 0x40F:
								error = GetGRFStringID(head->GetGRFID(), static_cast<GRFStringID>(GetRegister(0x100)));
								break;

							default:    // unknown reason -> disallow
							case 0x402: // disallow attaching
								error = STR_ERROR_INCOMPATIBLE_RAIL_TYPES;
								break;
						}
					}
				}

				if (error != STR_NULL) return CommandCost(error);
			}
		}

		/* And link it to the new part. */
		prev->SetNext(t);
		prev = t;
		t = next;
	}

	if (allowed_len < 0) return CommandCost(STR_ERROR_TRAIN_TOO_LONG);
	return CommandCost();
}

/**
 * Validate whether we are going to create valid trains.
 * @note All vehicles are/were 'heads' of their chains.
 * @param original_dst The original destination chain.
 * @param dst          The destination chain after constructing the train.
 * @param original_src The original source chain.
 * @param src          The source chain after constructing the train.
 * @param check_limit  Whether to check the vehicle limit.
 * @return possible error of this command.
 */
static CommandCost ValidateTrains(Train *original_dst, Train *dst, Train *original_src, Train *src, bool check_limit)
{
	/* Check whether we may actually construct the trains. */
	CommandCost ret = CheckTrainAttachment(src);
	if (ret.Failed()) return ret;
	ret = CheckTrainAttachment(dst);
	if (ret.Failed()) return ret;

	/* Check whether we need to build a new train. */
	return check_limit ? CheckNewTrain(original_dst, dst, original_src, src) : CommandCost();
}

/**
 * Arrange the trains in the wanted way.
 * @param dst_head   The destination chain of the to be moved vehicle.
 * @param dst        The destination for the to be moved vehicle.
 * @param src_head   The source chain of the to be moved vehicle.
 * @param src        The to be moved vehicle.
 * @param move_chain Whether to move all vehicles after src or not.
 * @param pull_in_free_cars Whether dual-head normalisation may pull free cars
 *                          inside the dual-head block; false while coupling.
 */
static void ArrangeTrains(Train **dst_head, Train *dst, Train **src_head, Train *src, bool move_chain, bool pull_in_free_cars = true)
{
	/* A multi-part unit moves as one block. Everything below has to reason about
	 * the block's chain head, not about the vehicle the caller selected: a
	 * reversed unit stores its base behind its articulated parts, so the selected
	 * vehicle can sit in the middle of the block. Splitting or re-inserting it
	 * alone would orphan the rest of the unit. */
	Train *selected = src;
	Train *block_first = src;
	Train *block_last = src;
	if (!move_chain && src != nullptr) GetMoveUnitRun(src, block_first, block_last);
	if (!move_chain) src = block_first;
	/* A dual-headed locomotive was widened into one block. Remember its tail:
	 * RemoveFromConsist() needs it to detach the whole locomotive, and the
	 * source chain's new head is the vehicle right behind that tail. */
	Train *dual_block_last = nullptr;
	if (!move_chain && selected != nullptr && selected->IsMultiheaded() &&
			selected->other_multiheaded_part != nullptr &&
			selected->other_multiheaded_part->First() == selected->First()) {
		dual_block_last = block_last;
	}

	/* A unit cannot be inserted behind one of its own members: the detach would
	 * leave the destination inside the block and InsertInConsist() would then
	 * splice the block behind its own tail, building a cyclic chain that hangs
	 * every walk over Next(). The command rejects this case before it gets here
	 * (see CmdMoveRailVehicle); this is the safety net for the other callers.
	 * Walk the block only -- walking on past block_last would compare against the
	 * rest of the chain, which is a perfectly legal insert position and dropping
	 * the move there silently breaks every drag towards the rear of a train. */
	if (dst != nullptr && !move_chain) {
		for (Train *t = block_first; ; t = t->Next()) {
			if (t == dst) return;
			if (t == block_last || t->Next() == nullptr) break;
		}
	}

	/* First determine the front of the two resulting trains */
	if (*src_head == *dst_head) {
		/* If we aren't moving part(s) to a new train, we are just moving the
		 * front back and there is not destination head. */
		*dst_head = nullptr;
	} else if (*dst_head == nullptr) {
		/* If we are moving to a new train the head of the move train would become
		 * the head of the new vehicle. */
		*dst_head = src;
	}

	if (src == *src_head) {
		/* If we are moving the front of a train then we are, in effect, creating
		 * a new head for the train. Point to that. Unless we are moving the whole
		 * train in which case there is not 'source' train anymore.
		 * In case we are a multiheaded part we want the complete thing to come
		 * with us, so src->GetNextUnit(), however... when we are e.g. a wagon
		 * that is followed by a rear multihead we do not want to include that. */
		*src_head = move_chain ? nullptr :
				(dual_block_last != nullptr ? dual_block_last->Next() :
					(src->IsMultiheaded() ? src->GetNextUnit() : block_last->Next()));
	}

	/* Now it's just simply removing the part that we are going to move from the
	 * source train and *if* the destination is a not a new train add the chain
	 * at the destination location. */
	RemoveFromConsist(src, move_chain, dual_block_last);
	if (*dst_head != src) {
		/* The spliced chain is the block's chain head, not src: a reversed unit
		 * stores its base behind its articulated parts, so src can sit in the
		 * middle of the block. Inserting src directly would orphan everything in
		 * front of it inside the block. */
		InsertInConsist(dst, block_first);
	}

	/* Now normalise the dual heads, that is move the dual heads around in such
	 * a way that the head and rear of a dual head are in the same train */
	NormaliseDualHeads(*src_head, pull_in_free_cars, dst_head);
	NormaliseDualHeads(*dst_head, pull_in_free_cars, src_head);
}

/**
 * Normalise the head of the train again, i.e. that is tell the world that
 * we have changed and update all kinds of variables.
 * @param head the train to update.
 */
/** Bind physical markers and a single logical identity without moving resources. */
void BindTrainPrimary(Train *head, Train *primary)
{
	if (head == nullptr) return;
	head = head->First();
	bool valid = false;
	bool has_engine = false;
	for (Train *u = head; u != nullptr; u = u->Next()) {
		valid |= u == primary;
		has_engine |= u->IsEngine();
	}
	if (!valid) {
		primary = nullptr;
		/* Preserve an existing identity, but not the implicit physical-head
		 * fallback of a newly built part-first unit. */
		Train *existing = head->Primary();
		for (Train *u = head; u != nullptr; u = u->Next()) {
			if (u == existing && !u->IsArticulatedPart() && !u->IsRearDualheaded() &&
					(u->IsPrimaryVehicle() || u->unitnumber != 0 || u->orders != nullptr)) primary = u;
		}
		if (primary == nullptr) {
			for (Train *u = head; u != nullptr; u = u->Next()) {
				if (u->IsEngine()) { primary = u; break; }
				if (primary == nullptr && !u->IsArticulatedPart() && !u->IsRearDualheaded()) primary = u;
			}
		}
		if (primary == nullptr) primary = head;
	}
	const bool wagon_identity = primary->IsFrontWagon() || has_engine || primary->unitnumber != 0 || primary->orders != nullptr;
	/* Free wagon chains have no controller identity. Keep their primary on the
	 * physical head, even when an articulated unit's base sits behind its parts. */
	if (!wagon_identity) primary = head;
	for (Train *u = head; u != nullptr; u = u->Next()) {
		u->SetPrimary(primary);
		u->ClearFrontEngine();
		u->ClearFrontWagon();
		u->ClearFreeWagon();
	}
	if (has_engine || wagon_identity) {
		if (head->IsEngine()) head->SetFrontEngine(); else head->SetFrontWagon();
	} else {
		head->SetFreeWagon();
	}
	if (primary->IsEngine()) primary->SetFrontEngine();
	else if (wagon_identity) primary->SetFrontWagon();
	/* An engine is built stopped, and a wagon is not. */
	if (primary->IsVirtual() && primary->IsPrimaryVehicle()) primary->vehstatus.Set(VehState::Stopped);
	/* Conservative catch-all for primary rebinding: any vehicle in the chain
	 * in a depot or on a bridge (or an already-flagged primary) requires the
	 * speed reduction until the next authoritative refresh. */
	primary->flags.Set(VehicleRailFlag::ConsistSpeedReduction,
			primary->flags.Test(VehicleRailFlag::ConsistSpeedReduction) || head->ConsistNeedsSpeedReduction());
}

static void MaterialiseTrainPrimary(Train *head)
{
	BindTrainPrimary(head, nullptr);
}

/** Transfer identity only; the caller removes/adds group vehicle statistics. */
void MoveTrainIdentity(Train *old_primary, Train *new_primary)
{
	if (old_primary == nullptr || new_primary == nullptr || old_primary == new_primary || old_primary->owner != new_primary->owner) return;
	const Money lifetime = old_primary->profit_lifetime;
	const GroupID group = old_primary->group_id;
	DeleteVehicleOrders(new_primary);
	new_primary->orders = old_primary->orders;
	new_primary->primary_order = old_primary->primary_order;
	new_primary->primary_order_index = old_primary->primary_order_index;
	new_primary->execute_schedule_stack = old_primary->execute_schedule_stack;
	if (new_primary->orders != nullptr) new_primary->AddToShared(old_primary);
	new_primary->CopyVehicleConfigAndStatistics(old_primary);
	new_primary->unbunch_state = std::move(old_primary->unbunch_state);
	new_primary->wait_couple_acquired_slot = std::exchange(old_primary->wait_couple_acquired_slot, TraceRestrictSlotID::Invalid());
	new_primary->profit_lifetime = lifetime;
	new_primary->speed_restriction = old_primary->speed_restriction;
	new_primary->flags.Set(VehicleRailFlag::SpeedAdaptationExempt, old_primary->flags.Test(VehicleRailFlag::SpeedAdaptationExempt));
	/* Conservative: never clear a speed-reduction flag while transferring identity. */
	new_primary->flags.Set(VehicleRailFlag::ConsistSpeedReduction,
			old_primary->flags.Test(VehicleRailFlag::ConsistSpeedReduction) ||
			new_primary->flags.Test(VehicleRailFlag::ConsistSpeedReduction) ||
			new_primary->ConsistNeedsSpeedReduction());
	for (VehicleFlag flag : {VehicleFlag::TimetableStarted, VehicleFlag::AutofillTimetable,
			VehicleFlag::AutofillPreserveWaitTime, VehicleFlag::ServiceIntervalIsCustom,
			VehicleFlag::ServiceIntervalIsPercent, VehicleFlag::ReplacementPending}) {
		new_primary->vehicle_flags.Set(flag, old_primary->vehicle_flags.Test(flag));
	}
	if (old_primary->vehicle_flags.Test(VehicleFlag::HaveSlot)) {
		TraceRestrictTransferVehicleOccupantInAllSlots(old_primary->index, new_primary->index);
		new_primary->vehicle_flags.Set(VehicleFlag::HaveSlot);
		old_primary->vehicle_flags.Reset(VehicleFlag::HaveSlot);
	}
	OrderBackup::ClearVehicle(old_primary); // While it still shares its orders with the new one.
	DeleteVehicleOrders(old_primary);
	old_primary->execute_schedule_stack.clear();
	old_primary->dispatch_records.clear();
	old_primary->vehicle_flags.Reset(VehicleFlag::ReplacementPending);
	SetTrainGroupID(new_primary, group);
}

std::vector<Train *> CollectTrainPurchasedUnits(Train *head)
{
	std::vector<Train *> units;
	if (head == nullptr) return units;
	head = head->First();
	for (Train *u = head; u != nullptr; u = u->Next()) {
		Train *main = Train::From(u->GetUnitMain());
		if (u->IsRearDualheaded()) main = u->other_multiheaded_part;
		if (main == nullptr || main->First() != head || main->IsArticulatedPart() || main->IsRearDualheaded()) continue;
		if (std::find(units.begin(), units.end(), main) == units.end()) units.push_back(main);
	}
	return units;
}

/** Validate a complete purchased-unit selection, then relink without world movement. */
CommandCost RebuildTrainDepotLayout(const std::vector<Train *> &members, Train *primary, ConsistChangeFlags allowed_changes)
{
	if (members.empty() || primary == nullptr) return CMD_ERROR;
	std::set<Train *> selected;
	std::vector<TrainList> originals;
	std::set<Train *> heads;
	for (Train *u : members) {
		if (u == nullptr || !selected.insert(u).second) return CMD_ERROR;
		if (heads.insert(u->First()).second) {
			originals.emplace_back();
			MakeTrainBackup(originals.back(), u->First());
		}
	}
	if (!selected.count(primary)) return CMD_ERROR;
	/* A selected purchased unit must be complete. Independent wagons wrapped
	 * between a dual head's halves are not members of that purchased unit. */
	for (const TrainList &chain : originals) {
		std::map<Train *, bool> unit_selection;
		for (Train *u : chain) {
			Train *main = Train::From(u->GetUnitMain());
			if (u->IsRearDualheaded()) main = u->other_multiheaded_part;
			if (main == nullptr || main->First() != chain.front()) return CMD_ERROR;
			const bool chosen = selected.count(u) != 0;
			auto [it, inserted] = unit_selection.emplace(main, chosen);
			if (!inserted && it->second != chosen) return CMD_ERROR;
		}
	}
	struct Snapshot {
		Train *u;
		Train *next;
		Train *previous;
		Train *first;
		Train *last;
		Train *primary;
		Vehicle *unit_main;
		uint8_t subtype;
		VehicleRailFlags flags;
		VehicleFlags vehicle_flags;
		NewGRFCache grf_cache;
		TrainCache tcache;
		GroundVehicleCache gcache;
		VehicleCache vcache;
		Direction direction;
		GroundVehicleFlags gv_flags;
		RailTypes railtypes;
		RailTypes compatible_railtypes;
		uint8_t acceleration;
	};
	std::vector<Snapshot> snapshots;
	for (const TrainList &chain : originals) {
		for (Train *u : chain) snapshots.push_back({u, u->Next(), u->Previous(), u->First(), u->Last(), u->Primary(),
				u->HasUnitMain() ? u->GetUnitMain() : nullptr, u->subtype, u->flags, u->vehicle_flags, u->grf_cache, u->tcache,
				u->gcache, u->vcache, u->direction, u->gv_flags, u->railtypes, u->compatible_railtypes, u->acceleration});
	}
	SavedRandomSeeds seeds;
	SaveRandomSeeds(&seeds);
	auto link = [](const std::vector<Train *> &chain) {
		if (chain.empty()) return;
		for (size_t i = 0; i < chain.size(); ++i) {
			chain[i]->SetNextRaw(i + 1 < chain.size() ? chain[i + 1] : nullptr);
			chain[i]->SetPreviousRaw(i > 0 ? chain[i - 1] : nullptr);
			chain[i]->SetFirst(chain.front());
			chain[i]->SetLast(chain.back());
		}
		ResetChainNonFrontMarkers(chain.front());
	};
	/* Cut every link first: omitted vehicles must never retain links into the
	 * selected chain, including when autoreplace restores the old layout. */
	for (const Snapshot &s : snapshots) {
		s.u->SetNextRaw(nullptr);
		s.u->SetPreviousRaw(nullptr);
		s.u->SetFirst(s.u);
		s.u->SetLast(s.u);
	}
	std::vector<Train *> omitted_heads;
	for (const TrainList &chain : originals) {
		TrainList omitted;
		for (Train *u : chain) if (!selected.count(u)) omitted.push_back(u);
		if (omitted.empty()) continue;
		link(omitted);
		Train *old_primary = nullptr;
		for (const Snapshot &s : snapshots) if (s.u == chain.front()) { old_primary = s.primary; break; }
		BindTrainPrimary(omitted.front(), old_primary);
		omitted_heads.push_back(omitted.front());
	}
	link(members);
	BindTrainPrimary(members.front(), primary);
	members.front()->InvalidateNewGRFCacheOfChain();
	CommandCost result;
	uint length = 0;
	for (Train *u : members) length += u->gcache.cached_veh_length;
	if (length > _settings_game.vehicle.max_train_length * TILE_SIZE) result = CommandCost(STR_ERROR_TRAIN_TOO_LONG);
	if (result.Succeeded()) result = CheckTrainAttachment(members.front());
	/* Attachment callbacks temporarily cut the chain, including on failure. */
	link(members);
	for (const Snapshot &s : snapshots) s.u->SetUnitMain(s.unit_main);
	BindTrainPrimary(members.front(), primary);
	ConsistChangeFlags check_changes = allowed_changes;
	check_changes.Set(ConsistChangeFlag::CheckOnly);
	if (result.Succeeded() && !members.front()->CanConsistChange(check_changes)) result = CMD_ERROR;
	/* Use the proposed callback lengths, not stale pre-rebuild geometry. */
	if (result.Succeeded()) {
		uint proposed_length = 0;
		for (Train *u : members) {
			const Engine *e = u->GetEngine();
			const RailVehicleInfo &rvi = e->VehInfo<RailVehicleInfo>();
			uint16_t shorten = CALLBACK_FAILED;
			if (e->GetGRF() != nullptr && e->GetGRF()->grf_version >= 8) shorten = GetVehicleProperty(u, PROP_TRAIN_SHORTEN_FACTOR, CALLBACK_FAILED);
			else if (e->info.callback_mask.Test(VehicleCallbackMask::Length)) shorten = GetVehicleCallback(CBID_VEHICLE_LENGTH, 0, 0, u->engine_type, u);
			if (shorten == CALLBACK_FAILED) shorten = rvi.shorten_factor;
			proposed_length += VEHICLE_LENGTH - Clamp(shorten, 0, VEHICLE_LENGTH - 1);
		}
		if (proposed_length > _settings_game.vehicle.max_train_length * TILE_SIZE) result = CommandCost(STR_ERROR_TRAIN_TOO_LONG);
	}
	RestoreRandomSeeds(seeds);
	if (result.Failed()) {
		for (const Snapshot &s : snapshots) {
			s.u->SetNextRaw(s.next);
			s.u->SetPreviousRaw(s.previous);
			s.u->SetFirst(s.first);
			s.u->SetLast(s.last);
			s.u->SetPrimary(s.primary);
			s.u->SetUnitMain(s.unit_main);
			s.u->subtype = s.subtype;
			s.u->flags = s.flags;
			s.u->vehicle_flags = s.vehicle_flags;
			s.u->grf_cache = s.grf_cache;
			s.u->tcache = s.tcache;
			s.u->gcache = s.gcache;
			s.u->vcache = s.vcache;
			s.u->direction = s.direction;
			s.u->gv_flags = s.gv_flags;
			s.u->railtypes = s.railtypes;
			s.u->compatible_railtypes = s.compatible_railtypes;
			s.u->acceleration = s.acceleration;
		}
		for (Train *head : heads) ResetChainNonFrontMarkers(head);
		return result;
	}
	/* Cache-only finalization: callers apply Capacity at their irrevocable
	 * Execute stage after identity/cargo transfers have succeeded. */
	ConsistChangeFlags cache_changes = allowed_changes;
	cache_changes.Set(ConsistChangeFlag::CheckOnly);
	members.front()->ConsistChanged(cache_changes);
	for (Train *head : omitted_heads) head->ConsistChanged(cache_changes);
	InvalidateVehicleTickCaches();
	return CommandCost();
}

/**
 * The window classes that show a whole consist, and are therefore kept open across a consist
 * change instead of being closed. They are keyed by a single vehicle id, so a consist change
 * has to re-key them; see RekeyConsistWindows().
 */
static constexpr WindowClass _consist_window_classes[] = {
	WindowClass::VehicleView,
	WindowClass::VehicleDetails,
	WindowClass::VehicleOrders,
	WindowClass::VehicleRefit,
	WindowClass::VehicleTimetable,
};

/**
 * Keep one window per consist window class across a consist change.
 *
 * A consist window is keyed by one vehicle id but displays everything from the primary, so a
 * consist change that moves the primary leaves the window pointing at a vehicle that no longer
 * carries the consist. Closing every window avoided that, but at the cost of losing the window
 * on every couple, decouple and depot rebuild. Instead, one window per class is re-keyed to the
 * new primary and refreshed; the windows of the other members have no consist left to follow, so
 * those are closed.
 *
 * @param members every vehicle of the chain, as passed to NormaliseTrainHead().
 * @param new_prim the primary the chain ended up with.
 */
static void RekeyConsistWindows(const std::vector<Train *> &members, const Train *new_prim)
{
	for (WindowClass wc : _consist_window_classes) {
		/* Prefer a window that is already keyed to the new primary, so one the player opened on
		 * the surviving vehicle is not moved at all. */
		const Train *from = nullptr;
		for (const Train *u : members) {
			if (FindWindowById(wc, u->index) == nullptr) continue;
			if (u == new_prim) {
				from = u;
				break;
			}
			if (from == nullptr) from = u;
		}

		/* Move the survivor onto the primary before closing, so the window just moved is not
		 * closed again by the loop below. */
		if (from != nullptr && from != new_prim) ChangeVehicleViewWindow(from->index, new_prim->index);

		for (const Train *u : members) {
			if (u == new_prim) continue;
			CloseWindowById(wc, u->index.base());
		}

		/* The key did not change for a window that was already on the primary, but everything it
		 * displays is stale now, so refresh it either way. */
		if (from != nullptr) InvalidateWindowData(wc, new_prim->index, VIWD_CONSIST_CHANGED);
	}
}

static void NormaliseTrainHead(Train *head, ConsistChangeFlags allowed_changes)
{
	/* Not much to do! */
	if (head == nullptr) return;

	/* Unify the primary pointers of the chain (single driver, consistent
	 * resolution, valid carrier), then re-key the vehicle windows of the chain to the primary it
	 * ends up with, so that a couple, a decouple or a depot rebuild keeps the window the player
	 * is looking at. */
	std::vector<VehicleID> previous_ids;
	{
		std::vector<Train *> members;
		for (Train *u = head; u != nullptr; u = u->Next()) {
			members.push_back(u);
			previous_ids.push_back(u->index);
			if (u->Primary() != nullptr) previous_ids.push_back(u->Primary()->index);
		}

		BindTrainPrimary(head, head->Primary());
		Train *new_prim = head->Primary();
		for (Train *u : members) {
			DeleteNewGRFInspectWindow(GrfSpecFeature::Trains, u->index.base());
		}

		RekeyConsistWindows(members, new_prim);
	}

	/* Tell the 'world' the train changed. Physical caches are always recomputed
	 * on the chain head, even when 'head' is the primary vehicle mid-chain. */
	head->First()->ConsistChanged(allowed_changes);
	/* A consist change can alter passenger capacities and the primary identity. */
	PassengerSeatInventory::InvalidateVehicle(head->Primary()->index);
	for (VehicleID id : previous_ids) PassengerSeatInventory::InvalidateVehicle(id);
	UpdateTrainGroupID(head->Primary());
	head->RefreshConsistSpeedReductionFlag();

	/* Identity operations (refit button, windows, unit number) belong to the
	 * primary vehicle, which may sit mid-chain when it is not the chain head. */
	Train *ident = head->Primary();
	if (!ident->IsPrimaryVehicle()) return;

	/* Update the refit button and window */
	InvalidateWindowData(WindowClass::VehicleRefit, ident->index, VIWD_CONSIST_CHANGED);
	SetWindowWidgetDirty(WindowClass::VehicleView, ident->index, WID_VV_REFIT);

	/* Refresh the rest of the kept consist windows. RekeyConsistWindows() already invalidated
	 * them, but it runs before the primary is final, so a window re-keyed to a primary that
	 * changed again afterwards would be left stale. */
	for (WindowClass wc : _consist_window_classes) {
		InvalidateWindowData(wc, ident->index, VIWD_CONSIST_CHANGED);
	}

	/* If we don't have a unit number yet, set one. */
	if (ident->unitnumber != 0 || HasBit(ident->subtype, GVSF_VIRTUAL)) return;
	ident->unitnumber = Company::Get(ident->owner)->freeunits[ident->type].UseID(GetFreeUnitNumber(VehicleType::Train, ident->owner));
}

CommandCost CmdMoveVirtualRailVehicle(DoCommandFlags flags, VehicleID src_veh, VehicleID dest_veh, MoveRailVehicleFlags move_flags)
{
	Train *src = Train::GetIfValid(src_veh);
	if (src == nullptr || !src->IsVirtual()) return CMD_ERROR;

	return CmdMoveRailVehicle(flags, src_veh, dest_veh, move_flags | MoveRailVehicleFlags::Virtual);
}

/**
 * Move a rail vehicle around inside the depot.
 * @param flags type of operation
 *              Note: DoCommandFlag::AutoReplace is set when autoreplace tries to undo its modifications or moves vehicles to temporary locations inside the depot.
 * @param src_veh source vehicle index
 * @param dest_veh what wagon to put the source wagon AFTER, XXX - VehicleID::Invalid() to make a new line
 * @param move_chain move all vehicles following the source vehicle
 * @return the cost of this operation or an error
 */
CommandCost CmdMoveRailVehicle(DoCommandFlags flags, VehicleID src_veh, VehicleID dest_veh, MoveRailVehicleFlags move_flags)
{
	bool move_chain = HasFlag(move_flags, MoveRailVehicleFlags::MoveChain);
	bool new_head = HasFlag(move_flags, MoveRailVehicleFlags::NewHead);

	Train *src = Train::GetIfValid(src_veh);
	if (src == nullptr) return CMD_ERROR;
	if (src->IsInExternalTrip()) return CommandCost(STR_EXTERNAL_TRIP_LOCKED);

	CommandCost ret = CheckOwnership(src->owner);
	if (ret.Failed()) return ret;

	/* Do not allow moving crashed vehicles inside the depot, it is likely to cause asserts later */
	if (src->vehstatus.Test(VehState::Crashed)) return CMD_ERROR;

	if (src->IsVirtual() != HasFlag(move_flags, MoveRailVehicleFlags::Virtual)) return CMD_ERROR;

	/* if nothing is selected as destination, try and find a matching vehicle to drag to. */
	Train *dst;
	if (dest_veh == VehicleID::Invalid()) {
		if (!src->IsEngine() && !src->IsVirtual() && !flags.Test(DoCommandFlag::AutoReplace)) {
			/* Try each possible destination target, if none succeed do not append to a free wagon chain */
			std::vector<Train *> destination_candidates = FindGoodVehiclePosList(src);
			for (Train *try_dest : destination_candidates) {
				CommandCost cost = CmdMoveRailVehicle(flags, src_veh, try_dest->index, move_flags);
				if (cost.Succeeded()) return cost;
			}
		}
		dst = nullptr;
	} else {
		dst = Train::GetIfValid(dest_veh);
		if (dst == nullptr) return CMD_ERROR;
		if (dst->IsInExternalTrip()) return CommandCost(STR_EXTERNAL_TRIP_LOCKED);

		CommandCost ret = CheckOwnership(dst->owner);
		if (ret.Failed()) return ret;

		/* Do not allow appending to crashed vehicles, too */
		if (dst->vehstatus.Test(VehState::Crashed)) return CMD_ERROR;

		if (dst->IsVirtual() != HasFlag(move_flags, MoveRailVehicleFlags::Virtual)) return CMD_ERROR;
	}

	/* Resolve the selected vehicles to the member of their unit that the
	 * caller's conditions apply to. GetFirstEnginePart() cannot be used here: it
	 * answers through unit_main, and a reversed unit stores its base behind its
	 * articulated parts, so it would substitute a different part of the unit for
	 * the one that was actually clicked. Insert behind the unit's chain-order last
	 * member instead, and keep src exactly as selected. */
	Train *src_unit_first;
	Train *src_unit_last;
	/* A dual-headed locomotive moves as one block: rejecting a drop inside the
	 * block has to consider both halves, not only the clicked one. */
	GetMoveUnitRun(src, src_unit_first, src_unit_last);
	if (dst != nullptr) {
		Train *dst_unit_first;
		Train *dst_unit_last;
		GetChainUnitRun(dst, dst_unit_first, dst_unit_last);
		dst = dst_unit_last;
	}

	/* Moving a unit to a position inside itself is not a move. This cannot rely
	 * on src == dst alone: with a reversed unit the caller's destination is the
	 * vehicle it was dropped behind, which may be a different member of the very
	 * same unit (the base sits behind its articulated parts). Rejecting it here
	 * keeps ArrangeTrains() from detaching the block and then splicing it behind
	 * its own tail, which builds a cyclic chain that hangs every Next() walk.
	 * Walk up to src_unit_last only; the rest of the chain is a legal target. */
	if (!move_chain && dst != nullptr) {
		for (Train *t = src_unit_first; ; t = t->Next()) {
			if (t == dst) return CommandCost();
			if (t == src_unit_last || t->Next() == nullptr) break;
		}
	}
	/* don't move the same vehicle.. */
	if (src == dst) return CommandCost();

	/* A suffix move starts at the physical front of the clicked purchased
	 * unit, never at a reversed unit's base behind its articulated parts. */
	if (move_chain) src = src->GetUnitChainFront();

	/* locate the head of the two chains */
	Train *src_head = src->First();
	assert(HasBit(src_head->subtype, GVSF_VIRTUAL) == HasBit(src->subtype, GVSF_VIRTUAL));
	Train *dst_head;
	if (dst != nullptr) {
		dst_head = dst->First();
		assert(HasBit(dst_head->subtype, GVSF_VIRTUAL) == HasBit(dst->subtype, GVSF_VIRTUAL));
		if (dst_head->tile != src_head->tile || (!src_head->IsVirtual() && !SameDepotLayer(*dst_head, *src_head))) return CMD_ERROR;
	} else {
		dst_head = nullptr;
	}

	/* The rear half is draggable too, but only together with its front half.
	 * A pair that is already split across chains cannot be repaired by a depot
	 * drag, so keep the vanilla rejection for that broken state. */
	if (src->IsRearDualheaded() && (src->other_multiheaded_part == nullptr ||
			src->other_multiheaded_part->First() != src->First())) {
		return CommandCost(STR_ERROR_REAR_ENGINE_FOLLOW_FRONT);
	}

	/* When moving all wagons, we can't have the same src_head and dst_head */
	if (move_chain && src_head == dst_head) return CommandCost();

	/* When moving a multiheaded part to be place after itself, bail out. */
	if (!move_chain && dst != nullptr && dst->IsRearDualheaded() && src == dst->other_multiheaded_part) return CommandCost();

	/* Check if all vehicles in the source train are stopped inside a depot. */
	/* Do this check only if the vehicle to be moved is non-virtual */
	if (!HasFlag(move_flags, MoveRailVehicleFlags::Virtual)) {
		if (!src_head->IsStoppedInDepot()) return CommandCost(STR_ERROR_TRAINS_CAN_ONLY_BE_ALTERED_INSIDE_A_DEPOT);
	}

	/* Check if all vehicles in the destination train are stopped inside a depot. */
	/* Do this check only if the destination vehicle is non-virtual */
	if (!HasFlag(move_flags, MoveRailVehicleFlags::Virtual)) {
		if (dst_head != nullptr && !dst_head->IsStoppedInDepot()) return CommandCost(STR_ERROR_TRAINS_CAN_ONLY_BE_ALTERED_INSIDE_A_DEPOT);
	}

	/* First make a backup of the order of the trains. That way we can do
	 * whatever we want with the order and later on easily revert. */
	TrainList original_src;
	TrainList original_dst;

	MakeTrainBackup(original_src, src_head);
	MakeTrainBackup(original_dst, dst_head);

	/* Also make backup of the original heads as ArrangeTrains can change them.
	 * For the destination head we do not care if it is the same as the source
	 * head because in that case it's just a copy. */
	Train *original_src_head = src_head;
	Train *original_dst_head = (dst_head == src_head ? nullptr : dst_head);

	/* We want this information from before the rearrangement, but execute this after the validation.
	 * original_src_head can't be nullptr; src is by definition != nullptr, so src_head can't be nullptr as
	 * src->GetFirst() always yields non-nullptr, so eventually original_src_head != nullptr as well. */
	Train *original_src_primary = src_head->Primary();
	Train *original_dst_primary = original_dst_head == nullptr ? nullptr : original_dst_head->Primary();
	bool original_src_head_front_engine = original_src_primary->IsPrimaryVehicle();
	bool original_dst_head_front_engine = original_dst_primary != nullptr && original_dst_primary->IsPrimaryVehicle();

	/* (Re)arrange the trains in the wanted arrangement. */
	ArrangeTrains(&dst_head, dst, &src_head, src, move_chain);

	/* ArrangeTrains() can hand a head that was resolved before the splice. When
	 * the moved block is a reversed unit its base sits behind its articulated
	 * parts, so the recorded head may now be in the middle of the merged chain or
	 * in the other chain entirely. The two live chains are the ones the surviving
	 * vehicles belong to; re-derive both heads from them so the normalisation and
	 * statistics below operate on real chain fronts. */
	if (src_head != nullptr) src_head = src_head->First();
	if (dst_head != nullptr) dst_head = dst_head->First();
	if (src_head != nullptr && dst_head != nullptr && src_head == dst_head) dst_head = nullptr;

	/* Every vehicle has to stand in one of these two trains now. A row that neither of the heads
	 * leads would never be normalised: its vehicles would go on naming a train that they have left. */
	size_t arranged = 0;
	for (const Train *head : {src_head, dst_head}) {
		for (const Train *t = head; t != nullptr; t = t->Next()) arranged++;
	}
	if (arranged != original_src.size() + (original_dst_head != nullptr ? original_dst.size() : 0)) {
		RestoreTrainBackup(original_src);
		RestoreTrainBackup(original_dst);
		return CommandCost(STR_ERROR_REAR_ENGINE_FOLLOW_FRONT);
	}

	if (!flags.Test(DoCommandFlag::AutoReplace)) {
		/* If the autoreplace flag is set we do not need to test for the validity
		 * because we are going to revert the train to its original state. As we
		 * assume the original state was correct autoreplace can skip this. */
		ret = ValidateTrains(original_dst_head, dst_head, original_src_head, src_head, true);
		if (ret.Failed()) {
			/* Restore the train we had. */
			RestoreTrainBackup(original_src);
			RestoreTrainBackup(original_dst);
			return ret;
		}
	}

	/* do it? */
	if (flags.Test(DoCommandFlag::Execute)) {
		/* Count logical identities, never both physical head and mid-chain primary. */
		if (original_src_head_front_engine) GroupStatistics::CountVehicle(original_src_primary, -1);
		if (original_dst_head_front_engine) GroupStatistics::CountVehicle(original_dst_primary, -1);

		auto contains = [](Train *head, const Train *part) {
			for (Train *u = head; u != nullptr; u = u->Next()) if (u == part) return true;
			return false;
		};
		auto choose = [&](Train *head) -> Train * {
			if (head == nullptr) return nullptr;
			if (contains(head, original_dst_primary) && original_dst_head_front_engine) return original_dst_primary;
			if (!new_head && contains(head, original_src_primary) && original_src_head_front_engine) return original_src_primary;
			Train *fallback = nullptr;
			for (Train *u = head; u != nullptr; u = u->Next()) {
				if (new_head && u == original_src_primary) continue;
				if (u->IsEngine()) return u;
				if (fallback == nullptr && !u->IsArticulatedPart() && !u->IsRearDualheaded()) fallback = u;
			}
			return fallback != nullptr ? fallback : Train::From(head->GetUnitMain());
		};
		Train *src_primary = choose(src_head);
		Train *dst_primary = choose(dst_head);
		if (src_head != nullptr) {
			BindTrainPrimary(src_head, src_primary);
			src_primary = src_head->Primary();
		}
		if (dst_head != nullptr) {
			BindTrainPrimary(dst_head, dst_primary);
			dst_primary = dst_head->Primary();
		}

		/* If an old identity is absorbed by an existing destination, hand it to
		 * the surviving source only when the source needs that identity. A move
		 * within one chain keeps its original carrier in place. NewHead explicitly
		 * requests dropping the moved carrier's identity, as before. */
		if (original_src_head_front_engine && ((original_src_primary != src_primary && original_src_primary != dst_primary) || new_head)) {
			if (src_primary != nullptr && src_primary->IsPrimaryVehicle() && src_primary->owner == original_src_primary->owner) {
				MoveTrainIdentity(original_src_primary, src_primary);
			} else {
				OrderBackup::ClearVehicle(original_src_primary); // While it still shares its orders.
				DeleteVehicleOrders(original_src_primary);
				original_src_primary->ReleaseUnitNumber();
				original_src_primary->dispatch_records.clear();
				original_src_primary->execute_schedule_stack.clear();
				if (original_src_primary->vehicle_flags.Test(VehicleFlag::HaveSlot)) TraceRestrictRemoveVehicleFromAllSlots(original_src_primary->index);
				original_src_primary->vehicle_flags.Reset(VehicleFlag::HaveSlot);
				original_src_primary->vehicle_flags.Reset(VehicleFlag::ReplacementPending);
			}
			if (!_settings_game.vehicle.non_leading_engines_keep_name) original_src_primary->name.clear();
			SetWindowDirty(WindowClass::Company, _current_company);
		}
		/* An independent newly created train starts in the default group; a
		 * transferred identity or a retained carrier keeps its existing group. */
		for (Train *prim : {src_primary, dst_primary}) {
			if (prim != nullptr && prim->IsPrimaryVehicle() && prim->unitnumber == 0 && prim != original_src_primary && prim != original_dst_primary) SetTrainGroupID(prim, DEFAULT_GROUP);
		}

		/* Handle 'new engine' part of cases #1b, #2b, #3b, #4b and #5 in NormaliseTrainHead. */
		NormaliseTrainHead(src_head, CCF_ARRANGE);
		NormaliseTrainHead(dst_head, CCF_ARRANGE);

		/* Add new heads to statistics.
		 * This should be done after NormaliseTrainHead due to engine total limit checks in GetFreeUnitNumber. */
		if (src_head != nullptr && src_head->Primary()->IsPrimaryVehicle()) GroupStatistics::CountVehicle(src_head->Primary(), 1);
		if (dst_head != nullptr && dst_head->Primary()->IsPrimaryVehicle()) GroupStatistics::CountVehicle(dst_head->Primary(), 1);

		if (!flags.Test(DoCommandFlag::NoCargoCapacityCheck)) {
			CheckCargoCapacity(src_head);
			CheckCargoCapacity(dst_head);
		}

		/* A drag-drop edit of a consist in a depot always leaves it stopped,
		 * so neither a mid-chain primary nor any other partial head/primary
		 * state can cause an unexpected departure. */
		if (!HasFlag(move_flags, MoveRailVehicleFlags::Virtual)) {
			if (src_head != nullptr) {
				for (Train *u = src_head->First(); u != nullptr; u = u->Next()) u->vehstatus.Set(VehState::Stopped);
			}
			if (dst_head != nullptr) {
				for (Train *u = dst_head->First(); u != nullptr; u = u->Next()) u->vehstatus.Set(VehState::Stopped);
			}
		}

		if (src_head != nullptr) {
			src_head->last_loading_station = StationID::Invalid();
			src_head->vehicle_flags.Reset(VehicleFlag::LastLoadStationSeparate);
		}
		if (dst_head != nullptr) {
			dst_head->last_loading_station = StationID::Invalid();
			dst_head->vehicle_flags.Reset(VehicleFlag::LastLoadStationSeparate);
		}

		if (src_head != nullptr) src_head->First()->MarkDirty();
		if (dst_head != nullptr) dst_head->First()->MarkDirty();

		/* We are undoubtedly changing something in the depot and train list. */
		/* But only if the moved vehicle is not virtual */
		if (!HasBit(src->subtype, GVSF_VIRTUAL)) {
			InvalidateVehicleDepotWindow(src);
			InvalidateVehicleListWindows(VehicleType::Train);
		}
	} else {
		/* We don't want to execute what we're just tried. */
		RestoreTrainBackup(original_src);
		RestoreTrainBackup(original_dst);
	}

	InvalidateVehicleTickCaches();

	return CommandCost();
}

/**
 * Sell a (single) train wagon/engine.
 * @param flags type of operation
 * @param t     the train wagon to sell
 * @param sell_chain  the selling mode
 * - sell_chain = false: only sell the single dragged wagon/engine (and any belonging rear-engines)
 * - sell_chain = true:  sell the vehicle and all vehicles following it in the chain
 *                       if the wagon is dragged, don't delete the possibly belonging rear-engine to some front
 * @param backup_order make order backup?
 * @param user  the user for the order backup.
 * @return the cost of this operation or an error
 */
CommandCost CmdSellRailWagon(DoCommandFlags flags, Vehicle *t, bool sell_chain, bool backup_order, ClientID user)
{
	if (t->IsInExternalTrip()) return CommandCost(STR_EXTERNAL_TRIP_LOCKED);
	Train *clicked = Train::From(t);
	/* A rear-first complete consist is a legal whole-chain sale, but a rear
	 * half cannot be sold independently of its purchased front half. */
	if (clicked->IsRearDualheaded() && (!sell_chain || clicked != clicked->First())) return CommandCost(STR_ERROR_REAR_ENGINE_FOLLOW_FRONT);
	Train *v;
	Train *unit_last;
	GetChainUnitRun(clicked, v, unit_last);
	Train *first = v->First();
	Train *primary = first->Primary();
	const bool original_primary_vehicle = primary->IsPrimaryVehicle();
	TrainList original;
	MakeTrainBackup(original, first);

	/* Selling a purchase is not dragging its enclosing dual-head block:
	 * independent wagons between the two halves must stay in the depot. */
	std::set<Train *> selected;
	if (sell_chain) {
		for (Train *part = v; part != nullptr; part = part->Next()) selected.insert(part);
	} else {
		/* The other half of a dual-headed engine follows below. */
		for (Train *part = v; ; part = part->Next()) {
			selected.insert(part);
			if (part == unit_last) break;
		}
	}
	for (Train *part : original) {
		const Train *main = Train::From(part->GetUnitMain());
		if (main->First() != first) return CMD_ERROR;
		/* A part that names no base goes with the vehicle in front of it. Earlier programs could tear an
		 * articulated vehicle apart, and what they left in a saved game has to be saleable. */
		if (part->IsArticulatedPart() && part->HasUnitMain() && (main == part || main->IsArticulatedPart() || main->IsRearDualheaded())) return CMD_ERROR;
		if (!part->IsMultiheaded()) continue;
		Train *other = part->other_multiheaded_part;
		if (other == nullptr || other->First() != first || other->other_multiheaded_part != part) return CMD_ERROR;
		if (!part->IsEngine()) continue;
		/* A suffix starting at a wagon leaves the preceding engine's rear half
		 * with that engine; selecting the front half always sells both halves. */
		if (selected.count(part) != 0) selected.insert(other);
		else selected.erase(other);
	}
	/* A vehicle is sold with all its parts or not at all: a part that stays would go on naming a base that is gone. */
	for (Train *part : original) {
		if (selected.count(part) != selected.count(Train::From(part->GetUnitMain()))) return CMD_ERROR;
	}
	TrainList sold, remaining;
	CommandCost cost(ExpensesType::NewVehicles);
	for (Train *part : original) {
		if (selected.count(part) != 0) {
			CommandCost owner = CheckOwnership(part->owner);
			if (owner.Failed()) return owner;
			sold.push_back(part);
			cost.AddCost(-part->value);
		} else {
			remaining.push_back(part);
		}
	}
	if (sold.empty()) return CMD_ERROR;
	const bool primary_sold = selected.count(primary) != 0;

	struct CacheSnapshot {
		Train *part;
		NewGRFCache grf_cache;
		TrainCache tcache;
		GroundVehicleCache gcache;
		VehicleCache vcache;
	};
	std::vector<CacheSnapshot> caches;
	for (Train *part : original) caches.push_back({part, part->grf_cache, part->tcache, part->gcache, part->vcache});
	SavedRandomSeeds seeds;
	SaveRandomSeeds(&seeds);
	auto link = [](const TrainList &chain) {
		for (size_t i = 0; i < chain.size(); ++i) {
			chain[i]->SetNextRaw(i + 1 < chain.size() ? chain[i + 1] : nullptr);
			chain[i]->SetPreviousRaw(i > 0 ? chain[i - 1] : nullptr);
			chain[i]->SetFirst(chain.front());
			chain[i]->SetLast(chain.back());
		}
		if (!chain.empty()) ResetChainNonFrontMarkers(chain.front());
	};
	bool committed = false;
	auto rollback = scope_guard([&]() {
		if (committed) return;
		link(original);
		original.RestoreState();
		for (const CacheSnapshot &s : caches) {
			s.part->grf_cache = s.grf_cache;
			s.part->tcache = s.tcache;
			s.part->gcache = s.gcache;
			s.part->vcache = s.vcache;
		}
		RestoreRandomSeeds(seeds);
		InvalidateVehicleTickCaches();
	});
	link(sold);
	link(remaining);
	Train *new_head = remaining.empty() ? nullptr : remaining.front();
	Train *new_primary = nullptr;
	if (new_head != nullptr) {
		if (!primary_sold) new_primary = primary;
		else {
			/* A locomotive left behind keeps a train identity. Pure wagons
			 * become a free chain, not an extra numbered front-wagon train. */
			for (Train *part : remaining) {
				part->ClearFrontEngine();
				part->ClearFrontWagon();
				part->ClearFreeWagon();
				if (new_primary == nullptr && part->IsEngine()) new_primary = part;
			}
		}
		BindTrainPrimary(new_head, new_primary);
		new_primary = new_head->Primary();
		new_head->InvalidateNewGRFCacheOfChain();
		CommandCost ret = CheckTrainAttachment(new_head);
		/* Attachment callbacks cut links temporarily, including on failure. */
		link(remaining);
		if (ret.Failed()) return ret;
		if (primary_sold && new_primary->IsPrimaryVehicle() && new_primary->owner != primary->owner &&
				!flags.Test(DoCommandFlag::AutoReplace) && GetFreeUnitNumber(VehicleType::Train, new_primary->owner) == UINT16_MAX) return CommandCost(STR_ERROR_TOO_MANY_VEHICLES_IN_GAME);
	}
	if (!flags.Test(DoCommandFlag::Execute)) return cost;

	/* No fallible checks or rollback may follow the identity transfer. */
	committed = true;
	if (primary_sold && original_primary_vehicle) GroupStatistics::CountVehicle(primary, -1);
	if (primary_sold && original_primary_vehicle && new_primary != nullptr && new_primary->IsPrimaryVehicle() && new_primary->owner == primary->owner) {
		MoveTrainIdentity(primary, new_primary);
		extern void ChangeVehicleViewports(VehicleID from_index, VehicleID to_index);
		extern void ChangeVehicleNews(VehicleID from_index, VehicleID to_index);
		ChangeVehicleViewports(primary->index, new_primary->index);
		ChangeVehicleViewWindow(primary->index, new_primary->index);
		ChangeVehicleNews(primary->index, new_primary->index);
	} else if (primary_sold && original_primary_vehicle && backup_order) {
		OrderBackup::Backup(primary, user);
	}
	/* Retiring parts must not acquire a newly counted identity. Their windows
	 * and backups are cleaned up by ID, independently of these markers. */
	for (Train *part : sold) {
		part->SetPrimary(sold.front());
		part->ClearFrontEngine();
		part->ClearFrontWagon();
		part->ClearFreeWagon();
	}
	NormaliseTrainHead(new_head, CCF_ARRANGE);
	if (primary_sold && new_primary != nullptr && new_primary->IsPrimaryVehicle()) GroupStatistics::CountVehicle(new_primary, 1);
	if (!v->IsVirtual()) {
		InvalidateVehicleDepotWindow(v);
		InvalidateVehicleListWindows(VehicleType::Train);
	}
	delete sold.front();
	InvalidateVehicleTickCaches();
	return cost;
}

/** Sprite geometry is independent of position. Build it once for every length and facing. */
static constexpr auto _train_sprite_bounds = [] {
	std::array<std::array<DirectionIndexArray<SpriteBounds>, VEHICLE_LENGTH + 1>, 2> table{};
	for (int flipped : {0, 1}) {
		/* Include zero for parts whose length cache has not yet been filled. */
		for (uint8_t length = 0; length <= VEHICLE_LENGTH; ++length) {
			auto &bounds = table[flipped][length];
			/* Reversing an odd-length sprite changes which end gets the extra pixel. */
			const int8_t half = (VEHICLE_LENGTH - length + flipped) / 2;
			const int8_t near_origin = -(length + 1 - flipped) / 2;
			const int8_t far_origin = -(length + flipped) / 2;
			const int8_t far_offset = 1 + length - static_cast<int>(VEHICLE_LENGTH);
			bounds[Direction::NE] = {{near_origin, -1, 0}, {length, 3, 6}, {1, 0, 0}};
			bounds[Direction::NW] = {{-1, near_origin, 0}, {3, length, 6}, {0, 1, 0}};
			bounds[Direction::SW] = {{far_origin, -1, 0}, {length, 3, 6}, {far_offset, 0, 0}};
			bounds[Direction::SE] = {{-1, far_origin, 0}, {3, length, 6}, {0, far_offset, 0}};
			/* On a bend the box stays 3 by 3 and only its centre shifts. */
			const int8_t opposite = -half;
			bounds[Direction::N] = {{-1, -1, 0}, {3, 3, 6}, {half, half, 0}};
			bounds[Direction::E] = {{-1, -1, 0}, {3, 3, 6}, {half, opposite, 0}};
			bounds[Direction::S] = {{-1, -1, 0}, {3, 3, 6}, {opposite, opposite, 0}};
			bounds[Direction::W] = {{-1, -1, 0}, {3, 3, 6}, {opposite, half, 0}};
		}
	}
	return table;
}();

void Train::UpdateDeltaXY()
{
	/* GetImage reverses the facing even when a NewGRF handles the flip itself.
	 * RailFlips only opts out of the shortening and rounding correction. */
	const bool flipped = this->flags.Test(VehicleRailFlag::Flipped);
	const Direction dir = flipped ? ReverseDir(this->direction) : this->direction;
	const bool adjust = flipped && !EngInfo(this->engine_type)->misc_flags.Test(EngineMiscFlag::RailFlips);
	dbg_assert(this->gcache.cached_veh_length <= VEHICLE_LENGTH && IsValidDirection(dir));
	this->bounds = _train_sprite_bounds[adjust][this->gcache.cached_veh_length][dir];
}

/**
 * Mark a train as stuck and stop it if it isn't stopped right now.
 * @param consist %Train to mark as being stuck.
 */
static void MarkTrainAsStuck(Train *consist, bool waiting_restriction = false)
{
	/* A consist without any powered vehicle (an engine-less decoupled part, or
	 * free wagons) cannot move on its own and never owns a path reservation
	 * (the track follower refuses to follow with no compatible rail type), so
	 * it would be reported as stuck forever although it is just waiting for a
	 * couple. Never mark such a consist. */
	if (consist->compatible_railtypes.None()) {
		consist->flags.Reset(VehicleRailFlag::Stuck);
		return;
	}

	if (!consist->flags.Test(VehicleRailFlag::Stuck)) {
		/* It is the first time the problem occurred, set the "train stuck" flag. */
		consist->flags.Set(VehicleRailFlag::Stuck);
		consist->flags.Set(VehicleRailFlag::WaitingRestriction, waiting_restriction);

		consist->wait_counter = 0;

		/* Stop train */
		consist->cur_speed = 0;
		consist->subspeed = 0;
		consist->SetLastSpeed();

		SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
	} else if (waiting_restriction != consist->flags.Test(VehicleRailFlag::WaitingRestriction)) {
		consist->flags.Flip(VehicleRailFlag::WaitingRestriction);
		SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
	}
}

/**
 * Swap the two up/down flags in two ways:
 * - Swap values of \a swap_flag1 and \a swap_flag2, and
 * - If going up previously (#GroundVehicleFlag::GoingUp set), the #GroundVehicleFlag::GoingDown is set, and vice versa.
 * @param[in,out] swap_flag1 First train flag.
 * @param[in,out] swap_flag2 Second train flag.
 */
static void SwapTrainFlags(GroundVehicleFlags *swap_flag1, GroundVehicleFlags *swap_flag2)
{
	const GroundVehicleFlags flag1 = *swap_flag1;
	const GroundVehicleFlags flag2 = *swap_flag2;

	/* Reverse the rail-flags (if needed) */
	swap_flag2->Set(GroundVehicleFlag::GoingDown, flag1.Test(GroundVehicleFlag::GoingUp));
	swap_flag2->Set(GroundVehicleFlag::GoingUp, flag1.Test(GroundVehicleFlag::GoingDown));
	swap_flag1->Set(GroundVehicleFlag::GoingDown, flag2.Test(GroundVehicleFlag::GoingUp));
	swap_flag1->Set(GroundVehicleFlag::GoingUp, flag2.Test(GroundVehicleFlag::GoingDown));

	swap_flag1->Set(GroundVehicleFlag::Chunnel, flag2.Test(GroundVehicleFlag::Chunnel));
	swap_flag2->Set(GroundVehicleFlag::Chunnel, flag1.Test(GroundVehicleFlag::Chunnel));
}

/**
 * Updates some variables after swapping the vehicle.
 * @param v swapped vehicle
 * @param reverse Should we reverse the direction of the vehicle?
 */
static void UpdateStatusAfterSwap(Train *v, bool reverse = true)
{
	v->InvalidateImageCache();

	/* Maybe reverse the direction. */
	if (reverse) v->direction = ReverseDir(v->direction);

	v->UpdateIsDrawn();

	if (IsTrainOnBuriedRail(v)) {
		/* The logical tile is the entrance; the carriage is on the buried rail
		 * at its pixel position. Do not enter the surface object while swapping. */
		v->UpdatePosition();
		v->UpdateViewport(true, true);
		return;
	}

	/* Call the proper EnterTile function unless we are in a wormhole. */
	if (!(v->track & TRACK_BIT_WORMHOLE)) {
		VehicleEnterTile(v, v->tile, v->x_pos, v->y_pos);
	} else {
		/* VehicleEnterTile_TunnelBridge() may set TRACK_BIT_WORMHOLE when the vehicle
		 * is on the last bit of the bridge head (frame == TILE_SIZE - 1).
		 * If we were swapped with such a vehicle, we have set TRACK_BIT_WORMHOLE,
		 * when we shouldn't have. Check if this is the case. */
		TileIndex vt = TileVirtXY(v->x_pos, v->y_pos);
		if (IsTileType(vt, TileType::TunnelBridge)) {
			VehicleEnterTile(v, vt, v->x_pos, v->y_pos);
			if (!(v->track & TRACK_BIT_WORMHOLE) && IsBridgeTile(v->tile)) {
				/* We have just left the wormhole, possibly set the
				 * "goingdown" bit. UpdateInclination() can be used
				 * because we are at the border of the tile. */
				v->UpdatePosition();
				v->UpdateInclination(true, true);
				return;
			}
		}
	}

	v->UpdatePosition();
	if (v->track & TRACK_BIT_WORMHOLE) v->UpdateInclination(false, false, true);
	v->UpdateViewport(true, true);
}

/**
 * Swap vehicles \a l and \a r in consist \a v, and reverse their direction.
 * UpdateStatusAfterSwap calls should be made after all ReverseTrainSwapVeh calls have been completed.
 * @param v Consist to change.
 * @param l %Vehicle index in the consist of the first vehicle.
 * @param r %Vehicle index in the consist of the second vehicle.
 */
static void ReverseTrainSwapVeh(Train *v, int l, int r)
{
	Train *a, *b;

	/* locate vehicles to swap */
	for (a = v; l != 0; l--) a = a->Next();
	for (b = v; r != 0; r--) b = b->Next();

	if (a != b) {
		/* swap the hidden bits */
		{
			bool a_hidden = a->vehstatus.Test(VehState::Hidden);
			bool b_hidden = b->vehstatus.Test(VehState::Hidden);
			b->vehstatus.Set(VehState::Hidden, a_hidden);
			a->vehstatus.Set(VehState::Hidden, b_hidden);
		}

		std::swap(a->track, b->track);
		std::swap(a->direction, b->direction);
		std::swap(a->x_pos, b->x_pos);
		std::swap(a->y_pos, b->y_pos);
		std::swap(a->tile,  b->tile);
		std::swap(a->z_pos, b->z_pos);

		SwapTrainFlags(&a->gv_flags, &b->gv_flags);
	} else {
		/* Swap GroundVehicleFlag::GoingUp/GroundVehicleFlag::GoingDown.
		 * This is a little bit redundant way, a->gv_flags will
		 * be (re)set twice, but it reduces code duplication */
		SwapTrainFlags(&a->gv_flags, &a->gv_flags);
	}
}

/**
 * Swap vehicles in chain starting from \a v, and reverse their direction.
 * @param v First vehicle in chain to change.
 */
void ReverseTrainSwapVehicles(Train *v)
{
	int r = CountVehiclesInChain(v) - 1;  // number of vehicles - 1

	/* swap start<>end, start+1<>end-1, ... */
	int l = 0;
	do {
		ReverseTrainSwapVeh(v, l++, r--);
	} while (l <= r);

	for (Train *u = v; u != nullptr; u = u->Next()) {
		UpdateStatusAfterSwap(u);
	}

	/* The front vehicle changes when flipping; invalidate the tick caches or the new front will not be ticked. */
	InvalidateVehicleTickCaches();
}



/**
 * Reverse only the chain order of a train, without touching directions,
 * positions or the primary vehicle. Used when a consist must be attached to
 * a joint in reversed order to keep chain order matching spatial order.
 */
static void ReverseTrainChainOrder(Train *v)
{
	assert(v == v->First());
	std::vector<Train *> parts;
	for (Train *u = v; u != nullptr; u = u->Next()) parts.push_back(u);

	parts[0]->SetNext(nullptr);
	for (size_t i = 1; i < parts.size(); ++i) {
		parts[i]->SetNext(parts[i - 1]);
	}

	Train *new_first = parts.back();
	for (Train *u = new_first; u != nullptr; u = u->Next()) {
		u->SetFirst(new_first);
		u->SetLast(parts[0]);
	}
}

/** Keep the facing of locomotives and asymmetric parts during a coupling reversal. */
bool Train::PreserveFacingOnCoupleReverse() const
{
	if (this->IsEngine() || this->IsMultiheaded() || this->IsArticulatedPart() || !IsCustomVehicleSpriteNum(this->spritenum)) return true;

	/* Include an articulated wagon's base, whichever end of the chain its
	 * children occupy after reversal. All members must preserve their facing
	 * together. Inspect only neighbours so repeated reversals stay linear. */
	const Vehicle *main = this->GetUnitMain();
	return (this->Previous() != nullptr && this->Previous()->GetUnitMain() == main) ||
			(this->Next() != nullptr && this->Next()->GetUnitMain() == main);
}

/**
 * Reverse a train in place without moving any vehicle: every vehicle keeps its
 * world position, its direction is reversed and VehicleRailFlag::Flipped is
 * toggled for default sprites and multi-part units to preserve their visible
 * facing. Ordinary custom-sprite singletons keep their sprite variant. The chain
 * order is reversed so it still follows the new travelling direction. Multi-part units
 * therefore end up with their parts in reverse chain order (part-first /
 * rear-first); the unit-main pointer, not chain position, identifies the
 * base/front engine.
 * @param v First vehicle of the chain to reverse.
 */
static void ReverseTrainNoSwapVehicles(Train *v)
{
	assert(v == v->First());
	Train *primary = v->Primary();

	/* Reverse the chain order, but keep every vehicle at its world position.
	 * Multi-part units end up part-first / rear-first; their unit-main pointers
	 * preserve membership independently of the new travelling direction. */
	std::vector<Train *> order;
	for (Train *u = v; u != nullptr; u = u->Next()) {
		order.push_back(u);
		u->direction = ReverseDir(u->direction);
		if (u->PreserveFacingOnCoupleReverse()) u->flags.Flip(VehicleRailFlag::Flipped);
		SwapTrainFlags(&u->gv_flags, &u->gv_flags);
		u->InvalidateImageCache();
		u->UpdateIsDrawn();
		u->UpdatePosition();
		u->UpdateViewport(true, true);
	}
	std::reverse(order.begin(), order.end());

	Train *new_first = order.front();
	Train *new_last = order.back();
	for (size_t i = 0; i < order.size(); i++) {
		order[i]->SetNextRaw((i + 1 < order.size()) ? order[i + 1] : nullptr);
		order[i]->SetPreviousRaw((i > 0) ? order[i - 1] : nullptr);
	}

	for (Train *u = new_first; u != nullptr; u = u->Next()) {
		u->SetFirst(new_first);
		u->SetLast(new_last);
		u->vehicle_flags.Reset(VehicleFlag::DrivingBackwards);
	}

	/* The chain head can now be an articulated part or a rear dual-headed
	 * half. Normalise the subtype flags so ConsistChanged() sees a legal head.
	 * Keep the original primary: it carries orders, name, unit number, group,
	 * profits, timetable/dispatch state and all other consist identity. */
	BindTrainPrimary(new_first, primary);

	/* Direct pointer assignment bypasses SetNext()'s marker maintenance;
	 * recompute the pool's front/non-front markers for the new chain,
	 * otherwise tick-cache rebuilds pick wrong chain fronts. */
	ResetChainNonFrontMarkers(new_first);

	/* CCF_COUPLE (not CCF_ARRANGE): ARRANGE includes DepotDirection which
	 * would overwrite the per-vehicle directions we just reversed. */
	new_first->ConsistChanged(CCF_COUPLE);
	PassengerSeatInventory::InvalidateVehicle(primary->index);
	PassengerSeatInventory::InvalidateVehicle(new_first->Primary()->index);

	/* The front vehicle changes when flipping; invalidate the tick caches or the new front will not be ticked. */
	InvalidateVehicleTickCaches();
}

/**
 * Check if a level crossing tile has a train on it
 * @param tile tile to test
 * @return true if a train is on the crossing
 * @pre tile is a level crossing
 */
bool TrainOnCrossing(TileIndex tile)
{
	assert(IsLevelCrossingTile(tile));

	for (const Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (!IsTrainInUndergroundLayer(t)) return true;
	}
	return false;
}

/**
 * Checks if a train is approaching a rail-road crossing
 * @param v vehicle on tile
 * @param tile tile with crossing we are testing
 * @return true if v is approaching a crossing
 */
static bool TrainApproachingCrossingEnum(const Train *t, TileIndex tile)
{
	if (t->vehstatus.Test(VehState::Crashed)) return false;

	if (!t->IsMovingFront()) return false;

	return TrainApproachingCrossingTile(t) == tile;
}


/**
 * Finds a vehicle approaching rail-road crossing
 * @param tile tile to test
 * @return true if a vehicle is approaching the crossing
 * @pre tile is a rail-road crossing
 */
static bool TrainApproachingCrossing(TileIndex tile)
{
	dbg_assert_tile(IsLevelCrossingTile(tile), tile);

	DiagDirection dir = AxisToDiagDir(GetCrossingRailAxis(tile));
	TileIndex tile_from = tile + TileOffsByDiagDir(dir);

	if (HasVehicleOnTile<VehicleType::Train>(tile_from, [&](const Train *t) {
			if (IsTrainInUndergroundLayer(t)) return false;
			return TrainApproachingCrossingEnum(t, tile);
		})) return true;

	dir = ReverseDiagDir(dir);
	tile_from = tile + TileOffsByDiagDir(dir);

	return HasVehicleOnTile<VehicleType::Train>(tile_from, [&](const Train *t) {
		if (IsTrainInUndergroundLayer(t)) return false;
		return TrainApproachingCrossingEnum(t, tile);
	});
}

/** Check if the crossing should be closed
 *  @return train on crossing || train approaching crossing || reserved
 */
static inline bool CheckLevelCrossing(TileIndex tile)
{
	/* reserved || train on crossing || train approaching crossing */
	return HasCrossingReservation(tile) || TrainOnCrossing(tile) || TrainApproachingCrossing(tile);
}

/**
 * Sets correct crossing state
 * @param tile tile to update
 * @param sound should we play sound?
 * @param is_forced force set the crossing state to that of forced_state
 * @param forced_state the crossing state to set when using is_forced
 * @pre tile is a rail-road crossing
 */
static void UpdateLevelCrossingTile(TileIndex tile, bool sound, bool is_forced, bool forced_state)
{
	dbg_assert_tile(IsLevelCrossingTile(tile), tile);
	bool new_state;

	if (is_forced) {
		new_state = forced_state;
	} else {
		new_state = CheckLevelCrossing(tile);
	}

	if (new_state != IsCrossingBarred(tile)) {
		if (new_state && sound) {
			if (_settings_client.sound.ambient) SndPlayTileFx(SND_0E_LEVEL_CROSSING, tile);
		}
		SetCrossingBarred(tile, new_state);
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	}
}

/**
 * Cycles the adjacent crossings and sets their state
 * @param tile tile to update
 * @param sound should we play sound?
 * @param force_close force close the crossing
 */
void UpdateLevelCrossing(TileIndex tile, bool sound, bool force_close)
{
	bool forced_state = force_close;
	if (!IsLevelCrossingTile(tile)) return;

	const Axis axis = GetCrossingRoadAxis(tile);
	const DiagDirection dir = AxisToDiagDir(axis);
	const DiagDirection reverse_dir = ReverseDiagDir(dir);

	const bool adjacent_crossings = _settings_game.vehicle.adjacent_crossings;
	if (adjacent_crossings) {
		for (TileIndex t = tile; !forced_state && t < Map::Size() && IsLevelCrossingTile(t) && GetCrossingRoadAxis(t) == axis; t = TileAddByDiagDir(t, dir)) {
			forced_state |= CheckLevelCrossing(t);
		}
		for (TileIndex t = TileAddByDiagDir(tile, reverse_dir); !forced_state && t < Map::Size() && IsLevelCrossingTile(t) && GetCrossingRoadAxis(t) == axis; t = TileAddByDiagDir(t, reverse_dir)) {
			forced_state |= CheckLevelCrossing(t);
		}
	}

	UpdateLevelCrossingTile(tile, sound, adjacent_crossings || force_close, forced_state);
	for (TileIndex t = TileAddByDiagDir(tile, dir); t < Map::Size() && IsLevelCrossingTile(t) && GetCrossingRoadAxis(t) == axis; t = TileAddByDiagDir(t, dir)) {
		UpdateLevelCrossingTile(t, sound, adjacent_crossings, forced_state);
	}
	for (TileIndex t = TileAddByDiagDir(tile, reverse_dir); t < Map::Size() && IsLevelCrossingTile(t) && GetCrossingRoadAxis(t) == axis; t = TileAddByDiagDir(t, reverse_dir)) {
		UpdateLevelCrossingTile(t, sound, adjacent_crossings, forced_state);
	}
}

void MarkDirtyAdjacentLevelCrossingTilesOnAdd(TileIndex tile, Axis road_axis)
{
	if (!_settings_game.vehicle.adjacent_crossings) return;

	const DiagDirection dir1 = AxisToDiagDir(road_axis);
	const DiagDirection dir2 = ReverseDiagDir(dir1);
	for (DiagDirection dir : { dir1, dir2 }) {
		const TileIndex t = TileAddByDiagDir(tile, dir);
		if (t < Map::Size() && IsLevelCrossingTile(t) && GetCrossingRoadAxis(t) == road_axis) {
			MarkTileDirtyByTile(t, VMDF_NOT_MAP_MODE);
		}
	}
}

void UpdateAdjacentLevelCrossingTilesOnRemove(TileIndex tile, Axis road_axis)
{
	const DiagDirection dir1 = AxisToDiagDir(road_axis);
	const DiagDirection dir2 = ReverseDiagDir(dir1);
	for (DiagDirection dir : { dir1, dir2 }) {
		const TileIndexDiff diff = TileOffsByDiagDir(dir);
		bool occupied = false;
		for (TileIndex t = tile + diff; IsValidTile(t) && IsLevelCrossingTile(t) && GetCrossingRoadAxis(t) == road_axis; t += diff) {
			occupied |= CheckLevelCrossing(t);
		}
		if (occupied) {
			/* Mark the immediately adjacent tile dirty */
			const TileIndex t = tile + diff;
			if (IsValidTile(t) && IsLevelCrossingTile(t) && GetCrossingRoadAxis(t) == road_axis) {
				MarkTileDirtyByTile(t, VMDF_NOT_MAP_MODE);
			}
		} else {
			/* Unbar the crossing tiles in this direction as necessary */
			for (TileIndex t = tile + diff; IsValidTile(t) && IsLevelCrossingTile(t) && GetCrossingRoadAxis(t) == road_axis; t += diff) {
				if (IsCrossingBarred(t)) {
					/* The crossing tile is barred, unbar it and continue to check the next tile */
					SetCrossingBarred(t, false);
					MarkTileDirtyByTile(t, VMDF_NOT_MAP_MODE);
				} else {
					/* The crossing tile is already unbarred, mark the tile dirty and stop checking */
					MarkTileDirtyByTile(t, VMDF_NOT_MAP_MODE);
					break;
				}
			}
		}
	}
}

/**
 * Check if the level crossing is occupied by road vehicle(s).
 * @param t The tile to query.
 * @pre IsLevelCrossing(t)
 * @return True if the level crossing is marked as occupied.
 */
bool IsCrossingOccupiedByRoadVehicle(TileIndex t)
{
	if (!IsCrossingPossiblyOccupiedByRoadVehicle(t)) return false;
	const bool occupied = IsTrainCollidableRoadVehicleOnGround(t);
	SetCrossingOccupiedByRoadVehicle(t, occupied);
	return occupied;
}


/**
 * Bars crossing and plays ding-ding sound if not barred already
 * @param tile tile with crossing
 * @pre tile is a rail-road crossing
 */
static inline void MaybeBarCrossingWithSound(TileIndex tile)
{
	if (!IsCrossingBarred(tile)) {
		UpdateLevelCrossing(tile, true, true);
	}
}


/**
 * Advances wagons for train reversing, needed for variable length wagons.
 * This one is called before the train is reversed.
 * @param moving_front Moving front vehicle
 */
static void AdvanceWagonsBeforeSwap(Train *moving_front)
{
	Train *base = moving_front;
	Train *first = base; // first vehicle to move
	Train *last = moving_front->GetMovingBack(); // last vehicle to move
	uint length = CountVehiclesInChain(moving_front->First());

	while (length > 2) {
		last = last->GetMovingPrev();
		first = first->GetMovingNext();

		int differential = base->CalcNextVehicleOffset() - last->CalcNextVehicleOffset();

		/* do not update images now
		 * negative differential will be handled in AdvanceWagonsAfterSwap() */
		for (int i = 0; i < differential; i++) TrainController(first, last->GetMovingNext());

		base = first; // == base->GetMovingNext()
		length -= 2;
	}
}


/**
 * Advances wagons for train reversing, needed for variable length wagons.
 * This one is called after the train is reversed.
 * @param moving_front Moving front vehicle
 */
static void AdvanceWagonsAfterSwap(Train *moving_front)
{
	/* first of all, fix the situation when the train was entering a depot */
	Train *dep = moving_front; // last vehicle in front of just left depot
	while (dep->GetMovingNext() != nullptr && (dep->track == TRACK_BIT_DEPOT || dep->GetMovingNext()->track != TRACK_BIT_DEPOT)) {
		dep = dep->GetMovingNext(); // find first vehicle outside of a depot, with next vehicle inside a depot
	}

	Train *leave = dep->GetMovingNext(); // first vehicle in a depot we are leaving now

	if (leave != nullptr) {
		/* 'pull' next wagon out of the depot, so we won't miss it (it could stay in depot forever) */
		int d = TicksToLeaveDepot(dep);

		if (d <= 0) {
			leave->vehstatus.Reset(VehState::Hidden); // move it out of the depot
			leave->track = TrackToTrackBits(GetRailDepotTrack(leave->tile));
			for (int i = 0; i >= d; i--) TrainController(leave, nullptr); // maybe move it, and maybe let another wagon leave
		}
	} else {
		dep = nullptr; // no vehicle in a depot, so no vehicle leaving a depot
	}

	Train *base = moving_front;
	Train *first = base; // first vehicle to move
	Train *last = moving_front->GetMovingBack(); // last vehicle to move
	uint length = CountVehiclesInChain(moving_front->First());

	/* We have to make sure all wagons that leave a depot because of train reversing are moved correctly
	 * they have already correct spacing, so we have to make sure they are moved how they should */
	bool nomove = (dep == nullptr); // If there is no vehicle leaving a depot, limit the number of wagons moved immediately.

	while (length > 2) {
		/* we reached vehicle (originally) in front of a depot, stop now
		 * (we would move wagons that are already moved with new wagon length). */
		if (base == dep) break;

		/* the last wagon was that one leaving a depot, so do not move it anymore */
		if (last == dep) nomove = true;

		last = last->GetMovingPrev();
		first = first->GetMovingNext();

		int differential = last->CalcNextVehicleOffset() - base->CalcNextVehicleOffset();

		/* do not update images now */
		for (int i = 0; i < differential; i++) TrainController(first, (nomove ? last->GetMovingNext() : nullptr));

		base = first; // == base->GetMovingNext()
		length -= 2;
	}
}

static bool IsWholeTrainInsideDepot(const Train *v)
{
	for (const Train *u = v; u != nullptr; u = u->Next()) {
		if (u->track != TRACK_BIT_DEPOT || u->tile != v->tile) return false;
	}
	return true;
}
static void ReverseTrainForCouple(Train *v, bool joint_at_tail);

/**
 * Re-check the signal segment state and rebuild the path reservation after a
 * consist-changing operation (turnaround, couple, decouple). Such an operation
 * can invalidate or release the previous reservation, so the consist re-does
 * the same reservation a turnaround performs: only reserve when the current
 * signal segment holds a reserved path (or path reservation is globally
 * forced), restore the platform reservation under the consist, and mark the
 * consist stuck when no way out is found.
 * @param consist primary vehicle of the consist to re-check.
 */
static void RecheckSignalsAndTryReserve(Train *consist)
{
	/* A split can already have requested a station turnaround. Keep its
	 * existing body/braking reservation intact, but do not acquire a new path
	 * in the old direction. The completed turnaround re-enters here after
	 * clearing Reversing and reserves from the new moving front. */
	if (consist->flags.Any({VehicleRailFlag::Reversing, VehicleRailFlag::SameDirDecouplePending}) || IsHoldingForCouple(consist)) return;

	/* A reverse waypoint may already have advanced to the next order. Until
	 * the checkpoint claims a partner, update the signals for the reversed
	 * consist without booking that order's departure path. */
	const bool waiting_at_checkpoint = IsWaitingAtCoupleCheckpoint(consist);
	Train *moving_front = consist->GetMovingFront();
	if (IsTrainOnBuriedRail(moving_front)) {
		if (!waiting_at_checkpoint) TryPathReserve(consist, false, true);
		return;
	}

	/* VehicleExitDir does not always produce the desired dir for depots and
	 * tunnels/bridges that is needed for UpdateSignalsOnSegment. */
	DiagDirection dir = VehicleExitDir(moving_front->GetMovingDirection(), moving_front->track);
	if (IsRailDepotTile(moving_front->tile) || (IsTileType(moving_front->tile, TileType::TunnelBridge) && (moving_front->track & TRACK_BIT_WORMHOLE || dir == GetTunnelBridgeDirection(moving_front->tile)))) dir = DiagDirection::Invalid;

	if (UpdateSignalsOnSegment(moving_front->tile, dir, consist->owner) == SigSegState::Path || _settings_game.pf.reserve_paths) {
		if (waiting_at_checkpoint) return;
		/* If we are currently on a tile with conventional signals, we can't treat the
		 * current tile as a safe tile or we would enter a PBS block without a reservation. */
		bool first_tile_okay = !HasBlockSignalOnTrackdir(moving_front->tile, moving_front->GetVehicleTrackdir());

		/* If we are on a depot tile facing outwards, do not treat the current tile as safe. */
		if (IsRailDepotTile(moving_front->tile) && TrackdirToExitdir(moving_front->GetVehicleTrackdir()) == GetRailDepotDirection(moving_front->tile)) first_tile_okay = false;

		/* If we are on a signalled tunnel/bridge end-tile in the exit direction, do not treat the current tile as safe. */
		if (IsTunnelBridgeWithSignalSimulation(moving_front->tile) && !(moving_front->track & TRACK_BIT_WORMHOLE) && TrackdirExitsTunnelBridge(moving_front->tile, moving_front->GetVehicleTrackdir())) first_tile_okay = false;

		if (IsRailStationTile(moving_front->tile)) SetRailStationPlatformReservation(moving_front->tile, moving_front->GetVehicleTrackdir(), true);
		if (TryPathReserve(consist, false, first_tile_okay)) {
			/* Do a look-ahead now in case our current tile was already a safe tile. */
			CheckNextTrainTile(moving_front);
		} else if (consist->current_order.GetType() != OT_LOADING) {
			/* Do not wait for a way out when we're still loading */
			MarkTrainAsStuck(consist);
		}
	} else if (consist->flags.Test(VehicleRailFlag::Stuck)) {
		/* A train not inside a PBS block can't be stuck. */
		consist->flags.Reset(VehicleRailFlag::Stuck);
		consist->wait_counter = 0;
	}
}

/** A stopped approach can still own the red entrance ahead of it. On reversal
 * release just that endpoint, never the block or exit used by a train inside. */
static void ReleaseReversedSignalApproach(const Train *consist)
{
	const Train *front = consist->GetMovingFront();
	const auto *ahead = consist->lookahead.get();
	if (ahead == nullptr || consist->cur_speed != 0 || !IsPlainRailTile(front->tile) || IsTrainOnBuriedRail(front) ||
			consist->flags.Test(VehicleRailFlag::SameDirDecouplePending)) return;
	const TileIndex entrance = ahead->reservation_end_tile;
	if (!IsValidTile(entrance) || !IsTunnelBridgeSignalSimulationEntranceTile(entrance) ||
			!IsTunnelBridgeSignalSimulationEntranceOnly(entrance) || GetTunnelBridgeEntranceSignalState(entrance) != SignalState::Red) return;
	const Trackdir td = GetTunnelBridgeEntranceTrackdir(entrance);
	if (ahead->reservation_end_trackdir != td || front->GetVehicleTrackdir() != td ||
			TileAddByDiagDir(front->tile, TrackdirToExitdir(td)) != entrance) return;
	const Track track = TrackdirToTrack(td);
	if (!HasReservedTracks(front->tile, TrackToTrackBits(track)) ||
			GetAcrossTunnelBridgeReservationTrackBits(entrance) != TrackToTrackBits(track) ||
			GetTrainForReservation(entrance, track) != consist) return;

	/* A part inside the span may be indexed at the entrance. Its physical
	 * position must be beyond the ramp, in the direction of this entrance. */
	for (const Train *part : VehiclesOnTile<VehicleType::Train>(entrance)) {
		if (part->track != TRACK_BIT_WORMHOLE || part->vehstatus.Test(VehState::Crashed) ||
				part->GetMovingDirection() != DiagDirToDir(GetTunnelBridgeDirection(entrance)) ||
				TileVirtXY(part->x_pos, part->y_pos) == entrance) return;
	}
	UnreserveBridgeTunnelTile(entrance);
	if (_settings_client.gui.show_track_reservation) MarkBridgeOrTunnelDirtyOnReservationChange(entrance, VMDF_NOT_MAP_MODE);
}

/**
 * Turn a train around.
 * @param consist %Train to turn around.
 * @param during_split Reverse the detached part in place. Its departure
 *                     reservation is decided after assigning the two schedules.
 */
static void ReverseTrainDirection(Train *consist, bool during_split)
{
	Train *first = consist->First();
	Train *moving_front = consist->GetMovingFront();
	if (IsTrainOnBuriedRail(moving_front) && !GetExtraplanarReservations().Claims().contains(consist->index)) {
		if (SampleBuriedWait(consist)) {
			DebugBuriedTrain(consist, 1, "buried-reverse: has no claim at ({},{},{}) td={}",
					moving_front->x_pos, moving_front->y_pos, moving_front->z_pos, static_cast<int>(moving_front->GetVehicleTrackdir()));
		}
		return;
	}
	if (IsRailDepotTile(moving_front->tile) || moving_front->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
		if (IsWholeTrainInsideDepot(first)) return;
		InvalidateVehicleDepotWindow(moving_front);
	}

	if (_local_company == consist->owner && (consist->current_order.IsType(OT_LOADING_ADVANCE) || moving_front->flags.Test(VehicleRailFlag::BeyondPlatformEnd))) {
		EncodedString msg = GetEncodedString(STR_VEHICLE_LOAD_THROUGH_ABORTED_INSUFFICIENT_TRACK, consist->index, consist->current_order.GetDestination().ToStationID());
		AddNewsItem(std::move(msg), NewsType::Advice, NewsStyle::Small, {NewsFlag::InColour, NewsFlag::VehicleParam0},
				consist->index, consist->current_order.GetDestination().ToStationID());
	}

	Train *moving_back = consist->GetMovingBack();

	if (consist->current_order.IsType(OT_LOADING_ADVANCE)) {
		consist->LeaveStation();

		/* Only advance to next order if we are loading at the current one */
		const Order *order = consist->GetOrder(consist->cur_implicit_order_index);
		if (order != nullptr && order->IsType(OT_GOTO_STATION) && order->GetDestination() == consist->last_station_visited) {
			consist->IncrementImplicitOrderIndex();
		}
	} else if (consist->current_order.IsAnyLoadingType()) {
		/* Not a station || different station --> leave the station */
		if (!IsTileType(moving_back->tile, TileType::Station) || !IsTileType(moving_front->tile, TileType::Station) ||
				GetStationIndex(moving_back->tile) != GetStationIndex(moving_front->tile) ||
				moving_front->flags.Test(VehicleRailFlag::BeyondPlatformEnd)) {
			consist->LeaveStation();
		}
	}

	for (Train *u = first; u != nullptr; u = u->Next()) {
		u->flags.Reset({VehicleRailFlag::BeyondPlatformEnd, VehicleRailFlag::NotYetInPlatform});
	}


	/* A layered portal is an object, not a surface railway tile. Keep the
	 * physical footprint occupied and reverse travel along its actual rails. */
	const auto buried = GetExtraplanarReservations().Claims().find(consist->index);
	if (buried != GetExtraplanarReservations().Claims().end()) {
		bool any_inside = false;
		bool all_inside = true;
		for (Train *u = first; u != nullptr; u = u->Next()) {
			const bool inside = IsTrainOnBuriedRail(u);
			any_inside |= inside;
			all_inside &= inside;
		}
		if (any_inside) {
			if (!all_inside) {
				if (SampleBuriedWait(consist)) {
					DebugBuriedTrain(consist, 1, "buried-reverse: still spans a portal; front=({},{},{}) rear=({},{},{})",
							moving_front->x_pos, moving_front->y_pos, moving_front->z_pos, moving_back->x_pos, moving_back->y_pos, moving_back->z_pos);
				}
				/* A train that was asked to turn while it was still moving can come to a stand astride the portal. It would stay there for good: go on instead. */
				consist->flags.Reset(VehicleRailFlag::Reversing);
				return;
			}
			/* A physical swap must not move a wagon off a curve or a grade. */
			const bool flip = !during_split && !consist->IsDrivingBackwards() && !moving_back->CanLeadTrain() &&
					_settings_game.difficulty.train_flip_reverse_allowed != TrainFlipReversingAllowed::None && CanRestoreBuriedCab(consist);
				const auto reverse_claim = GetExtraplanarReservations().Claims().find(consist->index);
				if ((consist->lookahead && consist->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach)) ||
						(reverse_claim != GetExtraplanarReservations().Claims().end() && reverse_claim->second.joined_exit != INVALID_TILE)) {
					FreeTrainTrackReservation(consist);
				}
				if (flip) AdvanceWagonsBeforeSwap(moving_front);
			const auto piece = GetTrainBuriedPosition(moving_front);
			if (!piece.has_value() || !GetExtraplanarReservations().ReverseOccupied(consist->index, piece->tile, moving_front->z_pos, piece->direction)) {
				if (SampleBuriedWait(consist)) {
					DebugBuriedTrain(consist, 1, "buried-reverse: footprint rejected at ({},{},{}) td={} distance={} piece_found={}",
							moving_front->x_pos, moving_front->y_pos, moving_front->z_pos,
							static_cast<int>(moving_front->GetVehicleTrackdir()), consist->reverse_distance, piece.has_value());
				}
				return;
			}
			consist->flags.Reset({VehicleRailFlag::Reversing, VehicleRailFlag::Stuck, VehicleRailFlag::WaitingRestriction});
			consist->reverse_distance = 0;
			consist->wait_counter = 0;
			if (flip) {
				ReverseTrainSwapVehicles(first);
				AdvanceWagonsAfterSwap(moving_front);
			} else {
				for (Train *u = first; u != nullptr; u = u->Next()) {
					u->vehicle_flags.Flip(VehicleFlag::DrivingBackwards);
					if (u->gv_flags.Any({GroundVehicleFlag::GoingUp, GroundVehicleFlag::GoingDown})) u->gv_flags.Flip({GroundVehicleFlag::GoingUp, GroundVehicleFlag::GoingDown});
					u->InvalidateImageCache();
					u->UpdateViewport(true, true);
				}
			}
			consist->flags.Flip(VehicleRailFlag::Reversed);
			consist->lookahead.reset();
			consist->cur_speed = consist->subspeed = 0;
			first->ConsistChanged(CCF_TRACK);
			const Train *new_front = consist->GetMovingFront();
			DebugBuriedTrain(consist, 1, "buried-reverse: reversed; new front={} at ({},{},{}) td={} order={} flip={}",
					new_front->index, new_front->x_pos, new_front->y_pos, new_front->z_pos,
					static_cast<int>(new_front->GetVehicleTrackdir()), static_cast<int>(consist->current_order.GetType()), flip);
			return;
		}
		/* Keep joined exits until the forward release walk has traversed
		 * every crossing. Dropping the route here strands the intervening
		 * surface reservations when reversing before the first portal. */
		if (buried->second.joined_exit == INVALID_TILE) {
			GetExtraplanarReservations().ReleaseThrough(consist->index, buried->second.route.size());
		}
	}

	consist->reverse_distance = 0;

	bool no_near_end_unreserve = false;
	bool no_far_end_unreserve = false;
	{
		/* Temporarily clear and restore reservations to bidi tunnel/bridge entrances when reversing train inside,
		 * to avoid outgoing and incoming reservations becoming merged */
		auto find_train_reservations = [consist](TileIndex tile, bool &found_reservation) {
			TrackBits reserved = GetAcrossTunnelBridgeReservationTrackBits(tile);
			Track track;
			while ((track = RemoveFirstTrack(&reserved)) != INVALID_TRACK) {
				Train *res_train = GetTrainForReservation(tile, track);
				if (res_train != nullptr && res_train != consist) {
					found_reservation = true;
				}
			}
		};
		if (IsTunnelBridgeWithSignalSimulation(moving_front->tile) && IsTunnelBridgeSignalSimulationBidirectional(moving_front->tile)) {
			find_train_reservations(moving_front->tile, no_near_end_unreserve);
			find_train_reservations(GetOtherTunnelBridgeEnd(moving_front->tile), no_far_end_unreserve);
		}
	}

	/* Clear path reservation in front if train is not stuck. */
	if (during_split) {
		/* A decoupled part is flipped to face away from its partner, so the
		 * reservation ahead of it still belongs to the partner part and must
		 * not be released: with no signal in front of the station the walk
		 * would follow the platform past the partner and eat that reservation.
		 * Drop only our own lookahead and let both parts re-reserve in their
		 * new directions. */
		consist->lookahead.reset();
	} else if (!consist->flags.Test(VehicleRailFlag::Stuck) && !no_near_end_unreserve && !no_far_end_unreserve) {
		FreeTrainTrackReservation(consist);
	} else {
		/* A stopped train can still own the approach to a blocked portal.
		 * Prove its surface reservation before abandoning the old direction. */
		if (consist->flags.Test(VehicleRailFlag::Stuck) && !no_near_end_unreserve && !no_far_end_unreserve &&
				!GetExtraplanarReservations().Claims().contains(consist->index)) {
			/* Native simulated entrances can be reserved even on maps without extraplanar rail. */
			ReleaseReversedSignalApproach(consist);
			if (HasAnyExtraplanarPortals()) {
				const auto end = FollowTrainReservation(consist, nullptr, {FollowTrainReservationFlag::IgnoreLookahead, FollowTrainReservationFlag::OkayUnused});
				uint length = 0;
				if (IsValidTile(end.tile) && IsValidTrackdir(end.trackdir) && GetUndergroundApproach(end.tile, end.trackdir) != INVALID_TILE &&
						GetReservedUndergroundExit(end.tile, end.trackdir, nullptr, length) == INVALID_TILE &&
						HasReservedTracks(end.tile, TrackToTrackBits(TrackdirToTrack(end.trackdir))) &&
						GetTrainForReservation(end.tile, TrackdirToTrack(end.trackdir)) == consist) {
					TryReleaseTrainReservationForHold(consist);
				}
			}
		}
		consist->lookahead.reset();
	}

	/* FreeTrainTrackReservation may itself have retired the claim.
	 * A train touching underground rail has already returned above. */
	if (const auto remaining = GetExtraplanarReservations().Claims().find(consist->index);
			remaining != GetExtraplanarReservations().Claims().end()) {
		GetExtraplanarReservations().ReleaseThrough(consist->index, remaining->second.route.size());
	}

	if ((moving_front->track & TRACK_BIT_WORMHOLE) && IsTunnelBridgeWithSignalSimulation(moving_front->tile)) {
		/* Clear exit tile reservation if train was on approach to exit and had reserved it */
		Axis axis = DiagDirToAxis(GetTunnelBridgeDirection(moving_front->tile));
		DiagDirection axial_dir = DirToDiagDirAlongAxis(moving_front->GetMovingDirection(), axis);
		TileIndex next_tile = TileVirtXY(moving_front->x_pos, moving_front->y_pos) + TileOffsByDiagDir(axial_dir);
		if ((!no_near_end_unreserve && next_tile == moving_front->tile) || (!no_far_end_unreserve && next_tile == GetOtherTunnelBridgeEnd(moving_front->tile))) {
			Trackdir exit_td = GetTunnelBridgeExitTrackdir(next_tile);
			CFollowTrackRail ft(GetTileOwner(next_tile), consist->GetIndirectCompatibleRailTypes());
			if (ft.Follow(next_tile, exit_td)) {
				TrackdirBits reserved = ft.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(ft.new_tile));
				if (reserved == TRACKDIR_BIT_NONE) {
					UnreserveBridgeTunnelTile(next_tile);
					MarkTileDirtyByTile(next_tile, VMDF_NOT_MAP_MODE);
				}
			} else {
				UnreserveBridgeTunnelTile(next_tile);
				MarkTileDirtyByTile(next_tile, VMDF_NOT_MAP_MODE);
			}
		}
	}

	/* Check if we were approaching a rail/road-crossing */
	TileIndex crossing = TrainApproachingCrossingTile(moving_front);

	/* Check if we should back up or flip the train. */
	if (consist->vehicle_flags.Test(VehicleFlag::DrivingBackwards) || _settings_game.difficulty.train_flip_reverse_allowed == TrainFlipReversingAllowed::None || consist->Last()->CanLeadTrain()) {
		/* The train will back up. */
		for (Train *u = first; u != nullptr; u = u->Next()) {
			u->vehicle_flags.Flip(VehicleFlag::DrivingBackwards);

			/* Invert going up/down */
			if (u->gv_flags.Any({GroundVehicleFlag::GoingUp, GroundVehicleFlag::GoingDown})) {
				u->gv_flags.Flip({GroundVehicleFlag::GoingUp, GroundVehicleFlag::GoingDown});
			}
			UpdateStatusAfterSwap(u, false);
		}
		/* We may have entered a depot and stopped driving backwards. */
		std::swap(moving_front, moving_back);
	} else if (during_split) {
		/* The train will flip in place without swapping vehicle positions. The
		 * chain tail is kept in place while the front is re-spaced. */
		ReverseTrainForCouple(first, true);
		/* The flip reversed the chain order, so the chain head moved to the
		 * former tail; re-anchor before updating the consist from the head. */
		first = first->First();
	} else {
		/* The train will flip. */
		AdvanceWagonsBeforeSwap(moving_front);

		/* swap start<>end, start+1<>end-1, ... */
		ReverseTrainSwapVehicles(first);

		AdvanceWagonsAfterSwap(moving_front);
	}

	ClrBit(first->vcache.cached_veh_flags, VCF_GV_ZERO_SLOPE_RESIST);

	if (IsRailDepotTile(moving_front->tile)) {
		InvalidateWindowData(WindowClass::VehicleDepot, moving_front->tile.base());
	}

	consist->flags.Flip(VehicleRailFlag::Reversed);
	consist->flags.Reset(VehicleRailFlag::Reversing);

	/* recalculate cached data */
	first->ConsistChanged(CCF_TRACK);

	/* update all images */
	for (Train *u = first; u != nullptr; u = u->Next()) u->UpdateViewport(false, false);

	/* update crossing we were approaching */
	if (crossing != INVALID_TILE) UpdateLevelCrossing(crossing);

	/* maybe we are approaching crossing now, after reversal */
	crossing = TrainApproachingCrossingTile(moving_front);
	if (crossing != INVALID_TILE) MaybeBarCrossingWithSound(crossing);

	if (consist->flags.Test(VehicleRailFlag::PendingSpeedRestriction)) {
		for (auto it = _pending_speed_restriction_change_map.lower_bound(consist->index); it != _pending_speed_restriction_change_map.end() && it->first == consist->index;) {
			it->second.distance = (consist->gcache.cached_total_length + (HasBit(it->second.flags, PSRCF_DIAGONAL) ? 8 : 4)) - it->second.distance;
			if (it->second.distance == 0) {
				consist->speed_restriction = it->second.prev_speed;
				it = _pending_speed_restriction_change_map.erase(it);
			} else {
				std::swap(it->second.prev_speed, it->second.new_speed);
				++it;
			}
		}
	}

	/* If we are inside a depot after reversing, don't bother with path reserving. */
	if (moving_front->track == TRACK_BIT_DEPOT) {
		/* Can't be stuck here as inside a depot is always a safe tile. */
		if (consist->flags.Test(VehicleRailFlag::Stuck)) SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
		consist->flags.Reset(VehicleRailFlag::Stuck);
		return;
	}

	auto update_check_tunnel_bridge_signal_counters = [](Train *t) {
		if (!(t->track & TRACK_BIT_WORMHOLE)) {
			/* Not in wormhole, clear counters */
			t->tunnel_bridge_tile_ctr = 0;
			t->tunnel_bridge_signal_num = 0;
			return;
		}

		DiagDirection tb_dir = GetTunnelBridgeDirection(t->tile);
		if (DirToDiagDirAlongAxis(t->GetMovingDirection(), DiagDirToAxis(tb_dir)) == tb_dir) {
			/* Now going in correct direction, fix counters */
			const uint simulated_wormhole_signals = GetTunnelBridgeSignalSimulationSpacing(t->tile);
			const uint delta = DistanceManhattan(t->tile, TileVirtXY(t->x_pos, t->y_pos));
			t->tunnel_bridge_tile_ctr = static_cast<uint8_t>((simulated_wormhole_signals - 1) - (delta % simulated_wormhole_signals));
			t->tunnel_bridge_signal_num = delta / simulated_wormhole_signals;
		} else {
			/* Now going in wrong direction, all bets are off.
			 * Prevent setting the wrong signals by making tunnel_bridge_tile_ctr TBS_INVALID_DISTANCE.
			 * This is a large value so that the train will reverse again if there is another vehicle coming the other way.
			 */
			t->tunnel_bridge_tile_ctr = Train::TBS_INVALID_DISTANCE;
			t->tunnel_bridge_signal_num = 0;
		}
	};

	if (IsTunnelBridgeWithSignalSimulation(moving_back->tile) && IsTunnelBridgeSignalSimulationEntrance(moving_back->tile)) {
		update_check_tunnel_bridge_signal_counters(moving_back);
	}

	/* We are inside tunnel/bridge with signals, reversing will close the entrance. */
	if (IsTunnelBridgeWithSignalSimulation(moving_front->tile) && IsTunnelBridgeSignalSimulationEntrance(moving_front->tile)) {
		/* Flip signal on tunnel entrance tile red. */
		SetTunnelBridgeEntranceSignalState(moving_front->tile, SignalState::Red);
		if (_extra_aspects > 0) {
			PropagateAspectChange(moving_front->tile, GetTunnelBridgeEntranceTrackdir(moving_front->tile), 0);
		}
		MarkTileDirtyByTile(moving_front->tile, VMDF_NOT_MAP_MODE);
		update_check_tunnel_bridge_signal_counters(moving_front);
		if ((moving_front->track & TRACK_BIT_WORMHOLE) || TrackdirEntersTunnelBridge(moving_front->tile, moving_front->GetVehicleTrackdir())) {
			consist->flags.Reset(VehicleRailFlag::Stuck);
			return;
		}
	}

	/* During a split the new front may still carry its previous order.
	 * TrainEnterStation will handle the reservation once SplitOrders has run. */
	if (!during_split) RecheckSignalsAndTryReserve(consist);
}

/**
 * Reverse train.
 * @param flags type of operation
 * @param veh_id train to reverse
 * @param reverse_single_veh if true, reverse a unit in a train (needs to be in a depot)
 * @return the cost of this operation or an error
 */
CommandCost CmdReverseTrainDirection(DoCommandFlags flags, VehicleID veh_id, bool reverse_single_veh)
{
	Train *v = Train::GetIfValid(veh_id);
	if (v == nullptr) return CMD_ERROR;
	if (v->IsInExternalTrip()) return CommandCost(STR_EXTERNAL_TRIP_LOCKED);

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	/* The front has just decoupled, reversing could crash into the decoupled part. */
	if (v->flags.Test(VehicleRailFlag::JustDecoupled) && !reverse_single_veh) return CMD_ERROR;

	if (reverse_single_veh) {
		/* turn a single unit around */

		if (v->IsMultiheaded() || EngInfo(v->engine_type)->callback_mask.Test(VehicleCallbackMask::ArticEngine)) {
			return CommandCost(STR_ERROR_CAN_T_REVERSE_DIRECTION_RAIL_VEHICLE_MULTIPLE_UNITS);
		}

		Train *front = v->First();
		/* make sure the vehicle is stopped in the depot */
		if (!front->IsStoppedInDepot() && !front->IsVirtual()) {
			return CommandCost(STR_ERROR_TRAINS_CAN_ONLY_BE_ALTERED_INSIDE_A_DEPOT);
		}

		if (flags.Test(DoCommandFlag::Execute)) {
			v->flags.Flip(VehicleRailFlag::Flipped);

			front->ConsistChanged(CCF_ARRANGE);
			SetWindowDirty(WindowClass::VehicleDepot, VehicleDepotWindowNumber(front));
			SetWindowDirty(WindowClass::VehicleDetails, front->index);
			SetWindowDirty(WindowClass::VehicleView, front->index);
			DirtyVehicleListWindowForVehicle(front);
		}
	} else {
		/* turn the whole train around */
		if (!v->IsPrimaryVehicle()) return CMD_ERROR;
		if (GetExtraplanarReservations().Claims().contains(v->index)) {
			const bool front_inside = IsTrainInsideRailTunnel(v->GetMovingFront());
			const bool rear_inside = IsTrainInsideRailTunnel(v->GetMovingBack());
			if (front_inside != rear_inside) return CommandCost(STR_UNDERGROUND_REVERSE_STRADDLING_PORTAL);
			/* One that is on its way into a depot or out of it goes on, too. */
			const bool front_sheltered = v->GetMovingFront()->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot);
			const bool rear_sheltered = v->GetMovingBack()->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot);
			if (front_sheltered != rear_sheltered) return CommandCost(STR_UNDERGROUND_REVERSE_STRADDLING_PORTAL);
		}
		if (v->vehstatus.Test(VehState::Crashed) || v->flags.Test(VehicleRailFlag::BreakdownStopped)) return CMD_ERROR;

		if (flags.Test(DoCommandFlag::Execute)) {
			/* Properly leave the station if we are loading and won't be loading anymore */
			if (v->current_order.IsAnyLoadingType()) {
				const Train *moving_front = v->GetMovingFront();
				const Train *moving_back = v->GetMovingBack();

				/* not a station || different station --> leave the station */
				if (!IsTileType(moving_back->tile, TileType::Station) || !IsTileType(moving_front->tile, TileType::Station) ||
						GetStationIndex(moving_back->tile) != GetStationIndex(moving_front->tile) ||
						moving_front->flags.Test(VehicleRailFlag::BeyondPlatformEnd) ||
						v->current_order.IsType(OT_LOADING_ADVANCE)) {
					v->LeaveStation();
				}
			}

			/* We cancel any 'skip signal at dangers' here */
			v->force_proceed = TFP_NONE;
			InvalidateWindowData(WindowClass::VehicleView, v->index);

			if (_settings_game.vehicle.train_acceleration_model != AccelerationModel::Original && v->cur_speed != 0) {
				v->flags.Flip(VehicleRailFlag::Reversing);
			} else {
				v->cur_speed = 0;
				v->SetLastSpeed();
				HideFillingPercent(&v->fill_percent_te_id);
				ReverseTrainDirection(v);
			}

			/* Unbunching data is no longer valid. */
			v->ResetDepotUnbunching();
		}
	}
	return CommandCost();
}

/**
 * Determine to what force_proceed should be changed.
 * If we are forced to proceed, cancel that order.
 * If we are marked stuck we would want to force the train to
 * proceed to the next signal unless we are stuck just before
 * the next signal. In the other cases we would like to pass
 * the signal at danger and run till the next signal we encounter.
 * @param t The train to determine the new value of force_proceed for.
 * @return The next state of force_proceed.
 */
static TrainForceProceeding DetermineNextTrainForceProceeding(const Train *t)
{
	if (t->vehstatus.Test(VehState::Crashed) || t->force_proceed == TFP_SIGNAL) return TFP_NONE;
	if (!t->flags.Test(VehicleRailFlag::Stuck)) return t->IsChainInDepot() ? TFP_STUCK : TFP_SIGNAL;

	const Train *moving_front = t->GetMovingFront();
	TileIndex next_tile = TileAddByDiagDir(moving_front->tile, TrackdirToExitdir(moving_front->GetVehicleTrackdir()));
	if (next_tile == INVALID_TILE || !HasSignals(next_tile)) return TFP_STUCK;
	TrackBits new_tracks = DiagdirReachesTracks(TrackdirToExitdir(moving_front->GetVehicleTrackdir())) & GetSignallableTrackBits(next_tile);
	return new_tracks != TRACK_BIT_NONE && HasSignalOnTrack(next_tile, FindFirstTrack(new_tracks)) ? TFP_SIGNAL : TFP_STUCK;
}

/**
 * Force a train through a red signal
 * @param flags type of operation
 * @param veh_id train to ignore the red signal
 * @return the cost of this operation or an error
 */
CommandCost CmdForceTrainProceed(DoCommandFlags flags, VehicleID veh_id)
{
	Train *t = Train::GetIfValid(veh_id);
	if (t == nullptr) return CMD_ERROR;

	if (!t->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckVehicleControlAllowed(t);
	if (ret.Failed()) return ret;


	if (flags.Test(DoCommandFlag::Execute)) {
		t->force_proceed = DetermineNextTrainForceProceeding(t);
		InvalidateWindowData(WindowClass::VehicleView, t->index);

		/* Unbunching data is no longer valid. */
		t->ResetDepotUnbunching();
	}

	return CommandCost();
}

/**
 * Try to find a depot nearby.
 * @param v %Train that wants a depot.
 * @param max_distance Maximal search distance.
 * @return Information where the closest train depot is located.
 * @pre The given vehicle must not be crashed!
 */
static FindDepotData FindClosestTrainDepot(const Train *v, int max_distance)
{
	assert(!v->vehstatus.Test(VehState::Crashed));

	if (v->lookahead != nullptr && !ValidateLookAhead(v)) return FindDepotData();

	FindDepotData best;
	const Train *front = v->GetMovingFront();
	if (IsTrainOnBuriedRail(front)) return FindClosestDepotFromBuried(v, max_distance);
	best = YapfTrainFindNearestDepot(v, max_distance);
	return best;
}

static DepotID GetFoundTrainDepotID(const FindDepotData &result)
{
	return result.buried_depot != DepotID::Invalid() ? result.buried_depot : GetDepotIndex(result.tile);
}

ClosestDepot Train::FindClosestDepot() const
{
	FindDepotData tfdd = FindClosestTrainDepot(this, 0);
	if (tfdd.best_length == UINT_MAX) return ClosestDepot();
	return ClosestDepot(tfdd.tile, GetFoundTrainDepotID(tfdd), tfdd.reverse);
}

void Train::PlayLeaveStationSound(bool force) const
{
	static const SoundFx sfx[] = {
		SND_04_DEPARTURE_STEAM,
		SND_0A_DEPARTURE_TRAIN,
		SND_0A_DEPARTURE_TRAIN,
		SND_47_DEPARTURE_MONORAIL,
		SND_41_DEPARTURE_MAGLEV
	};

	if (PlayVehicleSound(this, VehicleSoundEvent::Start, force)) return;

	SndPlayVehicleFx(sfx[to_underlying(RailVehInfo(this->engine_type)->engclass)], this);
}

/**
 * Check if the train is on the last reserved tile and try to extend the path then.
 * @param moving_front MOving front of train that needs its path extended.
 */
static void CheckNextTrainTile(Train *moving_front)
{
	/* Don't do any look-ahead if path_backoff_interval is 255. */
	if (_settings_game.pf.path_backoff_interval == 255) return;

	/* Exit if we are inside a depot or on a layered underground route. */
	if (moving_front->track == TRACK_BIT_DEPOT || IsTrainInUndergroundLayer(moving_front)) return;

	Train *consist = moving_front->Primary();

	/* Do not extend a parked train's path, or a split trailer's shared path. */
	if (consist->current_order.IsType(OT_WAITING) || consist->flags.Test(VehicleRailFlag::SameDirDecouplePending) || IsHoldingForCouple(consist)) return;

	const Trackdir td = moving_front->GetVehicleTrackdir();
	const RailPlatformPosition platform{moving_front->tile, td};
	/* Exit if we are on the platform where we are going to stop. */
	if (platform.IsPlatform() && consist->current_order.ShouldStopAtStation(consist, GetStationIndex(platform.tile), IsRailWaypoint(platform.tile))) return;

	switch (consist->current_order.GetType()) {
		/* Exit if we reached our destination depot. */
		case OT_GOTO_DEPOT:
			if (moving_front->tile == consist->dest_tile) return;
			break;

		case OT_GOTO_WAYPOINT:
			/* If we reached our waypoint, make sure we see that. */
			if (IsRailWaypointTile(moving_front->tile) && GetStationIndex(moving_front->tile) == consist->current_order.GetDestination()) ProcessOrders(consist);
			break;

		case OT_NOTHING:
		case OT_LEAVESTATION:
		case OT_LOADING:
			/* Exit if the current order doesn't have a destination, but the train has orders. */
			if (consist->GetNumOrders() > 0) return;
			break;

		default:
			break;
	}

	/* On a tile with a red non-pbs signal, don't look ahead. */
	if (HasBlockSignalOnTrackdir(moving_front->tile, td) && GetSignalStateByTrackdir(moving_front->tile, td) == SignalState::Red) return;

	CFollowTrackRail ft(consist);
	if (!ft.Follow(moving_front->tile, td)) return;

	if (!HasReservedTracks(ft.new_tile, TrackdirBitsToTrackBits(ft.new_td_bits))) {
		/* Next tile is not reserved. */
		if (KillFirstBit(ft.new_td_bits) == TRACKDIR_BIT_NONE) {
			Trackdir td = FindFirstTrackdir(ft.new_td_bits);
			if (HasPbsSignalOnTrackdir(ft.new_tile, td) && !IsNoEntrySignal(ft.new_tile, TrackdirToTrack(td))) {
				/* If the next tile is a PBS signal, try to make a reservation. */
				TrackBits tracks = TrackdirBitsToTrackBits(ft.new_td_bits);
				if (ft.tiles_skipped == 0 && Rail90DegTurnDisallowedTilesFromTrackdir(ft.old_tile, ft.new_tile, ft.old_td, _settings_game.pf.forbid_90_deg)) {
					tracks &= ~TrackCrossesTracks(TrackdirToTrack(ft.old_td));
				}
				ChooseTrainTrack(consist, ft.new_tile, ft.exitdir, tracks, CTTF_NONE);
			}
		}
	} else if (consist->lookahead != nullptr && consist->lookahead->reservation_end_tile == ft.new_tile && IsTileType(ft.new_tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationEntrance(ft.new_tile) &&
			consist->lookahead->reservation_end_trackdir == FindFirstTrackdir(ft.new_td_bits)) {
		/* If the lookahead ends at the next tile which is a signalled tunnel/bridge entrance, try to make a reservation. */
		TryLongReserveChooseTrainTrackFromReservationEnd(consist);
	}
}

/** Both depot types check the door every 37 locomotive handler calls. */
static bool IsDepotDepartureCheckDue(Train &train)
{
	if (++train.wait_counter < 37) return false;
	train.wait_counter = 0;
	return true;
}

/**
 * Will the train stay in the depot the next tick?
 * @param v %Train to check.
 * @return True if it stays in the depot, false otherwise.
 */
static bool CheckTrainStayInDepot(Train *v)
{
	/* bail out if not all wagons are in the same depot or not in a depot at all.
	 * Walk from the physical chain head: the primary vehicle may sit mid-chain. */
	for (const Train *u = v->First(); u != nullptr; u = u->Next()) {
		if (u->track != TRACK_BIT_DEPOT || u->tile != v->tile) return false;
	}

	/* if the train got no power, then keep it in the depot */
	if (v->gcache.cached_power == 0) {
		v->vehstatus.Set(VehState::Stopped);
		SetWindowDirty(WindowClass::VehicleDepot, v->tile.base());
		return true;
	}

	if (v->current_order.IsWaitTimetabled()) {
		v->HandleWaiting(false, true);
	}
	if (v->current_order.IsType(OT_WAITING)) {
		return true;
	}

	/* Check if we should wait here for unbunching. */
	if (v->IsWaitingForUnbunching()) return true;

	if (v->reverse_distance > 0) {
		v->reverse_distance--;
		if (v->reverse_distance == 0) SetWindowWidgetDirty(WindowClass::VehicleView, v->index, WID_VV_START_STOP);
		return true;
	}

	SigSegState seg_state;
	bool exit_blocked = false;

	if (v->force_proceed == TFP_NONE) {
		/* force proceed was not pressed */
		if (!IsDepotDepartureCheckDue(*v)) return true;

		seg_state = _settings_game.pf.reserve_paths ? SigSegState::Path : UpdateSignalsOnSegment(v->tile, DiagDirection::Invalid, v->owner);
		if (seg_state == SigSegState::Full || HasDepotReservation(v->tile)) {
			/* Full and no PBS signal in block or depot reserved, can't exit. */
			exit_blocked = true;
		}
	} else {
		seg_state = _settings_game.pf.reserve_paths ? SigSegState::Path : UpdateSignalsOnSegment(v->tile, DiagDirection::Invalid, v->owner);
	}

	/* We are leaving a depot, but have to go to the exact same one; re-enter. */
	if (v->current_order.IsType(OT_GOTO_DEPOT) && v->tile == v->dest_tile) {
		if (exit_blocked) return true;
		/* Service when depot has no reservation. */
		if (!HasDepotReservation(v->tile)) VehicleEnterDepot(v);
		return true;
	}

	if (_settings_game.vehicle.drive_through_train_depot && !_settings_game.vehicle.train_no_depot_temporary_stop) {
		const TileIndex depot_tile = v->tile;
		const DiagDirection depot_dir = GetRailDepotDirection(depot_tile);
		const DiagDirection behind_depot_dir = ReverseDiagDir(depot_dir);
		const int depot_z = GetTileMaxZ(depot_tile);
		const TileIndexDiffC tile_diff = TileIndexDiffCByDiagDir(behind_depot_dir);

		TileIndex behind_depot_tile = depot_tile;
		uint skipped = 0;

		while (true) {
			TileIndex tile = AddTileIndexDiffCWrap(behind_depot_tile, tile_diff);
			if (tile == INVALID_TILE) break;
			if (!IsRailDepotTile(tile)) break;
			DiagDirection dir = GetRailDepotDirection(tile);
			if (dir != depot_dir && dir != behind_depot_dir) break;
			if (!v->compatible_railtypes.Test(GetRailType(tile))) break;
			if (GetTileMaxZ(tile) != depot_z) break;
			behind_depot_tile = tile;
			skipped++;
		}

		if (skipped > 0 && GetRailDepotDirection(behind_depot_tile) == behind_depot_dir &&
				YapfTrainCheckDepotReverse(v, depot_tile, behind_depot_tile)) {
			Direction direction = DiagDirToDir(behind_depot_dir);
			int x = TileX(behind_depot_tile) * TILE_SIZE | _vehicle_initial_x_fract[behind_depot_dir];
			int y = TileY(behind_depot_tile) * TILE_SIZE | _vehicle_initial_y_fract[behind_depot_dir];
			if (v->gcache.cached_total_length < skipped * TILE_SIZE) {
				int delta = (skipped * TILE_SIZE) - v->gcache.cached_total_length;
				int speed = std::max(1, v->GetCurrentMaxSpeed());
				v->reverse_distance = (1 + (((192 * 3 / 2) * delta) / speed));
				SetWindowWidgetDirty(WindowClass::VehicleView, v->index, WID_VV_START_STOP);
			}

			/* If preserving direction, flip driving end. */
			const bool preserve_direction = _settings_game.difficulty.train_flip_reverse_allowed == TrainFlipReversingAllowed::None || v->Last()->CanLeadTrain();
			const bool driving_backwards = preserve_direction && !v->vehicle_flags.Test(VehicleFlag::DrivingBackwards);
			if (driving_backwards) direction = ReverseDir(direction);

			/* The consist is the whole physical chain, and the driving primary may only be
			 * a part of it: lay out every vehicle and recompute the caches from the chain
			 * head. Train::ConsistChanged() requires this == First(). */
			Train *head = v->First();
			for (Train *u = head; u != nullptr; u = u->Next()) {
				u->tile = behind_depot_tile;
				u->direction = direction;
				u->x_pos = x;
				u->y_pos = y;
				u->vehicle_flags.Set(VehicleFlag::DrivingBackwards, driving_backwards);

				u->UpdatePosition();
				u->Vehicle::UpdateViewport(false);
			}

			if (preserve_direction) {
				v->flags.Flip(VehicleRailFlag::Reversed);
			} else {
				v->flags.Reset(VehicleRailFlag::Reversed);
			}
			head->ConsistChanged(CCF_TRACK);

			InvalidateWindowData(WindowClass::VehicleDepot, depot_tile.base());
			InvalidateWindowData(WindowClass::VehicleDepot, behind_depot_tile.base());
			return true;
		}
	}

	if (exit_blocked) {
		return true;
	}

	/* Only leave when we can reserve a path to our destination. */
	if (seg_state == SigSegState::Path && v->force_proceed == TFP_NONE) {
		/* With no intervening surface rail the portal itself is the first PBS block. */
		const Trackdir exit_td = DiagDirToDiagTrackdir(GetRailDepotDirection(v->tile));
		const bool portal = GetUndergroundApproach(v->tile, exit_td) != INVALID_TILE;
		const bool ok = portal ? TryReserveBuriedEntry(v, v->tile, exit_td, false) : TryPathReserve(v);
		if (portal && ok) v->flags.Reset(VehicleRailFlag::Stuck);
		if (!ok) {
			MarkTrainAsStuck(v);
			return true;
		}
	}

	SetDepotReservation(v->tile, true);
	if (_settings_client.gui.show_track_reservation) MarkTileDirtyByTile(v->tile, VMDF_NOT_MAP_MODE);

	VehicleServiceInDepot(v);
	v->LeaveUnbunchingDepot();
	DirtyVehicleListWindowForVehicle(v);
	v->PlayLeaveStationSound();

	Train *moving_front = v->GetMovingFront();
	moving_front->track = AxisToTrackBits(DiagDirToAxis(DirToDiagDir(moving_front->direction)));

	moving_front->vehstatus.Reset(VehState::Hidden);
	moving_front->UpdateIsDrawn();
	v->cur_speed = 0;

	moving_front->UpdateViewport(true, true);
	moving_front->UpdatePosition();
	UpdateSignalsOnSegment(v->tile, DiagDirection::Invalid, v->owner);
	/* Recompute the consist-level caches on the chain head and re-broadcast them: the
	 * track of the moving front was just rewritten, and the primary (which may sit
	 * mid-chain) reads its own copy of these caches. */
	Train *head = v->First();
	head->UpdateAcceleration();
	head->BroadcastConsistCaches();
	if (v->external_return_pending) {
		/* An off-map train is already travelling, rather than starting from a
		 * workshop. Restore running speed only after native signals approve
		 * the exit: either a free block or an acquired PBS path. The limit includes braking lookahead, curves, orders
		 * and restrictions; force-proceed never grants this fast return. */
		if (Depot::IsExternalConnection(v->tile) && seg_state != SigSegState::Full && v->force_proceed == TFP_NONE) {
			v->cur_speed = std::max(0, v->GetCurrentMaxSpeed());
			v->SetLastSpeed();
		}
		v->external_return_pending = false;
		v->external_entry_tile = INVALID_TILE;
	}
	InvalidateWindowData(WindowClass::VehicleDepot, v->tile.base());

	return false;
}

static int GetAndClearLastBridgeEntranceSetSignalIndex(TileIndex bridge_entrance)
{
	if (GetBridgePlatformByRamp(bridge_entrance) != nullptr) {
		const uint spacing = GetTunnelBridgeSignalSimulationSpacing(bridge_entrance);
		const uint slots = GetTunnelBridgeLength(bridge_entrance, GetOtherBridgeEnd(bridge_entrance)) / spacing;
		for (uint slot = slots; slot > 0; --slot) {
			if (!IsTunnelBridgeMiddleSignalPosition(bridge_entrance, slot * spacing) ||
					GetBridgeEntranceSimulatedSignalState(bridge_entrance, slot - 1) != SignalState::Red) continue;
			SetBridgeEntranceSimulatedSignalState(bridge_entrance, slot - 1, SignalState::Green);
			return slot;
		}
		return 0;
	}

	uint16_t m = _m[bridge_entrance].m2;
	if (m & BRIDGE_M2_SIGNAL_STATE_EXT_FLAG) {
		auto it = _long_bridge_signal_sim_map.find(bridge_entrance);
		if (it != _long_bridge_signal_sim_map.end()) {
			LongBridgeSignalStorage &lbss = it->second;
			uint slot = (uint)lbss.signal_red_bits.size();
			while (slot > 0) {
				slot--;
				uint64_t &slot_bits = lbss.signal_red_bits[slot];
				if (slot_bits) {
					uint8_t i = FindLastBit(slot_bits);
					ClrBit(slot_bits, i);
					return 1 + BRIDGE_M2_SIGNAL_STATE_COUNT + (64 * slot) + i;
				}
			}
		}
	}
	uint16_t m_masked = GB(m & (~BRIDGE_M2_SIGNAL_STATE_EXT_FLAG), BRIDGE_M2_SIGNAL_STATE_OFFSET, BRIDGE_M2_SIGNAL_STATE_FIELD_SIZE);
	if (m_masked) {
		uint8_t i = FindLastBit(m_masked);
		ClrBit(_m[bridge_entrance].m2, BRIDGE_M2_SIGNAL_STATE_OFFSET + i);
		return 1 + i;
	}

	return 0;
}

static void UpdateTunnelBridgeEntranceSignalAspect(TileIndex tile)
{
	Trackdir trackdir = GetTunnelBridgeEntranceTrackdir(tile);
	uint8_t aspect = GetForwardAspectFollowingTrackAndIncrement(tile, trackdir);
	uint8_t old_aspect = GetTunnelBridgeEntranceSignalAspect(tile);
	if (aspect != old_aspect) {
		SetTunnelBridgeEntranceSignalAspect(tile, aspect);
		MarkTunnelBridgeSignalDirty(tile, false);
		PropagateAspectChange(tile, trackdir, aspect);
	}
}

static void SetTunnelBridgeEntranceSignalGreen(TileIndex tile)
{
	if (GetTunnelBridgeEntranceSignalState(tile) == SignalState::Red) {
		SetTunnelBridgeEntranceSignalState(tile, SignalState::Green);
		MarkTunnelBridgeSignalDirty(tile, false);
		if (_extra_aspects > 0) {
			SetTunnelBridgeEntranceSignalAspect(tile, 0);
			UpdateAspectDeferred(tile, GetTunnelBridgeEntranceTrackdir(tile));
		}
	} else if (_extra_aspects > 0) {
		UpdateTunnelBridgeEntranceSignalAspect(tile);
	}
}

static void UpdateEntranceAspectFromMiddleSignalChange(TileIndex entrance, int signal_number)
{
	if (signal_number < _extra_aspects && GetTunnelBridgeEntranceSignalState(entrance) == SignalState::Green) {
		UpdateTunnelBridgeEntranceSignalAspect(entrance);
	}
}

static void UpdateAspectFromBridgeMiddleSignalChange(TileIndex entrance, TileIndexDiff diff, int signal_number)
{
	int remaining = _extra_aspects;
	const uint spacing = GetTunnelBridgeSignalSimulationSpacing(entrance);
	for (int i = signal_number - 1; i >= 0 && remaining > 0; --i) {
		if (!IsTunnelBridgeMiddleSignalPosition(entrance, (i + 1) * spacing)) continue;
		MarkSingleBridgeSignalDirty(entrance + (diff * (i + 1)), entrance);
		--remaining;
	}
	if (remaining > 0) UpdateEntranceAspectFromMiddleSignalChange(entrance, 0);
}

static void HandleLastTunnelBridgeSignals(TileIndex tile, TileIndex end, DiagDirection dir, bool free)
{
	if (IsBridge(end) && _m[end].m2 != 0 && IsTunnelBridgeSignalSimulationEntrance(end)) {
		/* Clearing last bridge signal. */
		int signal_offset = GetAndClearLastBridgeEntranceSetSignalIndex(end);
		if (signal_offset) {
			TileIndexDiff diff = TileOffsByDiagDir(dir) * GetTunnelBridgeSignalSimulationSpacing(tile);
			TileIndex last_signal_tile = end + (diff * signal_offset);
			MarkSingleBridgeSignalDirty(last_signal_tile, end);
			if (_extra_aspects > 0) UpdateAspectFromBridgeMiddleSignalChange(end, diff, signal_offset - 1);
		}
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	}
	if (free) {
	/* Open up the wormhole and clear m2. */
		if (IsBridge(end)) {
			bool redraw = false;
			if (IsTunnelBridgeSignalSimulationEntrance(tile)) {
				redraw |= SetAllBridgeEntranceSimulatedSignalsGreen(tile);
			}
			if (IsTunnelBridgeSignalSimulationEntrance(end)) {
				redraw |= SetAllBridgeEntranceSimulatedSignalsGreen(end);
			}
			if (redraw) MarkBridgeDirty(tile, end, GetTunnelBridgeDirection(tile), GetBridgeHeight(tile), VMDF_NOT_MAP_MODE);
		}

		if (IsTunnelBridgeSignalSimulationEntrance(end)) SetTunnelBridgeEntranceSignalGreen(end);
		if (IsTunnelBridgeSignalSimulationEntrance(tile)) SetTunnelBridgeEntranceSignalGreen(tile);
	} else if (IsTunnel(end) && _extra_aspects > 0 && IsTunnelBridgeSignalSimulationEntrance(end)) {
		uint signal_count = GetTunnelBridgeLength(tile, end) / GetTunnelBridgeSignalSimulationSpacing(end);
		if (signal_count > 0) UpdateEntranceAspectFromMiddleSignalChange(end, signal_count - 1);
	}
}

/** Reconcile a missed tail-clear event saved at a bridge leading straight into a layered portal. */
static bool IsBridgeEntranceRedForTrain(const Train *train, TileIndex tile)
{
	if (GetTunnelBridgeEntranceSignalState(tile) != SignalState::Red) return false;
	if (!IsBridge(tile) || !HasAnyExtraplanarPortals() || (train->tick_counter & 15) != 0) return true;
	const TileIndex exit = GetOtherTunnelBridgeEnd(tile);
	if (GetUndergroundApproach(exit, GetTunnelBridgeExitTrackdir(exit)) == INVALID_TILE ||
			HasAcrossTunnelBridgeReservation(exit) || !HasAcrossTunnelBridgeReservation(tile)) return true;

	/* A saved red aspect alone cannot identify its owner. Require the native
	 * approach reservation, an empty span (including both heads), and no
	 * reservation from the opposite end before replaying the tail event. */
	if (!TunnelBridgeIsFree(tile, exit, nullptr, TBIFM_ACROSS_ONLY).Succeeded() ||
			GetTrainForReservation(tile, TrackdirToTrack(GetTunnelBridgeEntranceTrackdir(tile))) != train) return true;
	HandleLastTunnelBridgeSignals(exit, tile, GetTunnelBridgeDirection(tile), true);
	return false;
}

static void UnreserveBridgeTunnelTile(TileIndex tile)
{
	UnreserveAcrossRailTunnelBridge(tile);
	if (IsTunnelBridgeSignalSimulationExit(tile) && IsTunnelBridgeEffectivelyPBS(tile)) {
		if (IsTunnelBridgePBS(tile)) {
			SetTunnelBridgeExitSignalState(tile, SignalState::Red);
			if (_extra_aspects > 0) PropagateAspectChange(tile, GetTunnelBridgeExitTrackdir(tile), 0);
		} else {
			UpdateSignalsOnSegment(tile, DiagDirection::Invalid, GetTileOwner(tile));
		}
	}
}

/**
 * Whether any train other than \a v currently stands on the platform \a tile
 * belongs to.
 *
 * \a v itself is ignored because it is leaving the platform at exactly this
 * point and is still indexed on it. Carried (hidden) vehicles and wrecks are
 * ignored too: they are not on the rail network and must not keep a platform
 * marked as occupied.
 *
 * Defined further down; declared here because clearing a platform reservation
 * has to re-derive it from occupancy.
 */
static bool IsRailStationPlatformOccupiedByOther(const Train *v, TileIndex tile);

/**
 * Clear the reservation of \a tile that was just left by a wagon on \a track_dir.
 * @param v %Train owning the reservation.
 * @param tile Tile with reservation to clear.
 * @param track_dir Track direction to clear.
 * @param tunbridge_clear_unsignaled_other_end Whether to clear the far end of unsignalled tunnels/bridges.
 */
static void ClearPathReservation(const Train *v, TileIndex tile, Trackdir track_dir, bool tunbridge_clear_unsignaled_other_end = false)
{
	if (IsTileType(tile, TileType::TunnelBridge)) {
		if (IsTrackAcrossTunnelBridge(tile, TrackdirToTrack(track_dir))) {
			if (!IsTunnelBridgeWithSignalSimulation(tile)) {
				if (tunbridge_clear_unsignaled_other_end) TryClearUnsignalledRailTunnelBridgeReservation(tile, v);
				return;
			}
			UnreserveBridgeTunnelTile(tile);

			/* Are we just leaving a signalled tunnel/bridge? */
			if (TrackdirExitsTunnelBridge(tile, track_dir)) {
				TileIndex end = GetOtherTunnelBridgeEnd(tile);
				bool free = TunnelBridgeIsFree(tile, end, v, TBIFM_ACROSS_ONLY).Succeeded();
				HandleLastTunnelBridgeSignals(tile, end, ReverseDiagDir(GetTunnelBridgeDirection(tile)), free);
			}

			if (_settings_client.gui.show_track_reservation || IsTunnelBridgeSignalSimulationBidirectional(tile)) {
				MarkBridgeOrTunnelDirtyOnReservationChange(tile, VMDF_NOT_MAP_MODE);
			}
		} else {
			UnreserveRailTrack(tile, TrackdirToTrack(track_dir));
			if (_settings_client.gui.show_track_reservation) {
				MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
			}
		}
	} else if (RailPlatformPosition{tile, track_dir}.IsPlatform() && IsRailStationTile(tile)) {
		const RailPlatformPosition position{tile, track_dir};
		/* If the new tile is not a further tile of the same station, we
		 * clear the reservation for the whole platform. */
		if (!position.Next().IsContinuationOf(position)) {
			if (IsRailStationPlatformFree(v, tile, position.Reverse().td)) {
				SetRailStationPlatformReservation(tile, position.Reverse().td, false);
			}
		}
	} else {
		/* Any other tile */
		UnreserveRailTrack(tile, TrackdirToTrack(track_dir));
	}
}

/**
 * Drop a station platform reservation that no train can reach any more.
 *
 * A train releases its platform reservation when it leaves through the platform
 * end. If it reverses, is decoupled or is removed while on the platform, nobody
 * runs that release and the platform stays marked reserved with no vehicle on
 * it. A train whose safe waiting position then lands directly in front of that
 * platform is refused by IsWaitingPositionFree() on every retry, frees its own
 * path and is marked stuck, so it never moves again.
 *
 * This is called from the pathfinder at exactly that point: the reservation is
 * only dropped when nothing occupies the platform and no train's reserved path
 * can reach it, and the caller then retries the waiting position once.
 *
 * The reachability test walks outward from the platform along reserved track
 * instead of scanning every train, so its cost is bounded by the length of the
 * reserved run in front of the platform rather than by the size of the map. The
 * walk is deliberately conservative: anything it cannot decide -- an unexpected
 * tile type, a track it cannot follow, or a run longer than the bound -- makes
 * it keep the reservation.
 *
 * @param tile A station tile whose reservation blocks the waiting position.
 * @return true if a stale reservation was cleared.
 */
bool TryClearOrphanedStationPlatform(TileIndex tile)
{
	if (!IsValidTile(tile) || !IsRailStationTile(tile) || !HasStationReservation(tile)) return false;

	const DiagDirection dir = AxisToDiagDir(GetRailStationAxis(tile));

	/* A train standing anywhere on the platform still owns this reservation. */
	for (DiagDirection d : {dir, ReverseDiagDir(dir)}) {
		for (TileIndex t = tile; IsCompatibleTrainStationTile(t, tile); t = TileAddByDiagDir(t, d)) {
			for (const Train *u : VehiclesOnTile<VehicleType::Train>(t)) {
				if (IsTrainInUndergroundLayer(u)) continue;
				if (!u->vehstatus.Test(VehState::Hidden)) return false;
			}
		}
	}

	/* Walk the reserved run outward from the platform, in both directions, and
	 * look for a train it belongs to. A reservation is only orphaned when the
	 * whole connected reserved run ends without reaching any vehicle. */
	static constexpr uint RESERVED_RUN_LIMIT = 4096;

	std::unordered_set<uint32_t> seen;
	std::vector<TileIndex> queue;

	/* Seed with the platform itself plus the tiles just outside both of its ends,
	 * which is where a train reserving the platform would come from. */
	auto seed = [&](TileIndex t) {
		if (!IsValidTile(t)) return;
		if (!seen.insert(t.base()).second) return;
		queue.push_back(t);
	};
	seed(tile);
	for (DiagDirection d : {dir, ReverseDiagDir(dir)}) {
		TileIndex edge = tile;
		while (IsCompatibleTrainStationTile(TileAddByDiagDir(edge, d), tile)) edge = TileAddByDiagDir(edge, d);
		seed(TileAddByDiagDir(edge, d));
	}

	for (size_t i = 0; i < queue.size(); i++) {
		if (seen.size() > RESERVED_RUN_LIMIT) return false; // too large to decide: keep the reservation

		const TileIndex t = queue[i];
		if (t != tile && !IsCompatibleTrainStationTile(t, tile)) {
			for (const Train *u : VehiclesOnTile<VehicleType::Train>(t)) {
				if (IsTrainInUndergroundLayer(u)) continue;
				if (!u->vehstatus.Test(VehState::Hidden)) return false; // a train owns this run
			}
		}

		const TrackBits bits = GetReservedTrackbits(t);
		if (bits == TRACK_BIT_NONE) continue;

		/* Following a track needs compatible rail types. Use the rail type of the
		 * tile being left, so the walk stays valid for whatever train reserved it;
		 * if that cannot be determined the walk stops and the reservation is kept. */
		const RailType rail_type = GetTileRailTypeByTrackBit(t, bits);
		if (rail_type == INVALID_RAILTYPE) continue;
		const RailTypes compatible = GetAllCompatibleRailTypes(RailTypes{rail_type});

		TrackBits remaining = bits;
		while (remaining != TRACK_BIT_NONE) {
			const Track track = RemoveFirstTrack(&remaining);
			for (Trackdir td : {TrackToTrackdir(track), ReverseTrackdir(TrackToTrackdir(track))}) {
				CFollowTrackRail ft(GetTileOwner(t), compatible);
				if (!ft.Follow(t, td)) continue;
				if (!HasReservedTracks(ft.new_tile, TrackdirBitsToTrackBits(ft.new_td_bits))) continue;
				seed(ft.new_tile);
			}
		}
	}

	if (seen.size() > RESERVED_RUN_LIMIT) return false;

	SetRailStationPlatformReservation(tile, DiagDirToDiagTrackdir(dir), false);
	SetRailStationPlatformReservation(tile, DiagDirToDiagTrackdir(ReverseDiagDir(dir)), false);
	MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	Debug(misc, 0, "Cleared orphaned platform reservation at {} ({},{})", tile.base(), TileX(tile), TileY(tile));
	return true;
}

/** An old turnback reservation can survive beyond a completely free platform.
 * Only a stopped retry at the intended station may repair it. Require a closed
 * end and an unbroken run from the exit signal, through a red return signal
 * and a waypoint. An unreserved gap or failure to follow is never proof. */
bool TryClearDetachedTurnback(const Train *train, TileIndex platform, Trackdir td)
{
	if (!IsRailStationTile(platform) || IsDiagonalRailStationTile(platform) || !IsDiagonalTrackdir(td) ||
			GetRailStationTrack(platform) != TrackdirToTrack(td) || PortalExitReservationAttempt::IsActive()) return false;
	const Train *consist = train->Primary();
	if (consist->cur_speed != 0 || !consist->flags.Test(VehicleRailFlag::Stuck) ||
			!consist->current_order.IsType(OT_GOTO_STATION) || consist->current_order.GetDestination() != GetStationIndex(platform) ||
			IsTrainOnBuriedRail(consist->GetMovingFront())) return false;

	const DiagDirection dir = TrackdirToExitdir(td);
	const TileIndex first = TileAddByDiagDir(platform, dir);
	if (!IsPlainRailTile(first) || GetTrackBits(first) != TrackToTrackBits(TrackdirToTrack(td)) ||
			!HasPbsSignalOnTrackdir(first, td) || GetSignalStateByTrackdir(first, td) != SignalState::Green) return false;

	std::set<TileIndex> checked;
	for (TileIndex t = platform; IsCompatibleTrainStationTile(t, platform); t = TileAddByDiagDir(t, ReverseDiagDir(dir))) {
		if (HasStationReservation(t) || GetTileOwner(t) != consist->owner || !checked.insert(t).second) return false;
	}
	if (checked.empty()) return false;

	std::vector<std::pair<TileIndex, Trackdir>> segment;
	CFollowTrackRail follower(train, train->GetIndirectCompatibleRailTypes());
	bool return_signal = false;
	bool waypoint = false;
	TileIndex tile = platform;
	for (;;) {
		const TileIndex next = TileAddByDiagDir(tile, TrackdirToExitdir(td));
		if (!IsValidTile(next)) return false;
		if (IsTileType(next, TileType::Clear) || IsTileType(next, TileType::Trees)) {
			if (!waypoint || !IsPlainRailTile(tile) || GetTrackBits(tile) != TrackToTrackBits(TrackdirToTrack(td))) return false;
			break;
		}
		if (segment.size() == 64 || (!IsPlainRailTile(next) && !IsRailWaypointTile(next)) ||
				GetTileOwner(next) != consist->owner || HasExtraplanarPortal(next) || !checked.insert(next).second ||
				!follower.Follow(tile, td) || follower.tiles_skipped != 0 || follower.new_tile != next) return false;
		const TrackBits bits = GetReservedTrackbits(next);
		const TrackdirBits booked = follower.new_td_bits & TrackBitsToTrackdirBits(bits);
		if (!HasExactlyOneBit(bits) || !HasExactlyOneBit(booked)) return false;
		tile = next;
		td = FindFirstTrackdir(booked);
		const Track track = TrackdirToTrack(td);
		if (GetTrainForReservation(tile, track) != nullptr) return false;
		if (IsRailWaypointTile(tile)) {
			if (!return_signal || waypoint) return false;
			waypoint = true;
		} else if (HasSignals(tile)) {
			const Trackdir facing = tile == first ? td : ReverseTrackdir(td);
			if (return_signal || GetTrackBits(tile) != bits || IsRestrictedSignal(tile) ||
					GetPresentSignals(tile) != SignalAlongTrackdir(facing) || GetSignalType(tile, track) != SignalType::Path) return false;
			if (tile != first) {
				if (GetSignalStateByTrackdir(tile, facing) != SignalState::Red) return false;
				return_signal = true;
			}
		}
		segment.emplace_back(tile, td);
	}
	if (HasLiveReservationReference(checked)) return false;
	for (const auto &[t, direction] : segment) UnreserveRailTrackdir(t, direction);
	if (_extra_aspects > 0) PropagateAspectChange(first, segment.front().second, 0);
	return true;
}

/** Resolve both reserved endpoints before modifying an unsignalled crossing. */
static bool ReleaseUnsignalledCrossing(const Train *v, TileIndex &tile, Trackdir &td)
{
	CFollowTrackRail crossing(v, v->GetIndirectCompatibleRailTypes());
	if (!crossing.Follow(tile, td) || !(crossing.is_tunnel || crossing.is_bridge)) return false;
	const TrackdirBits far_reserved = crossing.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(crossing.new_tile));
	if (far_reserved == TRACKDIR_BIT_NONE) {
		TryClearDetachedRailBridgeReservation(tile);
		return false;
	}
	if (KillFirstBit(far_reserved) != TRACKDIR_BIT_NONE) return false;
	if (!TryClearUnsignalledRailTunnelBridgeReservation(tile)) return false;
	tile = crossing.new_tile;
	td = FindFirstTrackdir(far_reserved);
	return true;
}

/** Resolve a physical reservation anchor without guessing a different track on a stale vehicle tile. */
static Trackdir GetTrainReservationAnchor(const Train *part)
{
	/* A train that has left a depot below the ground still has the tile of that depot, and what lies on the surface there is not its own. */
	if (IsTrainInUndergroundLayer(part)) return INVALID_TRACKDIR;
	const TileIndex tile = part->tile;
	if (!IsValidTile(tile)) return INVALID_TRACKDIR;
	if (part->track == TRACK_BIT_DEPOT) return IsRailDepotTile(tile) ? part->GetVehicleTrackdir() : INVALID_TRACKDIR;
	if (!IsValidDirection(part->direction)) return INVALID_TRACKDIR;
	if (part->track & TRACK_BIT_WORMHOLE) {
		if (!IsRailTunnelBridgeTile(tile)) return INVALID_TRACKDIR;
		const TrackBits across = GetAcrossTunnelBridgeTrackBits(tile);
		const TrackBits track = part->track == TRACK_BIT_WORMHOLE ? across : part->track & TRACK_BIT_MASK;
		if (track == TRACK_BIT_NONE || KillFirstBit(track) != TRACK_BIT_NONE || (track & across) == TRACK_BIT_NONE) return INVALID_TRACKDIR;
		return TrackDirectionToTrackdir(FindFirstTrack(track), part->GetMovingDirection());
	}

	const TrackBits track = part->track;
	if (track == TRACK_BIT_NONE || (track & TRACK_BIT_MASK) != track || KillFirstBit(track) != TRACK_BIT_NONE) return INVALID_TRACKDIR;
	const Trackdir td = part->GetVehicleTrackdir();
	return IsValidTrackdir(td) && (GetTileTrackdirBits(tile, TransportType::Rail, 0) & TrackdirToTrackdirBits(td)) != TRACKDIR_BIT_NONE ? td : INVALID_TRACKDIR;
}

/** Several parts may occupy the entry ramp before the nose acquires the wormhole bit.
 * TunnelBridgeIsFree excludes only a single vehicle. Never ignore a part on the span or far ramp. */
static bool OnlyOwnTrainOnBridgeEntrance(const Train *consist, const Train *front, TileIndex entrance, TileIndex exit)
{
	if (front->tile != entrance || front->GetVehicleTrackdir() != GetTunnelBridgeEntranceTrackdir(entrance)) return false;
	for (TileIndex end : {entrance, exit}) {
		for (const Train *part : VehiclesOnTile<VehicleType::Train>(end)) {
			if (IsTrainInUndergroundLayer(part)) continue;
			if (part->track & TRACK_BIT_WORMHOLE) return false;
			if (!(part->track & GetAcrossBridgePossibleTrackBits(end))) continue;
			if (end != entrance || part->Primary() != consist) return false;
		}
	}
	return true;
}

/** YAPF reports the last surface tile for a path ending inside a tunnel.
 * Only a booked continuation up to a real facing head supplies a stopping
 * point. The ramp itself remains an ordinary, non-stopping track. */
static std::optional<size_t> FindBuriedSignalApproach(const Train *train, const auto &path, TileIndex tile, Trackdir td)
{
	if (path.first >= path.end) return std::nullopt;
	size_t end = path.end;
	if (end == path.route.size()) {
		/* YAPF returns the last surface approach for a crossing protected
		 * by a signal immediately beyond the outlet. Do not reserve that
		 * crossing a second time and unwind its connecting surface track. */
		const auto &exit = path.route.back();
		if (!IsBuriedPortalExit(exit) || path.HasJoinedExit(exit.tile) ||
				!IsSafeWaitingPosition(train, exit.tile, exit.direction, false, _settings_game.pf.forbid_90_deg)) return std::nullopt;
		--end;
	} else if (end > path.route.size() || !BuriedSignalStyle(path.route[end])) {
		return std::nullopt;
	}

	/* A single reservation can cross several tunnels. Check the entrance
	 * of the last block, not an earlier portal still under the tail. */
	const TileIndex mouth = GetUndergroundApproach(tile, td);
	if (mouth == INVALID_TILE) return std::nullopt;
	for (size_t i = end; i > path.first; --i) {
		const auto &step = path.route[i - 1];
		if (!IsBuriedPortal(step)) continue;
		/* The two facing portals have no native approach between them.
		 * A stop at the second entrance can leave just its opposite
		 * outlet in the booked prefix. Follow the physical connection. */
		if (IsChainedExtraplanarPortalExit(path.route, i - 1) ||
				(i >= path.first + 2 && IsChainedExtraplanarPortalExit(path.route, i - 2))) continue;
		if (MatchesBuriedEntrance(step, mouth, td)) return i - 1;
		break;
	}
	return std::nullopt;
}

static bool ReservationEndsAtBuriedSignal(const Train *train, TileIndex tile, Trackdir td)
{
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto it = claims.find(train->index);
	return it != claims.end() && FindBuriedSignalApproach(train, it->second, tile, td).has_value();
}

/** The surface pathfinder reports the approach tile for an underground
 * destination. Only a booked stopping platform beyond that exact entrance
 * completes the order's reservation. An empty ramp is never a safe end. */
static bool ReservationReachesExtraplanarStop(const Train *train, TileIndex tile, Trackdir td)
{
	if (!train->current_order.IsBaseStationOrder() || !IsValidTrackdir(td)) return false;
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto it = claims.find(train->index);
	if (it == claims.end()) return false;
	const auto &path = it->second;
	if (path.first >= path.end || path.end != path.route.size()) return false;
	const TileIndex mouth = FindExtraplanarPortalApproach(tile, td);
	if (mouth == INVALID_TILE) return false;
	for (size_t i = path.end; i > path.first; --i) {
		const auto &step = path.route[i - 1];
		if (!IsExtraplanarPortal(step)) continue;
		if (IsExtraplanarPortalExit(step) || !MatchesBuriedEntrance(step, mouth, td)) return false;
		auto first = path.route.begin() + i;
		const auto *order = GetBuriedApproachOrder(train, first, path.route.end());
		if (order == nullptr || !order->IsType(OT_GOTO_STATION) || first == path.route.end()) return false;
		const auto station = order->GetDestination().ToStationID();
		return GetBuriedPlatformPosition(path.route.back(), station.base()).has_value() && order->ShouldStopAtStation(train, station, false);
	}
	return false;
}

/** Only an unentered, unshared first block attached to this approach can be cancelled. */
static size_t CancellableBuriedApproachLength(const Train *consist, TileIndex tile, Trackdir direction)
{
	const auto it = GetExtraplanarReservations().Claims().find(consist->index);
	if (it == GetExtraplanarReservations().Claims().end()) return 0;
	const auto &path = it->second;
	if (path.first != 0 || path.end == 0 || path.joined_exit != INVALID_TILE || !path.earlier_exits.empty() ||
			!path.shared.empty() || IsBuriedPortalExit(path.route.front()) ||
			!MatchesBuriedEntrance(path.route.front(), GetUndergroundApproach(tile, direction), direction)) return 0;
	for (const Train *part = consist->First(); part != nullptr; part = part->Next()) {
		if (IsTrainInUndergroundLayer(part) || part->tile == path.route.front().tile) return 0;
	}
	return path.route.size();
}

/** Only a transit marker can leave this incomplete approach. Stops,
 * reversals and signal-protected intermediate blocks have separate rules. */
static bool EndsAtUnenteredVia(const Train *train, const auto &path)
{
	if (path.first != 0 || path.end == 0 || path.end != path.route.size() || !path.announced_entries.empty()) return false;
	const auto &order = train->current_order;
	if (!order.IsType(OT_GOTO_WAYPOINT) || order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse) ||
			order.ShouldStopAtStation(train, order.GetDestination().ToStationID(), true) ||
			!GetBuriedPlatformPosition(path.route.back(), order.GetDestination().base()).has_value()) return false;
	for (size_t i = 1; i < path.end; ++i) {
		const auto &step = path.route[i];
		if (!step.Continues(path.route[i - 1]) || IsBuriedPortal(step) || BuriedSignalStyle(step)) return false;
	}
	return true;
}

/** Older saves can contain the first signal block after the surface
 * extension was rolled back. A missing reservation on an empty plain
 * approach proves the gap. Rebook normally, including all signal checks. */
static void ReleaseDetachedBuriedApproach(Train *train)
{
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto it = claims.find(train->index);
	if (it == claims.end() || train->lookahead || train->cur_speed != 0) return;
	const auto &path = it->second;
	if (path.first != 0 || path.end == 0 || path.end > path.route.size() || !path.announced_entries.empty()) return;
	/* Old via-to-couple searches could leave only the prefix to a non-stop
	 * marker when the surface transaction failed. Require the same gap and
	 * unentered, single-block ownership checks as for a signal approach. */
	if (path.end == path.route.size()) {
		if (!EndsAtUnenteredVia(train, path)) return;
	} else {
		if (!BuriedSignalStyle(path.route[path.end])) return;
		for (size_t i = 1; i <= path.end; ++i) {
			const auto &step = path.route[i];
			if (!step.Continues(path.route[i - 1]) || IsBuriedPortal(step) || (i < path.end && BuriedSignalStyle(step))) return;
		}
	}
	const auto &entry = path.route.front();
	if (!IsBuriedPortal(entry) || IsBuriedPortalExit(entry)) return;
	const auto behind = ReverseDiagDir(TrackdirToExitdir(entry.direction));
	const TileIndex tile = AddTileIndexDiffCWrap(entry.tile, TileIndexDiffCByDiagDir(behind));
	if (!IsValidTile(tile) || !IsPlainRailTile(tile) || GetReservedTrackbits(tile) != TRACK_BIT_NONE ||
			HasVehicleOnTile<VehicleType::Train>(tile, [](const Train *) { return true; })) return;
	const size_t length = CancellableBuriedApproachLength(train, tile, entry.direction);
	if (length != 0) GetExtraplanarReservations().ReleaseThrough(train->index, length);
}

/**
 * Free the reserved path in front of a vehicle.
 * @param consist %Train owning the reserved path.
 * @param origin %Tile to start clearing (if #INVALID_TILE, use the current tile of \a v).
 * @param orig_td Track direction (if #INVALID_TRACKDIR, use the track direction of \a v).
 */
void FreeTrainTrackReservation(Train *consist, TileIndex origin, Trackdir orig_td)
{
	assert(consist->IsPrimaryVehicle());
	/* Rolling back a failed extension to its origin leaves the selected route
	 * intact. A full cancellation discards the route and its prediction. */
	if (origin == INVALID_TILE) _underground_detector_approaches.erase(consist->index);

	/* A same-direction trailer has not acquired a forward path. Ownerless
	 * platform bits may still connect to the leader or an approaching train. */
	if (consist->flags.Test(VehicleRailFlag::SameDirDecouplePending)) {
		consist->lookahead.reset();
		return;
	}
	const Train *moving_front = consist->GetMovingFront();
	bool releasing_buried_exit = false;
	if (origin == INVALID_TILE) {
		const auto claim = GetExtraplanarReservations().Claims().find(consist->index);
		if (claim != GetExtraplanarReservations().Claims().end() && claim->second.joined_exit != INVALID_TILE &&
				((consist->lookahead && consist->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach)) ||
				moving_front->flags.Test(VehicleRailFlag::OnBuriedTrack) || IsTrainInsideRailTunnel(moving_front))) {
			const auto &route = claim->second.route;
			const auto end = route.begin() + claim->second.end;
			const auto physical = TileVirtXY(moving_front->x_pos, moving_front->y_pos);
			auto here = std::find_if(route.begin() + claim->second.first, end, [physical, moving_front](const auto &step) {
				return step.MatchesPosition(physical, moving_front->z_pos);
			});
			if (here == end) here = route.begin() + claim->second.first;
			const auto mouth = std::find_if(here, end, [&](const auto &step) {
				return IsBuriedPortalExit(step) && claim->second.HasJoinedExit(step.tile);
			});
			if (mouth != end) {
				orig_td = mouth->direction;
				origin = mouth->tile;
				releasing_buried_exit = true;
			}
		}
		consist->lookahead.reset();
	}

	const TileIndex moving_tile = moving_front->tile;
	if (!IsValidTile(moving_tile)) return;

	const bool use_moving_front = origin == INVALID_TILE;
	const Trackdir front_td = use_moving_front || orig_td == INVALID_TRACKDIR ? GetTrainReservationAnchor(moving_front) : INVALID_TRACKDIR;
	if ((use_moving_front || orig_td == INVALID_TRACKDIR) && !IsValidTrackdir(front_td)) return;

	bool free_origin_tunnel_bridge = false;

	if (use_moving_front && (moving_front->track & TRACK_BIT_WORMHOLE) && IsTunnelBridgeWithSignalSimulation(moving_tile)) {
		TileIndex other_end = GetOtherTunnelBridgeEnd(moving_tile);
		Axis axis = DiagDirToAxis(GetTunnelBridgeDirection(moving_tile));
		DiagDirection axial_dir = DirToDiagDirAlongAxis(moving_front->GetMovingDirection(), axis);
		TileIndex exit = moving_tile;
		TileIndex entrance = other_end;
		if (axial_dir == GetTunnelBridgeDirection(moving_tile)) std::swap(exit, entrance);
		if (GetTrainClosestToTunnelBridgeEnd(exit, entrance) != consist) return;
		origin = exit;
		TrackBits tracks = GetAcrossTunnelBridgeTrackBits(origin) & TrackToTrackBits(TrackdirToTrack(front_td));
		if (tracks == TRACK_BIT_NONE) {
			tracks = GetAcrossTunnelBridgeTrackBits(origin);
			if (tracks == TRACK_BIT_NONE || KillFirstBit(tracks) != TRACK_BIT_NONE) return;
		}
		orig_td = ReverseTrackdir(TrackExitdirToTrackdir(FindFirstTrack(tracks), GetTunnelBridgeDirection(origin)));
		free_origin_tunnel_bridge = true;
	} else if (use_moving_front && IsBridgeTile(moving_tile) && IsTunnelBridgeSignalSimulationEntrance(moving_tile) &&
			front_td == GetTunnelBridgeEntranceTrackdir(moving_tile) && HasAcrossTunnelBridgeReservation(moving_tile)) {
		/* Keep the occupied entry ramp. Start the normal cancellation at the
		 * exit only for this train's already booked, adjacent buried block. */
		const TileIndex exit = GetOtherTunnelBridgeEnd(moving_tile);
		if (IsTunnelBridgeSignalSimulationExit(exit) && HasAcrossTunnelBridgeReservation(exit) &&
				CancellableBuriedApproachLength(consist, exit, GetTunnelBridgeExitTrackdir(exit)) != 0 &&
				GetTrainClosestToTunnelBridgeEnd(exit, moving_tile) == consist &&
				OnlyOwnTrainOnBridgeEntrance(consist, moving_front, moving_tile, exit)) {
			origin = exit;
			orig_td = GetTunnelBridgeExitTrackdir(exit);
			free_origin_tunnel_bridge = true;
		}
	}

	TileIndex tile = origin != INVALID_TILE ? origin : moving_tile;
	Trackdir td = orig_td != INVALID_TRACKDIR ? orig_td : front_td;
	if (!IsValidTile(tile) || !IsValidTrackdir(td) || (!releasing_buried_exit &&
			(GetTileTrackdirBits(tile, TransportType::Rail, 0) & TrackdirToTrackdirBits(td)) == TRACKDIR_BIT_NONE)) return;
	bool free_tile = tile != moving_tile || !(IsRailStationTile(moving_tile) || IsTileType(moving_tile, TileType::TunnelBridge));
	StationID station_id = IsRailStationTile(moving_tile) ? GetStationIndex(moving_tile) : StationID::Invalid();

	/* Can't be holding a reservation if we enter a depot. */
	if (IsRailDepotTile(tile) && TrackdirToExitdir(td) != GetRailDepotDirection(tile)) return;
	if (moving_front->track == TRACK_BIT_DEPOT) {
		/* Front engine is in a depot. We enter if some part is not in the depot.
		 * The consist is the whole physical chain: walk it from the chain head, as
		 * the primary (the parameter) may sit mid-chain. */
		for (const Train *u = consist->First(); u != nullptr; u = u->Next()) {
			if (u->track != TRACK_BIT_DEPOT || u->tile != moving_tile) return;
		}
	}
	/* Don't free reservation if it's not ours. */
	if (TracksOverlap(GetReservedTrackbits(tile) | TrackToTrackBits(TrackdirToTrack(td)))) return;

	/* Do not attempt to unreserve out of a signalled tunnel/bridge entrance, as this would unreserve the reservations of another train coming in */
	if (IsTunnelBridgeWithSignalSimulation(tile) && TrackdirExitsTunnelBridge(tile, td) && IsTunnelBridgeSignalSimulationEntranceOnly(tile)) return;

	/* With no joined outlet the surface follower stops at the entrance.
	 * Cancel the attached first block only when its approach was released. */
	const bool has_buried_claim = GetExtraplanarReservations().Claims().contains(consist->index);
	auto release_cancelled_approach = [&](TileIndex approach, Trackdir direction) {
		if (!has_buried_claim) return;
		if (IsBridgeTile(approach)) {
			if (!use_moving_front || !IsTunnelBridgeSignalSimulationExit(approach) ||
					direction != GetTunnelBridgeExitTrackdir(approach) || HasAcrossTunnelBridgeReservation(approach)) return;
		} else {
			if (HasReservedTracks(approach, TrackToTrackBits(TrackdirToTrack(direction)))) return;
			/* A via order may have booked the whole crossing before the
			 * next search failed on the far side. Undo this unentered claim
			 * with its approach, even without an interior signal. */
			const auto &claims = GetExtraplanarReservations().Claims();
			const auto it = claims.find(consist->index);
			if (it == claims.end()) return;
			const auto &path = it->second;
			if (!(path.end != 0 && path.end == path.route.size() && IsBuriedPortalExit(path.route.back())) &&
					!ReservationEndsAtBuriedSignal(consist, approach, direction) && !EndsAtUnenteredVia(consist, path)) return;
		}
		const size_t length = CancellableBuriedApproachLength(consist, approach, direction);
		if (length != 0) GetExtraplanarReservations().ReleaseThrough(consist->index, length);
	};

	if (free_origin_tunnel_bridge) {
		if (!HasReservedTracks(tile, TrackToTrackBits(TrackdirToTrack(td)))) return;
		UnreserveRailTrack(tile, TrackdirToTrack(td));
		release_cancelled_approach(tile, td);
		if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && !IsTunnelBridgePBS(tile)) {
			UpdateSignalsOnSegment(tile, DiagDirection::Invalid, GetTileOwner(tile));
		}
	}

	CFollowTrackRail ft(consist, consist->GetIndirectCompatibleRailTypes());
	while (releasing_buried_exit ? ft.FollowFromUndergroundExit(tile, TrackdirToExitdir(td)) : ft.FollowReservationStep(tile, td, consist)) {
		if (releasing_buried_exit) GetExtraplanarReservations().ForgetJoinedExit(consist->index, tile);
		releasing_buried_exit = false;
		const auto owned = GetExtraplanarReservations().Claims().find(consist->index);
		if (owned != GetExtraplanarReservations().Claims().end() && owned->second.first == 0 && ft.old_tile == owned->second.route.back().tile &&
				!IsTrainOnExtraplanarRail(moving_front) && !moving_front->vehstatus.Test(VehState::Hidden)) {
			GetExtraplanarReservations().ReleaseThrough(consist->index, owned->second.route.size());
		}
		tile = ft.new_tile;
		TrackdirBits bits = ft.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(tile));
		if (bits == TRACKDIR_BIT_NONE || KillFirstBit(bits) != TRACKDIR_BIT_NONE) break;
		td = FindFirstTrackdir(bits);

		if (IsTileType(tile, TileType::TunnelBridge) && !IsTunnelBridgeWithSignalSimulation(tile) &&
				IsTrackAcrossTunnelBridge(tile, TrackdirToTrack(td))) {
			/* Do not clear just the exit when the walk started on the crossing.
			 * Its reservations are held until the tail leaves. */
			if (TrackdirEntersTunnelBridge(tile, td) && !ReleaseUnsignalledCrossing(consist, tile, td)) break;
			free_tile = true;
			continue;
		}

		bool update_signal = false;

		if (IsTileType(tile, TileType::Railway)) {
			if (HasSignalOnTrackdir(tile, td) && !IsPbsSignal(GetSignalType(tile, TrackdirToTrack(td)))) {
			/* Conventional signal along trackdir: remove reservation and stop. */
			UnreserveRailTrack(tile, TrackdirToTrack(td));
			break;
			}
			if (HasPbsSignalOnTrackdir(tile, td)) {
				if (GetSignalStateByTrackdir(tile, td) == SignalState::Red || IsNoEntrySignal(tile, TrackdirToTrack(td))) {
					/* Red PBS signal? Can't be our reservation, would be green then. */
					break;
				} else {
					/* Turn the signal back to red. */
					if (GetSignalType(tile, TrackdirToTrack(td)) == SignalType::Block) {
						update_signal = true;
					} else {
						SetSignalStateByTrackdir(tile, td, SignalState::Red);
					}
					MarkSingleSignalDirty(tile, td);
				}
			} else if (HasSignalOnTrackdir(tile, ReverseTrackdir(td)) && IsOnewaySignal(tile, TrackdirToTrack(td))) {
				break;
			}
		} else if (IsTunnelBridgeWithSignalSimulation(tile) && TrackdirExitsTunnelBridge(tile, td)) {
			TileIndex end = GetOtherTunnelBridgeEnd(tile);
			bool free = TunnelBridgeIsFree(tile, end, consist, TBIFM_ACROSS_ONLY).Succeeded();
			if (!free) break;
		} else if (IsTunnelBridgeWithSignalSimulation(tile) && IsTunnelBridgeSignalSimulationExitOnly(tile) && TrackdirEntersTunnelBridge(tile, td)) {
			break;
		}

		/* Don't free first station/bridge/tunnel if we are on it. */
		if (free_tile || (!(ft.is_station && GetStationIndex(ft.new_tile) == station_id) && !ft.is_tunnel && !ft.is_bridge)) {
			ClearPathReservation(consist, tile, td);
			release_cancelled_approach(tile, td);
		}
		if (update_signal) {
			AddSideToSignalBuffer(tile, TrackdirToExitdir(td), GetTileOwner(tile));
			UpdateSignalsInBuffer();
		}

		free_tile = true;
	}
}

static Train *GetValidCoupleClaimant(const Train *carrier);
static Train *GetClaimedCoupleTarget(const Train *moving);

/** Keep the occupied prefix of this train's claim, including the moving front. */
static bool TryReleaseBuriedReservationForHold(Train *consist)
{
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto claim = claims.find(consist->index);
	if (claim == claims.end()) return false;

	const auto &path = claim->second;
	const auto end = path.route.begin() + path.end;
	const auto nose = FindTrainBuriedStep(consist->GetMovingFront(), path.route.begin() + path.first, end);
	if (nose == end) return false;

	const size_t index = nose - path.route.begin();
	/* A joined surface continuation must be released before dropping the lookahead. */
	if ((consist->lookahead && consist->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach)) ||
			path.joined_exit != INVALID_TILE) {
		FreeTrainTrackReservation(consist);
	}
	return GetExtraplanarReservations().TrimTo(consist->index, index);
}

/** Hold the body and release the forward reservation only after proving the entire path. */
static void HoldWaitingTrainBody(Train *consist, const TrainHoldReservation *before_split = nullptr, const Train *sibling = nullptr)
{
	assert(consist->IsPrimaryVehicle());
	if (consist->flags.Test(VehicleRailFlag::Stuck)) SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
	consist->flags.Reset({VehicleRailFlag::Stuck, VehicleRailFlag::LeavingStation});
	consist->wait_counter = 0;
	consist->cur_speed = 0;
	consist->subspeed = 0;
	const Train *front = consist->GetMovingFront();
	if (IsTrainOnBuriedRail(front)) {
		if (!consist->couple_body_hold) consist->couple_body_hold = TryReleaseBuriedReservationForHold(consist);
		consist->lookahead.reset();
		return;
	}
	consist->lookahead.reset();

	if (!consist->couple_body_hold && !consist->flags.Test(VehicleRailFlag::SameDirDecouplePending)) {
		/* An approaching claimant may have an adjacent reservation. A failed
		 * proof is not a successful release; retry if the path changes. */
		const Train *claimant = GetValidCoupleClaimant(consist);
		if (claimant == nullptr || !claimant->current_order.IsType(OT_GOTO_COUPLE)) {
			consist->couple_body_hold = TryReleaseTrainReservationForHold(consist, before_split, sibling);
		}
	}

	/* Keep every physical body tile held, even if the forward path was ambiguous. */
	for (Train *u = consist->First(); u != nullptr; u = u->Next()) {
		if (u->IsVirtualOrCarried() || !IsValidTile(u->tile) || IsTrainInUndergroundLayer(u) || (u->track & (TRACK_BIT_WORMHOLE | TRACK_BIT_DEPOT)) != TRACK_BIT_NONE) continue;
		const Trackdir td = u->GetVehicleTrackdir();
		if (!IsValidTrackdir(td)) continue;
		const Track track = TrackdirToTrack(td);
		/* Most body tracks are already held. Query available directions only for a missing reservation. */
		if (!HasReservedTracks(u->tile, TrackToTrackBits(track)) && HasTrackdir(GetTileTrackdirBits(u->tile, TransportType::Rail, 0), td)) {
			TryReserveRailTrack(u->tile, track, false);
		}
	}
}

/** A newly active in-place wait must stop before further motion or routing. */
static bool StopForCoupleHold(Train *consist)
{
	if (!IsHoldingForCouple(consist)) return false;
	HoldWaitingTrainBody(consist);
	UpdateWaitCoupleSlot(consist);
	return true;
}

/**
 * Perform pathfinding for a train.
 *
 * @param v The train
 * @param tile The tile the train is about to enter
 * @param enterdir Diagonal direction the train is coming from
 * @param tracks Usable tracks on the new tile
 * @param[out] path_found Whether a path has been found or not.
 * @param do_track_reservation Path reservation is requested
 * @param[out] dest State and destination of the requested path
 * @param[out] final_dest Final tile of the best path found
 * @return The best track the train should follow
 */
static Track DoTrainPathfind(const Train *v, TileIndex tile, DiagDirection enterdir, TrackBits tracks, bool &path_found, bool do_track_reservation, PBSTileInfo *dest, TileIndex *final_dest)
{
	if (final_dest != nullptr) *final_dest = INVALID_TILE;
	return YapfTrainChooseTrack(v, tile, enterdir, tracks, path_found, do_track_reservation, dest, final_dest);
}

/** Tick of the last failed couple target search, per train (see #DoTrainCouplePathfind). */
btree::btree_map<VehicleID, uint64_t> _couple_search_last_fail;

/* Only waiting primaries are indexed. Keep IDs, never pointers, across a
 * split, a sale or a load. The slot index is derived from the saved entries. */
static std::map<VehicleID, CoupleSlotWait> _couple_slot_waits;
static std::map<TraceRestrictSlotID, std::set<VehicleID>> _couple_slot_queues;

bool HasCoupleSlotWaits()
{
	return !_couple_slot_waits.empty();
}

const CoupleSlotWait *GetCoupleSlotWait(VehicleID id)
{
	auto it = _couple_slot_waits.find(id);
	return it == _couple_slot_waits.end() ? nullptr : &it->second;
}

void LeaveCoupleSlotQueue(VehicleID id)
{
	auto it = _couple_slot_waits.find(id);
	if (it == _couple_slot_waits.end()) return;
	auto queue = _couple_slot_queues.find(it->second.slot);
	queue->second.erase(id);
	if (queue->second.empty()) _couple_slot_queues.erase(queue);
	_couple_slot_waits.erase(it);
}

void SetCoupleSlotWait(VehicleID id, CoupleSlotWait wait)
{
	assert(wait.slot != TraceRestrictSlotID::Invalid());
	LeaveCoupleSlotQueue(id);
	_couple_slot_waits.emplace(id, wait);
	_couple_slot_queues[wait.slot].insert(id);
}

void ClearCoupleSearchLastFail()
{
	_couple_search_last_fail.clear();
	_couple_slot_waits.clear();
	_couple_slot_queues.clear();
}

/** A failed couple target search is retried only after this many vehicle ticks.
 *  This must be a vehicle-tick clock, not the date-tick counter: with a day
 *  length factor the date tick advances only once per DayLengthFactor vehicle
 *  ticks, which would stretch the retry interval by that factor. */
constexpr uint64_t COUPLE_FAIL_RETRY_INTERVAL = 60;

/**
 * Whether any consist is currently waiting for a couple. The couple target
 * search walks the entire rail network when no partner is reachable; this
 * cheap pre-check avoids that scan entirely when nobody is waiting at all.
 */
static bool IsHoldingForCouple(const Train *train)
{
	return train->current_order.IsType(OT_WAIT_COUPLE) &&
			(!train->current_order.HasWaitCoupleStation() ||
			(train->last_station_visited == train->current_order.GetWaitCoupleStation() && train->cur_speed == 0 &&
			GetTrainCouplingStation(train) == train->current_order.GetWaitCoupleStation()));
}

/** Own only memberships acquired here; cancelling an order cannot return an unrelated slot. */
void UpdateWaitCoupleSlot(Train *train)
{
	const TraceRestrictSlotID desired = IsHoldingForCouple(train) && !train->vehstatus.Test(VehState::Crashed) ? train->current_order.GetWaitCoupleSlot() : TraceRestrictSlotID::Invalid();
	if (train->wait_couple_acquired_slot != desired) {
		if (auto *old = TraceRestrictSlot::GetIfValid(train->wait_couple_acquired_slot)) old->Vacate(train);
		train->wait_couple_acquired_slot = TraceRestrictSlotID::Invalid();
	}
	if (desired == TraceRestrictSlotID::Invalid() || train->cur_speed != 0) return;
	auto *slot = TraceRestrictSlot::GetIfValid(desired);
	if (slot == nullptr || slot->vehicle_type != VehicleType::Train || !slot->IsUsableByOwner(train->owner) || slot->IsOccupant(train->index)) return;
	if (slot->Occupy(train)) train->wait_couple_acquired_slot = desired;
}

/** A full automatic slot keeps the body stopped, but offers no routing target. */
static bool WaitCoupleSlotReady(const Train *train)
{
	const auto id = train->current_order.GetWaitCoupleSlot();
	if (id == TraceRestrictSlotID::Invalid()) return true;
	const auto *slot = TraceRestrictSlot::GetIfValid(id);
	return slot != nullptr && slot->vehicle_type == VehicleType::Train && slot->IsUsableByOwner(train->owner) && slot->IsOccupant(train->index);
}

static bool HasWaitingCoupleTrain()
{
	/* Only remember a positive witness. Orders and slots may change within the tick. */
	static VehicleID previous = VehicleID::Invalid();
	auto ready = [](const Train *t) {
		return t->IsPrimaryVehicle() && !t->vehstatus.Test(VehState::Crashed) && IsHoldingForCouple(t) && WaitCoupleSlotReady(t);
	};
	const Train *last = Train::GetIfValid(previous);
	if (last != nullptr && ready(last)) return true;
	for (const Train *train : GetCoupleSearchTrains()) {
		if (!ready(train)) continue;
		previous = train->index;
		return true;
	}
	previous = VehicleID::Invalid();
	return false;
}

/** Probe every waiting consist on the first obstructed tile, in stable ID order. */
static Train *FindBlockingCoupleTarget(const Train *v, TileIndex tile, uint32_t &cost)
{
	std::vector<VehicleID> candidates;
	for (const Train *part : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (IsTrainInUndergroundLayer(part) != IsTrainInUndergroundLayer(v)) continue;
		const Train *candidate = part->Primary();
		if (candidate == v->Primary() || !IsHoldingForCouple(candidate) || !WaitCoupleSlotReady(candidate) ||
				!IsTrainCouplingAllowed(v->owner, candidate->owner)) continue;
		candidates.push_back(candidate->index);
	}
	std::sort(candidates.begin(), candidates.end());
	candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

	Train *best = nullptr;
	std::tuple<uint64_t, uint32_t, VehicleID, VehicleID> best_key{};
	for (VehicleID id : candidates) {
		Train *end = nullptr;
		uint32_t probe_cost = 0;
		/* A restricted probe says nothing about other partners. In particular it
		 * must neither consult nor populate the unrestricted search backoff. */
		if (YapfTrainCoupleTrack(v, true, &end, &probe_cost, nullptr, Train::Get(id)) == INVALID_TRACK || end == nullptr) continue;
		const uint64_t penalty = uint64_t(GetCoupleSpeedPreferencePenalty(v, end)) * YAPF_TILE_LENGTH;
		const auto key = std::make_tuple(uint64_t(probe_cost) + penalty, probe_cost, id, end->index);
		if (best != nullptr && key >= best_key) continue;
		best = end;
		best_key = key;
		cost = probe_cost;
	}
	return best;
}

/**
 * Find the track to take when going to couple with another train.
 * @param v The train.
 * @param couple_target Optionally returns the contact-end vehicle of the
 *   waiting train the path leads to.
 * @param couple_cost Optionally returns the path cost of the found route.
 * @return The track to take, or #INVALID_TRACK if no path was found.
 */
static Track DoTrainCouplePathfind(const Train *v, Train **couple_target, uint32_t *couple_cost)
{
	const VehicleID id = v->Primary()->index;
	/* Vehicle ticks, not date ticks: _scaled_tick_counter advances once per
	 * simulation iteration and is restored from the savegame (see afterload). */
	const uint64_t now = _scaled_tick_counter;

	/* Nobody is waiting for a couple anywhere: no target can be found, so do
	 * not walk the whole network to prove it. */
	if (!HasWaitingCoupleTrain()) {
		if (couple_target != nullptr) *couple_target = nullptr;
		if (couple_cost != nullptr) *couple_cost = 0;
		return INVALID_TRACK;
	}

	/* Drop entries for trains that no longer exist. */
	if (_couple_search_last_fail.size() > 128) {
		for (auto i = _couple_search_last_fail.begin(); i != _couple_search_last_fail.end();) {
			if (Train::GetIfValid(i->first) == nullptr) {
				i = _couple_search_last_fail.erase(i);
			} else {
				++i;
			}
		}
	}

	/* A search that found no reachable partner is expensive; retry it only
	 * after an interval instead of every track choice. */
	auto it = _couple_search_last_fail.find(id);
	if (it != _couple_search_last_fail.end()) {
		/* The tick counter is saved/restored with the game, so guard against it
		 * moving backwards relative to a cached timestamp. */
		if (it->second > now) it->second = now;
		else if (now < it->second + COUPLE_FAIL_RETRY_INTERVAL) {
			if (couple_target != nullptr) *couple_target = nullptr;
			if (couple_cost != nullptr) *couple_cost = 0;
			return INVALID_TRACK;
		}
	}

	/* A slot or claim can change before the next reservation attempt.
	 * Only throttle a failed path search, never an empty candidate set. */
	if (!HasPotentialCoupleTarget(v)) {
		if (couple_target != nullptr) *couple_target = nullptr;
		if (couple_cost != nullptr) *couple_cost = 0;
		if (it != _couple_search_last_fail.end()) _couple_search_last_fail.erase(it);
		return INVALID_TRACK;
	}
	const Track ret = YapfTrainCoupleTrack(v, true, couple_target, couple_cost);
	if (ret == INVALID_TRACK) {
		_couple_search_last_fail[id] = now;
	} else {
		_couple_search_last_fail.erase(id);
	}
	return ret;
}

/**
 * Extend a train path as far as possible. Stops on encountering a safe tile,
 * another reservation or a track choice.
 * @param v The train.
 * @param origin The tile from which the reservation have to be extended
 * @param new_tracks [out] Tracks to choose from when encountering a choice
 * @param enterdir [out] The direction from which the choice tile is to be entered
 * @param temporary_slot_state The temporary slot to use (will be activated/deactivated as necessary if it isn't already)
 * @param blocking_tile [out] First occupied platform tile blocking extension, if any.
 * @return INVALID_TILE indicates that the reservation failed.
 */
static PBSTileInfo ExtendTrainReservation(const Train *v, const PBSTileInfo &origin, TrackBits *new_tracks, DiagDirection *enterdir, TraceRestrictSlotTemporaryState &temporary_slot_state, TileIndex *blocking_tile = nullptr, bool repair_detached_bridge = true)
{
	CFollowTrackRail ft(v);

	if (blocking_tile != nullptr) *blocking_tile = INVALID_TILE;

	int extend_steps = 0;
	TileIndex blocked_bridge = INVALID_TILE;
	TileIndex tile = origin.tile;
	Trackdir  cur_td = origin.trackdir;
	while (ft.Follow(tile, cur_td)) {
		extend_steps++;
		if (KillFirstBit(ft.new_td_bits) == TRACKDIR_BIT_NONE) {
			/* Possible signal tile. */
			if (HasOnewaySignalBlockingTrackdir(ft.new_tile, FindFirstTrackdir(ft.new_td_bits))) {
				break;
			}
		}

		if (ft.tiles_skipped == 0 && Rail90DegTurnDisallowedTilesFromTrackdir(ft.old_tile, ft.new_tile, ft.old_td, _settings_game.pf.forbid_90_deg)) {
			ft.new_td_bits &= ~TrackdirCrossesTrackdirs(ft.old_td);
			if (ft.new_td_bits == TRACKDIR_BIT_NONE) {
				break;
			}
		}

		/* A train may only travel along station platform tiles that no foreign
		 * consist stands on. Only platform tiles need this vehicle check: their
		 * reservation is a single ownerless bit, so a decoupled part standing on
		 * the still-reserved platform of its former partner's chain is otherwise
		 * driven straight through after a turnaround re-enters the old chain.
		 * Plain rail tiles keep their attributed per-track reservation and are
		 * already blocked by the reserved-track check further down; scanning
		 * them for vehicles too would misread normal passing situations
		 * (vehicles inside wormholes reporting the entrance tile, brief
		 * crossings) as blocks and gridlock the network. A goto-couple train
		 * additionally stops scanning at its partner: the contact happens
		 * there, tiles past it are not travelled. */
		{
			const TileIndex front_ahead = TileAddByDiagDir(v->GetMovingFront()->tile, ft.exitdir);
			bool foreign = false;
			TileIndex foreign_tile = INVALID_TILE;
			/* A tunnel or bridge interior is jumped exactly like a platform, but those
			 * tiles are not travelled at all: they are virtual for the crossing. A
			 * station lying under a bridge or above a tunnel keeps its own vehicles on
			 * precisely those tiles, and they are not in our way. Only the far end of
			 * the crossing is real track, so start the scan there. */
			const TileIndexDiff step = TileOffsByDiagDir(ft.exitdir);
			const int scan_start = (ft.is_bridge || ft.is_tunnel) ? ft.tiles_skipped + 1 : 1;
			for (int i = scan_start; i <= ft.tiles_skipped + 1; i++) {
				TileIndex t = ft.new_tile - step * (ft.tiles_skipped + 1 - i);
				if (!IsValidTile(t) || !IsRailStationTile(t)) continue;
				const Track track = IsDiagonalRailStationTile(t) ? TrackdirToTrack(FindFirstTrackdir(ft.new_td_bits)) : INVALID_TRACK;
				if (v->current_order.IsType(OT_GOTO_COUPLE) && IsCouplePartnerVehicleTile(v, t, track) && !HasForeignConsistOnTile(v, t, track)) break;
				if (t == front_ahead) {
					/* The just-decoupled partner may straddle the cut onto the
					 * first tile ahead of us; like on the cut tile itself, that
					 * does not stand in our way (see IsDecoupledPartBehindDeparture).
					 * Only exempt when nothing but such a partner is there. */
					bool only_decouple_partner = true;
					for (const Train *w : VehiclesOnTile<VehicleType::Train>(t)) {
						if (IsTrainInUndergroundLayer(w) != IsTrainInUndergroundLayer(v)) continue;
						if (w->Primary() == v->Primary()) continue;
						/* A split flag alone does not exempt a real body ahead. */
						if (!IsDecoupledPartBehindDeparture(v, w)) {
							only_decouple_partner = false;
							break;
						}
					}
					if (only_decouple_partner) continue;
				}
				if (HasForeignConsistOnTile(v, t, track)) {
					foreign = true;
					foreign_tile = t;
					break;
				}
			}
			if (foreign) {
				if (blocking_tile != nullptr) *blocking_tile = foreign_tile;
				break;
			}
		}

		/* Station, depot or waypoint are a possible target. */
		bool target_seen = ft.is_station || (IsTileType(ft.new_tile, TileType::Railway) && !IsPlainRail(ft.new_tile)) ||
				(ft.is_bridge && (GetBridgePlatformByRamp(ft.old_tile) != nullptr || GetBridgeWaypointByRamp(ft.old_tile) != nullptr));
		if (target_seen || KillFirstBit(ft.new_td_bits) != TRACKDIR_BIT_NONE) {
			/* Choice found or possible target encountered.
			 * On finding a possible target, we need to stop and let the pathfinder handle the
			 * remaining path. This is because we don't know if this target is in one of our
			 * orders, so we might cause pathfinding to fail later on if we find a choice.
			 * This failure would cause a bogus call to TryReserveSafePath which might reserve
			 * a wrong path not leading to our next destination. */
			if (HasReservedTracks(ft.new_tile, TrackdirBitsToTrackBits(ft.new_td_bits))) {
				if (!IsCouplePartnerTile(v, ft.new_tile, FindFirstTrack(TrackdirBitsToTrackBits(ft.new_td_bits)))) {
					/* Stop here, like every other order does, and wait.
					 *
					 * A goto-couple train used to be handed the choice instead
					 * of stopping, on the assumption that the holder of this
					 * reservation would turn out to be the partner once the
					 * target search ran. That assumption is what let the
					 * reservation extend past the boundary: the release
					 * (#FreeTrainTrackReservation) walks the very same chain,
					 * so it then cleared track this consist had never
					 * reserved, and the train standing on that track lost the
					 * path it was braking for.
					 *
					 * Stopping costs nothing and is the ordinary behaviour: the
					 * reservation belongs to the other train, so we wait for it
					 * to clear and try again on a later tick, rather than taking
					 * a path that is not ours. */
					break;
				}
			}

			/* If we did skip some tiles, backtrack to the first skipped tile so the pathfinder
			 * actually starts its search at the first unreserved tile. */
			if (ft.is_station && ft.tiles_skipped > 0) {
				auto first = RailPlatformPosition{ft.new_tile, FindFirstTrackdir(ft.new_td_bits)}.Reverse();
				for (int i = 0; i < ft.tiles_skipped; ++i) first = first.Next();
				ft.new_tile = first.tile;
				ft.new_td_bits = TrackdirToTrackdirBits(first.Reverse().td);
			}


			/* Choice found, path valid but not okay. Save info about the choice tile as well. */
			if (new_tracks != nullptr) *new_tracks = TrackdirBitsToTrackBits(ft.new_td_bits);
			if (enterdir != nullptr) *enterdir = ft.exitdir;
			return PBSTileInfo(ft.new_tile, ft.old_td, false);
		}

		tile = ft.new_tile;
		cur_td = FindFirstTrackdir(ft.new_td_bits);

		/* Let the normal route search or its nearest-safe-position fallback
		 * handle connected portals, even when no surface outlet is reachable. */
		if (v->current_order.IsBaseStationOrder() || v->current_order.IsType(OT_GOTO_DEPOT) || v->current_order.IsType(OT_NOTHING)) {
			const auto portal = GetUndergroundApproach(tile, cur_td);
			const auto owned = GetExtraplanarReservations().Claims().find(v->Primary()->index);
			const bool has_entry = portal != INVALID_TILE && owned != GetExtraplanarReservations().Claims().end() && owned->second.first == 0 &&
					owned->second.route.front().tile == portal && TrackdirToExitdir(owned->second.route.front().direction) == TrackdirToExitdir(cur_td);
			if (portal != INVALID_TILE && !has_entry && CanUseUndergroundEntrance(v, portal) && HasExtraplanarRailBeyondPortal(portal)) {
				if (new_tracks != nullptr) *new_tracks = TrackdirBitsToTrackBits(ft.new_td_bits);
				if (enterdir != nullptr) *enterdir = ft.exitdir;
				return PBSTileInfo(tile, ft.old_td, false);
			}
		}
		if (IsSafeWaitingPosition(v, tile, cur_td, true, _settings_game.pf.forbid_90_deg)) {
			PBSWaitingPositionRestrictedSignalState restricted_signal_state;
			bool wp_free = IsWaitingPositionFree(v, tile, cur_td, _settings_game.pf.forbid_90_deg, &restricted_signal_state);
			bool res_ok = wp_free && TryReserveRailTrackdir(v, tile, cur_td);
			if (!res_ok) {
				if (!wp_free && repair_detached_bridge && IsRailBridgeHeadTile(tile) &&
						IsTunnelBridgeSignalSimulationEntranceOnly(tile) && TrackdirEntersTunnelBridge(tile, cur_td) &&
						HasAcrossBridgeReservation(tile)) {
					blocked_bridge = tile;
				}
				break;
			}
			if (!restricted_signal_state.TryAcquireBridgeLane(v)) {
				UnreserveRailTrackdir(tile, cur_td);
				break;
			}
			/* Safe position is all good, path valid and okay. */
			restricted_signal_state.TraceRestrictExecuteResEndSlot(v);
			return PBSTileInfo(tile, cur_td, true);
		}

		if (HasSignals(tile) && IsRestrictedSignal(tile) && HasSignalOnTrack(tile, TrackdirToTrack(cur_td))) {
			const bool front_side = HasSignalOnTrackdir(tile, cur_td);

			TraceRestrictProgramActionsUsedFlags au_flags = TRPAUF_SLOT_ACQUIRE;
			if (front_side) {
				/* Passing through a signal from the front side */
				au_flags |= TRPAUF_WAIT_AT_PBS;
			}

			const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(tile, TrackdirToTrack(cur_td));
			if (prog != nullptr && prog->actions_used_flags & au_flags) {
				TraceRestrictProgramInput input(tile, cur_td, &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
				if (prog->actions_used_flags & TRPAUF_SLOT_ACQUIRE) {
					input.permitted_slot_operations = TRPISP_ACQUIRE_TEMP_STATE;

					if (!temporary_slot_state.IsActive()) {
						/* The temporary slot state needs to be be pushed because permission to use it is granted by TRPISP_ACQUIRE_TEMP_STATE */
						temporary_slot_state.PushToChangeStack();
					}
				}

				TraceRestrictProgramResult out;
				prog->Execute(v, input, out);
				if (front_side && (out.flags & TRPRF_WAIT_AT_PBS)) {
					/* Wait at PBS is set, take this as waiting at the start signal, handle as a reservation failure */
					break;
				}
			}
		}

		if (!TryReserveRailTrackdir(v, tile, cur_td)) {
			break;
		}
	}

	if (ft.err == CFollowTrackRail::ErrorCode::Owner || ft.err == CFollowTrackRail::ErrorCode::NoWay) {
		/* End of line, path valid and okay. */
		return PBSTileInfo(ft.old_tile, ft.old_td, true);
	}

	/* Sorry, can't reserve path, back out. */
	tile = origin.tile;
	cur_td = origin.trackdir;
	TileIndex stopped = ft.old_tile;
	Trackdir  stopped_td = ft.old_td;
	while (tile != stopped || cur_td != stopped_td) {
		if (!ft.Follow(tile, cur_td)) break;

		if (ft.tiles_skipped == 0 && Rail90DegTurnDisallowedTilesFromTrackdir(ft.old_tile, ft.new_tile, ft.old_td, _settings_game.pf.forbid_90_deg)) {
			ft.new_td_bits &= ~TrackdirCrossesTrackdirs(ft.old_td);
			dbg_assert(ft.new_td_bits != TRACKDIR_BIT_NONE);
		}
		dbg_assert(KillFirstBit(ft.new_td_bits) == TRACKDIR_BIT_NONE);

		tile = ft.new_tile;
		cur_td = FindFirstTrackdir(ft.new_td_bits);

		UnreserveRailTrackdir(tile, cur_td);
	}

	if (temporary_slot_state.IsActive()) temporary_slot_state.PopFromChangeStackRevertTemporaryChanges(v->index);

	/* A failed attempt may have joined an otherwise detached entrance to our
	 * approach. Restore the original reservation before checking ownership. */
	if (blocked_bridge != INVALID_TILE && TryClearDetachedRailBridgeReservation(blocked_bridge)) {
		return ExtendTrainReservation(v, origin, new_tracks, enterdir, temporary_slot_state, blocking_tile, false);
	}

	/* Path invalid. */
	return PBSTileInfo();
}

/**
 * Try to reserve any path to a safe tile, ignoring the vehicle's destination.
 * Safe tiles are tiles in front of a signal, depots and station tiles at end of line.
 *
 * @param v The vehicle.
 * @param tile The tile the search should start from.
 * @param td The trackdir the search should start from.
 * @param override_railtype Whether all physically compatible railtypes should be followed.
 * @return True if a path to a safe stopping tile could be reserved.
 */
static bool TryReserveSafeTrack(const Train *v, TileIndex tile, Trackdir td, bool override_railtype)
{
	return YapfTrainFindNearestSafeTile(v, tile, td, override_railtype);
}

const Order *_choose_train_track_saved_current_order = nullptr;

/** This class will save the current order of a vehicle and restore it on destruction. */
class VehicleOrderSaver {
private:
	Train          *v;
	Order          old_order;
	OrderListID    old_list;
	TileIndex      old_dest_tile;
	StationID      old_last_station_visited;
	VehicleOrderID old_index;
	VehicleOrderID old_impl_index;
	VehicleOrderID old_tt_index;
	bool           suppress_implicit_orders;
	bool           clear_saved_order_ptr;
	bool           restored;

public:
	VehicleOrderSaver(Train *_v) :
		v(_v),
		old_order(_v->current_order),
		old_list(_v->orders == nullptr ? OrderListID::Invalid() : _v->orders->index),
		old_dest_tile(_v->dest_tile),
		old_last_station_visited(_v->last_station_visited),
		old_index(_v->cur_real_order_index),
		old_impl_index(_v->cur_implicit_order_index),
		old_tt_index(_v->cur_timetable_order_index),
		suppress_implicit_orders(_v->gv_flags.Test(GroundVehicleFlag::SuppressImplicitOrders)),
		restored(false)
	{
		if (_choose_train_track_saved_current_order == nullptr) {
#if defined(__GNUC__) && (__GNUC__ >= 12)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdangling-pointer"
#endif /* __GNUC__ */
			_choose_train_track_saved_current_order = &(this->old_order);
#if defined(__GNUC__) && (__GNUC__ >= 12)
#pragma GCC diagnostic pop
#endif /* __GNUC__ */

			this->clear_saved_order_ptr = true;
		} else {
			this->clear_saved_order_ptr = false;
		}
	}

	/**
	 * Restore the saved order to the vehicle.
	 */
	void Restore()
	{
		if (this->clear_saved_order_ptr) _choose_train_track_saved_current_order = nullptr;
		this->restored = true;
		/* These snapshots only make sense for the list they came from. */
		if ((this->v->orders == nullptr ? OrderListID::Invalid() : this->v->orders->index) != this->old_list) return;

		this->v->current_order = std::move(this->old_order);
		this->v->dest_tile = this->old_dest_tile;
		this->v->last_station_visited = this->old_last_station_visited;
		this->v->cur_real_order_index = this->old_index;
		this->v->cur_implicit_order_index = this->old_impl_index;
		this->v->cur_timetable_order_index = this->old_tt_index;
		this->v->gv_flags.Set(GroundVehicleFlag::SuppressImplicitOrders, suppress_implicit_orders);
	}

	/**
	 * Restore the saved order to the vehicle, if Restore() has not already been called.
	 */
	~VehicleOrderSaver()
	{
		if (!this->restored) this->Restore();
	}

	/**
	 * Set the current vehicle order to the next order in the order list.
	 * @param skip_first Shall the first (i.e. active) order be skipped?
	 * @return True if a suitable next order could be found.
	 */
	bool SwitchToNextOrder(bool skip_first)
	{
		if (this->v->GetNumOrders() == 0) return false;

		if (skip_first) ++this->v->cur_real_order_index;

		int depth = 0;
		/* Set when this advance skipped over a couple/decouple marker whose
		 * station the train has not reached yet. A depot order directly behind
		 * such a marker is beyond the couple stop: it must not become the
		 * current order here, or the depot gate would open and the look-ahead
		 * would reserve a path into that depot although the train will turn
		 * around / couple long before reaching it. */
		bool skipped_couple_order = false;

		do {
			/* Wrap around. */
			if (this->v->cur_real_order_index >= this->v->GetNumOrders()) this->v->cur_real_order_index = 0;

			Order *order = this->v->GetOrder(this->v->cur_real_order_index);
			dbg_assert(order != nullptr);

			switch (order->GetType()) {
				case OT_GOTO_DEPOT:
					/* A depot order directly behind an unexecuted couple/decouple
					 * stop is not the train's next target: stop the advance with
					 * current_order left on the previous (reached) station order. */
					if (skipped_couple_order) return false;
					/* Skip service in depot orders when the train doesn't need service. */
					if ((order->GetDepotOrderType().Test(OrderDepotTypeFlag::Service)) && !this->v->NeedsServicing()) break;
					[[fallthrough]];
				case OT_GOTO_STATION:
				case OT_GOTO_WAYPOINT:
					this->v->current_order = *order;
					return UpdateOrderDest(this->v, order, 0, true);
				case OT_CONDITIONAL: {
					VehicleOrderID next = ProcessConditionalOrder(order, this->v, PCO_DRY_RUN);
					if (next != INVALID_VEH_ORDER_ID) {
						depth++;
						this->v->cur_real_order_index = next;
						/* Don't increment next, so no break here. */
						continue;
					}
					break;
				}
				default:
					if (!skipped_couple_order && order->IsType(OT_GOTO_COUPLE) && this->v->current_order.IsType(OT_GOTO_WAYPOINT) &&
							!this->v->current_order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse) &&
							!this->v->current_order.ShouldStopAtStation(this->v, this->v->current_order.GetDestination().ToStationID(), true) &&
							ClaimedSurfaceCoupleStation(this->v, *order) != StationID::Invalid()) {
						this->v->current_order = *order;
						this->v->SetDestTile(Train::Get(this->v->couple_target)->tile);
						return true;
					}
					/* Couple/decouple markers are skipped, but remember that the
					 * stop they belong to has not been reached in this advance. */
					if (order->IsType(OT_GOTO_COUPLE) || order->IsType(OT_WAIT_COUPLE) || order->IsType(OT_DECOUPLE)) {
						skipped_couple_order = true;
					}
					break;
			}
			/* Don't increment inside the while because otherwise conditional
			 * orders can lead to an infinite loop. */
			++this->v->cur_real_order_index;
			depth++;
		} while (this->v->cur_real_order_index != this->old_index && depth < this->v->GetNumOrders());

		return false;
	}

	void AdvanceOrdersFromVehiclePosition(ChooseTrainTrackLookAheadState &state)
	{
		/* If the current tile is the destination of the current order and
		 * a reservation was requested, advance to the next order.
		 * Don't advance on a depot order as depots are always safe end points
		 * for a path and no look-ahead is necessary. This also avoids a
		 * problem with depot orders not part of the order list when the
		 * order list itself is empty. */
		Train *v = this->v;
		if (v->current_order.IsType(OT_LEAVESTATION)) {
			this->SwitchToNextOrder(false);
			return;
		}
		if (v->current_order.IsAnyLoadingType()) {
			SetBit(state.flags, CTTLASF_STOP_FOUND);
			this->SwitchToNextOrder(true);
			return;
		}
		if (v->current_order.IsType(OT_GOTO_DEPOT)) return;

		Train *moving_front = v->GetMovingFront();
		if (v->current_order.IsBaseStationOrder() ?
				RailPlatformPosition{moving_front->tile, moving_front->GetVehicleTrackdir()}.IsPlatform() &&
						v->current_order.GetDestination() == GetStationIndex(moving_front->tile) :
				moving_front->tile == v->dest_tile) {
			if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && v->current_order.IsBaseStationOrder()) {
				if (v->current_order.ShouldStopAtStation(v, v->current_order.GetDestination().ToStationID(), v->current_order.IsType(OT_GOTO_WAYPOINT))) {
					SetBit(state.flags, CTTLASF_STOP_FOUND);
					v->last_station_visited = v->current_order.GetDestination().ToStationID();
				}
			}
			if (v->current_order.IsType(OT_WAITING)) SetBit(state.flags, CTTLASF_STOP_FOUND);
			this->SwitchToNextOrder(true);
			return;
		}
	}

	bool IsSearchingCurrentOrder() const
	{
		return this->old_index == this->v->cur_real_order_index && this->old_order.GetType() == this->v->current_order.GetType() &&
				this->old_order.GetDestination() == this->v->current_order.GetDestination();
	}

	void AdvanceOrdersFromLookahead(ChooseTrainTrackLookAheadState &state)
	{
		TrainReservationLookAhead *lookahead = this->v->lookahead.get();
		if (lookahead == nullptr) return;

		/* For a goto-couple order the train couples at the platform of its
		 * claimed partner; reserve up to that station and stop there, exactly
		 * like a train stopping at a station on a goto-station order. */
		StationID couple_station = StationID::Invalid();
		if (this->v->current_order.IsType(OT_GOTO_COUPLE)) {
			const Train *ct = Train::GetIfValid(this->v->couple_target);
			if (ct != nullptr && IsRailStationTile(ct->tile)) {
				couple_station = GetStationIndex(ct->tile);
			}
		}

		for (size_t i = state.order_items_start; i < lookahead->items.size(); i++) {
			const TrainReservationLookAheadItem &item = lookahead->items[i];
			switch (item.type) {
				case TRLIT_STATION: {
					/* Bridge signals can advertise the deck before it is reserved. */
					if (item.data_aux == LOOKAHEAD_BRIDGE_PLATFORM && (item.end > lookahead->reservation_end_position ||
							item.end <= lookahead->current_position)) break;
					const StationID st = static_cast<StationID>(item.data_id);
					if (this->v->current_order.IsBaseStationOrder()) {
						/* we've already seen this station in the lookahead, advance current order */
						if (this->v->current_order.ShouldStopAtStation(this->v, st, Waypoint::GetIfValid(st) != nullptr)) {
							SetBit(state.flags, CTTLASF_STOP_FOUND);
							this->v->last_station_visited = st;
						} else if (this->v->current_order.IsType(OT_GOTO_WAYPOINT) && this->v->current_order.GetDestination() == st && this->v->current_order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) {
							if (!HasBit(state.flags, CTTLASF_REVERSE_FOUND)) {
								SetBit(state.flags, CTTLASF_REVERSE_FOUND);
								state.reverse_dest = st;
								if (this->v->current_order.IsWaitTimetabled()) {
									this->v->last_station_visited = st;
									SetBit(state.flags, CTTLASF_STOP_FOUND);
								}
							}
						}
						if (this->v->current_order.GetDestination() == st) {
							this->SwitchToNextOrder(true);
						}
					}
					break;
				}

				default:
					break;
			}
		}

		/* A goto-couple order has exactly one stop target (its partner's
		 * platform), so detect it across the whole lookahead, not just from
		 * order_items_start: the reservation may be rebuilt after the train
		 * was held at a signal, which can put the station item at an index
		 * the watermark has already passed. */
		if (this->v->current_order.IsType(OT_GOTO_COUPLE) && couple_station != StationID::Invalid() && !HasBit(state.flags, CTTLASF_STOP_FOUND)) {
			for (const TrainReservationLookAheadItem &item : lookahead->items) {
				if (item.type == TRLIT_STATION && static_cast<StationID>(item.data_id) == couple_station) {
					SetBit(state.flags, CTTLASF_STOP_FOUND);
					break;
				}
			}
		}

		state.order_items_start = (uint)lookahead->items.size();
	}
};

static bool HasSignalBrakingDistance(const TrainDecelerationStats &stats, int speed, int delta_z, int distance)
{
	delta_z += delta_z >> 2; // Slightly overestimate slope changes to compensate for non-uniform descents
	return GetRealisticBrakingDistanceForSpeed(stats, speed, 0, delta_z) <= distance;
}

static bool IsReservationLookAheadLongEnough(const Train *v, const ChooseTrainTrackLookAheadState &lookahead_state,
		const TrainReservationLookAhead *lookahead)
{
	if (!v->UsingRealisticBraking() || lookahead == nullptr) return true;

	if (v->current_order.IsAnyLoadingType() || v->current_order.IsType(OT_WAITING)) return true;

	/* A part that has just decoupled is still standing in the station it
	 * decoupled at. Long reserving here would make it hold the block beyond
	 * the station, on the side it came from, while it is only about to start
	 * loading there. Loading itself already blocks long reserving (above);
	 * this closes the window between the decouple and the start of loading.
	 * The flag is cleared once the train leaves the station. */
	if (v->flags.Test(VehicleRailFlag::JustDecoupled)) return true;

	if (HasBit(lookahead_state.flags, CTTLASF_STOP_FOUND) || lookahead->flags.Test(TrainReservationLookAheadFlag::DepotEnd)) return true;

	if (v->reverse_distance >= 1) {
		if (lookahead->reservation_end_position >= lookahead->current_position + v->reverse_distance - 1) return true;
	}

	if (lookahead->lookahead_end_position <= lookahead->reservation_end_position && _settings_game.vehicle.realistic_braking_aspect_limited == TRBALM_ON &&
			lookahead->reservation_end_position > lookahead->current_position + 24) {
		/* The bridge may be clear to its far ramp, with a visible green exit,
		 * while the actual PBS reservation ends inside the bridge. Once the
		 * train needs braking room, let the normal exit transaction try to
		 * extend it. The signal sighting limit still governs the new path. */
		const auto &ahead = *lookahead;
		const Train *front = v->GetMovingFront();
		if (lookahead != v->lookahead.get() || ahead.lookahead_end_position != ahead.reservation_end_position || front->track != TRACK_BIT_WORMHOLE ||
				front->tile != ahead.reservation_end_tile || !IsBridgeTile(front->tile) ||
				!ahead.flags.Test(TrainReservationLookAheadFlag::TunnelBridgeExitFree)) return true;
		const TileIndex exit = GetOtherBridgeEnd(front->tile);
		if (!IsTunnelBridgeSignalSimulationExit(exit) || !IsTunnelBridgeEffectivelyPBS(exit) ||
				HasAcrossTunnelBridgeReservation(exit) || GetTunnelBridgeExitSignalState(exit) != SignalState::Green ||
				HasReservationBrakingRoom(v, ReservationRetryMargin(v))) return true;
	}

	TrainDecelerationStats stats(v, lookahead->cached_zpos);

	bool found_signal = false;
	int signal_speed = 0;
	int signal_position = 0;
	int signal_z = 0;
	bool signal_limited_lookahead_check = false;

	for (const TrainReservationLookAheadItem &item : lookahead->items) {
		if (item.type == TRLIT_REVERSE) {
			if (lookahead->reservation_end_position >= item.start + v->gcache.cached_total_length) return true;
		}
		if (item.type == TRLIT_STATION && HasBit(lookahead_state.flags, CTTLASF_REVERSE_FOUND) && lookahead_state.reverse_dest == item.data_id) {
			if (lookahead->reservation_end_position >= item.start + v->gcache.cached_total_length) return true;
		}

		if (found_signal) {
			if (item.type == TRLIT_TRACK_SPEED || item.type == TRLIT_SPEED_RESTRICTION || item.type == TRLIT_CURVE_SPEED) {
				if (item.data_id > 0) LimitSpeedFromLookAhead(signal_speed, stats, signal_position, item.start, item.data_id, item.z_pos - stats.z_pos);
			}
		} else if (item.type == TRLIT_SIGNAL && item.start > lookahead->current_position + 24) {
			signal_speed = std::min<int>(item.data_id > 0 ? item.data_id : UINT16_MAX, v->vcache.cached_max_speed);
			signal_position = item.start;
			signal_z = item.z_pos;
			found_signal = true;
		}

		if (item.type == TRLIT_SIGNAL && _settings_game.vehicle.realistic_braking_aspect_limited == TRBALM_ON && item.start <= lookahead->current_position + 24) {
			if (HasBit(item.data_aux, TRSLAI_NO_ASPECT_INC) || HasBit(item.data_aux, TRSLAI_NEXT_ONLY) || HasBit(item.data_aux, TRSLAI_COMBINED_SHUNT)) {
				signal_limited_lookahead_check = true;
			}
		}
	}

	if (signal_limited_lookahead_check) {
		/* Do not unnecessarily extend the reservation when passing a signal within the reservation which could not display an aspect
		 * beyond the current end of the reservation, e.g. banner repeaters and shunt signals */
		if (AdvanceTrainReservationLookaheadEnd(*lookahead, lookahead->current_position + 24, v->IsInDepot()) <= lookahead->reservation_end_position &&
				lookahead->reservation_end_position > lookahead->current_position + 24) {
			return true;
		}
	}

	return found_signal && HasSignalBrakingDistance(stats, signal_speed, lookahead->reservation_end_z - signal_z,
			lookahead->reservation_end_position - signal_position);
}

static bool LookaheadWithinCurrentTunnelBridge(const Train *t)
{
	return t->lookahead->current_position >= t->lookahead->reservation_end_position - ((int)TILE_SIZE * t->lookahead->tunnel_bridge_reserved_tiles) && !t->lookahead->flags.Test(TrainReservationLookAheadFlag::TunnelBridgeExitFree);
}

static bool HasLongReservePbsSignalOnTrackdir(Train *consist, TileIndex tile, Trackdir trackdir, bool default_value, uint16_t lookahead_state_flags)
{
	if (HasPbsSignalOnTrackdir(tile, trackdir)) {
		if (IsNoEntrySignal(tile, TrackdirToTrack(trackdir))) return false;
		if (IsRestrictedSignal(tile)) {
			const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(tile, TrackdirToTrack(trackdir));
			if (prog != nullptr && prog->actions_used_flags & TRPAUF_LONG_RESERVE) {
				TraceRestrictProgramResult out;
				if (default_value) out.flags |= TRPRF_LONG_RESERVE;
				TraceRestrictProgramInput input(tile, trackdir, &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
				if (HasBit(lookahead_state_flags, CTTLASF_STOP_FOUND)) input.input_flags.Set(TraceRestrictProgramInputFlag::PassedStop);
				prog->Execute(consist, input, out);
				return (out.flags & TRPRF_LONG_RESERVE);
			}
		}
		return default_value;
	}

	return false;
}

static TileIndex CheckLongReservePbsTunnelBridgeOnTrackdir(Train *v, TileIndex tile, Trackdir trackdir, bool restricted_only = false)
{
	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && IsTunnelBridgeSignalSimulationEntranceTile(tile) && TrackdirEntersTunnelBridge(tile, trackdir)) {
		TileIndex end = GetOtherTunnelBridgeEnd(tile);
		if (restricted_only && !IsTunnelBridgeRestrictedSignal(end)) return INVALID_TILE;
		int raw_free_tiles;
		if (v->lookahead != nullptr && v->lookahead->reservation_end_tile == tile && v->lookahead->reservation_end_trackdir == trackdir) {
			if (v->lookahead->flags.Test(TrainReservationLookAheadFlag::TunnelBridgeExitFree)) {
				raw_free_tiles = INT_MAX;
			} else {
				raw_free_tiles = GetAvailableFreeTilesInSignalledTunnelBridgeWithStartOffset(tile, end, v->lookahead->tunnel_bridge_reserved_tiles + 1);
				ApplyAvailableFreeTunnelBridgeTiles(v->lookahead.get(), raw_free_tiles, tile, end);
				FlushDeferredDetermineCombineNormalShuntMode(v);
				SetTrainReservationLookaheadEnd(v);
			}
		} else {
			raw_free_tiles = GetAvailableFreeTilesInSignalledTunnelBridge(tile, end, tile);
		}
		if (!HasAcrossTunnelBridgeReservation(end) && raw_free_tiles == INT_MAX) {
			return end;
		}
	}
	return INVALID_TILE;
}

bool _long_reserve_disabled = false;

/** Project only the committed part of a single crossing. The native preview
 * may end immediately before the entrance, or the front may already be in
 * the tunnel. Use the same indication budget and braking test as surface
 * rail without publishing a synthetic reservation or changing the speed. */
static std::optional<bool> BuriedLongReserveDecision(const Train *train, const auto &path, size_t first, bool passed_signal)
{
	if (first < path.first || first >= path.end || !path.shared.empty()) return std::nullopt;
	TrainReservationLookAhead view{};
	if (train->lookahead) {
		if (!LookAheadJoinsBuriedEntry(*train->lookahead, path.route[first])) return std::nullopt;
		view = *train->lookahead;
	} else {
		const auto *front = train->GetMovingFront();
		const auto &here = path.route[first];
		if (!IsTrainOnBuriedRail(front) || here.direction != front->GetVehicleTrackdir() ||
				!here.MatchesPosition(TileVirtXY(front->x_pos, front->y_pos), front->z_pos)) return std::nullopt;
		view.cached_zpos = front->z_pos;
		view.reservation_end_position = BuriedTrackMargin(front, here) - ExtraplanarTrackLength(here);
		/* Without a native preview, start with the same last indication as
		 * the braking and exit previews. It can still cover the next block
		 * after leaving the signal tile, but cannot cross a gap in the route. */
		if (_settings_game.vehicle.realistic_braking_aspect_limited == TRBALM_ON && _extra_aspects != 0) {
			AddPreviousBuriedSignal(view, path.route.data(), &here, view.reservation_end_position);
		}
	}

	bool added_signal = false;
	for (size_t i = first; i < path.end; ++i) {
		const auto &step = path.route[i];
		if (i != first && !ContinuesExtraplanarRoute(path.route[i - 1], step)) return std::nullopt;
		const auto *rail = FindExtraplanarRailPiece(step);
		if (rail == nullptr) {
			if (!IsBuriedPortal(step)) return std::nullopt;
		} else {
			if (rail->HasFacility() || BuriedProgramFacing(step) != nullptr) return std::nullopt;
			if (const auto style = BuriedSignalStyle(step)) {
				if (IsBuriedPortal(step)) return std::nullopt;
				added_signal = true;
				AddBuriedLookAheadSignal(view, step, view.reservation_end_position, *style);
			}
			const auto type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail->label));
			if (type != INVALID_RAILTYPE && GetRailTypeInfo(type)->max_speed != 0) {
				view.AddTrackSpeedLimit(GetRailTypeInfo(type)->max_speed, 0, ExtraplanarTrackLength(step), step.entry_level * TILE_HEIGHT);
			}
		}
		view.reservation_end_position += ExtraplanarTrackLength(step);
		view.reservation_end_z = step.exit_level * TILE_HEIGHT;
	}
	/* A head just passed may have dropped out of the native item list.
	 * Its existing authority continues through plain track, never through
	 * another signal without a fresh aspect check. */
	if (passed_signal && !added_signal && train->lookahead && train->lookahead->lookahead_end_position > train->lookahead->reservation_end_position) {
		view.lookahead_end_position = view.reservation_end_position + 1;
	} else {
		view.lookahead_end_position = AdvanceTrainReservationLookaheadEnd(view, view.current_position, train->IsInDepot());
	}
	return !IsReservationLookAheadLongEnough(train, {}, &view);
}

/** The caller has a normal request for one block. Further blocks are
 * separate PBS transactions. A red head or an occupied section must
 * leave the already acquired prefix intact. Re-read after each attempt:
 * an automatic yield decision may replace the route. */
static bool ExtendBuriedSignalBlocks(Train *train)
{
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto initial = claims.find(train->index);
	if (initial == claims.end() || initial->second.end >= initial->second.route.size()) return false;
	size_t end = initial->second.end;
	const size_t limit = initial->second.route.size();
	auto signal = initial->second.route[end];
	const bool follow = train->UsingRealisticBraking() && train->cur_speed != 0 && train->reverse_distance == 0 &&
			_settings_game.pf.path_backoff_interval != 255 && !_long_reserve_disabled &&
			!train->flags.Any({VehicleRailFlag::Stuck, VehicleRailFlag::Reversing}) &&
			(train->current_order.IsType(OT_NOTHING) || train->current_order.IsType(OT_GOTO_DEPOT) || train->current_order.IsBaseStationOrder()) &&
			!IsBuriedPortal(signal) && BuriedSignalStyle(signal) && BuriedProgramFacing(signal) == nullptr;
	if (!ExtendBuriedAutoYieldReservation(train)) return false;
	if (!follow) return true;
	for (;;) {
		const auto found = claims.find(train->index);
		if (found == claims.end()) break;
		const auto &path = found->second;
		if (end < path.first || end >= path.end || path.end >= limit || !EndsBeforeBuriedSignal(path)) break;
		const auto &start = path.route[end];
		const auto &stop = path.route[path.end];
		if (start.tile != signal.tile || start.entry_level != signal.entry_level || start.exit_level != signal.exit_level ||
				start.direction != signal.direction || IsBuriedPortal(stop) || BuriedProgramFacing(stop) != nullptr ||
				!stop.Continues(path.route[path.end - 1])) break;
		size_t first;
		if (train->lookahead) {
			const auto &ahead = *train->lookahead;
			const auto entry = FindBuriedSignalApproach(train, path, ahead.reservation_end_tile, ahead.reservation_end_trackdir);
			if (!entry) break;
			first = *entry;
		} else {
			const auto here = FindTrainBuriedStep(train->GetMovingFront(), path.route.begin() + path.first, path.route.begin() + path.end);
			first = here - path.route.begin();
		}
		if (!BuriedLongReserveDecision(train, path, first).value_or(false)) break;
		end = path.end;
		signal = stop;
		if (!ExtendBuriedAutoYieldReservation(train)) break;
	}
	return true;
}

static bool ShouldExtendBuriedApproach(const Train *train, const auto &path, size_t entry, bool passed_signal)
{
	const auto &ahead = *train->lookahead;
	if (ApproachingBuriedSignal(train, path)) return true;
	if (ahead.reservation_end_position - ahead.current_position < 24 &&
			BuriedLongReserveSighting(train, path, entry, 24)) return true;

	if (!passed_signal && std::ranges::none_of(ahead.items, [&](const auto &item) {
			const int distance = item.start - ahead.current_position;
			return item.type == TRLIT_SIGNAL && distance >= 0 && distance <= 24;
		})) return false;
	return BuriedLongReserveDecision(train, path, entry, passed_signal).value_or(false);
}

static constexpr int SIGNAL_RETRY_SPACING = TILE_SIZE / 4;

/** An ordinary long-reserve request can lose the race with a clearing
 * tail. Keep the next sighting, but also give this indication a bounded
 * retry while the driver can still see it. Do not extend sight or grant
 * any track here. The next attempt uses the same PBS and order checks. */
static void ScheduleVisibleSignalRetry(Train *train, TileIndex origin, Trackdir td)
{
	auto *ahead = train->lookahead.get();
	if (ahead == nullptr || train->cur_speed == 0 || !train->UsingRealisticBraking() ||
			_settings_game.vehicle.realistic_braking_aspect_limited != TRBALM_ON || _extra_aspects == 0 ||
			_settings_game.pf.path_backoff_interval == 255 ||
			ahead->reservation_end_tile != origin || ahead->reservation_end_trackdir != td ||
			ahead->lookahead_end_position <= ahead->reservation_end_position) return;

	for (const auto &item : ahead->items) {
		const int distance = item.start - ahead->current_position;
		if (distance > 24) break;
		if (item.type != TRLIT_SIGNAL || distance <= 0 || HasBit(item.data_aux, TRSLAI_NO_ASPECT_INC) ||
				HasBit(item.data_aux, TRSLAI_NEXT_ONLY) || HasBit(item.data_aux, TRSLAI_COMBINED_SHUNT)) continue;
		ahead->SetNextExtendPositionIfUnset();
		const int retry = ahead->current_position + std::min(distance, SIGNAL_RETRY_SPACING);
		if (ahead->next_extend_position <= ahead->current_position || retry < ahead->next_extend_position) {
			ahead->next_extend_position = retry;
		}
		return;
	}
}

static void TryLongReserveChooseTrainTrack(Train *v, TileIndex tile, Trackdir td, bool force_res, ChooseTrainTrackLookAheadState lookahead_state, bool passed_signal = false)
{
	if (_long_reserve_disabled) return;

	/* The booked approach to a buried exit also provides braking room. Once
	 * native PBS has reached a safe surface boundary, use that room before
	 * extending into another surface signal block. */
	bool buried_exit_has_room = !passed_signal && v->UsingRealisticBraking() && v->lookahead &&
			v->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach) &&
			HasReservationBrakingRoom(v, ReservationRetryMargin(v));
	if (buried_exit_has_room) {
		/* At a signal sighting, let the native test consider braking from
		 * the next signal. Enough room from the nose alone does not prove
		 * that this indication will last until the next one is visible. */
		for (const auto &item : v->lookahead->items) {
			const int distance = item.start - v->lookahead->current_position;
			if (distance > 24) break;
			if (distance >= 0 && item.type == TRLIT_SIGNAL) {
				buried_exit_has_room = false;
				break;
			}
		}
	}
	const bool long_enough = buried_exit_has_room || IsReservationLookAheadLongEnough(v, lookahead_state, v->lookahead.get());

	// We reserved up to a unoccupied signalled tunnel/bridge, reserve past it as well. recursion
	TileIndex exit_tile = CheckLongReservePbsTunnelBridgeOnTrackdir(v, tile, td, long_enough);
	if (exit_tile != INVALID_TILE) {
		CFollowTrackRail ft(v);
		Trackdir exit_td = GetTunnelBridgeExitTrackdir(exit_tile);
		const TraceRestrictProgram *prog = IsTunnelBridgeRestrictedSignal(exit_tile) ?
				GetExistingTraceRestrictProgram(exit_tile, TrackdirToTrack(exit_td)) : nullptr;
		auto allow_long_reserve = [&]() -> bool {
			if (prog == nullptr || !(prog->actions_used_flags & TRPAUF_LONG_RESERVE)) return !long_enough;
			TraceRestrictProgramResult out;
			if (!long_enough) out.flags |= TRPRF_LONG_RESERVE;
			TraceRestrictProgramInput input(exit_tile, exit_td, nullptr, nullptr);
			if (HasBit(lookahead_state.flags, CTTLASF_STOP_FOUND)) input.input_flags.Set(TraceRestrictProgramInputFlag::PassedStop);
			prog->Execute(v, input, out);
			return (out.flags & TRPRF_LONG_RESERVE) != 0;
		};
		if (ft.Follow(exit_tile, exit_td)) {
			const TrackBits reserved_bits = GetReservedTrackbits(ft.new_tile);
			if ((ft.new_td_bits & TrackBitsToTrackdirBits(reserved_bits)) == TRACKDIR_BIT_NONE) {
				/* next tile is not reserved */

				/* Check permission before attempting slot acquisition. */
				if (!allow_long_reserve()) return;
				if (prog != nullptr && prog->actions_used_flags & (TRPAUF_WAIT_AT_PBS | TRPAUF_SLOT_ACQUIRE | TRPAUF_REVERSE_AT)) {
					TraceRestrictProgramResult out;
					TraceRestrictProgramInput input(exit_tile, exit_td, nullptr, nullptr);
					input.permitted_slot_operations = TRPISP_ACQUIRE;
					prog->Execute(v, input, out);
					if (out.flags & (TRPRF_WAIT_AT_PBS | TRPRF_REVERSE_AT)) return;
				}

				const SignalState orig_exit_state = GetTunnelBridgeExitSignalState(exit_tile);

				/* reserve exit to make contiguous reservation */
				if (IsBridge(exit_tile)) {
					TryReserveRailBridgeHead(exit_tile, FindFirstTrack(GetAcrossTunnelBridgeTrackBits(exit_tile)));
				} else {
					SetTunnelReservation(exit_tile, true);
				}
				if (orig_exit_state == SignalState::Red && _extra_aspects > 0) {
					SetTunnelBridgeExitSignalAspect(exit_tile, 0);
					UpdateAspectDeferredWithVehicleTunnelBridgeExit(v, exit_tile, GetTunnelBridgeExitTrackdir(exit_tile));
				}
				SetTunnelBridgeExitSignalState(exit_tile, SignalState::Green);

				ChooseTrainTrack(v, ft.new_tile, ft.exitdir, TrackdirBitsToTrackBits(ft.new_td_bits), CTTF_NO_LOOKAHEAD_VALIDATE | (force_res ? CTTF_FORCE_RES : CTTF_NONE), lookahead_state);
				FlushDeferredDetermineCombineNormalShuntMode(v);

				if (reserved_bits == GetReservedTrackbits(ft.new_tile)) {
					/* next tile is still not reserved, so unreserve exit and restore signal state */
					if (IsBridge(exit_tile)) {
						UnreserveRailBridgeHeadTrack(exit_tile, FindFirstTrack(GetAcrossTunnelBridgeTrackBits(exit_tile)));
					} else {
						SetTunnelReservation(exit_tile, false);
					}
					SetTunnelBridgeExitSignalState(exit_tile, orig_exit_state);
				} else {
					if (orig_exit_state == SignalState::Green && _extra_aspects > 0) {
						SetTunnelBridgeExitSignalAspect(exit_tile, 0);
						UpdateAspectDeferred(exit_tile, GetTunnelBridgeExitTrackdir(exit_tile));
					}
					MarkTileDirtyByTile(exit_tile, VMDF_NOT_MAP_MODE);
				}
			}
		} else if (!long_enough && IsBridge(tile) && GetUndergroundApproach(exit_tile, exit_td) != INVALID_TILE &&
				v->reverse_distance == 0 && !v->flags.Test(VehicleRailFlag::Reversing)) {
			/* The nose can still be on a preceding bridge when braking starts.
			 * Require the exact directed PBS endpoint and its owner before
			 * extending an empty bridge to the adjacent underground block. */
			Train *front = v->GetMovingFront();
			const bool approaching = front->tile != tile || !(front->track & TRACK_BIT_WORMHOLE);
			if (approaching && (!v->lookahead || v->lookahead->reservation_end_tile != tile ||
					v->lookahead->reservation_end_trackdir != td || !v->lookahead->flags.Test(TrainReservationLookAheadFlag::TunnelBridgeExitFree) ||
					HasBit(lookahead_state.flags, CTTLASF_STOP_FOUND) || prog != nullptr || IsTunnelBridgeRestrictedSignal(tile) ||
					!HasAcrossTunnelBridgeReservation(tile) || GetTrainForReservation(tile, TrackdirToTrack(td)) != v)) return;
			if (!allow_long_reserve()) return;
			/* Leave reversing programs and their slot effects to actual passage. */
			if (prog != nullptr && prog->actions_used_flags & TRPAUF_REVERSE_AT) return;
			if (CheckTrainStayInWormHolePathReserve(v, front, exit_tile, approaching)) FillTrainReservationLookAhead(v);
		}
		return;
	}

	/* A native preview can stop at the entrance to a booked crossing.
	 * Respond to a preceding indication or a close, facing signal at the
	 * actual end of the reservation. A portal alone is not a signal. */
	if (!long_enough && v->lookahead && !HasBit(lookahead_state.flags, CTTLASF_STOP_FOUND) &&
			v->lookahead->reservation_end_tile == tile && v->lookahead->reservation_end_trackdir == td &&
			v->reverse_distance == 0 && !v->flags.Test(VehicleRailFlag::Reversing) && HasAnyExtraplanarPortals()) {
		const auto claim = GetExtraplanarReservations().Claims().find(v->index);
		if (claim != GetExtraplanarReservations().Claims().end()) {
			const auto &path = claim->second;
			const auto entry = FindBuriedSignalApproach(v, path, tile, td);
			if (entry && ShouldExtendBuriedApproach(v, path, *entry, passed_signal)) {
				/* The last entrance may follow a different, still occupied
				 * crossing. Only extend from a proven, directed approach. */
				const Train *front = v->GetMovingFront();
				if (IsTrainOnBuriedRail(front)) {
					const auto end = path.route.begin() + path.end;
					const auto here = FindTrainBuriedStep(front, path.route.begin() + path.first, end);
					const auto exit = FindExtraplanarSurfaceExit(path.route, here, end);
					if (exit == end || !BuriedReservationReachesLookAhead(v, exit->tile)) return;
				} else if (!TrainReservationPassesThroughTrackdir(v, tile, td)) {
					return;
				}

				if (path.end == path.route.size()) {
					const auto &exit = path.route.back();
					CFollowTrackRail ft(v);
					if (ft.FollowFromUndergroundExit(exit.tile, TrackdirToExitdir(exit.direction)) && HasExactlyOneBit(ft.new_td_bits) &&
							HasLongReservePbsSignalOnTrackdir(v, ft.new_tile, FindFirstTrackdir(ft.new_td_bits), true, lookahead_state.flags)) {
						if (ReserveBuriedPortalExitSignal(v->index, exit, true)) {
							FillTrainReservationLookAhead(v);
						} else if (!IsRestrictedSignal(ft.new_tile)) {
							ScheduleVisibleSignalRetry(v, tile, td);
						}
					}
					return;
				}
				if (!IsBuriedPortal(path.route[path.end]) && BuriedProgramFacing(path.route[path.end]) == nullptr) {
					if (ExtendBuriedSignalBlocks(v)) {
						FillTrainReservationLookAhead(v);
					} else {
						ScheduleVisibleSignalRetry(v, tile, td);
					}
					return;
				}
			}
		}
	}

	/* A converted simulated tunnel with a clear, single signal block can
	 * extend at the same approach as the native tunnel. Use only a committed
	 * underground prefix and let ExtendAtSignal book the outlet and its slot
	 * together with the surface reservation. */
	if (!long_enough && v->lookahead != nullptr && v->cur_speed > 0 &&
			v->lookahead->reservation_end_position <= v->lookahead->current_position + 24 &&
			!v->GetMovingFront()->vehstatus.Test(VehState::Hidden)) {
		const auto claim = GetExtraplanarReservations().Claims().find(v->index);
		if (claim != GetExtraplanarReservations().Claims().end()) {
			const auto &path = claim->second;
			if (path.end + 1 == path.route.size() && path.end > path.first &&
					GetBuriedLegacySignal(path.route.back()) == BuriedLegacySignal::PbsOutlet &&
					GetBuriedLegacySignal(path.route[path.first]) != BuriedLegacySignal::None &&
					MatchesBuriedEntrance(path.route[path.first], GetUndergroundApproach(tile, td), td) &&
					TrainReservationPassesThroughTrackdir(v, tile, td) &&
					std::none_of(path.route.begin() + path.first + 1, path.route.end() - 1, [](const auto &step) {
						return BuriedSignalStyle(step).has_value();
					})) {
				if (GetExtraplanarReservations().ExtendAtSignal(v->index)) FillTrainReservationLookAhead(v);
				return;
			}
		}
	}

	CFollowTrackRail ft(v);
	if (ft.Follow(tile, td) && HasLongReservePbsSignalOnTrackdir(v, ft.new_tile, FindFirstTrackdir(ft.new_td_bits), !long_enough, lookahead_state.flags)) {
		/* We reserved up to a LR signal, reserve past it as well. recursion */
		const auto result = ChooseTrainTrack(v, ft.new_tile, ft.exitdir, TrackdirBitsToTrackBits(ft.new_td_bits), CTTF_NO_LOOKAHEAD_VALIDATE | (force_res ? CTTF_FORCE_RES : CTTF_NONE), lookahead_state);
		if (!long_enough && !(result.ctt_flags & (CTTRF_RESERVATION_MADE | CTTRF_REVERSE_AT_SIGNAL)) && !IsRestrictedSignal(ft.new_tile)) {
			ScheduleVisibleSignalRetry(v, tile, td);
		}
	}
}

static void TryLongReserveChooseTrainTrackFromReservationEnd(Train *v, bool no_reserve_vehicle_tile, bool passed_signal)
{
	/* EndLoading leaves OT_LEAVESTATION until TrainLocoHandler resolves the
	 * next order and checks the departure direction. Lookahead refreshes may
	 * run in between; they must not extend the old forward reservation. Keep
	 * existing body/braking protection, including while a moving train brakes
	 * for reversal. ReverseTrainDirection reserves again after turning. */
	if (v->flags.Test(VehicleRailFlag::SameDirDecouplePending) || IsHoldingForCouple(v)) return;
	if (v->cur_speed == 0 && (v->current_order.IsType(OT_LEAVESTATION) || v->flags.Test(VehicleRailFlag::Reversing))) return;

	ClearLookAheadIfInvalid(v);

	PBSTileInfo origin = FollowTrainReservation(v, nullptr, FollowTrainReservationFlag::OkayUnused);
	if (IsRailDepotTile(origin.tile)) return;

	ChooseTrainTrackLookAheadState lookahead_state;
	if (no_reserve_vehicle_tile) SetBit(lookahead_state.flags, CTTLASF_NO_RES_VEH_TILE);
	const bool buried_exit = v->lookahead && v->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach);
	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
		VehicleOrderSaver orders(v);
		orders.AdvanceOrdersFromVehiclePosition(lookahead_state);
		orders.AdvanceOrdersFromLookahead(lookahead_state);

		/* Note that this must be called before the VehicleOrderSaver destructor, above */
		TryLongReserveChooseTrainTrack(v, origin.tile, origin.trackdir, true, lookahead_state, passed_signal);
	} else {
		TryLongReserveChooseTrainTrack(v, origin.tile, origin.trackdir, true, lookahead_state);
	}
	if (buried_exit && (!v->lookahead || v->lookahead->reservation_end_tile != origin.tile)) MarkBuriedExitSignalsDirty(v->index);
}

/** A train may already own a signal inside the current block, including
 * just beyond the surface preview. Return its distance only if its indication permits
 * a long reservation when seen. Looking ahead to a future sighting only
 * schedules a retry; it never authorises a reservation. */
static std::optional<int> BuriedLongReserveSighting(const Train *train, const auto &path, size_t index, int max_distance, std::optional<uint8_t> passed)
{
	if (!train->UsingRealisticBraking() || train->cur_speed == 0 || train->reverse_distance != 0 ||
			_settings_game.pf.path_backoff_interval == 255 || _long_reserve_disabled ||
			train->flags.Any({VehicleRailFlag::Stuck, VehicleRailFlag::Reversing}) ||
			(!train->current_order.IsType(OT_NOTHING) && !train->current_order.IsType(OT_GOTO_DEPOT) &&
				!train->current_order.IsBaseStationOrder())) return std::nullopt;

	if (index < path.first || index >= path.end || (index + 1 == path.end && !passed) || !path.shared.empty()) return std::nullopt;
	const auto &here = path.route[index];
	const Train *front = train->GetMovingFront();
	int distance;
	if (train->lookahead) {
		const auto &ahead = *train->lookahead;
		if (passed || IsTrainOnBuriedRail(front) || !LookAheadJoinsBuriedEntry(ahead, here) ||
				BuriedSignalStyle(here) || BuriedProgramFacing(here) != nullptr) return std::nullopt;
		distance = std::max(0, ahead.reservation_end_position - ahead.current_position) + ExtraplanarTrackLength(here);
	} else {
		if (here.direction != front->GetVehicleTrackdir() ||
				!here.MatchesPosition(TileVirtXY(front->x_pos, front->y_pos), front->z_pos)) return std::nullopt;
		distance = BuriedTrackMargin(front, here);
	}
	if (distance > max_distance) return std::nullopt;
	if (path.end < path.route.size()) {
		const auto &stop = path.route[path.end];
		if (IsBuriedPortal(stop) || !stop.Continues(path.route[path.end - 1]) ||
				!BuriedSignalStyle(stop) || BuriedProgramFacing(stop) != nullptr) return std::nullopt;
	}

	/* Stations and disconnected sections require the
	 * usual checks on approach. Never infer an aspect across a gap. */
	size_t signal = passed ? index : path.end;
	int sighting = 0;
	uint8_t style = passed.value_or(0);
	for (size_t i = index; i < path.end; ++i) {
		if (signal == path.end && distance > max_distance) return std::nullopt;
		const auto &step = path.route[i];
		if (i != index && !ContinuesExtraplanarRoute(path.route[i - 1], step)) return std::nullopt;
		const auto *rail = FindExtraplanarRailPiece(step);
		if (rail != nullptr && rail->facility != UINT16_MAX) return std::nullopt;
		if (i == index) continue;
		if (const auto head = BuriedSignalStyle(step); head && distance >= 0) {
			if (signal != path.end) {
				/* Passing or seeing a head can expose the next short block even
				 * with several heads inside the existing claim. Re-evaluate all
				 * of them together; never infer a signal from a portal. */
				if (sighting <= 24 && EndsBeforeBuriedSignal(path) && BuriedLongReserveDecision(train, path, index).value_or(false)) return sighting;
				return std::nullopt;
			}
			signal = i;
			sighting = distance;
			style = *head;
		}
		distance += ExtraplanarTrackLength(step);
	}
	if (signal == path.end) return std::nullopt;

	TrainReservationLookAhead view{};
	AddBuriedLookAheadSignal(view, path.route[signal], sighting, style);
	view.current_position = std::max(0, sighting - 24);
	view.reservation_end_position = distance;
	if (AdvanceTrainReservationLookaheadEnd(view, 0, false) <= distance) return std::nullopt;
	return sighting;
}

/** Only an actual facing signal can trigger the pass retry. A short or
 * shunt indication cannot authorise the block beyond the next head. */
static bool AllowsSignalPassRetry(uint8_t style)
{
	const auto flags = GetSignalLookAheadFlags(style);
	if (HasBit(flags, TRSLAI_NO_ASPECT_INC) || HasBit(flags, TRSLAI_NEXT_ONLY) || HasBit(flags, TRSLAI_COMBINED)) return false;
	if (_settings_game.vehicle.realistic_braking_aspect_limited != TRBALM_ON || _extra_aspects == 0) return true;
	TrainReservationLookAhead view{};
	view.AddSignal(0, 0, 0, flags);
	view.reservation_end_position = TILE_SIZE;
	return AdvanceTrainReservationLookaheadEnd(view, 0, false) > view.reservation_end_position;
}

static void TryLongReserveAtBuriedSighting(Train *train, size_t index, bool crossed)
{
	if (!train->UsingRealisticBraking() || (train->lookahead && !crossed)) return;
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto claim = claims.find(train->index);
	if (claim == claims.end()) return;
	const auto &path = claim->second;
	if (index >= path.end) return;
	const auto &here = path.route[index];
	/* The front crossing a real PBS head gets the same last retry as
	 * CHANGED_LR_PBS. A portal or grade by itself has no such event. */
	auto passed = crossed && !IsBuriedPortal(here) ? BuriedSignalStyle(here) : std::nullopt;
	if (passed && (BuriedProgramFacing(here) != nullptr || !AllowsSignalPassRetry(*passed))) passed.reset();
	if (train->lookahead) {
		if (passed) TryLongReserveChooseTrainTrackFromReservationEnd(train, true, true);
		return;
	}
	if ((!passed && BuriedTrackMargin(train->GetMovingFront(), here) % SIGNAL_RETRY_SPACING != 0) ||
			!BuriedLongReserveSighting(train, path, index, 24, passed)) return;

	if (path.end < path.route.size()) {
		ExtendBuriedSignalBlocks(train);
	} else if (IsBuriedPortalExit(path.route.back()) && !path.HasJoinedExit(path.route.back().tile)) {
		const auto &exit = path.route.back();
		CFollowTrackRail ft(train);
		if (!ft.FollowFromUndergroundExit(exit.tile, TrackdirToExitdir(exit.direction)) || !HasExactlyOneBit(ft.new_td_bits)) return;
		const auto td = FindFirstTrackdir(ft.new_td_bits);
		if (HasPbsSignalOnTrackdir(ft.new_tile, td) && !IsRestrictedSignal(ft.new_tile) &&
				HasLongReservePbsSignalOnTrackdir(train, ft.new_tile, td, true, 0)) {
			ReserveBuriedExitAhead(train, &here, &exit, true);
		}
	}
}

/**
 * Choose a track and reserve if necessary
 *
 * @param consist The vehicle
 * @param tile The tile from which to start
 * @param enterdir
 * @param tracks
 * @param flags ChooseTrainTrackFlags flags
 * @return The track the train should take and the result flags
 */
static ChooseTrainTrackResult ChooseTrainTrackImpl(Train *consist, TileIndex tile, DiagDirection enterdir, TrackBits tracks, ChooseTrainTrackFlags flags, ChooseTrainTrackLookAheadState lookahead_state);

static ChooseTrainTrackResult ChooseTrainTrack(Train *consist, const TileIndex tile, const DiagDirection enterdir, TrackBits tracks, ChooseTrainTrackFlags flags, ChooseTrainTrackLookAheadState lookahead_state)
{
	if (consist->flags.Any({VehicleRailFlag::SameDirDecouplePending, VehicleRailFlag::CoupleCheckReservationReleased}) || IsHoldingForCouple(consist)) return {FindFirstTrack(tracks), CTTRF_NONE};
	const Train *front = consist->GetMovingFront();
	/* The layered reservation holds the physical mouth until the tail clears.
	 * During handover only the outgoing surface track belongs to native PBS. */
	if (HasExtraplanarPortal(front->tile) || IsTrainInExtraplanarLayer(front)) SetBit(lookahead_state.flags, CTTLASF_NO_RES_VEH_TILE);
	AutoYieldNativeRouteScope route_scope(consist, front->tile, front->GetVehicleTrackdir());
	/* A layout edit can invalidate a selected corridor while its continuous
	 * PBS approach remains valid. Restricted-signal checks may run before
	 * YAPF, so restore the existing multi-outlet context at that same owned
	 * endpoint before those checks. No new slot or reservation is acquired. */
	if (consist->early_route.empty() && consist->early_route_area != UINT16_MAX &&
			(consist->current_order.IsType(OT_GOTO_STATION) || consist->current_order.IsType(OT_GOTO_WAYPOINT) || consist->current_order.IsType(OT_GOTO_DEPOT))) {
		const auto origin = FollowTrainReservation(consist, nullptr, FollowTrainReservationFlag::OkayUnused);
		route_scope.PrepareFromContext(origin.tile, origin.trackdir);
	}
	auto result = ChooseTrainTrackImpl(consist, tile, enterdir, tracks, flags, lookahead_state);
	/* A restricted exit can reject the request before YAPF is entered at all.
	 * A confirmed split alternative therefore needs the same one-shot fresh
	 * decision at this outer boundary. Keep the native owned prefix and never
	 * bypass explicit reversal or a successfully committed reservation. */
	if (!(result.ctt_flags & (CTTRF_RESERVATION_MADE | CTTRF_REVERSE_AT_SIGNAL)) && route_scope.ReplanForSplit()) {
		result = ChooseTrainTrackImpl(consist, tile, enterdir, tracks, flags, lookahead_state);
	}
	route_scope.Finish(result.ctt_flags & CTTRF_RESERVATION_MADE);
	return result;
}

static ChooseTrainTrackResult ChooseTrainTrackImpl(Train *consist, const TileIndex tile, const DiagDirection enterdir, TrackBits tracks, ChooseTrainTrackFlags flags, ChooseTrainTrackLookAheadState lookahead_state)
{
	Track best_track = INVALID_TRACK;
	bool do_track_reservation = _settings_game.pf.reserve_paths || (flags & CTTF_FORCE_RES);
	Trackdir changed_signal = INVALID_TRACKDIR;
	TileIndex final_dest = INVALID_TILE;

	dbg_assert((tracks & ~TRACK_BIT_MASK) == 0);

	TrackBits origin_tracks = tracks;

	ChooseTrainTrackResultFlags result_flags = CTTRF_NONE;

	/* Don't use tracks here as the setting to forbid 90 deg turns might have been switched between reservation and now. */
	TrackBits res_tracks = (TrackBits)(GetReservedTrackbits(tile) & DiagdirReachesTracks(enterdir));
	/* Do we have a suitable reserved track? */
	if (res_tracks != TRACK_BIT_NONE) return { FindFirstTrack(res_tracks), result_flags };

	bool mark_stuck = (flags & CTTF_MARK_STUCK);

	/* Quick return in case only one possible track is available */
	if (KillFirstBit(tracks) == TRACK_BIT_NONE) {
		Track track = FindFirstTrack(tracks);
		/* We need to check for signals only here, as a junction tile can't have signals. */
		if (track != INVALID_TRACK && HasPbsSignalOnTrackdir(tile, TrackEnterdirToTrackdir(track, enterdir)) && !IsNoEntrySignal(tile, track)) {
			if (IsRestrictedSignal(tile) && consist->force_proceed != TFP_SIGNAL) {
				const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(tile, track);
				if (prog != nullptr && prog->actions_used_flags & (TRPAUF_WAIT_AT_PBS | TRPAUF_SLOT_ACQUIRE | TRPAUF_TRAIN_NOT_STUCK | TRPAUF_REVERSE_AT)) {
					TraceRestrictProgramResult out;
					TraceRestrictProgramInput input(tile, TrackEnterdirToTrackdir(track, enterdir), nullptr, nullptr);
					input.permitted_slot_operations = TRPISP_ACQUIRE;
					prog->Execute(consist, input, out);
					if (out.flags & TRPRF_TRAIN_NOT_STUCK && !(consist->track & TRACK_BIT_WORMHOLE) && !(consist->track == TRACK_BIT_DEPOT)) {
						consist->wait_counter = 0;
					}
					if (out.flags & TRPRF_REVERSE_AT) {
						result_flags |= CTTRF_REVERSE_AT_SIGNAL;
					}
					if (out.flags & (TRPRF_WAIT_AT_PBS | TRPRF_REVERSE_AT)) {
						if (mark_stuck) MarkTrainAsStuck(consist, true);
						return { track, result_flags };
					}
				}
			}
			consist->flags.Reset(VehicleRailFlag::WaitingRestriction);

			do_track_reservation = true;
			changed_signal = TrackEnterdirToTrackdir(track, enterdir);
			SetSignalStateByTrackdir(tile, changed_signal, SignalState::Green);
			if (_extra_aspects > 0) {
				SetSignalAspect(tile, track, 0);
				UpdateAspectDeferredWithVehicleRail(consist, tile, changed_signal);
			}
		} else if (!do_track_reservation) {
			return { track, result_flags };
		}
		best_track = track;
	}

	/* The green aspect above is provisional. In particular, the first
	 * rail may still be unreserved when YAPF hands off to a portal.
	 * Freeing the path cannot undo a signal on a tile it never reached. */
	auto restore_signal = scope_guard([&] {
		if (changed_signal == INVALID_TRACKDIR || (result_flags & CTTRF_RESERVATION_MADE)) return;
		if (!HasReservedTracks(tile, TrackToTrackBits(TrackdirToTrack(changed_signal))) &&
				GetSignalStateByTrackdir(tile, changed_signal) != SignalState::Red) {
			SetSignalStateByTrackdir(tile, changed_signal, SignalState::Red);
			MarkSingleSignalDirty(tile, changed_signal);
		}
	});

	if ((flags & CTTF_NON_LOOKAHEAD) && consist->lookahead != nullptr) {
		/* We have reached a diverging junction with no reservation, yet we have a lookahead state.
		 * Clear the lookahead state. */
		consist->lookahead.reset();
	}

	if (!(flags & CTTF_NO_LOOKAHEAD_VALIDATE)) {
		ClearLookAheadIfInvalid(consist);
	}

	/* The temporary slot state only needs to be pushed to the stack (i.e. activated) on first use */
	TraceRestrictSlotTemporaryState temporary_slot_state;

	/* All exit paths except success should revert the temporary slot state if required */
	auto slot_state_guard = scope_guard([&]() {
		if (temporary_slot_state.IsActive()) temporary_slot_state.PopFromChangeStackRevertTemporaryChanges(consist->index);
	});

	/* A split consist can lose its occupied tile reservation when the other part leaves.
	 * Restore the origin before extending: otherwise the pathfinder cannot follow the
	 * extension and attempts to reserve the same tracks a second time. */
	if (do_track_reservation && !HasBit(lookahead_state.flags, CTTLASF_NO_RES_VEH_TILE)) {
		const Train *front = consist->GetMovingFront();
		if (!IsTrainInUndergroundLayer(front) && IsPlainRailTile(front->tile) && !HasReservedTracks(front->tile, front->track)) {
			TryReserveRailTrack(front->tile, TrackdirToTrack(front->GetVehicleTrackdir()));
		}
	}

	PBSTileInfo   origin = FollowTrainReservation(consist, nullptr, FollowTrainReservationFlag::OkayUnused);
	PBSTileInfo   res_dest(tile, INVALID_TRACKDIR, false);
	DiagDirection dest_enterdir = enterdir;
	const bool exit_approach = consist->lookahead && consist->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach);
	bool layered_exit = false;
	TileIndex blocking_tile = INVALID_TILE;
	if (do_track_reservation) {
		/* A train leaving an unreserved tunnel/bridge head cannot follow a
		 * provisional surface prefix from that head. Let YAPF reserve the
		 * path in one transaction so it never tries to acquire that prefix twice. */
		const Train *front = consist->GetMovingFront();
		const bool unreserved_exit = HasAnyExtraplanarPortals() && consist->current_order.IsBaseStationOrder() &&
				origin.tile == front->tile && front->track == TRACK_BIT_WORMHOLE &&
				IsTileType(origin.tile, TileType::TunnelBridge) && !TrackdirEntersTunnelBridge(origin.tile, origin.trackdir) &&
				!HasAcrossTunnelBridgeReservation(origin.tile);
		/* A layered mouth has no native rail on the origin tile. A
		 * provisional surface prefix cannot be unwound from it by the native
		 * reservation walker. Reserve from the first surface rail with YAPF's
		 * all-or-nothing transaction instead. */
		const auto origin_portal = GetExtraplanarPortalInfo(origin.tile);
		layered_exit = exit_approach &&
				origin.tile == consist->lookahead->reservation_end_tile && origin_portal.has_value() &&
				origin.trackdir == consist->lookahead->reservation_end_trackdir &&
				TrackdirToExitdir(origin.trackdir) == origin_portal->outward_dir;
		if (!unreserved_exit && !layered_exit) {
			res_dest = ExtendTrainReservation(consist, origin, &tracks, &dest_enterdir, temporary_slot_state, &blocking_tile);
		}

		/* A goto-couple train whose first obstacle is its waiting partner cannot
		 * recognise that partner yet: ExtendTrainReservation() only permits an
		 * already claimed partner to share the approach path, while the target
		 * search runs later in this function. This happens when a depot exit
		 * leads directly to a waiting train with no signal or choice in between.
		 * Claim the blocking candidate and retry the extension so the normal
		 * partner handling can take over. */
		if (res_dest.tile == INVALID_TILE && blocking_tile != INVALID_TILE &&
				consist->current_order.IsType(OT_GOTO_COUPLE) &&
				!(flags & CTTF_NO_LOOKAHEAD_VALIDATE) &&
				GetClaimedCoupleTarget(consist) == nullptr) {
			uint32_t couple_cost = 0;
			if (Train *couple_target = FindBlockingCoupleTarget(consist, blocking_tile, couple_cost); couple_target != nullptr) {
				consist->couple_target = couple_target->index;
				ClaimCoupleTarget(consist, couple_target->Primary(), couple_cost);
				if (GetClaimedCoupleTarget(consist) != nullptr) {
					res_dest = ExtendTrainReservation(consist, origin, &tracks, &dest_enterdir, temporary_slot_state);
				} else {
					/* The claim may have been delegated to another power car. Do
					 * not leave a target that this consist does not actually own:
					 * IsCouplePartnerVehicleTile() trusts couple_target alone. */
					consist->couple_target = VehicleID::Invalid();
				}
			}
		}

		if (res_dest.tile == INVALID_TILE) {
			/* Reservation failed? */
			if (mark_stuck) MarkTrainAsStuck(consist);
			return { FindFirstTrack(tracks), result_flags };
		}
		if (res_dest.okay) {
			if (temporary_slot_state.IsActive()) temporary_slot_state.PopFromChangeStackApplyTemporaryChanges(consist);
			bool long_reserve = (CheckLongReservePbsTunnelBridgeOnTrackdir(consist, res_dest.tile, res_dest.trackdir) != INVALID_TILE);
			if (!long_reserve) {
				CFollowTrackRail ft(consist);
				if (ft.Follow(res_dest.tile, res_dest.trackdir)) {
					Trackdir  new_td = FindFirstTrackdir(ft.new_td_bits);
					long_reserve = HasLongReservePbsSignalOnTrackdir(consist, ft.new_tile, new_td, _settings_game.vehicle.train_braking_model == TBM_REALISTIC, lookahead_state.flags);
				}
			}

			if (!long_reserve) {
				/* For a goto-couple order reaching a safe waiting position is
				 * not success: without a PBS signal ahead the couple target
				 * search below would never run, so a consist whose partner
				 * has vanished would quick-exit forever without ever being
				 * marked stuck. Verify a target still exists first. */
				if (consist->current_order.IsType(OT_GOTO_COUPLE)) {
					Train *couple_target = GetClaimedCoupleTarget(consist);
					if (couple_target == nullptr) {
						uint32_t couple_cost = 0;
						DoTrainCouplePathfind(consist, &couple_target, &couple_cost);
						if (couple_target == nullptr) {
							if (mark_stuck) MarkTrainAsStuck(consist);
							FreeTrainTrackReservation(consist);
							return { FindFirstTrack(origin_tracks), result_flags };
						}
						consist->couple_target = couple_target->index;
						ClaimCoupleTarget(consist, couple_target->Primary(), couple_cost);
					if (GetClaimedCoupleTarget(consist) == nullptr) {
						consist->couple_target = VehicleID::Invalid();
						if (mark_stuck) MarkTrainAsStuck(consist);
						FreeTrainTrackReservation(consist);
						return { FindFirstTrack(origin_tracks), result_flags };
					}
					}
					consist->SetDestTile(couple_target->tile);
				}
				/* Got a valid reservation that ends at a safe target, quick exit. */
				result_flags |= CTTRF_RESERVATION_MADE;
				if (changed_signal != INVALID_TRACKDIR) MarkSingleSignalDirty(tile, changed_signal);
				if (!HasBit(lookahead_state.flags, CTTLASF_NO_RES_VEH_TILE)) {
					const Train *moving_front = consist->GetMovingFront();
					TryReserveRailTrack(moving_front->tile, TrackdirToTrack(moving_front->GetVehicleTrackdir()));
				}
				if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) FillTrainReservationLookAhead(consist);
				return { best_track, result_flags };
			}
		}

		/* Check if the train needs service here, so it has a chance to always find a depot.
		 * Also check if the current order is a service order so we don't reserve a path to
		 * the destination but instead to the next one if service isn't needed. */
		CheckIfTrainNeedsService(consist);
		if (consist->current_order.IsType(OT_DUMMY) || consist->current_order.IsType(OT_CONDITIONAL) || consist->current_order.IsType(OT_GOTO_DEPOT) ||
				consist->current_order.IsSlotCounterOrder() || consist->current_order.IsType(OT_LABEL) || consist->current_order.IsExecuteScheduleOrder()) {
			ProcessOrders(consist);
		}
	}

	/* Save the current train order. The destructor will restore the old order on function exit. */
	VehicleOrderSaver orders(consist);

	if (lookahead_state.order_items_start == 0) {
		orders.AdvanceOrdersFromVehiclePosition(lookahead_state);
	}
	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) orders.AdvanceOrdersFromLookahead(lookahead_state);

	/* When going to couple with another train, only pick the target with the
	 * couple pathfinder (and claim it); the actual reservation is handled by
	 * the regular machinery below, so the couple order reserves exactly like
	 * any other order, one block at a time. */
	if (consist->current_order.IsType(OT_GOTO_COUPLE)) {
		Train *couple_target = GetClaimedCoupleTarget(consist);
		/* A temporary obstruction on the approach is not a reason to release
		 * this partner. The regular reservation checks will hold the train until
		 * the track is clear; dropping the claim here lets a following locomotive
		 * take the same waiting consist while our first locomotive is en route. */
		if (couple_target == nullptr) {
			uint32_t couple_cost = 0;
			DoTrainCouplePathfind(consist, &couple_target, &couple_cost);
			/* Track the concrete contact-end vehicle for approach braking; the
			 * speed code re-validates it every tick. */
			consist->couple_target = (couple_target != nullptr) ? couple_target->index : VehicleID::Invalid();
			/* Register (or update) the claim on the waiting train so competing
			 * approaching consists look for another partner. Must happen after
			 * couple_target is set: the claim is only valid while it points here. */
			if (couple_target != nullptr) {
				ClaimCoupleTarget(consist, couple_target->Primary(), couple_cost);
				if (GetClaimedCoupleTarget(consist) == nullptr) {
					consist->couple_target = VehicleID::Invalid();
					couple_target = nullptr;
				}
			}
		}
		if (couple_target != nullptr) {
			/* Steer the regular pathfinder towards the partner's contact end. */
			consist->SetDestTile(couple_target->tile);
		} else {
			/* No available partner: wait like a train with an unreachable
			 * destination instead of pathing anywhere. */
			if (mark_stuck) MarkTrainAsStuck(consist);
			FreeTrainTrackReservation(consist);
			return { FindFirstTrack(origin_tracks), result_flags };
		}
	}

	if (res_dest.tile != INVALID_TILE && !res_dest.okay) {
		/* Pathfinders are able to tell that route was only 'guessed'. */
		bool      path_found = true;
		TileIndex new_tile = res_dest.tile;

		Track next_track = DoTrainPathfind(consist, new_tile, dest_enterdir, tracks, path_found, do_track_reservation, &res_dest, &final_dest);
		DEBUG_UPDATESTATECHECKSUM("ChooseTrainTrack: consist: {}, path_found: {}, next_track: {}", consist->index, path_found, next_track);
		UpdateStateChecksum((((uint64_t) consist->index.base()) << 32) | (path_found << 16) | next_track);
		if (new_tile == tile && HasTrack(DiagdirReachesTracks(enterdir), next_track)) best_track = next_track;
		/* Predictive extensions can search beyond the active stop or use a
		 * later order. The vehicle warning belongs to the current command. */
		if (orders.IsSearchingCurrentOrder() && (path_found || !(flags & CTTF_NO_LOOKAHEAD_VALIDATE))) {
			consist->HandlePathfindingResult(path_found);
		}
	}

	/* No track reservation requested -> finished. */
	if (!do_track_reservation) return { best_track, result_flags };

	/* A path was found, but could not be reserved. */
	if (res_dest.tile != INVALID_TILE && !res_dest.okay) {
		if (mark_stuck) MarkTrainAsStuck(consist);
		FreeTrainTrackReservation(consist, origin.tile, origin.trackdir);
		return { best_track, result_flags };
	}

	/* No possible reservation target found, we are probably lost. */
	if (res_dest.tile == INVALID_TILE) {
		/* Try to find any safe destination. */
		PBSTileInfo path_end = FollowTrainReservation(consist, nullptr, FollowTrainReservationFlag::OkayUnused);
		if (TryReserveSafeTrack(consist, path_end.tile, path_end.trackdir, false)) {
			if (temporary_slot_state.IsActive()) temporary_slot_state.PopFromChangeStackApplyTemporaryChanges(consist);
			TrackBits res = GetReservedTrackbits(tile) & DiagdirReachesTracks(enterdir);
			best_track = FindFirstTrack(res);
			if (!HasBit(lookahead_state.flags, CTTLASF_NO_RES_VEH_TILE)) {
				const Train *moving_front = consist->GetMovingFront();
				TryReserveRailTrack(moving_front->tile, TrackdirToTrack(moving_front->GetVehicleTrackdir()));
			}
			result_flags |= CTTRF_RESERVATION_MADE;
			if (changed_signal != INVALID_TRACKDIR) MarkSingleSignalDirty(tile, changed_signal);
			if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
				FillTrainReservationLookAhead(consist);
				/* The surface follower normally continues reserving while the
				 * signal is still in sight. A layer change sent the unassigned
				 * train through the nearest-safe fallback instead. Resume the
				 * same check at its new endpoint, never at the old origin. */
				const auto *ahead = consist->lookahead.get();
				if (ahead != nullptr && consist->current_order.IsType(OT_NOTHING) &&
						GetExtraplanarReservations().Claims().contains(consist->index) &&
						IsValidTrackdir(ahead->reservation_end_trackdir) && ahead->reservation_end_tile != path_end.tile) {
					lookahead_state.order_items_start = static_cast<uint>(ahead->items.size());
					TryLongReserveChooseTrainTrack(consist, ahead->reservation_end_tile, ahead->reservation_end_trackdir,
							flags & CTTF_FORCE_RES, lookahead_state);
				}
			}
		} else {
			FreeTrainTrackReservation(consist, origin.tile, origin.trackdir);
			if (mark_stuck) MarkTrainAsStuck(consist);
		}
		return { best_track, result_flags };
	}

	result_flags |= CTTRF_RESERVATION_MADE;

	auto check_destination_seen = [&](const PBSTileInfo &dest) {
		const auto tile = dest.tile;
		if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && consist->current_order.IsBaseStationOrder() &&
				RailPlatformPosition{tile, dest.trackdir}.IsPlatform()) {
			if (consist->current_order.ShouldStopAtStation(consist, GetStationIndex(tile), IsRailWaypoint(tile))) {
				SetBit(lookahead_state.flags, CTTLASF_STOP_FOUND);
			} else if (consist->current_order.IsType(OT_GOTO_WAYPOINT) && consist->current_order.GetDestination() == GetStationIndex(tile) && consist->current_order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) {
				if (!HasBit(lookahead_state.flags, CTTLASF_REVERSE_FOUND)) {
					SetBit(lookahead_state.flags, CTTLASF_REVERSE_FOUND);
					lookahead_state.reverse_dest = GetStationIndex(tile);
				}
			}
		}
	};

	check_destination_seen(res_dest);

	/* Reservation target found and free, check if it is safe. */
	while (!IsSafeWaitingPosition(consist, res_dest.tile, res_dest.trackdir, true, _settings_game.pf.forbid_90_deg) &&
			!ReservationEndsAtBuriedSignal(consist, res_dest.tile, res_dest.trackdir) &&
			!ReservationReachesExtraplanarStop(consist, res_dest.tile, res_dest.trackdir)) {
		/* Extend reservation until we have found a safe position. */
		DiagDirection exitdir = TrackdirToExitdir(res_dest.trackdir);
		TileIndex     next_tile = TileAddByDiagDir(res_dest.tile, exitdir);
		TrackBits     reachable = TrackdirBitsToTrackBits(GetTileTrackdirBits(next_tile, TransportType::Rail, 0)) & DiagdirReachesTracks(exitdir);
		if (Rail90DegTurnDisallowedTilesFromDiagDir(res_dest.tile, next_tile, exitdir, _settings_game.pf.forbid_90_deg)) {
			reachable &= ~TrackCrossesTracks(TrackdirToTrack(res_dest.trackdir));
		}

		/* Get next order with destination. */
		if (orders.SwitchToNextOrder(true)) {
			PBSTileInfo cur_dest;
			bool path_found;
			DoTrainPathfind(consist, next_tile, exitdir, reachable, path_found, true, &cur_dest, nullptr);
			if (cur_dest.tile != INVALID_TILE) {
				res_dest = cur_dest;
				if (res_dest.okay) {
					check_destination_seen(res_dest);
					continue;
				}
				/* Path found, but could not be reserved. */
				FreeTrainTrackReservation(consist, origin.tile, origin.trackdir);
				if (mark_stuck) MarkTrainAsStuck(consist);
				result_flags &= ~CTTRF_RESERVATION_MADE;
				if (temporary_slot_state.IsActive()) temporary_slot_state.PopFromChangeStackRevertTemporaryChanges(consist->index);
				break;
			}
		}
		/* No order or no safe position found, try any position. */
		if (!TryReserveSafeTrack(consist, res_dest.tile, res_dest.trackdir, true)) {
			FreeTrainTrackReservation(consist, origin.tile, origin.trackdir);
			if (mark_stuck) MarkTrainAsStuck(consist);
			result_flags &= ~CTTRF_RESERVATION_MADE;
			if (temporary_slot_state.IsActive()) temporary_slot_state.PopFromChangeStackRevertTemporaryChanges(consist->index);
		}
		break;
	}

	if (result_flags & CTTRF_RESERVATION_MADE) {
		if (temporary_slot_state.IsActive()) temporary_slot_state.PopFromChangeStackApplyTemporaryChanges(consist);
		if (consist->current_order.IsBaseStationOrder() && RailPlatformPosition{res_dest.tile, res_dest.trackdir}.IsPlatform() &&
				consist->current_order.GetDestination() == GetStationIndex(res_dest.tile)) {
			if (consist->current_order.ShouldStopAtStation(consist, consist->current_order.GetDestination().ToStationID(), consist->current_order.IsType(OT_GOTO_WAYPOINT))) {
				consist->last_station_visited = consist->current_order.GetDestination().ToStationID();
			}
			orders.SwitchToNextOrder(true);
		}
		if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
			FillTrainReservationLookAhead(consist);
			/* The just-extended reservation may have reached the couple platform.
			 * STOP_FOUND was only evaluated against the old (shorter) lookahead,
			 * so re-run the lookahead order advance now to catch it before we
			 * decide whether to extend the reservation any further. */
			if (consist->current_order.IsType(OT_GOTO_COUPLE)) orders.AdvanceOrdersFromLookahead(lookahead_state);
			if (consist->lookahead != nullptr) lookahead_state.order_items_start = (uint)consist->lookahead->items.size();
		}
		TryLongReserveChooseTrainTrack(consist, res_dest.tile, res_dest.trackdir, (flags & CTTF_FORCE_RES), lookahead_state);
	}

	if (!HasBit(lookahead_state.flags, CTTLASF_NO_RES_VEH_TILE)) {
		const Train *moving_front = consist->GetMovingFront();
		TryReserveRailTrack(moving_front->tile, TrackdirToTrack(moving_front->GetVehicleTrackdir()));
	}

	if (changed_signal != INVALID_TRACKDIR && (result_flags & CTTRF_RESERVATION_MADE)) MarkSingleSignalDirty(tile, changed_signal);

	orders.Restore();
	if (consist->current_order.IsType(OT_GOTO_DEPOT) &&
			(consist->current_order.GetDepotActionType() & ODATFB_NEAREST_DEPOT) &&
			final_dest != INVALID_TILE && IsRailDepotTile(final_dest)) {
		consist->current_order.SetDestination(GetDepotIndex(final_dest));
		consist->dest_tile = final_dest;
		SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
	}

	return { best_track, result_flags };
}

/**
 * Whether the other consist is the one we are coupling with, in either role: the part we are
 * homing in on, and the part that has claimed us as its target. Sharing a platform with either
 * is intended, so they must not be treated as blocking the path. Without the second relation a
 * collector would be held up by the very part it comes for.
 *
 * @param consist The %Train that is extending its reservation.
 * @param other The %Train found on our path.
 * @return \c true when the other consist is our couple partner.
 */

static bool IsCouplePartnerOf(const Train *consist, const Train *other)
{
	/* Reservation walkers can return any physical vehicle, including an
	 * articulated child or the rear contact end. Claims belong to consists. */
	consist = consist->Primary();
	other = other->Primary();
	if (consist->current_order.IsType(OT_GOTO_COUPLE)) {
		if (const Train *tgt = GetClaimedCoupleTarget(consist); tgt != nullptr && tgt->Primary() == other) return true;
	}
	if (const Train *claimant = GetValidCoupleClaimant(consist); claimant != nullptr && claimant->current_order.IsType(OT_GOTO_COUPLE) && claimant->Primary() == other) return true;
	return false;
}

/** The bridge-deck platform under a train part's real position, if it is inside a wormhole. */
static const Station *GetTrainBridgePlatform(const Train *part)
{
	if ((part->track & TRACK_BIT_WORMHOLE) == 0 || !IsRailBridgeHeadTile(part->tile)) return nullptr;
	return GetBridgePlatform(TileVirtXY(part->x_pos, part->y_pos));
}

/** Northern end of a train's bridge, from either its ramp or a deck tile. */
static TileIndex GetTrainBridgeNorthEnd(const Train *part)
{
	return std::min(part->tile, GetOtherBridgeEnd(part->tile));
}

/** Station of a train part's actual platform, without treating bridge ramps as station tiles. */
static StationID GetTrainPlatformStation(const Train *part)
{
	if (IsRailStationTile(part->tile)) return GetStationIndex(part->tile);
	if (const Station *bridge = GetTrainBridgePlatform(part); bridge != nullptr) return bridge->index;
	return StationID::Invalid();
}

/**
 * Visit every car of a consist that is physically on a particular bridge platform strip.
 * Cars inside a bridge are hashed at a ramp, so deck tiles themselves have no vehicle list.
 */
template <typename F>
static void ForEachTrainOnBridgePlatform(const Station *station, const TileArea &area, TileIndex north, TileIndex south, F &&func)
{
	for (TileIndex ramp : {north, south}) {
		for (const Train *part : VehiclesOnTile<VehicleType::Train>(ramp)) {
			const TileIndex virtual_tile = TileVirtXY(part->x_pos, part->y_pos);
			if (GetTrainBridgePlatform(part) != station || !area.Contains(virtual_tile)) continue;
			func(part, virtual_tile);
		}
	}
}

/** A cut can leave the departing head and the waiting split part on one tile.
 * The waiting part can already have cleared JustDecoupled while retaining its
 * same-direction departure obligation. Only exclude a whole vehicle strictly
 * behind the departing end, on the same platform track and level.
 * Tile sharing alone is never proof that a vehicle ahead can be passed. */
bool IsDecoupledPartBehindDeparture(const Train *consist, const Train *part)
{
	const Train *front = consist->GetMovingFront();
	if (!consist->flags.Any({VehicleRailFlag::JustDecoupled, VehicleRailFlag::SameDirDecouplePending}) ||
			!part->Primary()->flags.Any({VehicleRailFlag::JustDecoupled, VehicleRailFlag::SameDirDecouplePending}) ||
			front->tile != part->tile || front->track != part->track ||
			front->z_pos != part->z_pos) return false;
	const Station *bridge = GetTrainBridgePlatform(front);
	if (bridge != nullptr) {
		const TileArea area = GetBridgePlatformArea(TileVirtXY(front->x_pos, front->y_pos), bridge);
		if (area.IsEmpty() || GetTrainBridgePlatform(part) != bridge ||
				!area.Contains(TileVirtXY(part->x_pos, part->y_pos)) ||
				!IsRailBridgeHeadTile(part->tile) ||
				GetTrainBridgeNorthEnd(part) != GetTrainBridgeNorthEnd(front)) return false;
	} else if (!IsRailStationTile(front->tile) ||
			!RailPlatformPosition{front->tile, front->GetVehicleTrackdir()}.IsPlatform()) {
		return false;
	}
	const Direction direction = front->GetMovingDirection();
	const TileIndexDiffC delta = TileIndexDiffCByDir(direction);
	const int dx = part->x_pos - front->x_pos, dy = part->y_pos - front->y_pos;
	const int along = dx * delta.x + dy * delta.y;
	const int across = dx * delta.y - dy * delta.x;
	const int separation = CeilDiv(front->gcache.cached_veh_length + part->gcache.cached_veh_length, 2);
	return across == 0 && along <= -separation * (delta.x * delta.x + delta.y * delta.y);
}

/**
 * Whether another consist is standing between us and the platform exit, that is, on the part of
 * our own platform we are about to travel along.
 *
 * #FollowTrainReservation only reports a train it happens to find at the end of the reservation,
 * so a train standing further along the platform is missed entirely, and reversing on a platform
 * that another train shares then reserved a path straight through it and drove into that train.
 * This looks at the platform itself instead, and only ahead of us: a train further down the
 * platform, which we would not have to pass, does not hold us up.
 *
 * Only departure is checked. A consist that is still loading, one that is not standing on a
 * platform yet, and one that is not standing still are left to the normal arrival handling, so
 * trains still queue behind each other inside a station instead of being held at its entrance.
 *
 * The walk starts at the leading vehicle and runs towards the platform exit, so a consist is only
 * held up by what it would have to pass: a train further down the platform, which lies behind it
 * after a turnaround, never blocks it.
 *
 * @param consist The %Train that is about to leave.
 * @return \c true when another consist stands on the platform ahead of us.
 */
static bool IsPlatformAheadOccupied(const Train *consist)
{
	const Train *moving_front = consist->GetMovingFront();
	if (GetTrainPlatformStation(moving_front) == StationID::Invalid() || consist->cur_speed != 0) return false;
	if (consist->current_order.IsAnyLoadingType() || IsHoldingForCouple(consist)) return false;

	if (const Station *bridge = GetTrainBridgePlatform(moving_front); bridge != nullptr) {
		const TileArea area = GetBridgePlatformArea(TileVirtXY(moving_front->x_pos, moving_front->y_pos), bridge);
		if (area.IsEmpty()) return false;
		if (!IsRailBridgeHeadTile(moving_front->tile)) return false;
		const TileIndex north = GetTrainBridgeNorthEnd(moving_front), south = GetOtherBridgeEnd(north);
		const TileIndexDiffC step = TileIndexDiffCByDir(moving_front->GetMovingDirection());
		bool found = false;
		ForEachTrainOnBridgePlatform(bridge, area, north, south, [&](const Train *part, TileIndex) {
			if (found || part->Primary() == consist->Primary() || IsCouplePartnerOf(consist, part) ||
					IsDecoupledPartBehindDeparture(consist, part)) return;
			const int dx = part->x_pos - moving_front->x_pos, dy = part->y_pos - moving_front->y_pos;
			if (dx * step.x + dy * step.y > 0 && dx * step.y - dy * step.x == 0) found = true;
		});
		return found;
	}

	const RailPlatformPosition origin{moving_front->tile, moving_front->GetVehicleTrackdir()};
	if (!origin.IsPlatform()) return false;
	auto p = origin;
	do {
		for (const Train *u : VehiclesOnTile<VehicleType::Train>(p.tile)) {
			if (IsTrainInUndergroundLayer(u)) continue;
			if (!HasBit(u->track, p.GetTrack()) || u->Primary() == consist->Primary()) continue;
			if (IsCouplePartnerOf(consist, u)) continue;
			if (IsDecoupledPartBehindDeparture(consist, u)) continue;
			return true;
		}
	} while (AdvanceRailPlatform(p) && (p.tile != origin.tile || p.td != origin.td));
	return false;
}

/** A split can overhang its platform; inspect the strip from a body vehicle if necessary. */
static bool IsOtherConsistOnSplitPlatform(const Train *consist)
{
	const Train *front = consist->GetMovingFront();
	if (IsTrainOnBuriedRail(front)) {
		const auto step = GetTrainBuriedPosition(front);
		if (!step.has_value()) return false;
		const auto *rail = FindExtraplanarRailPieceConst(step->entry_level, step->tile);
		if (rail == nullptr || rail->facility == UINT16_MAX) return false;
		const auto facility = rail->facility;
		const auto origin = GetBuriedPlatformPosition(*step, facility);
		if (!origin.has_value()) return false;
		std::set<std::pair<TileIndex, Track>> platform;
		for (const auto start : {*origin, origin->Reverse()}) {
			auto pos = std::optional{start};
			while (pos.has_value()) {
				platform.emplace(pos->tile, pos->GetTrack());
				pos = NextBuriedPlatformPosition(step->entry_level, *pos, facility);
				if (pos.has_value() && pos->tile == start.tile && pos->td == start.td) break;
			}
		}
		for (const auto &[id, path] : GetExtraplanarReservations().Claims()) {
			if (id == consist->index) continue;
			const auto *other = Train::GetIfValid(id);
			if (other == nullptr) continue;
			for (const Train *part = other->First(); part != nullptr; part = part->Next()) {
				if (const auto piece = GetTrainBuriedPosition(part); piece.has_value() && piece->entry_level == step->entry_level &&
						platform.contains({piece->tile, TrackdirToTrack(piece->direction)})) return true;
			}
		}
		return false;
	}
	if (const Station *bridge = GetTrainBridgePlatform(front); bridge != nullptr) {
		const TileArea area = GetBridgePlatformArea(TileVirtXY(front->x_pos, front->y_pos), bridge);
		if (area.IsEmpty() || !IsRailBridgeHeadTile(front->tile)) return false;
		const TileIndex north = GetTrainBridgeNorthEnd(front), south = GetOtherBridgeEnd(north);
		bool found = false;
		ForEachTrainOnBridgePlatform(bridge, area, north, south, [&](const Train *part, TileIndex) {
			if (part->Primary() != consist->Primary()) found = true;
		});
		return found;
	}
	if (!IsRailStationTile(front->tile)) return false;
	const RailPlatformPosition origin{front->tile, front->GetVehicleTrackdir()};
	if (!origin.IsPlatform()) return false;
	for (auto direction : {origin, origin.Reverse()}) {
		auto p = direction;
		do {
			for (const Train *other : VehiclesOnTile<VehicleType::Train>(p.tile)) {
				if (IsTrainInUndergroundLayer(other)) continue;
				if (HasBit(other->track, p.GetTrack()) && other->Primary() != consist->Primary()) return true;
			}
		} while (AdvanceRailPlatform(p) && (p.tile != direction.tile || p.td != direction.td));
	}
	return false;
}

/** A reserved exit blocks departure unless the actual moving front can prove it owns the path. */
static bool SplitDepartureHasReservedExit(const Train *front, Trackdir td, bool allow_owned_path = false)
{
	/* A buried departure acquires its next block from the layered interlocking. */
	if (IsTrainOnBuriedRail(front)) return false;
	if (!IsValidTrackdir(td)) return true;
	TileIndex tile = front->tile;
	const DiagDirection dir = TrackdirToExitdir(td);
	const TileIndexDiff step = TileOffsByDiagDir(dir);
	if (IsRailStationTile(tile)) {
		while (IsCompatibleTrainStationTile(tile + step, front->tile)) tile += step;
	}
	const TileIndex next = IsTileType(tile, TileType::TunnelBridge) && GetTunnelBridgeDirection(tile) == dir
			? GetOtherTunnelBridgeEnd(tile) : tile + step;
	return IsValidTile(next) && HasReservedTracks(next, DiagdirReachesTracks(dir)) &&
			(!allow_owned_path || !HasExclusiveSplitDepartureReservation(front->Primary(), next));
}

/** A train stopped at the last underground pixel can still be held by the
 * first surface PBS signal. Probe its wait rule without claiming its slots. */
static bool IsWaitingAtRestrictedSurfaceExit(const Train *train, const Train *front)
{
	if (!train->flags.Test(VehicleRailFlag::WaitingRestriction) || train->force_proceed != TFP_NONE) return false;
	const TileIndex tile = TileVirtXY(front->x_pos, front->y_pos);
	const auto &claim = GetExtraplanarReservations().Claims().at(train->index);
	const auto end = claim.route.begin() + claim.end;
	const auto mouth = std::find_if(claim.route.begin() + claim.first, end, [&](const auto &step) {
		return step.MatchesPosition(tile, front->z_pos) && IsBuriedPortalExit(step);
	});
	if (mouth == end) return false;

	CFollowTrackRail onward(train);
	if (!onward.FollowFromUndergroundExit(tile, TrackdirToExitdir(mouth->direction)) || !IsPlainRailTile(onward.new_tile) ||
			KillFirstBit(onward.new_td_bits) != 0 || !IsRestrictedSignal(onward.new_tile)) return false;
	const auto td = FindFirstTrackdir(onward.new_td_bits);
	const auto track = TrackdirToTrack(td);
	if (!HasPbsSignalOnTrackdir(onward.new_tile, td) || IsNoEntrySignal(onward.new_tile, track) ||
			HasReservedTracks(onward.new_tile, TrackToTrackBits(track))) return false;
	const auto *program = GetExistingTraceRestrictProgram(onward.new_tile, track);
	if (program == nullptr || !(program->actions_used_flags & (TRPAUF_WAIT_AT_PBS | TRPAUF_SLOT_ACQUIRE))) return false;

	TraceRestrictSlotTemporaryState slots;
	slots.PushToChangeStack();
	TraceRestrictProgramInput input(onward.new_tile, td, nullptr, nullptr);
	input.permitted_slot_operations = TRPISP_ACQUIRE_TEMP_STATE;
	TraceRestrictProgramResult result;
	program->Execute(train, input, result);
	slots.PopFromChangeStackRevertTemporaryChanges(train->index);
	const bool waiting = (result.flags & TRPRF_WAIT_AT_PBS) && !(result.flags & TRPRF_REVERSE_AT);
	if (waiting) DebugBuriedPortalWait(front, "exit-signal-program", tile, onward.new_tile, td);
	return waiting;
}

/** Movement and a stopped train's retry must agree about the very next track.
 * A valid reservation farther ahead does not authorise passing a vehicle here. */
static bool IsLayeredSurfaceStepBlocked(const Train *consist, TileIndex tile, Track track, Trackdir td)
{
	if (IsValidTrackdir(td) && IsApproachToReservedUndergroundExit(tile, td)) return true;
	if ((!IsPlainRailTile(tile) && !HasStationTileRail(tile)) || !GetExtraplanarReservations().Claims().contains(consist->index)) return false;
	const auto reserved = GetReservedTrackbits(tile);
	const Train *owner = HasBit(reserved, track) ? GetTrainForReservation(tile, track) : nullptr;
	return TracksOverlap(reserved | TrackToTrackBits(track)) ||
			(owner != nullptr && owner->Primary() != consist && !IsCouplePartnerOf(consist, owner)) || HasForeignConsistOnTile(consist, tile, track);
}

static bool AllLayeredSurfaceStepsBlocked(const Train *consist, TileIndex from, TileIndex to)
{
	if (from == to || (!IsPlainRailTile(to) && !HasStationTileRail(to))) return false;
	const auto dir = DiagdirBetweenTiles(from, to);
	const auto reachable = GetTileTrackdirBits(to, TransportType::Rail, 0) & DiagdirReachesTrackdirs(dir);
	auto candidates = SetTrackdirBitIterator(reachable);
	return reachable != TRACKDIR_BIT_NONE && std::all_of(candidates.begin(), candidates.end(), [&](Trackdir td) {
		return IsLayeredSurfaceStepBlocked(consist, to, TrackdirToTrack(td), td);
	});
}

/**
 * Try to reserve a path to a safe position.
 *
 * @param consist The vehicle
 * @param mark_as_stuck Should the train be marked as stuck on a failed reservation?
 * @param first_tile_okay True if no path should be reserved if the current tile is a safe position.
 * @return Result flags.
 */
TryPathReserveResultFlags TryPathReserveWithResultFlags(Train *consist, bool mark_as_stuck, bool first_tile_okay)
{
	dbg_assert(consist->IsPrimaryVehicle());

	if (consist->flags.Test(VehicleRailFlag::SameDirDecouplePending) || IsHoldingForCouple(consist)) return TPRRF_NONE;

	/* Do not let a PBS retry decide the old direction before station
	 * departure has resolved its next order, or while a stopped reversal is
	 * pending. Do not mark it stuck: the normal departure/reversal handler
	 * will retry from the correct front. Moving brake protection is unchanged. */
	if (consist->cur_speed == 0 && (consist->current_order.IsType(OT_LEAVESTATION) || consist->flags.Test(VehicleRailFlag::Reversing))) return TPRRF_NONE;

	/* A hidden vehicle's logical tile is its portal object. Reserve the
	 * block under its actual position, including on departure after reversal. */
	const Train *buried_front = consist->GetMovingFront();
	if (buried_front->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) return TPRRF_NONE;
	if (consist->flags.Test(VehicleRailFlag::Stuck) && !GetExtraplanarReservations().Claims().empty() &&
			!IsTrainOnBuriedRail(buried_front) && (buried_front->track & TRACK_BIT_MASK) == buried_front->track) {
		const auto pos = GetNewVehiclePos(buried_front);
		if (AllLayeredSurfaceStepsBlocked(consist, pos.old_tile, pos.new_tile)) return TPRRF_NONE;
		ReleaseDetachedBuriedApproach(consist);
	}
	if (IsTrainOnBuriedRail(buried_front)) {
		const bool has_claim = GetExtraplanarReservations().Claims().contains(consist->index);
		const bool waits = has_claim && WaitAtBuriedSignal(consist);
		if (!has_claim || waits) return TPRRF_NONE;
		if (consist->flags.Test(VehicleRailFlag::Stuck)) {
			if (IsWaitingAtRestrictedSurfaceExit(consist, buried_front)) return TPRRF_NONE;
			consist->wait_counter = 0;
			consist->flags.Reset(VehicleRailFlag::Stuck);
			SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
		}
		return TPRRF_RESERVATION_OK;
	}

	ClearLookAheadIfInvalid(consist);

	if (consist->lookahead != nullptr && consist->lookahead->flags.Test(TrainReservationLookAheadFlag::DepotEnd)) return TPRRF_RESERVATION_OK;

	Train *moving_front = consist->GetMovingFront();

	/* We have to handle depots specially as the track follower won't look
	 * at the depot tile itself but starts from the next tile. If we are still
	 * inside the depot, a depot reservation can never be ours. */
	if (moving_front->track == TRACK_BIT_DEPOT) {
		if (HasDepotReservation(moving_front->tile)) {
			if (mark_as_stuck) MarkTrainAsStuck(consist);
			return TPRRF_NONE;
		} else {
			/* Depot not reserved, but the next tile might be. */
			TileIndex next_tile = TileAddByDiagDir(moving_front->tile, GetRailDepotDirection(moving_front->tile));
			if (HasReservedTracks(next_tile, DiagdirReachesTracks(GetRailDepotDirection(moving_front->tile)))) return TPRRF_NONE;
		}
	}

	if (IsTileType(moving_front->tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationExitOnly(moving_front->tile) &&
			TrackdirEntersTunnelBridge(moving_front->tile, moving_front->GetVehicleTrackdir())) {
		/* prevent any attempt to reserve the wrong way onto a tunnel/bridge exit */
		return TPRRF_NONE;
	}
	if (IsTunnelBridgeWithSignalSimulation(moving_front->tile) && ((moving_front->track & TRACK_BIT_WORMHOLE) || TrackdirEntersTunnelBridge(moving_front->tile, moving_front->GetVehicleTrackdir()))) {
		DiagDirection tunnel_bridge_dir = GetTunnelBridgeDirection(moving_front->tile);
		Axis axis = DiagDirToAxis(tunnel_bridge_dir);
		DiagDirection axial_dir = DirToDiagDirAlongAxis(moving_front->GetMovingDirection(), axis);
		if (axial_dir == tunnel_bridge_dir) {
			/* prevent use of the entrance tile for reservations when the train is already in the wormhole */

			if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
				/* Initialise a lookahead if there isn't one already */
				if (consist->lookahead == nullptr) FillTrainReservationLookAhead(consist);
				if (consist->lookahead != nullptr && !LookaheadWithinCurrentTunnelBridge(consist)) {
					/* Try to extend the reservation beyond the tunnel/bridge exit */
					TryLongReserveChooseTrainTrackFromReservationEnd(consist, true);
					/* A stopped train may now have booked the exit. Returning failure
					 * forever prevents the movement handler from checking the next
					 * simulated signal again. An empty block alone is not a booking. */
					const auto *ahead = consist->lookahead.get();
					if (moving_front->track == TRACK_BIT_WORMHOLE && consist->flags.Test(VehicleRailFlag::Stuck) &&
							!consist->flags.Test(VehicleRailFlag::WaitingRestriction) && consist->cur_speed == 0 &&
							ahead != nullptr && ahead->reservation_end_tile != moving_front->tile &&
							ahead->reservation_end_position > ahead->current_position) {
						const TileIndex exit = GetOtherTunnelBridgeEnd(moving_front->tile);
						const TrackBits booked = GetAcrossTunnelBridgeReservationTrackBits(exit);
						if (!HasExactlyOneBit(booked) || GetTrainForReservation(exit, FindFirstTrack(booked)) != consist) return TPRRF_NONE;
						consist->wait_counter = 0;
						consist->flags.Reset(VehicleRailFlag::Stuck);
						SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
						return TPRRF_RESERVATION_OK;
					}
				}
			} else {
				TileIndex exit = GetOtherTunnelBridgeEnd(moving_front->tile);
				TileIndex v_pos = TileVirtXY(moving_front->x_pos, moving_front->y_pos);
				if (v_pos != exit) {
					v_pos += TileOffsByDiagDir(tunnel_bridge_dir);
				}
				if (v_pos == exit) {
					return CheckTrainStayInWormHolePathReserve(consist, moving_front, exit) ? TPRRF_RESERVATION_OK : TPRRF_NONE;
				}
			}
			return TPRRF_NONE;
		}
	}

	/* Another consist standing between us and the platform exit blocks us, whatever the
	 * reservations say. A turnaround on a shared platform used to reserve a path straight
	 * through the other train and drive into it. */
	if (IsPlatformAheadOccupied(consist)) {
		if (mark_as_stuck) MarkTrainAsStuck(consist);
		return TPRRF_NONE;
	}

	Vehicle *other_train = nullptr;
	PBSTileInfo origin = FollowTrainReservation(consist, &other_train);
	/* The path we are driving on is already blocked by some other train.
	 * This can only happen in certain situations when mixing path and
	 * block signals or when changing tracks and/or signals.
	 * Exit here as doing any further reservations will probably just
	 * make matters worse. */
	if (other_train != nullptr && other_train->index != consist->index && other_train->tile != consist->tile) {
		/* Only a couple partner may share our path; the former "both at a station, so we
		 * probably just decoupled and can continue" test also let unrelated trains through, and
		 * a train reversing on a platform another train stands on was driven straight into it. */
		if (!IsCouplePartnerOf(consist, Train::From(other_train))) {
			if (mark_as_stuck) MarkTrainAsStuck(consist);
			return TPRRF_NONE;
		}
	}
	if (origin.okay && (moving_front->tile != origin.tile || first_tile_okay)) {
		/* The chain ahead may carry a foreign consist: a decouple or
		 * turnaround can leave a part facing its former partner's still-live
		 * reservation, and adopting that chain departs without the part ever
		 * reserving towards the next signal. Chain ownership cannot be asked
		 * (the bits carry no owner, and the part itself stands on the chain's
		 * near end), so test what actually matters: whether a foreign consist
		 * occupies the chain. */
		Train *foreign = FindForeignTrainOnReservation(consist,
				[&](const Train *u) { return IsCouplePartnerOf(consist, u); });
		if (foreign != nullptr) {
			if (mark_as_stuck) MarkTrainAsStuck(consist);
			return TPRRF_NONE;
		}
		/* Can't be stuck then. */
		if (consist->flags.Test(VehicleRailFlag::Stuck)) SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
		consist->flags.Reset(VehicleRailFlag::Stuck);
		if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
			FillTrainReservationLookAhead(consist);
			TryLongReserveChooseTrainTrackFromReservationEnd(consist, true);
		}
		return TPRRF_RESERVATION_OK;
	}

	/* If we are in a depot, tentatively reserve the depot. */
	if (moving_front->track == TRACK_BIT_DEPOT && moving_front->tile == origin.tile && !IsTrainInUndergroundLayer(moving_front)) {
		SetDepotReservation(moving_front->tile, true);
		if (_settings_client.gui.show_track_reservation) MarkTileDirtyByTile(moving_front->tile, VMDF_NOT_MAP_MODE);
	}

	DiagDirection exitdir = TrackdirToExitdir(origin.trackdir);
	TileIndex new_tile;
	if (IsTileType(origin.tile, TileType::TunnelBridge) && GetTunnelBridgeDirection(origin.tile) == exitdir) {
		new_tile = GetOtherTunnelBridgeEnd(origin.tile);
	} else {
		new_tile = TileAddByDiagDir(origin.tile, exitdir);
	}
	TrackBits reachable = TrackdirBitsToTrackBits(GetTileTrackdirBits(new_tile, TransportType::Rail, 0) & DiagdirReachesTrackdirs(exitdir));


	if (Rail90DegTurnDisallowedTilesFromDiagDir(origin.tile, new_tile, exitdir, _settings_game.pf.forbid_90_deg)) reachable &= ~TrackCrossesTracks(TrackdirToTrack(origin.trackdir));

	TryPathReserveResultFlags result_flags = TPRRF_NONE;
	const bool at_origin = origin.tile == moving_front->tile && origin.trackdir == moving_front->GetVehicleTrackdir();
	if (HasExtraplanarPortal(new_tile) && (at_origin || consist->current_order.IsType(OT_NOTHING)) &&
			TryReserveBuriedEntry(consist, origin.tile, origin.trackdir, !at_origin)) {
		result_flags |= TPRRF_RESERVATION_OK;
	}
	if (reachable != TRACK_BIT_NONE) {
		ChooseTrainTrackResult result = ChooseTrainTrack(consist, new_tile, exitdir, reachable, CTTF_FORCE_RES | (mark_as_stuck ? CTTF_MARK_STUCK : CTTF_NONE));
		if (result.ctt_flags & CTTRF_RESERVATION_MADE) {
			result_flags |= TPRRF_RESERVATION_OK;
		} else if (result.ctt_flags & CTTRF_REVERSE_AT_SIGNAL) {
			result_flags |= TPRRF_REVERSE_AT_SIGNAL;
		}
	}

	if ((result_flags & TPRRF_RESERVATION_OK) == 0) {
		for (const Train *w = consist->First(); w != nullptr; w = w->Next()) {
		}
		/* Free the depot reservation as well. */
		if (moving_front->track == TRACK_BIT_DEPOT && moving_front->tile == origin.tile && !IsTrainInUndergroundLayer(moving_front)) SetDepotReservation(moving_front->tile, false);
		return result_flags;
	}

	if (consist->flags.Test(VehicleRailFlag::Stuck)) {
		consist->wait_counter = 0;
		SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
	}
	consist->flags.Reset(VehicleRailFlag::Stuck);
	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) FillTrainReservationLookAhead(consist);
	return result_flags;
}

/**
 * Can the train reverse?
 * @param consist The train to check.
 * @return \c true iff the train can be reversed.
 */
static bool CheckReverseTrain(const Train *consist, bool station_departure = false)
{
	/* The front has just decoupled, reversing could crash into the decoupled part. */
	if (consist->flags.Test(VehicleRailFlag::JustDecoupled)) return false;

	const Train *moving_front = consist->GetMovingFront();
	if (_settings_game.difficulty.train_flip_reverse_allowed == TrainFlipReversingAllowed::EndOfLineOnly ||
			moving_front->track == TRACK_BIT_DEPOT) {
		return false;
	}

	/* The committed route is directed. The surface portal that stores the
	 * consist identity cannot be used as its current position for reversal. */
	if (IsTrainOnBuriedRail(moving_front)) return false;
	dbg_assert(moving_front->track != TRACK_BIT_NONE);

	return YapfTrainCheckReverse(consist, station_departure);
}

/**
 * Push every vehicle of a chain-ordered range one pixel forward along its own
 * facing, one vehicle at a time. Deliberately does NOT use TrainController's
 * segment walk: that follows GetMovingNext(), which honours each vehicle's
 * DrivingBackwards flag. A freshly merged consist can carry mixed flags, and
 * a segment walk would then turn around mid-chain, miss its nomove bound and
 * run off the end of the chain, crashing on the null vehicle.
 * @param first first vehicle to push.
 * @param last last vehicle to push, or nullptr to push up to the chain end.
 */
static void CoupleAdvanceVehicles(Train *first, Train *last)
{
	for (Train *w = first; w != nullptr; w = w->Next()) {
		/* nomove = w's own moving-next stops the walk after exactly w. */
		TrainController(w, w->GetMovingNext());
		if (w == last) break;
	}
}

static int CoupleJointOffset(uint8_t front_len, uint8_t back_len, bool front_driving_backwards);

/**
 * Pixel step of a vehicle's motion. Vehicles flagged DrivingBackwards move
 * against their facing, so their motion delta is the negated direction delta.
 */
static TileIndexDiffC CoupleMotionDelta(const Train *w)
{
	TileIndexDiffC dd = TileIndexDiffCByDir(w->direction);
	if (w->IsDrivingBackwards()) {
		dd.x = -dd.x;
		dd.y = -dd.y;
	}
	return dd;
}

/**
 * Expected centre distance of the chain-adjacent pair (\a a, \a a->Next()).
 * CalcNextVehicleOffset() cannot be used here: for DrivingBackwards vehicles
 * it pairs the vehicle with GetMovingNext() (its chain predecessor), not with
 * its chain successor.
 */
static int CouplePairOffset(const Train *a)
{
	/* [FIX-couple-misalign] The movement pipeline maintains chain-order
	 * FORWARD rounding (la/2 + (lb+1)/2) regardless of the driving direction
	 * (verified by the pxp-spacing probe: backwards-driven pairs sit at the
	 * forward value). The previous IsDrivingBackwards rounding here disagreed
	 * for asymmetric odd/even pairs (1px), so the old seam correction planted
	 * the seam 1px off and the first movement tick snapped it back -- the
	 * visible wagon interpenetration after a couple. */
	return CoupleJointOffset(a->gcache.cached_veh_length, a->Next()->gcache.cached_veh_length, false);
}

/** Place a neighbour at the joint offset measured in rail movement steps.
 * Follow the same sub-tile coordinates and entry points as ordinary movement.
 * The adjacent vehicle's occupied track disambiguates a switch at the joint. */
static void RespaceVehicleTo(Train *v, const Train *target, int offset)
{
	if ((v->track | target->track) & (TRACK_BIT_DEPOT | TRACK_BIT_WORMHOLE)) return;
	const bool forward = v == target->Previous();
	assert(forward || v == target->Next());
	Trackdir td = TrackDirectionToTrackdir(TrackBitsToTrack(target->track), target->direction);
	if (!IsValidTrackdir(td)) return;
	if (!forward) td = ReverseTrackdir(td);
	int x = target->x_pos;
	int y = target->y_pos;
	TileIndex tile = target->tile;
	for (int i = 0; i < offset; ++i) {
		const auto delta = TileIndexDiffCByDir(TrackdirToDirection(td));
		x += delta.x;
		y += delta.y;
		const TileIndex next = TileVirtXY(x, y);
		if (next == tile) continue;
		const DiagDirection entry = TrackdirToExitdir(td);
		if (next != TileAddByDiagDir(tile, entry) || IsRailDepotTile(next) || IsTileType(next, TileType::TunnelBridge)) return;
		TrackBits tracks = TrackdirBitsToTrackBits(GetTileTrackdirBits(next, TransportType::Rail, 0)) & DiagdirReachesTracks(entry);
		if (next == v->tile && (tracks & v->track) != TRACK_BIT_NONE) tracks &= v->track;
		if (KillFirstBit(tracks) != TRACK_BIT_NONE) tracks &= GetReservedTrackbits(next);
		if (!HasExactlyOneBit(tracks)) return;
		const Track tr = TrackBitsToTrack(tracks);
		GetNewVehiclePosResult gp{x, y, tile, next};
		VehicleEnterTileCoordinates(gp, entry, tr);
		x = gp.x;
		y = gp.y;
		tile = next;
		td = TrackEnterdirToTrackdir(tr, entry);
	}
	MoveTrainToPosition(v, x, y, forward ? td : ReverseTrackdir(td));
}

/**
 * Advance the wagons of the consist after coupling, so that they are positioned
 * correctly on the track.
 */
static void AdvanceWagonsAfterCouple(Train *v)
{
	Train *u_first = v->Next();
	/* Target spacing: rounding applies from whichever vehicle enforces this
	 * pair after the merge. Using the approach-phase rounding here would
	 * accept a 1px-off seam that motion never corrects again. */
	int difference = !v->IsDrivingBackwards()
		? CoupleJointOffset(v->gcache.cached_veh_length, u_first->gcache.cached_veh_length, false)
		: CoupleJointOffset(u_first->gcache.cached_veh_length, v->gcache.cached_veh_length, true);

	/* Contact coupling can land a pixel or two inside/outside the partner when
	 * the approach step jumps over the exact-contact sample. Fix the seam by
	 * re-spacing the MOVING half (the chain up to and including v) instead of
	 * the waiting half: the moving consist approached along this very track,
	 * so adjusting it only ever moves it over ground it already occupied -- it
	 * cannot be pushed off the rail end. The waiting half often parks flush
	 * against the platform/rail end, and moving it pushed its far wagon past
	 * the end of the track onto a rail-less tile.
	 * TrainController must not be used here: its movement-time side effects
	 * (line-end checks, station entry, turnarounds) must not run mid-couple,
	 * and with the freshly merged consist's mixed states they resolve into
	 * garbage (invalid directions, off-track wagons). */
	RespaceVehicleTo(v, u_first, difference);

	for (Train *b = v; b->Previous() != nullptr; b = b->Previous()) {
		Train *a = b->Previous();
		RespaceVehicleTo(a, b, CouplePairOffset(a));
	}
}

/** The buried facility this consist is standing on, or UINT16_MAX. */
static uint16_t GetBuriedPlatformFacility(const Train *part, int &level)
{
	const auto step = GetTrainBuriedPosition(part);
	if (!step.has_value() || step->entry_level != step->exit_level) return UINT16_MAX;
	level = step->entry_level;
	const auto *rail = FindExtraplanarRailPieceConst(level, step->tile);
	if (rail == nullptr || rail->facility == UINT16_MAX ||
			!GetBuriedPlatformPosition(*step, rail->facility).has_value()) return UINT16_MAX;
	return rail->facility;
}

/** Walk the occupied platform in physical chain order, checking each rail. */
static bool TrainFitBuriedStation(const Train *v)
{
	int level = 0;
	const uint16_t facility = GetBuriedPlatformFacility(v, level);
	if (facility == UINT16_MAX) return false;
	const auto origin = GetBuriedPlatformPosition(v, facility);
	if (!origin.has_value()) return false;
	for (const auto start : {*origin, origin->Reverse()}) {
		const Train *part = v;
		auto pos = start;
		for (;;) {
			const auto step = GetTrainBuriedPosition(part);
			if (!step.has_value() || step->entry_level != level || step->exit_level != level ||
					!GetBuriedPlatformPosition(*step, facility).has_value()) break;
			if (step->tile == pos.tile && TrackdirToTrack(step->direction) == pos.GetTrack()) {
				part = part->Next();
				if (part == nullptr) return true;
				continue;
			}
			const auto next = NextBuriedPlatformPosition(level, pos, facility);
			if (!next.has_value() || (next->tile == start.tile && next->td == start.td)) break;
			pos = *next;
		}
	}
	return false;
}

/** Strict fit test for a consist wholly inside one continuous bridge-deck platform strip. */
static bool TrainFitBridgeStation(const Train *v)
{
	if ((v->track & TRACK_BIT_WORMHOLE) == 0 || !IsRailBridgeHeadTile(v->tile)) return false;
	const TileIndex head_tile = TileVirtXY(v->x_pos, v->y_pos);
	const Station *station = GetBridgePlatform(head_tile);
	if (station == nullptr) return false;
	const TileArea area = GetBridgePlatformArea(head_tile, station);
	if (area.IsEmpty()) return false;
	const TileIndex north = GetTrainBridgeNorthEnd(v);
	for (const Train *part = v; part != nullptr; part = part->Next()) {
		if ((part->track & TRACK_BIT_WORMHOLE) == 0 || !IsRailBridgeHeadTile(part->tile)) return false;
		const TileIndex virtual_tile = TileVirtXY(part->x_pos, part->y_pos);
		if (!area.Contains(virtual_tile) || GetBridgePlatform(virtual_tile) != station ||
				GetTrainBridgeNorthEnd(part) != north) return false;
	}
	return true;
}

/** Check the actual tracks occupied by the consist, in physical chain order. */
bool TrainFitStation(const Train *v)
{
	if (IsTrainOnBuriedRail(v)) return TrainFitBuriedStation(v);
	if (TrainFitBridgeStation(v)) return true;

	if (!IsRailStationTile(v->tile) || !IsRailStationTile(v->Last()->tile) ||
			GetStationIndex(v->tile) != GetStationIndex(v->Last()->tile)) return false;
	const TrackBits occupied = GetRailStationPlatformBits(v->tile) & v->track;
	if (occupied == TRACK_BIT_NONE) return false;
	const RailPlatformPosition origin{v->tile, TrackToTrackdir(FindFirstTrack(occupied))};
	for (const auto start : {origin, origin.Reverse()}) {
		const Train *part = v;
		auto p = start;
		do {
			while (part->tile == p.tile && HasBit(part->track, p.GetTrack())) {
				part = part->Next();
				if (part == nullptr) return true;
			}
		} while (AdvanceRailPlatform(p) && (p.tile != start.tile || p.td != start.td));
	}
	return false;
}

/** Station at which a consist can wait for another coupling. */
StationID GetTrainCouplingStation(const Train *v)
{
	v = v->First();
	/* A buried platform is not in the tile map; report its own facility. */
	int buried_level = 0;
	const uint16_t facility = GetBuriedPlatformFacility(v, buried_level);
	if (IsTrainOnBuriedRail(v)) {
		return facility != UINT16_MAX && TrainFitBuriedStation(v) ? StationID{facility} : StationID::Invalid();
	}
	if (TrainFitStation(v)) return GetTrainPlatformStation(v);
	/* Coupling can leave the first engine just beyond the platform. Require
	 * every remaining part on one station, with the engine on the adjacent
	 * rail tile. Do not accept an unrelated train standing outside a station. */
	const Train *unit_main = Train::From(v->GetUnitMain());
	const Train *next = v->GetNextVehicle();
	if (!unit_main->IsEngine() || next == nullptr ||
			!IsRailStationTile(next->tile) || DistanceManhattan(v->tile, next->tile) != 1) return StationID::Invalid();
	TrackBits bare_tracks = TRACK_BIT_NONE;
	if (IsPlainRailTile(v->tile)) {
		bare_tracks = GetTrackBits(v->tile);
	} else if (IsDiagonalRailStationTile(v->tile)) {
		bare_tracks = GetRailStationTrackBits(v->tile) & ~GetRailStationPlatformBits(v->tile);
	}
	if ((bare_tracks & v->track) == TRACK_BIT_NONE) return StationID::Invalid();
	const TrackBits next_platform = GetRailStationPlatformBits(next->tile) & next->track;
	bool connected = false;
	for (DiagDirection exit : EnumRange(DiagDirection::End)) {
		if (v->tile + TileOffsByDiagDir(exit) != next->tile) continue;
		connected = (v->track & DiagdirReachesTracks(ReverseDiagDir(exit))) != TRACK_BIT_NONE &&
				(next_platform & DiagdirReachesTracks(exit)) != TRACK_BIT_NONE;
		break;
	}
	if (!connected) return StationID::Invalid();
	const StationID station = GetStationIndex(next->tile);
	return v->Primary()->last_station_visited == station && TrainFitStation(next) ? station : StationID::Invalid();
}

static uint GetDecoupleVehicleAuto(Train *v);

/** Outcome of a decouple request. */
enum class DecoupleOutcome : uint8_t {
	Failed, ///< The decouple order cannot be carried out; keep the whole train on its schedule.
	Whole,  ///< The whole train is the first part; no physical cut is made.
	Split,  ///< A physical cut produces a first and a second part.
};

/** What decoupling this consist at its current station would do. */
struct DecouplePlan {
	DecoupleOutcome outcome = DecoupleOutcome::Failed;
	StringID failure_reason = STR_NULL;
};

/**
 * Decide what a decouple order would do without changing any state.
 */
static DecouplePlan PlanDecouple(Train *v)
{
	DecouplePlan plan;
	v = v->Primary();
	Train *head = v->First();
	/* Both checks anchor at the physical chain head: the consist carrier may sit
	 * mid-chain or at the tail, and TrainFitStation otherwise only sees the part
	 * trailing the primary. */
	if (!TrainFitStation(head)) {
		Debug(desync, 1, "DecouplePlan: veh={} fail fitstation tile=({},{}) last=({},{})", v->index, TileX(v->tile), TileY(v->tile), TileX(v->Last()->tile), TileY(v->Last()->tile));
		plan.failure_reason = STR_DECOUPLE_DIAGNOSTIC_PLATFORM;
		return plan;
	}
	const Order *after_decouple = (v->orders != nullptr) ? v->orders->GetOrderAt(v->cur_implicit_order_index + 1) : nullptr;
	if (after_decouple == nullptr || !after_decouple->IsType(OT_DECOUPLE)) {
		Debug(desync, 1, "DecouplePlan: veh={} has no decouple marker behind order {}", v->index, v->cur_implicit_order_index);
		plan.failure_reason = STR_DECOUPLE_DIAGNOSTIC_ORDER;
		return plan;
	}
	uint num_decouple = after_decouple->GetNumDecouple();
	if (num_decouple == 0) num_decouple = GetDecoupleVehicleAuto(v);
	uint total_units = 0;
	for (const Train *t = head; t != nullptr; t = t->GetNextVehicle()) total_units++;
	/* A single-unit train is not a failure: the whole train is the first part.
	 * The same applies when the requested keep count covers every unit. */
	if (total_units <= 1 || num_decouple >= total_units) {
		plan.outcome = DecoupleOutcome::Whole;
		return plan;
	}
	if (GetDecoupleVehicleForCount(v, after_decouple->GetNumDecouple()) == nullptr) {
		Debug(desync, 1, "DecouplePlan: veh={} has no valid cut for {} units", v->index, num_decouple);
		plan.failure_reason = STR_DECOUPLE_DIAGNOSTIC_CUT;
		return plan;
	}
	plan.outcome = DecoupleOutcome::Split;
	return plan;
}

/**
 * Automatically determine how many vehicles to decouple.
 */
static uint GetDecoupleVehicleAuto(Train *v)
{
	/* The cut is applied relative to the physical chain head, so the count has to
	 * start there as well; the consist carrier may sit mid-chain after a couple. */
	v = v->First();
	uint engines_front = 0;
	uint engines_back = 0;
	uint units = 0;
	bool has_wagons = false;
	for (Train *t = v; t != nullptr; t = t->GetNextVehicle()) {
		units++;
		const Train *main = Train::From(t->GetUnitMain());
		if (main->IsEngine()) {
			if (has_wagons) {
				engines_back++;
			} else {
				engines_front++;
			}
		} else {
			has_wagons = true;
		}
	}
	if (engines_front > 0 && has_wagons) return engines_front;
	if (engines_back > 0 && has_wagons) return units - engines_back;
	return 1;
}

/**
 * Find the vehicle where the consist should be split.
 */
Train *GetDecoupleVehicleForCount(Train *v, uint num_decouple)
{
	if (num_decouple == 0) num_decouple = GetDecoupleVehicleAuto(v);
	Train *head = v->First();
	Train *ret = head->GetNextVehicle();
	/* The editor can query single-unit consists, unlike the execution caller. */
	if (ret == nullptr) return nullptr;

	/* The split count keeps that many units in the first part; a consist has
	 * only one fewer internal cut boundary than units, so a count covering the
	 * whole consist means "no split": the entire train stays the first part. */
	uint total_units = 0;
	for (Train *t = head; t != nullptr; t = t->GetNextVehicle()) total_units++;
	if (num_decouple >= total_units) return nullptr;

	/* GetNextVehicle() skips whole multi-part units, so the cut can never land
	 * inside a dual-headed or articulated unit. */
	for (uint i = 1; i < num_decouple && ret->GetNextVehicle() != nullptr; i++) {
		ret = ret->GetNextVehicle();
	}
	std::vector<const Train *> open_dual_heads;
	for (const Train *part = head; part != ret; part = part->Next()) {
		if (!part->IsMultiheaded() || part->other_multiheaded_part == nullptr) continue;
		auto other = std::find(open_dual_heads.begin(), open_dual_heads.end(), part->other_multiheaded_part);
		if (other == open_dual_heads.end()) {
			open_dual_heads.push_back(part);
		} else {
			open_dual_heads.erase(other);
		}
	}
	if (!open_dual_heads.empty()) return nullptr;
	return ret;
}

/** Locate the return-to-couple order for the default locomotive-only shunt.
 * Read the same cut as DecoupleTrain; never trial a split or claim a partner. */
VehicleOrderID GetPassengerSplitReturnOrder(const Train &train, VehicleOrderID split, CargoType cargo, bool already_split, const char **reason)
{
	auto reject = [reason](const char *why) {
		if (reason != nullptr) *reason = why;
		return INVALID_VEH_ORDER_ID;
	};
	const uint count = train.GetNumOrders();
	if (cargo == INVALID_CARGO || split == 0 || split >= count || train.IsExecutingSchedule()) return reject("invalid-or-temporary-plan");
	const Order &stop = *train.GetOrder(split - 1);
	const Order &marker = *train.GetOrder(split);
	if (!stop.IsType(OT_GOTO_STATION) || stop.GetDecouple() != ODF_DECOUPLE || stop.IsRefit() ||
			(stop.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) != 0 || !marker.IsType(OT_DECOUPLE) ||
			marker.GetNumDecouple() != 0 || marker.GetDecoupleFirstOrdersType() != ODOF_KEEP_ORDERS_NO_LOAD ||
			marker.GetDecoupleSecondOrdersType() != ODOF_LOAD_AND_WAIT) return reject("not-default-auto-split");

	if (!train.IsEngine()) return reject("primary-is-not-engine");
	const Train *cut = already_split ? nullptr : GetDecoupleVehicleForCount(const_cast<Train *>(&train), 0);
	if (!already_split && cut == nullptr) return reject("no-automatic-cut");
	/* DecoupleTrain leaves the primary's physical half on the moving plan.
	 * It can be behind the cut after coupling at the other end. */
	bool primary_in_rear = false;
	for (const Train *unit = cut; unit != nullptr; unit = unit->Next()) {
		if (unit == &train) { primary_in_rear = true; break; }
	}
	bool coach_side = false;
	bool after_cut = false;
	for (const Train *unit = train.First(); unit != nullptr; unit = unit->Next()) {
		if (unit == cut) after_cut = true;
		const bool waiting_side = after_cut != primary_in_rear;
		if (waiting_side && unit->IsEngine()) return reject("engine-on-waiting-side");
		if (unit->cargo_type != cargo || unit->cargo_cap == 0) continue;
		if (!waiting_side) return reject("passenger-capacity-on-moving-side");
		coach_side = true;
	}
	if (!already_split && !coach_side) return reject("passenger-consist-does-not-match-cut");

	for (uint i = 1; i < count; ++i) {
		const VehicleOrderID index = (split + i) % count;
		const Order &order = *train.GetOrder(index);
		if (order.IsType(OT_GOTO_COUPLE)) {
			if (order.GetCoupleUseWaitingSchedule()) return reject("couple-adopts-other-plan");
			if (order.HasCoupleStation() && order.GetCoupleStation() != stop.GetDestination().ToStationID()) return reject("couple-targets-other-station");
			/* An unspecified target can still return to the coaches this split
			 * creates. The forecast is untimed; live checks and actual handoff
			 * still require the same partner. */
			if (reason != nullptr) *reason = order.HasCoupleStation() ? "explicit-return" : "implicit-return";
			return index;
		}
		if (order.IsType(OT_GOTO_STATION) && order.GetDecouple() != ODF_DECOUPLE && !order.IsRefit()) continue;
		if (order.IsType(OT_GOTO_WAYPOINT) || order.IsType(OT_IMPLICIT) || order.IsType(OT_DUMMY) || order.IsType(OT_LABEL) || order.IsSlotCounterOrder()) continue;
		if (order.IsType(OT_GOTO_DEPOT) && !order.IsRefit() && !order.GetDepotOrderType().Test(OrderDepotTypeFlag::Service) &&
				(order.GetDepotActionType() & (ODATFB_HALT | ODATFB_SELL | ODATFB_UNBUNCH)) == 0) continue;
		return reject(GetOrderTypeName(order.GetType()));
	}
	return reject("no-return-order");
}

/** Enumerate representable cuts using exactly the execution order's counting rules. */
std::vector<DecoupleCut> GetDecoupleCuts(Train *v)
{
	std::vector<DecoupleCut> cuts;
	uint count = 1;
	for (Train *next = v->First()->GetNextVehicle(); next != nullptr && count <= 127; next = next->GetNextVehicle(), count++) {
		if (GetDecoupleVehicleForCount(v, count) == next) cuts.push_back({static_cast<uint8_t>(count), next});
	}
	return cuts;
}

static Train *GetDecoupleVehicle(Train *v)
{
	/* Order data lives on the primary vehicle; the unit walk must start at the
	 * physical chain head, which may be a different vehicle when the primary
	 * sits mid-chain after a couple. */
	Train *prim = v->Primary();
	/* The split count lives on the decouple marker behind the current order.
	 * A stale or misaligned index leaves no marker there (the arrival then
	 * counts as a plain stop); report "no cut" instead of dereferencing it. */
	const Order *decouple_order = (prim->orders != nullptr) ? prim->orders->GetOrderAt(prim->cur_implicit_order_index + 1) : nullptr;
	if (decouple_order == nullptr || !decouple_order->IsType(OT_DECOUPLE)) return nullptr;
	return GetDecoupleVehicleForCount(v, decouple_order->GetNumDecouple());
}

/**
 * Try to split off the rear part of the consist.
 */
/**
 * The start/stop check callback is evaluated on the primary vehicle, i.e. the
 * first engine of the (trial) chain; fall back to the chain head for
 * engine-less chains.
 */
static Train *GetStartStopCheckVehicle(Train *head)
{
	for (Train *t = head; t != nullptr; t = t->Next()) {
		if (t->IsEngine()) return t;
	}
	return head;
}

/**
 * Recompute property 0x25 user data (optionally overridden by callback 0x36)
 * for the trial chain, mirroring Train::ConsistChanged, so consist variables
 * such as var 0x42 reflect the hypothetical consist.
 */
static void RefreshTrainUserDefData(Train *head)
{
	for (Train *u = head; u != nullptr; u = u->Next()) {
		u->tcache.user_def_data = GetVehicleProperty(u, PROP_TRAIN_USER_DATA, RailVehInfo(u->engine_type)->user_def_data);
	}
}

/**
 * Make every vehicle's last-loading-station record authoritative before
 * couple/decouple surgery. When the consist does not carry the
 * LastLoadStationSeparate flag only the primary's record is maintained and the
 * per-vehicle values may be stale; propagate the primary's record so that
 * after the split each part keeps a correct, per-vehicle attribution. With
 * the flag already set every vehicle's record is authoritative and is kept.
 */
static void PropagateLastLoadingStation(Train *primary)
{
	if (primary->vehicle_flags.Test(VehicleFlag::LastLoadStationSeparate)) return;
	StationID station = primary->last_loading_station;
	StateTicks tick = primary->last_loading_tick;
	for (Train *w = primary->First(); w != nullptr; w = w->Next()) {
		w->last_loading_station = station;
		w->last_loading_tick = tick;
	}
}

/**
 * Normalize the last-loading-station records of a resulting consist part after
 * couple/decouple surgery: when all vehicles agree on the record the part can
 * keep the compact (non-separate) representation, otherwise per-vehicle records
 * are used via LastLoadStationSeparate so VehicleIncreaseStats attributes each
 * wagon's link to the station it actually loaded at.
 */
static void NormalizeLastLoadingStation(Train *primary)
{
	Train *head = primary->First();
	StationID first = head->last_loading_station;
	bool differ = false;
	for (Train *w = head; w != nullptr; w = w->Next()) {
		if (w->last_loading_station != first) {
			differ = true;
			break;
		}
	}
	if (!differ) {
		primary->last_loading_station = first;
		primary->last_loading_tick = head->last_loading_tick;
		primary->vehicle_flags.Reset(VehicleFlag::LastLoadStationSeparate);
	} else {
		primary->vehicle_flags.Set(VehicleFlag::LastLoadStationSeparate);
	}
}

/**
 * RAII guard for trial consist surgery (couple/decouple arrangement
 * validation). Snapshots the per-vehicle NewGRF caches of the involved
 * chains and the game random seed; at scope end the caches are restored and
 * a seed shift (NewGRF callbacks consuming randomness during the trial) is
 * rolled back, so every peer stays deterministic even in release builds
 * where the former assert would be a no-op.
 */
struct TrialConsistGuard {
	struct TrialCache {
		Train *vehicle;
		NewGRFCache grf_cache;
		uint8_t user_def_data;
		uint8_t cached_veh_flags;
		Vehicle *unit_main;
		Train *primary;
		uint8_t subtype;
		Direction direction;
		TileIndex tile;
		int32_t x, y, z;
		TrackBits track;
		bool driving_backwards;
		bool flipped;
		bool consist_speed_reduction;
	};

	std::vector<TrialCache> caches;
	SavedRandomSeeds seeds;
	bool restore_structure = true;

	TrialConsistGuard()
	{
		SaveRandomSeeds(&this->seeds);
	}

	void SnapshotChain(const TrainList &chain)
	{
		for (Train *t : chain) {
			this->caches.push_back({t, t->grf_cache, t->tcache.user_def_data, t->vcache.cached_veh_flags,
					t->HasUnitMain() ? t->GetUnitMain() : nullptr, t->Primary(), t->subtype, t->direction,
					t->tile, t->x_pos, t->y_pos, t->z_pos, t->track,
					t->vehicle_flags.Test(VehicleFlag::DrivingBackwards), t->flags.Test(VehicleRailFlag::Flipped),
					t->flags.Test(VehicleRailFlag::ConsistSpeedReduction)});
		}
	}

	~TrialConsistGuard()
	{
		for (const TrialCache &cache : this->caches) {
			cache.vehicle->grf_cache = cache.grf_cache;
			cache.vehicle->tcache.user_def_data = cache.user_def_data;
			cache.vehicle->vcache.cached_veh_flags = cache.cached_veh_flags;
			if (this->restore_structure) {
				cache.vehicle->SetUnitMain(cache.unit_main);
				cache.vehicle->SetPrimary(cache.primary);
				cache.vehicle->subtype = cache.subtype;
				cache.vehicle->direction = cache.direction;
				cache.vehicle->tile = cache.tile;
				cache.vehicle->x_pos = cache.x;
				cache.vehicle->y_pos = cache.y;
				cache.vehicle->z_pos = cache.z;
				cache.vehicle->track = cache.track;
				cache.vehicle->vehicle_flags.Set(VehicleFlag::DrivingBackwards, cache.driving_backwards);
			}
			cache.vehicle->flags.Set(VehicleRailFlag::Flipped, cache.flipped);
			cache.vehicle->flags.Set(VehicleRailFlag::ConsistSpeedReduction, cache.consist_speed_reduction);
		}
		if (this->seeds.random.state[0] != _random.state[0] || this->seeds.random.state[1] != _random.state[1]) {
			Debug(desync, 0, "Trial consist surgery shifted the random seed; restoring it");
			RestoreRandomSeeds(this->seeds);
		}
	}
};

static bool TryTrainDecouple(Train *v, Train *u, const std::function<bool()> &commit_footprint)
{
	/* v and u are the physical chain heads of the front and rear parts of the
	 * split. The consist carrier (primary) may sit anywhere inside either
	 * part, so the backup must cover the whole physical chain; backing up from
	 * the primary would miss the head-side vehicles and RestoreTrainBackup
	 * would permanently sever them on the failure path. */
	TrainList original_src;

	TrialConsistGuard trial_guard;

	MakeTrainBackup(original_src, v);
	trial_guard.SnapshotChain(original_src);

	Train *first_param = nullptr;

	ArrangeTrains(&first_param, nullptr, &v, u, true, false);

	/* The NewGRF caches still hold values of the pre-split consist; invalidate
	 * them so the start/stop check sees the would-be resulting parts. */
	v->InvalidateNewGRFCacheOfChain();
	u->InvalidateNewGRFCacheOfChain();
	RefreshTrainUserDefData(v);
	RefreshTrainUserDefData(u);

	bool ok = true;
	CommandCost ret = ValidateTrains(nullptr, u, v, v, true);
	ok &= !ret.Failed();

	bool cc_u = u->CanConsistChange(CCF_ARRANGE_CHECK);
	bool cc_v = v->CanConsistChange(CCF_ARRANGE_CHECK);
	ok &= cc_u && cc_v;

	/* Both resulting parts must satisfy the NewGRF start/stop check. */
	CommandCost cb_front = CheckVehicleStartStopCallback(GetStartStopCheckVehicle(v));
	CommandCost cb_rear = CheckVehicleStartStopCallback(GetStartStopCheckVehicle(u));
	ok &= !cb_front.Failed() && !cb_rear.Failed();

	if (!ok || !commit_footprint()) {
		/* Restore the train we had. */
		RestoreTrainBackup(original_src);
		v->ConsistChanged(CCF_ARRANGE_STATION);
		if (v->Primary() != nullptr) PassengerSeatInventory::InvalidateVehicle(v->Primary()->index);
		PassengerSeatInventory::InvalidateVehicle(v->index);
		if (u != nullptr) {
			if (u->Primary() != nullptr) PassengerSeatInventory::InvalidateVehicle(u->Primary()->index);
			PassengerSeatInventory::InvalidateVehicle(u->index);
		}
		return false;
	}
	/* This caller intentionally keeps a successful split for DecoupleTrain. */
	trial_guard.restore_structure = false;
	/* Splitting creates a new train front; invalidate the tick caches or the new front will not be ticked. */
	InvalidateVehicleTickCaches();
	return true;
}

/** Which parts of the consist should load after decoupling. */
static constexpr uint8_t DECOUPLE_NO_LOAD     = 0; ///< Neither part loads.
static constexpr uint8_t DECOUPLE_LOAD_FIRST  = 1; ///< Load the first part.
static constexpr uint8_t DECOUPLE_LOAD_SECOND = 2; ///< Load the second part.

static bool IsDecoupleWaitMode(OrderDecoupleOrdersFlags mode)
{
	return mode == ODOF_LOAD_AND_WAIT || mode == ODOF_WAIT_FOR_COUPLE;
}

/** Prepare the copies needed by the parts that will exist after decoupling. */
static StringID PrepareDecoupleWaitOrders(const Train *v, std::unique_ptr<OrderList> (&copies)[2], bool split_performed)
{
	const Order *decouple = v->GetOrder(v->cur_implicit_order_index + 1);
	if (decouple == nullptr || !decouple->IsType(OT_DECOUPLE)) return STR_DECOUPLE_DIAGNOSTIC_ORDER;
	const OrderDecoupleOrdersFlags modes[] = {decouple->GetDecoupleFirstOrdersType(), decouple->GetDecoupleSecondOrdersType()};
	const uint num_parts = split_performed ? 2 : 1;
	if (!IsDecoupleWaitMode(modes[0]) && !(split_performed && IsDecoupleWaitMode(modes[1]))) return STR_NULL;
	if (v->GetNumOrders() >= MAX_VEH_ORDER_ID) return STR_ERROR_TOO_MANY_ORDERS;

	uint needed = 0;
	for (uint i = 0; i < num_parts; ++i) {
		if (IsDecoupleWaitMode(modes[i])) {
			++needed;
		} else if (modes[i] == ODOF_EXECUTE_SCHEDULE || modes[i] == ODOF_LOAD_AND_SCHEDULE) {
			const OrderList *schedule = OrderList::GetIfValid(i == 0 ? decouple->GetDecoupleFirstScheduleID() : decouple->GetDecoupleSecondScheduleID());
			if (schedule != nullptr && schedule->IsPlayerCreated()) ++needed;
		}
	}
	if (!OrderList::CanAllocateItem(needed)) return STR_ERROR_NO_MORE_SPACE_FOR_ORDERS;

	for (uint i = 0; i < num_parts; ++i) {
		if (!IsDecoupleWaitMode(modes[i])) continue;
		copies[i].reset(OrderList::Create());
		OrderList *copy = copies[i].get();
		copy->GetOrderVector().reserve(v->GetNumOrders() + 1);
		for (const Order *order : v->Orders()) copy->GetOrderVector().emplace_back(*order);
		copy->passenger_tariff = v->orders->passenger_tariff;
		copy->GetScheduledDispatchScheduleSet() = v->orders->GetScheduledDispatchScheduleSet();
		copy->SetRouteOverlayColour(v->orders->GetRouteOverlayColour());
		copy->SetDispatchEnabled(v->vehicle_flags.Test(VehicleFlag::ScheduledDispatch));
		copy->SetSeparationEnabled(v->vehicle_flags.Test(VehicleFlag::TimetableSeparation));
	}
	return STR_NULL;
}

/** Install the independent copy and insert a new wait after this decouple, never deduplicating. */
static void InsertDecoupleWaitOrder(Train *v, std::unique_ptr<OrderList> &copy, VehicleOrderID wait_index)
{
	SetDecoupleWaitOrderList(v, copy.release());
	Order wait;
	wait.MakeWaitCouple();
	InsertOrder(v, std::move(wait), wait_index);
}


/**
 * Make a decoupled train part adopt a player-created order list as its own
 * schedule: both its orders and its primary order list become the schedule.
 * @param part the train part
 * @param schedule_id the schedule to adopt
 * @param load_at_station when valid, load/unload at this station on the first
 *                       pass only before running the schedule
 * @param load_order the order the part is running at the decouple station; when
 *                   given, its settings are copied onto the one-off station
 *                   order of the wrapper instead of starting from a bare one
 * @return true when the schedule was adopted
 */
static bool AdoptDecoupleSchedule(Train *part, OrderListID schedule_id, StationID load_at_station = StationID::Invalid(), const Order *load_order = nullptr)
{
	OrderList *ol = OrderList::GetIfValid(schedule_id);
	if (ol == nullptr || !ol->IsPlayerCreated() || !ol->IsVisibleToCompany(part->owner)) {
		return false;
	}


	/* Build a wrapper schedule holding an execute-schedule order for the target
	 * schedule; the part will run the target through the regular
	 * execute-schedule mechanism, restarting it after every full pass. The
	 * wrapper is a vehicle-owned list, so it is freed automatically when the
	 * part's orders are replaced or removed. */
	std::vector<Order> wrapper_orders;

	const bool load_before_schedule = load_at_station != StationID::Invalid();
	if (load_before_schedule) {
		Order station_order;
		if (load_order != nullptr && load_order->IsType(OT_GOTO_STATION)) {
			/* The one-off load has to do what the player configured for the decouple
			 * station itself, so take the whole order as a template: load types,
			 * per-cargo load/unload settings, refit cargo (including auto-refit),
			 * unload type, stop location, timings and any trace/restrict slot. */
			station_order = *load_order;
			station_order.SetDestination(load_at_station);
		} else {
			station_order.MakeGoToStation(load_at_station);
		}
		/* Splitting is driven by the OT_DECOUPLE order which follows in the original
		 * list; this copy lives in a list of its own and must not split again. */
		station_order.SetDecouple(ODF_NOTHING);
		station_order.SetNumDecouple(0);
		wrapper_orders.push_back(std::move(station_order));
	}

	/* Also the jump target of the unconditional jump appended below. */
	VehicleOrderID execute_index = static_cast<VehicleOrderID>(wrapper_orders.size());

	Order execute_order;
	execute_order.MakeExecuteSchedule();
	execute_order.SetDestination(ol->index);
	wrapper_orders.push_back(std::move(execute_order));

	if (load_before_schedule) {
		/* Jump straight back to the execute-schedule order, so the station order
		 * above is only run on the first pass. */
		Order repeat_order;
		repeat_order.MakeConditional(execute_index);
		repeat_order.SetConditionVariable(OrderConditionVariable::Unconditionally);
		wrapper_orders.push_back(std::move(repeat_order));
	}

	if (!OrderList::CanAllocateItem()) return false;

	DeleteVehicleOrders(part, false, true);

	part->orders = OrderList::Create(std::move(wrapper_orders), part);
	part->primary_order = part->orders->index;
	part->primary_order_index = INVALID_VEH_ORDER_ID;
	part->execute_schedule_stack.clear();
	part->cur_implicit_order_index = 0;
	part->cur_real_order_index = 0;
	part->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
	part->UpdateRealOrderIndex();
	part->current_order.Free();
	if (!load_before_schedule) {
		/* The part starts a fresh schedule with no one-off station stop, so the
		 * per-leg timer must not carry the elapsed inbound leg of the decouple
		 * station into the first leg of the adopted schedule. The
		 * load-before-schedule variant keeps it: its copied station order is
		 * the arrival order, and BeginLoading still has to book the inbound
		 * leg onto it. */
		part->current_order_time = 0;
		part->current_loading_time = 0;
	}

	/* The wrapper mirrors the part's dispatch/separation state while it is the home list. */
	part->orders->SetDispatchEnabled(part->vehicle_flags.Test(VehicleFlag::ScheduledDispatch));
	part->orders->SetSeparationEnabled(part->vehicle_flags.Test(VehicleFlag::TimetableSeparation));
	return true;
}



/** Assign each part's orders; return the parts requesting a post-arrival lateness reset. */
static uint8_t SplitOrders(Train *v, Train *u, uint8_t &load_trains, std::unique_ptr<OrderList> (&wait_orders)[2], uint32_t inbound_time, bool split_performed)
{
	/* The decouple marker has to sit behind the implicit index, which every
	 * caller guarantees (see #TrainEnterStation). Re-check it instead of
	 * dereferencing a possibly stale index: without the marker the two parts'
	 * order modes cannot be determined at all. */
	const Order *decouple_marker = (v->orders != nullptr) ? v->orders->GetOrderAt(v->cur_implicit_order_index + 1) : nullptr;
	if (decouple_marker == nullptr || !decouple_marker->IsType(OT_DECOUPLE)) {
		Debug(desync, 1, "SplitOrders: veh={} has no decouple marker behind order {}", v->index, v->cur_implicit_order_index);
		return 0;
	}
	uint8_t reset_lateness = 0;
	const Order after_decouple_flags = *decouple_marker;
	const VehicleOrderID wait_index = v->cur_implicit_order_index + 2;
	const BaseConsist order_state = *v;


	if (split_performed) {
		/* Both parts start with the inbound offset; only a successful independent
		 * schedule change below may request its post-arrival reset. */
		u->lateness_counter = order_state.lateness_counter;
		switch (after_decouple_flags.GetDecoupleSecondOrdersType()) {
			case ODOF_LOAD_AND_WAIT:
			case ODOF_KEEP_ORDERS:
				load_trains |= DECOUPLE_LOAD_SECOND;
				[[fallthrough]];
			case ODOF_WAIT_FOR_COUPLE:
			case ODOF_KEEP_ORDERS_NO_LOAD:
				u->orders = v->orders;
				u->primary_order = v->primary_order;
				u->primary_order_index = v->primary_order_index;
				u->execute_schedule_stack = v->execute_schedule_stack;
				/* A home list that no longer exists would leave the new part looking like it is
				 * on an execute-schedule detour; the next list allocated could then reuse that
				 * index and hand it a foreign list. Fall back to the list the part actually runs. */
				if (u->primary_order != OrderListID::Invalid() && OrderList::GetIfValid(u->primary_order) == nullptr) {
					u->primary_order = (u->orders != nullptr) ? u->orders->index : OrderListID::Invalid();
					u->primary_order_index = INVALID_VEH_ORDER_ID;
				}
				u->AddToShared(v);
				u->cur_real_order_index = v->cur_real_order_index;
				u->cur_implicit_order_index = v->cur_implicit_order_index;
				u->current_order = v->current_order;
				/* Everything that describes where the consist stands in the order list has to be
				 * taken over together with the real order index. Leaving any of it behind points
				 * the new part at the state it had before the split: the timetable index in
				 * particular then still refers to a pre-split order, and asserting that the two
				 * match (see #UpdateVehicleTimetable) aborts the game on the next station the
				 * part loads at. This applies to every mode that shares the list, not only to
				 * the ones that insert a wait order. */
				u->cur_timetable_order_index = order_state.cur_timetable_order_index;
				/* The per-leg timer is not taken over wholesale: the elapsed
				 * inbound leg to the decouple station is booked once, either
				 * already by TrainEnterStation or now by BeginLoading when this
				 * part loads here. When the part does not load, drop the timer
				 * so the leg is not charged to its first post-split leg. */
				u->current_order_time = (load_trains & DECOUPLE_LOAD_SECOND) != 0 ? inbound_time : 0;
				u->lateness_counter = order_state.lateness_counter;
				u->timetable_start = order_state.timetable_start;
				u->dispatch_records = order_state.dispatch_records;
				for (VehicleFlag flag : {VehicleFlag::TimetableStarted, VehicleFlag::AutofillTimetable,
						VehicleFlag::AutofillPreserveWaitTime, VehicleFlag::ScheduledDispatch,
						VehicleFlag::TimetableSeparation, VehicleFlag::AutomateTimetable}) {
					u->vehicle_flags.Set(flag, order_state.vehicle_flags.Test(flag));
				}
				if (wait_orders[1] != nullptr) {
					InsertDecoupleWaitOrder(u, wait_orders[1], wait_index);
				}
				if (!(load_trains & DECOUPLE_LOAD_SECOND)) u->IncrementImplicitOrderIndex();
				break;
			case ODOF_EXECUTE_SCHEDULE:
				if (AdoptDecoupleSchedule(u, after_decouple_flags.GetDecoupleSecondScheduleID()) && v != u && !after_decouple_flags.GetDecoupleKeepLateness(false)) reset_lateness |= DECOUPLE_LOAD_SECOND;
				break;
			case ODOF_LOAD_AND_SCHEDULE:
				/* Load/unload at this station once, then run the schedule, skipping
				 * the station order on all later passes. */
				load_trains |= DECOUPLE_LOAD_SECOND;
				if (AdoptDecoupleSchedule(u, after_decouple_flags.GetDecoupleSecondScheduleID(), v->last_station_visited, &v->current_order) && v != u && !after_decouple_flags.GetDecoupleKeepLateness(false)) reset_lateness |= DECOUPLE_LOAD_SECOND;
				break;
			default: NOT_REACHED();
		}
		ProcessOrders(u);
	}


	for (const Train *w = u->First(); w != nullptr; w = w->Next()) {
	}

	/* The first part may be the whole train: install its wait order and apply its
	 * schedule in both cases. */
	if (wait_orders[0] != nullptr) InsertDecoupleWaitOrder(v, wait_orders[0], wait_index);
	switch (after_decouple_flags.GetDecoupleFirstOrdersType()) {
		case ODOF_LOAD_AND_WAIT:
		case ODOF_KEEP_ORDERS:
			load_trains |= DECOUPLE_LOAD_FIRST;
			break;
		case ODOF_WAIT_FOR_COUPLE:
		case ODOF_KEEP_ORDERS_NO_LOAD:
			v->IncrementImplicitOrderIndex();
			break;
		case ODOF_EXECUTE_SCHEDULE:
			if (AdoptDecoupleSchedule(v, after_decouple_flags.GetDecoupleFirstScheduleID()) && v != u && !after_decouple_flags.GetDecoupleKeepLateness(true)) reset_lateness |= DECOUPLE_LOAD_FIRST;
			break;
		case ODOF_LOAD_AND_SCHEDULE:
			/* Load/unload at this station once, then run the schedule, skipping
			 * the station order on all later passes. */
			load_trains |= DECOUPLE_LOAD_FIRST;
			if (AdoptDecoupleSchedule(v, after_decouple_flags.GetDecoupleFirstScheduleID(), v->last_station_visited, &v->current_order) && v != u && !after_decouple_flags.GetDecoupleKeepLateness(true)) reset_lateness |= DECOUPLE_LOAD_FIRST;
			break;
		default: NOT_REACHED();
	}
	ProcessOrders(v);
	/* Runtime split/replacement created, replaced or freed order lists; no player command cleared the caches. */
	PassengerServices::ClearTickTimetable(false);
	return reset_lateness;
}

/** Split the authorized buried span in physical travel order. */
struct BuriedSplitPlan {
	bool head_part_is_rear = false;
	std::vector<UndergroundRouteStep> rear;
	std::vector<UndergroundRouteStep> front;
};

static std::optional<BuriedSplitPlan> PlanBuriedDecoupleSplit(const Train *v, const Train *cut)
{
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto claim = claims.find(v->index);
	if (claim == claims.end()) return std::nullopt;
	const auto &path = claim->second;
	const auto begin = path.route.begin() + path.first, end = path.route.begin() + path.end;
	std::array<size_t, 2> low{SIZE_MAX, SIZE_MAX}, high{};
	size_t half = 0;
	for (const Train *part = v->First(); part != nullptr; part = part->Next()) {
		if (part == cut) half = 1;
		if (!IsTrainOnBuriedRail(part)) return std::nullopt;
		const auto piece = FindTrainBuriedStep(part, begin, end);
		if (piece == end) return std::nullopt;
		const size_t index = piece - path.route.begin();
		low[half] = std::min(low[half], index);
		high[half] = std::max(high[half], index);
	}
	if (low[0] == SIZE_MAX || low[1] == SIZE_MAX) return std::nullopt;
	/* The two parts must not interleave. A cut inside one rail piece can
	 * legitimately put both parts on that piece until either moves away. */
	const size_t r = high[0] < low[1] || (high[0] == low[1] && (high[1] != low[0] || v->IsDrivingBackwards())) ? 0 : 1;
	const size_t f = 1 - r;
	if (high[r] > low[f]) return std::nullopt;
	BuriedSplitPlan plan;
	plan.head_part_is_rear = r == 0;
	plan.rear.assign(begin, path.route.begin() + low[f] + (high[r] == low[f]));
	plan.front.assign(path.route.begin() + low[f], end);
	if (!GetExtraplanarReservations().CanSplit(v->index, plan.rear, plan.front)) return std::nullopt;
	return plan;
}

/** The controller chosen for the new part after the chain trial. */
static Train *GetSplitPrimary(Train *head)
{
	Train *first_unit = nullptr;
	for (Train *part = head; part != nullptr; part = part->Next()) {
		if (part->IsEngine()) return part;
		if (first_unit == nullptr && !part->IsArticulatedPart() && !part->IsRearDualheaded()) first_unit = part;
	}
	return first_unit != nullptr ? first_unit : head;
}

/**
 * Decouple the rear part of the consist at the current station.
 * @param v The consist.
 * @param[out] consist_in_rear Set to true when the consist carrier ended up in
 *                             the rear physical part (engine-less head side),
 *                             i.e. the decoupled part is the physical front.
 * @return The head of the decoupled part, or \c v if decoupling failed.
 */
static Train *DecoupleTrain(Train *v, bool &consist_in_rear, StringID &failure_reason, DecoupleOutcome &outcome)
{
	v = v->Primary();
	consist_in_rear = false;
	failure_reason = STR_NULL;
	outcome = DecoupleOutcome::Failed;

	Train *u = GetDecoupleVehicle(v);
	{
		const Order *after_decouple = (v->orders != nullptr) ? v->orders->GetOrderAt(v->cur_implicit_order_index + 1) : nullptr;
		Debug(desync, 1, "DecoupleTrain: veh={} split u={} num={}", v->index, u != nullptr ? u->index.base() : -1,
				after_decouple != nullptr ? after_decouple->GetNumDecouple() : -1);
	}
	if (u == nullptr) {
		failure_reason = STR_DECOUPLE_DIAGNOSTIC_CUT;
		return v;
	}

	/* The physical chain head of the front part. The consist carrier may sit
	 * mid-chain (engine-less head side), so all surgery is anchored at the
	 * physical heads, never at the primary. */
	Train *front_head = v->First();
	const bool buried = IsTrainOnBuriedRail(front_head) || IsTrainOnBuriedRail(front_head->Last());
	const auto split = buried ? PlanBuriedDecoupleSplit(v, u) : std::nullopt;
	if (buried && !split.has_value()) {
		failure_reason = STR_DECOUPLE_DIAGNOSTIC_ARRANGEMENT;
		return v;
	}
	const GroupID inherited_group = v->group_id;
	std::vector<Train *> slot_holders;
	std::vector<TraceRestrictSlotID> inherited_slots;
	for (Train *part = front_head; part != nullptr; part = part->Next()) {
		std::vector<TraceRestrictSlotID> slots;
		TraceRestrictGetVehicleSlots(part->index, slots);
		if (slots.empty()) continue;
		for (TraceRestrictSlotID slot : slots) {
			if (std::find(inherited_slots.begin(), inherited_slots.end(), slot) == inherited_slots.end()) inherited_slots.push_back(slot);
		}
		slot_holders.push_back(part);
	}

	const auto commit_footprint = [&]() {
		if (!split.has_value()) return true;
		bool carrier_in_tail = false;
		for (const Train *part = u; part != nullptr; part = part->Next()) carrier_in_tail |= part == v;
		Train *const head_owner = carrier_in_tail ? GetSplitPrimary(front_head) : v;
		Train *const tail_owner = carrier_in_tail ? v : GetSplitPrimary(u);
		Train *const rear_owner = split->head_part_is_rear ? head_owner : tail_owner;
		Train *const front_owner = split->head_part_is_rear ? tail_owner : head_owner;
		if (!GetExtraplanarReservations().Split(v->index, rear_owner->index, front_owner->index, split->rear, split->front)) return false;
		if (front_owner != v) front_owner->lookahead = std::move(v->lookahead);
		return true;
	};
	if (!TryTrainDecouple(front_head, u, commit_footprint)) {
		failure_reason = STR_DECOUPLE_DIAGNOSTIC_ARRANGEMENT;
		return v;
	}
	/* The original controller still has the aggregate attribution of both
	 * halves. Copy it only after neither the arrangement nor its claim can fail. */
	if (!v->vehicle_flags.Test(VehicleFlag::LastLoadStationSeparate)) {
		for (Train *head : {front_head, u}) {
			for (Train *part = head; part != nullptr; part = part->Next()) {
				part->last_loading_station = v->last_loading_station;
				part->last_loading_tick = v->last_loading_tick;
			}
		}
	}

	/* Which physical part hosts the consist carrier? When the head side is
	 * engine-less, the primary sits in the rear part and the roles swap: the
	 * front part is the one that gets split off, while the primary's part
	 * keeps the original orders. */
	for (Train *w = u; w != nullptr; w = w->Next()) {
		if (w == v) {
			consist_in_rear = true;
			break;
		}
	}
	Train *dec_head = consist_in_rear ? front_head : u;
	Train *consist_head = consist_in_rear ? u : front_head;
	/* This train stays at the station and keeps on running the original orders. */
	v->decouple_part = 1;
	/* The decoupled part now runs a separate schedule: mark it as the second part. */
	dec_head->decouple_part = 2;

	/* The new part has its own logical controller, independent of its physical
	 * head. Keep the head marker even when the engine carrier sits behind it. */
	Train *dec_primary = GetSplitPrimary(dec_head);
	if (!dec_primary->IsEngine()) dec_primary->SetFrontWagon();
	BindTrainPrimary(dec_head, dec_primary);
	BindTrainPrimary(consist_head, v);

	/* Existing claims can belong to a marked physical head rather than the
	 * controller. Move those claims to their resulting part's primary without
	 * releasing/reacquiring them or changing ordinary slot capacity rules. */
	for (Train *holder : slot_holders) {
		Train *primary = holder->Primary();
		if (holder == primary) continue;
		TraceRestrictTransferVehicleOccupantInAllSlots(holder->index, primary->index);
		holder->vehicle_flags.Reset(VehicleFlag::HaveSlot);
		primary->vehicle_flags.Set(VehicleFlag::HaveSlot);
	}
	/* Slot claims are inherited by both parts regardless of company ownership;
	 * unlike vehicle groups, they are not tied to the original carrier's owner. */
	for (TraceRestrictSlotID slot_id : inherited_slots) {
		TraceRestrictSlot *slot = TraceRestrictSlot::Get(slot_id);
		for (Train *primary : {v, dec_primary}) {
			slot->Occupy(primary);
		}
	}
	NormalizeLastLoadingStation(dec_primary);
	NormalizeLastLoadingStation(v);
	dec_primary->decouple_part = 2;
	SetTrainGroupID(v, inherited_group);
	SetTrainGroupID(dec_primary, dec_primary->owner == v->owner ? inherited_group : DEFAULT_GROUP);

	/* The old carrier never changed identity, so only the new identity is added. */

	/* Normalise both parts from their physical heads so the primary pointers
	 * of the head-side vehicles (which sit before the primary) are refreshed
	 * too; normalising from the mid-chain primary would leave them stale. */
	NormaliseTrainHead(dec_head, CCF_COUPLE);
	NormaliseTrainHead(consist_head, CCF_COUPLE);
	GroupStatistics::CountVehicle(dec_primary, 1);

	/* The split created a new chain front; invalidate the vehicle tick caches
	 * so both parts are ticked from now on (same as couple/flip do). */
	InvalidateVehicleTickCaches();

	InvalidateWindowClassesData(WindowClass::TrainList);


	dec_head->vehstatus.Reset(VehState::Stopped);
	v->vehstatus.Reset(VehState::Stopped);
	RecordSyncEvent(NSRE_COUPLE);
	outcome = DecoupleOutcome::Split;
	return dec_head;
}

/**
 * Check whether coupling the moving consist onto the waiting consist would
 * produce a valid train, using the same backup/arrange/validate/restore logic
 * as depot vehicle moves (CmdMoveRailVehicle). No change is kept.
 * @param v_phys physical chain head of the moving train.
 * @param u_phys physical chain head of the waiting train.
 * @return true if the merged consist passes attachment validation.
 */
static bool CoupleOrderLoadOk(const Order &order, const Train *t)
{
	/* The expensive consist scan below only matters when the order actually
	 * constrains the load; ODC_ANY must not pay for it (this check runs per
	 * candidate inside the couple pathfinder). */
	switch (order.GetCoupleLoad()) {
		case ODC_ANY: return true;
		case ODC_IS_EMPTY:
		case ODC_IS_FULL: break;
		default: NOT_REACHED();
	}

	struct ConsistPart {
		uint32_t stored;
		uint16_t cargo_cap;
		CargoType cargo_type;
		uint32_t carried_tonnes;
	};
	std::vector<ConsistPart> parts;
	for (const Train *u = t->First(); u != nullptr; u = u->Next()) {
		parts.push_back({u->cargo.StoredCount(), u->cargo_cap, u->cargo_type, 0});
	}

	/* RVTransportGetPartCargoAmount() walks every vehicle in the game once per
	 * consist part, which is O(chain * vehicles) per candidate and stalls the
	 * game when the couple pathfinder probes a station platform. Gather the
	 * tonnes carried on all parts of this consist in a single global pass
	 * instead; the result is identical. */
	{
		btree::btree_map<uint32_t, size_t> host_slot;
		size_t i = 0;
		for (const Train *u = t->First(); u != nullptr; u = u->Next(), i++) {
			host_slot[u->index.base()] = i;
		}
		for (const Vehicle *v : Vehicle::Iterate()) {
			if ((v->rv_transport_flags & RVTF_TRANSPORTED) == 0) continue;
			auto it = host_slot.find(v->transported_host_part.base());
			if (it == host_slot.end()) continue;
			parts[it->second].carried_tonnes += v->transported_weight;
		}
	}

	uint cargo = 0;
	uint capacity = 0;
	for (const ConsistPart &p : parts) {
		uint amount = p.stored;
		if (p.carried_tonnes != 0 && IsValidCargoType(p.cargo_type)) {
			const CargoSpec *cs = CargoSpec::Get(p.cargo_type);
			if (cs->weight != 0) {
				amount = std::min<uint32_t>(p.stored + p.carried_tonnes * 16 / cs->weight, p.cargo_cap);
			}
		}
		cargo += amount;
		capacity += p.cargo_cap;
	}

	switch (order.GetCoupleLoad()) {
		case ODC_IS_EMPTY: return cargo == 0;
		case ODC_IS_FULL: return capacity > 0 && cargo == capacity;
		default: NOT_REACHED();
	}
}

static bool CoupleCargoOk(const Order &order, const Train *t)
{
	if (!order.HasCoupleCargoType()) return true;
	CargoType cargo_type = order.GetCoupleCargoType();
	for (const Train *v = t; v != nullptr; v = v->Next()) {
		if (v->cargo_type == cargo_type && v->cargo_cap > 0) return true;
	}
	return false;
}

static bool CoupleNumOk(const Order &order, const Train *t)
{
	if (order.GetNumCouple() == 0) return true;

	uint count = 0;
	for (const Train *u = t->First(); u != nullptr; u = u->GetNextUnit()) count++;
	return order.GetNumCouple() == count;
}

static bool CoupleSlotOk(const Order &order, const Train *t)
{
	TraceRestrictSlotID slot = order.GetCoupleSlot();
	if (slot == TraceRestrictSlotID::Invalid()) return true;
	const TraceRestrictSlot *rs = TraceRestrictSlot::GetIfValid(slot);
	if (rs == nullptr) return false;
	return rs->IsOccupant(t->index);
}

static bool CoupleSlotGroupOk(const Order &order, const Train *t)
{
	TraceRestrictSlotGroupID group = order.GetCoupleSlotGroup();
	if (group == TraceRestrictSlotGroupID::Invalid()) return true;
	const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(group);
	if (sg == nullptr) return false;
	return TraceRestrictIsVehicleInSlotGroup(sg, t->owner, t);
}

static bool CoupleGroupOk(const Order &order, const Train *t)
{
	GroupID group = order.GetCoupleGroup();
	if (group == GroupID::Invalid()) return true;
	/* Hierarchical: a consist placed in a sub-group of the selected group matches too. */
	return GroupIsInGroup(t->group_id, group);
}

void Train::ClearSplitPartner()
{
	if (this->split_partner == VehicleID::Invalid()) return;
	Train *partner = Train::GetIfValid(this->split_partner);
	if (partner != nullptr && partner->split_partner == this->index) partner->split_partner = VehicleID::Invalid();
	this->split_partner = VehicleID::Invalid();
}

/** Use physical vehicles as anchors: the order carrier and unit number can change on reversal. */
static bool IsOtherPartOfSplit(const Train *waiting, const Train *approaching)
{
	for (const Train *part = waiting->First(); part != nullptr; part = part->Next()) {
		if (part->split_partner == VehicleID::Invalid()) continue;
		const Train *other = Train::GetIfValid(part->split_partner);
		if (other != nullptr && other->split_partner == part->index && other->First() == approaching->First()) return true;
	}
	return false;
}

static bool WaitCouplePartnerSlotOk(const Order &wait_order, const Train *t)
{
	TraceRestrictSlotID slot = wait_order.GetWaitCouplePartnerSlot();
	if (slot == TraceRestrictSlotID::Invalid()) return true;
	const TraceRestrictSlot *rs = TraceRestrictSlot::GetIfValid(slot);
	if (rs == nullptr) return false;
	return rs->IsOccupant(t->index);
}

static bool WaitCouplePartnerSlotGroupOk(const Order &wait_order, const Train *t)
{
	TraceRestrictSlotGroupID group = wait_order.GetWaitCouplePartnerSlotGroup();
	if (group == TraceRestrictSlotGroupID::Invalid()) return true;
	const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(group);
	if (sg == nullptr) return false;
	return TraceRestrictIsVehicleInSlotGroup(sg, t->owner, t);
}

static bool WaitCouplePartnerGroupOk(const Order &wait_order, const Train *t)
{
	GroupID group = wait_order.GetWaitCouplePartnerGroup();
	if (group == GroupID::Invalid()) return true;
	/* Hierarchical: a consist placed in a sub-group of the selected group matches too. */
	return GroupIsInGroup(t->group_id, group);
}

/** Check the waiting train's active service number against the couple order's restriction. */
static bool CoupleServiceNumberOk(const Order &order, const Train *t)
{
	const std::string_view required = order.GetCoupleServiceNumber();
	if (required.empty()) return true;
	const std::string active = t->GetActiveServiceNumber();
	return std::string_view(active) == required;
}

static bool CoupleStationOk(const Order &order, TileIndex contact_tile)
{
	if (!order.HasCoupleStation()) return true;
	return IsRailStationTile(contact_tile) && GetStationIndex(contact_tile) == order.GetCoupleStation();
}

static CoupleCandidateResult GetCoupleVolatileConditionResult(const Train *moving, const Order &order,
		Train *rep, TileIndex contact_tile);

/** The couple order backing an active approach or an early checkpoint claim. */
static const Order *GetClaimCoupleOrder(const Train *moving)
{
	/* An unscheduled depot trip overrides the route that backed an early claim. */
	if (moving->current_order.IsType(OT_GOTO_DEPOT) && !moving->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders)) return nullptr;
	if (moving->current_order.IsType(OT_GOTO_COUPLE)) return &moving->current_order;
	if (moving->orders == nullptr) return nullptr;
	auto find_order = [](const OrderList *list, VehicleOrderID position) -> const Order * {
		if (list == nullptr) return nullptr;
		for (VehicleOrderID i = position; i < list->GetNumOrders(); ++i) {
			const Order *order = list->GetOrderAt(i);
			if (order == nullptr || !order->IsType(OT_GOTO_COUPLE) || !order->HasCoupleCheckPoint()) continue;
			for (VehicleOrderID j = 0; j <= position; ++j) {
				const Order *earlier = list->GetOrderAt(j);
				if (earlier != nullptr && (earlier->IsType(OT_GOTO_STATION) || earlier->IsType(OT_GOTO_WAYPOINT)) &&
						earlier->GetDestination().ToStationID() == order->GetCoupleCheckPoint()) return order;
			}
		}
		return nullptr;
	};
	if (const Order *order = find_order(moving->orders, moving->cur_real_order_index)) return order;
	for (auto it = moving->execute_schedule_stack.rbegin(); it != moving->execute_schedule_stack.rend(); ++it) {
		if (const Order *order = find_order(OrderList::GetIfValid(OrderListID{uint16_t(*it)}), *it >> 16)) return order;
	}
	if (moving->IsExecutingSchedule()) {
		if (const Order *order = find_order(OrderList::GetIfValid(moving->primary_order), moving->primary_order_index)) return order;
	}
	return nullptr;
}

/** A claim belongs to the two original primaries, even after joining their chains. */
static void ReleaseCoupleClaim(Train *carrier, VehicleID claimant)
{
	if (carrier->couple_claimant != claimant) return;
	carrier->couple_claimant = VehicleID::Invalid();
	carrier->couple_claim_cost = 0;
}

static void LeaveCoupleCheckpoint(Train *train)
{
	LeaveCoupleSlotQueue(train->index);
	train->couple_target = VehicleID::Invalid();
	GetExtraplanarReservations().CancelCoupleContact(train->index);
	/* Cancel only the reversal belonging to this checkpoint. */
	if (train->flags.Test(VehicleRailFlag::CoupleCheckReversePending)) train->reverse_distance = 0;
	train->flags.Reset({VehicleRailFlag::CoupleCheckReversePending, VehicleRailFlag::CoupleCheckReservationReleased, VehicleRailFlag::CoupleDirectionChecked});
}

/** Abandon a contact claim or an early checkpoint. A booked approach can
 * still lead into occupied stock after a schedule edit or depot diversion. */
void CancelTrainCoupleCheckpoint(Train *train)
{
	train = train->Primary();
	if (train->couple_target != VehicleID::Invalid() && train->current_order.IsType(OT_GOTO_COUPLE)) {
		train->flags.Set(VehicleRailFlag::CoupleApproachBraking);
	}
	if (Train *target = Train::GetIfValid(train->couple_target); target != nullptr) {
		ReleaseCoupleClaim(target->Primary(), train->index);
	}
	LeaveCoupleCheckpoint(train);
}

/** A checkpoint can hold a stopped train even after its current order changes. */
bool IsWaitingAtCoupleCheckpoint(const Train *consist)
{
	if (!consist->flags.Any({VehicleRailFlag::CoupleCheckReversePending, VehicleRailFlag::CoupleCheckReservationReleased}) ||
			consist->cur_speed != 0 || consist->reverse_distance != 0 || consist->flags.Test(VehicleRailFlag::Reversing) ||
			consist->current_order.IsType(OT_WAIT_COUPLE)) return false;

	const Order *couple = GetClaimCoupleOrder(consist);
	return couple != nullptr && couple->HasCoupleCheckPoint() && GetClaimedCoupleTarget(consist) == nullptr;
}

/**
 * Query whether the train is currently held by (or has claimed a partner for)
 * the early couple check at the checkpoint belonging to \a order.
 * Read-only probe for GUI diagnostics; no claim or reservation state is changed.
 * @param moving the consist in question.
 * @param order the GOTO_COUPLE order of \a moving that owns the check point.
 * @return true when the early check backed by \a order is engaged.
 */
bool IsCoupleCheckpointEngaged(const Train *moving, const Order *order)
{
	Train *prim = moving->Primary();
	if (GetClaimCoupleOrder(const_cast<Train *>(prim)) != order) return false;
	/* Engaged once a partner is claimed, or the checkpoint hold has taken
	 * effect: the forward reservation was released waiting for a partner,
	 * or a checkpoint reversal is still pending. */
	return prim->couple_target != VehicleID::Invalid()
			|| prim->flags.Test(VehicleRailFlag::CoupleCheckReservationReleased)
			|| prim->flags.Test(VehicleRailFlag::CoupleCheckReversePending);
}

/**
 * Check a waiting consist's exclusive claim.
 * Changing the target or any volatile order condition invalidates the claim.
 */
static Train *GetValidCoupleClaimant(const Train *carrier)
{
	Train *claimant = Train::GetIfValid(carrier->couple_claimant);
	if (claimant == nullptr) return nullptr;

	/* The claim only counts while the claimant is still approaching this
	 * consist; anything else (order left, different target, crash) releases it. */
	const Order *couple_order = GetClaimCoupleOrder(claimant);
	if (couple_order == nullptr) return nullptr;
	if (claimant->vehstatus.Test(VehState::Crashed)) return nullptr;
	Train *tgt = Train::GetIfValid(claimant->couple_target);
	if (tgt == nullptr || tgt->Primary() != carrier) return nullptr;

	/* The partner can stop qualifying at any time while we approach it (most
	 * notably it can lose its 路签 to another consist, or fill up). Note this
	 * must not go through #GetCoupleCandidateResult: that one asks
	 * #CoupleClaimBlocks, which lands back here. */
	CoupleCandidateResult vol = GetCoupleVolatileConditionResult(claimant, *couple_order, tgt->First(), tgt->tile);
	if (vol != CoupleCandidateResult::Valid) {
		/* Queries are also made by GUI diagnostics and NewGRF inspectors.
		 * Report an invalid claim without changing simulation state; the game
		 * tick's speed update / target selection performs the actual cleanup. */
		return nullptr;
	}

	return claimant;
}

/**
 * Get the couple target this moving consist has already validly claimed, if any.
 * A consist that has claimed a waiting train keeps approaching it instead of
 * re-running the couple pathfinder and re-claiming every tick; only when the
 * claim is stale (target gone, not waiting, crashed, or no longer held by this
 * consist) should the caller search afresh and re-claim.
 * @param moving the approaching consist.
 * @return the claimed contact-end vehicle, or nullptr when there is no valid claim.
 */
static Train *GetClaimedCoupleTarget(const Train *moving)
{
	Train *tgt = Train::GetIfValid(moving->couple_target);
	if (tgt == nullptr) return nullptr;
	Train *carrier = tgt->Primary();
	/* The claim is only usable while the target is still a live, waiting consist
	 * and the claim is still held by this moving consist. */
	if (carrier->vehstatus.Test(VehState::Crashed)) return nullptr;
	if (!IsHoldingForCouple(carrier)) return nullptr;
	if (GetValidCoupleClaimant(carrier) != moving->Primary()) return nullptr;
	return tgt;
}

/**
 * Whether a pass-through station or waypoint order needs to be stopped at the
 * early couple checkpoint because no waiting partner is claimed yet. Such
 * orders do not normally stop, so they rely on this to get a braking target
 * before the checkpoint is evaluated.
 */
bool TrainShouldStopAtCoupleCheckpoint(const Train *train, StationID station)
{
	if (train->type != VehicleType::Train) return false;
	const Train *prim = Train::From(train)->Primary();
	const Order &order = prim->current_order;
	if (order.IsType(OT_GOTO_STATION)) {
		if (!(order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION)) return false;
	} else if (!order.IsType(OT_GOTO_WAYPOINT)) {
		return false;
	}
	if (order.GetDestination().ToStationID() != station) return false;
	const bool waypoint = order.IsType(OT_GOTO_WAYPOINT);
	if (waypoint && order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) return false;
	if (order.ShouldStopAtStation(prim, station, waypoint)) return false;
	const Order *couple = GetClaimCoupleOrder(prim);
	if (couple == nullptr || !couple->HasCoupleCheckPoint() || couple->GetCoupleCheckPoint() != station) return false;
	return GetClaimedCoupleTarget(prim) == nullptr;
}

/** A checkpoint is only the release condition. Beyond a via point the
 * destination is the platform of the actual, mutually claimed consist. */
StationID ClaimedSurfaceCoupleStation(const Train *train, const Order &order)
{
	if (!order.IsType(OT_GOTO_COUPLE) || GetClaimCoupleOrder(train) != &order) return StationID::Invalid();
	const Train *target = GetClaimedCoupleTarget(train);
	if (target == nullptr || IsTrainOnBuriedRail(target)) return StationID::Invalid();
	return GetTrainCouplingStation(target->Primary());
}

const Train *GetCoupleClaimant(const Train *carrier)
{
	return GetValidCoupleClaimant(carrier->Primary());
}

/**
 * Check whether a waiting consist is already reserved for another train.
 * @param carrier Primary of the waiting consist.
 * @param moving the approaching consist challenging the claim.
 * @param claim_cost path cost of the challenger's route to the waiting consist.
 * @return true when the claim blocks the challenger.
 */
static bool CoupleClaimBlocks(const Train *carrier, const Train *moving, [[maybe_unused]] uint32_t claim_cost)
{
	Train *claimant = GetValidCoupleClaimant(carrier);
	if (claimant == nullptr) return false;
	if (claimant == moving->Primary()) return false;
	/* A selected partner remains exclusive, including during intermediate orders. */
	return true;
}

static Train *SelectCoupleClaimant(Train *moving, Train *carrier, Train *&contact, uint32_t &claim_cost);

void ClaimCoupleTarget(Train *moving, Train *carrier, uint32_t claim_cost)
{
	Train *prim = moving->Primary();
	if (GetClaimCoupleOrder(prim) == nullptr) return;

	Train *claimant = GetValidCoupleClaimant(carrier);
	if (claimant == prim) {
		carrier->couple_claim_cost = claim_cost;
		return;
	}
	if (claimant != nullptr) return;

	/* Only the first claim is arbitrated; never take a live claim from a train. */
	Train *contact = Train::GetIfValid(prim->couple_target);
	Train *selected = SelectCoupleClaimant(prim, carrier, contact, claim_cost);
	if (selected != prim) {
		selected->couple_target = contact->index;
		prim = selected;
	}
	LeaveCoupleSlotQueue(prim->index);
	carrier->couple_claimant = prim->index;
	carrier->couple_claim_cost = claim_cost;
	prim->flags.Reset(VehicleRailFlag::CoupleDirectionChecked);
}

/**
 * Check the *volatile* conditions of a couple order against a waiting train.
 *
 * These are all cheap state comparisons (the partner can change any of them
 * while the approaching consist is still on its way: it can lose its 路签,
 * finish loading, get refitted, drive off, ...), so they are re-checked every
 * tick for an established claim. The expensive geometric check
 * (#IsCoupleArrangementValid, which re-arranges both chains and runs the NewGRF
 * start/stop callbacks) is deliberately NOT part of this: it belongs to target
 * selection and to the actual contact, never to the per-tick claim validation.
 *
 * @param moving the approaching consist.
 * @param order the GOTO_COUPLE order of \a moving.
 * @param rep physical chain head of the waiting train.
 * @param contact_tile tile where the coupling is expected to happen.
 * @return #CoupleCandidateResult::Valid, or the first condition that fails.
 */
static CoupleCandidateResult GetCoupleVolatileConditionResult(const Train *moving, const Order &order,
		Train *rep, TileIndex contact_tile)
{
	Train *carrier = rep->Primary();

	if (!IsHoldingForCouple(carrier)) return CoupleCandidateResult::NotWaiting;
	if (!WaitCoupleSlotReady(carrier)) return CoupleCandidateResult::NotWaiting;
	if (carrier->vehstatus.Test(VehState::Crashed)) return CoupleCandidateResult::Crashed;
	if (carrier->vehstatus.Test(VehState::Stopped)) return CoupleCandidateResult::Stopped;
	if (!IsTrainCouplingAllowed(moving->owner, carrier->owner)) return CoupleCandidateResult::Owner;
	if (carrier->current_order.RequiresSplitPartner() && !IsOtherPartOfSplit(carrier, moving)) return CoupleCandidateResult::WaitSplitPartner;
	const uint16_t companies = carrier->current_order.GetWaitCoupleCompanyMask();
	if (companies != 0 && !HasBit(companies, moving->owner.base())) return CoupleCandidateResult::WaitingCompany;
	const uint8_t traction = carrier->current_order.GetWaitCoupleTraction();
	const Train *locomotive = moving->Primary();
	if (traction != 0 && (!locomotive->IsEngine() ||
			to_underlying(RailVehInfo(locomotive->engine_type)->engclass) + 1 != traction)) {
		return CoupleCandidateResult::Traction;
	}
	/* Selection criteria the waiting train imposes on the approaching consist. */
	if (!WaitCouplePartnerSlotOk(carrier->current_order, moving)) return CoupleCandidateResult::WaitPartnerSlot;
	if (!WaitCouplePartnerSlotGroupOk(carrier->current_order, moving)) return CoupleCandidateResult::WaitPartnerSlotGroup;
	if (!carrier->current_order.MatchesWaitCouplePower(moving->gcache.cached_power)) return CoupleCandidateResult::WaitPartnerPower;
	if (!WaitCouplePartnerGroupOk(carrier->current_order, moving)) return CoupleCandidateResult::WaitPartnerGroup;
	/* Compare the consist capability, not temporary shunting, signal or track limits.
	 * This read-only check is shared by checkpoint claims, routing and contact. */
	const uint moving_speed = moving->Primary()->GetDisplayMaxSpeed();
	const uint waiting_speed = carrier->GetDisplayMaxSpeed();
	if (order.GetCoupleRejectSlower() && moving_speed < waiting_speed) return CoupleCandidateResult::Slower;
	if (order.GetCoupleRejectFaster() && moving_speed > waiting_speed) return CoupleCandidateResult::Faster;
	for (uint row = 0; row < 2; row++) {
		const uint8_t comparator = order.GetCoupleSpeedComparator(row);
		if (comparator == 0) continue;
		if (comparator > 6 || order.GetCoupleSpeedUnit(row) >= 6 || !OrderConditionCompare(static_cast<OrderConditionComparator>(comparator - 1),
				ConvertKmhishSpeedToIntegerDisplaySpeed(waiting_speed, order.GetCoupleSpeedUnit(row)), order.GetCoupleSpeedValue(row))) return CoupleCandidateResult::SpeedRange;
	}
	if (!CoupleOrderLoadOk(order, rep)) return CoupleCandidateResult::Load;
	if (!CoupleCargoOk(order, rep)) return CoupleCandidateResult::Cargo;
	if (!CoupleNumOk(order, rep)) return CoupleCandidateResult::UnitCount;
	if (!CoupleSlotOk(order, carrier)) return CoupleCandidateResult::Slot;
	if (!CoupleSlotGroupOk(order, carrier)) return CoupleCandidateResult::SlotGroup;
	if (!CoupleGroupOk(order, carrier)) return CoupleCandidateResult::Group;
	if (!CoupleServiceNumberOk(order, carrier)) return CoupleCandidateResult::ServiceNumber;
	const StationID platform = GetTrainCouplingStation(rep);
	if (order.HasCoupleStation() && platform != order.GetCoupleStation() &&
			(IsTrainOnBuriedRail(rep) || !CoupleStationOk(order, contact_tile))) return CoupleCandidateResult::Station;
	if (platform == StationID::Invalid()) return CoupleCandidateResult::Platform;
	return CoupleCandidateResult::Valid;
}

std::vector<const Train *> GetBuriedCoupleContactEnds(const Train *moving)
{
	if (!moving->current_order.IsType(OT_GOTO_COUPLE)) return {};
	if (const Train *claimed = GetClaimedCoupleTarget(moving); claimed != nullptr) return {claimed};
	std::vector<const Train *> ends;
	for (Train *carrier : GetCoupleSearchTrains()) {
		if (carrier == moving || !IsHoldingForCouple(carrier) || CoupleClaimBlocks(carrier, moving, UINT32_MAX)) continue;
		Train *first = carrier->First();
		if (carrier->owner != moving->owner && !IsTrainCouplingAllowed(moving->owner, carrier->owner)) continue;
		if (!IsCoupleArrangementValid(moving->First(), first)) continue;
		std::set<const Train *> visited;
		for (Train *end : {first, carrier->Last()}) {
			if (!visited.insert(end).second) continue;
			TileIndex contact_tile = end->tile;
			if (IsTrainOnBuriedRail(end)) {
				const auto piece = GetTrainBuriedPosition(end);
				if (!piece.has_value()) continue;
				contact_tile = piece->tile;
			} else if ((end->track & TRACK_BIT_WORMHOLE) != 0) {
				contact_tile = TileVirtXY(end->x_pos, end->y_pos);
			}
			if (GetCoupleVolatileConditionResult(moving, moving->current_order, first, contact_tile) != CoupleCandidateResult::Valid) continue;
			ends.push_back(end);
		}
	}
	return ends;
}

bool ClaimBuriedCoupleTarget(Train *moving, const Train *contact, uint32_t cost)
{
	if (GetClaimedCoupleTarget(moving) != nullptr && moving->couple_target != contact->index) return false;
	moving->couple_target = contact->index;
	ClaimCoupleTarget(moving, const_cast<Train *>(contact->Primary()), cost);
	if (GetClaimedCoupleTarget(moving) == contact) return true;
	moving->couple_target = VehicleID::Invalid();
	return false;
}

/** Check passenger forecast partners without running a trial arrangement or claiming a train. */
bool CanProjectPassengerCouple(const Train &moving, const Order &order, const Train &waiting)
{
	if (const Train *claimant = GetCoupleClaimant(&waiting); claimant != nullptr && claimant != &moving) return false;
	if (const Train *target = Train::GetIfValid(moving.couple_target); target != nullptr && target->Primary() != &waiting) return false;
	Train *first = waiting.First();
	return GetCoupleVolatileConditionResult(&moving, order, first, first->tile) == CoupleCandidateResult::Valid ||
			GetCoupleVolatileConditionResult(&moving, order, first, waiting.Last()->tile) == CoupleCandidateResult::Valid;
}

/** Necessary conditions only; a negative result proves that no route can couple. */
bool HasPotentialCoupleTarget(const Train *moving)
{
	moving = moving->Primary();
	if (!moving->current_order.IsType(OT_GOTO_COUPLE)) return false;
	/* Avoid a fleet scan on every retry while the required slot is empty. */
	if (moving->current_order.HasCoupleSlot()) {
		const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(moving->current_order.GetCoupleSlot());
		if (slot == nullptr || slot->occupants.empty()) return false;
	}
	/* Do not cache a negative result: a target can start waiting, change cargo,
	 * regain a slot, or lose another claimant during this same game tick. This
	 * only rejects impossible destinations; YAPF still verifies reachability,
	 * arrangement and the best direction for every surviving candidate. */
	const Train *claimed = GetClaimedCoupleTarget(moving);
	if (claimed != nullptr) return true;
	for (const Train *candidate : GetCoupleSearchTrains()) {
		if (candidate == moving || !IsHoldingForCouple(candidate)) continue;
		if (CoupleClaimBlocks(candidate, moving, UINT32_MAX)) continue;
		Train *first = candidate->First();
		const auto result = GetCoupleVolatileConditionResult(moving, moving->current_order, first, first->tile);
		if (result == CoupleCandidateResult::Valid) return true;
		/* A long waiting consist can straddle two stations. The contact tile used
		 * by the pathfinder may match the station order even when the head does not. */
		if (result == CoupleCandidateResult::Station && moving->current_order.HasCoupleStation()) {
			for (const Train *unit = first->Next(); unit != nullptr; unit = unit->Next()) {
				if (CoupleStationOk(moving->current_order, unit->tile)) return true;
			}
		}
	}
	return false;
}

/**
 * Validate a waiting train as a coupling partner for the moving consist and
 * return the end of its chain expected to make contact first.
 * @param moving the approaching consist.
 * @param rep physical chain head of the waiting train.
 * @param contact_tile tile where the coupling is expected to happen.
 * @param respect_claim when true, a waiting train already claimed by another
 *   approaching consist is rejected (target selection); the claim is ignored
 *   on the physical contact paths so a reached partner always couples.
 * @param claim_cost path cost of the moving consist's route when selecting.
 * @return the contact-end vehicle of the waiting train, or nullptr if invalid.
 */
CoupleCandidateResult GetCoupleCandidateResult(const Train *moving, const Order &order,
		Train *rep, TileIndex contact_tile, bool respect_claim, uint32_t claim_cost)
{
	Train *carrier = rep->Primary();

	if (!order.IsType(OT_GOTO_COUPLE)) return CoupleCandidateResult::NotCoupleOrder;
	if (respect_claim && CoupleClaimBlocks(carrier, moving, claim_cost)) return CoupleCandidateResult::Claimed;
	CoupleCandidateResult volatile_result = GetCoupleVolatileConditionResult(moving, order, rep, contact_tile);
	if (volatile_result != CoupleCandidateResult::Valid) return volatile_result;
	if (!IsCoupleArrangementValid(const_cast<Train *>(moving), rep)) return CoupleCandidateResult::Arrangement;
	return CoupleCandidateResult::Valid;
}

/** The surface tile above a buried checkpoint may belong to a different facility. */
bool IsAtCoupleCheckpoint(const Train *front, StationID point)
{
	if (IsTrainOnBuriedRail(front)) return GetBuriedPlatformPosition(front, point.base()).has_value();
	return RailPlatformPosition{front->tile, front->GetVehicleTrackdir()}.IsPlatform() && GetStationIndex(front->tile) == point;
}

/** Only compete before departure, after loading/reversal is complete. */
static const Order *GetReadyCoupleOrder(const Train *train, bool arriving_at_checkpoint = false)
{
	if (!train->IsPrimaryVehicle() || train->IsVirtualOrCarried() || !IsValidTile(train->tile) ||
			!IsValidTile(train->GetMovingFront()->tile) || !train->railtypes.Any() ||
			train->IsInDepot() || train->GetMovingFront()->IsInDepot() || train->reverse_distance != 0 ||
			train->vehstatus.Any({VehState::Stopped, VehState::Crashed}) ||
			train->flags.Any({VehicleRailFlag::ConsistBreakdown, VehicleRailFlag::Reversing}) || train->gcache.cached_power == 0) return nullptr;
	/* The checkpoint flag is set only once its arrival and reversal work has
	 * completed and it is actually waiting for a partner, not while loading. */
	if (train->current_order.IsType(OT_GOTO_COUPLE)) return train->cur_speed == 0 ? &train->current_order : nullptr;
	if (!arriving_at_checkpoint && (train->cur_speed != 0 || !train->flags.Test(VehicleRailFlag::CoupleCheckReservationReleased))) return nullptr;
	const Order *couple = GetClaimCoupleOrder(train);
	if (couple == nullptr || !couple->HasCoupleCheckPoint()) return nullptr;
	/* Passing the entire reverse waypoint can advance the order index. The
	 * pending flag still identifies the completed checkpoint until departure. */
	if (train->flags.Test(VehicleRailFlag::CoupleCheckReversePending)) return couple;
	const Order *current = train->orders != nullptr ? train->GetOrder(train->cur_real_order_index) : nullptr;
	if (couple == nullptr || current == nullptr || !couple->HasCoupleCheckPoint() ||
			(!current->IsType(OT_GOTO_STATION) && !current->IsType(OT_GOTO_WAYPOINT)) ||
			current->GetDestination() != couple->GetCoupleCheckPoint()) return nullptr;
	if (IsAtCoupleCheckpoint(train->GetMovingFront(), couple->GetCoupleCheckPoint())) return couple;
	if (train->current_order.IsAnyLoadingType() && train->last_station_visited == couple->GetCoupleCheckPoint()) return couple;
	return nullptr;
}

/** A checkpoint claim can resume through ordinary intermediate waypoints.
 * ProcessOrders does not permit automatic reversing for such an order change,
 * so explicitly resolve the first post-checkpoint leg once. Do not consume the
 * check while a saved pending reversal still has its completed checkpoint as
 * the real order: ProcessOrders can restore it before advancing next tick. */
static bool ShouldCheckCoupleCheckpointDirection(const Train *train)
{
	if (train->couple_target == VehicleID::Invalid() || train->reverse_distance != 0 ||
			train->flags.Any({VehicleRailFlag::Reversing, VehicleRailFlag::CoupleDirectionChecked, VehicleRailFlag::JustDecoupled}) ||
			(!train->current_order.IsType(OT_GOTO_WAYPOINT) && !train->current_order.IsType(OT_GOTO_STATION))) return false;
	/* A blocked direction check must not consume this claim's one-shot retry. */
	if (_settings_game.difficulty.train_flip_reverse_allowed == TrainFlipReversingAllowed::EndOfLineOnly ||
			train->GetMovingFront()->track == TRACK_BIT_DEPOT) return false;
	const Order *couple = GetClaimCoupleOrder(train);
	if (couple == nullptr || !couple->HasCoupleCheckPoint() ||
			train->current_order.GetDestination().ToStationID() == couple->GetCoupleCheckPoint()) return false;
	const uint interval = std::max<uint>(1, _settings_game.pf.path_backoff_interval);
	if (train->cur_speed != 0 && _scaled_tick_counter % interval != train->index.base() % interval) return false;
	return GetClaimedCoupleTarget(train) != nullptr;
}

/** Update membership only from simulation events, never from a GUI or path query. */
static void UpdateCoupleSlotWait(const Train *train, bool legacy = false)
{
	const CoupleSlotWait *previous = GetCoupleSlotWait(train->index);
	const Order *order = train->couple_target == VehicleID::Invalid() ? GetReadyCoupleOrder(train) : nullptr;
	if (order == nullptr || !order->HasCoupleSlot()) {
		if (previous != nullptr) LeaveCoupleSlotQueue(train->index);
		return;
	}

	const auto slot = order->GetCoupleSlot();
	const auto checkpoint = order->GetCoupleCheckPoint();
	if (previous != nullptr && previous->slot == slot && previous->checkpoint == checkpoint) return;

	uint64_t since = _scaled_tick_counter;
	/* Old saves have no ready tick. Only an already held waypoint wait has
	 * a usable arrival clock. Never credit the travel time of a GO_TO order. */
	if (legacy && train->current_order.IsType(OT_WAITING) && train->flags.Test(VehicleRailFlag::CoupleCheckReversePending)) {
		since -= std::min<uint64_t>(since, train->current_order_time);
	}
	SetCoupleSlotWait(train->index, {slot, checkpoint, since});
}

void RestoreLegacyCoupleSlotWaits()
{
	for (const Train *train : Train::Iterate()) {
		if (train->flags.Test(VehicleRailFlag::CoupleCheckReservationReleased)) UpdateCoupleSlotWait(train, true);
	}
}

/** Power arbitration is opt-in through either speed bound of this coupling order. */
static bool HasCoupleSpeedCheck(const Order &order)
{
	return order.GetCoupleRejectSlower() || order.GetCoupleRejectFaster() ||
			order.GetCoupleSpeedComparator(0) != 0 || order.GetCoupleSpeedComparator(1) != 0;
}

/** Speed fit precedes power; full power priority only applies to an exact speed match. */
static auto GetCoupleClaimPriority(const Train *train, uint waiting_speed)
{
	const uint speed = train->GetDisplayMaxSpeed();
	const uint gap = speed > waiting_speed ? speed - waiting_speed : waiting_speed - speed;
	return std::make_tuple(gap, speed > waiting_speed, gap == 0 ? UINT32_MAX - train->gcache.cached_power : 0u);
}

/** For slower wagons, slightly favour a lower-powered overspeed locomotive;
 * underspeed locomotives retain their small high-power preference. Both are
 * bounded below one tile, never an unconditional power rank. Integer arithmetic
 * is deterministic; native path costs and reservations are unchanged. */
static int64_t GetCoupleClaimRouteScore(const Train *train, uint32_t cost, uint waiting_speed)
{
	const uint speed = train->GetDisplayMaxSpeed();
	if (speed == waiting_speed) return cost;
	const uint64_t power = train->gcache.cached_power;
	const uint power_weight = power * YAPF_TILE_LENGTH / (power + 5000);
	return speed > waiting_speed ? int64_t(cost) + power_weight : int64_t(cost) - power_weight;
}

/** Resolve ready competitors without changing their orders, claims or reservations. */
static Train *SelectCoupleClaimant(Train *moving, Train *carrier, Train *&contact, uint32_t &claim_cost)
{
	const Order *order = GetReadyCoupleOrder(moving, true);
	if (order == nullptr || contact == nullptr || contact->Primary() != carrier) return moving;
	const bool speed_check = HasCoupleSpeedCheck(*order);
	const auto slot = order->GetCoupleSlot();
	const auto queue = _couple_slot_queues.find(slot);
	if (!speed_check && queue == _couple_slot_queues.end()) return moving;

	/* Compare only once a real unclaimed partner exists. Timetables, motion
	 * and route probes never advance the queue clock. */
	const uint waiting_speed = carrier->GetDisplayMaxSpeed();
	auto priority_of = [&](const Train *train, const Order &criteria) {
		const auto fit = speed_check ? GetCoupleClaimPriority(train, waiting_speed) : std::make_tuple(0u, false, 0u);
		const auto *wait = GetCoupleSlotWait(train->index);
		const bool queued = wait != nullptr && wait->slot == criteria.GetCoupleSlot() && wait->checkpoint == criteria.GetCoupleCheckPoint();
		return std::tuple_cat(fit, std::make_tuple(queued ? wait->since : _scaled_tick_counter));
	};
	const auto original_priority = priority_of(moving, *order);
	struct Candidate {
		Train *train;
		const Order *criteria;
		decltype(priority_of(moving, *order)) priority;
		uint distance;
	};
	std::vector<Candidate> candidates;
	auto consider = [&](Train *other) {
		if (other == nullptr || other == moving) return;
		const Order *criteria = GetReadyCoupleOrder(other);
		if (criteria == nullptr || HasCoupleSpeedCheck(*criteria) != speed_check) return;
		if (!speed_check && criteria->GetCoupleSlot() != slot) return;
		const auto priority = priority_of(other, *criteria);
		if (priority > original_priority || GetClaimedCoupleTarget(other) != nullptr) return;
		if (GetCoupleVolatileConditionResult(other, *criteria, carrier->First(), contact->tile) != CoupleCandidateResult::Valid) return;
		candidates.push_back({other, criteria, priority, DistanceManhattan(other->tile, carrier->tile)});
	};
	if (speed_check) {
		/* Speed-filtered orders also compete across overlapping slot groups. */
		for (Train *other : GetCoupleSearchTrains()) consider(other);
	} else {
		for (VehicleID id : queue->second) consider(Train::GetIfValid(id));
	}
	if (candidates.empty()) return moving;
	/* Only the first bounded set will be searched. Partial sorting preserves the
	 * same deterministic winners without sorting the unused fleet tail. */
	static constexpr uint MAX_PROBES = 16;
	static constexpr uint MAX_QUERY_NODES = 1024;
	const size_t count = std::min<size_t>(candidates.size(), MAX_PROBES);
	std::partial_sort(candidates.begin(), candidates.begin() + count, candidates.end(), [](const Candidate &a, const Candidate &b) {
		return std::tie(a.priority, a.distance, a.train->index) < std::tie(b.priority, b.distance, b.train->index);
	});

	Train *best = moving;
	auto best_priority = original_priority;
	bool best_route_known = claim_cost != 0;
	for (size_t i = 0; i < count; ++i) {
		const Candidate &candidate = candidates[i];
		Train *other = candidate.train;
		if (candidate.priority > best_priority) break;
		if (candidate.priority == best_priority && !best_route_known) {
			Train *own_end = nullptr;
			uint32_t own_cost = 0;
			if (YapfTrainCoupleTrack(best, true, &own_end, &own_cost, order, carrier, MAX_QUERY_NODES) == INVALID_TRACK || own_end == nullptr) break;
			claim_cost = own_cost;
			best_route_known = true;
		}
		Train *end = nullptr;
		uint32_t cost = 0;
		/* Explicit criteria avoid temporarily changing a checkpoint's active order. */
		if (YapfTrainCoupleTrack(other, true, &end, &cost, candidate.criteria, carrier, MAX_QUERY_NODES) == INVALID_TRACK || end == nullptr) continue;
		if (candidate.priority == best_priority) {
			auto route_key = [&](const Train *train, uint32_t distance) {
				const int64_t score = speed_check ? GetCoupleClaimRouteScore(train, distance, waiting_speed) : distance;
				return std::make_tuple(score, distance, train->index);
			};
			if (route_key(other, cost) >= route_key(best, claim_cost)) continue;
		}
		best = other;
		best_priority = candidate.priority;
		contact = end;
		claim_cost = cost;
		best_route_known = true;
	}

	return best;
}

/** Bounded soft preference, in tiles: matching speed never makes another valid partner ineligible. */
uint GetCoupleSpeedPreferencePenalty(const Train *moving, const Train *waiting, const Order *criteria)
{
	const uint a = moving->Primary()->GetDisplayMaxSpeed();
	const uint b = waiting->Primary()->GetDisplayMaxSpeed();
	const uint gap = a > b ? a - b : b - a;
	const uint penalty = std::min<uint>((gap + 3) / 4, 24);
	/* Only enabled speed checks reduce distance's relative influence (4/5).
	 * Integer scoring stays deterministic and bounded at 30 tiles. Preserve
	 * the previous disabled-order score and the ordinary route-cost metric. */
	return HasCoupleSpeedCheck(criteria != nullptr ? *criteria : moving->current_order) ? (penalty * 5 + 3) / 4 : penalty;
}

/** Select a checkpoint partner deterministically, avoiding expensive checks for worse candidates. */
Train *FindBestCoupleCheckpointTarget(Train *moving, const Order &couple)
{
	Train *best = nullptr;
	std::tuple<uint64_t, uint, uint32_t, uint32_t> best_key{};
	auto consider = [&](Train *candidate) {
		if (candidate == nullptr || !candidate->IsPrimaryVehicle() || !candidate->current_order.IsType(OT_WAIT_COUPLE) ||
				candidate == moving->Primary() || candidate->vehstatus.Test(VehState::Crashed)) return;
		const uint penalty = GetCoupleSpeedPreferencePenalty(moving, candidate, &couple);
		for (Train *end : {candidate->First(), candidate->First()->Last()}) {
			const uint distance = DistanceManhattan(end->tile, moving->tile);
			const auto key = std::make_tuple(uint64_t(distance) + penalty, penalty, candidate->index.base(), end->index.base());
			if (best != nullptr && key >= best_key) continue;
			if (GetCoupleCandidateResult(moving, couple, candidate->First(), end->tile, true, 0) != CoupleCandidateResult::Valid) continue;
			best = end;
			best_key = key;
		}
	};
	/* CoupleSlotOk requires the waiting primary itself to be an occupant.
	 * An empty slot therefore costs one lookup, even for a large fleet. */
	if (couple.HasCoupleSlot()) {
		const auto *slot = TraceRestrictSlot::GetIfValid(couple.GetCoupleSlot());
		if (slot != nullptr) {
			for (VehicleID id : slot->occupants) consider(Train::GetIfValid(id));
		}
	} else {
		for (Train *candidate : GetCoupleSearchTrains()) consider(candidate);
	}
	return best;
}

/** A stopped engine can already be on the approach to the waiting stock.
 * In that case the PBS origin is at the far end of the platform. Searching
 * from both cabs first can choose a detour, then choose the reverse of it
 * on the next tick. Honour only a real, uncontested, zero-length route. */
static bool ResumeReservedCoupleApproach(Train *train)
{
	const Train *front = train->GetMovingFront();
	if (!train->current_order.IsType(OT_GOTO_COUPLE) || train->cur_speed != 0 || IsTrainOnBuriedRail(front) ||
			(front->track & TRACK_BIT_ALL) == TRACK_BIT_NONE || train->flags.Test(VehicleRailFlag::JustDecoupled)) return false;
	Train *carrier = FindForeignTrainOnReservation(train);
	if (carrier == nullptr || !IsHoldingForCouple(carrier)) return false;
	const Train *target = GetClaimedCoupleTarget(train);
	uint32_t cost = 0;
	if (target == nullptr) {
		Train *contact = nullptr;
		if (train->couple_target != VehicleID::Invalid() ||
				YapfTrainCoupleTrack(train, true, &contact, &cost, nullptr, carrier, 1) == INVALID_TRACK ||
				contact == nullptr || cost != 0) return false;
		target = contact;
	}
	bool reached = false;
	const Train *blocker = FindForeignTrainOnReservation(train, [&](const Train *part) {
		if (part == target) reached = true;
		return part->Primary() == target->Primary();
	});
	if (!reached || blocker != nullptr) return false;
	if (front->tile == target->tile) {
		const auto delta = CoupleMotionDelta(front);
		if ((target->x_pos - front->x_pos) * delta.x + (target->y_pos - front->y_pos) * delta.y <= 0) return false;
	}
	if (train->couple_target != target->index) {
		train->couple_target = target->index;
		ClaimCoupleTarget(train, carrier, cost);
		if (GetClaimedCoupleTarget(train) != target) {
			train->couple_target = VehicleID::Invalid();
			return false;
		}
	}
	train->flags.Set(VehicleRailFlag::CoupleDirectionChecked);
	return true;
}

/** A locomotive can still be at the designated checkpoint after the order
 * advanced. Do not make it wait for the throat to clear before competing
 * with checkpoint callers for a newly available consist. Probe only, without
 * booking track or advancing the regular reservation retry. */
static void TryClaimAtBlockedCoupleCheckpoint(Train *train)
{
	const Order &order = train->current_order;
	if (!order.IsType(OT_GOTO_COUPLE) || !order.HasCoupleCheckPoint() || !order.HasCoupleSlot() ||
			train->cur_speed != 0 || train->couple_target != VehicleID::Invalid()) return;
	if (!IsAtCoupleCheckpoint(train->GetMovingFront(), order.GetCoupleCheckPoint())) return;
	const auto *slot = TraceRestrictSlot::GetIfValid(order.GetCoupleSlot());
	if (slot == nullptr || slot->vehicle_type != VehicleType::Train) return;
	for (VehicleID id : slot->occupants) {
		const Train *carrier = Train::GetIfValid(id);
		if (carrier == nullptr || carrier == train || !IsHoldingForCouple(carrier) || GetValidCoupleClaimant(carrier) != nullptr) continue;
		Train *contact = nullptr;
		uint32_t cost = 0;
		if (DoTrainCouplePathfind(train, &contact, &cost) != INVALID_TRACK && contact != nullptr) {
			train->couple_target = contact->index;
			ClaimCoupleTarget(train, contact->Primary(), cost);
			if (GetClaimedCoupleTarget(train) == nullptr) train->couple_target = VehicleID::Invalid();
		}
		return;
	}
}

/** Select and exclusively claim a matching waiting consist, or report that no partner is ready. */
static void ClearCoupleCheckpointHold(Train *moving)
{
	const bool was_stuck = moving->flags.Test(VehicleRailFlag::Stuck);
	moving->flags.Reset({VehicleRailFlag::CoupleCheckReservationReleased, VehicleRailFlag::Stuck, VehicleRailFlag::WaitingRestriction});
	if (was_stuck) {
		moving->wait_counter = 0;
		SetWindowWidgetDirty(WindowClass::VehicleView, moving->index, WID_VV_START_STOP);
	}
}

static bool ClaimOrWaitForCoupleOrder(Train *moving, const Order &couple, bool allow_stop = true)
{
	if (GetClaimedCoupleTarget(moving) != nullptr) {
		ClearCoupleCheckpointHold(moving);
		return false;
	}
	if (Train *target = FindBestCoupleCheckpointTarget(moving, couple); target != nullptr) {
		moving->couple_target = target->index;
		ClaimCoupleTarget(moving, target->Primary(), 0);
		if (GetClaimedCoupleTarget(moving) != nullptr) {
			ClearCoupleCheckpointHold(moving);
			return false;
		}
		moving->couple_target = VehicleID::Invalid();
	}
	/* Without an available partner, a moving train only reports the pending
	 * wait; the checkpoint stop itself is handled by the normal stopping path. */
	if (!allow_stop) return true;
	/* The checkpoint can be several orders before the actual couple order.
	 * Stop and release its existing forward reservation just as an unmatched
	 * OT_GOTO_COUPLE does, so other trains may use the route while we wait. */
	moving->cur_speed = 0;
	moving->subspeed = 0;
	/* Only release once. Repeating this walk after another train reserves the
	 * newly freed route could otherwise clear that train's reservation. */
	if (!moving->flags.Test(VehicleRailFlag::CoupleCheckReservationReleased)) {
		const bool buried = IsTrainOnBuriedRail(moving->GetMovingFront());
		if (!buried) moving->lookahead.reset();
		if (buried ? TryReleaseBuriedReservationForHold(moving) : TryReleaseTrainReservationForHold(moving)) {
			if (buried) moving->lookahead.reset();
			moving->flags.Set(VehicleRailFlag::CoupleCheckReservationReleased);
			UpdateCoupleSlotWait(moving);
		}
	}
	MarkTrainAsStuck(moving);
	return true;
}

bool TrainShouldWaitForCoupleAtCheckpoint(Train *moving, bool *at_checkpoint, StationID arrived, bool allow_stop)
{
	if (at_checkpoint != nullptr) *at_checkpoint = false;
	if (moving->current_order.IsType(OT_GOTO_DEPOT)) return false;
	if (moving->orders == nullptr || moving->vehstatus.Test(VehState::Crashed)) return false;
	const Order *current = moving->GetOrder(moving->cur_real_order_index);
	if (current == nullptr || (!current->IsType(OT_GOTO_STATION) && !current->IsType(OT_GOTO_WAYPOINT))) return false;
	const Train *front = moving->GetMovingFront();
	/* A stop waypoint brakes normally; only hold there once it has stopped or arrived. */
	if (current->IsType(OT_GOTO_WAYPOINT) && current->GetWaypointFlags().Test(OrderWaypointFlag::Stop) && moving->cur_speed != 0 && !allow_stop) return false;
	const StationID point = current->GetDestination().ToStationID();
	if (arrived != StationID::Invalid()) {
		if (arrived != point) return false;
	} else if (moving->current_order.IsType(OT_LOADING) && current->IsType(OT_GOTO_STATION) && moving->last_station_visited == point && moving->cur_speed == 0) {
		/* A long train may have its moving front beyond the platform tile while
		 * loading. The active station order still identifies the checkpoint. */
	} else if (!IsAtCoupleCheckpoint(front, point)) {
		return false;
	}
	const Order *couple = nullptr;
	for (VehicleOrderID i = moving->cur_real_order_index + 1; i < moving->GetNumOrders(); ++i) {
		const Order *next = moving->GetOrder(i);
		if (next != nullptr && next->IsType(OT_GOTO_COUPLE) && next->HasCoupleCheckPoint() && next->GetCoupleCheckPoint() == current->GetDestination().ToStationID()) { couple = next; break; }
	}
	if (couple == nullptr) return false;
	if (at_checkpoint != nullptr) *at_checkpoint = true;
	if (current->IsType(OT_GOTO_WAYPOINT) && current->GetWaypointFlags().Test(OrderWaypointFlag::Reverse) && moving->reverse_distance > 0) {
		moving->flags.Set(VehicleRailFlag::CoupleCheckReversePending);
		return false;
	}
	return ClaimOrWaitForCoupleOrder(moving, *couple, allow_stop);
}

Train *ValidateCoupleCandidate(const Train *moving, Train *rep, TileIndex contact_tile,
		bool respect_claim, uint32_t claim_cost, const Order *criteria)
{
	const Order &order = criteria != nullptr ? *criteria : moving->Primary()->current_order;
	if (GetCoupleCandidateResult(moving, order, rep, contact_tile, respect_claim, claim_cost) != CoupleCandidateResult::Valid) return nullptr;

	/* The waiting train's closest end to the contact point is met first. */
	Train *first = rep;
	Train *last = rep->Last();
	return DistanceManhattan(first->tile, contact_tile) <= DistanceManhattan(last->tile, contact_tile) ? last : first;
}

/**
 * Scan a station platform for a valid coupling partner.
 * @param moving the approaching consist.
 * @param tile tile the couple pathfinder wants to reach.
 * @param td trackdir of arrival.
 * @param respect_claim whether an existing couple claim on the waiting train
 *   blocks this consist (see #ValidateCoupleCandidate).
 * @param claim_cost path cost of the moving consist's route when selecting.
 * @return contact-end vehicle of a waiting train, or nullptr.
 */
Train *ResolveCoupleTargetStation(const Train *moving, TileIndex tile, Trackdir td,
		bool respect_claim, uint32_t claim_cost, const Order *criteria, const Train *only_target)
{
	if (!IsRailStationTile(tile)) return nullptr;

	Train *best = nullptr;
	std::vector<VehicleID> seen;
	std::tuple<uint64_t, uint, uint32_t> best_key{};
	std::optional<bool> best_clear;
	const RailPlatformPosition origin{tile, ReverseTrackdir(td)};
	for (auto p = origin; p.IsContinuationOf(origin); p = p.Next()) {
		for (Train *t : VehiclesOnTile<VehicleType::Train>(p.tile)) {
			if (IsTrainInUndergroundLayer(t)) continue;
			if (!HasBit(t->track, p.GetTrack()) || t->vehstatus.Test(VehState::Crashed)) continue;
			if (only_target != nullptr && t->Primary() != only_target->Primary()) continue;
			/* A long waiting consist can occupy many platform tiles. Trial surgery
			 * and approach probing must run once per consist, not once per wagon. */
			const VehicleID id = t->Primary()->index;
			if (std::find(seen.begin(), seen.end(), id) != seen.end()) continue;
			seen.push_back(id);
			Train *target = ValidateCoupleCandidate(moving, t->First(), p.tile, respect_claim, claim_cost, criteria);
			if (target != nullptr) {
				const uint penalty = GetCoupleSpeedPreferencePenalty(moving, target, criteria);
				const auto key = std::make_tuple(uint64_t(DistanceManhattan(tile, target->tile)) + penalty, penalty, target->index.base());
				/* The walk only ranks alternatives. It does not model all YAPF
				 * costs, so an obstruction must never rule out the only target.
				 * PBS still checks the actual route. */
				if (best != nullptr) {
					if (!best_clear.has_value()) best_clear = IsCoupleApproachPathClearTo(moving, best);
					if (*best_clear && key >= best_key) continue;
					const bool path_clear = IsCoupleApproachPathClearTo(moving, target);
					if (!path_clear && (*best_clear || key >= best_key)) continue;
					best_clear = path_clear;
				}
				best = target;
				best_key = key;
			}
		}
	}
	return best;
}

/** Check this moving consist can reach an occupied buried track piece from a portal. */
static bool BuriedCoupleEndReachable(const Train *moving, const UndergroundRouteStep &portal,
		const UndergroundRouteStep &goal)
{
	const auto same = [](const UndergroundRouteStep &a, const UndergroundRouteStep &b) {
		return a.tile == b.tile && a.direction == b.direction &&
				a.entry_level == b.entry_level && a.exit_level == b.exit_level;
	};
	if (same(portal, goal)) return true;
	const UndergroundRouteStep reverse{goal.tile, ReverseTrackdir(goal.direction), goal.exit_level, goal.entry_level};
	if (same(portal, reverse)) return true;
	const auto allow_step = [](const UndergroundRouteStep &) { return true; };
	uint64_t cost = 0;
	size_t forward_budget = std::max(1u, _settings_game.pf.yapf.max_search_nodes);
	if (!PlanBuriedRailToStep(moving, portal, goal, forward_budget, allow_step, &cost).empty()) return true;
	size_t reverse_budget = std::max(1u, _settings_game.pf.yapf.max_search_nodes);
	return !PlanBuriedRailToStep(moving, portal, reverse, reverse_budget, allow_step, &cost).empty();
}

/**
 * Resolve a waiting consist contactable through a buried portal.
 * @param moving the approaching consist.
 * @param entrance the surface portal tile used for the approach.
 * @return contact-end vehicle of a waiting train, or nullptr.
 */
Train *ResolveCoupleTargetBuried(const Train *moving, TileIndex entrance, bool respect_claim,
		uint32_t claim_cost, const Order *criteria, const Train *only_target)
{
	const Order &order = criteria != nullptr ? *criteria : moving->Primary()->current_order;
	if (!order.IsType(OT_GOTO_COUPLE)) return nullptr;
	const auto portal = GetBuriedRailPortal(entrance);
	if (!portal.has_value()) return nullptr;

	Train *best = nullptr;
	std::set<const Train *> visited;
	std::tuple<uint64_t, uint, uint32_t, uint32_t> best_key{};
	for (Train *carrier : GetCoupleSearchTrains()) {
		if (carrier == moving || (only_target != nullptr && carrier != only_target->Primary())) continue;
		if (!IsHoldingForCouple(carrier) || !WaitCoupleSlotReady(carrier)) continue;
		if (!IsTrainCouplingAllowed(moving->owner, carrier->owner)) continue;
		if (respect_claim && CoupleClaimBlocks(carrier, moving, claim_cost)) continue;

		Train *first = carrier->First();
		for (Train *end : {first, carrier->Last()}) {
			if (!visited.insert(end).second) continue;
			const auto piece = GetTrainBuriedPosition(end);
			if (!piece.has_value() || !BuriedCoupleEndReachable(moving, *portal, *piece)) continue;
			if (GetCoupleCandidateResult(moving, order, first, piece->tile, respect_claim, claim_cost) != CoupleCandidateResult::Valid) continue;
			const uint penalty = GetCoupleSpeedPreferencePenalty(moving, end, criteria);
			const auto key = std::make_tuple(uint64_t(DistanceManhattan(piece->tile, entrance)) + penalty,
					penalty, carrier->index.base(), end->index.base());
			if (best == nullptr || key < best_key) {
				best = end;
				best_key = key;
			}
		}
	}
	return best;
}

/**
 * Resolve a waiting consist physically standing on a bridge-deck platform.
 * @param moving the approaching consist.
 * @param tile a bridge ramp or deck tile.
 * @param td trackdir of arrival.
 * @return contact-end vehicle of a waiting train, or nullptr.
 */
Train *ResolveCoupleTargetBridge(const Train *moving, TileIndex tile, Trackdir td,
		bool respect_claim, uint32_t claim_cost, const Order *criteria, const Train *only_target)
{
	const Order &order = criteria != nullptr ? *criteria : moving->Primary()->current_order;
	if (!order.IsType(OT_GOTO_COUPLE) || !IsValidTrackdir(td)) return nullptr;
	std::vector<Station *> stations;
	if (Station *station = GetBridgePlatform(tile); station != nullptr) {
		/* The caller is already on the deck platform. */
		stations.push_back(station);
	} else if (IsRailBridgeHeadTile(tile)) {
		/* Several stations can carry platforms on the same bridge. */
		stations = GetBridgePlatformsByRamp(tile);
	}
	if (stations.empty()) return nullptr;

	Train *best = nullptr;
	std::set<const Train *> visited;
	std::tuple<uint64_t, uint, uint32_t, uint32_t> best_key{};
	for (const Station *station : stations) {
		const TileIndex north = IsRailBridgeHeadTile(tile) ? std::min(tile, GetOtherBridgeEnd(tile)) : GetNorthernBridgeEnd(tile);
		const TileIndex south = GetOtherBridgeEnd(north);
		const TileArea area = GetBridgePlatformArea(tile, station);
		if (area.IsEmpty()) continue;
		ForEachTrainOnBridgePlatform(station, area, north, south, [&](const Train *part, TileIndex) {
			Train *carrier = part->Primary();
			if (carrier == moving->Primary() || !visited.insert(carrier).second) return;
			if (only_target != nullptr && carrier != only_target->Primary()) return;
			if (!IsHoldingForCouple(carrier) || !WaitCoupleSlotReady(carrier)) return;
			if (!IsTrainCouplingAllowed(moving->owner, carrier->owner)) return;
			if (respect_claim && CoupleClaimBlocks(carrier, moving, claim_cost)) return;

			Train *rep = carrier->First();
			for (Train *end : {rep, carrier->Last()}) {
				const TileIndex end_tile = (end->track & TRACK_BIT_WORMHOLE) != 0 ?
						TileVirtXY(end->x_pos, end->y_pos) : end->tile;
				if (GetCoupleCandidateResult(moving, order, rep, end_tile, respect_claim, claim_cost) != CoupleCandidateResult::Valid) continue;
				const uint penalty = GetCoupleSpeedPreferencePenalty(moving, end, criteria);
				const auto key = std::make_tuple(uint64_t(DistanceManhattan(end_tile, tile)) + penalty,
						penalty, carrier->index.base(), end->index.base());
				if (best == nullptr || key < best_key) {
					best = end;
					best_key = key;
				}
			}
		});
	}
	return best;
}

bool IsCoupleTargetBuried(const Train *moving)
{
	const Train *primary = moving->Primary();
	if (!primary->current_order.IsType(OT_GOTO_COUPLE)) return false;
	const Train *target = Train::GetIfValid(primary->couple_target);
	if (target == nullptr) return false;
	return IsTrainOnBuriedRail(target);
}

/**
 * Reverse the trial chain order and orientation the way ReverseTrainForCouple
 * would. Positions are untouched; the guard restores directions, driving state
 * and Flipped after the NewGRF check, and RestoreTrainBackup undoes the relink.
 */
static void ReverseCoupleChainOrder(Train *head, bool commit = false)
{
	Train *primary = head->Primary();
	std::vector<Train *> order;
	for (Train *t = head; t != nullptr; t = t->Next()) {
		order.push_back(t);
		t->direction = ReverseDir(t->direction);
		t->vehicle_flags.Reset(VehicleFlag::DrivingBackwards);
		if (commit) SwapTrainFlags(&t->gv_flags, &t->gv_flags);
		if (t->PreserveFacingOnCoupleReverse()) t->flags.Flip(VehicleRailFlag::Flipped);
	}
	std::reverse(order.begin(), order.end());
	for (size_t i = 0; i < order.size(); i++) {
		order[i]->SetNextRaw(i + 1 < order.size() ? order[i + 1] : nullptr);
		order[i]->SetPreviousRaw(i > 0 ? order[i - 1] : nullptr);
	}
	Train *new_first = order.front();
	Train *new_last = order.back();
	for (Train *t = new_first; t != nullptr; t = t->Next()) {
		t->SetFirst(new_first);
		t->SetLast(new_last);
	}
	BindTrainPrimary(new_first, primary);
	ResetChainNonFrontMarkers(new_first);
}

/** Squared centre distance for touching rail vehicles, or INT_MAX outside contact. */
static int TrainContactDistanceSquared(const Train *front, const Train *other, int reach)
{
	const int dx = front->x_pos - other->x_pos;
	const int dy = front->y_pos - other->y_pos;
	if (abs(dx) > reach || abs(dy) > reach || abs(front->z_pos - other->z_pos) > 5) return INT_MAX;
	const int squared = dx * dx + dy * dy;
	return squared <= reach * reach ? squared : INT_MAX;
}

/** When a train reaches its partner, the physical end at the joint determines
 * the chain order. The primary may be several tiles away around a bend. */
static bool ShouldReverseWaitingForCouple(const Train *moving, const Train *waiting)
{
	const Train *joint = moving->GetMovingFront();
	const Train *first = waiting->First();
	const Train *last = waiting->Last();
	if (first != last) {
		auto contact_distance = [&](const Train *end) {
			const int reach = CoupleJointOffset(joint->gcache.cached_veh_length, end->gcache.cached_veh_length, joint->IsDrivingBackwards());
			return TrainContactDistanceSquared(joint, end, reach);
		};
		const int front_distance = contact_distance(first);
		const int tail_distance = contact_distance(last);
		if (front_distance != tail_distance) return tail_distance < front_distance;
	}

	/* While scouting a distant partner, forecast the arrangement from its facing. */
	const Direction facing = moving->IsDrivingBackwards() ? joint->direction : ReverseDir(joint->direction);
	const DirDiff diff = DirDifference(facing, first->direction);
	return diff != DirDiff::Same && diff != DirDiff::Right45 && diff != DirDiff::Left45;
}

static void TrialApplyCoupleOrientation(Train **v_phys, Train **u_phys)
{
	const bool flip_waiting = ShouldReverseWaitingForCouple((*v_phys)->Primary(), *u_phys);
	if (!(*v_phys)->Primary()->IsDrivingBackwards()) {
		TrialReverseChainOrder(*v_phys);
		*v_phys = (*v_phys)->First();
	}
	if (flip_waiting) {
		TrialReverseChainOrder(*u_phys);
		*u_phys = (*u_phys)->First();
	}
}




/**
 * Reverse the trial chain order and orientation the way ReverseTrainForCouple
 * would. Positions are untouched; the guard restores directions, driving state
 * and Flipped after the NewGRF check, and RestoreTrainBackup undoes the relink.
 */
static void TrialReverseChainOrder(Train *head)
{
	Train *primary = head->Primary();
	std::vector<Train *> order;
	for (Train *t = head; t != nullptr; t = t->Next()) {
		order.push_back(t);
		t->direction = ReverseDir(t->direction);
		t->vehicle_flags.Reset(VehicleFlag::DrivingBackwards);
		/* The guard restores the same Flipped changes as the real reversal. */
		if (t->PreserveFacingOnCoupleReverse()) t->flags.Flip(VehicleRailFlag::Flipped);
	}
	std::reverse(order.begin(), order.end());
	for (size_t i = 0; i < order.size(); i++) {
		order[i]->SetNextRaw(i + 1 < order.size() ? order[i + 1] : nullptr);
		order[i]->SetPreviousRaw(i > 0 ? order[i - 1] : nullptr);
	}
	Train *new_first = order.front();
	Train *new_last = order.back();
	for (Train *t = new_first; t != nullptr; t = t->Next()) {
		t->SetFirst(new_first);
		t->SetLast(new_last);
	}
	BindTrainPrimary(new_first, primary);
	ResetChainNonFrontMarkers(new_first);
}

/** The occupied prefix, excluding any forward route held by a waiting train. */
static std::vector<UndergroundRouteStep> GetBuriedFootprint(const Train *train)
{
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto claim = claims.find(train->index);
	if (claim == claims.end()) return {};
	const auto &path = claim->second;
	const auto begin = path.route.begin() + path.first, end = path.route.begin() + path.end;
	auto front = begin;
	for (const Train *part = train->First(); part != nullptr; part = part->Next()) {
		if (!IsTrainOnBuriedRail(part)) return {};
		const auto piece = FindTrainBuriedStep(part, begin, end);
		if (piece == end) return {};
		front = std::max(front, piece);
	}
	return {begin, std::next(front)};
}

static void ReverseBuriedFootprint(std::vector<UndergroundRouteStep> &route)
{
	std::reverse(route.begin(), route.end());
	for (auto &piece : route) {
		piece.direction = ReverseTrackdir(piece.direction);
		std::swap(piece.entry_level, piece.exit_level);
	}
}

/** Join the two bodies at a proven rail connection, oriented away from the joint. */
static std::vector<UndergroundRouteStep> PlanBuriedCouple(const Train *moving, const Train *waiting)
{
	auto approach = GetBuriedFootprint(moving);
	auto held = GetBuriedFootprint(waiting);
	if (approach.empty() || held.empty()) return {};
	ReverseBuriedFootprint(approach);
	for (int i = 0; i < 2; ++i) {
		const auto &joint = approach.front();
		const auto &last = held.back();
		const bool shared = last.tile == joint.tile && last.direction == joint.direction &&
				last.entry_level == joint.entry_level && last.exit_level == joint.exit_level;
		if (shared || joint.Continues(last)) {
			auto combined = held;
			combined.insert(combined.end(), approach.begin() + (shared ? 1 : 0), approach.end());
			if (GetExtraplanarReservations().CanMerge(moving->index, waiting->index, combined)) return combined;
		}
		ReverseBuriedFootprint(held);
	}
	return {};
}

/** Test the arrangement and transfer track occupancy before consuming either order. */
static Train *TryCommitBuriedCouple(Train *moving, Train *waiting, const Train *contact, const std::vector<UndergroundRouteStep> &footprint)
{
	if (footprint.empty()) return nullptr;
	const bool flip_waiting = contact != nullptr && waiting->First() != waiting->Last() ?
			contact == waiting->Last() : ShouldReverseWaitingForCouple(moving, waiting);
	TrainList before_moving, before_waiting;
	MakeTrainBackup(before_moving, moving->First());
	MakeTrainBackup(before_waiting, waiting->First());
	std::vector<std::tuple<Train *, VehicleRailFlags, GroundVehicleFlags>> orientation;
	for (const TrainList *chain : {&before_moving, &before_waiting}) {
		for (Train *part : *chain) orientation.emplace_back(part, part->flags, part->gv_flags);
	}
	if (!moving->IsDrivingBackwards()) ReverseCoupleChainOrder(moving->First(), true);
	if (flip_waiting) ReverseCoupleChainOrder(waiting->First(), true);
	Train *joint = moving->Last();
	if (!TryTrainCouple(moving->First(), waiting->First(), [&] {
		return GetExtraplanarReservations().Merge(moving->index, waiting->index, footprint);
	})) {
		RestoreTrainBackup(before_moving);
		RestoreTrainBackup(before_waiting);
		for (const auto &[part, flags, ground_flags] : orientation) {
			part->flags = flags;
			part->gv_flags = ground_flags;
		}
		return nullptr;
	}
	for (const auto &[primary, chain] : {std::pair{moving, &before_moving}, std::pair{waiting, &before_waiting}}) {
		if (primary->vehicle_flags.Test(VehicleFlag::LastLoadStationSeparate)) continue;
		for (Train *part : *chain) {
			part->last_loading_station = primary->last_loading_station;
			part->last_loading_tick = primary->last_loading_tick;
		}
	}
	/* A buried flip preserves each part's physical pixels. Set the new
	 * orientation from the merged footprint rather than snapping to the surface. */
	for (Train *part = moving->First(); part != nullptr; part = part->Next()) {
		const auto piece = FindTrainBuriedStep(part, footprint.begin(), footprint.end(), true);
		if (piece != footprint.end()) {
			part->direction = TrackdirToDirection(piece->direction);
			part->track = TrackToTrackBits(TrackdirToTrack(piece->direction));
		}
		part->vehicle_flags.Reset(VehicleFlag::DrivingBackwards);
		part->InvalidateImageCache();
	}
	return joint;
}

/**
 * Couple the train \a u onto the train \a v.
 */
static void Couple(Train *v, Train *u, const Train *contact = nullptr)
{
	/* v may arrive as the physical moving front (Last() when driving backwards,
	 * which for an articulated train is a non-primary part). All order handling
	 * (IncrementImplicitOrderIndex / ProcessOrders) and NormaliseTrainHead must
	 * run on the primary vehicle, so normalise to the chain heads first. */
	v = v->Primary();
	u = u->Primary();
	if (!IsTrainCouplingAllowed(v->owner, u->owner)) return;
	Train *const approaching = v;
	const bool buried = IsTrainOnBuriedRail(v->GetMovingFront()) || IsTrainOnBuriedRail(u->GetMovingFront());
	/* The couple order's destination is only a check point (or zero when no
	 * check point is set); the actual join happens at the waiting consist's
	 * platform. */
	StationID contact_station = GetTrainCouplingStation(u);
	if (!buried && contact_station == StationID::Invalid()) {
		if (contact != nullptr && IsRailStationTile(contact->tile)) {
			contact_station = GetStationIndex(contact->tile);
		} else if (IsRailStationTile(u->First()->tile)) {
			contact_station = GetStationIndex(u->First()->tile);
		}
	}
	Train *buried_joint = nullptr;
	if (buried) {
		const auto footprint = PlanBuriedCouple(v, u);
		buried_joint = TryCommitBuriedCouple(v, u, contact, footprint);
		if (buried_joint == nullptr) {
			if (SampleBuriedWait(v)) {
				DebugBuriedTrain(v, 1, "buried-couple: merge rejected target_unit={} target_company={} target_veh={} footprint={}",
						u->unitnumber, u->owner, u->index, footprint.size());
			}
			return;
		}
	}

	/* A failed non-buried contact must restore both consists to the state they
	 * had before the trial flips. The chain backup restores order/direction
	 * bookkeeping; the geometry and simulation records restore the rest. */
	struct CoupleSnapshot {
		Train *t;
		TileIndex tile;
		int32_t x_pos, y_pos, z_pos;
		TrackBits track;
		Direction direction;
		VehicleRailFlags flags;
		GroundVehicleFlags gv_flags;
		bool driving_backwards;
		bool flipped;
		StationID last_loading_station;
		StateTicks last_loading_tick;
		uint16_t cur_speed;
		uint8_t subspeed;
		uint8_t progress;
		std::vector<uint32_t> early_route;
	};
	TrainList pre_couple_v, pre_couple_u;
	std::vector<CoupleSnapshot> pre_couple_state;
	SavedRandomSeeds pre_couple_seeds;
	if (!buried) {
		SaveRandomSeeds(&pre_couple_seeds);
		MakeTrainBackup(pre_couple_v, v->First());
		MakeTrainBackup(pre_couple_u, u->First());
		auto capture = [&](Train *head) {
			for (Train *t = head; t != nullptr; t = t->Next()) {
				pre_couple_state.push_back({t, t->tile, t->x_pos, t->y_pos, t->z_pos, t->track,
						t->direction, t->flags, t->gv_flags,
						t->vehicle_flags.Test(VehicleFlag::DrivingBackwards),
						t->flags.Test(VehicleRailFlag::Flipped),
						t->last_loading_station, t->last_loading_tick,
						t->cur_speed, t->subspeed, t->progress, t->early_route});
			}
		};
		capture(v->First());
		capture(u->First());
	}

	/* Stop the order/speed carrier before processing successor orders. The
	 * moving endpoint can be a wagon, especially after a previous coupling.
	 * A wait-at-station successor must see a stopped train; otherwise it
	 * clears last_station_visited and sends the consist out to re-enter. */
	v->cur_speed = 0;
	v->subspeed = 0;
	v->progress = 0;

	/* The couple order may instruct the consist to adopt the waiting
	 * consist's schedule; current_order is still that order here. */
	const std::string waiting_service_number = u->GetActiveServiceNumber();
	const bool moving_has_service_number = !v->service_number_suppressed && !v->GetActiveServiceNumber().empty();
	bool adopt_waiting_schedule = v->current_order.IsType(OT_GOTO_COUPLE) && v->current_order.GetCoupleUseWaitingSchedule();

	/*
	 * Orientation phase: v will stay the front of the merged consist
	 * (ClearFrontWagon/ClearFrontEngine + NormaliseTrainHead below), so both
	 * trains must face the same way BEFORE the merge. All reversals here are
	 * full physical flips (direction + position + tile, via
	 * ReverseTrainForCouple); no direction adjustments happen after this
	 * point.
	 */

	const bool flip_waiting = !buried && ShouldReverseWaitingForCouple(v, u);
	/* Which end of v reaches the joint: v is the moving train and u is
	 * stationary, so v's own driving state decides it. If v is driving
	 * backwards its tail meets u (no flip needed); otherwise its head meets
	 * u, so v must be turned around and approach tail-first. */
	if (!buried && !v->IsDrivingBackwards()) {
		/* Its tail meets the waiting consist after the flip. */
		ReverseTrainForCouple(v, true);
		v = v->Primary();
	}

	if (flip_waiting) ReverseTrainForCouple(u, false);

	/* Read-only state needed after a successful merge. */
	const TraceRestrictSlotID auto_return_slot = u->wait_couple_acquired_slot;
	const auto *auto_return = TraceRestrictSlot::GetIfValid(auto_return_slot);
	const bool approach_already_holds_slot = auto_return != nullptr && auto_return->IsOccupant(v->index);

	/* TryTrainCouple performs chain surgery (MakeTrainBackup/ArrangeTrains) and
	 * needs the physical chain head; the primary vehicle is only the identity
	 * for user-facing messages below. */
	Train *v_phys = v->First();
	Train *u_phys = u->First();

	Train *v_last = buried ? buried_joint : v_phys->Last();

	/* Preserve each part's last-loading-station attribution across the merge:
	 * after coupling, VehicleIncreaseStats can keep attributing every wagon's
	 * links to the station it actually loaded at, even though the two parts
	 * may have loaded at different stations. */
	if (!buried) {
		PropagateLastLoadingStation(v);
		PropagateLastLoadingStation(u);
	}

	if (!buried && !TryTrainCouple(v_phys, u_phys)) {
		if (v->owner == _local_company) {
			AddVehicleAdviceNewsItem(AdviceType::Order, GetEncodedString(STR_NEWS_ORDER_COUPLE_FAILED, v->index, u->index), v->index);
		}
		/* The couple did not happen. No order, slot or timetable state has
		 * been changed yet; restore the pre-flip chains and their geometry. */
		RestoreTrainBackup(pre_couple_v);
		RestoreTrainBackup(pre_couple_u);
		for (const CoupleSnapshot &snap : pre_couple_state) {
			Train *t = snap.t;
			t->tile = snap.tile;
			t->x_pos = snap.x_pos;
			t->y_pos = snap.y_pos;
			t->z_pos = snap.z_pos;
			t->track = snap.track;
			t->direction = snap.direction;
			t->flags = snap.flags;
			t->gv_flags = snap.gv_flags;
			t->vehicle_flags.Set(VehicleFlag::DrivingBackwards, snap.driving_backwards);
			t->flags.Set(VehicleRailFlag::Flipped, snap.flipped);
			t->last_loading_station = snap.last_loading_station;
			t->last_loading_tick = snap.last_loading_tick;
			t->InvalidateImageCache();
			t->UpdatePosition();
		}
		if (!pre_couple_v.empty()) pre_couple_v.front()->ConsistChanged(CCF_COUPLE);
		if (!pre_couple_u.empty()) pre_couple_u.front()->ConsistChanged(CCF_COUPLE);
		/* ConsistChanged(CCF_COUPLE) drops the saved route plan; restore the
		 * exact pre-trial simulation state after the caches are rebuilt. */
		for (const CoupleSnapshot &snap : pre_couple_state) {
			snap.t->cur_speed = snap.cur_speed;
			snap.t->subspeed = snap.subspeed;
			snap.t->progress = snap.progress;
			snap.t->early_route = snap.early_route;
		}
		RestoreRandomSeeds(pre_couple_seeds);
		InvalidateVehicleTickCaches();
		return;
	}

	/* Release only the completed pair after the trial succeeds, while u
	 * still identifies the waiting train and before a successor order can
	 * claim another target. The contact may be any part of u. */
	ReleaseCoupleClaim(u, approaching->index);
	if (Train *target = Train::GetIfValid(approaching->couple_target); target != nullptr && target->First() == u->First()) {
		LeaveCoupleCheckpoint(approaching);
	}

	/* The merge succeeded: now perform the state changes that used to happen
	 * before the trial so a failed contact leaves both consists untouched. */
	if (contact_station != StationID::Invalid()) v->last_station_visited = contact_station;

	/* The waiting consist's front is absorbed below, so its slots move to the
	 * surviving front before any successor order can run. */
	const bool transferred_slots = u->vehicle_flags.Test(VehicleFlag::HaveSlot);
	if (transferred_slots) {
		TraceRestrictTransferVehicleOccupantInAllSlots(u->index, v->index);
		u->vehicle_flags.Reset(VehicleFlag::HaveSlot);
		v->vehicle_flags.Set(VehicleFlag::HaveSlot);
	}

	/* Book the approach leg of the couple order and reset the per-leg timer.
	 * Reaching a couple order never passes through TrainEnterStation or
	 * BeginLoading, so without this the approach time is neither recorded in
	 * the timetable nor removed from the timer. */
	if (v->current_order.IsType(OT_GOTO_COUPLE)) {
		if (v->cur_timetable_order_index == INVALID_VEH_ORDER_ID) v->cur_timetable_order_index = v->cur_real_order_index;
		if (v->cur_timetable_order_index == v->cur_real_order_index) UpdateVehicleTimetable(v, true);
	}

	/* The couple order is done, so load the one after it. This must not happen
	 * when the consist takes over the waiting consist's schedule: that schedule
	 * is about to replace ours wholesale. */
	if (!adopt_waiting_schedule) {
		v->IncrementImplicitOrderIndex();
		ProcessOrders(v);
	}

	/* Chain merge succeeded. Release only the acquired waiting membership;
	 * a slot already held independently by the approaching train survives. */
	if (auto *slot = TraceRestrictSlot::GetIfValid(auto_return_slot)) {
		slot->Vacate(u);
		if (!approach_already_holds_slot) slot->Vacate(v);
	}
	u->wait_couple_acquired_slot = TraceRestrictSlotID::Invalid();

	/* The absorbed consist's primary pointers must follow the surviving
	 * primary, otherwise vehicles of the absorbed part resolve their consist
	 * info (orders, name, group) from a stale mid-chain vehicle. */
	Train *v_prim = v->Primary();
	for (Train *w = v->First(); w != nullptr; w = w->Next()) {
		w->SetPrimary(v_prim);
	}
	/* The merged consist keeps the last-loading-station records of both parts;
	 * switch to per-vehicle attribution when they loaded at different
	 * stations. */
	NormalizeLastLoadingStation(v_prim);

	/* The consist windows keyed to u are left to NormaliseTrainHead() below: it re-keys exactly
	 * one window per class to the primary of the merged chain, which keeps the window of v (the
	 * part the player was driving) and closes the one of u, or moves u's over to v when v had no
	 * window open at all. */
	DeleteNewGRFInspectWindow(GrfSpecFeature::Trains, u->index.base());
	SetWindowDirty(WindowClass::Company, _current_company);

	/* Delete orders, group stuff and the unit number as we're not the front of any vehicle anymore. */

	/* The moving consist may take over the waiting consist's schedule; do this
	 * before the waiting consist's orders are removed, so its state can be
	 * copied and the surviving consist can join its shared chain. */
	if (adopt_waiting_schedule) {
		AdoptCoupleWaitingSchedule(v, u);
		if (contact_station != StationID::Invalid()) v->last_station_visited = contact_station;
		/* The moving consist's own old tickets belong to its former schedule. */
		FollowPassengerScheduleAfterRejoin(v->index, v);
	}
	/* Tickets sold for the waiting consist's schedule follow the surviving
	 * primary when that schedule was adopted, or are rebooked otherwise. */
	FollowPassengerScheduleAfterRejoin(u->index, v);

	/* The waiting consist is still identifiable until its unit number is released. */
	if (buried) {
		DebugBuriedTrain(v, 1, "buried-couple: coupled to end={} target_unit={} target_company={} target_veh={}",
				contact != nullptr ? contact->index : u->index, u->unitnumber, u->owner, u->index);
	}
	OrderBackup::ClearVehicle(u);
	DeleteVehicleOrders(u);
	/* Coupling frees the absorbed consist's order list and its schedule may be replaced. */
	PassengerServices::ClearTickTimetable(false);
	u->ReleaseUnitNumber();
	GroupStatistics::CountVehicle(u, -1);

	v->profit_this_year += u->profit_this_year;
	v->profit_last_year += u->profit_last_year;

	u->profit_last_year = 0;
	u->profit_this_year = 0;

	u->ClearFrontWagon();
	u->ClearFrontEngine();

	/* Normalise from the physical chain head, not from the primary: the vehicles ahead of the
	 * primary have to be in the chain for their windows to be re-keyed as well. */
	NormaliseTrainHead(v->First(), CCF_COUPLE);
	RecordSyncEvent(NSRE_COUPLE);

	/* The train is now one consist again: it is no longer a decoupled part. */
	v->Primary()->decouple_part = 0;
	if (!moving_has_service_number && !waiting_service_number.empty()) {
		v->Primary()->fixed_service_number = waiting_service_number;
		v->Primary()->service_number_suppressed = false;
	}
	InvalidateWindowClassesData(WindowClass::DepartureBoard);

	/* The merge moved vehicles -- and the primary that carries the breakdown
	 * bookkeeping -- between the two consists, so recompute it for the merged
	 * consist; see #RefreshConsistBreakdownState. The absorbed consist's own copy
	 * of the flag went out of use with its front engine above. */
	RefreshConsistBreakdownState(v->Primary());

	/* [FIX-couple] Post-couple flag cleanup. Direction is NOT touched here: it
	 * is maintained by the standard movement pipeline (AdvanceWagonsAfterCouple
	 * -> TrainController recomputes per-vehicle direction from the track every
	 * tick), so any manual override (e.g. forcing u->direction to a quantized
	 * travel axis) desyncs direction from the vehicle's pixels and produces the
	 * 45-degree visual skew seen before. Only clear stale flags that would make
	 * the next tick trigger an unrequested auto-reversal.
	 *
	 * Iterate from the physical chain head: the primary may sit mid-chain, so
	 * starting the walk at it would leave the vehicles ahead of it - which this
	 * cleanup is meant to cover just as much - carrying a stale flag. */
	for (Train *w = v->First(); w != nullptr; w = w->Next()) {
		w->flags.Reset(VehicleRailFlag::Reversed);
	}
	/* Reversing is a property of the consist as a whole: it is set on and read
	 * from the primary (see the CheckReverseTrain calls and the movement
	 * handler), so it is cleared there instead of on every vehicle. */
	v->flags.Reset(VehicleRailFlag::Reversing);

	/* If the absorbed consist was queued for loading/unloading at a station,
	 * drop the stale entry: it can never leave the queue by itself anymore
	 * and its load_unload_ticks would eventually hit zero and assert. */
	u->RemoveFromLoadingQueues();
	if (!buried) AdvanceWagonsAfterCouple(v_last);

	/* Stale look-ahead/reservations from before the flip: rebuild them for
	 * the combined train's new position and direction, otherwise it drives
	 * blindly (and may end up in a depot) until it hits a PBS signal. */
	v->Primary()->lookahead.reset();
	if (u != nullptr) u->lookahead.reset();
	if (adopt_waiting_schedule) {
		/* AdoptCoupleWaitingSchedule took over u's schedule and freed
		 * current_order, only fixing the order index. Load the successor
		 * order now so the reservation and reversal checks below operate on
		 * the adopted destination instead of leaving the merged consist
		 * orderless. Otherwise a head-couple is oriented by no order at all
		 * and its first forward reservation fails, reporting the consist as
		 * lost before it ever departs. This mirrors the adopt-off path, where
		 * the ProcessOrders in Couple() already loaded the next order. */
		ProcessOrders(v);
	}
	InvalidateWindowClassesData(WindowClass::TrainList);
	/* The physical chain order is now correct (orientation is fixed before
	 * the merge), so give the consist the usual chance to reverse in the
	 * station, e.g. when its next order points the other way. CheckReverseTrain
	 * only sets Reversing; the actual turnaround still happens at the usual
	 * spot in the movement handler (speed zero + Reversing flag). Do not reserve
	 * ahead until this decision is made: ReverseTrainDirection will reserve in
	 * the new direction when the turnaround completes. */
	Train *consist = v->Primary();
	consist->cur_speed = 0;
	consist->subspeed = 0;
	consist->progress = 0;
	if (IsHoldingForCouple(consist)) {
		FreeTrainTrackReservation(consist);
		HoldWaitingTrainBody(consist);
		return;
	}
	/* The joint already owns a continuous buried footprint. Compare both
	 * ends even if a far-end stop left the locomotive just off the platform. */
	const bool reverse_after_coupling = buried &&
			_settings_game.difficulty.train_flip_reverse_allowed != TrainFlipReversingAllowed::EndOfLineOnly &&
			ShouldReverseForBuriedStation(consist);
	if (reverse_after_coupling || CheckReverseTrain(consist)) {
		consist->flags.Set(VehicleRailFlag::Reversing);
	} else {
		/* No turnaround pending: re-check the signals and rebuild the merged
		 * consist's reservation now, exactly like a completed turnaround does. */
		RecheckSignalsAndTryReserve(consist);
	}
}

/**
 * Try to couple the two consists together.
 */
static bool TryTrainCouple(Train *v, Train *u, const std::function<bool()> &commit_footprint)
{
	TrainList original_src;
	TrainList original_dst;

	TrialConsistGuard trial_guard;

	MakeTrainBackup(original_src, v);
	MakeTrainBackup(original_dst, u);
	trial_guard.SnapshotChain(original_src);
	trial_guard.SnapshotChain(original_dst);

	Train *u_head = u;
	Train *v_last = v->Last();

	ArrangeTrains(&v, v_last, &u_head, u, true, false);

	/* The NewGRF caches still hold values of the two pre-couple consists;
	 * invalidate them so the start/stop check sees the merged consist. */
	v->InvalidateNewGRFCacheOfChain();
	RefreshTrainUserDefData(v);

	CommandCost ret = CheckTrainAttachment(v);
	bool ok = v->CanConsistChange(CCF_ARRANGE_CHECK);
	/* Geometric safety net: the arranged chain must stand on actual track. */
	ok &= ChainOnRail(v);

	/* The merged consist's primary must satisfy the NewGRF start/stop check. */
	Train *merged_prim = GetStartStopCheckVehicle(v);
	CommandCost cb_merged = CheckVehicleStartStopCallback(merged_prim);
	ok &= !cb_merged.Failed();

	if (ret.Failed() || !ok || (commit_footprint && !commit_footprint())) {
		/* Restore the train we had. */
		RestoreTrainBackup(original_src);
		RestoreTrainBackup(original_dst);

		v->ConsistChanged(CCF_ARRANGE_STATION);
		u->ConsistChanged(CCF_ARRANGE_STATION);
		if (v->Primary() != nullptr) PassengerSeatInventory::InvalidateVehicle(v->Primary()->index);
		PassengerSeatInventory::InvalidateVehicle(v->index);
		if (u->Primary() != nullptr) PassengerSeatInventory::InvalidateVehicle(u->Primary()->index);
		PassengerSeatInventory::InvalidateVehicle(u->index);
		return false;
	}

	/* This caller intentionally keeps the successful merge. */
	trial_guard.restore_structure = false;
	/* Coupling removes a train front; invalidate the tick caches or the merged chain will be ticked twice. */
	InvalidateVehicleTickCaches();
	return true;
}

/** The trailing split part must let its former partner clear the shared platform before turning to follow. */
static bool IsOtherConsistOnPlatform(const Train *consist)
{
	const Train *front = consist->GetMovingFront();
	if (!IsRailStationTile(front->tile)) return false;
	const RailPlatformPosition origin{front->tile, front->GetVehicleTrackdir()};
	if (!origin.IsPlatform()) return false;
	for (auto direction : {origin, origin.Reverse()}) {
		auto p = direction;
		do {
			for (const Train *other : VehiclesOnTile<VehicleType::Train>(p.tile)) {
				if (IsTrainInUndergroundLayer(other)) continue;
				if (HasBit(other->track, p.GetTrack()) && other->Primary() != consist->Primary()) return true;
			}
		} while (AdvanceRailPlatform(p) && (p.tile != direction.tile || p.td != direction.td));
	}
	return false;
}

static TrackBits GetTrackbitsFromCrashedVehicle(const Train *t)
{
	TrackBits train_tbits = t->track;
	if (train_tbits & TRACK_BIT_WORMHOLE) {
		/* Vehicle is inside a wormhole, v->track contains no useful value then. */
		train_tbits = GetAcrossTunnelBridgeReservationTrackBits(t->tile);
		if (train_tbits != TRACK_BIT_NONE) return train_tbits;
		/* Pick the first available tunnel/bridge head track which could be reserved */
		train_tbits = GetAcrossTunnelBridgeTrackBits(t->tile);
		return train_tbits ^ KillFirstBit(train_tbits);
	} else if (train_tbits == TRACK_BIT_DEPOT) {
		return TRACK_BIT_NONE;
	} else {
		return train_tbits;
	}
}

/**
 * If a foreign consist on \a tile is a plausible waiting couple target, return
 * its primary. This is only a cheap pre-check; the couple pathfinder performs
 * the full validation (cargo, speed, arrangement, claim, ...).
 */
static const Train *GetWaitingCoupleCandidateOnTile(const Train *v, TileIndex tile)
{
	for (const Train *u : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (IsTrainInUndergroundLayer(u)) continue;
		Train *candidate = u->Primary();
		if (candidate == v->Primary()) continue;
		if (!candidate->current_order.IsType(OT_WAIT_COUPLE)) continue;
		if (!IsHoldingForCouple(candidate) || !WaitCoupleSlotReady(candidate)) continue;
		if (!IsTrainCouplingAllowed(v->owner, candidate->owner)) continue;
		return candidate;
	}
	return nullptr;
}

bool IsCoupleArrangementValid(Train *v_phys, Train *u_phys)
{
	/* The pathfinder operates on the Primary, which may be in the middle of
	 * the physical chain. Back up and arrange complete consists only; otherwise
	 * RestoreTrainBackup would detach every vehicle preceding the Primary. */
	v_phys = v_phys->First();
	u_phys = u_phys->First();

	TrainList original_src;
	TrainList original_dst;

	TrialConsistGuard trial_guard;

	MakeTrainBackup(original_src, v_phys);
	MakeTrainBackup(original_dst, u_phys);
	trial_guard.SnapshotChain(original_src);
	trial_guard.SnapshotChain(original_dst);

	/* A real couple flips one or both consists before merging (see Couple())
	 * so the trial must evaluate the flipped arrangement, not the current one. */
	TrialApplyCoupleOrientation(&v_phys, &u_phys);

	Train *u_head = u_phys;
	Train *v = v_phys;
	Train *v_last = v_phys->Last();

	ArrangeTrains(&v, v_last, &u_head, u_phys, true, false);

	/* The NewGRF caches still hold values of the two pre-couple consists;
	 * invalidate them so the start/stop check sees the merged consist. */
	v->InvalidateNewGRFCacheOfChain();
	RefreshTrainUserDefData(v);

	bool ok = !CheckTrainAttachment(v).Failed();
	ok &= v->CanConsistChange(CCF_ARRANGE_CHECK);

	/* Target selection gate: the merged consist's primary must satisfy the
	 * NewGRF start/stop check, otherwise this couple target is rejected. */
	Train *merged_prim = GetStartStopCheckVehicle(v);
	CommandCost cb = CheckVehicleStartStopCallback(merged_prim);
	ok &= !cb.Failed();

	/* Restore both physical chains and their tail caches after the trial. */
	RestoreChainFromList(original_src);
	RestoreChainFromList(original_dst);

	return ok;
}

/**
 * Repair a stale track bit of one vehicle: the bit must exist on the vehicle's
 * tile. Pick the bit of that tile which connects towards the vehicle's chain
 * neighbour's tile -- on curve tiles the two candidate tracks connect
 * different corner pairs, so the chain geometry identifies the right one
 * without trusting the (possibly swap-inherited) direction. Falls back to the
 * tile's only bit. Returns false only when the tile has no rail at all or no
 * bit can be adopted.
 */
static bool RepairVehicleTrackBit(Train *w, const Train *hint)
{
	if (w->track & TRACK_BIT_WORMHOLE) return true;
	if (w->track == TRACK_BIT_DEPOT) return true;
	if (IsTrainOnBuriedRail(w)) {
		/* The primary can change during a trial; the track still belongs to
		 * the physical position and must not be repaired from the portal tile. */
		const TileIndex tile = TileVirtXY(w->x_pos, w->y_pos);
		const int z = w->z_pos;
		const int level = (z - (z < 0 ? int(TILE_HEIGHT) - 1 : 0)) / int(TILE_HEIGHT);
		const auto *rail = FindExtraplanarRailPieceConst(level, tile);
		const auto portal = GetExtraplanarPortalInfo(tile);
		return (rail != nullptr && (rail->bits & w->track)) ||
				(portal.has_value() && z == portal->level * int(TILE_HEIGHT));
	}
	TrackBits tile_bits = TrackdirBitsToTrackBits(GetTileTrackdirBits(w->tile, TransportType::Rail, 0));
	if (tile_bits == TRACK_BIT_NONE) return false;
	if ((tile_bits & w->track) != TRACK_BIT_NONE) return true;

	const Train *n = (hint != nullptr && hint != w) ? hint : ((w->Next() != nullptr) ? w->Next() : w->Previous());
	TrackBits cand = TRACK_BIT_NONE;
	if (n != nullptr && n->tile != w->tile) {
		DiagDirection want = DiagdirBetweenTiles(w->tile, n->tile);
		if (IsValidDiagDirection(want)) {
			for (Track t : SetTrackBitIterator(tile_bits)) {
				Trackdir td = TrackToTrackdir(t);
				if (TrackdirToExitdir(td) == want || TrackdirToExitdir(ReverseTrackdir(td)) == want) {
					cand = TrackToTrackBits(t);
					break;
				}
			}
		}
	}
	if (cand == TRACK_BIT_NONE && HasExactlyOneBit(tile_bits)) cand = tile_bits;
	if (cand == TRACK_BIT_NONE) return false;
	Debug(desync, 0, "ChainOnRail: veh={} repairs track {:X} -> {:X} on tile=({},{})",
			w->index, to_underlying(w->track), to_underlying(cand), TileX(w->tile), TileY(w->tile));
	w->track = cand;
	return true;
}

/**
 * Verify that every vehicle of a freshly rearranged chain stands on a tile
 * that actually carries the vehicle's track; repair stale track bits where
 * possible. Only a genuinely rail-less tile (e.g. a wagon pushed past the end
 * of the track) rejects the couple.
 */
static bool ChainOnRail(Train *head)
{
	for (Train *w = head; w != nullptr; w = w->Next()) {
		if (!RepairVehicleTrackBit(w, nullptr)) {
			Debug(desync, 0, "ChainOnRail: veh={} stands on unusable tile=({},{}) track={:X} xy=({},{})",
					w->index, TileX(w->tile), TileY(w->tile), to_underlying(w->track), w->x_pos, w->y_pos);
			return false;
		}
	}
	return true;
}

/**
 * Move a train vehicle to the given pixel position, keeping its tile, height and
 * vehicle hash consistent with the new position.
 * @param v vehicle to move.
 * @param x new x position.
 * @param y new y position.
 */
/** Direction of travel (facing of a forward-driving vehicle) from a pixel delta. */
static Direction DirectionFromDelta(int dx, int dy)
{
	/* World x/y are rotated relative to the viewport direction names; match
	 * TileIndexDiffCByDir rather than treating them as screen coordinates. */
	if (dx > 0) return dy > 0 ? Direction::S : (dy < 0 ? Direction::W : Direction::SW);
	if (dx < 0) return dy > 0 ? Direction::E : (dy < 0 ? Direction::N : Direction::NE);
	return dy > 0 ? Direction::SE : Direction::NW;
}

/** Follow a short spacing adjustment on a screen-horizontal or vertical platform.
 * Crossing both tile coordinates advances two alternating rail pieces. */
static Track GetSpacingTrackOnDiagonalPlatform(const Train *v, TileIndex target)
{
	if (!IsDiagonalRailStationTile(v->tile) && !IsDiagonalRailStationTile(target)) return INVALID_TRACK;
	const RailPlatformPosition origin{v->tile, v->GetVehicleTrackdir()};
	if (!IsValidTrackdir(origin.td) || IsDiagonalTrackdir(origin.td)) return INVALID_TRACK;
	for (auto p : {origin, origin.Reverse()}) {
		p = p.Next();
		if (p.tile == target) return p.GetTrack();
		if (p.tile != INVALID_TILE && p.Next().tile == target) return p.Next().GetTrack();
	}
	return INVALID_TRACK;
}

static void MoveTrainToPosition(Train *v, int x, int y, Trackdir facing)
{
	const bool on_track = IsValidTrackdir(facing);
	if (v->x_pos == x && v->y_pos == y && (!on_track ||
			(v->track == TrackToTrackBits(TrackdirToTrack(facing)) && v->direction == TrackdirToDirection(facing)))) return;

	TileIndex tile = TileVirtXY(x, y);
	bool changed_tile = (tile != v->tile);

	if (on_track) {
		v->track = TrackToTrackBits(TrackdirToTrack(facing));
		v->direction = TrackdirToDirection(facing);
	} else if (changed_tile && !(v->track & TRACK_BIT_WORMHOLE) && v->track != TRACK_BIT_DEPOT
			&& !IsRailDepotTile(tile) && !IsTileType(tile, TileType::TunnelBridge)) {
		/* The couple/flip re-spacing moves vehicles along their own track
		 * axis, which can cross a tile boundary on a curve. VehicleEnterTile
		 * does not update a train's track/direction on plain rail tiles, so
		 * without this fix the vehicle would keep the old tile's track bit
		 * and direction while standing on the new tile -- a state the next
		 * movement tick resolves into garbage (e.g. an invalid direction).
		 * Adopt the track bit and direction that match how we just moved. */
		if (abs(x - v->x_pos) <= (int)TILE_SIZE && abs(y - v->y_pos) <= (int)TILE_SIZE) {
			Direction motion_dir = DirectionFromDelta(x - v->x_pos, y - v->y_pos);
			/* Spacing can move a vehicle back along its track. That correction
			 * is not a reversal: keep the consist's original running orientation
			 * while adapting its track axis to the destination tile. */
			const TileIndexDiffC forward = TileIndexDiffCByDir(v->GetMovingDirection());
			if ((x - v->x_pos) * forward.x + (y - v->y_pos) * forward.y < 0) motion_dir = ReverseDir(motion_dir);
			TrackBits desired = TrackToTrackBits(TrackdirToTrack(DiagDirToDiagTrackdir(DirToDiagDir(motion_dir))));
			if (!IsDiagonalDirection(motion_dir)) {
				const Track platform_track = GetSpacingTrackOnDiagonalPlatform(v, tile);
				if (platform_track != INVALID_TRACK) desired = TrackToTrackBits(platform_track);
			}
			TrackBits available = TrackdirBitsToTrackBits(GetTileTrackdirBits(tile, TransportType::Rail, 0));
			TrackBits match = available & desired;
			if (match != TRACK_BIT_NONE) {
				v->track = match;
				v->direction = v->IsDrivingBackwards() ? ReverseDir(motion_dir) : motion_dir;
			}
		} else {
			/* A teleport across the map (e.g. the ferry unload placement puts a
			 * consist straight from the carrier onto a platform) is not an
			 * along-track move: deriving track/direction from its delta would
			 * turn every vehicle against the facing its caller just set. The
			 * caller has laid out track bit and facing already; only repair a
			 * track bit that does not exist on the new tile. */
			TrackBits available = TrackdirBitsToTrackBits(GetTileTrackdirBits(tile, TransportType::Rail, 0));
			if (available != TRACK_BIT_NONE && !(available & v->track)) v->track = TrackToTrackBits(FindFirstTrack(available));
		}
	}

	v->x_pos = x;
	v->y_pos = y;
	v->z_pos = GetSlopePixelZ(x, y, true);
	v->tile = tile;

	if (changed_tile) {
		/* The vehicle changed tile: run the usual enter tile update. */
		UpdateStatusAfterSwap(v, false);
	} else {
		/* Moved inside its tile: update the sprite and the vehicle hash without
		 * re-entering the (unchanged) tile, like the single vehicle case of
		 * ReverseTrainNoSwapVehicles(). */
		v->InvalidateImageCache();
		v->UpdateIsDrawn();
		v->UpdatePosition();
		v->UpdateViewport(true, true);
	}
}

void TrainMoveToPosition(Train *v, int x, int y)
{
	MoveTrainToPosition(v, x, y);
}

void TrainMoveToPosition(Train *v, int x, int y, Trackdir facing)
{
	MoveTrainToPosition(v, x, y, facing);
}

/**
 * Re-space a consist half that was just mirrored in place by
 * ReverseTrainNoSwapVehicles().
 *
 * Mirroring re-pairs the adjacent vehicles, and with variable length consists
 * the rounding that governs each pair's spacing swaps with the pairing, so
 * consecutive vehicles can end up a pixel too tight or too wide. Correcting
 * that by pushing chunks around does not converge: a push moves every vehicle
 * of the chunk, which disturbs pairs that were already correct, and for the half
 * that trails at the joint every push is directed towards the partner consist,
 * so the half creeps into it.
 *
 * Instead lay the half out in a single pass from the end that must not move (the
 * joint end, where the partner consist is standing) towards the other end: every
 * vehicle is placed at exactly the joint offset from its chain neighbour.
 *
 * @param half_first chain head of the flipped half.
 * @param joint_at_tail whether the end that must keep its position is the chain
 *                      tail (\c true, the moving consist: its tail meets the
 *                      partner) or the chain head (\c false, the waiting consist:
 *                      its head meets the partner).
 */
static void RespaceFlippedHalf(Train *half_first, bool joint_at_tail)
{
	if (joint_at_tail) {
		/* Lay out towards the chain head: every predecessor takes its position
		 * from its already placed successor along the occupied track. */
		for (Train *b = half_first->Last(); b->Previous() != nullptr; b = b->Previous()) {
			Train *a = b->Previous();
			RespaceVehicleTo(a, b, CouplePairOffset(a));
		}
	} else {
		/* Lay out towards the chain tail: every successor takes its position from
		 * its already placed predecessor. */
		for (Train *a = half_first; a->Next() != nullptr; a = a->Next()) {
			Train *b = a->Next();
			RespaceVehicleTo(b, a, CouplePairOffset(a));
		}
	}
}

/** Correct small spacing errors on a stopped, straight consist after a length-changing merge. */
static bool RepairStoppedTrainSpacing(Train *consist)
{
	consist = consist->Primary();
	if (consist->cur_speed != 0) return false;
	Train *front = consist->GetMovingFront();
	const TileIndexDiffC delta = CoupleMotionDelta(front);
	if (delta.x == 0 && delta.y == 0) return false;
	const Train *back = consist->GetMovingBack();
	const int min_x = std::min(front->x_pos, back->x_pos);
	const int max_x = std::max(front->x_pos, back->x_pos);
	const int min_y = std::min(front->y_pos, back->y_pos);
	const int max_y = std::max(front->y_pos, back->y_pos);
	std::vector<std::pair<Train *, Point>> positions;
	Point position{front->x_pos, front->y_pos};
	for (Train *v = front; v != nullptr; v = v->GetMovingNext()) {
		/* Do not straighten curves, slopes, depots, or tunnel/bridge spans. */
		if (v->direction != front->direction || v->IsDrivingBackwards() != front->IsDrivingBackwards() ||
				v->z_pos != front->z_pos || (v->track & (TRACK_BIT_WORMHOLE | TRACK_BIT_DEPOT)) ||
				(v->x_pos - front->x_pos) * delta.y != (v->y_pos - front->y_pos) * delta.x) return false;
		/* Stay inside the occupied footprint, and reject large/disconnected gaps. */
		if (position.x < min_x || position.x > max_x || position.y < min_y || position.y > max_y ||
				abs(position.x - v->x_pos) > VEHICLE_LENGTH || abs(position.y - v->y_pos) > VEHICLE_LENGTH) return false;
		const TileIndex target_tile = TileVirtXY(position.x, position.y);
		if (target_tile != v->tile) {
			bool same_platform = IsRailStationTile(v->tile) && IsRailStationTile(target_tile) && IsCompatibleTrainStationTile(target_tile, v->tile);
			if (IsDiagonalRailStationTile(v->tile) && IsDiagonalRailStationTile(target_tile)) {
				const Track track = GetSpacingTrackOnDiagonalPlatform(v, target_tile);
				same_platform = track != INVALID_TRACK && RailPlatformPosition{target_tile, TrackToTrackdir(track)}.IsContinuationOf({v->tile, v->GetVehicleTrackdir()});
			}
			const bool same_rail = IsPlainRailTile(v->tile) && IsPlainRailTile(target_tile) &&
					GetTileOwner(target_tile) == v->owner && (GetTrackBits(target_tile) & v->track) == v->track;
			if ((!same_platform && !same_rail) || GetSlopePixelZ(position.x, position.y, true) != v->z_pos) return false;
		}
		/* Validate the entire consist before applying any corrections. Aligned
		 * vehicles would return immediately from MoveTrainToPosition. */
		if (position.x != v->x_pos || position.y != v->y_pos) positions.emplace_back(v, position);
		if (v->GetMovingNext() != nullptr) {
			const int offset = v->CalcNextVehicleOffset();
			position.x -= delta.x * offset;
			position.y -= delta.y * offset;
		}
	}
	if (positions.empty()) return false;
	FreeTrainTrackReservation(consist);
	for (const auto &[v, target] : positions) MoveTrainToPosition(v, target.x, target.y);
	consist->lookahead.reset();
	if (IsHoldingForCouple(consist)) HoldWaitingTrainBody(consist);
	else TryPathReserve(consist, true, true);
	return true;
}

/**
 * Reverse a train for coupling by flipping the consist in place.
 *
 * The chain order is reversed without exchanging multi-part members' positions.
 * Unit-main pointers keep their identity, and the moving tail or waiting head
 * anchors the subsequent spacing correction.
 */
static void ReverseTrainForCouple(Train *v, bool joint_at_tail)
{
	/* Physical reversal always operates on the whole chain; callers may pass
	 * the primary vehicle which can sit mid-chain. */
	v = v->First();
	ReverseTrainNoSwapVehicles(v);
	/* The flip reverses the chain order, so the local pointer now sits
	 * mid-chain; re-anchor at the new chain head before re-spacing. */
	v = v->First();
	RespaceFlippedHalf(v, joint_at_tail);
	/* Re-spacing can move vehicles across tile boundaries; repair again so
	 * later movement also sees valid track. */
	ChainOnRail(v);
}

/**
 * Make the moving consist take over the waiting consist's schedule: the order
 * list (incl. shared chain membership), the primary order list, the execution
 * position and the dispatch/timetable state are all taken from the waiting
 * consist instead of keeping the moving consist's own schedule.
 * @param v the surviving (moving) consist's primary vehicle
 * @param u the waiting consist's primary vehicle
 */
static void AdoptCoupleWaitingSchedule(Train *v, Train *u)
{
	if (u->orders == nullptr) return;
	OrderList *adopted = u->orders;

	if (v->orders != adopted) {
		/* Leave our own order list first. */
		if (v->orders == nullptr) {
			/* There is no old order list to detach. */
		} else if (v->IsOrderListShared()) {
			v->RemoveFromShared();
		} else if (v->orders->IsPlayerCreated()) {
			v->orders->RemoveVehicle(v);
		} else if (OrderListIsSomeonesHome(v->orders)) {
			/* Another vehicle away on an execute-schedule detour calls this list home, so it has
			 * to survive. Only detach from it; leaving the vehicle in the chain with no orders
			 * would make a later join allocate a fresh empty list for it. */
			v->orders->RemoveVehicle(v);
		} else {
			v->orders->FreeChain(false);
		}
		v->orders = adopted;
		adopted->AssignVehicle(v);
	}

	/* Take over the waiting consist's schedule state wholesale. */
	v->primary_order = u->primary_order;
	v->primary_order_index = u->primary_order_index;
	v->execute_schedule_stack = u->execute_schedule_stack;
	v->cur_real_order_index = u->cur_real_order_index;
	v->cur_implicit_order_index = u->cur_implicit_order_index;
	v->cur_timetable_order_index = u->cur_timetable_order_index;
	/* Do not take over the waiting consist's per-leg timer: it counts the whole
	 * wait-for-couple dwell, which must not be charged to the first leg the
	 * merged consist measures. The approach leg of the couple order was already
	 * booked and cleared in Couple() above. */
	v->current_order_time = 0;
	v->lateness_counter = u->lateness_counter;
	v->timetable_start = u->timetable_start;
	v->dispatch_records = u->dispatch_records;
	u->dispatch_records.clear();
	for (VehicleFlag flag : {VehicleFlag::TimetableStarted, VehicleFlag::AutofillTimetable,
			VehicleFlag::AutofillPreserveWaitTime, VehicleFlag::ScheduledDispatch,
			VehicleFlag::TimetableSeparation, VehicleFlag::AutomateTimetable,
			VehicleFlag::SeparationActive}) {
		v->vehicle_flags.Set(flag, u->vehicle_flags.Test(flag));
	}

	/* The taken-over position sits on the order the waiting consist was held
	 * at -- usually 'wait for couple'. Advance past it, otherwise the merged
	 * consist would re-enter the wait and never continue. */
	if (u->current_order.IsType(OT_WAIT_COUPLE)) {
		v->IncrementRealOrderIndex();
	}

	/* Let the next ProcessOrders pick up the order at the taken-over position. */
	v->current_order.Free();
	v->SetDestTile(INVALID_TILE);
	v->last_station_visited = u->last_station_visited;
}

void FollowPassengerScheduleAfterSplit(const Train &moving, const Train &waiting, VehicleOrderID split);


/**
 * Centre-to-centre distance between the two vehicles that meet at a coupling
 * joint when their ends just touch. Follows the same rounding rule as
 * Train::CalcNextVehicleOffset(): for a vehicle of odd length the half towards
 * the front is one unit longer, so the leading vehicle rounds up its own half
 * only when driving backwards, and the following vehicle gets the complementary
 * rounding.
 * @param front_len              Length (in vehicle units) of the leading vehicle.
 * @param back_len               Length (in vehicle units) of the following vehicle.
 * @param front_driving_backwards Whether the leading vehicle is driving backwards.
 * @return Distance in vehicle units (same units as x_pos/y_pos offsets).
 */
static int CoupleJointOffset(uint8_t front_len, uint8_t back_len, bool front_driving_backwards)
{
	uint8_t rounding = front_driving_backwards ? 1 : 0;
	return (front_len + rounding) / 2 + (back_len + 1 - rounding) / 2;
}

/** Get the physical tile for cargo payment; buried and bridge trains keep tile as an anchor. */
TileIndex Train::GetCargoTile() const
{
	if (IsTrainOnBuriedRail(this) || (this->track & TRACK_BIT_WORMHOLE) != 0) {
		return TileVirtXY(this->x_pos, this->y_pos);
	}
	return this->tile;
}

/**
 * Get the location of the next station to visit.
 * @param station Next station to visit.
 * @return Location of the new station.
 */
TileIndex Train::GetOrderStationLocation(StationID station)
{
	if (station == this->last_station_visited) this->last_station_visited = StationID::Invalid();

	const Station *st = Station::GetIfValid(station);
	if (st == nullptr || !st->facilities.Test(StationFacility::Train)) {
		/* The destination no longer exists or has no trainstation tiles. */
		this->IncrementRealOrderIndex();
		return {};
	}

	return st->xy;
}

/** Goods at the consist have changed, update the graphics, cargo, and acceleration. */
void Train::MarkDirty()
{
	/* Callable on any vehicle of the chain (e.g. a primary vehicle that is not
	 * the chain head): refresh the whole physical chain and recompute the
	 * consist caches on the chain head. */
	Train *v = this->First();
	do {
		v->colourmap = PAL_NONE;
		v->InvalidateImageCache();
		v->UpdateViewport(true, false);
	} while ((v = v->Next()) != nullptr);

	/* need to update acceleration and cached values since the goods on the train changed. */
	/* MarkDirty() may be called on a primary vehicle that is not the chain head.
	 * ConsistChanged() recomputes the consist-level caches on the head and
	 * BroadcastConsistCaches() propagates them to the whole chain, so every
	 * vehicle (and network peers) sees the same values. */
	this->First()->ConsistChanged({});
}

/**
 * This function looks at the vehicle and updates its speed (cur_speed
 * and subspeed) variables. Furthermore, it returns the distance that
 * the train can drive this tick. #Vehicle::GetAdvanceDistance() determines
 * the distance to drive before moving a step on the map.
 * @return distance to drive.
 */
int Train::UpdateSpeed(MaxSpeedInfo max_speed_info)
{
	AccelStatus accel_status = this->NeedsCabFlip() ? AS_BRAKE : this->GetAccelerationStatus();
	if (this->lookahead != nullptr && this->lookahead->flags.Test(TrainReservationLookAheadFlag::ApplyAdvisory) && this->cur_speed <= max_speed_info.strict_max_speed) {
		this->lookahead->flags.Reset(TrainReservationLookAheadFlag::ApplyAdvisory);
	}
	GroundVehicleAcceleration acceleration;
	int min_speed = 0;
	switch (_settings_game.vehicle.train_acceleration_model) {
		default: NOT_REACHED();
		case AccelerationModel::Original:
			acceleration = { this->acceleration * (accel_status == AS_BRAKE ? -4 : 2), this->acceleration * -4 };
			break;
		case AccelerationModel::Realistic:
			if (accel_status != AS_BRAKE && !this->IsFrontWagon()) min_speed = 2;
			acceleration = this->GetAcceleration();
			break;
	}

	/* At shunting speed an interrupted approach may clear an occupied
	 * turnout. Do not accelerate or override any strict or advisory brake. */
	if (this->flags.Test(VehicleRailFlag::CoupleApproachBraking) && this->cur_speed <= _breakdown_speeds[15] &&
			this->cur_speed < max_speed_info.strict_max_speed && this->cur_speed < max_speed_info.advisory_max_speed &&
			this->CanCoastOffCoupleTurnout()) {
		acceleration.acceleration = 0;
	}
	return this->DoUpdateSpeed(acceleration, min_speed, max_speed_info.strict_max_speed, max_speed_info.advisory_max_speed, this->UsingRealisticBraking());
}
/**
 * Handle all breakdown related stuff for a train consist.
 * @param v The front engine.
 */
static bool HandlePossibleBreakdowns(Train *v)
{
	dbg_assert(v->IsFrontEngine());
	/* Breakdown state is per-vehicle; iterate the whole physical chain, which
	 * may extend before the primary vehicle when it is not the chain head. */
	for (Train *u = v->First(); u != nullptr; u = u->Next()) {
		if (u->breakdown_ctr != 0 && (u->IsEngine() || u->IsMultiheaded())) {
			if (u->breakdown_ctr <= 2) {
				if (u->HandleBreakdown()) return true;
				/* We check the order of v (the first vehicle) instead of u here! */
			} else if (!v->current_order.IsType(OT_LOADING)) {
				u->breakdown_ctr--;
			}
		}
	}
	return false;
}

/**
 * Trains enters a station, send out a news item if it is the first train, and start loading.
 * @param consist Train that entered the station.
 * @param station Station visited.
 */
static void TrainEnterStation(Train *consist, StationID station)
{
	/* External stations cannot execute loading or decoupling. */
	if (consist->IsInExternalTrip()) return;
	/* Everything below (orders, loading state, decouple handling) is
	 * primary-hosted consist information; the caller only passes the physical
	 * chain head because that is what movement code has at hand. */
	consist = consist->Primary();
	if (consist->current_order.IsBaseStationOrder() && consist->current_order.GetDestination() == station) consist->HandlePathfindingResult(true);
	/* A loaded game can still have an active station transaction after the
	 * active order reverted to the station approach. Resume that transaction
	 * before any split or timetable work can book the same arrival twice. */
	if (consist->cargo_payment != nullptr &&
			((consist->current_order.IsType(OT_LOADING) && consist->last_station_visited == station) ||
			 (consist->current_order.IsType(OT_GOTO_STATION) && consist->current_order.GetDestination() == station))) {
		auto &queue = Station::Get(station)->loading_vehicles;
		if (std::find(queue.begin(), queue.end(), consist) == queue.end()) {
			consist->RemoveFromLoadingQueues();
			queue.push_back(consist);
		}
		consist->last_station_visited = station;
		consist->current_order.MakeLoading(true);
		consist->current_order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
		consist->cur_speed = 0;
		SetWindowDirty(WindowClass::VehicleView, consist->index);
		return;
	}
	const bool checkpoint_stop_order = consist->current_order.IsType(OT_GOTO_WAYPOINT) ||
			(consist->current_order.IsType(OT_GOTO_STATION) && (consist->current_order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION));
	if (checkpoint_stop_order && TrainShouldWaitForCoupleAtCheckpoint(consist, nullptr, station, true)) {
		consist->cur_speed = 0;
		consist->subspeed = 0;
		return;
	}
	if (checkpoint_stop_order && !consist->current_order.ShouldStopAtStation(consist, station, consist->current_order.IsType(OT_GOTO_WAYPOINT))) {
		/* The stop was synthesized only for a pass-through checkpoint check;
		 * keep the original via order so it can advance normally. */
		return;
	}
	consist->last_station_visited = station;
	if (consist->current_order.IsType(OT_WAIT_COUPLE) && consist->current_order.HasWaitCoupleStation() && consist->current_order.GetWaitCoupleStation() == station) {
		UpdateVehicleTimetable(consist, true);
		consist->cur_speed = 0;
		consist->subspeed = 0;
		consist->SetDestTile(INVALID_TILE);
		StopForCoupleHold(consist);
		return;
	}

	BaseStation *bst = BaseStation::Get(station);

	if (Waypoint::IsExpected(bst)) {
		consist->DeleteUnreachedImplicitOrders();
		UpdateVehicleTimetable(consist, true);
		consist->last_station_visited = station;
		consist->force_proceed = TFP_NONE;
		SetWindowDirty(WindowClass::VehicleView, consist->index);
		consist->current_order.MakeWaiting();
		consist->current_order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
		consist->cur_speed = 0;
		consist->subspeed = 0;
		consist->UpdateTrainSpeedAdaptationLimit(0);
		return;
	}

	Train *u = nullptr;
	uint8_t load_trains = DECOUPLE_NO_LOAD;
	uint8_t reset_lateness = 0;
	const OrderListID arrival_order_list = consist->orders != nullptr ? consist->orders->index : OrderListID::Invalid();
	const VehicleOrderID arrival_order = consist->cur_real_order_index;
	bool arrival_booked = false;
	bool first_keeps_arrival = false;
	bool second_keeps_arrival = false;
	/* The real order identifies the scheduled stop. An implicit order can still
	 * occupy the other index after an intermediate stop. Resolve the marker
	 * from the real order before aligning the indices for the split helpers. */
	const Order *station_order = consist->GetOrder(consist->cur_real_order_index);
	const Order *decouple_flags_order = nullptr;
	if (consist->current_order.GetDestination() == station && consist->current_order.GetDecouple() == ODF_DECOUPLE &&
			station_order != nullptr && station_order->IsType(OT_GOTO_STATION) &&
			station_order->GetDestination() == station && station_order->GetDecouple() == ODF_DECOUPLE) {
		const Order *marker = consist->GetOrder(consist->cur_real_order_index + 1);
		if (marker != nullptr && marker->IsType(OT_DECOUPLE)) {
			decouple_flags_order = marker;
			if (consist->cur_implicit_order_index != consist->cur_real_order_index) {
				consist->cur_implicit_order_index = consist->cur_real_order_index;
				consist->cur_timetable_order_index = INVALID_VEH_ORDER_ID;
			}
		}
	}
	const bool want_decouple = decouple_flags_order != nullptr;
	/* Which parts may leave the station in the same direction as the other
	 * part. For such a part the JustDecoupled flag below is withheld, so the
	 * normal departure reverse check can turn it back around once its natural
	 * side is blocked; waiting for the other part to leave is handled by path
	 * reservation. When both parts request the original direction, the physical
	 * trailer waits for the leading part to clear the platform and neither part
	 * reverses while still in the station. */
	bool first_same_dir = decouple_flags_order != nullptr && decouple_flags_order->GetDecoupleFirstSameDirExit();
	bool second_same_dir = decouple_flags_order != nullptr && decouple_flags_order->GetDecoupleSecondSameDirExit();
	bool both_same_dir = first_same_dir && second_same_dir;
	Debug(desync, 1, "TrainEnterStation: veh={} st={} tile=({},{}) want_decouple={} ordertype={}", consist->index, station, TileX(consist->tile), TileY(consist->tile), want_decouple, (int)consist->current_order.GetType());
	if (consist->current_order.IsType(OT_GOTO_STATION) && consist->current_order.GetDestination() == station) consist->ApplyStationServiceNumber(consist->current_order);
	const PassengerTariff original_fare = consist->passenger_tariff;
	std::string station_service_number = consist->GetActiveServiceNumber();
	const bool station_service_uses_dispatch = consist->fixed_service_number.empty() && !consist->service_number_suppressed;
	bool service_number_split = false;
	std::unique_ptr<OrderList> wait_orders[2];
	DecouplePlan decouple_plan;
	bool decouple_done = false;
	bool decouple_split = false;
	if (want_decouple) {
		/* A new split order replaces any previous pairing, even if it cannot cut. */
		for (Train *w = consist->First(); w != nullptr; w = w->Next()) w->ClearSplitPartner();
		decouple_plan = PlanDecouple(consist);
		if (decouple_plan.outcome != DecoupleOutcome::Failed) {
			const StringID order_failure = PrepareDecoupleWaitOrders(consist, wait_orders, decouple_plan.outcome == DecoupleOutcome::Split);
			if (order_failure != STR_NULL) {
				decouple_plan.outcome = DecoupleOutcome::Failed;
				decouple_plan.failure_reason = order_failure;
			}
		}
		decouple_done = decouple_plan.outcome != DecoupleOutcome::Failed;
	}
	if (decouple_done) {
		const Train *arrival_front = consist->GetMovingFront();
		TrainHoldReservation arrival_path;
		if (!consist->flags.Test(VehicleRailFlag::Stuck)) GetTrainHoldReservation(consist, arrival_path);
		bool consist_in_rear = false;
		if (decouple_plan.outcome == DecoupleOutcome::Split) {
			StringID decouple_failure_reason = STR_NULL;
			DecoupleOutcome outcome = DecoupleOutcome::Failed;
			u = DecoupleTrain(consist, consist_in_rear, decouple_failure_reason, outcome);
			if (outcome != DecoupleOutcome::Split) {
				decouple_plan.outcome = DecoupleOutcome::Failed;
				decouple_plan.failure_reason = decouple_failure_reason != STR_NULL ? decouple_failure_reason : STR_DECOUPLE_DIAGNOSTIC_ARRANGEMENT;
				decouple_done = false;
				u = nullptr;
			} else {
				/* All further handling of the rear part (orders, loading, windows)
				 * must operate on its primary vehicle, not the physical chain head. */
				u = u->Primary();
				decouple_split = true;
				Debug(desync, 1, "TrainEnterStation: veh={} decoupled u={}", consist->index, u != nullptr ? u->index.base() : -1);
			}
		} else {
			/* The whole train is the first part; no physical cut is made. */
			consist->decouple_part = 1;
			u = consist;
		}
		if (decouple_done) {
			/* Remember the elapsed inbound leg before any rebooking: when a part
			 * loads at the decouple station, #SplitOrders hands this value to the
			 * part so BeginLoading books the leg from it; when a part does not
			 * load, the value is dropped so it cannot inflate the part's first
			 * measured leg after the split. */
			uint32_t decouple_inbound_time = consist->current_order_time;
			/* Book the inbound leg to the decouple station now, while the order
			 * indices still point at the station order that carries the decouple
			 * flag: after the split each part runs its own (possibly replaced)
			 * schedule and this leg would be lost. Only done when the front part
			 * will not load here -- when it loads, BeginLoading below measures
			 * and books the same leg through the regular arrival path, and a
			 * pre-booking would let it re-book a near-zero value instead. */
			const OrderDecoupleOrdersFlags first_orders_type = decouple_flags_order->GetDecoupleFirstOrdersType();
			first_keeps_arrival = first_orders_type == ODOF_KEEP_ORDERS;
			second_keeps_arrival = decouple_flags_order->GetDecoupleSecondOrdersType() == ODOF_KEEP_ORDERS;
			const bool first_part_loads = first_orders_type == ODOF_LOAD_AND_WAIT || first_orders_type == ODOF_KEEP_ORDERS || first_orders_type == ODOF_LOAD_AND_SCHEDULE;
			if (!first_part_loads) {
				/* A via-station stop leaves the timetable index invalid after the
				 * realignment above; the leg belongs to the real current order. */
				if (consist->cur_timetable_order_index == INVALID_VEH_ORDER_ID) consist->cur_timetable_order_index = consist->cur_real_order_index;
				UpdateVehicleTimetable(consist, true);
				arrival_booked = true;
			}
			/* When the front part does not load here, nobody runs the loading flow
			 * on this (original) order list: rear parts that load get their own
			 * private copy of the order list (or a schedule wrapper), so the wait
			 * time measured during their loading is booked on the copy and this
			 * list's station order would never be timetabled. Book the dwell here:
			 * from this schedule's viewpoint the vehicle stops only to split and
			 * leaves right away, so the wait is about zero. Only ODOF_KEEP_ORDERS
			 * keeps the rear part on this very shared list, and its loading flow
			 * then books the real wait time, so skip the pre-booking for it. */
			const OrderDecoupleOrdersFlags second_orders_type = decouple_flags_order->GetDecoupleSecondOrdersType();
			if (second_orders_type != ODOF_KEEP_ORDERS) {
				Order *station_order = consist->GetOrder(consist->cur_real_order_index);
				if (station_order != nullptr && station_order->IsType(OT_GOTO_STATION) && !station_order->IsWaitTimetabled()) {
					int total_delta = -station_order->GetWaitTime();
					int timetable_delta = -station_order->GetTimetabledWait();
					station_order->SetWaitTime(0);
					station_order->SetWaitTimetabled(true);
					consist->current_order.SetWaitTime(0);
					consist->current_order.SetWaitTimetabled(true);
					consist->orders->UpdateTotalDuration(total_delta);
					consist->orders->UpdateTimetableDuration(timetable_delta);
				}
			}
			/* Arrival bookkeeping may just have selected this stop's dispatch slot. */
			if (station_service_uses_dispatch) station_service_number = consist->GetActiveServiceNumber();
			const bool decoupled = decouple_split;
			if (decoupled) {
				consist->split_partner = u->index;
				u->split_partner = consist->index;
				/* After the split, whichever part trails in the movement direction must
				 * be reversed so the two parts drive away from each other. With
				 * chain-forward movement the rear physical part trails; when driving
				 * backwards the front physical part does. The consist part is the
				 * rear physical part exactly when the decoupled head-side part was
				 * engine-less (consist_in_rear), so the trailer cannot be derived from
				 * the decouple roles alone. */
				const bool backwards = consist->vehicle_flags.Test(VehicleFlag::DrivingBackwards);
				Train *trailer = (backwards != consist_in_rear) ? consist : u;
				/* Both parts are marked before the reversal: reversing re-reserves the
				 * part's path, and a part that is still standing in the station it
				 * decoupled at must not long-reserve (see IsReservationLookAheadLongEnough),
				 * otherwise the reversal makes it hold the block past the station, on the
				 * side the train arrived from. */
				if (!first_same_dir || both_same_dir) consist->flags.Set(VehicleRailFlag::JustDecoupled);
				if (!second_same_dir || both_same_dir) u->flags.Set(VehicleRailFlag::JustDecoupled);
				if ((trailer == consist && first_same_dir) || (trailer == u && second_same_dir)) {
					/* The old forward path follows the original moving front, not the
					 * original primary, which may have ended up in the trailer. */
					trailer->flags.Set(VehicleRailFlag::SameDirDecouplePending);
					trailer->lookahead.reset();
				}
				if (trailer == consist) {
					if (!both_same_dir) ReverseTrainDirection(consist, true);
					consist = consist->Primary();
				}
				/* For the decoupled part, do the opposite: if it is driving forward (towards
				 * the front part), reverse it now so it drives away from the front part, then
				 * forbid reversing until it leaves the station. */
				if (u != nullptr && u != consist && trailer == u) {
					if (!both_same_dir) ReverseTrainDirection(u, true);
					u = u->Primary();
				}
			}
			service_number_split = decoupled;
			reset_lateness = SplitOrders(consist, u, load_trains, wait_orders, decouple_inbound_time, decoupled);
			if (decoupled && second_keeps_arrival && !first_keeps_arrival && consist->orders != u->orders) {
				if (consist->orders != nullptr && consist->orders->index == arrival_order_list) {
					FollowPassengerScheduleAfterSplit(*consist, *u, arrival_order + 1);
				} else {
					FollowPassengerSchedule(consist->index, u);
				}
			}
			/* The split can leave either part's carrier pointer on a vehicle that is
			 * no longer that part's primary, and both the FreeTrainTrackReservation()
			 * calls below and every use of current_order assume the primary. Re-anchor
			 * both parts on their primary so the split-off part is not driven from a
			 * stale member (that mismatch also tripped the assert inside
			 * FreeTrainTrackReservation in a real crash). */
			consist = consist->Primary();
			if (!consist->IsPrimaryVehicle()) consist = consist->First();
			if (u != nullptr && u != consist) {
				u = u->Primary();
				/* A primary pointer can survive with its front flag gone; the
				 * assert in FreeTrainTrackReservation only looks at the flag. */
				if (!u->IsPrimaryVehicle()) u = u->First();
			}
			/* The split moved vehicles -- and the primary that carries the breakdown
			 * bookkeeping -- between the two parts, so both have to be recomputed for
			 * each part; see #RefreshConsistBreakdownState. A failed split (u == consist)
			 * leaves one intact consist, for which the recomputation is a no-op. */
			RefreshConsistBreakdownState(consist);
			if (u != nullptr) RefreshConsistBreakdownState(u);
			/* ProcessOrders inside SplitOrders runs GetOrderStationLocation, which
			 * clears last_station_visited when the (new) destination equals it.
			 * Both parts are still standing at this station and BeginLoading below
			 * needs the station id, so restore it. */
			consist->last_station_visited = station;
			if (u != nullptr) u->last_station_visited = station;
			/* A part allowed a same-direction exit carries no JustDecoupled flag, but
			 * a part that does not load never passes the OT_LEAVESTATION departure
			 * handling where the usual reverse check lives, so it would drive off in
			 * its forced-reversed orientation without ever reconsidering. Give such a
			 * part the usual chance to reverse in the station right away; loading
			 * parts get the same check again when they depart. */
			if (decoupled) {
				for (auto [part, load_bit] : {std::pair{consist, DECOUPLE_LOAD_FIRST}, std::pair{u, DECOUPLE_LOAD_SECOND}}) {
					/* A loading part has not selected its departure order yet. */
					if (load_trains & load_bit) continue;
					if (IsHoldingForCouple(part)) {
						/* Only the original front can inherit the pre-split proof. A
						 * newly detached sibling is allowed behind it, never ahead. */
						const bool arrival_leader = part->GetMovingFront() == arrival_front;
						HoldWaitingTrainBody(part, arrival_leader ? &arrival_path : nullptr, part == consist ? u : consist);
						continue;
					}
					if (!part->flags.Any({VehicleRailFlag::JustDecoupled, VehicleRailFlag::SameDirDecouplePending}) && CheckReverseTrain(part)) part->flags.Set(VehicleRailFlag::Reversing);
					RecheckSignalsAndTryReserve(part);
				}
			}
		}
	}
	if (!decouple_done) {
		if (want_decouple && consist->owner == _local_company) {
			const StringID reason = decouple_plan.failure_reason != STR_NULL ? decouple_plan.failure_reason : STR_DECOUPLE_DIAGNOSTIC_ARRANGEMENT;
			AddVehicleAdviceNewsItem(AdviceType::Order, GetEncodedString(STR_NEWS_ORDER_DECOUPLE_FAILED_REASON, consist->index, reason), consist->index);
		}
		load_trains = DECOUPLE_LOAD_FIRST;
	}

	/* check if a train ever visited this station before */
	Station *st = Station::From(bst);
	if (!st->had_vehicle_of_type.Test(StationVehicleType::Train)) {
		st->had_vehicle_of_type.Set(StationVehicleType::Train);
		AddVehicleNewsItem(
			GetEncodedString(STR_NEWS_FIRST_TRAIN_ARRIVAL, st->index),
			consist->owner == _local_company ? NewsType::ArrivalCompany : NewsType::ArrivalOther,
			consist->index,
			st->index
		);
		AI::NewEvent(consist->owner, new ScriptEventStationFirstVehicle(st->index, consist->index));
		Game::NewEvent(new ScriptEventStationFirstVehicle(st->index, consist->index));
	}

	/* When train station servicing is enabled, service the train here at the station it has
	 * arrived at, instead of it being routed to a depot. This runs on arrival rather than as part
	 * of loading, so it also covers arrivals that unload and load nothing: a decouple station with
	 * the "keep orders, but do not load" setting still gets the consist serviced here. */
	if (_settings_game.vehicle.train_service_at_station && consist->IsServiceIntervalDue()) {
		VehicleServiceInDepot(consist);
	}

	if (load_trains & DECOUPLE_LOAD_FIRST) {
		consist->force_proceed = TFP_NONE;
		InvalidateWindowData(WindowClass::VehicleView, consist->index);
		consist->BeginLoading(first_keeps_arrival && arrival_booked && consist->orders != nullptr && consist->orders->index == arrival_order_list);
		if (first_keeps_arrival && consist->orders != nullptr && consist->orders->index == arrival_order_list) {
			arrival_booked = true;
			/* Both parts may keep this shared list. The rear part was copied
			 * before the front began loading, so carry over the one booked
			 * arrival rather than consuming the next dispatch slot for it. */
			if (second_keeps_arrival && u != nullptr && u != consist && u->orders == consist->orders && (load_trains & DECOUPLE_LOAD_SECOND)) {
				u->lateness_counter = consist->lateness_counter;
				u->timetable_start = consist->timetable_start;
				u->dispatch_records = consist->dispatch_records;
				u->cur_timetable_order_index = consist->cur_timetable_order_index;
				u->vehicle_flags.Set(VehicleFlag::TimetableStarted, consist->vehicle_flags.Test(VehicleFlag::TimetableStarted));
			}
		}
	}
	if (u != nullptr && u != consist && (load_trains & DECOUPLE_LOAD_SECOND)) {
		u->force_proceed = TFP_NONE;
		InvalidateWindowData(WindowClass::VehicleView, u->index);
		u->BeginLoading(second_keeps_arrival && arrival_booked && u->orders != nullptr && u->orders->index == arrival_order_list);
	}

	if (u != nullptr && u != consist) {
		consist->Primary()->passenger_tariff = !first_keeps_arrival && second_keeps_arrival ? PassengerTariff{} : original_fare;
		u->Primary()->passenger_tariff = !first_keeps_arrival && second_keeps_arrival ? original_fare : PassengerTariff{};
	}
	/* BeginLoading has now booked the inbound leg (including the one-off load
	 * wrapper). Reset each part that adopted a new list unless it opted to keep the offset;
	 * keep dwell timers, dispatch slots and the continuing part's timing intact. */
	for (auto [part, bit] : {std::pair{consist, DECOUPLE_LOAD_FIRST}, std::pair{u, DECOUPLE_LOAD_SECOND}}) {
		if ((reset_lateness & bit) == 0) continue;
		/* A dispatch-controlled stop uses the offset to enforce its selected
		 * departure slot, not merely historical early running. Keep that clock. */
		const Order *stop = part->GetOrder(part->cur_implicit_order_index);
		if (part->current_order.IsAnyLoadingType() && part->vehicle_flags.Test(VehicleFlag::ScheduledDispatch) &&
				stop != nullptr && stop->IsScheduledDispatchOrder(true)) continue;
		part->lateness_counter = 0;
		part->ResetDepotUnbunching();
		SetWindowDirty(WindowClass::VehicleTimetable, part->index);
	}

	if (service_number_split) {
		/* A loading first part may only book its dispatch slot in BeginLoading. */
		if (station_service_uses_dispatch) {
			const std::string dispatched_number = consist->GetActiveServiceNumber();
			if (!dispatched_number.empty()) station_service_number = dispatched_number;
		}
		for (Train *part : {consist->Primary(), u->Primary()}) {
			bool has_wagon = false;
			for (const Train *w = part->First(); w != nullptr; w = w->Next()) if (w->IsWagon() && !w->IsArticulatedPart()) has_wagon = true;
			part->fixed_service_number = has_wagon ? std::string_view(station_service_number) : std::string_view{};
			part->service_number_suppressed = !has_wagon;
			SetWindowDirty(WindowClass::VehicleView, part->index);
		}
		InvalidateWindowClassesData(WindowClass::DepartureBoard);
	}

	/* The arrival handler stops the whole consist so the split can happen.
	 * Afterwards each part's primary must be un-stopped again: the front part
	 * departs on its own orders, and the rear part must remain drivable for
	 * its own schedule / wait-for-couple hold. Non-decouple arrivals have no
	 * rear part (u == nullptr). */
	consist->Primary()->vehstatus.Reset(VehState::Stopped);
	if (u != nullptr) u->Primary()->vehstatus.Reset(VehState::Stopped);

	for (const Train *w = consist->First(); w != nullptr; w = w->Next()) {
	}
	if (u != nullptr) {
		for (const Train *w = u->First(); w != nullptr; w = w->Next()) {
		}
	}

	if (load_trains != DECOUPLE_NO_LOAD && IsRailStationTile(consist->GetStationLoadingVehicle()->tile)) {
		TileIndex station_tile = consist->GetStationLoadingVehicle()->tile;
		TriggerStationRandomisation(st, station_tile, StationRandomTrigger::VehicleArrives);
		TriggerStationAnimation(st, station_tile, StationAnimationTrigger::VehicleArrives);
	}
}

/**
 * Check if the vehicle is compatible with the specified tile.
 * @param v The train to check.
 * @param tile The tile to check.
 * @param check_railtype Should we check the railtype for compatibility?
 * @return \c true iff the tile is compatible with the train.
 */
static inline bool CheckCompatibleRail(const Train *v, TileIndex tile, DiagDirection enterdir, bool check_railtype)
{
	return IsInfraTileUsageAllowed(VehicleType::Train, v->owner, tile) &&
			(!check_railtype || v->compatible_railtypes.Test(GetRailTypeByEntryDir(tile, enterdir)));
}

/** Data structure for storing engine speed changes of an acceleration type. */
struct AccelerationSlowdownParams {
	uint8_t small_turn; ///< Speed change due to a small turn.
	uint8_t large_turn; ///< Speed change due to a large turn.
	uint8_t z_up;       ///< Fraction to remove when moving up.
	uint8_t z_down;     ///< Fraction to add when moving down.
};

/** Speed update fractions for each acceleration type. */
static const AccelerationSlowdownParams _accel_slowdown[] = {
	/* normal accel */
	{256 / 4, 256 / 2, 256 / 4, 2}, ///< normal
	{256 / 4, 256 / 2, 256 / 4, 2}, ///< monorail
	{0,       256 / 2, 256 / 4, 2}, ///< maglev
};

/**
 * Modify the speed of the vehicle due to a change in altitude.
 * @param consist %Train to update.
 * @param z_diff Z difference new - old.
 */
static inline void AffectSpeedByZChange(Train *consist, int z_diff)
{
	if (z_diff == 0 || _settings_game.vehicle.train_acceleration_model != AccelerationModel::Original) return;

	const AccelerationSlowdownParams *asp = &_accel_slowdown[static_cast<uint>(consist->GetAccelerationType())];

	if (z_diff > 0) {
		consist->cur_speed -= (consist->cur_speed * asp->z_up >> 8);
	} else {
		uint16_t spd = consist->cur_speed + asp->z_down;
		if (spd <= consist->gcache.cached_max_track_speed) consist->cur_speed = spd;
	}
}

/** Use the same per-part incline and consist resistance cache as surface rail.
 * Travel is the actual movement direction, including when backing up. */
static void SetUndergroundInclination(Train *part, int grade)
{
	const bool up = grade > 0;
	const bool down = grade < 0;
	if (part->gv_flags.Test(GroundVehicleFlag::GoingUp) == up && part->gv_flags.Test(GroundVehicleFlag::GoingDown) == down) return;
	part->gv_flags.Set(GroundVehicleFlag::GoingUp, up);
	part->gv_flags.Set(GroundVehicleFlag::GoingDown, down);
	ClrBit(part->First()->vcache.cached_veh_flags, VCF_GV_ZERO_SLOPE_RESIST);
}

enum TrainMovedChangeSignalEnum {
	CHANGED_NOTHING, ///< No special signals were changed
	CHANGED_NORMAL_TO_PBS_BLOCK, ///< A PBS block with a non-PBS signal facing us
	CHANGED_LR_PBS ///< A long reserve PBS signal
};

static TrainMovedChangeSignalEnum TrainMovedChangeSignal(Train *consist, TileIndex tile, DiagDirection dir, bool is_front)
{
	if (IsTileType(tile, TileType::Railway) &&
			GetRailTileType(tile) == RailTileType::Signals) {
		TrackdirBits tracks = TrackBitsToTrackdirBits(GetTrackBits(tile)) & DiagdirReachesTrackdirs(dir);
		Trackdir trackdir = FindFirstTrackdir(tracks);
		if (UpdateSignalsOnSegment(tile,  TrackdirToExitdir(trackdir), GetTileOwner(tile)) == SigSegState::Path && HasSignalOnTrackdir(tile, trackdir)) {
			/* A PBS block with a non-PBS signal facing us? */
			if (!IsPbsSignal(GetSignalType(tile, TrackdirToTrack(trackdir)))) return CHANGED_NORMAL_TO_PBS_BLOCK;

			if (is_front && HasLongReservePbsSignalOnTrackdir(consist, tile, trackdir, _settings_game.vehicle.train_braking_model == TBM_REALISTIC, 0)) return CHANGED_LR_PBS;
		}
	}
	if (IsTileType(tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationExit(tile) && GetTunnelBridgeDirection(tile) == ReverseDiagDir(dir)) {
		if (UpdateSignalsOnSegment(tile, dir, GetTileOwner(tile)) == SigSegState::Path) {
			return CHANGED_NORMAL_TO_PBS_BLOCK;
		}
	}
	if (is_front && _settings_game.vehicle.train_braking_model == TBM_REALISTIC && IsTileType(tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationEntrance(tile)) {
		TrackdirBits tracks = TrackBitsToTrackdirBits(GetTunnelBridgeTrackBits(tile)) & DiagdirReachesTrackdirs(dir);
		Trackdir trackdir = FindFirstTrackdir(tracks);
		if (CheckLongReservePbsTunnelBridgeOnTrackdir(consist, tile, trackdir) != INVALID_TILE) return CHANGED_LR_PBS;
	}

	return CHANGED_NOTHING;
}

static TrackBits GetRailReservationTracks(TileIndex tile)
{
	if (!IsValidTile(tile)) return TRACK_BIT_NONE;
	return TrackdirBitsToTrackBits(GetTileTrackdirBits(tile, TransportType::Rail, 0));
}

/** Resolve the occupied rail piece without using the wreck's animated facing. */
static TrackBits GetPhysicalTrainReservationTrack(const Train *part)
{
	if (!IsValidTile(part->tile) || part->track == TRACK_BIT_DEPOT || IsTrainInUndergroundLayer(part)) return TRACK_BIT_NONE;
	TrackBits track = part->track & TRACK_BIT_MASK;
	if (part->track & TRACK_BIT_WORMHOLE) {
		if (!IsRailTunnelBridgeTile(part->tile)) return TRACK_BIT_NONE;
		const TrackBits across = GetAcrossTunnelBridgeTrackBits(part->tile);
		track = part->track == TRACK_BIT_WORMHOLE ? across : track & across;
	}
	return HasExactlyOneBit(track) ? track & GetRailReservationTracks(part->tile) : TRACK_BIT_NONE;
}

/** Tries to reserve track under whole train consist. */
void Train::ReserveTrackUnderConsist() const
{
	for (const Train *u = this; u != nullptr; u = u->Next()) {
		const TrackBits track = GetPhysicalTrainReservationTrack(u);
		if (track != TRACK_BIT_NONE) TryReserveRailTrack(u->tile, FindFirstTrack(track));
	}
}

/**
 * The train vehicle crashed!
 * Update its status and other parts around it.
 * @param flooded Crash was caused by flooding.
 * @return Number of people killed.
 */
uint Train::Crash(bool flooded)
{
	uint victims = 0;
	TileIndex crossing = INVALID_TILE;
	Train *consist = this->Primary();
	if (consist->IsPrimaryVehicle()) {
		victims += 2; // driver

		/* Remove the reserved path in front of the train if it is not stuck.
		 * Keep unsignalled crossing reservations while the wreck occupies them. */
		if (!consist->flags.Test(VehicleRailFlag::Stuck)) FreeTrainTrackReservation(consist);
		for (const Train *v = this->First(); v != nullptr; v = v->Next()) {
			const Trackdir td = GetTrainReservationAnchor(v);
			if (!IsValidTrackdir(td)) continue;
			ClearPathReservation(v, v->tile, td);
		}

		const Train *front = consist->GetMovingFront();
		if (IsValidTrackdir(GetTrainReservationAnchor(front))) crossing = TrainApproachingCrossingTile(front);

		/* Remove the loading indicators (if any) */
		HideFillingPercent(&consist->fill_percent_te_id);
	}

	RegisterGameEvents(GEF_TRAIN_CRASH);

	victims += this->GroundVehicleBase::Crash(flooded);
	if (crossing != INVALID_TILE) UpdateLevelCrossing(crossing);

	this->crash_anim_pos = flooded ? 4000 : 1; // max 4440, disappear pretty fast when flooded
	return victims;
}

/**
 * Marks train as crashed and creates an AI event.
 * Doesn't do anything if the train is crashed already.
 * @param v first vehicle of chain
 * @return number of victims (including 2 drivers; zero if train was already crashed)
 */
static uint TrainCrashed(Train *v)
{
	uint victims = 0;

	/* do not crash train twice */
	if (!v->vehstatus.Test(VehState::Crashed)) {
		victims = v->Crash();
		TileIndex tile = v->GetMovingFront()->tile;
		AI::NewEvent(v->owner, new ScriptEventVehicleCrashed(v->index, tile, ScriptEventVehicleCrashed::CRASH_TRAIN, victims, v->owner));
		Game::NewEvent(new ScriptEventVehicleCrashed(v->index, tile, ScriptEventVehicleCrashed::CRASH_TRAIN, victims, v->owner));
	}

	return victims;
}

/**
 * Marks trains as crashed and creates an script events.
 * @param v First vehicle of first consist.
 * @param u First vehicle of second consist.
 * @return The number of victims (including 4 drivers; 2 for each train that has not previously crashed).
 */
static uint TrainsCrashed(Train *v, Train *u)
{
	/* Crash both trains. Two statements required to guarantee execution
	 * order because RandomRange() is involved. */
	uint victims = TrainCrashed(v);
	victims += TrainCrashed(u);

	/* Try to re-reserve track under already crashed train too.
	 * Crash() in TrainCrashed() clears the reservation! */
	v->ReserveTrackUnderConsist();
	u->ReserveTrackUnderConsist();

	return victims;
}

static constexpr int TRAIN_CONTACT_RADIUS = VEHICLE_LENGTH;

/** Keep a train clearing a portal out of physical conflict on the common
 * surface rail, even if another train reverses within the same rail tile. */
static bool IsBlockedWhileClearingBuriedExit(const Train *front, const GetNewVehiclePosResult &position)
{
	const Train *train = front->Primary();
	if (GetExtraplanarReservations().Claims().empty() || (!IsPlainRailTile(position.old_tile) && !HasStationTileRail(position.old_tile)) ||
			position.new_tile != position.old_tile || front->vehstatus.Test(VehState::Hidden)) return false;
	const auto claim = GetExtraplanarReservations().Claims().find(train->index);
	if (claim == GetExtraplanarReservations().Claims().end()) return false;
	const auto &path = claim->second;
	const auto &exit = path.route[path.end - 1];
	if (!IsBuriedPortalExit(exit) || DistanceManhattan(position.old_tile, exit.tile) > CeilDiv(train->gcache.cached_total_length, TILE_SIZE) + 2) return false;
	const auto track = FindFirstTrack(front->track);
	if (!IsValidTrack(track)) return false;
	for (const Train *part : VehiclesNearTileXY<VehicleType::Train>(position.x, position.y, TRAIN_CONTACT_RADIUS)) {
		if (part->Primary() == train || IsCouplePartnerOf(train, part) || part->vehstatus.Test(VehState::Hidden) ||
				part->tile != position.old_tile || part->track == TRACK_BIT_DEPOT ||
				std::abs(part->z_pos - front->z_pos) > 1 || !TrackOverlapsTracks(part->track & TRACK_BIT_MASK, track)) continue;
		const int dx = position.x - part->x_pos, dy = position.y - part->y_pos;
		const int old_dx = front->x_pos - part->x_pos, old_dy = front->y_pos - part->y_pos;
		const int distance = dx * dx + dy * dy;
		const int separation = CoupleJointOffset(front->gcache.cached_veh_length, part->gcache.cached_veh_length, front->IsDrivingBackwards());
		if (distance < separation * separation && distance < old_dx * old_dx + old_dy * old_dy) return true;
	}
	return false;
}

/** Distance to a vehicle ahead along this piece or the one it leads into. */
static std::optional<int> GetBuriedContactDistance(const Train *front, const UndergroundRouteStep &from, const Train *other)
{
	const auto position = GetTrainBuriedPosition(other);
	if (!position.has_value()) return std::nullopt;

	const int progress = GetBuriedPieceProgress(front, from.direction);
	auto to = *position;
	for (int i = 0; i < 2; ++i) {
		if (to.tile == from.tile && to.direction == from.direction &&
				to.entry_level == from.entry_level && to.exit_level == from.exit_level) {
			return GetBuriedPieceProgress(other, to.direction) - progress;
		}
		if (to.Continues(from)) return ExtraplanarTrackLength(from) - progress + GetBuriedPieceProgress(other, to.direction);
		to.direction = ReverseTrackdir(to.direction);
		std::swap(to.entry_level, to.exit_level);
	}
	return std::nullopt;
}

/** Buried trains are hashed at the mouth, not their actual location. Check the
 * claimed end directly, and fence a shared track even if the order/claim lapses. */
static bool CheckBuriedTrainContact(Train *front, bool *contact_with_waiting_sibling = nullptr)
{
	if (!IsTrainOnBuriedRail(front)) return false;
	Train *train = front->Primary();
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto claim = claims.find(train->index);
	if (claim == claims.end()) return false;
	Train *target = train->current_order.IsType(OT_GOTO_COUPLE) ? Train::GetIfValid(train->couple_target) : nullptr;
	if (target == nullptr && claim->second.shared.empty()) return false;
	const auto from = GetTrainBuriedPosition(front);
	if (!from.has_value()) return false;

	const auto contact = [&](Train *part, int share_step, int share_contact_stop) {
		if (part->Primary() == train) return false;
		const auto distance = GetBuriedContactDistance(front, *from, part);
		const int separation = CoupleJointOffset(front->gcache.cached_veh_length, part->gcache.cached_veh_length, front->IsDrivingBackwards());
		if (!distance.has_value() || *distance < 0 || *distance > separation) return false;

		const bool retry = train->cur_speed != 0 || train->tick_counter % RESERVATION_RETRY_TICKS == 0;
		train->cur_speed = 0;
		train->subspeed = 0;
		train->progress = 0;
		Train *waiting = part->Primary();
		if (contact_with_waiting_sibling != nullptr && share_step >= 0 && share_contact_stop != 0 &&
				waiting->current_order.IsType(OT_WAIT_COUPLE) && waiting->decouple_part != 0 &&
				train->decouple_part != 0 && !train->current_order.IsType(OT_WAIT_COUPLE) &&
				!train->current_order.IsType(OT_GOTO_COUPLE)) {
			*contact_with_waiting_sibling = true;
		}
		if (retry) {
			const bool ready = part == target && waiting->cur_speed == 0 &&
					(part == waiting->First() || part == waiting->Last()) && GetClaimedCoupleTarget(train) == part;
			if (SampleBuriedWait(train)) {
				DebugBuriedTrain(train, 2, "buried-couple: contact end={} target_unit={} target_company={} target_veh={} at=({},{},{}) td={} gap={}/{} ready={} claimant={}",
						part->index, waiting->unitnumber, waiting->owner, waiting->index, front->x_pos, front->y_pos, front->z_pos,
						static_cast<int>(from->direction), *distance, separation, ready, waiting->couple_claimant);
			}
			if (ready) Couple(front, waiting, part);
		}
		return true;
	};
	if (target != nullptr && contact(target, -1, -1)) return true;
	for (const auto &share : GetExtraplanarReservations().GetSavedShares(train->index)) {
		Train *other = Train::GetIfValid(share.peer);
		if (other == nullptr) continue;
		for (Train *part = other->First(); part != nullptr; part = part->Next()) {
			if (part != target && contact(part, static_cast<int>(share.step), share.contact_stop ? 1 : 0)) return true;
		}
	}
	return false;
}

static uint CheckTrainCollision(Train *v, Train *moving_front)
{
	/* not in depot */
	if (v->track == TRACK_BIT_DEPOT) return 0;

	if (_settings_game.vehicle.no_train_crash_other_company) {
		/* do not crash into trains of another company. */
		if (v->owner != moving_front->owner) return 0;
	}

	/* Self-check: a vehicle unit cannot collide with itself.
	 * This is the most common case and skipping it early avoids further calculations. */
	if (v == moving_front) return 0;

	if (v->Primary() == moving_front->Primary()) {
		/* If self-collision is disabled, skip all wagons of the same train.
		 * If enabled, only skip immediate neighbors. */
		if (!_settings_game.vehicle.train_self_collision || v == moving_front->Next() || v == moving_front->Previous()) return 0;
	}

	const int min_diff = CoupleJointOffset(moving_front->gcache.cached_veh_length, v->gcache.cached_veh_length, moving_front->IsDrivingBackwards());
	const int dist_sq = TrainContactDistanceSquared(moving_front, v, min_diff);
	if (dist_sq == INT_MAX) return 0;
	if (IsTrainOnBuriedRail(moving_front) || IsTrainOnBuriedRail(v)) {
		const auto moving = GetTrainBuriedPosition(moving_front);
		const auto other = GetTrainBuriedPosition(v);
		/* Ground traffic above the tunnel is not on the same railway. Portal
		 * conflicts with ground traffic are guarded by the exit reservation. */
		if (!moving.has_value() || !other.has_value()) return 0;
		if (moving->tile == other->tile) {
			if (!moving->ConflictsWith(*other)) return 0;
		} else {
			const UndergroundRouteStep reverse_other{other->tile, ReverseTrackdir(other->direction), other->exit_level, other->entry_level};
			if (!other->Continues(*moving) && !reverse_other.Continues(*moving) && !moving->Continues(*other) && !moving->Continues(reverse_other)) return 0;
		}
	}

	/* A train homing onto its coupling partner touches it: treat the contact
	 * as a couple instead of a crash. The moving train (OT_GOTO_COUPLE) is the
	 * survivor, the waiting train (OT_WAIT_COUPLE) is being merged in. Stop
	 * the moving train afterwards, the same way the caller stops it after a
	 * regular successful couple.
	 *
	 * Only the consist this one has actually claimed ever couples: the claim is
	 * re-validated against the order's own conditions (路签/cargo/load/...) on
	 * every tick (see #GetValidCoupleClaimant), so those need no second check
	 * here. A claim that lapsed is no longer a claim, and hitting that train
	 * is a plain collision. */
	Train *carrier = v->First()->Primary();
	bool waiting_for_us = moving_front->Primary()->current_order.IsType(OT_GOTO_COUPLE)
			&& IsHoldingForCouple(carrier)
			&& !carrier->vehstatus.Test(VehState::Crashed)
			&& GetValidCoupleClaimant(carrier) == moving_front->Primary();

	if (waiting_for_us) {
		/* Underground, contact is detected from the directed track and exact end. */
		if (IsTrainOnBuriedRail(moving_front)) return 0;
		/* A centre part on a bend can enter the collision radius before the
		 * buffers touch. Only a terminal part can form the new joint. */
		if (v != carrier->First() && v != carrier->Last()) return 0;
		Couple(moving_front, carrier);
		/* Coupling may change the physical front; motion belongs to the primary. */
		Train *consist = moving_front->Primary();
		consist->cur_speed = 0;
		consist->subspeed = 0;
		consist->progress = 0;
		return 0;
	}

	/* Exactly touching but not a valid couple: bumpers meet, nothing overlaps,
	 * so this is still not a crash (same semantics as the vanilla check). */
	if (dist_sq >= min_diff * min_diff) return 0;

	/* Crash both trains. */
	return TrainsCrashed(moving_front->First(), v->First());
}

/**
 * Checks whether the specified train has a collision with another vehicle. If
 * so, destroys this vehicle, and the other vehicle if its subtype has TS_Front.
 * Reports the incident in a flashy news item, modifies station ratings and
 * plays a sound.
 * @param moving_front %Train to test.
 * @return \c true iff there has been a collision.
 */
static bool CheckTrainCollision(Train *moving_front)
{
	/* can't collide in depot */
	if (moving_front->track == TRACK_BIT_DEPOT) return false;

	dbg_assert(moving_front->track & TRACK_BIT_WORMHOLE || IsTrainOnBuriedRail(moving_front) ||
			TileVirtXY(moving_front->x_pos, moving_front->y_pos) == moving_front->tile);

	uint num_victims = 0;

	/* Collect candidates first so processing order does not depend on tile hash
	 * or pool enumeration order: sort by consist primary, then vehicle index. */
	std::vector<Train *> candidates;
	if (moving_front->track == TRACK_BIT_WORMHOLE) {
		for (Train *u : VehiclesOnTile<VehicleType::Train>(moving_front->tile)) candidates.push_back(u);
		for (Train *u : VehiclesOnTile<VehicleType::Train>(GetOtherTunnelBridgeEnd(moving_front->tile))) candidates.push_back(u);
	} else {
		for (Train *u : VehiclesNearTileXY<VehicleType::Train>(moving_front->x_pos, moving_front->y_pos, 7)) candidates.push_back(u);
	}
	std::sort(candidates.begin(), candidates.end(), [](const Train *a, const Train *b) {
		const VehicleID ap = a->Primary() != nullptr ? a->Primary()->index : VehicleID::Invalid();
		const VehicleID bp = b->Primary() != nullptr ? b->Primary()->index : VehicleID::Invalid();
		if (ap != bp) return ap < bp;
		return a->index < b->index;
	});
	for (Train *u : candidates) {
		num_victims += CheckTrainCollision(u, moving_front);
	}

	/* any dead -> no crash */
	if (num_victims == 0) return false;

	AddTileNewsItem(GetEncodedString(STR_NEWS_TRAIN_CRASH, num_victims), NewsType::Accident, moving_front->tile);

	ModifyStationRatingAround(moving_front->tile, moving_front->Primary()->owner, -160, 30);
	if (_settings_client.sound.disaster) SndPlayVehicleFx(SND_13_TRAIN_COLLISION, moving_front);
	return true;
}

struct FindSpaceBetweenTrainsChecker {
	int32_t pos;
	uint distance;
	DiagDirection direction;

	bool operator()(const Train *v) const;
};

/** Find train in front and keep distance between trains in tunnel/bridge. */
bool FindSpaceBetweenTrainsChecker::operator()(const Train *v) const
{
	if (IsTrainInUndergroundLayer(v)) return false;
	/* Don't look at wagons between front and back of train. */
	if ((v->Previous() != nullptr && v->Next() != nullptr)) return false;

	if ((v->track & (TRACK_BIT_HORZ | TRACK_BIT_VERT)) != TRACK_BIT_NONE) {
		/* Check for vehicles on non-across track pieces of custom bridge head */
		if ((GetAcrossTunnelBridgeTrackBits(v->tile) & v->track & TRACK_BIT_ALL) == TRACK_BIT_NONE) return false;
	}

	int32_t a = 0;
	int32_t b = 0;

	switch (this->direction) {
		default: NOT_REACHED();
		case DiagDirection::NE: a = this->pos; b = v->x_pos; break;
		case DiagDirection::SE: a = v->y_pos; b = this->pos; break;
		case DiagDirection::SW: a = v->x_pos; b = this->pos; break;
		case DiagDirection::NW: a = this->pos; b = v->y_pos; break;
	}

	if (a > b && a <= (b + (int)(this->distance)) + (int)(TILE_SIZE) - 1) return true;
	return false;
}

/** Extend the regular signal interval across any platform tiles, without changing the train's saved counters. */
static uint GetStructureSignalCheckDistance(const Train *front, TileIndex tile, uint distance)
{
	const TileIndex entrance = front->tile;
	if (!IsBridge(entrance) || GetBridgePlatformByRamp(entrance) == nullptr ||
			DirToDiagDirAlongAxis(front->GetMovingDirection(), DiagDirToAxis(GetTunnelBridgeDirection(entrance))) != GetTunnelBridgeDirection(entrance)) return distance;

	const uint exit_offset = DistanceManhattan(entrance, GetOtherBridgeEnd(entrance));
	const uint offset = DistanceManhattan(entrance, tile);
	if (offset >= exit_offset) return distance;

	const uint spacing = GetTunnelBridgeSignalSimulationSpacing(entrance);
	const uint regular_boundary = (offset / spacing + 1) * spacing;
	uint boundary = regular_boundary;
	while (boundary < exit_offset && !IsTunnelBridgeMiddleSignalPosition(entrance, boundary)) boundary += spacing;
	return boundary == regular_boundary ? distance : (std::min(boundary, exit_offset) - offset) * TILE_SIZE;
}

static bool IsTooCloseBehindTrain(Train *moving_front, TileIndex tile, uint distance, bool check_endtile)
{
	Train *consist = moving_front->Primary();
	if (consist->force_proceed != 0) return false;

	const uint effective_distance = GetStructureSignalCheckDistance(moving_front, tile, distance);
	check_endtile |= effective_distance != distance;
	distance = effective_distance;

	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
		if (unlikely(consist->lookahead == nullptr)) {
			FillTrainReservationLookAhead(consist);
		}
		if (likely(consist->lookahead != nullptr)) {
			if (LookaheadWithinCurrentTunnelBridge(consist)) {
				/* lookahead is within tunnel/bridge */
				TileIndex veh_tile = moving_front->tile;
				TileIndex end = GetOtherTunnelBridgeEnd(veh_tile);
				const int raw_free_tiles = GetAvailableFreeTilesInSignalledTunnelBridge(veh_tile, end, tile);
				ApplyAvailableFreeTunnelBridgeTiles(consist->lookahead.get(), raw_free_tiles + ((raw_free_tiles != INT_MAX) ? DistanceManhattan(veh_tile, tile) : 0), veh_tile, end);
				SetTrainReservationLookaheadEnd(consist);

				if (!LookaheadWithinCurrentTunnelBridge(consist)) {
					/* Try to extend the reservation beyond the tunnel/bridge exit */
					TryLongReserveChooseTrainTrackFromReservationEnd(consist, true);
				}

				if (raw_free_tiles <= (int)(distance / TILE_SIZE)) {
					/* Revert train if not going with tunnel direction. */
					DiagDirection tb_dir = GetTunnelBridgeDirection(veh_tile);
					if (DirToDiagDirAlongAxis(moving_front->GetMovingDirection(), DiagDirToAxis(tb_dir)) != tb_dir) {
						consist->flags.Set(VehicleRailFlag::Reversing);
					}
					return true;
				}
				return false;
			} else {
				/* Try to extend the reservation beyond the tunnel/bridge exit */
				TryLongReserveChooseTrainTrackFromReservationEnd(consist, true);
			}
		}
	}

	FindSpaceBetweenTrainsChecker checker;
	checker.distance = distance;
	checker.direction = DirToDiagDirAlongAxis(moving_front->GetMovingDirection(), DiagDirToAxis(GetTunnelBridgeDirection(moving_front->tile)));
	switch (checker.direction) {
		default: NOT_REACHED();
		case DiagDirection::NE: checker.pos = (TileX(tile) * TILE_SIZE) + TILE_UNIT_MASK; break;
		case DiagDirection::SE: checker.pos = (TileY(tile) * TILE_SIZE); break;
		case DiagDirection::SW: checker.pos = (TileX(tile) * TILE_SIZE); break;
		case DiagDirection::NW: checker.pos = (TileY(tile) * TILE_SIZE) + TILE_UNIT_MASK; break;
	}

	if (HasVehicleOnTile<VehicleType::Train>(moving_front->tile, checker)) {
		/* Revert train if not going with tunnel direction. */
		if (checker.direction != GetTunnelBridgeDirection(moving_front->tile)) {
			consist->flags.Set(VehicleRailFlag::Reversing);
		}
		return true;
	}
	/* Cover blind spot at end of tunnel bridge. */
	if (check_endtile){
		if (HasVehicleOnTile<VehicleType::Train>(GetOtherTunnelBridgeEnd(moving_front->tile), checker)) {
			/* Revert train if not going with tunnel direction. */
			if (checker.direction != GetTunnelBridgeDirection(moving_front->tile)) {
				consist->flags.Set(VehicleRailFlag::Reversing);
			}
			return true;
		}
	}

	return false;
}

static bool CheckTrainStayInWormHolePathReserve(Train *consist, Train *moving_front, TileIndex tile, bool approaching)
{
	bool mark_dirty = false;
	auto guard = scope_guard([&]() {
		if (mark_dirty) MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	});

	Trackdir td = GetTunnelBridgeExitTrackdir(tile);
	CFollowTrackRail ft(GetTileOwner(tile), consist->GetIndirectCompatibleRailTypes());

	const bool has_surface_exit = ft.Follow(tile, td);
	if (approaching && has_surface_exit) return false;
	if (has_surface_exit) {
		TrackdirBits reserved = ft.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(ft.new_tile));
		if (reserved == TRACKDIR_BIT_NONE) {
			/* next tile is not reserved, so reserve the exit tile */
			if (IsBridge(tile)) {
				TryReserveRailBridgeHead(tile, FindFirstTrack(GetAcrossTunnelBridgeTrackBits(tile)));
			} else {
				SetTunnelReservation(tile, true);
			}
			mark_dirty = true;
		}
	}

	/* An adjacent layered portal has no surface track bits for Follow(). Book
	 * its first signal block and the exit ramp together for the leading train. */
	const TileIndex mouth = GetUndergroundApproach(tile, td);
	std::optional<TraceRestrictSlotReservation> buried_slots;
	if (mouth != INVALID_TILE) buried_slots.emplace(consist->index);
	bool acquired_ramp = false;
	size_t acquired_pieces = 0;
	bool completed = false;
	auto rollback = scope_guard([&] {
		if (completed) {
			if (acquired_pieces != 0) AnnounceBuriedPortalReservation(consist, GetExtraplanarReservations().Claims().at(consist->index).route.front());
			if (buried_slots) buried_slots->Commit(consist);
			return;
		}
		if (acquired_pieces != 0) GetExtraplanarReservations().ReleaseThrough(consist->index, acquired_pieces);
		if (acquired_ramp) UnreserveRailTrack(tile, TrackdirToTrack(td));
	});
	if (approaching && mouth == INVALID_TILE) return false;
	if (mouth != INVALID_TILE) {
		const TileIndex entrance = GetOtherTunnelBridgeEnd(tile);
		const Train *leader = GetTrainClosestToTunnelBridgeEnd(tile, entrance);
		if (!CanUseUndergroundEntrance(consist, mouth)) return false;
		if (!approaching) {
			if (leader != consist) return false;
		} else if (leader != nullptr) {
			if (leader != consist || !OnlyOwnTrainOnBridgeEntrance(consist, moving_front, entrance, tile)) return false;
		}
		const auto claim = GetExtraplanarReservations().Claims().find(consist->index);
		if (claim != GetExtraplanarReservations().Claims().end()) {
			if (claim->second.first != 0 || claim->second.route.front().tile != mouth || claim->second.route.front().direction != td) return false;
		} else {
			if (HasAcrossTunnelBridgeReservation(tile)) return false;
			auto route = GetBuriedRouteFromBoundary(consist, tile, td, mouth);
			if (route.empty()) return false;
			if (!GetExtraplanarReservations().TryReserve(consist->index, route)) return false;
			acquired_pieces = route.size();
		}
		if (!HasAcrossTunnelBridgeReservation(tile)) {
			if (!TryReserveRailTrack(tile, TrackdirToTrack(td))) return false;
			acquired_ramp = true;
			mark_dirty = true;
		}
	}

	auto try_exit_reservation = [&]() -> bool {
		if (IsTunnelBridgeRestrictedSignal(tile)) {
			const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(tile, TrackdirToTrack(td));
			if (prog != nullptr && prog->actions_used_flags & (TRPAUF_WAIT_AT_PBS | TRPAUF_SLOT_ACQUIRE)) {
				TraceRestrictProgramResult out;
				TraceRestrictProgramInput input(tile, td, nullptr, nullptr);
				input.permitted_slot_operations = buried_slots ? TRPISP_ACQUIRE_TEMP_STATE : TRPISP_ACQUIRE;
				prog->Execute(consist, input, out);
				if (out.flags & TRPRF_WAIT_AT_PBS) {
					return false;
				}
			}
		}

		if (_extra_aspects > 0) {
			SetTunnelBridgeExitSignalAspect(tile, 0);
			UpdateAspectDeferredWithVehicleTunnelBridgeExit(consist, tile, GetTunnelBridgeExitTrackdir(tile));
		}

		bool ok = mouth != INVALID_TILE || TryPathReserve(consist);
		FlushDeferredDetermineCombineNormalShuntMode(consist);
		return ok;
	};

	if (approaching) {
		/* Commit only the physical ramp and the buried reservation. Rebuild
		 * lookahead from the actual nose, without simulating a bridge exit. */
		const SignalState original = GetTunnelBridgeExitSignalState(tile);
		SetTunnelBridgeExitSignalState(tile, SignalState::Green);
		completed = try_exit_reservation();
		if (!completed) SetTunnelBridgeExitSignalState(tile, original);
		return completed;
	}

	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
		if (unlikely(consist->lookahead == nullptr)) {
			FillTrainReservationLookAhead(consist);
		}
		if (likely(consist->lookahead != nullptr)) {
			if (!HasAcrossTunnelBridgeReservation(tile)) return false;

			TrainReservationLookAhead &lookahead = *(consist->lookahead);
			if (lookahead.reservation_end_tile == moving_front->tile && lookahead.reservation_end_position - lookahead.current_position <= (int)TILE_SIZE && !lookahead.flags.Test(TrainReservationLookAheadFlag::TunnelBridgeExitFree)) return false;
			SignalState exit_state = GetTunnelBridgeExitSignalState(tile);
			SetTunnelBridgeExitSignalState(tile, SignalState::Green);

			/* Get tile margin before changing vehicle direction */
			const int tile_margin = GetTileMarginInFrontOfTrain(moving_front);

			TileIndex veh_orig_tile = moving_front->tile;
			TrackBits veh_orig_track = moving_front->track;
			Direction veh_orig_direction = moving_front->direction;
			moving_front->tile = tile;
			moving_front->track = TRACK_BIT_WORMHOLE;
			moving_front->SetMovingDirection(TrackdirToDirection(td));

			if (consist->Next() == nullptr) {
				/* If this is a single-vehicle train, temporarily update the tile hash so that it can be found when scanning tiles.
				 * This is so that the whole train does not become invisible.
				 * Otherwise if the outgoing reservation reaches the entrance tile at the opposite end of this tunnel/bridge,
				 * the reservation would form a loop, resulting in various ill-effects and invariant violations. */
				consist->UpdatePosition();
			}

			bool ok;
			/* The remaining distance inside the structure can include its exit
			 * ramp. It does not authorise passing the exit signal onto an
			 * unreserved surface block. */
			const bool booked_outside = mouth == INVALID_TILE && has_surface_exit &&
					lookahead.reservation_end_tile != veh_orig_tile && lookahead.reservation_end_tile != tile &&
					(ft.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(ft.new_tile))) != TRACKDIR_BIT_NONE;
			if (booked_outside && lookahead.reservation_end_position >= lookahead.current_position && lookahead.reservation_end_position > lookahead.current_position + tile_margin) {
				/* Reservation was made previously and was valid then.
				 * To avoid unexpected braking due to stopping short of the lookahead end,
				 * just carry on even if the end is not a safe waiting point now. */
				ok = true;
			} else {
				ok = try_exit_reservation();
			}
			if (ok) {
				mark_dirty = true;
				if (lookahead.reservation_end_tile == veh_orig_tile && lookahead.reservation_end_position - lookahead.current_position <= (int)TILE_SIZE) {
					/* Less than a tile of lookahead, advance tile */
					lookahead.reservation_end_tile = tile;
					lookahead.reservation_end_trackdir = td;
					lookahead.flags.Reset(TrainReservationLookAheadFlag::TunnelBridgeExitFree);
					lookahead.flags.Reset(TrainReservationLookAheadFlag::Chunnel);
					lookahead.reservation_end_position += (DistanceManhattan(veh_orig_tile, tile) - 1 - lookahead.tunnel_bridge_reserved_tiles) * (int)TILE_SIZE;
					lookahead.reservation_end_position += IsDiagonalTrackdir(td) ? 16 : 8;
					lookahead.tunnel_bridge_reserved_tiles = 0;
					FillTrainReservationLookAhead(consist);
				}
				/* Try to extend the reservation */
				TryLongReserveChooseTrainTrackFromReservationEnd(consist);
			} else {
				SetTunnelBridgeExitSignalState(tile, exit_state);
			}
			moving_front->tile = veh_orig_tile;
			moving_front->track = veh_orig_track;
			moving_front->direction = veh_orig_direction;
			if (consist->Next() == nullptr) {
				/* See equivalent UpdatePosition call above */
				consist->UpdatePosition();
			}
			completed = ok;
			return ok;
		}
	}


	TileIndex veh_orig_tile = moving_front->tile;
	TrackBits veh_orig_track = moving_front->track;
	Direction veh_orig_direction = moving_front->direction;
	moving_front->tile = tile;
	moving_front->track = TRACK_BIT_WORMHOLE;
	moving_front->SetMovingDirection(TrackdirToDirection(td));
	bool ok = try_exit_reservation();
	moving_front->tile = veh_orig_tile;
	moving_front->track = veh_orig_track;
	moving_front->direction = veh_orig_direction;
	if (ok && IsTunnelBridgeEffectivelyPBS(tile)) {
		SetTunnelBridgeExitSignalState(tile, SignalState::Green);
		if (_extra_aspects > 0) {
			SetTunnelBridgeExitSignalAspect(tile, 0);
			UpdateAspectDeferred(tile, GetTunnelBridgeExitTrackdir(tile));
		}
		mark_dirty = true;
	}
	completed = ok;
	return ok;
}

/** Simulate signals in tunnel - bridge. */
static bool CheckTrainStayInWormHole(Train *moving_front, TileIndex tile)
{
	Train *consist = moving_front->Primary();
	if (consist->force_proceed != 0) return false;

	/* When not exit reverse train. */
	if (!IsTunnelBridgeSignalSimulationExit(tile)) {
		consist->flags.Set(VehicleRailFlag::Reversing);
		return true;
	}
	SigSegState seg_state = (_settings_game.pf.reserve_paths || IsTunnelBridgeEffectivelyPBS(tile)) ? SigSegState::Path : UpdateSignalsOnSegment(tile, DiagDirection::Invalid, moving_front->owner);
	if (seg_state != SigSegState::Path) {
		CFollowTrackRail ft(GetTileOwner(tile), consist->GetIndirectCompatibleRailTypes());
		if (ft.Follow(tile, GetTunnelBridgeExitTrackdir(tile))) {
			if (ft.new_td_bits != TRACKDIR_BIT_NONE && KillFirstBit(ft.new_td_bits) == TRACKDIR_BIT_NONE) {
				Trackdir td = FindFirstTrackdir(ft.new_td_bits);
				if (HasPbsSignalOnTrackdir(ft.new_tile, td)) {
					/* immediately after the exit, there is a PBS signal, switch to PBS mode */
					seg_state = SigSegState::Path;
				}
			}
		}
	}
	if (seg_state == SigSegState::Path) {
		if (!CheckTrainStayInWormHolePathReserve(consist, moving_front, tile)) {
			consist->vehstatus.Set(VehState::TrainSlowing);
			return true;
		}
	} else {
		if (GetTunnelBridgeExitSignalState(tile) == SignalState::Red) {
			consist->vehstatus.Set(VehState::TrainSlowing);
			return true;
		}
	}

	return false;
}

static void HandleSignalBehindTrain(Train *v, int signal_number)
{
	if (!IsTunnelBridgeSignalSimulationEntrance(v->tile)) return;

	const uint simulated_wormhole_signals = GetTunnelBridgeSignalSimulationSpacing(v->tile);

	TileIndex tile;
	switch (v->GetMovingDirection()) {
		default: NOT_REACHED();
		case Direction::NE: tile = TileVirtXY(v->x_pos + (TILE_SIZE * simulated_wormhole_signals), v->y_pos); break;
		case Direction::SE: tile = TileVirtXY(v->x_pos, v->y_pos - (TILE_SIZE * simulated_wormhole_signals) ); break;
		case Direction::SW: tile = TileVirtXY(v->x_pos - (TILE_SIZE * simulated_wormhole_signals), v->y_pos); break;
		case Direction::NW: tile = TileVirtXY(v->x_pos, v->y_pos + (TILE_SIZE * simulated_wormhole_signals)); break;
	}

	if (IsBridge(v->tile) && GetBridgePlatformByRamp(v->tile) != nullptr) {
		const int spacing = simulated_wormhole_signals;
		const int passed = (signal_number + 2) * spacing;
		if (!IsTunnelBridgeMiddleSignalPosition(v->tile, passed)) return;

		/* Release the start of the block the tail just cleared, not a skipped slot. */
		int previous = passed - spacing;
		while (previous > 0 && !IsTunnelBridgeMiddleSignalPosition(v->tile, previous)) previous -= spacing;
		signal_number = previous / spacing - 1;
		tile = v->tile + TileOffsByDiagDir(GetTunnelBridgeDirection(v->tile)) * previous;
	}

	if (tile == v->tile) {
		/* Flip signal on ramp. */
		SetTunnelBridgeEntranceSignalGreen(tile);
	} else if (IsBridge(v->tile) && signal_number >= 0) {
		SetBridgeEntranceSimulatedSignalState(v->tile, signal_number, SignalState::Green);
		MarkSingleBridgeSignalDirty(tile, v->tile);
		if (_extra_aspects > 0) UpdateAspectFromBridgeMiddleSignalChange(v->tile, TileOffsByDiagDir(GetTunnelBridgeDirection(v->tile)) * simulated_wormhole_signals, signal_number);
	} else if (IsTunnel(v->tile) && signal_number >= 0 && _extra_aspects > 0) {
		UpdateEntranceAspectFromMiddleSignalChange(v->tile, signal_number);
	}
}

inline void DecreaseReverseDistance(Train *v)
{
	if (v->reverse_distance > 1) {
		v->reverse_distance--;
	}
}

int ReversingDistanceTargetSpeed(const Train *v)
{
	if (v->UsingRealisticBraking()) {
		TrainDecelerationStats stats(v, v->lookahead != nullptr ? v->lookahead->cached_zpos : v->CalculateOverallZPos());
		return GetRealisticBrakingSpeedForDistance(stats, v->reverse_distance - 1, 0, 0);
	}
	int target_speed;
	if (_settings_game.vehicle.train_acceleration_model == AccelerationModel::Realistic) {
		target_speed = ((v->reverse_distance - 1) * 5) / 2;
	} else {
		target_speed = (v->reverse_distance - 1) * 10 - 5;
	}
	return std::max(0, target_speed);
}

void DecrementPendingSpeedRestrictions(Train *v)
{
	bool remaining = false;
	for (auto it = _pending_speed_restriction_change_map.lower_bound(v->index); it != _pending_speed_restriction_change_map.end() && it->first == v->index;) {
		if (--it->second.distance == 0) {
			v->speed_restriction = it->second.new_speed;
			it = _pending_speed_restriction_change_map.erase(it);
		} else {
			++it;
			remaining = true;
		}
	}
	if (!remaining) v->flags.Reset(VehicleRailFlag::PendingSpeedRestriction);
}

static void HandleTraceRestrictSpeedRestrictionAction(const TraceRestrictProgramResult &out, Train *consist, Trackdir signal_td)
{
	if (out.flags & TRPRF_SPEED_RESTRICTION_SET) {
		consist->flags.Set(VehicleRailFlag::PendingSpeedRestriction);
		for (auto it = _pending_speed_restriction_change_map.lower_bound(consist->index); it != _pending_speed_restriction_change_map.end() && it->first == consist->index; ++it) {
			if ((uint16_t) (out.speed_restriction + 0xFFFF) < (uint16_t) (it->second.new_speed + 0xFFFF)) it->second.new_speed = out.speed_restriction;
		}
		uint16_t flags = 0;
		if (IsDiagonalTrack(TrackdirToTrack(signal_td))) SetBit(flags, PSRCF_DIAGONAL);
		_pending_speed_restriction_change_map.insert({ consist->index, { (uint16_t) (consist->gcache.cached_total_length + (HasBit(flags, PSRCF_DIAGONAL) ? 8 : 4)), out.speed_restriction, consist->speed_restriction, flags } });
		if ((uint16_t) (out.speed_restriction + 0xFFFF) < (uint16_t) (consist->speed_restriction + 0xFFFF)) consist->speed_restriction = out.speed_restriction;
	}
	if (out.flags & TRPRF_SPEED_ADAPT_EXEMPT && !consist->flags.Test(VehicleRailFlag::SpeedAdaptationExempt)) {
		consist->flags.Set(VehicleRailFlag::SpeedAdaptationExempt);
		SetWindowDirty(WindowClass::VehicleDetails, consist->index);
	}
	if (out.flags & TRPRF_RM_SPEED_ADAPT_EXEMPT && consist->flags.Test(VehicleRailFlag::SpeedAdaptationExempt)) {
		consist->flags.Reset(VehicleRailFlag::SpeedAdaptationExempt);
		SetWindowDirty(WindowClass::VehicleDetails, consist->index);
	}
}

static const TraceRestrictProgram *BuriedProgramFacing(const UndergroundRouteStep &step)
{
	return ExtraplanarProgramFacing(step);
}

static bool IsBuriedReservationDetector(const TraceRestrictProgram *program, const UndergroundRouteStep &entry)
{
	return IsExtraplanarReservationDetector(program, entry);
}

/** Execute front-passage actions once, after the train has permission to cross this signal. */
static void PassBuriedSignalAtFront(Train *consist, const UndergroundRouteStep &step)
{
	const auto *program = BuriedProgramFacing(step);
	if (program == nullptr) return;
	const auto level = std::min(step.entry_level, step.exit_level);
	const auto *rail = GetExtraplanarRailPieceExact(level, step.tile);
	assert(rail != nullptr);
	const auto legacy = GetBuriedLegacySignal(step);
	TraceRestrictProgramInput input(step.tile, step.direction,
			legacy != BuriedLegacySignal::None ? nullptr : &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
	input.buried_signal_owner = static_cast<Owner>(rail->owner);
	input.buried_signal_level = level;
	input.permitted_slot_operations = TRPISP_RELEASE_FRONT | TRPISP_CHANGE_COUNTER;
	TraceRestrictProgramResult result;
	program->Execute(consist, input, result);
	HandleTraceRestrictSpeedRestrictionAction(result, consist, step.direction);
}

static bool IsEntireConsistShelteredAt(const Train &train, TileIndex tile, int16_t level)
{
	for (const Train *part = train.First(); part != nullptr; part = part->Next()) {
		const auto *depot = GetShelteredBuriedRailDepot(*part);
		if (depot == nullptr || depot->xy != tile || depot->buried_level != level) return false;
	}
	return true;
}

static bool IsScheduledBuriedDepotStop(const Train &train, TileIndex tile, int16_t level)
{
	if (train.Primary() != &train || train.vehstatus.Test(VehState::Crashed) || train.IsInExternalTrip()) return false;
	if (train.current_order.IsType(OT_GOTO_DEPOT)) {
		const auto *depot = GetOrderedBuriedRailDepot(train.current_order);
		return depot != nullptr && IsInfraUsageAllowed(VehicleType::Train, train.owner, GetDepotOwner(*depot)) &&
				depot->xy == tile && depot->buried_level == level;
	}
	if ((train.current_order.IsType(OT_NOTHING) && train.GetNumOrders() == 0) ||
			(train.current_order.IsBaseStationOrder() && train.vehicle_flags.Test(VehicleFlag::PathfinderLost) &&
			!_settings_game.vehicle.train_no_depot_temporary_stop)) {
		const auto it = GetExtraplanarReservations().Claims().find(train.index);
		if (it == GetExtraplanarReservations().Claims().end()) return false;
		const auto &path = it->second.route;
		if (path.size() < 2 || path.back().tile != tile || path.back().entry_level != level) return false;
		const auto *depot = FindBuriedRailDepot(tile, level);
		const auto *rail = GetExtraplanarRailPieceExact(level, tile);
		return depot != nullptr && rail != nullptr && IsInfraUsageAllowed(VehicleType::Train, train.owner, GetDepotOwner(*depot)) &&
				rail->depot_facing == ReverseDiagDir(TrackdirToExitdir(path.back().direction));
	}
	return false;
}

/** A train longer than the gap from the portal can enter while its
 * rear is still on native rail. Require one exclusive, continuous path
 * from that entrance to the scheduled workshop and no onward exit. */
static bool IsPortalDepotApproach(const auto &c, TileIndex tile, int16_t level)
{
	if (c.first != 0 || c.end != c.route.size() || c.end < 2 || !c.shared.empty() ||
			c.joined_exit != INVALID_TILE || !c.earlier_exits.empty()) return false;
	const auto &entry = c.route.front();
	const auto &last = c.route.back();
	return IsBuriedPortal(entry) && !IsBuriedPortalExit(entry) && last.tile == tile &&
			last.entry_level == level && last.exit_level == level;
}

static bool HasBuriedDepotApproach(const Train &train, TileIndex tile, int16_t level, bool allow_joined_exit = false)
{
	const auto *rail_ptr = GetExtraplanarRailPieceExact(level, tile);
	if (rail_ptr == nullptr) return false;
	const auto &rail = *rail_ptr;
	if (!rail.IsDepot() || !IsInfraUsageAllowed(VehicleType::Train, train.owner, Owner{rail.owner}) || rail.portal_mouth ||
			rail.uphill != DiagDirection::Invalid || rail.depot_facing >= DiagDirection::End) return false;
	const auto facing = rail.depot_facing;
	if (rail.bits != TrackToTrackBits(DiagDirToDiagTrack(facing))) return false;
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto it = claims.find(train.index);
	if (it == claims.end()) return false;
	const auto &claim = it->second;
	const bool entering = IsPortalDepotApproach(claim, tile, level);
	if (claim.first >= claim.end || claim.end != claim.route.size() || (!allow_joined_exit && claim.joined_exit != INVALID_TILE) ||
			!claim.earlier_exits.empty() || (!claim.announced_entries.empty() &&
			(!entering || claim.announced_entries.size() != 1 || claim.announced_entries.front() != claim.route.front().tile))) return false;
	/* A saved approach can already own the line through the workshop to
	 * the next station. Only accept one unambiguous visit in a continuous,
	 * exclusively held underground section. Release the unused continuation
	 * only when the entire consist is inside. */
	if (!claim.shared.empty()) return false;
	bool found = false;
	for (size_t i = claim.first; i < claim.end; ++i) {
		const auto &step = claim.route[i];
		if (i != claim.first && !step.Continues(claim.route[i - 1])) return false;
		/* A temporary service order can supersede a through reservation.
		 * Only accept its single matching outlet beyond the workshop. */
		if (entering && i == 0) continue;
		if (IsBuriedPortal(step)) return found && i + 1 == claim.end && IsBuriedPortalExit(step) &&
				(claim.joined_exit == INVALID_TILE || claim.joined_exit == step.tile);
		if (step.tile != tile || step.entry_level != level || step.exit_level != level) continue;
		if (found || TrackdirToTrack(step.direction) != DiagDirToDiagTrack(facing)) return false;
		found = true;
	}
	return found && claim.joined_exit == INVALID_TILE;
}

/** Each vehicle enters at its own centre. Keep the tail on the original
 * reserved rail until it too reaches the workshop. */
static void EnterBuriedWorkshop(Train &part, TileIndex tile)
{
	part.tile = tile;
	part.track = TRACK_BIT_DEPOT;
	part.flags.Reset(VehicleRailFlag::OnBuriedTrack);
	part.flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
	part.Primary()->flags.Set(VehicleRailFlag::ConsistSpeedReduction);
	part.UpdatePosition();
	part.UpdateIsDrawn();
	part.UpdateViewport(true, true);
	InvalidateVehicleDepotWindow(&part);
}

/** A saved reservation may still run through a workshop. Only the moving
 * front tests the door, so a tail already committed to a crossing can clear. */
static bool CanCrossBuriedDepotDoor(const UndergroundRouteStep &step, bool entering)
{
	const auto *rail = GetExtraplanarRailPieceExact(step.entry_level, step.tile);
	if (rail == nullptr || !rail->IsDepot()) return true;
	const auto travel = TrackdirToExitdir(step.direction);
	return rail->depot_facing == (entering ? ReverseDiagDir(travel) : travel);
}

static void TryEnterBuriedWorkshop(Train &train, Train &part, const Train *prev)
{
	const auto tile = TileVirtXY(part.x_pos, part.y_pos);
	if (prev != nullptr) {
		/* The tail finishes a committed entry even if the player changed
		 * the next order while the leading vehicles were already inside. */
		if (prev->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) && prev->tile == tile && prev->z_pos == part.z_pos) {
			EnterBuriedWorkshop(part, tile);
		}
		return;
	}
	const int16_t level = part.z_pos / int(TILE_HEIGHT);
	const auto *depot_rail = GetExtraplanarRailPieceExact(level, tile);
	if (depot_rail == nullptr || !IsScheduledBuriedDepotStop(train, tile, level) ||
			!HasBuriedDepotApproach(train, tile, level, train.current_order.IsType(OT_GOTO_DEPOT)) ||
			depot_rail->depot_facing != ReverseDiagDir(TrackdirToExitdir(part.GetVehicleTrackdir()))) return;
	/* Keep the native approach until the moving rear crosses the mouth.
	 * A second tunnel or another hidden footprint is not a surface tail. */
	const auto &claim = GetExtraplanarReservations().Claims().at(train.index);
	const bool entering = IsPortalDepotApproach(claim, tile, level);
	bool on_surface = false;
	for (const Train *u = &part; u != nullptr; u = u->GetMovingNext()) {
		if (!on_surface && GetTrainBuriedPosition(u)) continue;
		/* On a short transfer the tail can still be leaving the first depot.
		 * It must be a contiguous suffix at the reserved departure point. */
		if (!entering && u != &part && claim.first == 0 && u->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
			const auto &start = claim.route.front();
			const auto *origin = GetShelteredBuriedRailDepot(*u);
			if (origin == nullptr || start.tile != origin->xy || start.entry_level != origin->buried_level ||
					(origin->xy == tile && origin->buried_level == level)) return;
			for (; u != nullptr; u = u->GetMovingNext()) {
				if (GetShelteredBuriedRailDepot(*u) != origin) return;
			}
			break;
		}
		if (!entering || u == &part || u->vehstatus.Test(VehState::Hidden) || !(u->track & TRACK_BIT_MASK)) return;
		on_surface = true;
	}
	/* Cancel just the native continuation while the nose still has its
	 * physical rail anchor. The occupied underground section stays held
	 * until the last car enters. A failed cancellation cannot authorise entry. */
	if (GetExtraplanarReservations().Claims().at(train.index).joined_exit != INVALID_TILE) {
		FreeTrainTrackReservation(&train);
		if (!HasBuriedDepotApproach(train, tile, level)) return;
	}
	EnterBuriedWorkshop(part, tile);
}

static void LeaveBuriedWorkshop(Train &part, const UndergroundRouteStep &step)
{
	InvalidateVehicleDepotWindow(&part);
	part.flags.Reset(VehicleRailFlag::ShelteredInBuriedDepot);
	part.flags.Set(VehicleRailFlag::OnBuriedTrack);
	part.track = TrackToTrackBits(TrackdirToTrack(step.direction));
	const auto dir = TrackdirToDirection(step.direction);
	part.direction = part.IsDrivingBackwards() ? ReverseDir(dir) : dir;
	part.UpdatePosition();
	part.UpdateIsDrawn();
	part.UpdateViewport(true, true);
}

/** A buried train owns no native surface track. Remove a stray surface
 * reservation left at its tile without disturbing a surface train's path. */
static void ClearStraySurfaceReservation(TileIndex tile)
{
	if (!IsPlainRailTile(tile)) return;
	const TrackBits reserved = GetReservedTrackbits(tile);
	for (Track track : SetTrackBitIterator(reserved)) {
		if (GetTrainForReservation(tile, track) == nullptr) UnreserveRailTrack(tile, track);
	}
}

bool CompleteBuriedRailDepotArrival(Train &train, TileIndex tile, int16_t level)
{
	if (FindBuriedRailDepot(tile, level) == nullptr || !IsScheduledBuriedDepotStop(train, tile, level) ||
			!IsEntireConsistShelteredAt(train, tile, level) || !HasBuriedDepotApproach(train, tile, level)) return false;
	const size_t release_end = GetExtraplanarReservations().Claims().at(train.index).end;
	if (!train.current_order.IsType(OT_GOTO_DEPOT) && !train.current_order.IsType(OT_NOTHING)) return false;
	GetExtraplanarReservations().ReleaseThrough(train.index, release_end);
	ClearStraySurfaceReservation(tile);
	/* Mirror surface depot entry so a following through-depot relocation keeps
	 * the driving orientation across the connected chain. */
	const bool reset_reverse = !_settings_game.vehicle.drive_through_train_depot ||
			(_settings_game.difficulty.train_flip_reverse_allowed != TrainFlipReversingAllowed::None && !train.Last()->CanLeadTrain());
	if (reset_reverse) {
		train.flags.Reset(VehicleRailFlag::Reversed);
		train.vehicle_flags.Reset(VehicleFlag::DrivingBackwards);
	} else {
		train.flags.Flip(VehicleRailFlag::Reversed);
		train.vehicle_flags.Flip(VehicleFlag::DrivingBackwards);
	}
	VehicleEnterDepot(&train);
	return true;
}

static void RecordSignalSpeed(const Train *train, TileIndex tile, uint16_t track, Trackdir direction);
static void ApplySignalSpeed(Train *train, TileIndex tile, uint16_t track, Trackdir direction);

/** The delayed entry update belongs to the first signal section of this structure. */
static bool IsTunnelBridgeEntranceSpeedCurrent(const Train *front, TileIndex entrance)
{
	return front->track == TRACK_BIT_WORMHOLE && front->tile == entrance &&
			front->tunnel_bridge_tile_ctr != Train::TBS_INVALID_DISTANCE && front->tunnel_bridge_signal_num == 0;
}

/** Keep buried signals distinct from surface tracks and simulated structure signals. */
static std::optional<uint16_t> BuriedSignalSpeedTrack(const UndergroundRouteStep &step)
{
	return ExtraplanarSignalSpeedTrack(step);
}

void ReleaseBuriedSignalAtTail(VehicleID id, const UndergroundRouteStep &step)
{
	if (_settings_game.vehicle.train_speed_adaptation) {
		if (const auto track = BuriedSignalSpeedTrack(step)) RecordSignalSpeed(Train::Get(id), step.tile, *track, step.direction);
	}
	const auto *prog = BuriedProgramFacing(step);
	if (prog == nullptr || !(prog->actions_used_flags & TRPAUF_SLOT_RELEASE_BACK)) return;
	const auto legacy = GetBuriedLegacySignal(step);
	const auto level = std::min(step.entry_level, step.exit_level);
	const auto *rail = GetExtraplanarRailPieceExact(level, step.tile);
	assert(rail != nullptr);
	TraceRestrictProgramInput input(step.tile, step.direction,
			legacy != BuriedLegacySignal::None ? nullptr : &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
	input.buried_signal_owner = static_cast<Owner>(rail->owner);
	input.buried_signal_level = level;
	input.permitted_slot_operations = TRPISP_RELEASE_BACK;
	TraceRestrictProgramResult out;
	prog->Execute(Train::Get(id), input, out);
}

template <typename AllowSlotAcquireT, typename PostProcessResultT>
void TrainControllerTraceRestrictFrontEvaluation(TileIndex tile, Trackdir dir, Train *consist, TraceRestrictProgramActionsUsedFlags extra_action_used_flags, AllowSlotAcquireT allow_slot_acquire, PostProcessResultT post_process_result)
{
	const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(tile, TrackdirToTrack(dir));
	if (prog == nullptr) return;

	TraceRestrictProgramActionsUsedFlags actions_used_flags = extra_action_used_flags | TRPAUF_SLOT_RELEASE_FRONT | TRPAUF_SPEED_RESTRICTION | TRPAUF_SPEED_ADAPTATION | TRPAUF_CHANGE_COUNTER;

	const bool slot_acquire_allowed = allow_slot_acquire();
	if (slot_acquire_allowed) actions_used_flags |= TRPAUF_SLOT_ACQUIRE;

	if ((prog->actions_used_flags & actions_used_flags) == 0) return;

	TraceRestrictProgramResult out;
	TraceRestrictProgramInput input(tile, dir, nullptr, nullptr);
	input.permitted_slot_operations = TRPISP_RELEASE_FRONT | TRPISP_CHANGE_COUNTER;
	if (slot_acquire_allowed) input.permitted_slot_operations |= TRPISP_ACQUIRE;

	prog->Execute(consist, input, out);

	HandleTraceRestrictSpeedRestrictionAction(out, consist, dir);
	post_process_result(out);
}

static bool HasCommittedBuriedEntrance(const Train *consist, TileIndex mouth, Trackdir td)
{
	const auto it = GetExtraplanarReservations().Claims().find(consist->index);
	if (it == GetExtraplanarReservations().Claims().end()) return false;
	const auto &claim = it->second;
	return std::any_of(claim.route.begin() + claim.first, claim.route.begin() + claim.end, [&](const auto &step) {
		return step.tile == mouth && IsBuriedPortal(step) && !IsBuriedPortalExit(step) &&
				TrackdirToExitdir(step.direction) == TrackdirToExitdir(td);
	});
}

/** Test the exact portal movement. A surface reservation alone cannot admit the train. */
static bool CanAdvanceIntoBuriedEntrance(Train *consist, TileIndex approach, TileIndex mouth, Trackdir td, bool retry)
{
	if (HasCommittedBuriedEntrance(consist, mouth, td)) return true;
	if (!retry) return false;
	TryPathReserve(consist);
	if (HasCommittedBuriedEntrance(consist, mouth, td)) return true;
	if (!IsRailStationTile(approach) && !IsRailTunnelBridgeTile(approach)) return false;
	TryReserveBuriedEntry(consist, approach, td, false);
	return HasCommittedBuriedEntrance(consist, mouth, td);
}

/** A runout can expire even while a train is stopped at its reservation end. */
static bool IsReverseRunoutReady(const Train *train)
{
	if (train->reverse_distance != 1 || (train->cur_speed > 15 && train->UsingRealisticBraking())) return false;
	if (GetExtraplanarReservations().Claims().contains(train->index)) {
		const bool buried = IsTrainOnBuriedRail(train->GetMovingFront());
		for (const Train *part = train->First(); part != nullptr; part = part->Next()) {
			/* Keep moving until the whole body is on one side of the portal. */
			if (IsTrainOnBuriedRail(part) != buried) return false;
		}
	}
	return true;
}

/** Finish the runout of an older saved stop-only waypoint without reversing. */
static bool FinishLegacyWaypointStop(Train *train)
{
	const Order *waypoint = train->GetOrder(train->cur_real_order_index);
	if (!train->current_order.IsType(OT_WAITING) || waypoint == nullptr || !waypoint->IsType(OT_GOTO_WAYPOINT) ||
			!waypoint->GetWaypointFlags().Test(OrderWaypointFlag::Stop) || waypoint->GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) return false;
	train->cur_speed = 0;
	train->subspeed = 0;
	train->reverse_distance = 0;
	return true;
}

/** Apply one surface movement, including the per-part counters, slope and viewport. */
static inline int UpdateTrainPartPosition(Train *v, const GetNewVehiclePosResult &gp, bool update_tile_hash)
{
	v->UpdateDeltaXY();
	v->x_pos = gp.x;
	v->y_pos = gp.y;
	if (update_tile_hash) v->UpdatePosition();
	DecreaseReverseDistance(v);
	if (v->lookahead != nullptr) AdvanceLookAheadPosition(v);
	if (v->flags.Test(VehicleRailFlag::PendingSpeedRestriction)) DecrementPendingSpeedRestrictions(v);

	return v->UpdateInclination(gp.new_tile != gp.old_tile, false, v->track == TRACK_BIT_WORMHOLE);
}

/**
 * Move a vehicle chain one movement stop forwards.
 * @param v First vehicle to move.
 * @param nomove Stop moving this and all following vehicles.
 * @param reverse Set to false to not execute the vehicle reversing. This does not change any other logic.
 * @return True if the vehicle could be moved forward, false otherwise.
 */
bool TrainController(Train *v, Vehicle *nomove, bool reverse)
{
	Train *first = v->First();
	Train *consist = first->Primary();
	Train *prev = nullptr;
	SCOPE_INFO_FMT([&], "TrainController: {}, {}, {}", VehicleInfoDumper(v), VehicleInfoDumper(prev), VehicleInfoDumper(nomove));
	bool direction_changed = false; // has direction of any part changed?
	StationID buried_arrival = StationID::Invalid();
	StationID buried_waypoint = StationID::Invalid();
	Trackdir buried_waypoint_direction = INVALID_TRACKDIR;
	bool update_signal_tunbridge_exit = false;
	Direction old_direction = Direction::Invalid;
	TrackBits old_trackbits = TrackBits{0xFF};
	GroundVehicleFlags old_gv_flags{};

	auto notify_direction_changed = [&](Direction old_direction, Direction new_direction) {
		if (prev == nullptr && _settings_game.vehicle.train_acceleration_model == AccelerationModel::Original) {
			const AccelerationSlowdownParams *asp = &_accel_slowdown[static_cast<uint>(consist->GetAccelerationType())];
			DirDiff diff = DirDifference(old_direction, new_direction);
			consist->cur_speed -= (diff == DirDiff::Right45 || diff == DirDiff::Left45 ? asp->small_turn : asp->large_turn) * consist->cur_speed >> 8;
		}
		direction_changed = true;
	};

	/* Spacing adjustments during a cab swap move a subchain. Only the
	 * moving front may consume the consist's outstanding reversal. */
	if (reverse && v == consist->GetMovingFront() && IsReverseRunoutReady(consist)) {
		if (FinishLegacyWaypointStop(consist)) return false;
		goto reverse_train_direction;
	}

	/* For every vehicle after and including the given vehicle */
	for (prev = v->GetMovingPrev(); v != nomove; prev = v, v = v->GetMovingNext()) {
		/* Release the next car only after its predecessor has made room.
		 * The new car starts moving on the next pixel, like a surface depot. */
		if (v->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
			if (prev == nullptr || !IsTrainOnBuriedRail(prev)) break;
			const auto claim = GetExtraplanarReservations().Claims().find(consist->index);
			if (claim == GetExtraplanarReservations().Claims().end() || claim->second.first != 0 || claim->second.end < 2) break;
			const auto &start = claim->second.route.front();
			const auto *depot = GetShelteredBuriedRailDepot(*v);
			if (depot == nullptr || start.tile != depot->xy || start.entry_level != depot->buried_level ||
					std::max(std::abs(prev->x_pos - v->x_pos), std::abs(prev->y_pos - v->y_pos)) < prev->CalcNextVehicleOffset()) break;
			LeaveBuriedWorkshop(*v, start);
			break;
		}

		/* The next part needs its position and bounds. Start fetching the flags
		 * for the part after it now, without waiting on the next part's tile.
		 * These are hints only. Follow the live link again after callbacks. */
		const Train *next_part = v->GetMovingNext();
		if (next_part != nullptr) {
			PrefetchTrainField(&next_part->x_pos);
			PrefetchTrainField(&next_part->bounds);
			PrefetchTrainField(&next_part->reverse_distance);
			const Train *after = v->IsDrivingBackwards() ? next_part->Previous() : next_part->Next();
			if (after != nullptr) {
				PrefetchTrainField(&after->vehicle_flags);
				PrefetchTrainField(&after->flags);
			}
		}

		/* The direction offsets are unit steps, so they also give the one-pixel
		 * movement of GetNewVehiclePos without a call for every part. */
		const TileIndexDiffC pixel_step = TileIndexDiffCByDir(v->GetMovingDirection());
		const int next_x = v->x_pos + pixel_step.x;
		const int next_y = v->y_pos + pixel_step.y;
		GetNewVehiclePosResult gp{next_x, next_y, v->tile, TileVirtXY(next_x, next_y)};

		/* A following vehicle staying on a surface tile cannot release a surface
		 * reservation. The tail can still clear a buried portal. On a platform
		 * VehicleEnterTile_Station checks the first part still on the platform,
		 * which can be a follower if its predecessor is beyond the end. */
		if (gp.old_tile == gp.new_tile && (next_part != nullptr || GetExtraplanarReservations().Claims().empty()) &&
				!(v->track & (TRACK_BIT_DEPOT | TRACK_BIT_WORMHOLE)) && !v->vehstatus.Test(VehState::Hidden) &&
				!v->flags.Test(VehicleRailFlag::OnBuriedTrack) &&
				v->hash_tile_current == v->tile && !v->IsVirtualOrCarried()) {
			const Train *ahead = v->GetMovingPrev();
			if (ahead != nullptr && (IsPlainRailTile(v->tile) || IsLevelCrossingTile(v->tile) ||
					(IsTileType(v->tile, TileType::Station) && !ahead->flags.Test(VehicleRailFlag::BeyondPlatformEnd)))) {
				UpdateTrainPartPosition(v, gp, false);
				continue;
			}
		}

		old_direction = v->direction;
		old_trackbits = v->track;
		old_gv_flags = v->gv_flags;
		DiagDirection enterdir = DiagDirection::Begin;
		bool update_signals_crossing = false; // will we update signals or crossing state?

		if (prev == nullptr && IsBlockedWhileClearingBuriedExit(v, gp)) {
			consist->cur_speed = 0;
			consist->subspeed = 0;
			return false;
		}
		bool rebuild_surface_lookahead = false;
		RailType underground_exit_railtype = INVALID_RAILTYPE;
		TileIndex buried_anchor = INVALID_TILE;
		bool buried_anchor_hidden = false;
		/* A surface signal can reject the movement after the mouth was selected. */
		auto restore_buried_position = scope_guard([&] {
			if (buried_anchor == INVALID_TILE) return;
			v->tile = buried_anchor;
			v->track = old_trackbits;
			if (buried_anchor_hidden) v->vehstatus.Set(VehState::Hidden);
			v->flags.Set(VehicleRailFlag::OnBuriedTrack);
			v->UpdateIsDrawn();
		});
		const bool inside_layered = IsTrainOnExtraplanarRail(v);
		if (inside_layered && !GetExtraplanarReservations().Claims().contains(consist->index)) {
			consist->cur_speed = consist->subspeed = 0;
			return false;
		}
		const bool crossing_portal = !inside_layered && gp.new_tile != gp.old_tile && HasExtraplanarPortal(gp.new_tile) &&
				FindExtraplanarPortalApproach(gp.old_tile, v->GetVehicleTrackdir()) == gp.new_tile;
		if (crossing_portal && v->IsMovingFront() && CanUseUndergroundEntrance(consist, gp.new_tile) &&
				!CanAdvanceIntoBuriedEntrance(consist, gp.old_tile, gp.new_tile, v->GetVehicleTrackdir(), true)) {
			DebugBuriedPortalWait(v, "entry-reservation", gp.new_tile, gp.old_tile, v->GetVehicleTrackdir());
			consist->cur_speed = 0;
			consist->subspeed = 0;
			return false;
		}
		/* Junction portals are independent objects; the committed path, shared
		 * by every vehicle in this consist, identifies the outgoing rail.
		 * Outside a portal only a buried vehicle or the trailing end needs the claim. */
		if ((inside_layered || crossing_portal || v->GetMovingNext() == nullptr) && !GetExtraplanarReservations().Claims().empty()) {
			const auto it = GetExtraplanarReservations().Claims().find(consist->index);
			if (it != GetExtraplanarReservations().Claims().end()) {
				const auto &path = it->second.route;
				const bool inside = IsTrainOnBuriedRail(v);
				const auto reserved_end = path.begin() + it->second.end;
				auto entry = reserved_end;
				if (crossing_portal) {
					entry = std::find_if(path.begin() + it->second.first, reserved_end, [&](const auto &step) {
						return step.tile == gp.new_tile && IsBuriedPortal(step) && TrackdirToExitdir(step.direction) == TrackdirToExitdir(v->GetVehicleTrackdir());
					});
				}
				const bool entering = entry != reserved_end;
				if (inside || entering) {
					size_t piece_index = entry - path.begin();
					RailType old_railtype = INVALID_RAILTYPE;
					if (entering) old_railtype = v->GetRunningRailType();
					if (entering && !inside) {
						/* Older saved claims can predate reservation-time detector actions.
						 * Evaluate blocking programs at the physical boundary as before. */
						const auto &announced = it->second.announced_entries;
						const auto *program = BuriedProgramFacing(*entry);
						const bool detector_done = std::ranges::find(announced, entry->tile) != announced.end() &&
								IsBuriedReservationDetector(program, *entry);
						if (v->IsMovingFront() && !detector_done && !ReserveBuriedSignalProgram(consist->index, *entry)) {
							DebugBuriedPortalWait(v, "entry-signal-program", gp.new_tile, gp.old_tile, v->GetVehicleTrackdir());
							consist->cur_speed = 0;
							consist->subspeed = 0;
							return false;
						}
						/* A preview that ends at the entrance contains no reserved
						 * surface rail on the far side. Let the native exit
						 * reservation build its next preview from the actual mouth. */
						if (v->IsMovingFront() && consist->lookahead && LookAheadJoinsBuriedEntry(*consist->lookahead, *entry)) {
							consist->lookahead.reset();
						}
						SetUndergroundInclination(v, 0);
						if (v->GetMovingNext() == nullptr) ClearPathReservation(v, gp.old_tile, v->GetVehicleTrackdir(), true);
						if (v->IsMovingFront()) PassBuriedSignalAtFront(consist, *entry);
						v->tile = entry->tile;
						v->track = TrackToTrackBits(TrackdirToTrack(entry->direction));
						/* Entering from a curve changes the track and its direction together.
						 * Otherwise the next wagon lookup sees an invalid trackdir and
						 * leaves the rest of the consist at the entrance. */
						const Direction motion = TrackdirToDirection(entry->direction);
						v->direction = v->IsDrivingBackwards() ? ReverseDir(motion) : motion;
						direction_changed |= old_direction != v->direction;
						if (ShouldExtraplanarHideVehicle(entry->tile, entry->entry_level)) v->vehstatus.Set(VehState::Hidden);
						v->flags.Set(VehicleRailFlag::OnBuriedTrack);
						v->UpdateIsDrawn();
						if (v->IsMovingFront()) {
							DebugBuriedTrain(consist, 1, "buried-rail: enter portal={} from={} at=({},{},{}) level={}..{} td={} front={}",
									entry->tile, gp.old_tile, gp.x, gp.y, v->z_pos, entry->entry_level, entry->exit_level, static_cast<int>(entry->direction), v->index);
						}
					} else {
						const TileIndex here = TileVirtXY(v->x_pos, v->y_pos);
						auto piece = FindTrainBuriedStep(v, path.begin() + it->second.first, reserved_end);
						if (piece == path.begin() + it->second.end) return false;
						const auto delta = TileIndexDiffCByDiagDir(TrackdirToExitdir(piece->direction));
						const int tx = int(TileX(here) * TILE_SIZE + TILE_SIZE / 2) + delta.x * (int(TILE_SIZE / 2) + (delta.x < 0));
						const int ty = int(TileY(here) * TILE_SIZE + TILE_SIZE / 2) + delta.y * (int(TILE_SIZE / 2) + (delta.y < 0));
						const int dx = (tx > v->x_pos) - (tx < v->x_pos), dy = (ty > v->y_pos) - (ty < v->y_pos);
						gp.x = v->x_pos + dx;
						gp.y = v->y_pos + dy;
						gp.new_tile = TileVirtXY(gp.x, gp.y);
						if (v->IsMovingFront() && std::next(piece) == reserved_end && reserved_end != path.end() && gp.new_tile != here) {
							if (!ExtendBuriedAutoYieldReservation(consist)) {
								if (consist->force_proceed == TFP_NONE && EndsBeforeBuriedSignal(it->second)) MarkTrainAsStuck(consist);
								consist->cur_speed = 0;
								consist->subspeed = 0;
								return false;
							}
							/* The extension can compact the prefix or append a further
							 * tunnel. Never follow an iterator from the old route. */
							const auto end = path.begin() + it->second.end;
							piece = FindTrainBuriedStep(v, path.begin() + it->second.first, end);
							if (piece == end) {
								consist->cur_speed = consist->subspeed = 0;
								return false;
							}
						}
						/* Keep the sprite aligned with the physical rail even on the
						 * one-pixel centring correction at a curve boundary. */
						const auto next = std::next(piece);
						const bool crossed = gp.new_tile != here && next != path.begin() + it->second.end &&
								next->tile == gp.new_tile && next->Continues(*piece);
						if (crossed && v->IsMovingFront() && (!CanCrossBuriedDepotDoor(*piece, false) || !CanCrossBuriedDepotDoor(*next, true))) {
							consist->cur_speed = consist->subspeed = 0;
							return false;
						}
						if (gp.new_tile != here && !crossed && !IsBuriedPortalExit(*piece)) {
							consist->cur_speed = consist->subspeed = 0;
							return false;
						}
						if (crossed) old_railtype = v->GetRunningRailType();
						const auto td = crossed ? next->direction : piece->direction;
						auto snap = gp;
						const auto motion = VehicleEnterTileCoordinates(snap, ReverseDiagDir(TrackdirToExitdir(ReverseTrackdir(td))), TrackdirToTrack(td));
						if (crossed) {
							gp = snap;
							if (v->IsMovingFront()) {
								if (_settings_game.vehicle.train_speed_adaptation) {
									if (const auto track = BuriedSignalSpeedTrack(*piece)) ApplySignalSpeed(consist, piece->tile, *track, piece->direction);
								}
								if (consist->current_order.IsType(OT_GOTO_STATION) && consist->last_station_visited == consist->current_order.GetDestination().ToStationID()) {
									if (!GetBuriedPlatformPosition(*next, consist->last_station_visited.base()).has_value()) consist->last_station_visited = StationID::Invalid();
								}
								PassBuriedSignalAtFront(consist, *next);
							}
						}
						v->direction = v->IsDrivingBackwards() ? ReverseDir(motion) : motion;
						direction_changed |= old_direction != v->direction;
						/* Pixel coordinates wrap at a tile boundary. Sample the slope of
						 * the piece containing the new pixel, including on a descent. */
						const auto &height_piece = crossed ? *next : *piece;
						piece_index = &height_piece - path.data();
						const int old_z = v->z_pos;
						SetUndergroundInclination(v, height_piece.exit_level - height_piece.entry_level);
						v->z_pos = std::min(height_piece.entry_level, height_piece.exit_level) * int(TILE_HEIGHT);
						if (height_piece.entry_level != height_piece.exit_level) {
							const auto up = height_piece.entry_level < height_piece.exit_level ? TrackdirToExitdir(height_piece.direction) : ReverseDiagDir(TrackdirToExitdir(height_piece.direction));
							v->z_pos += GetPartialPixelZ(gp.x & 15, gp.y & 15, InclinedSlope(up));
						}
						if (prev == nullptr) AffectSpeedByZChange(consist, v->z_pos - old_z);
						if (v->IsMovingFront() && crossed && consist->current_order.IsType(OT_GOTO_WAYPOINT)) {
							const auto *rail = FindExtraplanarRailPieceConst(height_piece.entry_level, gp.new_tile);
							/* Clear the waypoint tile with the rear before selecting the return turnout. */
							if (rail != nullptr && rail->facility != UINT16_MAX &&
									GetBuriedPlatformPosition(height_piece, rail->facility).has_value()) {
								buried_waypoint = StationID{rail->facility};
								buried_waypoint_direction = height_piece.direction;
							}
						}
						/* A portal exit followed by an adjacent entrance continues
						 * underground instead of emerging onto a surface track. */
						if (gp.new_tile != here && !crossed && IsBuriedPortalExit(*piece) &&
								IsChainedExtraplanarPortalExit(path, piece - path.begin())) {
							consist->cur_speed = consist->subspeed = 0;
							return false;
						}
						if (gp.new_tile != here && !crossed && IsBuriedPortalExit(*piece)) {
							if (v->IsMovingFront() && IsBuriedExitOccupied(consist, *piece, gp.new_tile)) {
								DebugBuriedPortalWait(v, "exit-occupied", here, gp.new_tile, piece->direction);
								consist->cur_speed = 0;
								consist->subspeed = 0;
								return false;
							}
							/* A braking preview or a cleared first tile does not establish
							 * ownership of the native continuation. */
							if (v->IsMovingFront() && !it->second.HasJoinedExit(here)) {
								CFollowTrackRail onward(consist);
								if (onward.FollowFromUndergroundExit(here, TrackdirToExitdir(piece->direction))) {
									const Trackdir next_td = FindFirstTrackdir(onward.new_td_bits);
									if ((consist->UsingRealisticBraking() || _settings_game.pf.reserve_paths || HasPbsSignalOnTrackdir(onward.new_tile, next_td)) &&
											!ReserveBuriedExitAhead(consist, &*piece, &*piece, true)) {
										DebugBuriedPortalWait(v, "exit-reservation", here, onward.new_tile, next_td);
										consist->cur_speed = 0;
										consist->subspeed = 0;
										return false;
									}
								}
							}
							underground_exit_railtype = v->GetRunningRailType();
							buried_anchor = v->tile;
							buried_anchor_hidden = v->vehstatus.Test(VehState::Hidden);
							gp.old_tile = v->tile = here;
							rebuild_surface_lookahead = v->IsMovingFront() && consist->UsingRealisticBraking() && consist->lookahead == nullptr;
							v->track = TrackToTrackBits(TrackdirToTrack(piece->direction));
							v->vehstatus.Reset(VehState::Hidden);
							v->flags.Reset(VehicleRailFlag::OnBuriedTrack);
							v->UpdateIsDrawn();
						} else {
							v->track = TrackToTrackBits(TrackdirToTrack(height_piece.direction));
							v->flags.Set(VehicleRailFlag::OnBuriedTrack);
						}
					}
					if (v->flags.Test(VehicleRailFlag::OnBuriedTrack)) {
						const bool crossed_piece = TileVirtXY(v->x_pos, v->y_pos) != gp.new_tile;
						v->x_pos = gp.x;
						v->y_pos = gp.y;
						v->UpdatePosition();
						v->UpdateViewport(true, true);
						if (old_railtype != INVALID_RAILTYPE && old_railtype != v->GetRunningRailType()) first->ConsistChanged(CCF_TRACK);
						DecreaseReverseDistance(v);
						if (v->flags.Test(VehicleRailFlag::PendingSpeedRestriction)) DecrementPendingSpeedRestrictions(v);
						if (v->lookahead != nullptr) {
							AdvanceLookAheadPosition(v);
						}
						if (v->IsMovingFront() && nomove == nullptr && (crossed_piece || !consist->lookahead)) {
							TryLongReserveAtBuriedSighting(consist, piece_index, crossed_piece);
						}
						if ((gp.x & TILE_UNIT_MASK) == TILE_SIZE / 2 && (gp.y & TILE_UNIT_MASK) == TILE_SIZE / 2 &&
								v->z_pos % int(TILE_HEIGHT) == 0 && nomove == nullptr) {
							TryEnterBuriedWorkshop(*consist, *v, prev);
						}
						if (v->IsMovingFront() && LayeredStationStopDistance(v) == 0) buried_arrival = consist->current_order.GetDestination().ToStationID();
						if (v->GetMovingNext() == nullptr) GetExtraplanarReservations().ObserveTail(consist->index, gp.x, gp.y, v->gcache.cached_veh_length);
						continue;
					}
				} else if (v->GetMovingNext() == nullptr && it->second.first < it->second.end && IsBuriedPortalExit(path[it->second.first])) {
					GetExtraplanarReservations().ObserveTail(consist->index, v->x_pos, v->y_pos, v->gcache.cached_veh_length);
				}
			}
		}
		const Tunnel *bent = nullptr;
		if (v->track == TRACK_BIT_WORMHOLE && IsTunnelTile(v->tile)) {
			const Tunnel *t = Tunnel::GetByTile(v->tile);
			if (!t->laid_route.empty()) {
				bent = t;
				auto it = t->route_positions.find(TileVirtXY(v->x_pos, v->y_pos));
				if (it != t->route_positions.end()) {
					const bool toward_other = DirToDiagDir(v->GetMovingDirection()) == GetTunnelBridgeDirection(v->tile);
					const bool increasing = toward_other == (v->tile == t->tile_n);
					const size_t i = it->second;
					const TileIndex target = increasing ? (i + 1 == t->laid_route.size() ? t->tile_s : t->laid_route[i + 1]) : (i == 0 ? t->tile_n : t->laid_route[i - 1]);
					const TileIndex here = it->first;
					const TileIndexDiffC edge = TileIndexDiffCByDiagDir(DiagdirBetweenTiles(here, target));
					const int tx = (TileX(here) * TILE_SIZE + TILE_SIZE / 2) + edge.x * (TILE_SIZE / 2 + (edge.x < 0));
					const int ty = (TileY(here) * TILE_SIZE + TILE_SIZE / 2) + edge.y * (TILE_SIZE / 2 + (edge.y < 0));
					gp.x = v->x_pos + (tx > v->x_pos) - (tx < v->x_pos);
					gp.y = v->y_pos + (ty > v->y_pos) - (ty < v->y_pos);
					gp.new_tile = TileVirtXY(gp.x, gp.y);
				}
			} else if (HasTunnelBends(t->tile_n, t->tile_s)) {
				bent = t;
				const bool forward = DirToDiagDir(v->GetMovingDirection()) == GetTunnelBridgeDirection(v->tile);
				const TileIndex dest = forward ? t->GetOtherEnd(v->tile) : v->tile;
				const UndergroundAlignment path(t->GetOtherEnd(dest), dest);
				const bool x_axis = path.axis == Axis::X;
				const int middle = (x_axis ? TileX(path.points[1]) : TileY(path.points[1])) * TILE_SIZE + TILE_SIZE / 2;
				const int end_cross = (x_axis ? TileY(dest) : TileX(dest)) * TILE_SIZE + TILE_SIZE / 2;
				const int cross = x_axis ? v->y_pos : v->x_pos;
				if ((x_axis ? v->x_pos : v->y_pos) == middle && cross != end_cross) {
					const int step = cross < end_cross ? 1 : -1;
					gp.x = v->x_pos + (x_axis ? 0 : step);
					gp.y = v->y_pos + (x_axis ? step : 0);
					gp.new_tile = TileVirtXY(gp.x, gp.y);
				}
			}
		}
		if (!(v->track & TRACK_BIT_WORMHOLE) && gp.old_tile != gp.new_tile &&
				IsRailBridgeHeadTile(gp.old_tile) && DiagdirBetweenTiles(gp.old_tile, gp.new_tile) == GetTunnelBridgeDirection(gp.old_tile)) {
			/* left a bridge headtile into a wormhole */
			Direction old_direction = v->direction;
			auto vets = VehicleEnterTile(v, gp.old_tile, gp.x, gp.y); // NB: old tile, the bridge head which the train just left
			if (vets.Test(VehicleEnterTileState::CannotEnter)) {
				goto invalid_rail;
			}
			if (old_direction != v->direction) notify_direction_changed(old_direction, v->direction);
			DiagDirection dir = GetTunnelBridgeDirection(gp.old_tile);
			VehicleEnterTileCoordinates(gp, dir, AxisToTrack(DiagDirToAxis(dir)));
		}
		if (!(v->track & TRACK_BIT_WORMHOLE)) {
			/* Not inside tunnel */
			if (gp.old_tile == gp.new_tile) {
				/* Staying in the old tile */
				if (v->track == TRACK_BIT_DEPOT) {
					/* Inside depot */
					gp.x = v->x_pos;
					gp.y = v->y_pos;
					consist->reverse_distance = 0;
				} else {
					/* Not inside depot */

					/* Reverse when we are at the end of the track already, do not move to the new position */
					if (v->IsMovingFront() && !TrainCheckIfLineEnds(v, reverse, false)) return false;

					auto vets = VehicleEnterTile(v, gp.new_tile, gp.x, gp.y);
					if (vets.Test(VehicleEnterTileState::CannotEnter)) {
						goto invalid_rail;
					}
					if (vets.Test(VehicleEnterTileState::EnteredStation)) {
						/* The new position is the end of the platform */
						TrainEnterStation(consist, GetStationIndex(gp.new_tile));
					}
					if (old_direction != v->direction) notify_direction_changed(old_direction, v->direction);
				}
			} else {
				/* A new tile is about to be entered. */

				/* Determine what direction we're entering the new tile from */
				enterdir = DiagdirBetweenTiles(gp.old_tile, gp.new_tile);
				dbg_assert(IsValidDiagDirection(enterdir));

				enter_new_tile:

				/* Only the leading vehicle looks at signal aspects and the 90-degree
				 * turn policy. Followers still validate the track taken by their predecessor. */
				const bool plain_rail = IsPlainRailTile(gp.new_tile);
				const TrackStatus ts = prev != nullptr && plain_rail ?
						TrackStatus{TrackBitsToTrackdirBits(GetTrackBits(gp.new_tile)), TRACKDIR_BIT_NONE} :
						GetTileTrackStatus(gp.new_tile, TransportType::Rail, prev == nullptr ? 0U : static_cast<uint>(TTSSM_NO_RED_SIGNALS),
								(v->track & TRACK_BIT_WORMHOLE) ? DiagDirection::Invalid : ReverseDiagDir(enterdir));
				TrackdirBits reachable_trackdirs = DiagdirReachesTrackdirs(enterdir);

				TrackdirBits trackdirbits = ts.trackdirs & reachable_trackdirs;
				TrackBits bits = TrackdirBitsToTrackBits(trackdirbits);
				if (prev == nullptr && Rail90DegTurnDisallowedTilesFromDiagDir(gp.old_tile, gp.new_tile, enterdir, _settings_game.pf.forbid_90_deg)) {
					/* We allow wagons to make 90 deg turns, because forbid_90_deg
					 * can be switched on halfway a turn */
					if (!(v->track & TRACK_BIT_WORMHOLE)) {
						bits &= ~TrackCrossesTracks(FindFirstTrack(v->track));
					} else if (v->track & TRACK_BIT_MASK) {
						bits &= ~TrackCrossesTracks(FindFirstTrack(v->track & TRACK_BIT_MASK));
					}
				}

				if (bits == TRACK_BIT_NONE) goto invalid_rail;

				/* Check if the new tile constrains tracks that are compatible
				 * with the current train, if not, bail out. */
				if (!CheckCompatibleRail(consist, gp.new_tile, enterdir, prev == nullptr)) goto invalid_rail;
				if (prev == nullptr && IsRailDepotImpassableForTrain(consist, gp.new_tile)) goto invalid_rail;

				TrackBits chosen_track;
				bool reverse_at_signal = false;
				if (prev == nullptr) {
					/* Currently the locomotive is active. Determine which one of the
					 * available tracks to choose */
					ChooseTrainTrackResult result = ChooseTrainTrack(consist, gp.new_tile, enterdir, bits, CTTF_MARK_STUCK | CTTF_NON_LOOKAHEAD);
					assert(IsValidTrack(result.track));
					chosen_track = TrackToTrackBits(result.track);
					reverse_at_signal = (result.ctt_flags & CTTRF_REVERSE_AT_SIGNAL);
					dbg_assert_msg_tile(chosen_track & (bits | GetReservedTrackbits(gp.new_tile)), gp.new_tile, "0x{:X}, 0x{:X}, 0x{:X}", chosen_track, bits, GetReservedTrackbits(gp.new_tile));
					const auto chosen_td = FindFirstTrackdir(trackdirbits & TrackBitsToTrackdirBits(chosen_track));
					if (IsLayeredSurfaceStepBlocked(consist, gp.new_tile, result.track, chosen_td)) {
						if (buried_anchor != INVALID_TILE) DebugBuriedPortalWait(v, "exit-surface-blocked", gp.old_tile, gp.new_tile, chosen_td);
						consist->cur_speed = 0;
						consist->subspeed = 0;
						MarkTrainAsStuck(consist);
						return false;
					}

					if (consist->force_proceed != TFP_NONE && HasSignals(gp.new_tile)) {
						/* For each signal we find decrease the counter by one.
						 * We start at two, so the first signal we pass decreases
						 * this to one, then if we reach the next signal it is
						 * decreased to zero and we won't pass that new signal. */
						Trackdir dir = FindFirstTrackdir(trackdirbits);
						if (HasSignalOnTrackdir(gp.new_tile, dir) ||
								(HasSignalOnTrackdir(gp.new_tile, ReverseTrackdir(dir)) &&
								GetSignalType(gp.new_tile, TrackdirToTrack(dir)) != SignalType::Path)) {
							/* However, we do not want to be stopped by PBS signals
							 * entered via the back. */
							consist->force_proceed = (consist->force_proceed == TFP_SIGNAL) ? TFP_STUCK : TFP_NONE;
							InvalidateWindowData(WindowClass::VehicleView, consist->index);
						}
					}

					/* ChooseTrainTrack can reserve the block and turn its PBS signal green
					 * during this move. Only re-read that face after a successful grant
					 * to this train. An existing reservation alone is not permission. */
					bool red_signal = (TrackdirBitsToTrackBits(ts.signals & reachable_trackdirs) & chosen_track) != TRACK_BIT_NONE;
					/* A failed attempt can also have restored a stale green face
					 * loaded from an older game. Observe that rejection on this step. */
					if (!red_signal && plain_rail && !(result.ctt_flags & CTTRF_RESERVATION_MADE) &&
							IsValidTrackdir(chosen_td) && HasPbsSignalOnTrackdir(gp.new_tile, chosen_td)) {
						red_signal = GetSignalStateByTrackdir(gp.new_tile, chosen_td) == SignalState::Red;
					}
					if (red_signal && plain_rail && (result.ctt_flags & CTTRF_RESERVATION_MADE) && !reverse_at_signal &&
							!consist->flags.Any({VehicleRailFlag::Stuck, VehicleRailFlag::WaitingRestriction}) &&
							IsValidTrackdir(chosen_td) && HasPbsSignalOnTrackdir(gp.new_tile, chosen_td) && !IsNoEntrySignal(gp.new_tile, result.track) &&
							HasReservedTracks(gp.new_tile, chosen_track) && GetTrainForReservation(gp.new_tile, result.track) == consist) {
						red_signal = GetSignalStateByTrackdir(gp.new_tile, chosen_td) == SignalState::Red;
					}
					if (red_signal && consist->force_proceed == TFP_NONE) {
						/* In front of a red signal */
						Trackdir i = FindFirstTrackdir(trackdirbits);
						if (buried_anchor != INVALID_TILE) DebugBuriedPortalWait(v, "exit-red-signal", gp.old_tile, gp.new_tile, chosen_td);

						if (reverse_at_signal) {
							v->flags.Reset(VehicleRailFlag::Stuck);
							goto reverse_train_direction;
						}

						/* Don't handle stuck trains here. */
						if (consist->flags.Test(VehicleRailFlag::Stuck)) return false;

						if (IsNoEntrySignal(gp.new_tile, TrackdirToTrack(i)) && HasSignalOnTrackdir(gp.new_tile, i)) {
							goto reverse_train_direction;
						}

						if (!HasSignalOnTrackdir(gp.new_tile, ReverseTrackdir(i))) {
							consist->cur_speed = 0;
							consist->subspeed = 0;
							consist->progress = 255; // make sure that every bit of acceleration will hit the signal again, so speed stays 0.
							if (!_settings_game.pf.reverse_at_signals || ++consist->wait_counter < _settings_game.pf.wait_oneway_signal * DAY_TICKS * 2) return false;
						} else if (HasSignalOnTrackdir(gp.new_tile, i)) {
							consist->cur_speed = 0;
							consist->subspeed = 0;
							consist->progress = 255; // make sure that every bit of acceleration will hit the signal again, so speed stays 0.
							if (!_settings_game.pf.reverse_at_signals || ++consist->wait_counter < _settings_game.pf.wait_twoway_signal * DAY_TICKS * 2) {
								DiagDirection exitdir = TrackdirToExitdir(i);
								TileIndex o_tile = TileAddByDiagDir(gp.new_tile, exitdir);

								exitdir = ReverseDiagDir(exitdir);

								/* check if a train is waiting on the other side */
								if (!HasVehicleOnTile<VehicleType::Train>(o_tile, [&exitdir](const Train *t) {
										if (IsTrainInUndergroundLayer(t)) return false;
										if (t->vehstatus.Test(VehState::Crashed)) return false;

										/* not front engine of a train, inside wormhole or depot, crashed */
										if (!t->IsMovingFront() || !(t->track & TRACK_BIT_MASK)) return false;

										if (t->cur_speed > 5 || VehicleExitDir(t->GetMovingDirection(), t->track) != exitdir) return false;

										return true;
									})) return false;
							}
						}

						/* If we would reverse but are currently in a PBS block and
						 * reversing of stuck trains is disabled, don't reverse.
						 * This does not apply if the reason for reversing is a one-way
						 * signal blocking us, because a train would then be stuck forever. */
						if (!_settings_game.pf.reverse_at_signals && !HasOnewaySignalBlockingTrackdir(gp.new_tile, i) &&
								UpdateSignalsOnSegment(v->tile, enterdir, v->owner) == SigSegState::Path) {
							consist->wait_counter = 0;
							return false;
						}
						goto reverse_train_direction;
					} else if (!(v->track & TRACK_BIT_WORMHOLE) && IsTunnelBridgeWithSignalSimulation(gp.new_tile) &&
							IsTunnelBridgeSignalSimulationExitOnly(gp.new_tile) && TrackdirEntersTunnelBridge(gp.new_tile, FindFirstTrackdir(trackdirbits)) &&
							v->force_proceed == TFP_NONE) {
						goto reverse_train_direction;
					} else {
						TryReserveRailTrack(gp.new_tile, TrackBitsToTrack(chosen_track), false);

						if (HasSignals(gp.new_tile) && IsRestrictedSignal(gp.new_tile)) {
							const Trackdir dir = FindFirstTrackdir(trackdirbits);
							if (HasSignalOnTrack(gp.new_tile, TrackdirToTrack(dir))) {
								TrainControllerTraceRestrictFrontEvaluation(gp.new_tile, dir, consist, TRPAUF_REVERSE_BEHIND, [&]() -> bool {
									return !IsPbsSignal(GetSignalType(gp.new_tile, TrackdirToTrack(dir)));
								}, [&](const TraceRestrictProgramResult &out) {
									if (out.flags & TRPRF_REVERSE_BEHIND && GetSignalType(gp.new_tile, TrackdirToTrack(dir)) == SignalType::Path &&
											!HasSignalOnTrackdir(gp.new_tile, dir)) {
										consist->reverse_distance = consist->gcache.cached_total_length + (IsDiagonalTrack(TrackdirToTrack(dir)) ? 16 : 8);
										SetWindowDirty(WindowClass::VehicleView, consist->index);
									}
								});
							}
						}
					}
				} else {
					/* The wagon is active, simply follow the prev vehicle. */
					const TileIndex prev_tile = TileVirtXY(prev->x_pos, prev->y_pos);
					if (prev_tile == gp.new_tile) {
						/* Choose the same track as prev */
						if (prev->track & TRACK_BIT_WORMHOLE) {
							/* Vehicles entering tunnels enter the wormhole earlier than for bridges.
							 * However, just choose the track into the wormhole. */
							dbg_assert_tile(IsTunnel(prev->tile), prev->tile);
							chosen_track = bits;
						} else {
							chosen_track = prev->track;
						}
					} else {
						/* Choose the track that leads to the tile where prev is.
						 * This case is active if 'prev' is already on the second next tile, when 'v' just enters the next tile.
						 * I.e. when the tile between them has only space for a single vehicle like
						 *  1) horizontal/vertical track tiles and
						 *  2) some orientations of tunnel entries, where the vehicle is already inside the wormhole at 8/16 from the tile edge.
						 *     Is also the train just reversing, the wagon inside the tunnel is 'on' the tile of the opposite tunnel entry.
						 */
						static const DiagDirectionIndexArray<DiagDirectionIndexArray<TrackBits>> _connecting_track{{{
							{TRACK_BIT_X,     TRACK_BIT_LOWER, TRACK_BIT_NONE,  TRACK_BIT_LEFT },
							{TRACK_BIT_UPPER, TRACK_BIT_Y,     TRACK_BIT_LEFT,  TRACK_BIT_NONE },
							{TRACK_BIT_NONE,  TRACK_BIT_RIGHT, TRACK_BIT_X,     TRACK_BIT_UPPER},
							{TRACK_BIT_RIGHT, TRACK_BIT_NONE,  TRACK_BIT_LOWER, TRACK_BIT_Y    }
						}}};
						DiagDirection exitdir = DiagdirBetweenTiles(gp.new_tile, prev_tile);
						/* prev must be on a tile adjacent to the entered one. A consist
						 * whose spatial and chain order disagree (e.g. mid-couple
						 * states after a turnaround and rollback) can violate this;
						 * indexing the table with an invalid direction reads out of
						 * bounds, so bail out to invalid_rail instead. */
						if (!IsValidDiagDirection(exitdir)) goto invalid_rail;
						chosen_track = _connecting_track[enterdir][exitdir];
					}
					chosen_track &= bits;
					/* The follow-prev selection can come up empty when prev->track
					 * (or the connecting track) does not intersect the reachable
					 * tracks of the entered tile. Storing an empty track would
					 * poison the vehicle (track 0 + invalid direction) and crash
					 * the next tick; stop the vehicle instead. */
					if (chosen_track == TRACK_BIT_NONE) goto invalid_rail;
				}

				/* Update XY to reflect the entrance to the new tile, and select the direction to use */
				Direction chosen_dir = VehicleEnterTileCoordinates(gp, enterdir, TrackBitsToTrack(chosen_track));

				/* A middle part crossing ordinary rail needs neither end's signal
				 * processing. Keep track selection and access checks above, and use
				 * the normal path for changes of rail type and portal transitions. */
				if (prev != nullptr && plain_rail && buried_anchor == INVALID_TILE &&
						v->GetMovingNext() != nullptr && v->GetMovingPrev() != nullptr &&
						!(old_trackbits & (TRACK_BIT_DEPOT | TRACK_BIT_WORMHOLE)) && IsPlainRailTile(gp.old_tile) &&
						GetTileRailTypeByTrackBit(gp.old_tile, old_trackbits) == GetTileRailTypeByTrackBit(gp.new_tile, chosen_track)) {
					v->tile = gp.new_tile;
					v->track = chosen_track;
					if (chosen_dir != v->GetMovingDirection()) {
						direction_changed = true;
						v->SetMovingDirection(chosen_dir);
					}
					UpdateTrainPartPosition(v, gp, true);
					continue;
				}

				/* The railway tile entry callback acts only on depots. */
				auto vets = ((v->track & TRACK_BIT_WORMHOLE) || plain_rail) ? VehicleEnterTileStates{} : VehicleEnterTile(v, gp.new_tile, gp.x, gp.y);
				if (vets.Test(VehicleEnterTileState::CannotEnter)) {
					goto invalid_rail;
				}

				if (!(v->track & TRACK_BIT_WORMHOLE) && IsTunnelBridgeWithSignalSimulation(gp.new_tile) && (GetAcrossTunnelBridgeTrackBits(gp.new_tile) & chosen_track)) {
					/* If red signal stop. */
					if (v->IsMovingFront() && consist->force_proceed == 0) {
						if (IsTunnelBridgeSignalSimulationEntrance(gp.new_tile) && IsBridgeEntranceRedForTrain(consist, gp.new_tile)) {
							consist->cur_speed = 0;
							consist->vehstatus.Set(VehState::TrainSlowing);
							return false;
						}
						if (IsTunnelBridgeSignalSimulationExitOnly(gp.new_tile) &&
								TrackdirEntersTunnelBridge(gp.new_tile, TrackDirectionToTrackdir(FindFirstTrack(chosen_track), chosen_dir))) {
							consist->cur_speed = 0;
							goto invalid_rail;
						}
						/* Flip signal on tunnel entrance tile red. */
						SetTunnelBridgeEntranceSignalState(gp.new_tile, SignalState::Red);
						if (_extra_aspects > 0) {
							PropagateAspectChange(gp.new_tile, GetTunnelBridgeEntranceTrackdir(gp.new_tile), 0);
						}
						MarkTileDirtyByTile(gp.new_tile, VMDF_NOT_MAP_MODE);
						if (IsTunnelBridgeSignalSimulationBidirectional(gp.new_tile)) {
							/* Set incoming signals in other direction to red as well */
							TileIndex other_end = GetOtherTunnelBridgeEnd(gp.new_tile);
							SetTunnelBridgeEntranceSignalState(other_end, SignalState::Red);
							if (_extra_aspects > 0) {
								PropagateAspectChange(other_end, GetTunnelBridgeEntranceTrackdir(other_end), 0);
							}
							if (IsBridge(other_end)) {
								SetAllBridgeEntranceSimulatedSignalsRed(other_end, gp.new_tile);
								MarkBridgeDirty(other_end, gp.new_tile, VMDF_NOT_MAP_MODE);
							} else {
								MarkTileDirtyByTile(other_end, VMDF_NOT_MAP_MODE);
							}
						}
					}
				}

				if (!vets.Test(VehicleEnterTileState::EnteredWormhole)) {
					Track track = FindFirstTrack(chosen_track);
					Trackdir tdir = TrackDirectionToTrackdir(track, chosen_dir);
					if (v->IsMovingFront() && HasPbsSignalOnTrackdir(gp.new_tile, tdir)) {
						SetSignalStateByTrackdir(gp.new_tile, tdir, SignalState::Red);
						MarkSingleSignalDirty(gp.new_tile, tdir);
					}

					/* Clear any track reservation when the last vehicle leaves the tile */
					if (v->GetMovingNext() == nullptr && !(v->track & TRACK_BIT_WORMHOLE) && !HasExtraplanarPortal(v->tile)) ClearPathReservation(v, v->tile, v->GetVehicleTrackdir(), true);

					v->tile = gp.new_tile;
					v->track = chosen_track;
					dbg_assert(v->track);

					const RailType previous_railtype = underground_exit_railtype != INVALID_RAILTYPE ? underground_exit_railtype : GetTileRailTypeByTrackBit(gp.old_tile, old_trackbits);
					if (GetTileRailTypeByTrackBit(gp.new_tile, chosen_track) != previous_railtype) {
						/* v->track and v->tile must both be valid and consistent before this is called */
						first->ConsistChanged(CCF_TRACK);
					}
				}

				/* We need to update signal status, but after the vehicle position hash
				 * has been updated by UpdateInclination() */
				update_signals_crossing = true;

				Direction moving_direction = v->GetMovingDirection();
				if (chosen_dir != moving_direction) {
					notify_direction_changed(moving_direction, chosen_dir);
					v->SetMovingDirection(chosen_dir);
				}

				if (v->IsMovingFront()) {
					consist->wait_counter = 0;

					/* If we are approaching a crossing that is reserved, play the sound now. */
					TileIndex crossing = TrainApproachingCrossingTile(v); // We know we are the moving front, so we can check v.
					if (crossing != INVALID_TILE && HasCrossingReservation(crossing) && _settings_client.sound.ambient) SndPlayTileFx(SND_0E_LEVEL_CROSSING, crossing);

					/* A pass-through checkpoint may need to stop here. Try to claim
					 * a partner on entry, but leave stopping to the regular braking
					 * and stop-detection path instead of zeroing the speed here. */
					if ((GetRailStationPlatformBits(gp.new_tile) & chosen_track) != TRACK_BIT_NONE) {
						const StationID checkpoint_station = GetStationIndex(gp.new_tile);
						bool pending = TrainShouldStopAtCoupleCheckpoint(consist, checkpoint_station);
						if (pending) {
							TrainShouldWaitForCoupleAtCheckpoint(consist, nullptr, checkpoint_station, false);
							pending = TrainShouldStopAtCoupleCheckpoint(consist, checkpoint_station);
						}
						if (!pending) CheckNextTrainTile(v);
					} else {
						CheckNextTrainTile(v);
					}
				}

				if (vets.Test(VehicleEnterTileState::EnteredStation)) {
					/* The new position is the location where we want to stop */
					TrainEnterStation(consist, GetStationIndex(gp.new_tile));
				}
			}
		} else {
			/* Handle signal simulation on tunnel/bridge. */
			TileIndex old_tile = TileVirtXY(v->x_pos, v->y_pos);
			if (old_tile != gp.new_tile && IsTunnelBridgeWithSignalSimulation(v->tile) && (v->Previous() == nullptr || v->Next() == nullptr)) {
				const uint simulated_wormhole_signals = GetTunnelBridgeSignalSimulationSpacing(v->tile);
				if (old_tile == v->tile) {
					if (v->IsMovingFront() && consist->force_proceed == 0 && IsTunnelBridgeSignalSimulationExitOnly(v->tile)) goto invalid_rail;
					/* Entered wormhole set counters. */
					v->tunnel_bridge_tile_ctr = static_cast<uint8_t>(simulated_wormhole_signals - 1);
					v->tunnel_bridge_signal_num = 0;

					if (v->IsMovingFront() && IsTunnelBridgeSignalSimulationEntrance(old_tile) && (IsTunnelBridgeRestrictedSignal(old_tile) || _settings_game.vehicle.train_speed_adaptation)) {
						const Trackdir trackdir = GetTunnelBridgeEntranceTrackdir(old_tile);
						if (IsTunnelBridgeRestrictedSignal(old_tile)) {
							TrainControllerTraceRestrictFrontEvaluation(old_tile, trackdir, consist, TRPAUF_NONE, [&]() -> bool {
								/* Only acquire slot when not using realistic braking, as the tunnel/bridge entrance otherwise acts as a block signal */
								return _settings_game.vehicle.train_braking_model != TBM_REALISTIC;
							}, [&](const TraceRestrictProgramResult &out) {});
						}
						if (_settings_game.vehicle.train_speed_adaptation) {
							SetSignalTrainAdaptationSpeed(v, old_tile, TrackdirToTrack(trackdir));
						}
					}

					if (v->GetMovingNext() == nullptr && IsTunnelBridgeSignalSimulationEntrance(old_tile) && (IsTunnelBridgeRestrictedSignal(old_tile) || _settings_game.vehicle.train_speed_adaptation)) {
						const Trackdir trackdir = GetTunnelBridgeEntranceTrackdir(old_tile);
						const Track track = TrackdirToTrack(trackdir);

						if (IsTunnelBridgeRestrictedSignal(old_tile)) {
							const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(old_tile, track);
							if (prog != nullptr && prog->actions_used_flags & TRPAUF_SLOT_RELEASE_BACK) {
								TraceRestrictProgramResult out;
								TraceRestrictProgramInput input(old_tile, trackdir, nullptr, nullptr);
								input.permitted_slot_operations = TRPISP_RELEASE_BACK;
								prog->Execute(consist, input, out);
							}
						}
						if (_settings_game.vehicle.train_speed_adaptation &&
								IsTunnelBridgeEntranceSpeedCurrent(consist->GetMovingFront(), old_tile)) {
							ApplySignalTrainAdaptationSpeed(v, old_tile, track);
						}
					}
				}

				uint distance = v->tunnel_bridge_tile_ctr;
				bool leaving = false;
				if (distance == 0) v->tunnel_bridge_tile_ctr = simulated_wormhole_signals;

				if (v->IsMovingFront()) {
					/* Check if track in front is free and see if we can leave wormhole. */
					int z = GetSlopePixelZ(gp.x, gp.y, true) - v->z_pos;
					if (IsTileType(gp.new_tile, TileType::TunnelBridge) && !(abs(z) > 2)) {
						if (CheckTrainStayInWormHole(v, gp.new_tile)) {
							consist->cur_speed = 0;
							return false;
						}
						leaving = true;
						if (IsTunnelBridgeRestrictedSignal(gp.new_tile) && IsTunnelBridgeSignalSimulationExit(gp.new_tile)) {
							const Trackdir trackdir = GetTunnelBridgeExitTrackdir(gp.new_tile);
							TrainControllerTraceRestrictFrontEvaluation(gp.new_tile, trackdir, consist, TRPAUF_NONE, [&]() -> bool {
								return !IsTunnelBridgeEffectivelyPBS(gp.new_tile);
							}, [&](const TraceRestrictProgramResult &out) {});
						}
					} else {
						if (IsTooCloseBehindTrain(v, gp.new_tile, TILE_SIZE * v->tunnel_bridge_tile_ctr, distance == 0)) {
							if (distance == 0) v->tunnel_bridge_tile_ctr = 0;
							consist->cur_speed = 0;
							consist->vehstatus.Set(VehState::TrainSlowing);
							return false;
						}
						const bool at_signal = distance == 0 && IsTunnelBridgeMiddleSignalPosition(v->tile, (v->tunnel_bridge_signal_num + 1) * simulated_wormhole_signals);
						/* flip signal in front to red on bridges*/
						if (at_signal && IsBridge(v->tile) && IsTunnelBridgeSignalSimulationEntrance(v->tile)) {
							SetBridgeEntranceSimulatedSignalState(v->tile, v->tunnel_bridge_signal_num, SignalState::Red);
							MarkSingleBridgeSignalDirty(gp.new_tile, v->tile);
						}
						if (_settings_game.vehicle.train_speed_adaptation && at_signal && IsTunnelBridgeSignalSimulationEntrance(v->tile)) {
							ApplySignalTrainAdaptationSpeed(v, v->tile, 0x100 + v->tunnel_bridge_signal_num);
						}
					}
				}
				if (v->GetMovingNext() == nullptr) {
					if (v->tunnel_bridge_signal_num > 0 && distance == (simulated_wormhole_signals - 1)) {
						HandleSignalBehindTrain(v, v->tunnel_bridge_signal_num - 2);
						const uint passed = v->tunnel_bridge_signal_num * simulated_wormhole_signals;
						if (_settings_game.vehicle.train_speed_adaptation && IsTunnelBridgeMiddleSignalPosition(v->tile, passed)) {
							SetSignalTrainAdaptationSpeed(v, v->tile, 0x100 + v->tunnel_bridge_signal_num - 1);
						}
					}
					DiagDirection tunnel_bridge_dir = GetTunnelBridgeDirection(v->tile);
					Axis axis = DiagDirToAxis(tunnel_bridge_dir);
					DiagDirection axial_dir = DirToDiagDirAlongAxis(v->GetMovingDirection(), axis);
					if (old_tile == ((axial_dir == tunnel_bridge_dir) ? v->tile : GetOtherTunnelBridgeEnd(v->tile))) {
						/* We left ramp into wormhole. */
						v->x_pos = gp.x;
						v->y_pos = gp.y;
						UpdateSignalsOnSegment(old_tile, DiagDirection::Invalid, v->owner);
						UnreserveBridgeTunnelTile(old_tile);
						if (_settings_client.gui.show_track_reservation) MarkTileDirtyByTile(old_tile, VMDF_NOT_MAP_MODE);
					}
				}
				if (distance == 0) v->tunnel_bridge_signal_num++;
				if (v->tunnel_bridge_tile_ctr != Train::TBS_INVALID_DISTANCE) v->tunnel_bridge_tile_ctr--;

				if (leaving) { // Reset counters.
					consist->force_proceed = TFP_NONE;
					v->tunnel_bridge_tile_ctr = 0;
					v->tunnel_bridge_signal_num = 0;
					update_signal_tunbridge_exit = true;
				}
			}
			if (old_tile == gp.new_tile && IsTunnelBridgeWithSignalSimulation(v->tile) && v->IsMovingFront()) {
				Axis axis = DiagDirToAxis(GetTunnelBridgeDirection(v->tile));
				DiagDirection axial_dir = DirToDiagDirAlongAxis(v->GetMovingDirection(), axis);
				TileIndex next_tile = old_tile + TileOffsByDiagDir(axial_dir);
				bool is_exit = false;
				if (IsTileType(next_tile, TileType::TunnelBridge) && IsTunnelBridgeWithSignalSimulation(next_tile) &&
						ReverseDiagDir(GetTunnelBridgeDirection(next_tile)) == axial_dir) {
					if (IsBridge(next_tile) && IsBridge(v->tile)) {
						// bridge ramp facing towards us
						is_exit = true;
					} else if (IsTunnel(next_tile) && IsTunnel(v->tile)) {
						// tunnel exit at same height
						is_exit = (GetTileZ(next_tile) == GetTileZ(v->tile));
					}
				}
				if (is_exit) {
					if (CheckTrainStayInWormHole(v, next_tile)) {
						TrainApproachingLineEnd(v, true, false);
					}
				} else if (v->tunnel_bridge_tile_ctr == 0) {
					if (IsTooCloseBehindTrain(v, next_tile, TILE_SIZE * GetTunnelBridgeSignalSimulationSpacing(v->tile), true)) {
						TrainApproachingLineEnd(v, true, false);
					}
				}
			}

			/* Use the trailing vehicle in the current direction of travel. Only a
			 * committed underground path may release a rail piece here. */
			if (bent != nullptr && !GetExtraplanarReservations().Claims().empty() && v->GetMovingNext() == nullptr) {
				GetExtraplanarReservations().ObserveTail(consist->index, v->x_pos, v->y_pos, v->gcache.cached_veh_length);
			}

			if ((bent == nullptr || gp.new_tile == bent->tile_n || gp.new_tile == bent->tile_s) && IsTileType(gp.new_tile, TileType::TunnelBridge) && VehicleEnterTile(v, gp.new_tile, gp.x, gp.y).Test(VehicleEnterTileState::EnteredWormhole)) {
				/* Perform look-ahead on tunnel exit. */
				if (IsRailCustomBridgeHeadTile(gp.new_tile)) {
					enterdir = ReverseDiagDir(GetTunnelBridgeDirection(gp.new_tile));
					goto enter_new_tile;
				}
				if (v->IsMovingFront()) {
					TryReserveRailTrack(gp.new_tile, DiagDirToDiagTrack(GetTunnelBridgeDirection(gp.new_tile)));
					CheckNextTrainTile(v);
				}
				/* Prevent v->UpdateInclination() being called with wrong parameters.
				 * This could happen if the train was reversed inside the tunnel/bridge. */
				if (gp.old_tile == gp.new_tile) {
					gp.old_tile = GetOtherTunnelBridgeEnd(gp.old_tile);
				}
			} else {
				v->x_pos = gp.x;
				v->y_pos = gp.y;
				if (bent != nullptr && !bent->route_levels.empty()) {
					const int old_z = v->z_pos;
					int grade = 0;

					const auto pos = bent->route_positions.find(gp.new_tile);
					v->z_pos = bent->height * TILE_HEIGHT;
					if (pos != bent->route_positions.end()) {
						const auto i = pos->second;
						const bool forward = (DirToDiagDir(v->GetMovingDirection()) == GetTunnelBridgeDirection(v->tile)) == (v->tile == bent->tile_n);
						grade = int(bent->route_levels[i + 1]) - int(bent->route_levels[i]);
						if (!forward) grade = -grade;
						const int low = std::min(bent->route_levels[i], bent->route_levels[i + 1]);
						v->z_pos = low * int(TILE_HEIGHT);
						if (bent->route_levels[i] != bent->route_levels[i + 1]) {
							const auto segment = _buried_tracks.find({low, gp.new_tile});
							if (segment != _buried_tracks.end() && segment->second.uphill != DiagDirection::Invalid) v->z_pos += GetPartialPixelZ(gp.x & 15, gp.y & 15, InclinedSlope(segment->second.uphill));
						}
					}
					SetUndergroundInclination(v, grade);
					if (prev == nullptr) AffectSpeedByZChange(consist, v->z_pos - old_z);
				}
				v->UpdatePosition();
				v->UpdateDeltaXY();
				DecreaseReverseDistance(v);
				if (v->lookahead != nullptr) AdvanceLookAheadPosition(v);
				if (v->flags.Test(VehicleRailFlag::PendingSpeedRestriction)) DecrementPendingSpeedRestrictions(v);
				if (v->gv_flags.Test(GroundVehicleFlag::Chunnel)) {
					/* update the Z position of the vehicle */
					int old_z = v->UpdateInclination(false, false, true);

					if (prev == nullptr) {
						/* This is the first vehicle in the train */
						AffectSpeedByZChange(v, old_z);
					}
				}
				if (v->IsMovingFront()) {
					const auto *wp = GetTrainBridgeWaypoint(v);
					if (wp != nullptr && consist->current_order.IsType(OT_GOTO_WAYPOINT) &&
							consist->current_order.GetDestination() == wp->index) {
						const bool waiting = HandleRailWaypointEntry(consist, wp->index, TILE_SIZE);
						if (!waiting && !consist->current_order.ShouldStopAtStation(consist, wp->index, true)) ProcessOrders(consist);
					}
					if (LayeredStationStopDistance(v) == 0) TrainEnterStation(consist, consist->current_order.GetDestination().ToStationID());
				}
				if (_underground_rail_view && v->vehstatus.Test(VehState::Hidden) && IsTunnelTile(v->tile)) {
					int height = _rail_slice_level;
					if (std::abs(v->z_pos - height * int(TILE_HEIGHT)) < int(TILE_HEIGHT)) {
						MarkTileDirtyByTile(gp.new_tile, VMDF_NONE, 0, height);
						if (old_tile != gp.new_tile) MarkTileDirtyByTile(old_tile, VMDF_NONE, 0, height);
					}
				}
				if (IsTrainInsideRailTunnel(v)) v->UpdateViewport(true, true);
				else if (v->IsDrawn()) v->Vehicle::UpdateViewport(true);
				if (update_signal_tunbridge_exit) {
					UpdateSignalsOnSegment(gp.new_tile, DiagDirection::Invalid, v->owner);
					update_signal_tunbridge_exit = false;
					if (v->IsMovingFront() && IsTunnelBridgeSignalSimulationExit(gp.new_tile)) {
						SetTunnelBridgeExitSignalState(gp.new_tile, SignalState::Red);
						MarkTileDirtyByTile(gp.new_tile, VMDF_NOT_MAP_MODE);
					}
				}
				if (v->IsMovingFront() && !IsTunnelBridgeWithSignalSimulation(v->tile) && (consist->lookahead != nullptr &&
						consist->cur_speed > 0 && consist->lookahead->reservation_end_position <= consist->lookahead->current_position + 24)) {
					TryLongReserveChooseTrainTrackFromReservationEnd(consist, true);
				}
				continue;
			}
		}

		const bool front_left_portal = buried_anchor != INVALID_TILE && v->IsMovingFront();
		if (buried_anchor != INVALID_TILE) {
			buried_anchor = INVALID_TILE;
			if (v->IsMovingFront()) {
				if (_settings_game.vehicle.train_speed_adaptation) {
					const TileIndex mouth = gp.old_tile;
					if (const auto portal_info = GetExtraplanarPortalInfo(mouth); portal_info.has_value()) {
						const auto td = DiagDirToDiagTrackdir(portal_info->outward_dir);
						if (const auto track = BuriedSignalSpeedTrack({mouth, td, portal_info->level, portal_info->level})) ApplySignalSpeed(consist, mouth, *track, td);
					}
				}
				if (consist->lookahead) consist->lookahead->flags.Reset(TrainReservationLookAheadFlag::BuriedExitApproach);
			}
		}

		const int old_z = UpdateTrainPartPosition(v, gp, true);

		/* An order changed below ground can end its reservation at the mouth.
		 * Rejoin ordinary PBS once the nose has actually entered the surface
		 * rail, with its tile, direction and coordinates all updated. */
		if (rebuild_surface_lookahead && IsPlainRailTile(v->tile)) {
			/* Crossing a signal during VehicleEnterTile can build a preview from
			 * the portal's old coordinates. Re-read the actual reserved track. */
			consist->lookahead.reset();
			TryPathReserve(consist, false, false);
		}

		/* On a short link the next mouth can already be within braking
		 * distance when the nose emerges. Recheck its directed reservation
		 * now that the native position and track are valid. */
		if (front_left_portal) {
			DebugBuriedTrain(consist, 1, "buried-rail: exit portal={} to={} at=({},{},{}) td={} front={}",
					gp.old_tile, gp.new_tile, v->x_pos, v->y_pos, v->z_pos, static_cast<int>(v->GetVehicleTrackdir()), v->index);
			ExtendBuriedEntryLookAhead(consist);
		}

		if (GetDebugLevel(DebugLevelID::buried) >= 2 && gp.old_tile != gp.new_tile && v->IsMovingFront() &&
				!IsTrainOnExtraplanarRail(v) && !v->vehstatus.Test(VehState::Hidden) && !(v->track & (TRACK_BIT_WORMHOLE | TRACK_BIT_DEPOT)) && HasAnyExtraplanarPortals()) {
			const Trackdir td = v->GetVehicleTrackdir();
			const TileIndex mouth = IsValidTrackdir(td) ? GetUndergroundApproach(v->tile, td) : INVALID_TILE;
			if (mouth != INVALID_TILE) {
				DebugBuriedTrain(consist, 2, "buried-rail: surface approach from={} portal={} td={} usable={} order={} destination={}",
						v->tile, mouth, static_cast<int>(td), CanUseUndergroundEntrance(consist, mouth),
						static_cast<int>(consist->current_order.GetType()), consist->current_order.GetDestination().base());
			}
		}

		if (prev == nullptr) {
			/* This is the first vehicle in the train */
			AffectSpeedByZChange(consist, v->z_pos - old_z);
		}

		if (update_signal_tunbridge_exit) {
			UpdateSignalsOnSegment(gp.new_tile, DiagDirection::Invalid, v->owner);
			update_signal_tunbridge_exit = false;
			if (v->IsMovingFront() && IsTunnelBridgeSignalSimulationExit(gp.new_tile)) {
				SetTunnelBridgeExitSignalState(gp.new_tile, SignalState::Red);
				MarkTileDirtyByTile(gp.new_tile, VMDF_NOT_MAP_MODE);
			}
		}

		if (update_signals_crossing) {

			if (v->IsMovingFront()) {
				if (_settings_game.vehicle.train_speed_adaptation && HasSignals(gp.old_tile)) {
					const TrackdirBits rev_tracks = TrackBitsToTrackdirBits(IsDiagonalRailStationTile(gp.old_tile) ? GetRailStationTrackBits(gp.old_tile) : GetTrackBits(gp.old_tile)) & DiagdirReachesTrackdirs(ReverseDiagDir(enterdir));
					const Trackdir rev_trackdir = FindFirstTrackdir(rev_tracks);
					if (HasSignalOnTrackdir(gp.old_tile, ReverseTrackdir(rev_trackdir))) {
						ApplySignalTrainAdaptationSpeed(v, gp.old_tile, TrackdirToTrack(rev_trackdir));
					}
				}
				if (_settings_game.vehicle.train_speed_adaptation && IsTileType(gp.old_tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationExit(gp.old_tile)) {
					const TrackdirBits rev_tracks = TrackBitsToTrackdirBits(GetTunnelBridgeTrackBits(gp.old_tile)) & DiagdirReachesTrackdirs(ReverseDiagDir(enterdir));
					const Trackdir rev_trackdir = FindFirstTrackdir(rev_tracks);
					ApplySignalTrainAdaptationSpeed(v, gp.old_tile, TrackdirToTrack(rev_trackdir));
				}

				switch (TrainMovedChangeSignal(consist, gp.new_tile, enterdir, true)) {
					case CHANGED_NORMAL_TO_PBS_BLOCK:
						/* We are entering a block with PBS signals right now, but
						* not through a PBS signal. This means we don't have a
						* reservation right now. As a conventional signal will only
						* ever be green if no other train is in the block, getting
						* a path should always be possible. If the player built
						* such a strange network that it is not possible, the train
						* will be marked as stuck and the player has to deal with
						* the problem. */
						if ((!HasReservedTracks(gp.new_tile, v->track) &&
								!TryReserveRailTrack(gp.new_tile, FindFirstTrack(v->track))) ||
								!TryPathReserve(consist)) {
							MarkTrainAsStuck(consist);
						}

						break;

					case CHANGED_LR_PBS:
						{
							/* We went past a long reserve PBS signal. Try to extend the
							* reservation if reserving failed at another LR signal. */
							const bool passed = consist->UsingRealisticBraking() && GetExtraplanarReservations().Claims().contains(consist->index) &&
									IsPlainRailTile(gp.new_tile) && !IsRestrictedSignal(gp.new_tile) &&
									AllowsSignalPassRetry(GetSignalStyle(gp.new_tile, TrackdirToTrack(v->GetVehicleTrackdir())));
							TryLongReserveChooseTrainTrackFromReservationEnd(consist, false, passed);
							break;
						}

					default:
						break;
				}
			}

			/* Signals can only change when the first
			 * (above) or the last vehicle moves. */
			if (v->GetMovingNext() == nullptr) {
				TrainMovedChangeSignal(consist, gp.old_tile, ReverseDiagDir(enterdir), false);
				if (IsLevelCrossingTile(gp.old_tile)) UpdateLevelCrossing(gp.old_tile);

				if (HasSignals(gp.old_tile)) {
					const TrackdirBits rev_tracks = TrackBitsToTrackdirBits(IsDiagonalRailStationTile(gp.old_tile) ? GetRailStationTrackBits(gp.old_tile) : GetTrackBits(gp.old_tile)) & DiagdirReachesTrackdirs(ReverseDiagDir(enterdir));
					const Trackdir rev_trackdir = FindFirstTrackdir(rev_tracks);
					const Track track = TrackdirToTrack(rev_trackdir);

					if (_settings_game.vehicle.train_speed_adaptation && HasSignalOnTrackdir(gp.old_tile, ReverseTrackdir(rev_trackdir))) {
						SetSignalTrainAdaptationSpeed(v, gp.old_tile, track);
					}

					if (HasSignalOnTrack(gp.old_tile, track)) {
						if (IsRestrictedSignal(gp.old_tile)) {
							const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(gp.old_tile, track);
							if (prog != nullptr && prog->actions_used_flags & TRPAUF_SLOT_RELEASE_BACK) {
								TraceRestrictProgramResult out;
								TraceRestrictProgramInput input(gp.old_tile, ReverseTrackdir(rev_trackdir), nullptr, nullptr);
								input.permitted_slot_operations = TRPISP_RELEASE_BACK;
								prog->Execute(consist, input, out);
							}
						}
					}
				}

				if (IsTileType(gp.old_tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationExit(gp.old_tile) && (IsTunnelBridgeRestrictedSignal(gp.old_tile) || _settings_game.vehicle.train_speed_adaptation)) {
					const TrackdirBits rev_tracks = TrackBitsToTrackdirBits(GetTunnelBridgeTrackBits(gp.old_tile)) & DiagdirReachesTrackdirs(ReverseDiagDir(enterdir));
					const Trackdir rev_trackdir = FindFirstTrackdir(rev_tracks);
					const Track track = TrackdirToTrack(rev_trackdir);

					if (TrackdirEntersTunnelBridge(gp.old_tile, rev_trackdir)) {
						if (IsTunnelBridgeRestrictedSignal(gp.old_tile)) {
							const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(gp.old_tile, track);
							if (prog != nullptr && prog->actions_used_flags & TRPAUF_SLOT_RELEASE_BACK) {
								TraceRestrictProgramResult out;
								TraceRestrictProgramInput input(gp.old_tile, ReverseTrackdir(rev_trackdir), nullptr, nullptr);
								input.permitted_slot_operations = TRPISP_RELEASE_BACK;
								prog->Execute(consist, input, out);
							}
						}
						if (_settings_game.vehicle.train_speed_adaptation) {
							SetSignalTrainAdaptationSpeed(v, gp.old_tile, track);
						}
					}
				}
			}
		}

		/* Do not check on every tick to save some computing time. */
		if (v->IsMovingFront()) {
			if (consist->lookahead != nullptr && consist->cur_speed > 0 && consist->lookahead->reservation_end_position <= consist->lookahead->current_position + 24) {
				TryLongReserveChooseTrainTrackFromReservationEnd(consist, true);
			} else if (consist->tick_counter % _settings_game.pf.path_backoff_interval == 0) {
				CheckNextTrainTile(v);
			}
		}
	}

	if (direction_changed) {
		first->tcache.cached_max_curve_speed = first->GetCurveSpeedLimit();
		/* Only the chain head was updated; re-broadcast the consist-level
		 * caches or the other vehicles keep stale copies, which backwards
		 * driving / mid-chain primaries read to compute their speed limit. */
		first->BroadcastConsistCaches();
	}

	/* Count the runout from the newly published position, after all cars have moved. */
	if (buried_waypoint != StationID::Invalid()) {
		const int length = IsDiagonalTrackdir(buried_waypoint_direction) ? TILE_SIZE : TILE_SIZE / 2;
		const int remaining = std::clamp(length - GetBuriedPieceProgress(consist->GetMovingFront(), buried_waypoint_direction), 1, length);
		if (HandleRailWaypointEntry(consist, buried_waypoint, remaining)) return true;
		/* Probe on entry without stopping the train short of its braking target. */
		if (TrainShouldStopAtCoupleCheckpoint(consist, buried_waypoint)) {
			TrainShouldWaitForCoupleAtCheckpoint(consist, nullptr, buried_waypoint, false);
		}
	}
	/* Arrival can change the vehicle chain. Move its tail before changing it. */
	if (buried_arrival != StationID::Invalid()) TrainEnterStation(consist, buried_arrival);
	return true;

invalid_rail:
	/* We've reached end of line?? */
	if (prev != nullptr) return true; //FatalError("Disconnecting train");

reverse_train_direction:
	if (old_trackbits != TrackBits{0xFF} && (v->track ^ old_trackbits) & TRACK_BIT_WORMHOLE) {
		/* Entering/exiting wormhole failed/aborted, back out changes to vehicle direction and track */
		v->track = old_trackbits;
		v->direction = old_direction;
		v->gv_flags = old_gv_flags;
		if (!(v->track & TRACK_BIT_WORMHOLE)) v->z_pos = GetSlopePixelZ(v->x_pos, v->y_pos, true);
	}
	if (reverse) {
		consist->wait_counter = 0;
		consist->cur_speed = 0;
		consist->subspeed = 0;
		ReverseTrainDirection(consist);
	}

	return false;
}

static void SetSignalledBridgeTunnelGreenIfClear(TileIndex tile, TileIndex end)
{
	if (TunnelBridgeIsFree(tile, end, nullptr, TBIFM_ACROSS_ONLY).Succeeded()) {
		auto process_tile = [&](TileIndex t) {
			if (IsTunnelBridgeSignalSimulationEntrance(t)) {
				if (IsBridge(t)) {
					SetAllBridgeEntranceSimulatedSignalsGreen(t);
					MarkBridgeDirty(tile, end, VMDF_NOT_MAP_MODE);
				}
				SetTunnelBridgeEntranceSignalGreen(t);
			}
		};
		process_tile(tile);
		process_tile(end);
	}
}

static bool IsRailStationPlatformOccupied(RailPlatformPosition origin)
{
	for (auto direction : {origin, origin.Reverse()}) {
		for (auto p = direction; p.IsContinuationOf(direction); p = p.Next()) {
			for (const Train *u : VehiclesOnTile<VehicleType::Train>(p.tile)) {
				if (IsTrainInUndergroundLayer(u)) continue;
				if (HasBit(u->track, p.GetTrack())) return true;
			}
		}
	}
	return false;
}

/**
 * Whether a train other than \a v stands on the platform \a tile belongs to.
 *
 * Same walk as IsRailStationPlatformOccupied(), but it ignores \a v's own
 * consist, carried (hidden) vehicles and wrecks, so a leaving train does not
 * see itself as occupying the platform it is leaving.
 */
static bool IsRailStationPlatformOccupiedByOther(const Train *v, TileIndex tile)
{
	TileIndexDiff delta = TileOffsByAxis(GetRailStationAxis(tile));
	const VehicleID self = v->Primary()->index;

	auto occupied = [&](TileIndex t) {
		for (const Train *u : VehiclesOnTile<VehicleType::Train>(t)) {
			if (IsTrainInUndergroundLayer(u)) continue;
			if (u->vehstatus.Test(VehState::Crashed)) continue;
			if (u->vehstatus.Test(VehState::Hidden)) continue;
			if (u->Primary()->index == self) continue;
			return true;
		}
		return false;
	};

	for (TileIndex t = tile; IsCompatibleTrainStationTile(t, tile); t -= delta) {
		if (occupied(t)) return true;
	}
	for (TileIndex t = tile + delta; IsCompatibleTrainStationTile(t, tile); t += delta) {
		if (occupied(t)) return true;
	}

	return false;
}

/** Clear references in the surviving physical chain before deleting one part. */
void Train::ClearReferencesToRemovedPart(Train *head, const Train *removed)
{
	if (head == nullptr || removed == nullptr) return;
	Vehicle::ClearUnitMainOfChain(head, removed);
	for (Train *u = head; u != nullptr; u = u->Next()) {
		if (u->Primary() == removed) {
			u->SetPrimary(head);
			/* The surviving wreck uses a safe anchor, not a new counted identity. */
			u->ClearFrontEngine();
			u->ClearFrontWagon();
		}
		/* Keep the surviving half's role for engine counts and saved wreckage. */
		if (u->other_multiheaded_part == removed) u->other_multiheaded_part = nullptr;
	}
}

/**
 * Deletes/Clears the last wagon of a crashed train. It takes the engine of the
 * train, then goes to the last wagon and deletes that. Each call to this function
 * will remove the last wagon of a crashed train. If this wagon was on a crossing,
 * or inside a tunnel/bridge, recalculate the signals as they might need updating
 * @param v the Vehicle of which last wagon is to be removed
 */
static void DeleteLastWagon(Train *v)
{
	Train *first = v->First();
	const VehicleID old_primary = first->Primary() != nullptr ? first->Primary()->index : first->index;

	/* Go to the last wagon and delete the link pointing there
	 * new_last is then the one-before-last wagon, and v the last
	 * one which will physically be removed */
	Train *new_last = v;
	for (; v->Next() != nullptr; v = v->Next()) new_last = v;
	new_last->SetNext(nullptr);

	/* The primary can sit in the middle of the physical chain. Once cleanup
	 * reaches it, the remaining wreckage must not retain pointers to the
	 * primary vehicle that is about to be freed. The wreck no longer needs a
	 * logical identity, so use its surviving physical head as a safe anchor. */
	bool deleting_primary = first != v && first->Primary() == v;
	if (first != v) Train::ClearReferencesToRemovedPart(first, v);

	if (first != v) {
		/* Recalculate cached train properties while a valid logical carrier is
		 * still part of the remaining wreckage. */
		if (!deleting_primary && first->Primary()->IsPrimaryVehicle()) first->ConsistChanged(CCF_ARRANGE);
		PassengerSeatInventory::InvalidateVehicle(first->index);
		if (first->Primary() != nullptr) PassengerSeatInventory::InvalidateVehicle(first->Primary()->index);
		/* Update the depot window in case a part of the consist is in a depot.
		 * If v == first, then it is updated in PreDestructor(). */

		if (first->track == TRACK_BIT_DEPOT) {
			SetWindowDirty(WindowClass::VehicleDepot, VehicleDepotWindowNumber(first));
		}
		if (v->track == TRACK_BIT_DEPOT) {
			SetWindowDirty(WindowClass::VehicleDepot, VehicleDepotWindowNumber(v));
		}
		v->last_station_visited = first->last_station_visited; // for PreDestructor
	}

	PassengerSeatInventory::InvalidateVehicle(old_primary);
	PassengerSeatInventory::InvalidateVehicle(v->index);

	/* 'v' shouldn't be accessed after it has been deleted */
	const TrackBits orig_trackbits = v->track;
	const TrackBits trackbits = GetPhysicalTrainReservationTrack(v);
	const TileIndex tile = v->tile;
	const Owner owner = v->owner;
	const Train *remaining_wreck = first == v ? nullptr : first;
	const bool across_unsignalled = IsRailTunnelBridgeTile(tile) && !IsTunnelBridgeWithSignalSimulation(tile) &&
			((orig_trackbits & TRACK_BIT_WORMHOLE) || (trackbits & GetAcrossTunnelBridgeTrackBits(tile)));

	delete v;
	v = nullptr; // make sure nobody will try to read 'v' anymore

	const Track track = trackbits == TRACK_BIT_NONE ? INVALID_TRACK : TrackBitsToTrack(trackbits);
	if (across_unsignalled) {
		/* Never unreserve just this end: another part can still be in the
		 * crossing, indexed at either portal. */
		if (TryClearUnsignalledRailTunnelBridgeReservationAfterWreck(tile, remaining_wreck)) {
			UpdateSignalsOnSegment(GetOtherTunnelBridgeEnd(tile), DiagDirection::Invalid, owner);
		}
	} else if (HasReservedTracks(tile, trackbits)) {
		UnreserveRailTrack(tile, track);

		/* If there are still crashed vehicles on the tile, give the track reservation to them */
		TrackBits remaining_trackbits = TRACK_BIT_NONE;
		for (const Train *u : VehiclesOnTile<VehicleType::Train>(tile)) {
			if (IsTrainInUndergroundLayer(u)) continue;
			if (!u->vehstatus.Test(VehState::Crashed)) continue;
			remaining_trackbits |= GetPhysicalTrainReservationTrack(u);
		}

		/* It is important that these two are the first in the loop, as reservation cannot deal with every trackbit combination */
		dbg_assert(TRACK_BEGIN == TRACK_X && TRACK_Y == TRACK_BEGIN + 1);
		for (Track t : SetTrackBitIterator(remaining_trackbits)) TryReserveRailTrack(tile, t);
	}

	/* check if the wagon was on a road/rail-crossing */
	if (IsLevelCrossingTile(tile)) UpdateLevelCrossing(tile);

	if (IsRailStationTile(tile) && IsValidTrack(track) && HasBit(GetRailStationPlatformBits(tile), track)) {
		const RailPlatformPosition position{tile, TrackToTrackdir(track)};
		bool occupied = IsRailStationPlatformOccupied(position);
		SetRailStationPlatformReservation(tile, position.td, occupied);
		SetRailStationPlatformReservation(tile, position.Reverse().td, occupied);
	}

	/* Update signals */
	if (IsTunnelBridgeWithSignalSimulation(tile)) {
		TileIndex end = GetOtherTunnelBridgeEnd(tile);
		UpdateSignalsOnSegment(end, DiagDirection::Invalid, owner);
		SetSignalledBridgeTunnelGreenIfClear(tile, end);
	}
	if ((orig_trackbits & TRACK_BIT_WORMHOLE) || IsRailDepotTile(tile)) {
		UpdateSignalsOnSegment(tile, DiagDirection::Invalid, owner);
	} else if (IsValidTrack(track)) {
		SetSignalsOnBothDir(tile, track, owner);
	}
}

/**
 * Rotate all vehicles of a (crashed) train chain randomly to animate the crash.
 * @param v First crashed vehicle.
 */
static void ChangeTrainDirRandomly(Train *v)
{
	static const DirDiff delta[] = {
		DirDiff::Left45, DirDiff::Same, DirDiff::Same, DirDiff::Right45
	};

	do {
		/* We don't need to twist around vehicles if they're not visible */
		if (!v->vehstatus.Test(VehState::Hidden)) {
			v->direction = ChangeDir(v->direction, delta[GB(Random(), 0, 2)]);
			/* Refrain from updating the z position of the vehicle when on
			 * a bridge, because UpdateInclination() will put the vehicle under
			 * the bridge in that case */
			if (!(v->track & TRACK_BIT_WORMHOLE)) {
				v->UpdatePosition();
				v->UpdateInclination(false, true);
			} else {
				v->UpdateViewport(false, true);
			}
		}
	} while ((v = v->Next()) != nullptr);
}

/**
 * Handle a crashed train.
 * @param v First train vehicle.
 * @return %Vehicle chain still exists.
 */
static bool HandleCrashedTrain(Train *v)
{
	int state = ++v->crash_anim_pos;

	if (state == 4 && !v->vehstatus.Test(VehState::Hidden)) {
		CreateEffectVehicleRel(v, 4, 4, 8, EV_EXPLOSION_LARGE);
	}

	uint32_t r;
	if (state <= 200 && Chance16R(1, 7, r)) {
		int index = (r * 10 >> 16);

		Vehicle *u = v;
		do {
			if (--index < 0) {
				r = Random();

				CreateEffectVehicleRel(u,
					GB(r,  8, 3) + 2,
					GB(r, 16, 3) + 2,
					GB(r,  0, 3) + 5,
					EV_EXPLOSION_SMALL);
				break;
			}
		} while ((u = u->Next()) != nullptr);
	}

	if (state <= 240 && !(v->tick_counter & 3)) ChangeTrainDirRandomly(v);

	if (state >= 4440 && !(v->tick_counter & 0x1F)) {
		bool ret = v->Next() != nullptr;
		DeleteLastWagon(v);
		return ret;
	}

	return true;
}

/**
 * Train is approaching line end, slow down and possibly reverse
 *
 * @param moving_front moving front vehicle
 * @param signal not line end, just a red signal
 * @param reverse Set to false to not execute the vehicle reversing. This does not change any other logic.
 * @return true iff we did NOT have to reverse
 */
static bool TrainApproachingLineEnd(Train *moving_front, bool signal, bool reverse)
{
	/* Calc position within the current tile */
	uint x = moving_front->x_pos & 0xF;
	uint y = moving_front->y_pos & 0xF;

	Direction vdir = moving_front->GetMovingDirection();

	/* for diagonal directions, 'x' will be 0..15 -
	 * for other directions, it will be 1, 3, 5, ..., 15 */
	switch (vdir) {
		case Direction::N : x = ~x + ~y + 25; break;
		case Direction::NW: x = y;            [[fallthrough]];
		case Direction::NE: x = ~x + 16;      break;
		case Direction::E : x = ~x + y + 9;   break;
		case Direction::SE: x = y;            break;
		case Direction::S : x = x + y - 7;    break;
		case Direction::W : x = ~y + x + 9;   break;
		default: break;
	}

	Train *consist = moving_front->Primary();

	/* Do not reverse when approaching red signal. Make sure the vehicle's front
	 * does not cross the tile boundary when we do reverse, but as the vehicle's
	 * location is based on their center, use half a vehicle's length as offset.
	 * Multiply the half-length by two for straight directions to compensate that
	 * we only get odd x offsets there. */
	uint8_t rounding = moving_front->IsDrivingBackwards() ? 0 : 1;
	if (!signal && x + (moving_front->gcache.cached_veh_length + rounding) / 2 * (IsDiagonalDirection(vdir) ? 1 : 2) >= TILE_SIZE) {
		/* we are too near the tile end, reverse now */
		consist->cur_speed = 0;
		if (reverse) ReverseTrainDirection(consist);
		return false;
	}

	/* slow down */
	consist->vehstatus.Set(VehState::TrainSlowing);
	uint16_t break_speed = _breakdown_speeds[x & 0xF];
	if (break_speed < consist->cur_speed) consist->cur_speed = break_speed;

	return true;
}


/**
 * Determines whether train would like to leave the tile.
 * @param moving_front The moving front vehicle of the train.
 * @return true iff vehicle is NOT entering or inside a depot or tunnel/bridge.
 */
static bool TrainCanLeaveTile(const Train *moving_front)
{
	/* Exit if inside a tunnel/bridge or a depot */
	if (moving_front->track & TRACK_BIT_WORMHOLE || moving_front->track == TRACK_BIT_DEPOT) return false;

	TileIndex tile = moving_front->tile;

	/* entering a tunnel/bridge? */
	if (IsTileType(tile, TileType::TunnelBridge)) {
		DiagDirection dir = GetTunnelBridgeDirection(tile);
		Direction moving_direction = moving_front->GetMovingDirection();
		if (DiagDirToDir(dir) == moving_direction) return false;
		if (IsRailCustomBridgeHeadTile(tile) && VehicleExitDir(moving_direction, moving_front->track) == dir) {
			if (_settings_game.pf.forbid_90_deg && GetTunnelBridgeLength(tile, GetOtherTunnelBridgeEnd(tile)) == 0) {
				/* Check for 90 degree turn on zero-length bridge span */
				if (!(GetCustomBridgeHeadTrackBits(tile) & ~TrackCrossesTracks(FindFirstTrack(moving_front->track)))) return true;
			}
			return false;
		}
	}

	/* entering a depot? */
	if (IsRailDepotTile(tile)) {
		DiagDirection dir = ReverseDiagDir(GetRailDepotDirection(tile));
		if (DiagDirToDir(dir) == moving_front->GetMovingDirection()) return false;
	}

	return true;
}


/**
 * Determines whether train is approaching a rail-road crossing
 *   (thus making it barred)
 * @param moving_front moving front of train
 * @return TileIndex of crossing the train is approaching, else INVALID_TILE
 * @pre v in non-crashed front engine
 */
static TileIndex TrainApproachingCrossingTile(const Train *moving_front)
{
	dbg_assert(moving_front->IsMovingFront());
	dbg_assert(!moving_front->vehstatus.Test(VehState::Crashed));

	if (!TrainCanLeaveTile(moving_front)) return INVALID_TILE;

	DiagDirection dir = VehicleExitDir(moving_front->GetMovingDirection(), moving_front->track);
	TileIndex tile = moving_front->tile + TileOffsByDiagDir(dir);

	/* not a crossing || wrong axis || unusable rail (wrong type or owner) */
	if (!IsLevelCrossingTile(tile) || DiagDirToAxis(dir) == GetCrossingRoadAxis(tile) ||
			!CheckCompatibleRail(moving_front->Primary(), tile, dir, true)) {
		return INVALID_TILE;
	}

	return tile;
}

/** A leading train can clear the far signal between the periodic check and
 * the last pixel. Reuse the usual path request on an unambiguous approach.
 * Only a passive tail-clearance marker may accompany the signal. */
static bool RetryClassicPbsApproach(Train *front, TileIndex tile, TrackdirBits reachable)
{
	Train *consist = front->Primary();
	if (_settings_game.vehicle.train_braking_model != TBM_ORIGINAL || _settings_game.pf.path_backoff_interval == 255 ||
			consist->cur_speed == 0 || consist->force_proceed != TFP_NONE || consist->vehstatus.Test(VehState::Stopped) ||
			consist->flags.Any({VehicleRailFlag::Reversing, VehicleRailFlag::Stuck, VehicleRailFlag::WaitingRestriction}) ||
			!IsPlainRailTile(front->tile) || !IsPlainRailTile(tile) || KillFirstBit(reachable) != TRACKDIR_BIT_NONE) return false;

	const Trackdir td = FindFirstTrackdir(reachable);
	const Track track = TrackdirToTrack(td);
	if (GetTrackBits(tile) != TrackToTrackBits(track) || !HasPbsSignalOnTrackdir(tile, td) ||
			HasSignalOnTrackdir(tile, ReverseTrackdir(td)) || IsNoEntrySignal(tile, track) ||
			GetReservedTrackbits(tile) != TRACK_BIT_NONE || !HasReservedTracks(front->tile, front->track) ||
			GetTrainForReservation(front->tile, FindFirstTrack(front->track)) != consist) return false;
	if (IsRestrictedSignal(tile)) {
		const auto *program = GetExistingTraceRestrictProgram(tile, track);
		if (program == nullptr || program->items.size() != 1 ||
				TraceRestrictInstructionItem(program->items.front().base()).GetType() != TRIT_AUTO_YIELD_CLEAR) return false;
	}

	CheckNextTrainTile(front);
	return GetSignalStateByTrackdir(tile, td) == SignalState::Green && HasReservedTracks(tile, TrackToTrackBits(track)) &&
			GetTrainForReservation(tile, track) == consist;
}

/**
 * Checks for line end. Also, bars crossing at next tile if needed
 *
 * @param moving_front moving vehicle front we are checking
 * @param reverse Set to false to not execute the vehicle reversing. This does not change any other logic.
 * @param retry_pbs Try once before the movement loop, not again for each pixel.
 * @return true iff we did NOT have to reverse
 */
static bool TrainCheckIfLineEnds(Train *moving_front, bool reverse, bool retry_pbs)
{
	/* First, handle broken down train */

	Train *consist = moving_front->Primary();
	if (consist->flags.Test(VehicleRailFlag::BreakdownBraking)) {
		consist->vehstatus.Set(VehState::TrainSlowing);
	} else {
		consist->vehstatus.Reset(VehState::TrainSlowing);
	}

	if (!GetExtraplanarReservations().Claims().empty()) {
		const auto it = GetExtraplanarReservations().Claims().find(consist->index);
		if (it != GetExtraplanarReservations().Claims().end()) {
			if (IsTrainOnBuriedRail(moving_front)) return true;
			const Trackdir td = moving_front->GetVehicleTrackdir();
			if (moving_front->track != TRACK_BIT_DEPOT && IsValidTrackdir(td)) {
				const TileIndex mouth = GetUndergroundApproach(moving_front->tile, td);
				const auto &claim = it->second;
				if (mouth != INVALID_TILE && std::any_of(claim.route.begin() + claim.first, claim.route.begin() + claim.end, [&](const auto &step) {
					return MatchesBuriedEntrance(step, mouth, td);
				})) return true;
			}
		}
	}
	if (!TrainCanLeaveTile(moving_front)) return true;

	/* Determine the non-diagonal direction in which we will exit this tile */
	DiagDirection dir = VehicleExitDir(moving_front->GetMovingDirection(), moving_front->track);
	/* Calculate next tile */
	TileIndex tile = moving_front->tile + TileOffsByDiagDir(dir);

	/* An independent portal has no surface track bits. Treat a bookable
	 * entrance as a signal boundary, so the train retries rather than
	 * reversing at what looks like an end of rail. */
	if (HasAnyExtraplanarPortals() && HasExtraplanarPortal(tile) &&
			FindExtraplanarPortalApproach(moving_front->tile, moving_front->GetVehicleTrackdir()) == tile &&
			CanUseExtraplanarEntrance(consist, tile)) {
		if ((consist->tick_counter & 15) == 0) {
			if (TryPathReserve(consist)) return true;
			/* A portal that cannot lead anywhere for this order is a dead
			 * end, not a temporary signal wait. Reverse like any other line
			 * end instead of holding in front of the mouth forever. */
			if (IsStuckAtUnreachableBuriedEntrance(consist)) {
				return TrainApproachingLineEnd(moving_front, false, reverse);
			}
		}
		DebugBuriedPortalWait(moving_front, "entry-reservation", tile, moving_front->tile, moving_front->GetVehicleTrackdir());
		return TrainApproachingLineEnd(moving_front, true, false);
	}

	/* Determine the track status on the next tile */
	TrackStatus ts = GetTileTrackStatus(tile, TransportType::Rail, RoadTramType::Invalid, ReverseDiagDir(dir));
	TrackdirBits reachable_trackdirs = DiagdirReachesTrackdirs(dir);

	TrackdirBits trackdirbits = ts.trackdirs & reachable_trackdirs;
	TrackdirBits red_signals = ts.signals & reachable_trackdirs;

	/* We are sure the train is not entering a depot, it is detected above */

	/* mask unreachable track bits if we are forbidden to do 90deg turns */
	TrackBits bits = TrackdirBitsToTrackBits(trackdirbits);
	const TrackBits crossing = TrackCrossesTracks(FindFirstTrack(moving_front->track));
	if ((bits & crossing) != TRACK_BIT_NONE && Rail90DegTurnDisallowedTilesFromDiagDir(moving_front->tile, tile, dir, _settings_game.pf.forbid_90_deg)) {
		bits &= ~crossing;
	}

	/* no suitable trackbits at all || unusable rail (wrong type or owner) || impassable depot */
	if (bits == TRACK_BIT_NONE || !CheckCompatibleRail(consist, tile, dir, true) || IsRailDepotImpassableForTrain(consist, tile)) {
		return TrainApproachingLineEnd(moving_front, false, reverse);
	}

	/* approaching red signal */
	if ((trackdirbits & red_signals) != 0) {
		if (retry_pbs && RetryClassicPbsApproach(moving_front, tile, trackdirbits)) return true;
		return TrainApproachingLineEnd(moving_front, true, reverse);
	}

	/* approaching a rail/road crossing? then make it red */
	if (IsLevelCrossingTile(tile)) MaybeBarCrossingWithSound(tile);

	if (IsTunnelBridgeSignalSimulationEntranceTile(tile) && IsBridgeEntranceRedForTrain(consist, tile)) {
		return TrainApproachingLineEnd(moving_front, true, reverse);
	}

	return true;
}

/* Calculate the summed up value of all parts of a train */
Money Train::CalculateCurrentOverallValue() const
{
	Money ovr_value = 0;
	const Train *v = this;
	do {
		ovr_value += v->value;
	} while ((v = v->GetNextVehicle()) != nullptr);
	return ovr_value;
}

/**
 * Per-tick handler of each front engine.
 * @param consist The front engine we are working with.
 * @param mode Set to \c True if we want the train to keep existing, \c False if we want to consider deleting it (it has been crashed).
 * @return \c true if we want the train to keep existing, \c False if we want to delete it (it has been crashed).
 */
/** A simulated block signal can stop a train between two tiles. Do not start
 * accelerating again while the very same movement is still blocked.
 * @param layered_hold Set when the hold is a surface step blocked by a buried
 *        claim rather than a native structure signal.
 * @return Whether the train is currently held by one of those checks. */
static bool StillWaitingAtStructureSignal(Train *consist, bool *layered_hold = nullptr)
{
	if (consist->cur_speed != 0 || !consist->UsingRealisticBraking() || consist->force_proceed != TFP_NONE) return false;
	Train *front = consist->GetMovingFront();
	if (front->track == TRACK_BIT_DEPOT || IsTrainOnBuriedRail(front)) return false;
	const auto gp = GetNewVehiclePos(front);
	if (gp.new_tile == TileVirtXY(front->x_pos, front->y_pos)) return false;
	if (front->track != TRACK_BIT_WORMHOLE) {
		if (!GetExtraplanarReservations().Claims().empty() && AllLayeredSurfaceStepsBlocked(consist, gp.old_tile, gp.new_tile)) {
			if (layered_hold != nullptr) *layered_hold = true;
			return true;
		}
		if (!IsTunnelBridgeSignalSimulationEntranceTile(gp.new_tile)) return false;
		/* A custom head may also carry an independent side track. */
		const auto dir = DiagdirBetweenTiles(gp.old_tile, gp.new_tile);
		const auto bits = TrackdirBitsToTrackBits(GetTileTrackdirBits(gp.new_tile, TransportType::Rail, 0) & DiagdirReachesTrackdirs(dir));
		return bits != TRACK_BIT_NONE && (bits & ~GetAcrossTunnelBridgeTrackBits(gp.new_tile)) == 0 &&
				dir == GetTunnelBridgeDirection(gp.new_tile) && IsBridgeEntranceRedForTrain(consist, gp.new_tile);
	}
	if (!IsRailTunnelBridgeTile(front->tile) || !IsTunnelBridgeWithSignalSimulation(front->tile)) return false;
	if (gp.new_tile == GetOtherTunnelBridgeEnd(front->tile)) {
		if (std::abs(GetSlopePixelZ(gp.x, gp.y, true) - front->z_pos) > 2) return false;
		/* The normal exit check also renews the native reservation. */
		return CheckTrainStayInWormHole(front, gp.new_tile);
	}
	if (!consist->lookahead || consist->lookahead->current_position < consist->lookahead->reservation_end_position) return false;
	const uint remaining = front->tunnel_bridge_tile_ctr;
	const uint spacing = remaining == 0 ? GetTunnelBridgeSignalSimulationSpacing(front->tile) : remaining;
	return IsTooCloseBehindTrain(front, gp.new_tile, TILE_SIZE * spacing, remaining == 0);
}

/**
 * Whether a stopped train is waiting at or inside a native tunnel/bridge with
 * simulated signals. Those structures hold the train themselves; the Stuck
 * retry must not lock it there, because TryPathReserve cannot reserve from
 * inside a wormhole and would keep returning no reservation.
 */
static bool IsNativeStructureSignalWait(const Train *consist)
{
	/* Only hand a stale PBS wait back to native movement. A restriction,
	 * reversal or coupling wait must still use its own retry path. */
	if (consist->cur_speed != 0 || consist->force_proceed != TFP_NONE ||
			consist->flags.Any({VehicleRailFlag::WaitingRestriction, VehicleRailFlag::Reversing, VehicleRailFlag::SameDirDecouplePending}) ||
			IsHoldingForCouple(consist)) return false;
	const Train *front = consist->GetMovingFront();
	if (front->track == TRACK_BIT_DEPOT || IsTrainOnBuriedRail(front)) return false;
	if (front->track == TRACK_BIT_WORMHOLE) {
		const TileIndex virtual_tile = TileVirtXY(front->x_pos, front->y_pos);
		if (GetBridgePlatform(virtual_tile) != nullptr || GetBridgeWaypoint(virtual_tile) != nullptr) return false;
		if (!IsRailTunnelBridgeTile(front->tile) || !IsTunnelBridgeWithSignalSimulation(front->tile)) return false;
		/* A booked horizon at a simulated block boundary still needs the
		 * normal PBS retry and a fresh check of the train ahead. */
		if (front->tunnel_bridge_tile_ctr == 0 && consist->UsingRealisticBraking() && consist->lookahead &&
				consist->lookahead->reservation_end_tile == front->tile && IsTunnelBridgeSignalSimulationEntranceOnly(front->tile)) {
			const TileIndex next = GetNewVehiclePos(front).new_tile;
			if (next != virtual_tile && next != GetOtherTunnelBridgeEnd(front->tile) &&
					IsTunnelBridgeMiddleSignalPosition(front->tile, DistanceManhattan(front->tile, next))) return false;
		}
		return true;
	}
	if (!consist->UsingRealisticBraking()) return false;
	const auto gp = GetNewVehiclePos(front);
	if (gp.new_tile == TileVirtXY(front->x_pos, front->y_pos) || !IsTunnelBridgeSignalSimulationEntranceTile(gp.new_tile)) return false;
	if (GetBridgePlatformByRamp(gp.new_tile) != nullptr || GetBridgeWaypointByRamp(gp.new_tile) != nullptr) return false;
	const auto dir = DiagdirBetweenTiles(gp.old_tile, gp.new_tile);
	const auto bits = TrackdirBitsToTrackBits(GetTileTrackdirBits(gp.new_tile, TransportType::Rail, 0) & DiagdirReachesTrackdirs(dir));
	return bits != TRACK_BIT_NONE && (bits & ~GetAcrossTunnelBridgeTrackBits(gp.new_tile)) == 0 &&
			dir == GetTunnelBridgeDirection(gp.new_tile) && IsBridgeEntranceRedForTrain(consist, gp.new_tile);
}

/** Recheck the next simulated block, without treating it as a reservation past the exit. */
static bool CanResumeInsideSimulatedBlock(Train *consist)
{
	Train *front = consist->GetMovingFront();
	const auto *ahead = consist->lookahead.get();
	if (front->track != TRACK_BIT_WORMHOLE || front->tunnel_bridge_tile_ctr != 0 || !consist->UsingRealisticBraking() ||
			consist->cur_speed != 0 || consist->force_proceed != TFP_NONE || !consist->flags.Test(VehicleRailFlag::Stuck) ||
			consist->flags.Test(VehicleRailFlag::WaitingRestriction) || consist->flags.Test(VehicleRailFlag::Reversing) ||
			consist->flags.Test(VehicleRailFlag::SameDirDecouplePending) || IsHoldingForCouple(consist)) return false;
	const TileIndex entrance = front->tile;
	if (ahead == nullptr || ahead->reservation_end_tile != entrance ||
			!IsTunnelBridgeSignalSimulationEntranceTile(entrance) || !IsTunnelBridgeSignalSimulationEntranceOnly(entrance) ||
			ahead->reservation_end_trackdir != GetTunnelBridgeEntranceTrackdir(entrance) ||
			front->GetMovingDirection() != DiagDirToDir(GetTunnelBridgeDirection(entrance))) return false;

	const TileIndex exit = GetOtherTunnelBridgeEnd(entrance);
	const TileIndex next = GetNewVehiclePos(front).new_tile;
	if (next == exit || next == TileVirtXY(front->x_pos, front->y_pos)) return false;
	const uint offset = DistanceManhattan(entrance, next);
	const uint spacing = GetTunnelBridgeSignalSimulationSpacing(entrance);
	if (offset == 0 || spacing == 0 || offset % spacing != 0 || offset >= DistanceManhattan(entrance, exit) ||
			!IsTunnelBridgeMiddleSignalPosition(entrance, offset)) return false;

	if (ahead->flags.Test(TrainReservationLookAheadFlag::TunnelBridgeExitFree)) {
		return ahead->reservation_end_position > ahead->current_position && ahead->lookahead_end_position > ahead->current_position &&
				!HasAcrossTunnelBridgeReservation(exit) && GetAvailableFreeTilesInSignalledTunnelBridge(entrance, exit, next) == INT_MAX;
	}

	/* The PBS retry skips extension while the horizon is inside the structure.
	 * Use the movement check to refresh it, including skipped platform signals.
	 * Only an actual intermediate signal can bound this shorter movement. */
	const uint distance = GetStructureSignalCheckDistance(front, next, spacing * TILE_SIZE);
	const uint boundary = offset + distance / TILE_SIZE;
	if (boundary >= DistanceManhattan(entrance, exit) || !IsTunnelBridgeMiddleSignalPosition(entrance, boundary) ||
			!LookaheadWithinCurrentTunnelBridge(consist) || IsTooCloseBehindTrain(front, next, spacing * TILE_SIZE, true)) return false;
	ahead = consist->lookahead.get();
	return ahead != nullptr && ahead->reservation_end_tile == entrance &&
			ahead->tunnel_bridge_reserved_tiles >= static_cast<int>(boundary - 1) &&
			ahead->reservation_end_position > ahead->current_position && ahead->lookahead_end_position > ahead->current_position;
}

/** A stopped nose one movement step from the mouth must have an entry before accelerating. */
static bool StillWaitingAtBuriedEntrance(Train *consist)
{
	if (consist->cur_speed != 0 || !HasAnyExtraplanarPortals()) return false;
	Train *front = consist->GetMovingFront();
	if (IsTrainOnExtraplanarRail(front) || front->track == TRACK_BIT_DEPOT) return false;
	const Trackdir td = front->GetVehicleTrackdir();
	if (!IsValidTrackdir(td)) return false;
	const auto gp = GetNewVehiclePos(front);
	if (gp.old_tile == gp.new_tile || !HasExtraplanarPortal(gp.new_tile) ||
			FindExtraplanarPortalApproach(gp.old_tile, td) != gp.new_tile || !CanUseExtraplanarEntrance(consist, gp.new_tile)) return false;
	const bool retry = consist->tick_counter % RESERVATION_RETRY_TICKS == 0;
	if (!CanAdvanceIntoBuriedEntrance(consist, gp.old_tile, gp.new_tile, td, retry)) {
		/* A mouth that cannot lead to this order is a dead end, not a
		 * temporarily occupied block. Reverse like any other line end. */
		if (retry && IsStuckAtUnreachableBuriedEntrance(consist)) {
			ReverseTrainDirection(consist);
			return true;
		}
		DebugBuriedPortalWait(front, "entry-reservation", gp.new_tile, gp.old_tile, td);
		return true;
	}
	/* The passage is booked for it now. So it does not wait any more: else only the retry of a waiting train could take that mark away again,
	 * and that one asks for a way behind the end of the booked one. If that ends at the next passage, the train would stand here for good. */
	if (consist->flags.Test(VehicleRailFlag::Stuck) && GetExtraplanarReservations().Claims().contains(consist->index)) {
		consist->flags.Reset({VehicleRailFlag::Stuck, VehicleRailFlag::WaitingRestriction});
		consist->wait_counter = 0;
		SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
	}
	return false;
}

static bool ArriveAtStoppedLayeredWaypoint(Train *consist)
{
	if (consist->cur_speed != 0 || !consist->current_order.IsType(OT_GOTO_WAYPOINT) ||
			consist->current_order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) return false;

	const Train *front = consist->GetMovingFront();
	if ((!IsTrainOnBuriedRail(front) && GetTrainBridgeWaypoint(front) == nullptr) || LayeredStationStopDistance(front).value_or(1) > 0) return false;

	/* The train may already be at the stop when an order is selected. The
	 * movement callback cannot run with a zero speed limit there. */
	TrainEnterStation(consist, consist->current_order.GetDestination().ToStationID());
	return true;
}

/** Find the far end of a connected, collinear chain of buried workshops behind this one. */
static const Depot *GetBehindBuriedRailDepot(const Train &train, const Depot &depot)
{
	const auto *rail_ptr = GetExtraplanarRailPieceExact(depot.buried_level, depot.xy);
	if (rail_ptr == nullptr || !rail_ptr->IsDepot()) return nullptr;
	const auto &rail = *rail_ptr;
	if (rail.depot_facing >= DiagDirection::End || rail.portal_mouth || rail.uphill != DiagDirection::Invalid ||
			rail.signals != 0 || rail.facility != UINT16_MAX ||
			rail.bits != TrackToTrackBits(DiagDirToDiagTrack(rail.depot_facing))) return nullptr;
	const RailTypes compatible = train.GetIndirectCompatibleRailTypes();
	const DiagDirection depot_dir = rail.depot_facing;
	const DiagDirection behind_dir = ReverseDiagDir(depot_dir);
	TileIndex behind_tile = depot.xy;
	uint skipped = 0;
	while (true) {
		const TileIndex tile = AddTileIndexDiffCWrap(behind_tile, TileIndexDiffCByDiagDir(behind_dir));
		if (tile == INVALID_TILE || tile == depot.xy) break;
		const auto *next = FindBuriedRailDepot(tile, depot.buried_level);
		if (next == nullptr) break;
		const auto *next_rail_ptr = GetExtraplanarRailPieceExact(depot.buried_level, tile);
		if (next_rail_ptr == nullptr) break;
		const auto &next_rail = *next_rail_ptr;
		if (next_rail.depot_facing >= DiagDirection::End || next_rail.portal_mouth || next_rail.uphill != DiagDirection::Invalid ||
				next_rail.signals != 0 || next_rail.facility != UINT16_MAX ||
				next_rail.bits != TrackToTrackBits(DiagDirToDiagTrack(next_rail.depot_facing))) break;
		if (next_rail.depot_facing != depot_dir && next_rail.depot_facing != behind_dir) break;
		const RailType type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(next_rail.label));
		if (type == INVALID_RAILTYPE || !compatible.Test(type) ||
				!IsInfraUsageAllowed(VehicleType::Train, train.owner, Owner{next_rail.owner})) break;
		behind_tile = tile;
		++skipped;
	}
	if (skipped == 0) return nullptr;
	const auto *behind_rail = GetExtraplanarRailPieceExact(depot.buried_level, behind_tile);
	if (behind_rail == nullptr || behind_rail->depot_facing != behind_dir) return nullptr;
	const auto *behind = FindBuriedRailDepot(behind_tile, depot.buried_level);
	return behind != nullptr && behind != &depot ? behind : nullptr;
}

/** Move a fully sheltered consist to the far end of its through-depot chain. */
static void MoveShelteredTrainToBuriedDepot(Train &train, const Depot &from, const Depot &to)
{
	const auto *rail_ptr = GetExtraplanarRailPieceExact(to.buried_level, to.xy);
	assert(rail_ptr != nullptr);
	const auto &rail = *rail_ptr;
	const Direction base_direction = DiagDirToDir(rail.depot_facing);
	const bool preserve_direction = _settings_game.difficulty.train_flip_reverse_allowed == TrainFlipReversingAllowed::None ||
			train.Last()->CanLeadTrain();
	const bool driving_backwards = preserve_direction && !train.vehicle_flags.Test(VehicleFlag::DrivingBackwards);
	const Direction direction = driving_backwards ? ReverseDir(base_direction) : base_direction;
	const int x = TileX(to.xy) * TILE_SIZE + TILE_SIZE / 2;
	const int y = TileY(to.xy) * TILE_SIZE + TILE_SIZE / 2;
	Train *head = train.First();
	for (Train *u = head; u != nullptr; u = u->Next()) {
		u->tile = to.xy;
		u->direction = direction;
		u->x_pos = x;
		u->y_pos = y;
		u->z_pos = to.buried_level * int(TILE_HEIGHT);
		u->vehicle_flags.Set(VehicleFlag::DrivingBackwards, driving_backwards);
		u->UpdatePosition();
		u->Vehicle::UpdateViewport(false);
	}
	if (preserve_direction) {
		train.flags.Flip(VehicleRailFlag::Reversed);
	} else {
		train.flags.Reset(VehicleRailFlag::Reversed);
	}
	head->ConsistChanged(CCF_TRACK);
	InvalidateWindowData(WindowClass::VehicleDepot, BuriedDepotWindowNumber(from.index));
	InvalidateWindowData(WindowClass::VehicleDepot, BuriedDepotWindowNumber(to.index));
}

const Depot *ChooseThroughBuriedRailDepot(Train &train, const Depot &depot)
{
	if (!_settings_game.vehicle.drive_through_train_depot || _settings_game.vehicle.train_no_depot_temporary_stop ||
			!depot.IsBuried()) return &depot;
	for (const Train *part = train.First(); part != nullptr; part = part->Next()) {
		if (GetShelteredBuriedRailDepot(*part) != &depot) return &depot;
	}
	const Depot *behind = GetBehindBuriedRailDepot(train, depot);
	if (behind == nullptr) return &depot;

	/* An order to the connected rear workshop is already satisfied by the
	 * through passage: relocate there and process the arrival instead of
	 * planning a departure route from a workshop back into itself. */
	if (GetOrderedBuriedRailDepot(train.current_order) == behind) {
		MoveShelteredTrainToBuriedDepot(train, depot, *behind);
		return behind;
	}

	uint64_t here_cost = UINT64_MAX;
	uint64_t behind_cost = UINT64_MAX;
	const auto here = PlanBuriedRailDepotDeparture(train, depot.xy, depot.buried_level, &here_cost);
	const auto there = PlanBuriedRailDepotDeparture(train, behind->xy, behind->buried_level, &behind_cost);
	const auto usable = [](const std::vector<UndergroundRouteStep> &route) {
		return route.size() >= 2 && (!IsBuriedPortal(route[1]) || (route.size() == 2 && IsBuriedPortalExit(route[1])));
	};
	const bool here_usable = usable(here);
	const bool behind_usable = usable(there);
	int64_t adjustment = 0;
	/* Prefer keeping the current driving cab orientation when flipping is restricted. */
	if (_settings_game.difficulty.train_flip_reverse_allowed == TrainFlipReversingAllowed::None &&
			train.First()->CanLeadTrain() != train.Last()->CanLeadTrain()) {
		adjustment = train.vehicle_flags.Test(VehicleFlag::DrivingBackwards) ?
				-int64_t(100) * YAPF_TILE_LENGTH : int64_t(100) * YAPF_TILE_LENGTH;
	}
	const auto clamp_cost = [](uint64_t value) {
		return static_cast<int64_t>(std::min<uint64_t>(value, uint64_t(INT64_MAX / 2)));
	};
	const int64_t here_total = here_usable ? clamp_cost(here_cost) : INT64_MAX;
	const int64_t behind_total = clamp_cost(behind_cost) + adjustment;
	if (!behind_usable || here_total <= behind_total) return &depot;
	MoveShelteredTrainToBuriedDepot(train, depot, *behind);
	return behind;
}

/** The nose is inside the workshop. Advance the remainder along its held
 * approach, then run the scheduled wait and reserve the actual exit. */
static bool StayInBuriedWorkshop(Train &train, bool mode)
{
	Train *front = train.GetMovingFront();
	const auto *depot = GetShelteredBuriedRailDepot(*front);
	if (depot == nullptr || train.vehstatus.Test(VehState::Stopped)) return true;
	TileIndex tile = depot->xy;
	int16_t level = depot->buried_level;
	if ((train.tick_counter & 63) == 0) ClearStraySurfaceReservation(tile);
	if (GetExtraplanarReservations().Claims().contains(train.index)) {
		Train *next = front;
		while (next != nullptr && GetShelteredBuriedRailDepot(*next) == depot) next = next->GetMovingNext();
		if (next != nullptr) {
			if (!IsTrainOnBuriedRail(next)) return true;
			const int speed_limit = _settings_game.vehicle.rail_depot_speed_limit;
			if (speed_limit > 0 && train.cur_speed > speed_limit) train.cur_speed = speed_limit;
			const int distance = next->GetAdvanceDistance();
			const int advance = train.progress + Train::GetAdvanceSpeed(train.cur_speed);
			train.progress = advance % distance;
			for (int i = advance; i >= distance; i -= distance) {
				if (!TrainController(next, nullptr, false) || next->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) break;
			}
			if (GetShelteredBuriedRailDepot(*train.GetMovingBack()) != depot) return true;
		}
		train.progress = 0;
		train.cur_speed = train.subspeed = 0;
		/* While the tail rolls in, normal order processing is suspended.
		 * Resolve edits before charging service or advancing the timetable. */
		if (train.current_order.IsType(OT_GOTO_DEPOT) && train.current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders)) {
			ProcessOrders(&train);
		}
		if (IsScheduledBuriedDepotStop(train, tile, level)) {
			CompleteBuriedRailDepotArrival(train, tile, level);
		} else if (IsEntireConsistShelteredAt(train, tile, level) && HasBuriedDepotApproach(train, tile, level)) {
			/* The scheduled stop was cancelled. Leave the replacement order
			 * intact and do not book a service or advance its timetable. */
			const auto end = GetExtraplanarReservations().Claims().at(train.index).end;
			GetExtraplanarReservations().ReleaseThrough(train.index, end);
			ClearStraySurfaceReservation(tile);
			train.lookahead.reset();
			train.wait_counter = 0;
		}
		train.SetLastSpeed();
		return true;
	}
	/* It was told to turn round while it drove in. Now the whole train is inside, and there is nothing left to turn. */
	if (train.flags.Test(VehicleRailFlag::Reversing)) {
		train.flags.Reset(VehicleRailFlag::Reversing);
		SetWindowWidgetDirty(WindowClass::VehicleView, train.index, WID_VV_START_STOP);
	}
	if (train.gcache.cached_power == 0 || train.IsWaitingForUnbunching()) return true;
	/* Advance orders and coupling holds only once per tick. Both halves
	 * count towards the native departure interval once a route is ready. */
	if (mode && train.current_order.IsType(OT_WAITING)) return true;
	if (train.current_order.IsType(OT_WAITING)) train.HandleWaiting(false, true);
	if (train.current_order.IsType(OT_WAITING) || (!mode && StopForCoupleHold(&train))) return true;
	const auto has_route = [&]() {
		if (train.current_order.IsBaseStationOrder()) return true;
		if (!train.current_order.IsType(OT_GOTO_DEPOT)) return false;
		const auto *target = Depot::GetIfValid(train.current_order.GetDestination().ToDepotID());
		if (target == nullptr) return false;
		if (target->IsBuried()) return GetOrderedBuriedRailDepot(train.current_order) != nullptr;
		return IsRailDepotTile(target->xy) && GetDepotIndex(target->xy) == target->index;
	};
	/* A skip or edit can change the selected order while the old destination
	 * is still valid. Refresh it before retrying the door, as on the surface. */
	if (!mode) ProcessOrders(&train);
	const bool unordered = train.current_order.IsType(OT_NOTHING) && train.GetNumOrders() == 0;
	if ((!unordered && !has_route()) || IsHoldingForCouple(&train)) return true;
	if (train.force_proceed == TFP_NONE && !IsDepotDepartureCheckDue(train)) return true;
	const Depot *through = ChooseThroughBuriedRailDepot(train, *depot);
	if (through != depot) {
		depot = through;
		tile = depot->xy;
		level = depot->buried_level;
		front = train.GetMovingFront(); // It leaves through the other door, so its other end can go first now.
	}
	/* Reaching the ordered buried workshop through a connected pair completes
	 * arrival here, mirroring the surface re-enter path for the depot tile. */
	if (GetOrderedBuriedRailDepot(train.current_order) == depot) {
		VehicleEnterDepot(&train);
		return true;
	}
	if (!GetExtraplanarReservations().TryReserveDepotDeparture(train, tile, level)) return true;
	const auto &route = GetExtraplanarReservations().Claims().at(train.index).route;
	if (train.current_order.IsBaseStationOrder() && !IsBuriedPortalExit(route.back())) {
		const auto id = train.current_order.GetDestination().ToStationID();
		train.HandlePathfindingResult(std::ranges::any_of(route, [id](const auto &step) {
			return GetBuriedPlatformPosition(step, id.base()).has_value();
		}));
	}
	VehicleServiceInDepot(&train);
	train.LeaveUnbunchingDepot();
	DirtyVehicleListWindowForVehicle(&train);
	LeaveBuriedWorkshop(*front, route.front());
	train.wait_counter = 0;
	train.progress = 0;
	return false;
}

/** Keep early requests on a single straight approach. Do not extend from a
 * junction, platform, curve or across another signal's authority. */
static bool HasPlainTunnelApproach(const Train *front, TileIndex entrance, Trackdir td)
{
	if (front->GetVehicleTrackdir() != td) return false;
	const TrackBits straight = TrackToTrackBits(TrackdirToTrack(td));
	TileIndex tile = front->tile;
	const uint distance = DistanceManhattan(tile, entrance);
	if (distance == 0 || distance > GetTunnelBridgeSignalSimulationSpacing(entrance)) return false;
	for (uint i = 0; i < distance; ++i) {
		if (!IsPlainRailTile(tile) || GetTrackBits(tile) != straight || HasSignals(tile)) return false;
		tile = TileAddByDiagDir(tile, TrackdirToExitdir(td));
	}
	return tile == entrance;
}

/** Only advance a surface approach if a full, unbranched block separates
 * the exit from any conflicting route. Never look past a station or junction. */
static bool HasPlainTunnelExitBlock(TileIndex exit, uint spacing)
{
	const Trackdir td = GetTunnelBridgeExitTrackdir(exit);
	const TrackBits straight = TrackToTrackBits(TrackdirToTrack(td));
	TileIndex tile = exit;
	for (uint i = 0; i < spacing; ++i) {
		tile = TileAddByDiagDir(tile, TrackdirToExitdir(td));
		if (!IsPlainRailTile(tile) || GetTrackBits(tile) != straight) return false;
		if (HasSignals(tile)) {
			return HasSignalOnTrackdir(tile, td) && !HasSignalOnTrackdir(tile, ReverseTrackdir(td)) &&
					!IsRestrictedSignal(tile) && IsPbsSignal(GetSignalType(tile, TrackdirToTrack(td)));
		}
	}
	return false;
}

/** A native tunnel hides the nose but does not interrupt a continuous
 * reservation. The next PBS signal can be on the first tile after the exit. */
static bool CanRetryFromInsideTunnel(const Train *front, const TrainReservationLookAhead &ahead)
{
	if (front->track != TRACK_BIT_WORMHOLE || !IsTunnelTile(front->tile) || front->IsVirtualOrCarried() ||
			IsTunnelBridgeWithSignalSimulation(front->tile) || !HasAcrossTunnelBridgeReservation(front->tile)) return false;

	const TileIndex exit = GetOtherTunnelBridgeEnd(front->tile);
	if (IsTunnelBridgeWithSignalSimulation(exit) || !HasAcrossTunnelBridgeReservation(exit)) return false;
	return IsPlainRailTile(ahead.reservation_end_tile) ||
			(ahead.reservation_end_tile == exit && IsValidTrackdir(ahead.reservation_end_trackdir) &&
					TrackdirExitsTunnelBridge(exit, ahead.reservation_end_trackdir));
}

/** A failed attempt at a busy short tunnel can defer the next request until
 * the entrance itself. Retry through the normal PBS path when the span clears. */
static bool ShouldRetryStructureExit(const Train *consist, const Train *front, const TrainReservationLookAhead &ahead)
{
	const TileIndex tile = ahead.reservation_end_tile;
	const Trackdir td = ahead.reservation_end_trackdir;
	if (!IsTunnelBridgeSignalSimulationEntranceTile(tile) || !IsValidTrackdir(td) || !TrackdirEntersTunnelBridge(tile, td)) return false;
	if (IsBridgeTile(tile)) return true;
	if (_settings_game.vehicle.realistic_braking_aspect_limited != TRBALM_OFF ||
			(front->track & TRACK_BIT_WORMHOLE) || IsTrainOnBuriedRail(front)) return false;

	const TileIndex exit = GetOtherTunnelBridgeEnd(tile);
	if (GetTunnelBridgeLength(tile, exit) >= GetTunnelBridgeSignalSimulationSpacing(tile)) return false;
	if (IsTrainOnBuriedRail(consist->GetMovingBack())) return true;

	/* The entrance must belong to this train. Leave restricted approaches,
	 * occupied spans and any existing exit reservation to their normal schedule. */
	return IsTunnelBridgeSignalSimulationEntranceOnly(tile) && IsTunnelBridgeSignalSimulationExitOnly(exit) &&
			!IsTunnelBridgeRestrictedSignal(tile) && !IsTunnelBridgeRestrictedSignal(exit) &&
			GetTunnelBridgeEntranceSignalState(tile) == SignalState::Green &&
			HasAcrossTunnelBridgeReservation(tile) && !HasAcrossTunnelBridgeReservation(exit) &&
			HasPlainTunnelApproach(front, tile, td) &&
			HasPlainTunnelExitBlock(exit, GetTunnelBridgeSignalSimulationSpacing(tile)) &&
			TunnelBridgeIsFree(tile, exit, nullptr, TBIFM_ACROSS_ONLY).Succeeded() &&
			GetTrainForReservation(tile, TrackdirToTrack(td)) == consist;
}

static bool TrainLocoHandler(Train *consist, bool mode, bool &depot_departure_tick, bool &interrupted)
{
	if (consist->wait_couple_acquired_slot != TraceRestrictSlotID::Invalid() &&
			(consist->current_order.GetWaitCoupleSlot() != consist->wait_couple_acquired_slot || consist->vehstatus.Test(VehState::Crashed))) UpdateWaitCoupleSlot(consist);

	if (consist->couple_target != VehicleID::Invalid() && GetClaimCoupleOrder(consist) == nullptr) CancelTrainCoupleCheckpoint(consist);
	/* Also recover saves made after requesting a depot trip while held at a checkpoint. */
	if (consist->current_order.IsType(OT_GOTO_DEPOT) && !consist->current_order.GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders)) {
		CancelTrainCoupleCheckpoint(consist);
	}
	/* The front has left the station after decoupling, normal reversing is allowed again. */
	if (consist->flags.Test(VehicleRailFlag::JustDecoupled)) {
		const Train *front = consist->GetMovingFront();
		int level = 0;
		const bool at_platform = IsTrainOnBuriedRail(front) ? GetBuriedPlatformFacility(front, level) != UINT16_MAX :
				(IsRailStationTile(consist->tile) || GetTrainBridgePlatform(consist) != nullptr);
		if (!at_platform) consist->flags.Reset(VehicleRailFlag::JustDecoupled);
	}

	/* train has crashed? */
	if (consist->vehstatus.Test(VehState::Crashed)) {
		return mode ? true : HandleCrashedTrain(consist); // 'this' can be deleted here
	} else if (consist->crash_anim_pos > 0) {
		/* Reduce realistic braking brake overheating */
		consist->crash_anim_pos -= (consist->crash_anim_pos + 255) >> 8;
	}

	if (consist->force_proceed != TFP_NONE) {
		consist->flags.Reset(VehicleRailFlag::Stuck);
		SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
	}

	/* train is broken down? */
	if (consist->flags.Test(VehicleRailFlag::ConsistBreakdown) && HandlePossibleBreakdowns(consist)) return true;

	/* Keep the approach protected while braking. At rest, withdraw only a
	 * proven free suffix and let the usual PBS retry select a partner again. */
	if (consist->flags.Test(VehicleRailFlag::CoupleApproachBraking) && consist->cur_speed == 0) {
		consist->lookahead.reset();
		if (!IsTrainOnBuriedRail(consist->GetMovingFront())) TryReleaseTrainReservationForHold(consist);
		consist->flags.Reset(VehicleRailFlag::CoupleApproachBraking);
		MarkTrainAsStuck(consist);
		return true;
	}

	const bool leaving_buried_workshop = consist->GetMovingFront()->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot);
	if (leaving_buried_workshop && StayInBuriedWorkshop(*consist, mode)) return true;

	if (consist->flags.Test(VehicleRailFlag::Reversing) && consist->cur_speed == 0 &&
			!consist->flags.Test(VehicleRailFlag::SameDirDecouplePending) && !IsHoldingForCouple(consist) &&
			!consist->current_order.IsType(OT_LEAVESTATION) && !consist->current_order.IsType(OT_WAITING)) {
		ReverseTrainDirection(consist);
	}

	/* exit if train is stopped */
	if (consist->vehstatus.Test(VehState::Stopped) && consist->cur_speed == 0) return true;
	if (consist->flags.Test(VehicleRailFlag::CoupleCheckReservationReleased) && GetClaimCoupleOrder(consist) == nullptr) {
		consist->flags.Reset(VehicleRailFlag::CoupleCheckReservationReleased);
	}

	/* A reverse-at-waypoint checkpoint must let the whole train pass the
	 * waypoint before it can turn around. Keep the early couple check pending
	 * across the intervening order change, then hold the reversed consist. */
	if (consist->flags.Test(VehicleRailFlag::CoupleCheckReversePending) && consist->reverse_distance == 0) {
		const Order *couple = GetClaimCoupleOrder(consist);
		if (couple != nullptr && ClaimOrWaitForCoupleOrder(consist, *couple)) {
			consist->cur_speed = 0;
			consist->subspeed = 0;
			return true;
		}
		consist->flags.Reset(VehicleRailFlag::CoupleCheckReversePending);
	}

	/* Synthetic station arrival: a train that is fully inside its destination
	 * station and standing still begins loading/unloading right away, without
	 * having to move across the platform end tile that the normal arrival
	 * path (VehicleEnterTile -> TrainEnterStation) requires. This covers e.g.
	 * re-arriving at the station the train is already standing on after order
	 * changes or order-list jumps, and engine-less decoupled parts standing in
	 * the station (those carry JustDecoupled until they leave the station and
	 * have last_station_visited restored to the decouple station, so neither
	 * may gate this bypass). */
	if (consist->cur_speed == 0 && (consist->current_order.IsType(OT_GOTO_STATION) || (consist->current_order.IsType(OT_WAIT_COUPLE) && consist->current_order.HasWaitCoupleStation() && consist->last_station_visited != consist->current_order.GetWaitCoupleStation()))
			&& !(consist->current_order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION)) {
		/* The platform may be a buried one, which is not in the tile map. */
		StationID station = StationID::Invalid();
		if (IsTrainOnBuriedRail(consist->First())) {
			int buried_level = 0;
			const uint16_t facility = GetBuriedPlatformFacility(consist->First(), buried_level);
			if (facility != UINT16_MAX) station = StationID{facility};
		} else {
			station = GetTrainPlatformStation(consist->First());
		}
		if (station != StationID::Invalid() && consist->current_order.GetDestination().ToStationID() == station &&
				TrainFitStation(consist->First())) {
			TrainEnterStation(consist, station);
			/* Arrival can split the consist and change its primary. */
			return true;
		}
	}
	if (consist->cur_speed == 0 && consist->current_order.IsType(OT_GOTO_WAYPOINT) &&
			IsAtCoupleCheckpoint(consist->GetMovingFront(), consist->current_order.GetDestination().ToStationID())) {
		bool at_checkpoint = false;
		bool waiting = TrainShouldWaitForCoupleAtCheckpoint(consist, &at_checkpoint);
		if (at_checkpoint && !waiting && consist->current_order.ShouldStopAtStation(consist, consist->current_order.GetDestination().ToStationID(), true)) {
			TrainEnterStation(consist, consist->current_order.GetDestination().ToStationID());
		}
	}

	/* A via order can advance as soon as the train enters its tile. Perform the
	 * optional early couple check first, leaving later route orders untouched. */
	if (consist->cur_speed == 0 && (consist->current_order.IsType(OT_GOTO_WAYPOINT) ||
			(consist->current_order.IsType(OT_GOTO_STATION) && (consist->current_order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION))) &&
			TrainShouldWaitForCoupleAtCheckpoint(consist)) {
		consist->cur_speed = 0;
		consist->subspeed = 0;
		return true;
	}
	if (ArriveAtStoppedLayeredWaypoint(consist)) return true;
	bool valid_order = !consist->current_order.IsType(OT_NOTHING) && consist->current_order.GetType() != OT_CONDITIONAL && !consist->current_order.IsSlotCounterOrder() && !consist->current_order.IsType(OT_LABEL) && !consist->current_order.IsExecuteScheduleOrder();
	const bool approaching_partner = consist->current_order.IsType(OT_GOTO_COUPLE) && consist->couple_target != VehicleID::Invalid();
	const bool check_direction = ProcessOrders(consist);
	if (approaching_partner && !consist->current_order.IsType(OT_GOTO_COUPLE)) {
		CancelTrainCoupleCheckpoint(consist);
		consist->flags.Set(VehicleRailFlag::CoupleApproachBraking);
	}
	if (StopForCoupleHold(consist)) return true;
	UpdateWaitCoupleSlot(consist);
	const bool split_pending = consist->flags.Test(VehicleRailFlag::SameDirDecouplePending);
	const bool checkpoint_direction = !split_pending && ShouldCheckCoupleCheckpointDirection(consist);
	const bool reverse_for_order = !split_pending && (check_direction || checkpoint_direction) &&
			!ResumeReservedCoupleApproach(consist) && CheckReverseTrain(consist);
	if (checkpoint_direction) consist->flags.Set(VehicleRailFlag::CoupleDirectionChecked);
	if (check_direction && consist->cur_speed != 0 && consist->current_order.IsType(OT_GOTO_COUPLE) && GetClaimedCoupleTarget(consist) != nullptr) {
		/* Persist the completed check with the claim. Repeated moving searches
		 * can change their answer while braking across a turnout. A new claim
		 * clears this bit; stopped PBS retries remain unaffected. */
		consist->flags.Set(VehicleRailFlag::CoupleDirectionChecked);
	}
	if (reverse_for_order) {
		if ((consist->current_order.IsType(OT_GOTO_COUPLE) || checkpoint_direction ||
				consist->flags.Test(VehicleRailFlag::CoupleApproachBraking)) && consist->cur_speed != 0) {
			/* A newly available partner can be behind an already moving train.
			 * Use native reverse braking, retaining its reservation until the normal
			 * stopped turnaround; do not teleport a moving train to speed zero. */
			consist->flags.Set(VehicleRailFlag::Reversing);
		} else {
			consist->wait_counter = 0;
			consist->cur_speed = 0;
			consist->subspeed = 0;
			consist->flags.Reset(VehicleRailFlag::LeavingStation);
			ReverseTrainDirection(consist);
			return true;
		}
	} else if (!split_pending && consist->flags.Test(VehicleRailFlag::LeavingStation) &&
			!consist->current_order.IsAnyLoadingType() && !consist->current_order.IsType(OT_LEAVESTATION) && !consist->current_order.IsType(OT_WAITING)) {
		/* Try to reserve a path when leaving the station as we
		 * might not be marked as wanting a reservation, e.g.
		 * when an overlength train gets turned around in a station. */
		const Train *moving_front = consist->GetMovingFront();
		DiagDirection dir = VehicleExitDir(moving_front->GetMovingDirection(), moving_front->track);
		if (IsRailDepotTile(moving_front->tile) || IsTileType(moving_front->tile, TileType::TunnelBridge)) dir = DiagDirection::Invalid;

		if (!IsHoldingForCouple(consist) && (UpdateSignalsOnSegment(moving_front->tile, dir, consist->owner) == SigSegState::Path || _settings_game.pf.reserve_paths)) {
			TryPathReserve(consist, true, true);
		}
		consist->flags.Reset(VehicleRailFlag::LeavingStation);
	}

	consist->HandleLoading(mode);

	if (consist->current_order.IsType(OT_LOADING) || StopForCoupleHold(consist)) return true;
	if (split_pending && !consist->current_order.IsType(OT_LEAVESTATION)) {
		consist->cur_speed = 0;
		consist->subspeed = 0;
		consist->lookahead.reset();
		if (IsOtherConsistOnSplitPlatform(consist)) {
			MarkTrainAsStuck(consist);
			return true;
		}
		const bool reverse = consist->flags.Test(VehicleRailFlag::Reversing) || CheckReverseTrain(consist);
		const Train *departure = reverse ? consist->GetMovingBack() : consist->GetMovingFront();
		const Trackdir td = departure->GetVehicleTrackdir();
		/* Old saves can already have a path in the actual departure direction.
		 * Keep proven bits for the normal reservation check; never adopt a
		 * reserved path from the hypothetical front of a turnaround. */
		if (SplitDepartureHasReservedExit(departure, reverse ? ReverseTrackdir(td) : td, !reverse)) {
			MarkTrainAsStuck(consist);
			return true;
		}
		if (reverse) {
			/* Turn while release and re-reservation are still deferred. The
			 * cab flip can change spacing, so fence the actual exit as well. */
			ReverseTrainDirection(consist);
			departure = consist->GetMovingFront();
			if (IsOtherConsistOnSplitPlatform(consist) || SplitDepartureHasReservedExit(departure, departure->GetVehicleTrackdir())) {
				MarkTrainAsStuck(consist);
				return true;
			}
		}
		consist->flags.Reset({VehicleRailFlag::SameDirDecouplePending, VehicleRailFlag::LeavingStation});
		RecheckSignalsAndTryReserve(consist);
		if (reverse) return true;
	}

	consist->couple_body_hold = false;

	/* Keep the requested travel direction, but place a driving cab at the leading
	 * end when full flipping is allowed. This also recovers already-running saves. */
	if (consist->cur_speed == 0 && consist->NeedsCabFlip()) {
		if (IsTrainInsideRailTunnel(consist->GetMovingFront())) {
			const Train *front = consist->GetMovingFront(), *back = consist->GetMovingBack();
			int x = front->x_pos, y = front->y_pos;
			const int sx = (back->x_pos > x) - (back->x_pos < x), sy = (back->y_pos > y) - (back->y_pos < y);
			ReverseTrainSwapVehicles(consist->First());
			for (Train *v = consist->First(); v != nullptr; v = v->Next()) v->vehicle_flags.Flip(VehicleFlag::DrivingBackwards);
			for (Train *v = consist->GetMovingFront(); v != nullptr; v = v->GetMovingNext()) {
				v->x_pos = x;
				v->y_pos = y;
				v->UpdatePosition();
				v->UpdateViewport(true, true);
				x += sx * v->CalcNextVehicleOffset();
				y += sy * v->CalcNextVehicleOffset();
			}
			consist->First()->ConsistChanged(CCF_TRACK);
			consist->subspeed = consist->progress = 0;
			return true;
		}
		FreeTrainTrackReservation(consist);
		Train *front = consist->GetMovingFront();
		AdvanceWagonsBeforeSwap(front);
		ReverseTrainSwapVehicles(consist->First());
		for (Train *u = consist->First(); u != nullptr; u = u->Next()) {
			u->vehicle_flags.Flip(VehicleFlag::DrivingBackwards);
		}
		AdvanceWagonsAfterSwap(consist->GetMovingFront());
		/* AdvanceWagonsBeforeSwap()/AfterSwap() derive their differentials from
		 * CalcNextVehicleOffset(), whose rounding depends on DrivingBackwards.
		 * The flip above happens between the two passes, so the second pass
		 * uses a different rounding basis than the first: joints between an
		 * even and an odd length vehicle end up one unit off (even/even joints
		 * stay exact) and the error accumulates from both ends of the chain.
		 * Re-space from the moving back towards the moving front so every
		 * joint closes against its own CalcNextVehicleOffset(). */
		for (Train *b = consist->GetMovingBack(); b->GetMovingPrev() != nullptr; b = b->GetMovingPrev()) {
			Train *a = b->GetMovingPrev();
			RespaceVehicleTo(a, b, a->CalcNextVehicleOffset());
		}
		consist->First()->ConsistChanged(CCF_TRACK);
		consist->subspeed = 0;
		consist->progress = 0;
		TryPathReserve(consist, true, true);
		return true;
	}

	if (consist->cur_speed == 0) RepairStoppedTrainSpacing(consist);

	const Train *depot_front = consist->GetMovingFront();
	const bool departing_workshop = depot_front->track == TRACK_BIT_DEPOT && consist->IsChainInDepot() &&
			!Depot::IsExternalConnection(depot_front->tile);
	if (CheckTrainStayInDepot(consist)) return true;

	if (consist->current_order.IsType(OT_WAITING) && consist->reverse_distance == 0) {
		if (mode) return true;
		const Order *waiting_order = consist->GetOrder(consist->cur_real_order_index);
		const bool waypoint_stop = waiting_order != nullptr && waiting_order->IsType(OT_GOTO_WAYPOINT) && waiting_order->GetWaypointFlags().Test(OrderWaypointFlag::Stop);
		const bool buried_turn_without_dwell = waiting_order != nullptr && waiting_order->IsType(OT_GOTO_WAYPOINT) &&
				waiting_order->GetWaypointFlags().Test(OrderWaypointFlag::Reverse) && !waiting_order->IsWaitTimetabled() && IsTrainOnBuriedRail(depot_front);
		consist->HandleWaiting(buried_turn_without_dwell, true);
		if (GetDebugLevel(DebugLevelID::buried) >= 2 && !consist->current_order.IsType(OT_WAITING) && IsTrainOnBuriedRail(depot_front)) {
			DebugBuriedTrain(consist, 2, "buried-rail: leave wait at=({},{},{}) td={} next_order={} order_index={} destination={}",
					depot_front->x_pos, depot_front->y_pos, depot_front->z_pos, static_cast<int>(depot_front->GetVehicleTrackdir()),
					static_cast<int>(consist->current_order.GetType()), consist->cur_real_order_index, consist->current_order.GetDestination().base());
		}
		if (consist->current_order.IsType(OT_WAITING) || StopForCoupleHold(consist)) return true;
		if (ArriveAtStoppedLayeredWaypoint(consist)) return true;
		if (waypoint_stop) consist->flags.Set(VehicleRailFlag::LeavingStation);
		if ((consist->current_order.IsType(OT_GOTO_COUPLE) || (waypoint_stop && (consist->current_order.IsBaseStationOrder() || consist->current_order.IsType(OT_GOTO_DEPOT)))) && CheckReverseTrain(consist)) {
			ReverseTrainDirection(consist);
			return true;
		}
		Train *moving_front = consist->GetMovingFront();
		if (IsRailWaypointTile(moving_front->tile)) {
			StationID station_id = GetStationIndex(moving_front->tile);
			if (consist->current_order.ShouldStopAtStation(consist, station_id, true)) {
				UpdateVehicleTimetable(consist, true);
				consist->last_station_visited = station_id;
				SetWindowDirty(WindowClass::VehicleView, consist->index);
				consist->current_order.MakeWaiting();
				consist->current_order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
				return true;
			}
		}
	}

	/* We had no order but have an order now, do look ahead. */
	if (!valid_order && !consist->current_order.IsType(OT_NOTHING)) {
		CheckNextTrainTile(consist->GetMovingFront());
	}

	/* The last booked pixel can already be the waypoint's reversal point.
	 * Do not wait for a forward reservation or for another movement step. */
	if (IsTrainOnBuriedRail(consist->GetMovingFront()) && IsReverseRunoutReady(consist)) {
		if (!CheckBuriedTrainContact(consist->GetMovingFront()) && !FinishLegacyWaypointStop(consist)) ReverseTrainDirection(consist);
		consist->SetLastSpeed();
		return true;
	}

	/* Handle stuck trains. */
	/* Resolve station departure before the stuck-path retry: its destination
	 * and reversal decision are still pending. Retrying the old direction here
	 * used to reserve ahead; merely rejecting that retry would instead keep a
	 * previously stuck train from ever reaching the departure handler below. */
	if (!mode && consist->flags.Test(VehicleRailFlag::Stuck) && !consist->current_order.IsType(OT_LEAVESTATION)) {
		if (IsNativeStructureSignalWait(consist)) {
			/* A native structure signal is an ordinary wait, not a failed PBS
			 * reservation. Leave the hold to the normal structure signal logic;
			 * otherwise the retry below would never be able to clear Stuck while
			 * the train is inside the wormhole. */
			consist->flags.Reset(VehicleRailFlag::Stuck);
			consist->wait_counter = 0;
			SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
		} else {
			TryClaimAtBlockedCoupleCheckpoint(consist);
			++consist->wait_counter;

			/* Should we try reversing this tick if still stuck? */
			bool turn_around = consist->wait_counter % (_settings_game.pf.wait_for_pbs_path * DAY_TICKS) == 0 && _settings_game.pf.reverse_at_signals;

			if (!turn_around && consist->wait_counter % _settings_game.pf.path_backoff_interval != 0 && consist->force_proceed == TFP_NONE) return true;
			TryPathReserveResultFlags path_result = TryPathReserveWithResultFlags(consist);
			if (path_result == TPRRF_NONE && CanResumeInsideSimulatedBlock(consist)) {
				consist->wait_counter = 0;
				consist->flags.Reset(VehicleRailFlag::Stuck);
				SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
			} else if ((path_result & TPRRF_RESERVATION_OK) == 0) {
				/* Still stuck. */
				if (IsStuckAtUnreachableBuriedEntrance(consist)) {
					ReverseTrainDirection(consist);
					return true;
				}
				if (turn_around || (path_result & TPRRF_REVERSE_AT_SIGNAL)) ReverseTrainDirection(consist);

				if (consist->flags.Test(VehicleRailFlag::Stuck) && consist->wait_counter > 2 * _settings_game.pf.wait_for_pbs_path * DAY_TICKS) {
					/* Show message to player. */
					if (consist->owner == _local_company && (consist->flags.Test(VehicleRailFlag::WaitingRestriction) ? _settings_client.gui.restriction_wait_vehicle_warn : _settings_client.gui.lost_vehicle_warn)) {
						AddVehicleAdviceNewsItem(AdviceType::TrainStuck, GetEncodedString(STR_NEWS_TRAIN_IS_STUCK, consist->index), consist->index);
					}
					consist->wait_counter = 0;
				}
				/* Exit if force proceed not pressed, else reset stuck flag anyway. */
				if (consist->force_proceed == TFP_NONE) return true;
				consist->flags.Reset(VehicleRailFlag::Stuck);
				consist->wait_counter = 0;
				SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
			}
		}
	}

	if (consist->current_order.IsType(OT_LEAVESTATION)) {
		StationID station_id = consist->current_order.GetDestination().ToStationID();
		consist->current_order.Free();

		bool may_reverse = ProcessOrders(consist);
		if (StopForCoupleHold(consist)) {
			SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
			return true;
		}

		Train *moving_front = consist->GetMovingFront();
		bool on_departure_platform = IsRailStationTile(moving_front->tile) && GetStationIndex(moving_front->tile) == station_id;
		if (GetTrainBridgePlatform(moving_front) != nullptr) {
			on_departure_platform = GetTrainPlatformStation(moving_front) == station_id;
		}
		if (IsTrainOnBuriedRail(moving_front)) {
			on_departure_platform = GetBuriedPlatformPosition(moving_front, station_id.base()).has_value();
			if (on_departure_platform && consist->current_order.IsType(OT_GOTO_STATION) && consist->current_order.GetDestination() == station_id) consist->last_station_visited = station_id;
		}
		if (on_departure_platform && Company::Get(consist->owner)->settings.remain_if_next_order_same_station) {
			if (consist->current_order.IsType(OT_GOTO_STATION) && consist->current_order.GetDestination() == station_id &&
					!(consist->current_order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION)) {
				consist->last_station_visited = station_id;
				if (consist->current_order.GetDecouple() == ODF_DECOUPLE) {
					/* A decouple order needs the full station-arrival handling; just staying in the
					 * station and starting to load again would silently skip the decoupling. */
					TrainEnterStation(consist, station_id);
				} else {
					consist->BeginLoading();
				}
				return true;
			}
		}

		consist->PlayLeaveStationSound();

		if ((may_reverse && CheckReverseTrain(consist, true)) ||
				(on_departure_platform && _settings_game.difficulty.train_flip_reverse_allowed != TrainFlipReversingAllowed::EndOfLineOnly && ShouldReverseForBuriedStation(consist))) {
			consist->wait_counter = 0;
			consist->cur_speed = 0;
			consist->subspeed = 0;
			consist->flags.Reset(VehicleRailFlag::LeavingStation);
			ReverseTrainDirection(consist);
		}

		SetWindowWidgetDirty(WindowClass::VehicleView, consist->index, WID_VV_START_STOP);
		return true;
	}

	if ((consist->tick_counter % RESERVATION_RETRY_TICKS) == 0) {
		if (consist->cur_speed == 0 && (consist->tick_counter & 63) == 0) RecoverDetachedPortalPrefix(consist);
		if (HasAnyExtraplanarPortals()) ExtendBuriedEntryLookAhead(consist);

		/* A reservation ending just before a PBS signal may have no signal item
		 * to schedule the next extension. Try before braking for that endpoint;
		 * the regular long-reserve path still checks signals and occupancy. */
		const auto *ahead = consist->lookahead.get();
		const Train *front = consist->GetMovingFront();
		/* On an unsignalled bridge the nose uses the wormhole track bit even
		 * after the native reservation has reached rail beyond the far ramp.
		 * Retry at that rail on the normal schedule while both ramps are held. */
		const bool beyond_bridge = ahead != nullptr && front->track == TRACK_BIT_WORMHOLE &&
				IsBridgeTile(front->tile) && !IsTunnelBridgeWithSignalSimulation(front->tile) &&
				IsPlainRailTile(ahead->reservation_end_tile) && HasAcrossTunnelBridgeReservation(front->tile) &&
				HasAcrossTunnelBridgeReservation(GetOtherTunnelBridgeEnd(front->tile));
		const bool in_tunnel = ahead != nullptr && CanRetryFromInsideTunnel(front, *ahead);
		if (consist->UsingRealisticBraking() && consist->cur_speed > 0 && ahead != nullptr &&
				!ahead->flags.Test(TrainReservationLookAheadFlag::DepotEnd) &&
				((in_tunnel && ahead->next_extend_position <= ahead->current_position) ||
						(!front->vehstatus.Test(VehState::Hidden) &&
								((ahead->next_extend_position <= ahead->current_position && (!(front->track & TRACK_BIT_WORMHOLE) || beyond_bridge)) ||
										ShouldRetryStructureExit(consist, front, *ahead)))) &&
				!HasReservationBrakingRoom(consist, ReservationRetryMargin(consist))) {
			TryLongReserveChooseTrainTrackFromReservationEnd(consist, true);
		}
	}
	/* A hold on buried rail is a blocked path like a red signal, so it is
	 * "stuck" in the same way. The retry block above then reports it and
	 * drops the flag again once the reservation succeeds. Native tunnel/bridge
	 * signal waits are not marked: they are ordinary structure signal waits,
	 * and marking them Stuck would deadlock the train inside the wormhole. */
	bool layered_structure_hold = false;
	bool contact_waiting_sibling = false;
	bool contact_wait = CheckBuriedTrainContact(consist->GetMovingFront(), &contact_waiting_sibling);
	bool signal_wait = false;
	bool buried_wait = contact_wait || WaitAtBuriedSignal(consist, &signal_wait);
	bool structure_wait = false;
	if (!buried_wait) {
		structure_wait = StillWaitingAtStructureSignal(consist, &layered_structure_hold);
		if (layered_structure_hold) {
			buried_wait = true;
		} else if (!structure_wait) {
			buried_wait = StillWaitingAtBuriedEntrance(consist);
		}
	}
	if (buried_wait || structure_wait) {
		/* A decoupled part that still faces its waiting sibling is blocked at
		 * the cut: it cannot drive forward through the sibling, and the
		 * JustDecoupled flag forbids reversing until it leaves the platform.
		 * If the departure direction was never reversed (or the stale contact
		 * grant survived), reverse the blocked part in place so it faces away
		 * from the waiting sibling and can leave. */
		if (contact_wait && contact_waiting_sibling && consist->flags.Test(VehicleRailFlag::JustDecoupled) &&
				consist->decouple_part != 0 && !consist->current_order.IsType(OT_WAIT_COUPLE) &&
				!consist->current_order.IsType(OT_GOTO_COUPLE) && consist->cur_speed == 0 &&
				consist->reverse_distance == 0 && !consist->flags.Test(VehicleRailFlag::Reversing)) {
			const bool was_reversed = consist->flags.Test(VehicleRailFlag::Reversed);
			ReverseTrainDirection(consist);
			if (consist->flags.Test(VehicleRailFlag::Reversed) != was_reversed) return true;
		}
		if (buried_wait && consist->force_proceed == TFP_NONE &&
				(signal_wait || !consist->current_order.IsType(OT_NOTHING))) MarkTrainAsStuck(consist);
		consist->cur_speed = 0;
		consist->subspeed = 0;
		consist->SetLastSpeed();
		return true;
	}
	int j;
	{
		const Train::MaxSpeedInfo max_speed_info = consist->GetCurrentMaxSpeedInfoAndUpdate();

		if (!mode) consist->ShowVisualEffect(std::min(max_speed_info.strict_max_speed, max_speed_info.advisory_max_speed));
		const bool leaving_depot = leaving_buried_workshop ||
				(departing_workshop && consist->GetMovingFront()->track != TRACK_BIT_DEPOT && consist->force_proceed == TFP_NONE);
		if (leaving_depot || depot_departure_tick) {
			const int requested_speed = leaving_depot ? _settings_game.vehicle.rail_depot_speed_limit : consist->cur_speed;
			const int departure_speed = std::max(0, std::min({requested_speed, max_speed_info.strict_max_speed, max_speed_info.advisory_max_speed}));
			consist->cur_speed = departure_speed;
			consist->subspeed = 0;
			/* Hold the initial speed through both movement steps this tick.
			 * A newly encountered safety limit can still reduce it. */
			depot_departure_tick = true;
			j = consist->GetAdvanceSpeed(departure_speed) + consist->progress;
			consist->progress = 0;
		} else {
			j = consist->UpdateSpeed(max_speed_info);
		}
	}

	/* we need to invalidate the widget if we are stopping from 'Stopping 0 km/h' to 'Stopped' */
	if (consist->cur_speed == 0 && consist->vehstatus.Test(VehState::Stopped)) {
		/* If we manually stopped, we're not force-proceeding anymore. */
		consist->force_proceed = TFP_NONE;
		InvalidateWindowData(WindowClass::VehicleView, consist->index);
	}

	Train *moving_front = consist->GetMovingFront();
	int adv_spd = moving_front->GetAdvanceDistance();
	if (j < adv_spd) {
		/* A depot launch changes speed before the first whole tile-unit of
		 * movement. Publish it even when this update moves no pixels. */
		if (consist->cur_speed == 0 || depot_departure_tick) consist->SetLastSpeed();
	} else if (!TrainCheckIfLineEnds(moving_front, true, true)) {
		/* Train reversed, discard any further motion, to prevent uncommanded movement in the reverse direction. */
		j = 0;
	} else {
		/* Loop until the train has finished moving. */
		for (;;) {
			j -= adv_spd;
			TrainController(moving_front, nullptr);
			moving_front = moving_front->GetMovingFront();
			if (moving_front->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
				j = 0;
				break;
			}
			if (CheckBuriedTrainContact(moving_front)) {
				j = 0;
				break;
			}
			if (CheckTrainCollision(moving_front)) {
				j = 0;
				interrupted = true;
				break;
			}
			if (StopForCoupleHold(consist)) {
				j = 0;
				break;
			}
			/* Determine distance to next map position */
			adv_spd = moving_front->GetAdvanceDistance();

			/* No more moving this tick */
			if (j < adv_spd || consist->cur_speed == 0) break;

			OrderType order_type = consist->current_order.GetType();
			/* Do not skip waypoints (incl. 'via' stations) when passing through at full speed. */
			if ((order_type == OT_GOTO_WAYPOINT || order_type == OT_GOTO_STATION) &&
						(consist->current_order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) &&
						IsTileType(moving_front->tile, TileType::Station) &&
						consist->current_order.GetDestination() == GetStationIndex(moving_front->tile)) {
				ProcessOrders(consist);
				if (StopForCoupleHold(consist) || consist->cur_speed == 0) {
					j = 0;
					break;
				}
			}
		}
		consist->SetLastSpeed();
	}

	if (!IsHeadless()) {
		extern std::vector<Rect> _viewport_vehicle_normal_redraw_rects;
		for (Train *u = consist->First(); u != nullptr; u = u->Next()) {
			if (!u->IsDrawn()) continue;

			/* Outside normal viewports this non-forced pass only sets VCF_IMAGE_REFRESH.
			 * With one view, reject distant parts without reading their sprite bounds.
			 * Both origin and offset have signed byte X/Y components. */
			if (_viewport_vehicle_normal_redraw_rects.size() == 1 && HasBit(u->vcache.cached_veh_flags, VCF_IMAGE_REFRESH)) {
				constexpr int margin = 2 * (INT8_MAX - INT8_MIN) * 2 * ZOOM_BASE;
				const Rect &r = _viewport_vehicle_normal_redraw_rects.front();
				const int x = RemapCoords(u->x_pos, u->y_pos, u->z_pos).x;
				if (x + margin < r.left || x - margin > r.right) continue;
			}
			u->UpdateViewport(false, false);
		}
	}

	if (consist->progress == 0) consist->progress = j; // Save unused spd for next time, if TrainController didn't set progress

	return true;
}

/**
 * Get running cost for the train consist.
 * @return Yearly running costs.
 */
Money Train::GetRunningCost() const
{
	Money cost = 0;
	for (const Train *v = this->First(); v != nullptr; v = v->Next()) {
		if (v->IsArticulatedPart()) continue;
		const Engine *e = v->GetEngine();
		if (e->VehInfo<RailVehicleInfo>().running_cost_class == Price::Invalid) continue;

		uint cost_factor = GetVehicleProperty(v, PROP_TRAIN_RUNNING_COST_FACTOR, e->VehInfo<RailVehicleInfo>().running_cost);
		if (cost_factor == 0) continue;

		/* Halve running cost for multiheaded parts */
		if (v->IsMultiheaded()) cost_factor /= 2;

		cost += GetPrice(e->VehInfo<RailVehicleInfo>().running_cost_class, cost_factor, e->GetGRF());
	}

	if (this->cur_speed == 0 && !this->IsInExternalTrip()) {
		if (this->IsInDepot()) {
			/* running costs if in depot */
			cost = CeilDivT<Money>(cost, _settings_game.difficulty.vehicle_costs_in_depot);
		} else {
			/* running costs if stopped */
			cost = CeilDivT<Money>(cost, _settings_game.difficulty.vehicle_costs_when_stopped);
		}
	}

	return cost;
}

/**
 * Update train vehicle data for a tick.
 * @return True if the vehicle still exists, false if it has ceased to exist (front of consists only).
 */
bool Train::Tick()
{
	DEBUG_UPDATESTATECHECKSUM("Train::Tick: v: {}, x: {}, y: {}, track: {}", this->index, this->x_pos, this->y_pos, this->track);
	UpdateStateChecksum((((uint64_t) this->x_pos) << 32) | (this->y_pos << 16) | this->track);
	/* Drive each chain exactly once, triggered by its chain head. The driving
	 * operations run on the chain's primary vehicle, which -- after a
	 * no-swap couple/decouple -- may sit mid-chain instead of at the head. */
	if (this != this->First()) return true;

	/* One that is only put together in the window for templates stands nowhere, so there is nothing to drive. */
	if (this->IsVirtual()) return true;

	/* RoRo: end the "waiting to be transported" state when the vehicle was told to do something
	 * else in the meantime (the player skipped the order, sent it to a depot, ...). */
	RVTransportTickWaiting(this);

	/* Crashed consists are physical wreckage. Drive their animation and
	 * tail-first removal from the physical chain head, independently of where
	 * the former consist-information carrier sits in the chain. */
	if (this->vehstatus.Test(VehState::Crashed)) return HandleCrashedTrain(this);

	Train *prim = this->Primary();

	if (!prim->IsPrimaryVehicle()) {
		/* Engine-less wagon chains: only the flooded-standalone-chain cleanup. */
		if (prim == this && this->IsFreeWagon() && this->vehstatus.Test(VehState::Crashed)) {
			if (++this->crash_anim_pos >= 4400) {
				delete this;
				return false;
			}
		}
		return true;
	}

	/* Do not sort or search for partners during registration. Both handler
	 * passes use the same simulation tick, including the first tick after load. */
	if (prim->flags.Test(VehicleRailFlag::CoupleCheckReservationReleased) || prim->current_order.IsType(OT_GOTO_COUPLE)) {
		UpdateCoupleSlotWait(prim);
	} else if (HasCoupleSlotWaits() && GetCoupleSlotWait(prim->index) != nullptr) {
		LeaveCoupleSlotQueue(prim->index);
	}

	if (prim->IsInExternalTrip() || !(prim->vehstatus.Test(VehState::Stopped) || prim->IsWaitingInDepot()) || prim->cur_speed > 0) prim->running_ticks++;

	if (prim->fare_origin != INVALID_TILE) {
		if (!_settings_game.linkgraph.passenger_route_fares || !_settings_game.linkgraph.passenger_through_fares || prim->IsInExternalTrip()) {
			prim->fare_origin = INVALID_TILE;
		} else {
			const TileIndex tile = TileVirtXY(prim->x_pos, prim->y_pos);
			const uint delta = DistanceManhattan(tile, prim->fare_last_tile);
			if (delta > 8 || delta > UINT32_MAX - prim->fare_tiles) prim->fare_origin = INVALID_TILE;
			else prim->fare_tiles += delta;
			prim->fare_last_tile = tile;
		}
	}
	prim->current_order_time++;
	if (!prim->current_order.IsAnyLoadingType() && !(prim->IsInExternalTrip() && prim->GetExternalTripPhase() == ExternalTripPhase::Stopped)) prim->travel_ticks++;
	if (prim->IsInExternalTrip()) {
		prim->TickExternalTrip();
		return true;
	}

	bool depot_departure_tick = false;
	bool interrupted = false;
	if (!TrainLocoHandler(prim, false, depot_departure_tick, interrupted)) return false;
	if (interrupted) return true;

	/* We might change chain order during coupling or reversing */
	if (this->Primary() != prim || !prim->IsPrimaryVehicle()) return true;

	return TrainLocoHandler(prim, true, depot_departure_tick, interrupted);
}

/**
 * Check whether a train needs service, and if so, find a depot or service it.
 * @param v %Train to check.
 */
static void CheckIfTrainNeedsService(Train *v)
{
	/* The underground workshop services the train once on complete entry,
	 * even if its outlet stays blocked beyond another service interval. */
	if (v->IsInExternalTrip() || v->GetMovingFront()->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) ||
			v->GetMovingBack()->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) return;
	if (Company::Get(v->owner)->settings.vehicle.servint_trains == 0 || !v->NeedsAutomaticServicing()) return;
	if (v->IsChainInDepot()) {
		VehicleServiceInDepot(v);
		return;
	}

	uint max_penalty = _settings_game.pf.yapf.maximum_go_to_depot_penalty;

	FindDepotData tfdd = FindClosestTrainDepot(v, max_penalty * (v->current_order.IsType(OT_GOTO_DEPOT) ? 2 : 1));
	/* Only go to the depot if it is not too far out of our way. */
	if (tfdd.best_length == UINT_MAX || tfdd.best_length > max_penalty * (v->current_order.IsType(OT_GOTO_DEPOT) && v->current_order.GetDestination() == GetFoundTrainDepotID(tfdd) ? 2 : 1)) {
		if (v->current_order.IsType(OT_GOTO_DEPOT)) {
			/* If we were already heading for a depot but it has
			 * suddenly moved farther away, we continue our normal
			 * schedule? */
			v->current_order.MakeDummy();
			SetWindowWidgetDirty(WindowClass::VehicleView, v->index, WID_VV_START_STOP);
		}
		return;
	}

	const DepotID depot = GetFoundTrainDepotID(tfdd);
	/* An automatic diversion must not strand a train in a one-ended
	 * workshop facing away from its scheduled destination. Preview the
	 * normal departure route before replacing the active station order. */
	if (tfdd.buried_depot != DepotID::Invalid() && !(v->current_order.IsType(OT_GOTO_DEPOT) && v->current_order.GetDestination() == depot)) {
		/* The periodic check can reconsider a surface service order en route.
		 * In that case preview the interrupted schedule, not the old workshop. */
		VehicleOrderSaver saved(v);
		if (!v->current_order.IsBaseStationOrder()) {
			const auto *scheduled = v->GetOrder(v->cur_real_order_index);
			if (scheduled == nullptr || !scheduled->IsBaseStationOrder()) return;
			v->current_order = *scheduled;
			v->dest_tile = scheduled->GetLocation(v);
		}
		const auto *workshop = Depot::Get(depot);
		const auto onward = PlanBuriedRailDepotDeparture(*v, workshop->xy, workshop->buried_level);
		if (onward.size() < 2 || (IsBuriedPortal(onward[1]) && !IsBuriedPortalExit(onward[1]))) return;
	}

	if (v->current_order.IsType(OT_GOTO_DEPOT) &&
			v->current_order.GetDestination() != depot &&
			!Chance16(3, 16)) {
		return;
	}

	v->gv_flags.Set(GroundVehicleFlag::SuppressImplicitOrders);
	v->current_order.MakeGoToDepot(depot, {OrderDepotTypeFlag::Service}, ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS,
			tfdd.buried_depot == DepotID::Invalid() ? ODATFB_NEAREST_DEPOT : ODATF_SERVICE_ONLY);
	v->dest_tile = tfdd.tile;
	SetWindowWidgetDirty(WindowClass::VehicleView, v->index, WID_VV_START_STOP);

	for (Train *u = v; u != nullptr; u = u->Next()) {
		u->flags.Reset(VehicleRailFlag::BeyondPlatformEnd);
	}
}

/** Update day counters of the train vehicle. */
void Train::OnNewDay()
{
	if (!EconTime::UsingWallclockUnits()) AgeVehicle(this);
	EconomyAgeVehicle(this);

	if ((++this->day_counter & 7) == 0) DecreaseVehicleValue(this);
}

void Train::OnPeriodic()
{
	/* The pool walk visits every vehicle. Only the consist's primary may run
	 * the per-consist periodic work; the physical chain head can be a front
	 * wagon after an in-place reversal and has unitnumber 0. */
	if (this != this->Primary()) return;

	if (this->IsPrimaryVehicle()) {
		CheckIfTrainNeedsService(this);

		CheckOrders(this);

		/* update destination */
		if (this->current_order.IsType(OT_GOTO_STATION)) {
			const Station *st = Station::GetIfValid(this->current_order.GetDestination().ToStationID());
			if (st != nullptr && st->train_station.tile != INVALID_TILE) this->dest_tile = st->train_station.tile;
		}

		if (this->running_ticks != 0) {
			/* running costs */
			CommandCost cost(ExpensesType::TrainRun, this->GetRunningCost() * this->running_ticks / (DAYS_IN_YEAR  * DAY_TICKS));

			/* sharing fee */
			PayDailyTrackSharingFee(this);

			this->profit_this_year -= cost.GetCost();
			this->running_ticks = 0;

			SubtractMoneyFromCompanyFract(this->owner, cost);

			SetWindowDirty(WindowClass::VehicleDetails, this->index);
			DirtyVehicleListWindowForVehicle(this);
		}
	}
	if (this->IsEngine() || this->IsMultiheaded()) {
		CheckVehicleBreakdown(this);
	}
}

/**
 * Get the tracks of the train vehicle.
 * @return Current tracks of the vehicle.
 */
Trackdir Train::GetVehicleTrackdir() const
{
	if (this->vehstatus.Test(VehState::Crashed)) return INVALID_TRACKDIR;

	if (this->track == TRACK_BIT_DEPOT) {
		/* We'll assume the train is facing outwards */
		return DiagDirToDiagTrackdir(this->GetDepotFacing()); // Train in depot
	}

	if (this->track == TRACK_BIT_WORMHOLE) {
		/* Train in tunnel or on bridge, so just use its direction and make an educated guess
		 * given the track bits on the tunnel/bridge head tile.
		 * If a reachable track piece is reserved, use that, otherwise use the first reachable track piece.
		 */
		TrackBits tracks = GetAcrossTunnelBridgeReservationTrackBits(this->tile);
		if (tracks == TRACK_BIT_NONE) {
			tracks = GetAcrossTunnelBridgeTrackBits(this->tile);
		}
		Track track = FindFirstTrack(tracks);
		if (unlikely(!IsValidTrack(track))) return INVALID_TRACKDIR;
		Trackdir td = TrackExitdirToTrackdir(track, GetTunnelBridgeDirection(this->tile));
		if (GetTunnelBridgeDirection(this->tile) != DirToDiagDir(this->GetMovingDirection())) td = ReverseTrackdir(td);
		return td;
	} else if (this->track & TRACK_BIT_WORMHOLE) {
		return TrackDirectionToTrackdir(FindFirstTrack(this->track & TRACK_BIT_MASK), this->GetMovingDirection());
	}

	return TrackDirectionToTrackdir(FindFirstTrack(this->track), this->GetMovingDirection());
}

/**
 * Delete a train while it is visible.
 * This happens when a company bankrupts when infrastructure sharing is enabled.
 * @param v The train to delete.
 */
void DeleteVisibleTrain(Train *v)
{
	SCOPE_INFO_FMT([v], "DeleteVisibleTrain: {}", VehicleInfoDumper(v));

	assert(!v->IsVirtual());

	const Train *front = v->GetMovingFront();
	const bool sheltered = front->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot);
	const bool underground = IsTrainOnBuriedRail(front);
	/* Only a joined exit can lead from a buried train onto a surface reservation. */
	Train *leader = v->Primary()->IsPrimaryVehicle() ? v->Primary() : v; // It has booked the way, and it need not be the first vehicle.
	const auto claim = GetExtraplanarReservations().Claims().find(leader->index);
	if (!sheltered && (!underground || (claim != GetExtraplanarReservations().Claims().end() && claim->second.joined_exit != INVALID_TILE))) {
		FreeTrainTrackReservation(leader);
	}
	TileIndex crossing = sheltered || underground ? INVALID_TILE : TrainApproachingCrossingTile(front);

	/* delete train from back to front */
	Train *u;
	Train *prev = v->Last();
	FreeTrainStationPlatformReservation(v);
	do {
		u = prev;
		const bool buried = u->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) || IsTrainOnBuriedRail(u);
		prev = u->Previous();
		if (prev != nullptr) {
			prev->SetNext(nullptr);
			Train::ClearReferencesToRemovedPart(prev->First(), u);
		}

		/* 'u' shouldn't be accessed after it has been deleted */
		TileIndex tile = u->tile;
		TrackBits trackbits = u->track;
		bool in_wormhole = trackbits & TRACK_BIT_WORMHOLE;

		delete u;

		/* Underground pieces are released by the vehicle's claim. The
		 * surface track at this XY may belong to a different train. */
		if (buried) continue;
		if (in_wormhole) {
			/* Vehicle is inside a wormhole, u->track contains no useful value then. */
			if (IsTunnelBridgeWithSignalSimulation(tile)) {
				TileIndex end = GetOtherTunnelBridgeEnd(tile);
				AddSideToSignalBuffer(end, DiagDirection::Invalid, GetTileOwner(tile));
				SetSignalledBridgeTunnelGreenIfClear(tile, end);
			}
		} else {
			Track track = TrackBitsToTrack(trackbits);
			if (HasReservedTracks(tile, trackbits)) UnreserveRailTrack(tile, track);
			if (IsLevelCrossingTile(tile)) UpdateLevelCrossing(tile);
		}

		/* Update signals */
		if (in_wormhole || IsRailDepotTile(tile)) {
			AddSideToSignalBuffer(tile, DiagDirection::Invalid, GetTileOwner(tile));
		} else {
			AddTrackToSignalBuffer(tile, TrackBitsToTrack(trackbits), GetTileOwner(tile));
		}
	} while (prev != nullptr);

	if (crossing != INVALID_TILE) UpdateLevelCrossing(crossing);

	UpdateSignalsInBuffer();
}

static Train *CmdBuildVirtualRailWagon(const Engine *e, ClientID user, bool no_consist_change)
{
	const RailVehicleInfo &rvi = e->VehInfo<RailVehicleInfo>();

	Train *v = Train::Create();

	v->x_pos = 0;
	v->y_pos = 0;

	v->spritenum = rvi.image_index;

	v->engine_type = e->index;
	v->gcache.first_engine = EngineID::Invalid(); // needs to be set before first callback

	v->direction = Direction::W;
	v->tile = {};

	v->owner = _current_company;
	v->track = TRACK_BIT_DEPOT;
	v->flags.Set(VehicleRailFlag::ConsistSpeedReduction);
	v->vehstatus = {VehState::Hidden, VehState::DefaultPalette};
	v->motion_counter = (uint32_t)user;

	v->SetWagon();
	v->SetFreeWagon();
	v->SetVirtual();

	v->cargo_type = e->GetDefaultCargoType();
	v->cargo_cap = rvi.capacity;

	v->railtypes = rvi.railtypes;

	v->build_year = CalTime::CurYear();
	v->sprite_seq.Set(SPR_IMG_QUERY);
	v->random_bits = Random();

	v->group_id = DEFAULT_GROUP;

	AddArticulatedParts(v);

	// Make sure we set EVERYTHING to virtual, even articulated parts.
	for (Train *train_part = v; train_part != nullptr; train_part = train_part->Next()) {
		train_part->SetVirtual();
	}

	if (no_consist_change) return v;

	v->First()->ConsistChanged(CCF_ARRANGE);

	CheckConsistencyOfArticulatedVehicle(v);

	InvalidateVehicleTickCaches();

	return v;
}

Train *BuildVirtualRailVehicle(EngineID eid, StringID &error, ClientID user, bool no_consist_change)
{
	const Engine *e = Engine::GetIfValid(eid);
	if (e == nullptr || e->type != VehicleType::Train) {
		error = STR_ERROR_RAIL_VEHICLE_NOT_AVAILABLE + to_underlying(VehicleType::Train);
		return nullptr;
	}

	const RailVehicleInfo &rvi = e->VehInfo<RailVehicleInfo>();

	/* Check whether the number of vehicles we need to build can be built according to pool space.
	 * If 2 + MAX_ARTICULATED_PARTS are available, then there's no need to call CountArticulatedParts, which is potentially expensive. */
	if (!Vehicle::CanAllocateItem(2 + MAX_ARTICULATED_PARTS)) {
		uint num_vehicles = (rvi.railveh_type == RailVehicleType::Multihead ? 2 : 1) + CountArticulatedParts(eid);
		if (!Train::CanAllocateItem(num_vehicles)) {
			error = STR_ERROR_TOO_MANY_VEHICLES_IN_GAME;
			return nullptr;
		}
	}

	RegisterGameEvents(GEF_VIRT_TRAIN);

	if (rvi.railveh_type == RailVehicleType::Wagon) {
		return CmdBuildVirtualRailWagon(e, user, no_consist_change);
	}

	Train *v = Train::Create();

	v->x_pos = 0;
	v->y_pos = 0;

	v->direction = Direction::W;
	v->tile = {};
	v->owner = _current_company;
	v->track = TRACK_BIT_DEPOT;
	v->flags.Set(VehicleRailFlag::ConsistSpeedReduction);
	v->vehstatus = {VehState::Hidden, VehState::Stopped, VehState::DefaultPalette};
	v->spritenum = rvi.image_index;
	v->cargo_type = e->GetDefaultCargoType();
	v->cargo_cap = rvi.capacity;
	v->last_station_visited = StationID::Invalid();
	v->motion_counter = (uint32_t)user;

	v->engine_type = e->index;
	v->gcache.first_engine = EngineID::Invalid(); // needs to be set before first callback

	v->reliability = e->reliability;
	v->reliability_spd_dec = e->reliability_spd_dec;
	v->max_age = e->GetLifeLengthInDays();

	v->SetServiceInterval(Company::Get(_current_company)->settings.vehicle.servint_trains);
	v->SetServiceIntervalIsPercent(Company::Get(_current_company)->settings.vehicle.servint_ispercent);
	v->vehicle_flags.Set(VehicleFlag::AutomateTimetable, Company::Get(_current_company)->settings.vehicle.auto_timetable_by_default);
	v->vehicle_flags.Set(VehicleFlag::TimetableSeparation, Company::Get(_current_company)->settings.vehicle.auto_separation_by_default);

	v->railtypes = rvi.railtypes;

	v->build_year = CalTime::CurYear();
	v->sprite_seq.Set(SPR_IMG_QUERY);
	v->random_bits = Random();

	v->group_id = DEFAULT_GROUP;

	v->SetFrontEngine();
	v->SetEngine();
	v->SetVirtual();

	if (rvi.railveh_type == RailVehicleType::Multihead) {
		AddRearEngineToMultiheadedTrain(v);
	} else {
		AddArticulatedParts(v);
	}

	// Make sure we set EVERYTHING to virtual, even articulated parts.
	for (Train *train_part = v; train_part != nullptr; train_part = train_part->Next()) {
		train_part->SetVirtual();
	}

	if (no_consist_change) return v;

	v->ConsistChanged(CCF_ARRANGE);

	CheckConsistencyOfArticulatedVehicle(v);

	InvalidateVehicleTickCaches();

	return v;
}

/**
 * Build a virtual train vehicle.
 * @param flags for command
 * @param eid vehicle type being built.
 * @param cargo refit cargo type.
 * @param client_id User
 * @param move_target Where to move the virtual train vehicle after construction
 * @return the cost of this operation or an error
 */
CommandCost CmdBuildVirtualRailVehicle(DoCommandFlags flags, EngineID eid, CargoType cargo, ClientID client, VehicleID move_target)
{
	if (!IsEngineBuildable(eid, VehicleType::Train, _current_company)) {
		return CommandCost(STR_ERROR_RAIL_VEHICLE_NOT_AVAILABLE + to_underlying(VehicleType::Train));
	}

	/* Validate the cargo type. */
	if (cargo >= NUM_CARGO && cargo != INVALID_CARGO) return CMD_ERROR;

	CommandCost cost;

	if (flags.Test(DoCommandFlag::Execute)) {
		StringID err = INVALID_STRING_ID;
		Train *train = BuildVirtualRailVehicle(eid, err, client, false);

		if (train == nullptr) {
			return CommandCost(err);
		}

		cost.SetResultData(train->index);

		if (cargo != INVALID_CARGO) {
			CargoType default_cargo = Engine::Get(eid)->GetDefaultCargoType();
			if (default_cargo != cargo) {
				CommandCost refit_res = CmdRefitVehicle(flags, train->index, cargo, 0, false, false, 0);
				if (!refit_res.Succeeded()) {
					Command<Commands::SellVehicle>::Do(flags, train->tile, train->index, SellVehicleFlags::VirtualOnly, client);
					return refit_res;
				}
			}
		}

		if (move_target != VehicleID::Invalid()) {
			Train *move_target_train = Train::GetIfValid(move_target);

			CommandCost move_result = CMD_ERROR;
			if (move_target_train != nullptr) {
				move_result = Command<Commands::MoveVirtualRailVehicle>::Do(flags, train->index, move_target_train->GetLastUnit()->index, MoveRailVehicleFlags::Virtual);
			}

			if (move_result.Failed()) {
				Command<Commands::SellVehicle>::Do(flags, train->tile, train->index, SellVehicleFlags::VirtualOnly, client);
				return move_result;
			}
		}
	}

	return cost;
}

void ClearVehicleWindows(const Train *v)
{
	if (v->IsPrimaryVehicle()) {
		CloseWindowById(WindowClass::VehicleView, v->index);
		CloseWindowById(WindowClass::VehicleOrders, v->index);
		CloseWindowById(WindowClass::VehicleRefit, v->index);
		CloseWindowById(WindowClass::VehicleDetails, v->index);
		CloseWindowById(WindowClass::VehicleTimetable, v->index);
		CloseWindowById(WindowClass::ScheduledDispatchSlots, v->index);
		CloseWindowById(WindowClass::VehicleCargoTypeLoadOrders, v->index);
		CloseWindowById(WindowClass::VehicleCargoTypeUnloadOrders, v->index);
		CloseWindowById(WindowClass::VehicleOrderImportErrors, v->index);
	}
}

/**
 * Issue a start/stop command
 * @param v a vehicle
 * @param evaluate_callback shall the start/stop callback be evaluated?
 * @return success or error
 */
static inline CommandCost CmdStartStopVehicle(const Vehicle *v, bool evaluate_callback)
{
	return CmdStartStopVehicle({DoCommandFlag::Execute, DoCommandFlag::AutoReplace}, v->index, evaluate_callback);
}

/**
* Replace a vehicle based on a template replacement order.
* @param flags type of operation
* @param incoming the incoming train to replace.
* @param outgoing the replaced train, or incoming.
* @return the cost of this operation or an error
*/
static CommandCost CmdTemplateReplaceVehicle(DoCommandFlags flags, Train *incoming, Train *&outgoing)
{
	Train *old_primary = incoming->Primary();
	Train *old_head = incoming->First();
	outgoing = old_primary;
	TemplateVehicle *tv = GetTemplateVehicleByGroupIDRecursive(old_primary->group_id);
	if (tv == nullptr) return CMD_ERROR;
	tv = tv->First();
	for (const TemplateVehicle *p = tv; p != nullptr; p = p->Next()) {
		CommandCost owner = CheckOwnership(p->owner);
		if (owner.Failed()) return owner;
	}
	if (tv->IsReplaceOldOnly() && !old_primary->NeedsAutorenewing(Company::Get(old_primary->owner), false)) return CommandCost();
	const TBTRDiffFlags diff = TrainTemplateDifference(old_head, tv);
	if (diff == TBTRDF_NONE) return CommandCost();
	if (tv->IsFreeWagonChain()) return CommandCost(STR_TMPL_ERROR_NOT_RUNNABLE);
	const bool refit_to_template = tv->refit_as_template;
	const bool need_replacement = (diff & TBTRDF_CONSIST) != 0;
	const bool was_stopped = old_primary->vehstatus.Test(VehState::Stopped);
	const bool driving_backwards = old_primary->vehicle_flags.Test(VehicleFlag::DrivingBackwards);
	const TileIndex tile = old_head->tile;
	const DoCommandFlags query_flags = DoCommandFlags{flags}.Reset(DoCommandFlag::Execute) | DoCommandFlag::AutoReplace;
	CommandCost buy(ExpensesType::NewVehicles);
	CargoType stored_cargo = INVALID_CARGO;
	for (Train *p = old_head; p != nullptr; p = p->Next()) {
		if (p->cargo_type != INVALID_CARGO && p->cargo_cap > 0) { stored_cargo = p->cargo_type; break; }
	}
	std::vector<const TemplateVehicle *> template_units;
	for (const TemplateVehicle *p = tv; p != nullptr; p = p->Next()) {
		const TemplateVehicle *main = p->GetUnitMain();
		if (main == nullptr || main->IsArticulatedPart() || main->IsRearDualheaded()) return CMD_ERROR;
		if (std::find(template_units.begin(), template_units.end(), main) == template_units.end()) template_units.push_back(main);
	}
	std::vector<Train *> available = CollectTrainPurchasedUnits(old_head);
	TemplateDepotVehicles depot_vehicles;
	if (need_replacement && tv->IsSetReuseDepotVehicles()) depot_vehicles.Init(tile);

	/* CMD_NO_TEST keeps an approximate estimate. Never execute a purchase with
	 * refitting, stop command or refit merely to query original vehicles. */
	if (!flags.Test(DoCommandFlag::Execute)) {
		for (const TemplateVehicle *source : template_units) {
			Train *unit = nullptr;
			auto found = std::find_if(available.begin(), available.end(), [source](Train *u) { return u->engine_type == source->engine_type; });
			if (found != available.end()) { unit = *found; available.erase(found); }
			if (unit == nullptr && tv->IsSetReuseDepotVehicles()) {
				unit = depot_vehicles.ContainsEngine(source->engine_type, old_head);
				if (unit != nullptr) depot_vehicles.RemoveVehicle(unit->index);
			}
			if (unit == nullptr) buy.AddCost(BuildReplacementAtDepot(query_flags, *old_head, source->engine_type));
			CargoType cargo = refit_to_template ? source->cargo_type : stored_cargo;
			if (cargo < NUM_CARGO && (unit == nullptr || unit->cargo_type != cargo || (refit_to_template && unit->cargo_subtype != source->cargo_subtype))) {
				/* Approximate new-purchase refit cost remains zero in this
				 * CMD_NO_TEST estimate; execution queries actual built members. */
				if (unit != nullptr && unit->Primary()->IsStoppedInDepot()) {
					std::vector<std::pair<Train *, NewGRFCache>> caches;
					for (Train *part = unit->First(); part != nullptr; part = part->Next()) caches.emplace_back(part, part->grf_cache);
					SavedRandomSeeds query_seeds;
					SaveRandomSeeds(&query_seeds);
					buy.AddCost(Command<Commands::RefitVehicle>::Do(query_flags, unit->index, cargo, refit_to_template ? source->cargo_subtype : 0, false, false, 1));
					for (const auto &[part, cache] : caches) part->grf_cache = cache;
					RestoreRandomSeeds(query_seeds);
				}
			}
		}
		if (!tv->IsSetKeepRemainingVehicles()) {
			for (Train *p = old_head; p != nullptr; p = p->Next()) {
				Train *main = p->IsRearDualheaded() ? p->other_multiheaded_part : Train::From(p->GetUnitMain());
				if (std::find(available.begin(), available.end(), main) != available.end()) buy.AddCost(-p->value);
			}
		}
		if (buy.Failed()) buy.MultiplyCost(0);
		return buy;
	}

	/* No cargo packets or identity resources are touched before commit. Save
	 * full original and provisional chains, including callback caches/markers. */
	struct Snapshot {
		Train *u, *next, *previous, *first, *last, *primary;
		Vehicle *unit_main;
		uint8_t subtype;
		VehicleRailFlags flags;
		VehicleFlags vehicle_flags;
		NewGRFCache grf_cache;
		TrainCache tcache;
		GroundVehicleCache gcache;
		VehicleCache vcache;
		decltype(old_head->vehstatus) vehstatus;
		CargoType cargo_type;
		uint8_t cargo_subtype;
		uint16_t cargo_cap, refit_cap;
		Direction direction;
		GroundVehicleFlags gv_flags;
		RailTypes railtypes, compatible_railtypes;
		uint8_t acceleration;
		decltype(old_head->colourmap) colourmap;
	};
	std::vector<Snapshot> snapshots;
	std::vector<std::pair<Train *, std::vector<uint32_t>>> routes;
	std::vector<Train *> counted_primaries, new_units;
	bool counts_removed = false;
	bool committed = false;
	SavedRandomSeeds seeds;
	SaveRandomSeeds(&seeds);
	auto save_chain = [&](Train *head) -> CommandCost {
		head = head->First();
		if (std::any_of(routes.begin(), routes.end(), [head](const auto &r) { return r.first == head; })) return CommandCost();
		for (Train *p = head; p != nullptr; p = p->Next()) {
			CommandCost owner = CheckOwnership(p->owner);
			if (owner.Failed()) return owner;
			if (p->tile != tile || p->track != TRACK_BIT_DEPOT || p->IsVirtual() || !SameDepotLayer(*old_head, *p)) return CMD_ERROR;
		}
		Train *primary = head->Primary();
		if (primary->IsPrimaryVehicle() && std::find(counted_primaries.begin(), counted_primaries.end(), primary) == counted_primaries.end()) counted_primaries.push_back(primary);
		routes.emplace_back(head, head->early_route);
		for (Train *p = head; p != nullptr; p = p->Next()) snapshots.push_back({p, p->Next(), p->Previous(), p->First(), p->Last(), p->Primary(),
			p->HasUnitMain() ? p->GetUnitMain() : nullptr, p->subtype, p->flags, p->vehicle_flags,
			p->grf_cache, p->tcache, p->gcache, p->vcache, p->vehstatus, p->cargo_type, p->cargo_subtype,
			p->cargo_cap, p->refit_cap, p->direction, p->gv_flags, p->railtypes, p->compatible_railtypes, p->acceleration, p->colourmap});
		return CommandCost();
	};
	auto rollback = scope_guard([&]() {
		if (committed) return;
		for (const Snapshot &s : snapshots) {
			s.u->SetNextRaw(s.next); s.u->SetPreviousRaw(s.previous);
			s.u->SetFirst(s.first); s.u->SetLast(s.last); s.u->SetPrimary(s.primary); s.u->SetUnitMain(s.unit_main);
			s.u->subtype = s.subtype; s.u->flags = s.flags; s.u->vehicle_flags = s.vehicle_flags;
			s.u->grf_cache = s.grf_cache; s.u->tcache = s.tcache; s.u->gcache = s.gcache; s.u->vcache = s.vcache;
			s.u->vehstatus = s.vehstatus; s.u->cargo_type = s.cargo_type; s.u->cargo_subtype = s.cargo_subtype;
			s.u->cargo_cap = s.cargo_cap; s.u->refit_cap = s.refit_cap; s.u->direction = s.direction;
			s.u->gv_flags = s.gv_flags; s.u->railtypes = s.railtypes; s.u->compatible_railtypes = s.compatible_railtypes;
			s.u->acceleration = s.acceleration; s.u->colourmap = s.colourmap;
		}
		for (const auto &[head, route] : routes) { head->early_route = route; ResetChainNonFrontMarkers(head); }
		if (counts_removed) for (Train *primary : counted_primaries) GroupStatistics::CountVehicle(primary, 1);
		/* Only fresh isolated purchases are deleted, after restoring every link. */
		for (Train *unit : new_units) delete unit->First();
		RestoreRandomSeeds(seeds);
		InvalidateVehicleTickCaches();
	});
	CommandCost result = save_chain(old_head);
	if (result.Failed()) return result;
	if (!was_stopped) {
		result = CmdStartStopVehicle(query_flags, old_primary->index, true);
		if (result.Failed()) return result;
	}
	/* Staging a stop bit is reversible; executing a stop would reset schedules,
	 * separation and reservation state before the replacement is known valid. */
	old_primary->vehstatus.Set(VehState::Stopped);
	TemplateTrainMapping bindings;
	for (const TemplateVehicle *source : template_units) {
		Train *unit = nullptr;
		auto found = std::find_if(available.begin(), available.end(), [source](Train *u) { return u->engine_type == source->engine_type; });
		if (found != available.end()) { unit = *found; available.erase(found); }
		if (unit == nullptr && tv->IsSetReuseDepotVehicles()) {
			unit = depot_vehicles.ContainsEngine(source->engine_type, old_head);
			if (unit != nullptr) {
				result = save_chain(unit);
				if (result.Failed()) return result;
				depot_vehicles.RemoveVehicle(unit->index);
			}
		}
		if (unit == nullptr) {
			CommandCost purchased = BuildReplacementAtDepot(flags | DoCommandFlag::AutoReplace, *old_head, source->engine_type);
			if (purchased.Failed()) return purchased;
			auto id = purchased.GetResultData<VehicleID>();
			if (!id.has_value()) return CMD_ERROR;
			unit = Train::From(Train::Get(*id)->GetUnitMain());
			new_units.push_back(unit);
			result = save_chain(unit);
			if (result.Failed()) return result;
			buy.AddCost(purchased.GetCost());
		}
		bindings.emplace_back(source, unit);
	}
	std::vector<Train *> members;
	result = BuildTemplateTrainLayout(tv, bindings, members);
	if (result.Failed()) return result;
	TemplateTrainMapping mapping;
	Train *new_primary = nullptr;
	for (const auto &[source, unit] : bindings) {
		std::vector<const TemplateVehicle *> old_parts;
		std::vector<Train *> new_parts;
		const TemplateVehicle *rear = nullptr;
		for (const TemplateVehicle *p = tv; p != nullptr; p = p->Next()) {
			if (p->GetUnitMain() != source) continue;
			if (p->IsRearDualheaded()) rear = p; else old_parts.push_back(p);
		}
		for (Train *p = unit->First(); p != nullptr; p = p->Next()) {
			Train *main = p->IsRearDualheaded() ? p->other_multiheaded_part : Train::From(p->GetUnitMain());
			if (main == unit && !p->IsRearDualheaded()) new_parts.push_back(p);
		}
		if (old_parts.empty() || new_parts.empty()) return CMD_ERROR;
		if (old_parts.front() != source) std::reverse(old_parts.begin(), old_parts.end());
		if (new_parts.front() != unit) std::reverse(new_parts.begin(), new_parts.end());
		for (size_t i = 0; i < new_parts.size(); ++i) mapping.emplace_back(old_parts[std::min(i, old_parts.size() - 1)], new_parts[i]);
		if (rear != nullptr && unit->other_multiheaded_part != nullptr) mapping.emplace_back(rear, unit->other_multiheaded_part);
		if (tv->Primary() != nullptr && tv->Primary()->GetUnitMain() == source) {
			for (const auto &[old, part] : mapping) if (old == tv->Primary() && new_primary == nullptr) new_primary = part;
			if (new_primary == nullptr) new_primary = unit;
		}
	}
	if (new_primary == nullptr) return CMD_ERROR;
	/* Captured old and built identities are counted exactly once before bind. */
	for (Train *primary : counted_primaries) GroupStatistics::CountVehicle(primary, -1);
	counts_removed = true;
	for (const auto &[source, part] : mapping) {
		part->flags.Set(VehicleRailFlag::Flipped, HasBit(source->ctrl_flags, TVCF_REVERSED));
		part->vehstatus.Set(VehState::Stopped);
		part->vehicle_flags.Set(VehicleFlag::DrivingBackwards, driving_backwards &&
			(_settings_game.difficulty.train_flip_reverse_allowed == TrainFlipReversingAllowed::None || members.back()->CanLeadTrain()));
	}
	result = RebuildTrainDepotLayout(members, new_primary, CCF_ARRANGE | ConsistChangeFlag::CheckOnly);
	if (result.Failed()) return result;
	/* Native only-this refit queries validate/cost each physical member without
	 * executing RefitVehicle's immediate cargo truncation. */
	for (const auto &[source, part] : mapping) {
		if (!refit_to_template && !need_replacement) continue;
		const CargoType cargo = refit_to_template ? source->cargo_type : stored_cargo;
		const uint8_t subtype = refit_to_template ? source->cargo_subtype : 0;
		if (cargo >= NUM_CARGO || !part->GetEngine()->CanCarryCargo() || (part->cargo_type == cargo && part->cargo_subtype == subtype)) continue;
		result = Command<Commands::RefitVehicle>::Do(query_flags, part->index, cargo, subtype, false, true, 0);
		if (result.Failed()) return result;
		buy.AddCost(result.GetCost());
		const Engine *engine = part->GetEngine();
		if (!engine->info.refit_mask.Test(cargo) || ((cargo == RV_TRANSPORT_CARGO_SLOT || cargo == RAIL_TRANSPORT_CARGO_SLOT) && !RVTransportEngineMayBeRefitToVehicles(engine))) continue;
		const uint8_t actual_subtype = subtype == 0xFF ? GetBestFittingSubType(part, part, cargo) : subtype;
		part->refit_cap = part->cargo_type == cargo ? part->refit_cap : 0;
		part->cargo_type = cargo;
		part->cargo_subtype = actual_subtype;
		members.front()->InvalidateNewGRFCacheOfChain();
	}
	result = RebuildTrainDepotLayout(members, new_primary, CCF_ARRANGE | ConsistChangeFlag::CheckOnly);
	if (result.Failed()) return result;

	struct Remainder {
		Train *primary;
		std::vector<Train *> members;
		bool sell, incoming, engine;
		UnitID number = 0;
	};
	std::vector<Remainder> remainders;
	for (const auto &[head, route] : routes) {
		std::vector<Train *> omitted;
		for (const Snapshot &s : snapshots) if (s.first == head && std::find(members.begin(), members.end(), s.u) == members.end()) omitted.push_back(s.u);
		if (omitted.empty()) continue;
		if (head != old_head) {
			Train *primary = Train::From(omitted.front()->GetUnitMain());
			remainders.push_back({primary, std::move(omitted), false, false, false});
			continue;
		}
		std::vector<Train *> wagons;
		for (Train *unit : available) {
			std::vector<Train *> parts;
			for (Train *p : omitted) {
				Train *main = p->IsRearDualheaded() ? p->other_multiheaded_part : Train::From(p->GetUnitMain());
				if (main == unit && !p->IsRearDualheaded()) parts.push_back(p);
			}
			if (parts.empty()) return CMD_ERROR;
			if (unit->other_multiheaded_part != nullptr) parts.push_back(unit->other_multiheaded_part);
			if (!tv->IsSetKeepRemainingVehicles() || unit->IsEngine()) remainders.push_back({unit, std::move(parts), !tv->IsSetKeepRemainingVehicles(), true, unit->IsEngine()});
			else wagons.insert(wagons.end(), parts.begin(), parts.end());
		}
		if (!wagons.empty()) {
			Train *primary = Train::From(wagons.front()->GetUnitMain());
			remainders.push_back({primary, std::move(wagons), false, true, false});
		}
	}
	for (Remainder &r : remainders) {
		if (r.sell) {
			for (size_t i = 0; i < r.members.size(); ++i) {
				r.members[i]->SetNextRaw(i + 1 < r.members.size() ? r.members[i + 1] : nullptr);
				r.members[i]->SetPreviousRaw(i > 0 ? r.members[i - 1] : nullptr);
				r.members[i]->SetFirst(r.members.front()); r.members[i]->SetLast(r.members.back());
			}
			ResetChainNonFrontMarkers(r.members.front());
			BindTrainPrimary(r.members.front(), r.primary);
		} else {
			result = RebuildTrainDepotLayout(r.members, r.primary, CCF_ARRANGE | ConsistChangeFlag::CheckOnly);
			if (result.Failed()) return result;
		}
		r.primary->vehstatus.Set(VehState::Stopped);
		if (r.sell) {
			result = Command<Commands::SellVehicle>::Do(query_flags, tile, r.primary->index, SellVehicleFlags::SellChain, ClientID::Invalid);
			if (result.Failed()) return result;
			buy.AddCost(result.GetCost());
		}
	}
	{
		/* Old primary can now be inside the proposed layout, without a marker. */
		AutoRestoreBackup old_subtype(old_primary->subtype, old_primary->subtype);
		if (old_primary->IsEngine()) old_primary->SetFrontEngine(); else old_primary->SetFrontWagon();
		result = CopyHeadSpecificThings(old_primary, new_primary, query_flags, !was_stopped);
	}
	if (result.Failed()) return result;
	if (!CheckCompanyHasMoney(buy)) return CommandCost(STR_ERROR_NOT_ENOUGH_CASH_REQUIRES_CURRENCY);
	Company *company = Company::Get(old_primary->owner);
	FreeUnitIDGenerator numbers = company->freeunits[VehicleType::Train];
	for (Train *primary : counted_primaries) if (primary != old_primary && primary->unitnumber != 0) numbers.ReleaseID(primary->unitnumber);
	uint final_count = company->group_all[VehicleType::Train].num_vehicle + 1;
	for (Remainder &r : remainders) {
		if (r.sell || !r.engine) continue;
		if (final_count >= _settings_game.vehicle.max_trains) return CommandCost(STR_ERROR_TOO_MANY_VEHICLES_IN_GAME);
		++final_count;
		r.number = numbers.NextID();
		if (r.number == 0 || r.number == UINT16_MAX) return CommandCost(STR_ERROR_TOO_MANY_VEHICLES_IN_GAME);
		numbers.UseID(r.number);
	}

	/* Commit barrier. No snapshots are restored after identity/cargo moves or
	 * deletion. All fallible native checks and number planning have succeeded. */
	committed = true;
	RegisterGameEvents(GEF_TBTR_REPLACEMENT);
	if (old_primary != new_primary) {
		MoveTrainIdentity(old_primary, new_primary);
		extern void ChangeVehicleViewports(VehicleID from_index, VehicleID to_index);
		extern void ChangeVehicleNews(VehicleID from_index, VehicleID to_index);
		ChangeVehicleViewports(old_primary->index, new_primary->index);
		ChangeVehicleViewWindow(old_primary->index, new_primary->index);
		ChangeVehicleNews(old_primary->index, new_primary->index);
	} else SetTrainGroupID(new_primary, new_primary->group_id);
	for (Train *primary : counted_primaries) {
		if (primary == new_primary) continue;
		OrderBackup::ClearVehicle(primary);
		DeleteVehicleOrders(primary); primary->ReleaseUnitNumber(); primary->name.clear();
		primary->execute_schedule_stack.clear(); primary->dispatch_records.clear();
		primary->profit_this_year = primary->profit_last_year = primary->profit_lifetime = 0;
		primary->ClearFrontEngine(); primary->ClearFrontWagon();
	}
	BindTrainPrimary(members.front(), new_primary);
	GroupStatistics::CountVehicle(new_primary, 1);
	for (Remainder &r : remainders) {
		SetTrainGroupID(r.primary, DEFAULT_GROUP);
		if (r.sell || !r.engine) {
			for (Train *p : r.members) { p->ClearFrontEngine(); p->ClearFrontWagon(); p->ClearFreeWagon(); }
			r.members.front()->SetFreeWagon();
		} else {
			BindTrainPrimary(r.members.front(), r.primary);
			r.primary->unitnumber = company->freeunits[VehicleType::Train].UseID(r.number);
			GroupStatistics::CountVehicle(r.primary, 1);
		}
	}
	/* Preserve the ORIGINAL cargo key of packets on refitted physical parts.
	 * They must not become the new refit cargo merely by changing metadata. */
	struct HeldCargo { CargoType type; uint8_t subtype; std::unique_ptr<VehicleCargoList> cargo; };
	std::vector<HeldCargo> held;
	for (const Snapshot &s : snapshots) {
		if (std::find(members.begin(), members.end(), s.u) == members.end() || s.u->cargo_type == s.cargo_type || s.u->cargo.TotalCount() == 0) continue;
		held.push_back({s.cargo_type, s.cargo_subtype, std::make_unique<VehicleCargoList>()});
		s.u->cargo.Shift(s.u->cargo.TotalCount(), held.back().cargo.get());
	}
	Train *final_head = members.front();
	final_head->InvalidateNewGRFCacheOfChain();
	for (Train *p : members) { p->cargo_cap = p->GetEngine()->DetermineCapacity(p); p->refit_cap = std::min(p->refit_cap, p->cargo_cap); }
	CheckCargoCapacity(final_head);
	auto transfer = [&](VehicleCargoList &cargo, CargoType type, uint8_t subtype) {
		for (Train *dest : members) {
			if (cargo.TotalCount() == 0) break;
			if (dest->cargo_type != type || dest->cargo_subtype != subtype || dest->cargo.TotalCount() >= dest->cargo_cap) continue;
			cargo.Shift(std::min<uint>(cargo.TotalCount(), dest->cargo_cap - dest->cargo.TotalCount()), &dest->cargo);
		}
	};
	for (HeldCargo &h : held) transfer(*h.cargo, h.type, h.subtype);
	for (Remainder &r : remainders) if (r.incoming) for (Train *p : r.members) transfer(p->cargo, p->cargo_type, p->cargo_subtype);
	final_head->ConsistChanged(CCF_ARRANGE);
	outgoing = new_primary;
	for (Remainder &r : remainders) {
		if (!r.sell) {
			r.members.front()->InvalidateNewGRFCacheOfChain();
			for (Train *p : r.members) p->cargo_cap = p->GetEngine()->DetermineCapacity(p);
			CheckCargoCapacity(r.members.front()); r.members.front()->ConsistChanged(CCF_ARRANGE);
			continue;
		}
		Train *unit = r.primary;
		r.primary = nullptr; r.members.clear();
		CommandCost sold = Command<Commands::SellVehicle>::Do(flags | DoCommandFlag::AutoReplace, tile, unit->index, SellVehicleFlags::SellChain, ClientID::Invalid);
		assert(sold.Succeeded());
		if (sold.Failed()) return sold; // Never restore pointers of already sold units.
	}
	if (!was_stopped) {
		result = CmdStartStopVehicle(flags | DoCommandFlag::AutoReplace, new_primary->index, false);
		if (result.Failed()) return result;
		buy.AddCost(result.GetCost());
	}
	InvalidateVehicleDepotWindow(new_primary);
	InvalidateVehicleListWindows(VehicleType::Train);
	SetWindowClassesDirty(WindowClass::TemplateReplacementGuiMain);
	InvalidateVehicleTickCaches();
	return buy;
}

/**
* Replace a vehicle based on a template replacement order.
* @param flags type of operation
* @param veh_id the ID of the vehicle to replace.
* @return the cost of this operation or an error
*/
CommandCost CmdTemplateReplaceVehicle(DoCommandFlags flags, VehicleID veh_id)
{
	Train *incoming = Train::GetIfValid(veh_id);
	if (incoming == nullptr || incoming->Primary() != incoming || !incoming->IsPrimaryVehicle() || !incoming->IsChainInDepot()) return CMD_ERROR;
	CommandCost control = CheckVehicleControlAllowed(incoming);
	if (control.Failed()) return control;
	/* An owned controller does not authorize replacing a foreign prefix. */
	for (Train *part = incoming->First(); part != nullptr; part = part->Next()) {
		CommandCost owner = CheckOwnership(part->owner);
		if (owner.Failed()) return owner;
	}
	Train *outgoing = incoming;
	CommandCost cost = CmdTemplateReplaceVehicle(flags, incoming, outgoing);
	cost.SetResultData(outgoing->index);
	return cost;
}

void TrainRoadVehicleCrashBreakdown(Vehicle *v)
{
	Train *t = Train::From(v)->Primary();
	t->breakdown_ctr = 2;
	t->flags.Set(VehicleRailFlag::ConsistBreakdown);
	t->breakdown_delay = 255;
	t->breakdown_type = BREAKDOWN_RV_CRASH;
	t->breakdown_severity = 0;
	t->reliability = 0;
}

void TrainBrakesOverheatedBreakdown(Vehicle *v, int speed, int max_speed)
{
	if (v->type != VehicleType::Train) return;
	Train *t = Train::From(v)->Primary();
	if (t->breakdown_ctr != 0 || t->vehstatus.Test(VehState::Crashed)) return;

	if (unlikely(HasBit(_misc_debug_flags, MDF_OVERHEAT_BREAKDOWN_OPEN_WIN)) && !IsHeadless()) {
		ShowVehicleViewWindow(t);
	}

	t->crash_anim_pos = static_cast<uint16_t>(std::min<uint>(1500, t->crash_anim_pos + Clamp(((speed - max_speed) * speed) / 2, 0, 500)));
	if (t->crash_anim_pos < 1500) return;

	t->breakdown_ctr = 2;
	t->flags.Set(VehicleRailFlag::ConsistBreakdown);
	t->breakdown_delay = 255;
	t->breakdown_type = BREAKDOWN_BRAKE_OVERHEAT;
	t->breakdown_severity = 0;
}

int GetTrainRealisticAccelerationAtSpeed(const int speed, const int mass, const uint32_t cached_power, const uint32_t max_te, const uint32_t air_drag, const RailTypes railtypes)
{
	const int64_t power = cached_power * 746ll;
	int64_t resistance = 0;

	const bool maglev = GetAccelerationTypeRailTypes(VehicleAccelerationModel::Maglev).All(railtypes);

	if (!maglev) {
		/* Static resistance plus rolling friction. */
		resistance = 10 * mass;
		resistance += (int64_t)mass * (int64_t)(15 * (512 + speed) / 512);
	}

	const int area = 14;

	resistance += (area * air_drag * speed * speed) / 1000;

	int64_t force;

	if (speed > 0) {
		if (!maglev) {
			/* Conversion factor from km/h to m/s is 5/18 to get [N] in the end. */
			force = power * 18 / (speed * 5);

			if (force > static_cast<int>(max_te)) {
				force = max_te;
			}
		} else {
			force = power / 25;
		}
	} else {
		force = (!maglev) ? std::min<uint64_t>(max_te, power) : power;
		force = std::max(force, (mass * 8) + resistance);
	}

	/* Easy way out when there is no acceleration. */
	if (force == resistance) return 0;

	int acceleration = ClampTo<int32_t>((force - resistance) / (mass * 4));
	acceleration = force < resistance ? std::min(-1, acceleration) : std::max(1, acceleration);

	return acceleration;
}

int GetTrainEstimatedMaxAchievableSpeed(const Train *train, int mass, const int speed_cap)
{
	int max_speed = 0;
	int acceleration;

	if (mass < 1) mass = 1;

	do
	{
		max_speed++;
		acceleration = GetTrainRealisticAccelerationAtSpeed(max_speed, mass, train->gcache.cached_power, train->gcache.cached_max_te, train->gcache.cached_air_drag, train->railtypes);
	} while (acceleration > 0 && max_speed < speed_cap);

	return max_speed;
}

int64_t GetTrainPowerToWeightRatio(const Train *train, int mass)
{
	if (mass < 1) mass = 1;
	return ((int64_t)train->gcache.cached_power * 100) / mass;
}

int64_t GetTrainMaxTractiveEffortToWeightRatio(const Train *train, int mass)
{
	if (mass < 1) mass = 1;
	return ((int64_t)train->gcache.cached_max_te * 100) / mass;
}

static void RecordSignalSpeed(const Train *first, TileIndex tile, uint16_t track, Trackdir direction)
{
	const SignalSpeedKey speed_key = {tile, track, direction};
	if (first->cur_speed < SPEED_ADAPTATION_MIN_SPEED) {
		_signal_speeds.erase(speed_key);
		return;
	}

	SignalSpeedValue speed_value = {};
	speed_value.train_speed = first->cur_speed;
	speed_value.time_stamp = GetSpeedRestrictionTimeout(first);

	_signal_speeds[speed_key] = speed_value;
}

void SetSignalTrainAdaptationSpeed(const Train *v, TileIndex tile, uint16_t track)
{
	RecordSignalSpeed(v->Primary(), tile, track, v->GetVehicleTrackdir());
}

static uint16_t GetTrainAdaptationSpeed(TileIndex tile, uint16_t track, Trackdir last_passing_train_dir)
{
	SignalSpeedKey speed_key = { tile, track, last_passing_train_dir };
	const auto found_speed_restriction = _signal_speeds.find(speed_key);

	if (found_speed_restriction != _signal_speeds.end()) {
		if (found_speed_restriction->second.IsOutOfDate()) {
			_signal_speeds.erase(found_speed_restriction);
			return 0;
		} else {
			return std::max<uint16_t>(25, found_speed_restriction->second.train_speed);
		}
	} else {
		return 0;
	}
}

static void ApplySignalSpeed(Train *consist, TileIndex tile, uint16_t track, Trackdir direction)
{
	uint16_t speed = GetTrainAdaptationSpeed(tile, track, direction);
	if (speed > 0 && consist->lookahead != nullptr) {
		for (const TrainReservationLookAheadItem &item : consist->lookahead->items) {
			if (item.type == TRLIT_SPEED_ADAPTATION && item.end + 1 < consist->lookahead->reservation_end_position) {
				uint16_t signal_speed = GetLowestSpeedTrainAdaptationSpeedAtSignal(TileIndex{item.data_id}, item.data_aux);

				if (signal_speed == 0) {
					/* unrestricted signal ahead, disregard speed adaptation at earlier signal */
					consist->UpdateTrainSpeedAdaptationLimit(0);
					return;
				}
				if (signal_speed > speed) {
					/* signal ahead with higher speed adaptation speed, override speed adaptation at earlier signal */
					speed = signal_speed;
				}
			}
		}
	}

	consist->UpdateTrainSpeedAdaptationLimit(speed);
}

void ApplySignalTrainAdaptationSpeed(Train *v, TileIndex tile, uint16_t track)
{
	ApplySignalSpeed(v->Primary(), tile, track, v->GetVehicleTrackdir());
}

uint16_t GetLowestSpeedTrainAdaptationSpeedAtSignal(TileIndex tile, uint16_t track)
{
	uint16_t lowest_speed = 0;

	SignalSpeedKey speed_key = { tile, track, (Trackdir)0 };
	for (auto iter = _signal_speeds.lower_bound(speed_key); iter != _signal_speeds.end() && iter->first.signal_tile == tile && iter->first.signal_track == track;) {
		if (iter->second.IsOutOfDate()) {
			iter = _signal_speeds.erase(iter);
		} else {
			uint16_t adapt_speed = std::max<uint16_t>(25, iter->second.train_speed);
			if (lowest_speed == 0 || adapt_speed < lowest_speed) lowest_speed = adapt_speed;
			++iter;
		}
	}

	return lowest_speed;
}

VehicleAccelerationModel Train::GetAccelerationTypeFromTrack() const
{
	return GetRailTypeInfo(this->GetRunningRailType())->acceleration_type;
}

uint16_t Train::GetMaxWeight() const
{
	uint16_t weight = CargoSpec::Get(this->cargo_type)->WeightOfNUnitsInTrain(this->GetEngine()->DetermineCapacity(this));

	/* Vehicle weight is not added for articulated parts. */
	if (!this->IsArticulatedPart()) {
		weight += GetVehicleProperty(this, PROP_TRAIN_WEIGHT, RailVehInfo(this->engine_type)->weight);
	}

	/* Powered wagons have extra weight added. */
	if (this->flags.Test(VehicleRailFlag::PoweredWagon)) {
		weight += RailVehInfo(this->gcache.first_engine)->pow_wag_weight;
	}

	return weight;
}

void Train::UpdateTrainSpeedAdaptationLimitInternal(uint16_t speed)
{
	this->signal_speed_restriction = speed;
	if (!this->flags.Test(VehicleRailFlag::SpeedAdaptationExempt)) {
		SetWindowDirty(WindowClass::VehicleDetails, this->index);
	}
}

/**
 * Set train speed restriction
 * @param flags type of operation
 * @param veh_id vehicle
 * @param speed new speed restriction value
 * @return the cost of this operation or an error
 */
CommandCost CmdSetTrainSpeedRestriction(DoCommandFlags flags, VehicleID veh_id, uint16_t speed)
{
	Train *v = Train::GetIfValid(veh_id);
	if (v == nullptr || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckVehicleControlAllowed(v);
	if (ret.Failed()) return ret;

	if (v->vehstatus.Test(VehState::Crashed)) return CommandCost(STR_ERROR_VEHICLE_IS_DESTROYED);

	if (flags.Test(DoCommandFlag::Execute)) {
		if (v->flags.Test(VehicleRailFlag::PendingSpeedRestriction)) {
			_pending_speed_restriction_change_map.erase(v->index);
			v->flags.Reset(VehicleRailFlag::PendingSpeedRestriction);
		}
		v->speed_restriction = speed;

		SetWindowDirty(WindowClass::VehicleDetails, v->index);
	}
	return CommandCost();
}

bool Train::StopFoundAtVehiclePosition() const
{
	ChooseTrainTrackLookAheadState lookahead_state;
	VehicleOrderSaver orders(const_cast<Train *>(this));
	orders.AdvanceOrdersFromVehiclePosition(lookahead_state);
	return HasBit(lookahead_state.flags, CTTLASF_STOP_FOUND);
}

/**
 * Check if this vehicle can lead a train.
 * @return \c true iff this vehicle can lead a train.
 */
bool Train::CanLeadTrain() const
{
	/* NewGRFs can allow unpowered wagons to lead trains. */
	if (this->GetEngine()->info.extra_flags.Test(ExtraEngineFlag::HasCab)) return true;

	/* This might be an articulated engine. */
	if (this->IsArticulatedPart()) {
		return this->GetFirstEnginePart()->IsEngine();
	}

	return this->IsEngine() || this->IsRearDualheaded();
}
/* Transfer only an entirely hidden external consist. Native depot exit performs
 * occupancy, signal and PBS checks on the following tick; no reservation is freed
 * or created here. Rotate every part equally without changing chain/group order. */
bool TransferExternalTrainToEntrance(Train *train, DepotID exit_id, TileIndex expected_tile)
{
 const Depot *exit = Depot::GetIfValid(exit_id);
 if (train == nullptr || !train->IsInExternalTrip() || exit == nullptr || exit->xy != expected_tile ||
   !Depot::IsExternalConnection(exit->xy) || !IsRailDepotTile(exit->xy) || !IsInfraTileUsageAllowed(train->type, train->owner, exit->xy) ||
   !train->compatible_railtypes.Test(GetRailType(exit->xy))) return false;
 Train *head=train->First();const TileIndex origin=train->tile;
 if (!Depot::IsExternalConnection(origin)) return false;
 for(const Train *part=head;part!=nullptr;part=part->Next()) {
  if(part->tile!=origin || part->track!=TRACK_BIT_DEPOT || !part->vehstatus.Test(VehState::Hidden)) return false;
 }
 if(origin==exit->xy)return true;
 const auto entrance=GetRailDepotDirection(exit->xy);
 const uint rotation=(uint(DiagDirToDir(entrance))+8-uint(DiagDirToDir(GetRailDepotDirection(origin))))&7;
 const int x=TileX(exit->xy)*TILE_SIZE+_vehicle_initial_x_fract[entrance];
 const int y=TileY(exit->xy)*TILE_SIZE+_vehicle_initial_y_fract[entrance];
 for(Train *part=head;part!=nullptr;part=part->Next()) {
  part->early_route.clear();
  part->tile=exit->xy;part->x_pos=x;part->y_pos=y;part->z_pos=GetSlopePixelZ(x,y,true);
  part->direction=Direction((uint(part->direction)+rotation)&7);
  part->UpdatePosition();part->Vehicle::UpdateViewport(false);
 }
 head->ConsistChanged(CCF_TRACK);
 InvalidateWindowData(WindowClass::VehicleDepot,origin.base());
 InvalidateWindowData(WindowClass::VehicleDepot,exit->xy.base());
 InvalidateWindowData(WindowClass::ExternalEntrance,origin.base());
 InvalidateWindowData(WindowClass::ExternalEntrance,exit->xy.base());
 DirtyVehicleListWindowForVehicle(train);
 return true;
}
