/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file station_sl.cpp Code handling saving and loading of stations. */

#include "../stdafx.h"
#include "../waypoint_func.h"
#include "../underground_rail.h"
#include "../underground_road.h"
#include "../command_type.h"
#include "../station_base.h"
#include "../waypoint_base.h"
#include "../roadstop_base.h"
#include "../roadveh.h"
#include "../vehicle_base.h"
#include "../newgrf_station.h"
#include "../newgrf_roadstop.h"
#include "../core/math_func.hpp"

#include "saveload.h"
#include "extended_ver_sl.h"
#include "saveload_buffer.h"
#include "table/strings.h"

#include "../bridge_map.h"
#include "../tunnelbridge.h"
#include "../tunnelbridge_map.h"
#include "../map_func.h"
#include "../safeguards.h"

/* Helper for constexpr cpp_offsetof for BaseStation, which is abstract. */
template <>
struct CppOffsetConstruct<BaseStation> {
	using type = Station;
};

static VehicleType _old_last_vehicle_type;
static uint8_t _num_specs;
static uint8_t _num_roadstop_specs;
static uint32_t _num_roadstop_custom_tiles;
static std::vector<TileIndex> _custom_road_stop_tiles;
static std::vector<uint16_t> _custom_road_stop_data;
static std::vector<uint16_t> _station_history_data_dummy;

/**
 * Update the buoy orders to be waypoint orders.
 * @param o the order 'list' to check.
 */
static void UpdateWaypointOrder(Order *o)
{
	if (!o->IsType(OT_GOTO_STATION)) return;

	const Station *st = Station::GetIfValid(o->GetDestination().ToStationID());
	if (st == nullptr || !st->had_vehicle_of_type.Test(StationVehicleType::Waypoint)) return;

	o->MakeGoToWaypoint(o->GetDestination().ToStationID());
}

/**
 * Perform all steps to upgrade from the old station buoys to the new version
 * that uses waypoints. This includes some old saveload mechanics.
 */
void MoveBuoysToWaypoints()
{
	/* Buoy orders become waypoint orders */
	for (OrderList *ol : OrderList::Iterate()) {
		VehicleType vt = ol->GetFirstSharedVehicle()->type;
		if (vt != VehicleType::Ship && vt != VehicleType::Train) continue;

		for (Order *o : ol->Orders()) UpdateWaypointOrder(o);
	}

	for (Vehicle *v : Vehicle::Iterate()) {
		VehicleType vt = v->type;
		if (vt != VehicleType::Ship && vt != VehicleType::Train) continue;

		UpdateWaypointOrder(&v->current_order);
	}

	/* Now make the stations waypoints */
	for (Station *st : Station::Iterate()) {
		if (!st->had_vehicle_of_type.Test(StationVehicleType::Waypoint)) continue;

		StationID index    = st->index;
		TileIndex xy       = st->xy;
		Town *town         = st->town;
		StringID string_id = st->string_id;
		TinyString name    = std::move(st->name);
		CalTime::Date build_date = st->build_date;
		/* TTDPatch could use "buoys with rail station" for rail waypoints */
		bool train         = !st->train_station.IsEmpty();
		TileArea train_st  = st->train_station;

		/* Delete the station, so we can make it a real waypoint. */
		delete st;

		/* Stations and waypoints are in the same pool, so if a station
		 * is deleted there must be place for a Waypoint. */
		assert(Waypoint::CanAllocateItem());
		Waypoint *wp   = Waypoint::CreateAtIndex(index, xy);
		wp->town       = town;
		wp->string_id  = train ? STR_SV_STNAME_WAYPOINT : STR_SV_STNAME_BUOY;
		wp->name       = std::move(name);
		wp->delete_ctr = 0; // Just reset delete counter for once.
		wp->build_date = build_date;
		wp->owner      = train ? GetTileOwner(xy) : OWNER_NONE;

		if (IsInsideBS(string_id, STR_SV_STNAME_BUOY, 9)) wp->town_cn = (string_id - STR_SV_STNAME_BUOY).base();

		if (train) {
			/* When we make a rail waypoint of the station, convert the map as well. */
			for (TileIndex t : train_st) {
				if (!IsTileType(t, TileType::Station) || GetStationIndex(t) != index) continue;

				SB(_me[t].m6, 3, 3, to_underlying(StationType::RailWaypoint));
				wp->rect.BeforeAddTile(t, StationRect::ADD_FORCE);
			}

			wp->train_station = train_st;
			wp->facilities.Set(StationFacility::Train);
		} else if (IsBuoyTile(xy) && GetStationIndex(xy) == index) {
			wp->rect.BeforeAddTile(xy, StationRect::ADD_FORCE);
			wp->facilities.Set(StationFacility::Dock);
		}
	}
}

void AfterLoadStations()
{
	for (auto *st : BaseStation::Iterate()) st->buried_levels.clear();
	std::map<uint16_t, int16_t> lowest_rail_levels; // The tracks are sorted by their level.
	for (const auto &[key, rail] : _buried_tracks) {
		if (rail.facility == UINT16_MAX) continue;
		auto *st = BaseStation::GetIfValid(StationID{rail.facility});
		if (st == nullptr || !st->train_station.Contains(rail.tile)) SlErrorCorrupt("invalid underground platform owner");
		st->buried_levels.insert(rail.level);
		lowest_rail_levels.try_emplace(st->index.base(), rail.level);
	}
	/* Buried road stops also live in buried_levels and determine whether the
	 * station enters the layered catchment, so rebuild their levels here before
	 * Station::RecomputeCatchmentForAll() runs; RebuildBuriedRoadFacilities()
	 * later repeats this after repairing half-road records. */
	for (const auto &[key, road] : _buried_roads) {
		if (road.facility == UINT16_MAX) continue;
		Station *st = Station::GetIfValid(StationID{road.facility});
		if (st == nullptr) continue;
		st->buried_road_levels.insert(road.level);
		st->buried_levels.insert(road.level);
	}
	for (Waypoint *wp : Waypoint::Iterate()) {
		if (wp->bridge_ramp == INVALID_TILE) continue;
		if (!wp->IsInUse() && wp->bridge_waypoint_tiles.empty() && wp->bridge_waypoint_styles.empty()) continue;
		const auto &area = wp->train_station;
		if (!IsValidTile(wp->bridge_ramp) || !IsRailBridgeHeadTile(wp->bridge_ramp) || wp->bridge_ramp >= GetOtherBridgeEnd(wp->bridge_ramp) ||
				!IsValidTile(area.tile) || area.w == 0 || area.h == 0 || TileAddWrap(area.tile, area.w - 1, area.h - 1) == INVALID_TILE ||
				!wp->facilities.Test(StationFacility::Train)) SlErrorCorrupt("invalid bridge waypoint");
		const Axis axis = DiagDirToAxis(GetTunnelBridgeDirection(wp->bridge_ramp));
		if ((axis == Axis::X ? area.h : area.w) != 1) SlErrorCorrupt("invalid bridge waypoint axis");
		auto &tiles = wp->bridge_waypoint_tiles;
		if (SlXvIsFeatureMissing(XSLFI_BRIDGE_PLATFORMS, 7)) {
			for (TileIndex part : area) tiles.push_back(part);
			wp->bridge_waypoint_styles.resize(tiles.size());
		}
		if (tiles.empty() || tiles.size() != wp->bridge_waypoint_styles.size() ||
				tiles.front() != area.tile || tiles.back() != TileAddXY(area.tile, area.w - 1, area.h - 1) ||
				!std::ranges::is_sorted(tiles) || std::ranges::adjacent_find(tiles) != tiles.end()) SlErrorCorrupt("invalid bridge waypoint extent");
		for (size_t i = 0; i < tiles.size(); ++i) {
			const TileIndex part = tiles[i];
			const uint spec = wp->bridge_waypoint_styles[i] >> 8;
			if (!area.Contains(part) || !IsBridgeAbove(part) || GetNorthernBridgeEnd(part) != wp->bridge_ramp ||
					GetBridgeWaypoint(part) != nullptr || (spec != 0 && spec >= wp->speclist.size())) SlErrorCorrupt("invalid bridge waypoint tile");
		}
		wp->rect.BeforeAddRect(area.tile, area.w, area.h, StationRect::ADD_FORCE);
		wp->IndexBridgeWaypoint(true);
	}
	/* Update the speclists of all stations to point to the currently loaded custom stations. */
	for (BaseStation *st : BaseStation::Iterate()) {
		for (uint i = 0; i < st->speclist.size(); i++) {
			if (st->speclist[i].grfid.Empty()) continue;

			st->speclist[i].spec = StationClass::GetByGrf(st->speclist[i].grfid, st->speclist[i].localidx);
		}
		for (uint i = 0; i < st->roadstop_speclist.size(); i++) {
			if (st->roadstop_speclist[i].grfid.Empty()) continue;

			st->roadstop_speclist[i].spec = RoadStopClass::GetByGrf(st->roadstop_speclist[i].grfid, st->roadstop_speclist[i].localidx);
		}

		if (Station::IsExpected(st)) {
			Station *sta = Station::From(st);
			if (sta->platform_bridge != INVALID_TILE) {
				const TileArea &deck = sta->train_station;
				if (!IsValidTile(sta->platform_bridge) || !IsRailBridgeHeadTile(sta->platform_bridge) ||
						!IsValidTile(deck.tile) || deck.w == 0 || deck.h == 0 ||
						TileAddWrap(deck.tile, deck.w - 1, deck.h - 1) == INVALID_TILE) SlErrorCorrupt("invalid bridge platform");
				if (SlXvIsFeatureMissing(XSLFI_BRIDGE_PLATFORMS, 3)) {
					for (TileIndex tile : deck) sta->bridge_platform_tiles.push_back(tile);
				}
				const auto &tiles = sta->bridge_platform_tiles;
				if (SlXvIsFeatureMissing(XSLFI_BRIDGE_PLATFORMS, 4)) sta->bridge_platform_styles.resize(tiles.size());
				if (sta->bridge_platform_styles.size() != tiles.size()) SlErrorCorrupt("invalid bridge platform styles");
				for (uint16_t style : sta->bridge_platform_styles) {
					if ((style >> 8) != 0 && (style >> 8) >= sta->speclist.size()) SlErrorCorrupt("invalid bridge platform spec");
				}
				if (tiles.empty() || !std::is_sorted(tiles.begin(), tiles.end()) || std::adjacent_find(tiles.begin(), tiles.end()) != tiles.end()) SlErrorCorrupt("invalid bridge platform list");
				for (TileIndex tile : tiles) {
					if (!IsValidTile(tile) || !deck.Contains(tile) || !IsBridgeAbove(tile) || !IsRailBridgeHeadTile(GetNorthernBridgeEnd(tile)) ||
							(GetBridgePlatform(tile) != nullptr || GetBridgeWaypoint(tile) != nullptr)) SlErrorCorrupt("invalid bridge platform tile");
				}
				if (GetNorthernBridgeEnd(tiles.front()) != sta->platform_bridge) SlErrorCorrupt("invalid bridge platform ramp");
				sta->IndexBridgePlatform(true);
				for (TileIndex part : tiles) ClearBridgeMiddleSignalsAtPlatform(GetNorthernBridgeEnd(part), part);
				const TileArea &area = sta->train_station;
				sta->rect.BeforeAddRect(area.tile, area.w, area.h, StationRect::ADD_FORCE);
			}
			for (const RoadStop *rs = sta->bus_stops; rs != nullptr; rs = rs->next) sta->bus_station.Add(rs->xy);
			for (const RoadStop *rs = sta->truck_stops; rs != nullptr; rs = rs->next) sta->truck_station.Add(rs->xy);
			/* Stops below the ground and on bridges have no station tile on the map that would bring them into the bounds. */
			for (const RoadStop *first : {sta->bus_stops, sta->truck_stops}) {
				for (const RoadStop *rs = first; rs != nullptr; rs = rs->next) {
					if (rs->IsBuried()) sta->rect.BeforeAddTile(rs->xy, StationRect::ADD_FORCE);
				}
			}
			for (TileIndex tile : sta->bridge_road_stop_tiles) sta->rect.BeforeAddTile(tile, StationRect::ADD_FORCE);
		}

		/* buried_level is the legacy field for underground railway facilities.
		 * Older saves may carry it on a buried road stop, which owns no rail
		 * platform and must not enter the railway validation below. Recover the
		 * rail level from _buried_tracks, and clear the field when the station
		 * only owns buried road stops. */
		if (const auto lowest = lowest_rail_levels.find(st->index.base()); lowest != lowest_rail_levels.end()) {
			st->buried_level = lowest->second;
		} else if (st->buried_level != INT16_MIN) {
			bool has_buried_road = false;
			for (const auto &[key, road] : _buried_roads) {
				if (road.facility == st->index.base()) {
					has_buried_road = true;
					break;
				}
			}
			if (has_buried_road) st->buried_level = INT16_MIN;
		}
		if (st->buried_level != INT16_MIN) {
			const auto &area = st->train_station;
			if (area.IsEmpty() || !IsValidTile(area.tile) || TileAddWrap(area.tile, area.w - 1, area.h - 1) == INVALID_TILE) SlErrorCorrupt("invalid underground facility");
			TileArea occupied;
			for (TileIndex t : area) {
				if (st->TileBelongsToRailStation(t) || GetBridgePlatform(t) == st) occupied.Add(t);
			}
			for (auto level : st->buried_levels) for (TileIndex part : area) {
				const auto it = _buried_tracks.find({level, part});
				if (it == _buried_tracks.end() || it->second.facility != st->index.base()) continue;
				occupied.Add(part);
				if (it->second.owner != st->owner.base() ||
						((it->second.style >> 8) != 0 && (it->second.style >> 8) >= st->speclist.size())) SlErrorCorrupt("invalid underground platform tile");
			}
			if (occupied.tile != area.tile || occupied.w != area.w || occupied.h != area.h) SlErrorCorrupt("invalid underground facility bounds");
			st->rect.BeforeAddRect(area.tile, area.w, area.h, StationRect::ADD_FORCE);
		}
		if (Station::IsExpected(st)) {
			auto *station = Station::From(st);
			if (station->platform_bridge != INVALID_TILE && !SlXvIsFeaturePresent(XSLFI_BRIDGE_PLATFORMS, 5)) RefreshLayeredPlatformLayouts(station, false);
			if (station->buried_level != INT16_MIN && !SlXvIsFeaturePresent(XSLFI_UNDERGROUND_RAIL, 9)) RefreshLayeredPlatformLayouts(station, true);
		}
		StationUpdateCachedTriggers(st);
		StationUpdateRoadStopCachedTriggers(st);
	}
}

static void RebuildBridgeRoadStops();

/**
 * (Re)building of road stop caches after loading a savegame.
 */
void AfterLoadRoadStops()
{
	/* Deck stops first: they are recognised by the bridge they belong to, and their
	 * entries are built here because they have no station tile to read the axis from. */
	RebuildBridgeRoadStops();

	/* Then construct the drive through entries of the surface and buried stops */
	for (RoadStop *rs : RoadStop::Iterate()) {
		if (rs->IsDeckStop()) continue;
		if (rs->IsBuried()) {
			if (rs->buried_drive_through) rs->MakeBuriedDriveThrough();
		} else if (IsDriveThroughStopTile(rs->xy)) {
			rs->MakeDriveThrough();
		}
	}
	/* And then rebuild the data in those entries */
	for (RoadStop *rs : RoadStop::Iterate()) {
		/* A deck stop owns a single tile, so there is no run of tiles to count. */
		if (rs->IsBuried() || rs->IsDeckStop()) continue;
		if (!rs->status.Test(RoadStop::RoadStopStatusFlag::BaseEntry)) continue;

		rs->GetEntry(DiagDirection::NE).Rebuild(rs);
		rs->GetEntry(DiagDirection::NW).Rebuild(rs);
	}
	/* Buried and bridge-deck drive-through stops have no surface tile to run
	 * Entry::Rebuild() over, but a vehicle saved mid-stop still carries the
	 * stop state and will call Leave() on the entry. Recover the occupancy from
	 * the vehicles so the leave does not underflow a freshly zeroed entry. */
	for (RoadStop *rs : RoadStop::Iterate()) {
		if ((!rs->IsBuried() && !rs->IsDeckStop()) || !rs->IsDriveThroughStop()) continue;
		if (!rs->status.Test(RoadStop::RoadStopStatusFlag::BaseEntry)) continue;
		rs->GetEntry(DiagDirection::NE).AdjustOccupation(-static_cast<int>(rs->GetEntry(DiagDirection::NE).GetOccupied()));
		rs->GetEntry(DiagDirection::NW).AdjustOccupation(-static_cast<int>(rs->GetEntry(DiagDirection::NW).GetOccupied()));
		for (const RoadVehicle *rv : RoadVehicle::Iterate()) {
			if (!rv->IsPrimaryVehicle() || rv->vehstatus.Test(VehState::Crashed)) continue;
			if (rs->IsBuried()) {
				if (!IsInsideMM(rv->state, RVSB_IN_DT_ROAD_STOP, RVSB_IN_DT_ROAD_STOP_END)) continue;
			} else {
				if (rv->state != RVSB_WORMHOLE) continue;
				if (!rv->current_order.IsAnyLoadingType() && !rv->current_order.IsType(OT_LEAVESTATION)) continue;
			}
			if (GetRoadStopForVehicle(rv) != rs) continue;
			rs->GetEntry(rv).AdjustOccupation(static_cast<int>(rv->gcache.cached_total_length));
		}
	}
	/* Buried road stops are not on a road tile, so their owner links are rebuilt
	 * from the buried road tiles rather than from the map. */
	RebuildBuriedRoadFacilities();
}

/**
 * Restore which bridge each deck road stop stands on from the station it serves,
 * then index the stops again for the vehicle and drawing lookups.
 */
static void RebuildBridgeRoadStops()
{
	for (RoadStop *rs : RoadStop::Iterate()) rs->deck_ramp = INVALID_TILE;
	for (BaseStation *bst : BaseStation::Iterate()) {
		if (!Station::IsExpected(bst)) continue;
		Station *st = Station::From(bst);
		if (st->bridge_road_stop_tiles.empty()) continue;
		std::map<TileIndex, RoadStop *> stops;
		for (auto [list, type] : {std::pair{st->bus_stops, RoadStopType::Bus}, std::pair{st->truck_stops, RoadStopType::Truck}}) {
			for (RoadStop *rs = list; rs != nullptr; rs = rs->next) {
				stops[rs->xy] = rs;
				rs->deck_stop_type = to_underlying(type);
			}
		}
		std::vector<TileIndex> tiles;
		std::vector<uint16_t> styles;
		for (size_t i = 0; i < st->bridge_road_stop_tiles.size(); ++i) {
			const TileIndex tile = st->bridge_road_stop_tiles[i];
			const auto it = stops.find(tile);
			if (it == stops.end()) continue;
			if (!IsBridgeAbove(tile) || GetTunnelBridgeTransportType(GetNorthernBridgeEnd(tile)) != TransportType::Road) continue;
			it->second->deck_ramp = GetNorthernBridgeEnd(tile);
			tiles.push_back(tile);
			/* Saves without the style vector fall back to the default layout. */
			styles.push_back(i < st->bridge_road_stop_styles.size() ? st->bridge_road_stop_styles[i] : 0);
		}
		st->bridge_road_stop_tiles = std::move(tiles);
		st->bridge_road_stop_styles = std::move(styles);
		st->IndexBridgeRoadStop(true);
	}
	/* A deck stop is a one-tile drive-through like a buried one. */
	for (RoadStop *rs : RoadStop::Iterate()) {
		if (rs->IsDeckStop()) rs->MakeBuriedDriveThrough();
	}
}

static const SaveLoad _old_station_desc[] = {
	SLE_CONDVAR(Station, xy,                         SLE_FILE_U16 | SLE_VAR_U32,  SL_MIN_VERSION, SLV_6),
	SLE_CONDVAR(Station, xy,                         SLE_UINT32,                  SLV_6, SL_MAX_VERSION),
	SLE_CONDNULL(4, SL_MIN_VERSION, SLV_6),  ///< bus/lorry tile
	SLE_CONDVAR(Station, train_station.tile,         SLE_FILE_U16 | SLE_VAR_U32,  SL_MIN_VERSION, SLV_6),
	SLE_CONDVAR(Station, train_station.tile,         SLE_UINT32,                  SLV_6, SL_MAX_VERSION),
	SLE_CONDVAR(Station, airport.tile,               SLE_FILE_U16 | SLE_VAR_U32,  SL_MIN_VERSION, SLV_6),
	SLE_CONDVAR(Station, airport.tile,               SLE_UINT32,                  SLV_6, SL_MAX_VERSION),
	SLE_CONDNULL(2, SL_MIN_VERSION, SLV_6),
	SLE_CONDNULL(4, SLV_6, SLV_MULTITILE_DOCKS),
	    SLE_REF(Station, town,                       REF_TOWN),
	    SLE_VAR(Station, train_station.w,            SLE_FILE_U8 | SLE_VAR_U16),
	SLE_CONDVAR(Station, train_station.h,            SLE_FILE_U8 | SLE_VAR_U16,   SLV_2, SL_MAX_VERSION),

	SLE_CONDNULL(1, SL_MIN_VERSION, SLV_4),  ///< alpha_order

	    SLE_VAR(Station, string_id,                  SLE_STRINGID),
	SLE_CONDSTR(Station, name,                       SLE_STR | SLF_ALLOW_CONTROL, 0, SLV_84, SL_MAX_VERSION),
	SLE_CONDVAR(Station, indtype,                    SLE_UINT8,                 SLV_103, SL_MAX_VERSION),
	SLE_CONDVAR(Station, had_vehicle_of_type,        SLE_FILE_U16 | SLE_VAR_U8,   SL_MIN_VERSION, SLV_122),
	SLE_CONDVAR(Station, had_vehicle_of_type,        SLE_UINT8,                 SLV_122, SL_MAX_VERSION),

	    SLE_VAR(Station, time_since_load,            SLE_UINT8),
	    SLE_VAR(Station, time_since_unload,          SLE_UINT8),
	SLE_CONDVAR_X(Station, delete_ctr,               SLE_UINT8,                   SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP, 0, 3)),
	SLE_CONDVAR_X(Station, delete_ctr,               SLE_FILE_U16  | SLE_VAR_U8,  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP, 4)),
	    SLE_VAR(Station, owner,                      SLE_UINT8),
	    SLE_VAR(Station, facilities,                 SLE_UINT8),
	    SLE_VAR(Station, airport.type,               SLE_UINT8),

	SLE_CONDNULL(2, SL_MIN_VERSION, SLV_6),  ///< Truck/bus stop status
	SLE_CONDNULL(1, SL_MIN_VERSION, SLV_5),  ///< Blocked months

	SLE_CONDVAR(Station, airport.flags,             SLE_VAR_U64 | SLE_FILE_U16,  SL_MIN_VERSION,  SLV_3),
	SLE_CONDVAR(Station, airport.flags,             SLE_VAR_U64 | SLE_FILE_U32,  SLV_3, SLV_46),
	SLE_CONDVAR(Station, airport.flags,             SLE_UINT64,                 SLV_46, SL_MAX_VERSION),

	SLE_CONDNULL(2, SL_MIN_VERSION, SLV_26), ///< last-vehicle
	SLEG_CONDVAR_X(_old_last_vehicle_type,           SLE_UINT8,                  SLV_26, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ST_LAST_VEH_TYPE, 0, 0)),
	SLE_CONDNULL_X(1, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_JOKERPP)),

	SLE_CONDNULL(2, SLV_3, SLV_26), ///< custom station class and id
	SLE_CONDVAR(Station, build_date,                 SLE_FILE_U16 | SLE_VAR_I32,  SLV_3, SLV_31),
	SLE_CONDVAR(Station, build_date,                 SLE_INT32,                  SLV_31, SL_MAX_VERSION),

	SLE_CONDREF(Station, bus_stops,                  REF_ROADSTOPS,               SLV_6, SL_MAX_VERSION),
	SLE_CONDREF(Station, truck_stops,                REF_ROADSTOPS,               SLV_6, SL_MAX_VERSION),

	/* Used by newstations for graphic variations */
	SLE_CONDVAR(Station, random_bits,                SLE_UINT16,                 SLV_27, SL_MAX_VERSION),
	SLE_CONDVAR(Station, waiting_random_triggers,    SLE_UINT8,                  SLV_27, SL_MAX_VERSION),
	SLEG_CONDVAR(_num_specs,                         SLE_UINT8,                  SLV_27, SL_MAX_VERSION),

	SLE_CONDREFVEC(Station, loading_vehicles,        REF_VEHICLE,                SLV_57, SL_MAX_VERSION),

	/* reserve extra space in savegame here. (currently 32 bytes) */
	SLE_CONDNULL(32, SLV_2, SL_MAX_VERSION),
};

static uint16_t _waiting_acceptance;
static uint32_t _num_flows;
static uint16_t _cargo_source;
static uint32_t _cargo_source_xy;
static uint8_t  _cargo_periods;
static Money  _cargo_feeder_share;
static uint   _cargo_reserved_count;

static const NamedSaveLoad _station_speclist_desc[] = {
	NSL("grfid",      SLE_CONDVAR(StationSpecList, grfid,    SLE_LABEL,                         SLV_27, SL_MAX_VERSION)),
	NSL("localidx", SLE_CONDVAR_X(StationSpecList, localidx, SLE_FILE_U8 | SLE_VAR_U16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_NEWGRF_ENTITY_EXTRA, 0, 1))),
	NSL("localidx", SLE_CONDVAR_X(StationSpecList, localidx, SLE_UINT16,                SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_NEWGRF_ENTITY_EXTRA, 2))),
};

static const NamedSaveLoad _roadstop_speclist_desc[] = {
	NSL("grfid",      SLE_CONDVAR(RoadStopSpecList, grfid,    SLE_LABEL,                 SL_MIN_VERSION, SL_MAX_VERSION)),
	NSL("localidx", SLE_CONDVAR_X(RoadStopSpecList, localidx, SLE_FILE_U8 | SLE_VAR_U16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_GRF_ROADSTOPS, 0, 2))),
	NSL("localidx", SLE_CONDVAR_X(RoadStopSpecList, localidx, SLE_UINT16,                SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_GRF_ROADSTOPS, 3))),
};

CargoPacketList _packets;
uint32_t _num_dests;

struct FlowSaveLoad {
	FlowSaveLoad() : source(0), via(0), share(0), restricted(false), flags(0) {}
	StationID source;
	StationID via;
	uint32_t share;
	bool restricted;
	uint16_t flags;
};

#if 0
static const SaveLoad _flow_desc[] = {
	    SLE_VAR(FlowSaveLoad, source,     SLE_UINT16),
	    SLE_VAR(FlowSaveLoad, via,        SLE_UINT16),
	    SLE_VAR(FlowSaveLoad, share,      SLE_UINT32),
	SLE_CONDVAR(FlowSaveLoad, restricted, SLE_BOOL, SLV_187, SL_MAX_VERSION),
};
#endif

static const NamedSaveLoad _inner_flow_desc[] = {
	NSL("via",        SLTAG(SLTAG_CUSTOM_0, SLE_VAR(FlowSaveLoad, via,        SLE_UINT16))),
	NSL("share",      SLTAG(SLTAG_CUSTOM_1, SLE_VAR(FlowSaveLoad, share,      SLE_UINT32))),
	NSL("restricted", SLTAG(SLTAG_CUSTOM_2, SLE_CONDVAR(FlowSaveLoad, restricted, SLE_BOOL, SLV_187, SL_MAX_VERSION))),
};

struct StationGoodsInnerFlowStructHandler final : public HeaderOnlySaveLoadStructHandler {
	NamedSaveLoadTable GetDescription() const override
	{
		return _inner_flow_desc;
	}

	void LoadedTableDescription() override
	{
		SaveLoadTable slt = this->GetLoadDescription();
		if (slt.size() != 3 || slt[0].label_tag != SLTAG_CUSTOM_0 || slt[1].label_tag != SLTAG_CUSTOM_1 || slt[2].label_tag != SLTAG_CUSTOM_2) {
			SlErrorCorrupt("Station goods flow inner sub-chunk fields not as expected");
		}
	}
};

static const NamedSaveLoad _outer_flow_desc[] = {
	NSL("source",     SLTAG(SLTAG_CUSTOM_0, SLE_VAR(FlowSaveLoad, source,     SLE_UINT16))),
	NSL("flags",      SLTAG(SLTAG_CUSTOM_1, SLE_VAR(FlowSaveLoad, flags,      SLE_UINT16))),
	NSLTAG(SLTAG_CUSTOM_2, NSLT_STRUCTLIST<StationGoodsInnerFlowStructHandler>("flow")),
};

struct StationGoodsFlowStructHandler final : public TypedSaveLoadStructHandler<StationGoodsFlowStructHandler, GoodsEntry> {
	NamedSaveLoadTable GetDescription() const override
	{
		return _outer_flow_desc;
	}

	void Save(GoodsEntry *ge) const override
	{
		const GoodsEntryData *ged = ge->data.get();
		if (ged == nullptr) {
			SlSetStructListLength(0);
			return;
		}

		MemoryDumper *dumper = MemoryDumper::GetCurrent();

		SlSetStructListLength(ged->flows.size());

		for (const FlowStat &stat : ged->flows) {
			uint32_t sum_shares = 0;

			RawMemoryDumper dump = dumper->BorrowRawWriteBytes(2 + 2 + SlGetMaxGammaLength());
			dump.RawWriteUint16(stat.GetOrigin().base());
			dump.RawWriteUint16(stat.GetRawFlags());
			dump.RawWriteSimpleGamma(stat.size());
			dumper->ReturnRawWriteBytes(dump);

			for (const auto &it : stat) {
				StationID via = it.second;
				uint32_t share = it.first - sum_shares;
				bool restricted = it.first > stat.GetUnrestricted();
				sum_shares = it.first;
				dbg_assert(share > 0);

				/* This is performance-sensitive, manually unroll */
				dump = dumper->RawWriteBytes(2 + 4 + 1);
				dump.RawWriteUint16(via.base());
				dump.RawWriteUint32(share);
				dump.RawWriteByte(restricted ? 1 : 0);
			}
		}
	}

	void Load(GoodsEntry *ge) const override
	{
		ReadBuffer *reader = ReadBuffer::GetCurrent();

		uint num_flows = static_cast<uint>(SlGetStructListLength(UINT32_MAX));

		FlowStatMap &flows = ge->data->flows;
		flows.reserve(num_flows);
		for (uint32_t j = 0; j < num_flows; ++j) {
			RawReadBuffer buf = reader->ReadRawBytes(2 + 2);
			StationID source = StationID(buf.RawReadUint16());
			uint16_t flags = buf.RawReadUint16();
			uint32_t flow_count = SlReadSimpleGamma();

			buf = reader->ReadRawBytes(2 + 4 + 1);
			StationID via = StationID(buf.RawReadUint16());
			uint32_t share = buf.RawReadUint32();
			bool restricted = (buf.RawReadByte() != 0);
			FlowStat &fs = *(flows.insert(flows.end(), FlowStat(source, via, share, restricted)));
			fs.SetRawFlags(flags);
			for (uint32_t k = 1; k < flow_count; ++k) {
				buf = reader->ReadRawBytes(2 + 4 + 1);
				via = StationID(buf.RawReadUint16());
				share = buf.RawReadUint32();
				restricted = (buf.RawReadByte() != 0);
				fs.AppendShare(via, share, restricted);
			}
		}
	}

	void LoadedTableDescription() override
	{
		if (!SlXvIsFeaturePresent(XSLFI_FLOW_STAT_FLAGS)) {
			SlErrorCorrupt("XSLFI_FLOW_STAT_FLAGS unexpectedly not present");
		}
		SaveLoadTable slt = this->GetLoadDescription();
		if (slt.size() != 3 || slt[0].label_tag != SLTAG_CUSTOM_0 || slt[1].label_tag != SLTAG_CUSTOM_1 || slt[2].label_tag != SLTAG_CUSTOM_2) {
			SlErrorCorrupt("Station goods flow outer sub-chunk fields not as expected");
		}
	}
};

typedef std::pair<const StationID, CargoPacketList> StationCargoPair;

static const NamedSaveLoad _cargo_list_desc[] = {
	NSL("first",      SLE_VAR(StationCargoPair, first,  SLE_UINT16)),
	NSL("second", SLE_REFRING(StationCargoPair, second, REF_CARGO_PACKET)),
};

struct StationGoodsCargoStructHandler final : public TypedSaveLoadStructHandler<StationGoodsCargoStructHandler, GoodsEntry> {
	NamedSaveLoadTable GetDescription() const override
	{
		return _cargo_list_desc;
	}

	void Save(GoodsEntry *ge) const override
	{
		const GoodsEntryData *ged = ge->data.get();
		if (ged == nullptr) {
			SlSetStructListLength(0);
			return;
		}

		SlSetStructListLength(ged->cargo.Packets()->MapSize());
		for (StationCargoPacketMap::ConstMapIterator it(ged->cargo.Packets()->begin()); it != ged->cargo.Packets()->end(); ++it) {
			SlObjectSaveFiltered(const_cast<StationCargoPacketMap::value_type *>(&(*it)), this->GetLoadDescription());
		}
	}

	void Load(GoodsEntry *ge) const override
	{
		uint num_dests = static_cast<uint>(SlGetStructListLength(UINT32_MAX));

		StationCargoPair pair;
		for (uint j = 0; j < num_dests; ++j) {
			SlObjectLoadFiltered(&pair, this->GetLoadDescription());
			const_cast<StationCargoPacketMap &>(*(ge->data->cargo.Packets()))[pair.first].swap(pair.second);
			assert(pair.second.empty());
		}
	}
};

/**
 * Wrapper function to get the GoodsEntry's internal structure while
 * some of the variables itself are private.
 * @return the saveload description for GoodsEntry.
 */
NamedSaveLoadTable GetGoodsDesc()
{
	static const NamedSaveLoad goods_desc[] = {
		NSL("",                          SLEG_CONDVAR(            _waiting_acceptance,   SLE_UINT16,                 SL_MIN_VERSION, SLV_68)),
		NSL("status",                     SLE_CONDVAR(GoodsEntry, status,                SLE_UINT8,                  SLV_68,         SL_MAX_VERSION)),
		NSL("",                          SLE_CONDNULL(2,                                                             SLV_51,         SLV_68)),
		NSL("time_since_pickup",              SLE_VAR(GoodsEntry, time_since_pickup,     SLE_UINT8)),
		NSL("",                        SLE_CONDNULL_X(6,                                                             SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP, 4))),
		NSL("rating",                         SLE_VAR(GoodsEntry, rating,                SLE_UINT8)),
		NSL("",                          SLEG_CONDVAR(            _cargo_source,         SLE_FILE_U8 | SLE_VAR_U16,  SL_MIN_VERSION, SLV_7)),
		NSL("",                          SLEG_CONDVAR(            _cargo_source,         SLE_UINT16,                 SLV_7,          SLV_68)),
		NSL("",                          SLEG_CONDVAR(            _cargo_source_xy,      SLE_UINT32,                 SLV_44,         SLV_68)),
		NSL("",                          SLEG_CONDVAR(            _cargo_periods,        SLE_UINT8,                  SL_MIN_VERSION, SLV_68)),
		NSL("last_speed",                     SLE_VAR(GoodsEntry, last_speed,            SLE_UINT8)),
		NSL("last_age",                       SLE_VAR(GoodsEntry, last_age,              SLE_UINT8)),
		NSL("",                          SLEG_CONDVAR(            _cargo_feeder_share,   SLE_FILE_U32 | SLE_VAR_I64, SLV_14,         SLV_65)),
		NSL("",                          SLEG_CONDVAR(            _cargo_feeder_share,   SLE_INT64,                  SLV_65,         SLV_68)),
		NSL("amount_fract",               SLE_CONDVAR(GoodsEntry, amount_fract,          SLE_UINT8,                  SLV_150,        SL_MAX_VERSION)),
		NSL("",                    SLEG_CONDREFRING_X(            _packets,              REF_CARGO_PACKET,           SLV_68,         SLV_183,        SlXvFeatureTest(XSLFTO_AND, XSLFI_CHILLPP, 0, 0))),
		NSL("",                        SLEG_CONDVAR_X(            _num_dests,            SLE_UINT32,                 SLV_183,        SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_OR, XSLFI_CHILLPP))),
		NSL("cargo.reserved_count",      SLEG_CONDVAR(            _cargo_reserved_count, SLE_UINT32,                 SLV_181,        SL_MAX_VERSION)),
		NSL("link_graph",                 SLE_CONDVAR(GoodsEntry, link_graph,            SLE_UINT16,                 SLV_183,        SL_MAX_VERSION)),
		NSL("node",                       SLE_CONDVAR(GoodsEntry, node,                  SLE_UINT16,                 SLV_183,        SL_MAX_VERSION)),
		NSL("",                          SLEG_CONDVAR(            _num_flows,            SLE_UINT32,                 SLV_183,        SL_MAX_VERSION)),
		NSL("max_waiting_cargo",          SLE_CONDVAR(GoodsEntry, max_waiting_cargo,     SLE_UINT32,                 SLV_183,        SL_MAX_VERSION)),
		NSL("",                        SLE_CONDNULL_X(4,                                                             SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_JOKERPP))),
		NSL("last_vehicle_type",        SLE_CONDVAR_X(GoodsEntry, last_vehicle_type,     SLE_UINT8,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ST_LAST_VEH_TYPE, 1))),

		NSLT_STRUCTLIST<StationGoodsFlowStructHandler>("flow"),
		NSLT_STRUCTLIST<StationGoodsCargoStructHandler>("cargo"),
	};

	return goods_desc;
}

/**
 * Swap the temporary packets with the packets without specific destination in
 * the given goods entry. Assert that at least one of those is empty.
 * @param ge Goods entry to swap with.
 */
static void SwapPackets(GoodsEntry *ge)
{
	if (_packets.empty() && ge->data == nullptr) return;

	StationCargoPacketMap &ge_packets = const_cast<StationCargoPacketMap &>(*ge->CreateData().cargo.Packets());

	if (_packets.empty()) {
		std::map<StationID, CargoPacketList>::iterator it(ge_packets.find(StationID::Invalid()));
		if (it == ge_packets.end()) {
			return;
		} else {
			it->second.swap(_packets);
		}
	} else {
		assert(ge_packets[StationID::Invalid()].empty());
		ge_packets[StationID::Invalid()].swap(_packets);
	}
}

static void Load_STNS()
{
	_cargo_source_xy = 0;
	_cargo_periods = 0;
	_cargo_feeder_share = 0;
	_num_specs = 0;
	_cargo_reserved_count = 0;

	std::vector<SaveLoad> goods_desc = SlFilterNamedSaveLoadTable(GetGoodsDesc());
	std::vector<SaveLoad> speclist_desc = SlFilterNamedSaveLoadTable(_station_speclist_desc);

	uint num_cargo = GetSavedCargoCount();
	int index;
	while ((index = SlIterateArray()) != -1) {
		Station *st = Station::CreateAtIndex(StationID(index));

		SlObject(st, _old_station_desc);

		_waiting_acceptance = 0;

		for (CargoType i{}; i < num_cargo; i++) {
			GoodsEntry *ge = &st->goods[i];
			SlObjectLoadFiltered(ge, goods_desc);
			if (_cargo_reserved_count) ge->CreateData().cargo.LoadSetReservedCount(_cargo_reserved_count);
			SwapPackets(ge);
			if (IsSavegameVersionBefore(SLV_68)) {
				ge->status.Set(GoodsEntry::State::Rating, HasBit(_waiting_acceptance, 15));
				if (GB(_waiting_acceptance, 0, 12) != 0) {
					/* In old versions, enroute_from used 0xFF as StationID::Invalid() */
					StationID source = (IsSavegameVersionBefore(SLV_7) && _cargo_source == 0xFF) ? StationID::Invalid() : StationID(_cargo_source);

					/* Make sure we can allocate the CargoPacket. This is safe
					 * as there can only be ~64k stations and 32 cargoes in these
					 * savegame versions. As the CargoPacketPool has more than
					 * 16 million entries; it fits by an order of magnitude. */
					assert(CargoPacket::CanAllocateItem());

					/* Don't construct the packet with station here, because that'll fail with old savegames */
					CargoPacket *cp = CargoPacket::Create(GB(_waiting_acceptance, 0, 12), _cargo_periods, source, TileIndex{_cargo_source_xy}, _cargo_feeder_share);
					ge->CreateData().cargo.Append(cp, StationID::Invalid());
					ge->status.Set(GoodsEntry::State::Rating);
				}
			}
			if (SlXvIsFeatureMissing(XSLFI_ST_LAST_VEH_TYPE)) ge->last_vehicle_type = _old_last_vehicle_type;
		}

		if (_num_specs != 0) {
			/* Allocate speclist memory when loading a game */
			st->speclist.resize(_num_specs);
			for (uint i = 0; i < st->speclist.size(); i++) {
				SlObjectLoadFiltered(&st->speclist[i], speclist_desc);
			}
		}
	}
}

static void Ptrs_STNS()
{
	/* Don't run when savegame version is higher than or equal to 123. */
	if (!IsSavegameVersionBefore(SLV_123)) return;

	std::vector<SaveLoad> goods_desc = SlFilterNamedSaveLoadTable(GetGoodsDesc());

	uint num_cargo = GetSavedCargoCount();
	for (Station *st : Station::Iterate()) {
		if (!IsSavegameVersionBefore(SLV_68)) {
			for (CargoType i{}; i < num_cargo; i++) {
				GoodsEntry *ge = &st->goods[i];
				SwapPackets(ge);
				SlObject(ge, goods_desc);
				SwapPackets(ge);
			}
		}
		SlObject(st, _old_station_desc);
	}
}

struct StationWaitingTriggersStructHandler final : public TypedSaveLoadStructHandler<StationWaitingTriggersStructHandler, BaseStation> {
	using StationWaitingTriggersPair = std::pair<const TileIndex, StationRandomTriggers>;

	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad desc[] = {
			NSL("first",  SLE_VAR(StationWaitingTriggersPair,  first, SLE_UINT32)),
			NSL("second", SLE_VAR(StationWaitingTriggersPair, second,  SLE_UINT8)),
		};
		return desc;
	}

	void Save(BaseStation *st) const override
	{
		SlSetStructListLength(st->tile_waiting_random_triggers.size());
		for (const auto &pair : st->tile_waiting_random_triggers) {
			SlObject(const_cast<StationWaitingTriggersPair *>(&pair), this->GetLoadDescription());
		}
	}

	void Load(BaseStation *st) const override
	{
		size_t num = SlGetStructListLength(UINT32_MAX);
		if (num == 0) return;

		StationWaitingTriggersPair pair;
		for (uint j = 0; j < num; ++j) {
			SlObject(&pair, this->GetLoadDescription());
			st->tile_waiting_random_triggers.emplace(pair.first, pair.second);
		}
	}
};

static const NamedSaveLoad _base_station_desc[] = {
	NSL("buried_level", SLE_CONDVAR_X(BaseStation, buried_level, SLE_INT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 7))),
	NSL("xy",                                     SLE_VAR(BaseStation, xy,                        SLE_UINT32)),
	NSL("town",                                   SLE_REF(BaseStation, town,                      REF_TOWN)),
	NSL("string_id",                              SLE_VAR(BaseStation, string_id,                 SLE_STRINGID)),
	NSL("name",                                   SLE_STR(BaseStation, name,                      SLE_STR | SLF_ALLOW_CONTROL, 0)),

	NSL("delete_ctr",                       SLE_CONDVAR_X(Station,     delete_ctr,                SLE_UINT8,                   SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP, 0, 3))),
	NSL("delete_ctr",                       SLE_CONDVAR_X(Station,     delete_ctr,                SLE_FILE_U16  | SLE_VAR_U8,  SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP, 4))),
	NSL("owner",                                  SLE_VAR(BaseStation, owner,                     SLE_UINT8)),
	NSL("external_city", SLE_CONDVAR_X(BaseStation, external_city, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 9))),
	NSL("facilities",                             SLE_VAR(BaseStation, facilities,                SLE_UINT8)),
	NSL("build_date",                             SLE_VAR(BaseStation, build_date,                SLE_INT32)),

	/* Used by newstations for graphic variations */
	NSL("random_bits",                            SLE_VAR(BaseStation, random_bits,               SLE_UINT16)),
	NSL("waiting_triggers",                       SLE_VAR(BaseStation, waiting_random_triggers,   SLE_UINT8)),
	NSL("",                                      SLEG_VAR(_num_specs,                             SLE_UINT8)),
	NSL("",                                SLEG_CONDVAR_X(_num_roadstop_specs,                    SLE_UINT8,                   SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_GRF_ROADSTOPS))),
	NSL("",                             SLEG_CONDVARVEC_X(_custom_road_stop_tiles,                SLE_UINT32,                  SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_GRF_ROADSTOPS, 1, 1))),
	NSL("",                             SLEG_CONDVARVEC_X(_custom_road_stop_data,                 SLE_UINT16,                  SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_GRF_ROADSTOPS, 1, 1))),
	NSL("",                                SLEG_CONDVAR_X(_num_roadstop_custom_tiles,             SLE_UINT32,                  SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_GRF_ROADSTOPS, 2))),

	NSLT_STRUCTLIST<StationWaitingTriggersStructHandler>("tile_waiting_triggers"),
};

void IncludeBaseStationDescription(std::vector<SaveLoad> &slt)
{
	SlFilterNamedSaveLoadTable(_base_station_desc, slt);
}

struct BaseStationStructHandler final : public TypedSaveLoadStructHandler<BaseStationStructHandler, BaseStation> {
	NamedSaveLoadTable GetDescription() const override
	{
		return _base_station_desc;
	}

	void Save(BaseStation *bst) const override
	{
		SlObjectSaveFiltered(bst, this->GetLoadDescription());
	}

	void Load(BaseStation *bst) const override
	{
		SlObjectLoadFiltered(bst, this->GetLoadDescription());
	}
};

static const NamedSaveLoad _station_cargo_history_desc[] = {
	NSL("cargoes", SLTAG(SLTAG_CUSTOM_0,     SLE_CONDVAR_X(Station, station_cargo_history_cargoes, SLE_FILE_U64 | SLE_VAR_U128, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_CARGO_TYPES_128, 0, 0)))),
	NSL("cargoes", SLTAG(SLTAG_CUSTOM_0,     SLE_CONDVAR_X(Station, station_cargo_history_cargoes, SLE_UINT128,                SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_CARGO_TYPES_128, 1)))),
	NSL("history", SLTAG(SLTAG_CUSTOM_1, SLEG_CONDVARVEC_X(_station_history_data_dummy,            SLE_UINT16,                  SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_STATION_CARGO_HISTORY)))),
};

static void LoadStationCargoHistoryData(Station *st)
{
	if (!st->station_cargo_history.empty()) {
		uint16_t *data = st->station_cargo_history[0].data();
		ReadBuffer::GetCurrent()->ReadUint16sToHandler(st->station_cargo_history.size() * MAX_STATION_CARGO_HISTORY_DAYS, [&](uint16_t val) {
			*data = val;
			data++;
		});
		if (SlXvIsFeaturePresent(XSLFI_STATION_CARGO_HISTORY, 1, 1)) {
			for (auto &history : st->station_cargo_history) {
				for (uint16_t &amount : history) {
					amount = RXCompressUint(amount);
				}
			}
		}
	}
	st->station_cargo_history_offset = 0;
}

struct StationGoodsStructHandler final : public TypedSaveLoadStructHandler<StationGoodsStructHandler, Station> {
	mutable std::unique_ptr<GoodsEntryData> spare_ged;

	NamedSaveLoadTable GetDescription() const override
	{
		return GetGoodsDesc();
	}

	void Save(Station *st) const override
	{
		SlSetStructListLength(NUM_CARGO);

		for (GoodsEntry &ge : st->goods) {
			if (ge.data != nullptr) {
				_cargo_reserved_count = ge.data->cargo.ReservedCount();
			} else {
				_cargo_reserved_count = 0;
			}
			SlObjectSaveFiltered(&ge, this->GetLoadDescription());
		}
	}

	void Load(Station *st) const override
	{
		uint8_t num_cargo = static_cast<uint8_t>(SlGetStructListLength(NUM_CARGO));

		for (CargoType i{}; i < num_cargo; i++) {
			GoodsEntry &ge = st->goods[i];
			if (ge.data == nullptr) {
				if (this->spare_ged != nullptr) {
					ge.data = std::move(this->spare_ged);
				} else {
					ge.data.reset(new GoodsEntryData());
				}
			}
			SlObjectLoadFiltered(&ge, this->GetLoadDescription());
			ge.data->cargo.LoadSetReservedCount(_cargo_reserved_count);
			if (SlXvIsFeatureMissing(XSLFI_ST_LAST_VEH_TYPE)) ge.last_vehicle_type = _old_last_vehicle_type;
			if (ge.data->MayBeRemoved()) {
				this->spare_ged = std::move(ge.data);
			}
		}
	}
};

struct StationCargoHistoryStructHandler final : public TypedSaveLoadStructHandler<StationCargoHistoryStructHandler, Station> {
	NamedSaveLoadTable GetDescription() const override
	{
		return _station_cargo_history_desc;
	}

	void Save(Station *st) const override
	{
		MemoryDumper *dumper = MemoryDumper::GetCurrent();
		const uint cargoes_size = SlXvIsFeaturePresent(XSLFI_CARGO_TYPES_128) ? 16 : 8;
		RawMemoryDumper dump = dumper->BorrowRawWriteBytes(cargoes_size + SlGetMaxGammaLength() + (st->station_cargo_history.size() * MAX_STATION_CARGO_HISTORY_DAYS * 2));

		if (cargoes_size == 16) {
			dump.RawWriteUint64(st->station_cargo_history_cargoes.base().lo);
			dump.RawWriteUint64(st->station_cargo_history_cargoes.base().hi);
		} else {
			dump.RawWriteUint64(st->station_cargo_history_cargoes.base().lo);
		}
		dump.RawWriteSimpleGamma(st->station_cargo_history.size() * MAX_STATION_CARGO_HISTORY_DAYS);

		for (const auto &history : st->station_cargo_history) {
			uint i = st->station_cargo_history_offset;
			do {
				dump.RawWriteUint16(history[i]);
				i++;
				if (i == MAX_STATION_CARGO_HISTORY_DAYS) i = 0;
			} while (i != st->station_cargo_history_offset);
		}
		dumper->ReturnRawWriteBytes(dump);
	}

	void Load(Station *st) const override
	{
		if (SlXvIsFeaturePresent(XSLFI_CARGO_TYPES_128)) {
			st->station_cargo_history_cargoes = CargoTypes{Uint128{SlReadUint64(), SlReadUint64()}};
		} else {
			st->station_cargo_history_cargoes = CargoTypes{Uint128{SlReadUint64()}};
		}
		st->station_cargo_history.resize(CountBits(st->station_cargo_history_cargoes));
		if (SlReadSimpleGamma() != st->station_cargo_history.size() * MAX_STATION_CARGO_HISTORY_DAYS) {
			SlErrorCorrupt("Station cargo history data of wrong size");
		}
		LoadStationCargoHistoryData(st);
	}

	void LoadedTableDescription() override
	{
		SaveLoadTable slt = this->GetLoadDescription();
		if (slt.size() != 2 || slt[0].label_tag != SLTAG_CUSTOM_0 || slt[1].label_tag != SLTAG_CUSTOM_1) {
			SlErrorCorrupt("Station cargo history sub-chunk fields not as expected");
		}
	}
};

static OldPersistentStorage _old_st_persistent_storage;

struct PassengerRouteHandler final : TypedSaveLoadStructHandler<PassengerRouteHandler, Station> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad desc[] = {
			NSL("destination", SLE_VAR(PassengerRouteHint, destination, SLE_UINT16)),
			NSL("tick", SLE_VAR(PassengerRouteHint, tick, SLE_UINT64)),
			NSL("legs", SLE_VAR(PassengerRouteHint, legs, SLE_UINT8)),
			NSL("vehicle", SLE_CONDARR_X(PassengerRouteHint, vehicle, SLE_UINT32, 2, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 7, 21))),
			NSL("vehicle", SLE_CONDARR_X(PassengerRouteHint, vehicle, SLE_UINT32, 4, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 22))),
			NSL("schedule", SLE_CONDARR_X(PassengerRouteHint, schedule, SLE_UINT16, 2, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 7, 21))),
			NSL("schedule", SLE_CONDARR_X(PassengerRouteHint, schedule, SLE_UINT16, 4, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 22))),
			NSL("cursor", SLE_CONDARR_X(PassengerRouteHint, cursor, SLE_UINT16, 2, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 7, 21))),
			NSL("cursor", SLE_CONDARR_X(PassengerRouteHint, cursor, SLE_UINT16, 4, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 22))),
			NSL("board", SLE_CONDARR_X(PassengerRouteHint, board, SLE_UINT16, 2, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 7, 21))),
			NSL("board", SLE_CONDARR_X(PassengerRouteHint, board, SLE_UINT16, 4, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 22))),
			NSL("leave", SLE_CONDARR_X(PassengerRouteHint, leave, SLE_UINT16, 2, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 7, 21))),
			NSL("leave", SLE_CONDARR_X(PassengerRouteHint, leave, SLE_UINT16, 4, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 22))),
		};
		return desc;
	}
	void Save(Station *st) const override
	{
		SlSetStructListLength(st->passenger_routes.size());
		for (auto &[destination, hint] : st->passenger_routes) SlObject(&hint, this->GetLoadDescription());
	}
	void Load(Station *st) const override
	{
		size_t count = SlGetStructListLength(256);
		const uint max_legs = SlXvIsFeaturePresent(XSLFI_PASSENGER_DESTINATIONS, 22) ? 4 : 2;
		for (size_t i = 0; i < count; ++i) {
			PassengerRouteHint hint{};
			SlObject(&hint, this->GetLoadDescription());
			if (hint.legs == 0 || hint.legs > 4) SlErrorCorrupt("Invalid passenger itinerary length");
			if (hint.legs > max_legs) hint.legs = max_legs;
			st->passenger_routes.emplace(hint.destination, hint);
		}
	}
};

struct SavedPassengerSaleMiss {
	StationID destination = StationID::Invalid();
	uint8_t kind = 0;
	uint64_t tick = 0;
	PassengerTicket ticket{};
};

struct PassengerMissHandler final : TypedSaveLoadStructHandler<PassengerMissHandler, Station> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad desc[] = {
			NSL("destination", SLE_VAR(SavedPassengerSaleMiss, destination, SLE_UINT16)),
			NSL("kind", SLE_VAR(SavedPassengerSaleMiss, kind, SLE_UINT8)),
			NSL("tick", SLE_VAR(SavedPassengerSaleMiss, tick, SLE_UINT64)),
			NSL("rebooking", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.rebooking, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 4))),
			NSL("quoted_fare", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.quoted_fare, SLE_INT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 9))),
			NSL("quoted_distance", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.quoted_distance, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 13))),
			NSL("quoted_pending", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.quoted_pending, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 17))),
			NSL("quoted_shares", SLE_CONDVARVEC_X(SavedPassengerSaleMiss, ticket.quoted_shares, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 9))),
			NSL("ticket_train", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.train, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
			NSL("ticket_schedule", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.schedule, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
			NSL("ticket_call", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.call, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
			NSL("bus_via", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.bus_via, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 6))),
			NSL("ticket_alight", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.alight, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
			NSL("ticket_timetable_duration", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.timetable_duration, SLE_INT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
			NSL("ticket_untimed", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.untimed, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
			NSL("ticket_number", SLE_CONDSSTR_X(SavedPassengerSaleMiss, ticket.number, SLE_STR, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
			NSL("ticket_visit", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.visit, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 5))),
			NSL("ticket_reviewed", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.reviewed, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 5))),
			NSL("ticket_capacity", SLE_CONDVAR_X(SavedPassengerSaleMiss, ticket.capacity, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 5))),
		};
		return desc;
	}
	void Save(Station *st) const override
	{
		SlSetStructListLength(st->passenger_misses.size());
		for (const auto &[key, miss] : st->passenger_misses) {
			SavedPassengerSaleMiss entry{};
			entry.destination = key.first;
			entry.kind = key.second;
			entry.tick = miss.tick;
			entry.ticket = miss.ticket;
			SlObject(&entry, this->GetLoadDescription());
		}
	}
	void Load(Station *st) const override
	{
		/* A busy station legitimately holds one miss per (destination, kind) pair, so
		 * there is no meaningful fixed cap here. UINT32_MAX keeps the plausibility
		 * check in SlGetStructListLength() that rejects a length exceeding the
		 * remaining field length, which is what stops a corrupt save from looping. */
		size_t count = SlGetStructListLength(UINT32_MAX);
		for (size_t i = 0; i < count; ++i) {
			SavedPassengerSaleMiss entry{};
			SlObject(&entry, this->GetLoadDescription());
			if (entry.kind > 3) SlErrorCorrupt("Invalid passenger sale miss kind");
			if (static_cast<uint8_t>(entry.ticket.rebooking) > static_cast<uint8_t>(PassengerRebooking::Bus)) {
				SlErrorCorrupt("Invalid passenger sale miss rebooking state");
			}
			if (!entry.ticket.quoted_shares.empty()) {
				if (entry.ticket.quoted_fare < 0 || entry.ticket.quoted_shares.size() % 2 != 0) {
					SlErrorCorrupt("Invalid passenger sale miss fare allocation");
				}
				uint64_t total = 0;
				for (size_t j = 1; j < entry.ticket.quoted_shares.size(); j += 2) total += entry.ticket.quoted_shares[j];
				const uint64_t fare = static_cast<uint64_t>(entry.ticket.quoted_fare);
				if (total != fare && !(fare == INT32_MAX && total > fare)) {
					SlErrorCorrupt("Inconsistent passenger sale miss fare allocation");
				}
			}
			PassengerSaleMiss miss;
			miss.tick = entry.tick;
			miss.ticket = std::move(entry.ticket);
			st->passenger_misses.emplace(std::pair{entry.destination, entry.kind}, std::move(miss));
		}
	}
};

struct SavedAirportTileGraphics {
	TileIndex tile;
	AirportTileAppearance appearance;
};

class AirportTileGraphicsStructHandler final : public TypedSaveLoadStructHandler<AirportTileGraphicsStructHandler, Station> {
public:
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad desc[] = {
			NSLT("tile",            SLE_VAR(SavedAirportTileGraphics, tile,                     SLE_UINT32)),
			NSLT("tile_grfid",      SLE_VAR(SavedAirportTileGraphics, appearance.graphics.tile_grfid,      SLE_LABEL)),
			NSLT("tile_id",         SLE_VAR(SavedAirportTileGraphics, appearance.graphics.tile_id,        SLE_UINT16)),
			NSLT("source_grfid",    SLE_VAR(SavedAirportTileGraphics, appearance.graphics.source_grfid,    SLE_LABEL)),
			NSLT("source_airport",  SLE_VAR(SavedAirportTileGraphics, appearance.graphics.source_airport,  SLE_UINT16)),
			NSLT("source_layout",   SLE_VAR(SavedAirportTileGraphics, appearance.graphics.source_layout,   SLE_UINT8)),
			NSLT("source_pos",      SLE_VAR(SavedAirportTileGraphics, appearance.graphics.source_pos,      SLE_UINT16)),
			NSLT("source_rotation", SLE_VAR(SavedAirportTileGraphics, appearance.graphics.source_rotation, SLE_UINT8)),
			NSLT("uses_fallback",   SLE_CONDVAR_X(SavedAirportTileGraphics, appearance.uses_fallback, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION,
					SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRPORT_GRF_TILES, 3))),
		};
		return desc;
	}

	void Save(Station *st) const override
	{
		SlSetStructListLength(st->airport.tile_graphics.size());
		for (const auto &[tile, appearance] : st->airport.tile_graphics) {
			SavedAirportTileGraphics entry{tile, appearance};
			SlObjectSaveFiltered(&entry, this->GetLoadDescription());
		}
	}

	void Load(Station *st) const override
	{
		const size_t count = SlGetStructListLength(Map::Size());
		for (size_t i = 0; i < count; ++i) {
			SavedAirportTileGraphics entry{};
			SlObjectLoadFiltered(&entry, this->GetLoadDescription());
			if (!st->airport.tile_graphics.emplace(entry.tile, entry.appearance).second) SlErrorCorrupt("Duplicate airport tile graphics entry");
		}
	}
};

static const NamedSaveLoad _station_desc[] = {
	NSL("", SLE_WRITEBYTE(Station, facilities)),
	NSL("", SLE_INCLUDE(IncludeBaseStationDescription)),
	NSLT_STRUCT<BaseStationStructHandler>("base"),

	NSL("bridge_platform_styles", SLE_CONDVARVEC_X(Station, bridge_platform_styles, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_BRIDGE_PLATFORMS, 4))),
	NSL("bridge_platform_tiles", SLE_CONDVARVEC_X(Station, bridge_platform_tiles, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_BRIDGE_PLATFORMS, 3))),
	NSL("platform_bridge", SLE_CONDVAR_X(Station, platform_bridge, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_BRIDGE_PLATFORMS))),
	NSL("bridge_road_stop_tiles", SLE_CONDVARVEC_X(Station, bridge_road_stop_tiles, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_BRIDGE_ROAD_STOP))),
	NSL("bridge_road_stop_styles", SLE_CONDVARVEC_X(Station, bridge_road_stop_styles, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_BRIDGE_ROAD_STOP, 2))),
	NSL("train_station.tile",                     SLE_VAR(Station, train_station.tile,            SLE_UINT32)),
	NSL("train_station.w",                        SLE_VAR(Station, train_station.w,               SLE_FILE_U8 | SLE_VAR_U16)),
	NSL("train_station.h",                        SLE_VAR(Station, train_station.h,               SLE_FILE_U8 | SLE_VAR_U16)),

	NSL("bus_stops",                              SLE_REF(Station, bus_stops,                     REF_ROADSTOPS)),
	NSL("truck_stops",                            SLE_REF(Station, truck_stops,                   REF_ROADSTOPS)),
	NSL("ship_station.tile",                SLE_CONDVAR_X(Station, ship_station.tile,             SLE_UINT32,                  SL_MIN_VERSION,        SLV_MULTITILE_DOCKS, SlXvFeatureTest(XSLFTO_AND, XSLFI_MULTIPLE_DOCKS, 0, 0))),
	NSL("",                                SLE_CONDNULL_X(4,                                                                   SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_MULTIPLE_DOCKS, 1, 1))),
	NSL("ship_station.tile",                  SLE_CONDVAR(Station, ship_station.tile,             SLE_UINT32,                  SLV_MULTITILE_DOCKS,   SL_MAX_VERSION)),
	NSL("ship_station.w",                     SLE_CONDVAR(Station, ship_station.w,                SLE_FILE_U8 | SLE_VAR_U16,   SLV_MULTITILE_DOCKS,   SL_MAX_VERSION)),
	NSL("ship_station.h",                     SLE_CONDVAR(Station, ship_station.h,                SLE_FILE_U8 | SLE_VAR_U16,   SLV_MULTITILE_DOCKS,   SL_MAX_VERSION)),
	NSL("docking_station.tile",               SLE_CONDVAR(Station, docking_station.tile,          SLE_UINT32,                  SLV_MULTITILE_DOCKS,   SL_MAX_VERSION)),
	NSL("docking_station.w",                  SLE_CONDVAR(Station, docking_station.w,             SLE_FILE_U8 | SLE_VAR_U16,   SLV_MULTITILE_DOCKS,   SL_MAX_VERSION)),
	NSL("docking_station.h",                  SLE_CONDVAR(Station, docking_station.h,             SLE_FILE_U8 | SLE_VAR_U16,   SLV_MULTITILE_DOCKS,   SL_MAX_VERSION)),
	NSL("docking_tiles",                 SLE_CONDVARVEC_X(Station, docking_tiles,                 SLE_UINT32,                  SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_MULTIPLE_DOCKS, 2))),
	NSL("airport.tile",                           SLE_VAR(Station, airport.tile,                  SLE_UINT32)),
	NSL("airport.w",                          SLE_CONDVAR(Station, airport.w,                     SLE_FILE_U8 | SLE_VAR_U16,   SLV_140,               SL_MAX_VERSION)),
	NSL("airport.h",                          SLE_CONDVAR(Station, airport.h,                     SLE_FILE_U8 | SLE_VAR_U16,   SLV_140,               SL_MAX_VERSION)),
	NSL("airport.type",                           SLE_VAR(Station, airport.type,                  SLE_UINT8)),
	NSL("airport.layout",                     SLE_CONDVAR(Station, airport.layout,                SLE_UINT8,                   SLV_145,               SL_MAX_VERSION)),
	NSL("",                                SLE_CONDNULL_X(1,                                                                   SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP, 1, 6))),
	NSL("airport.flags",                          SLE_VAR(Station, airport.flags,                SLE_UINT64)),
	NSL("",                                SLE_CONDNULL_X(8,                                                                   SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP, 1, 6))),
	NSL("airport.rotation",                   SLE_CONDVAR(Station, airport.rotation,              SLE_UINT8,                   SLV_145,               SL_MAX_VERSION)),
	NSL("airport.source_type",              SLE_CONDVAR_X(Station, airport.source_type,             SLE_UINT8,                   SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRPORT_GRF_TILES, 1, 1))),
	NSL("airport.source_layout",            SLE_CONDVAR_X(Station, airport.source_layout,           SLE_UINT8,                   SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRPORT_GRF_TILES, 1, 1))),
	NSLT_STRUCTLIST<AirportTileGraphicsStructHandler>("airport.tile_graphics", SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRPORT_GRF_TILES, 2)),
	NSL("",                                  SLEG_CONDARR(_old_st_persistent_storage.storage,     SLE_UINT32, 16,              SLV_145,               SLV_161)),
	NSL("irport.psa",                         SLE_CONDREF(Station, airport.psa,                   REF_STORAGE,                 SLV_161,               SL_MAX_VERSION)),

	NSL("indtype",                                SLE_VAR(Station, indtype,                       SLE_UINT8)),
	NSL("extra_name_index",                 SLE_CONDVAR_X(Station, extra_name_index,              SLE_UINT16,                  SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTRA_STATION_NAMES))),

	NSL("time_since_load",                        SLE_VAR(Station, time_since_load,               SLE_UINT8)),
	NSL("time_since_unload",                      SLE_VAR(Station, time_since_unload,             SLE_UINT8)),
	NSL("",                                SLEG_CONDVAR_X(_old_last_vehicle_type,                 SLE_UINT8,                   SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_ST_LAST_VEH_TYPE, 0, 0))),
	NSL("",                                SLE_CONDNULL_X(1,                                                                   SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_JOKERPP))),
	NSL("had_vehicle_of_type",                    SLE_VAR(Station, had_vehicle_of_type,           SLE_UINT8)),
	NSL("loading_vehicles",                       SLE_VEC(Station, loading_vehicles,              REF_VEHICLE)),
	NSL("always_accepted",                    SLE_CONDVAR_X(Station, always_accepted,             SLE_FILE_U32 | SLE_VAR_U128, SLV_127,               SLV_EXTEND_CARGOTYPES, SlXvFeatureTest(XSLFTO_AND, XSLFI_CARGO_TYPES_128, 0, 0))),
	NSL("always_accepted",                    SLE_CONDVAR_X(Station, always_accepted,             SLE_FILE_U64 | SLE_VAR_U128, SLV_EXTEND_CARGOTYPES, SL_MAX_VERSION,       SlXvFeatureTest(XSLFTO_AND, XSLFI_CARGO_TYPES_128, 0, 0))),
	NSL("always_accepted",                    SLE_CONDVAR_X(Station, always_accepted,             SLE_UINT128,                 SLV_EXTEND_CARGOTYPES, SL_MAX_VERSION,       SlXvFeatureTest(XSLFTO_AND, XSLFI_CARGO_TYPES_128, 1))),
	NSL("",                                SLE_CONDNULL_X(32 * 24,                                                             SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_JOKERPP, SL_JOKER_1_22))),

	NSL("",                                 SLE_CONDVAR_X(Station, station_cargo_history_cargoes, SLE_FILE_U64 | SLE_VAR_U128, SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_STATION_CARGO_HISTORY))),
	NSLT_STRUCTLIST<StationGoodsStructHandler>("goods"),
	NSLT_STRUCTLIST<PassengerRouteHandler>("passenger_routes", SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 7)),
	NSLT_STRUCTLIST<PassengerMissHandler>("passenger_misses", SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 20)),
	NSL("next_passenger_sale", SLE_CONDVAR_X(Station, next_passenger_sale, SLE_UINT64, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 7))),
	NSL("passenger_sale_requested", SLE_CONDVAR_X(Station, passenger_sale_requested, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 20))),
	NSLT_STRUCT<StationCargoHistoryStructHandler>("cargo_history"),
};

static const NamedSaveLoad _waypoint_desc[] = {
	NSL("", SLE_WRITEBYTE(Waypoint, facilities)),
	NSL("", SLE_INCLUDE(IncludeBaseStationDescription)),
	NSLT_STRUCT<BaseStationStructHandler>("base"),

	NSL("bridge_ramp", SLE_CONDVAR_X(Waypoint, bridge_ramp, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_BRIDGE_PLATFORMS, 6))),
	NSL("bridge_waypoint_tiles", SLE_CONDVARVEC_X(Waypoint, bridge_waypoint_tiles, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_BRIDGE_PLATFORMS, 7))),
	NSL("bridge_waypoint_styles", SLE_CONDVARVEC_X(Waypoint, bridge_waypoint_styles, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_BRIDGE_PLATFORMS, 7))),
	NSL("town_cn",                                SLE_VAR(Waypoint, town_cn,                      SLE_UINT16)),

	NSL("train_station.tile",                 SLE_CONDVAR(Waypoint, train_station.tile,           SLE_UINT32,                  SLV_124,               SL_MAX_VERSION)),
	NSL("train_station.w",                    SLE_CONDVAR(Waypoint, train_station.w,              SLE_FILE_U8 | SLE_VAR_U16,   SLV_124,               SL_MAX_VERSION)),
	NSL("train_station.h",                    SLE_CONDVAR(Waypoint, train_station.h,              SLE_FILE_U8 | SLE_VAR_U16,   SLV_124,               SL_MAX_VERSION)),
	NSL("waypoint_flags",                   SLE_CONDVAR_X(Waypoint, waypoint_flags,               SLE_UINT16,                  SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_WAYPOINT_FLAGS))),
	NSL("road_waypoint_area.tile",          SLE_CONDVAR_X(Waypoint, road_waypoint_area.tile,      SLE_UINT32,                  SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_WAYPOINTS))),
	NSL("road_waypoint_area.w",             SLE_CONDVAR_X(Waypoint, road_waypoint_area.w,         SLE_FILE_U8 | SLE_VAR_U16,   SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_WAYPOINTS))),
	NSL("road_waypoint_area.h",             SLE_CONDVAR_X(Waypoint, road_waypoint_area.h,         SLE_FILE_U8 | SLE_VAR_U16,   SL_MIN_VERSION,        SL_MAX_VERSION,      SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_WAYPOINTS))),
};

static const NamedSaveLoad _custom_roadstop_tile_data_desc[] = {
	NSL("tile",            SLE_VAR(RoadStopTileData, tile,            SLE_UINT32)),
	NSL("random_bits",     SLE_VAR(RoadStopTileData, random_bits,     SLE_UINT8)),
	NSL("animation_frame", SLE_VAR(RoadStopTileData, animation_frame, SLE_UINT8)),
};

class StationSpecListStructHandler final : public TypedSaveLoadStructHandler<StationSpecListStructHandler, BaseStation> {
public:
	NamedSaveLoadTable GetDescription() const override
	{
		return _station_speclist_desc;
	}

	void Save(BaseStation *bst) const override
	{
		SlSetStructListLength(bst->speclist.size());
		for (StationSpecList &spec : bst->speclist) {
			SlObjectSaveFiltered(&spec, this->GetLoadDescription());
		}
	}

	void Load(BaseStation *bst) const override
	{
		bst->speclist.resize(SlGetStructListLength(UINT8_MAX));
		for (StationSpecList &spec : bst->speclist) {
			SlObjectLoadFiltered(&spec, this->GetLoadDescription());
		}
	}
};

class RoadStopSpecListStructHandler final : public TypedSaveLoadStructHandler<RoadStopSpecListStructHandler, BaseStation> {
public:
	NamedSaveLoadTable GetDescription() const override
	{
		return _roadstop_speclist_desc;
	}

	void Save(BaseStation *bst) const override
	{
		SlSetStructListLength(bst->roadstop_speclist.size());
		for (RoadStopSpecList &spec : bst->roadstop_speclist) {
			SlObjectSaveFiltered(&spec, this->GetLoadDescription());
		}
	}

	void Load(BaseStation *bst) const override
	{
		bst->roadstop_speclist.resize(SlGetStructListLength(UINT8_MAX));
		for (RoadStopSpecList &spec : bst->roadstop_speclist) {
			SlObjectLoadFiltered(&spec, this->GetLoadDescription());
		}
	}
};

class RoadStopTileDataStructHandler final : public TypedSaveLoadStructHandler<RoadStopTileDataStructHandler, BaseStation> {
public:
	NamedSaveLoadTable GetDescription() const override
	{
		return _custom_roadstop_tile_data_desc;
	}

	void Save(BaseStation *bst) const override
	{
		SlSetStructListLength(bst->custom_roadstop_tile_data.size());
		for (RoadStopTileData &data : bst->custom_roadstop_tile_data) {
			SlObjectSaveFiltered(&data, this->GetLoadDescription());
		}
	}

	void Load(BaseStation *bst) const override
	{
		bst->custom_roadstop_tile_data.resize(SlGetStructListLength(UINT32_MAX));
		for (RoadStopTileData &data : bst->custom_roadstop_tile_data) {
			SlObjectLoadFiltered(&data, this->GetLoadDescription());
		}
	}
};

struct NormalStationStructHandler final : public TypedSaveLoadStructHandler<NormalStationStructHandler, BaseStation> {
	NamedSaveLoadTable GetDescription() const override
	{
		return _station_desc;
	}

	void Save(BaseStation *bst) const override
	{
		if (bst->facilities.Test(StationFacility::Waypoint)) return;
		SlObjectSaveFiltered(static_cast<Station *>(bst), this->GetLoadDescription());
	}

	void Load(BaseStation *bst) const override
	{
		if (bst->facilities.Test(StationFacility::Waypoint)) SlErrorCorrupt("Waypoint with normal station struct");
		SlObjectLoadFiltered(static_cast<Station *>(bst), this->GetLoadDescription());
	}
};

struct WaypointStructHandler final : public TypedSaveLoadStructHandler<WaypointStructHandler, BaseStation> {
	NamedSaveLoadTable GetDescription() const override
	{
		return _waypoint_desc;
	}

	void Save(BaseStation *bst) const override
	{
		if (!bst->facilities.Test(StationFacility::Waypoint)) return;
		SlObjectSaveFiltered(static_cast<Waypoint *>(bst), this->GetLoadDescription());
	}

	void Load(BaseStation *bst) const override
	{
		if (!bst->facilities.Test(StationFacility::Waypoint)) SlErrorCorrupt("Normal station with waypoint struct");
		SlObjectLoadFiltered(static_cast<Waypoint *>(bst), this->GetLoadDescription());
	}
};


static const NamedSaveLoad _table_station_desc[] = {
	NSLT("facilities", SLE_WRITEBYTE(BaseStation, facilities)),
	NSLT_STRUCT<NormalStationStructHandler>("normal"),
	NSLT_STRUCT<WaypointStructHandler>("waypoint"),
	NSLT_STRUCTLIST<StationSpecListStructHandler>("speclist"),
	NSLT_STRUCTLIST<RoadStopSpecListStructHandler>("roadstopspeclist"),
	NSLT_STRUCTLIST<RoadStopTileDataStructHandler>("roadstoptiledata"),
};

static void Save_STNN()
{
	SaveLoadTableData slt = SlTableHeader(_table_station_desc);

	/* Write the stations */
	for (BaseStation *st : BaseStation::Iterate()) {
		SlSetArrayIndex(st->index);
		SlObjectSaveFiltered(st, slt);
	}
}

static void PostLoadStation_STNN(BaseStation *bst)
{
	if (SlXvIsFeaturePresent(XSLFI_GRF_ROADSTOPS, 1, 1)) {
		for (size_t i = 0; i < _custom_road_stop_tiles.size(); i++) {
			bst->custom_roadstop_tile_data.push_back({ _custom_road_stop_tiles[i], (uint8_t)GB(_custom_road_stop_data[i], 0, 8), (uint8_t)GB(_custom_road_stop_data[i], 8, 8) });
		}
		_custom_road_stop_tiles.clear();
		_custom_road_stop_data.clear();
	}
}

static void Load_STNN_table()
{
	SaveLoadTableData slt = SlTableHeaderOrRiff(_table_station_desc);

	int index;
	while ((index = SlIterateArray()) != -1) {
		bool waypoint = static_cast<StationFacilities>(SlReadByte()).Test(StationFacility::Waypoint);

		BaseStation *bst = waypoint ? (BaseStation *)Waypoint::CreateAtIndex(StationID(index)) : Station::CreateAtIndex(StationID(index));
		SlObjectLoadFiltered(bst, slt);
		PostLoadStation_STNN(bst);
	}
}

static void Load_STNN()
{
	_num_flows = 0;
	_num_specs = 0;
	_num_roadstop_specs = 0;
	_num_roadstop_custom_tiles = 0;
	_cargo_reserved_count = 0;

	if (SlIsTableChunk()) {
		Load_STNN_table();
		return;
	}

	std::vector<SaveLoad> filtered_station_desc = SlFilterNamedSaveLoadTable(_station_desc);
	std::vector<SaveLoad> filtered_waypoint_desc = SlFilterNamedSaveLoadTable(_waypoint_desc);
	std::vector<SaveLoad> filtered_goods_desc = SlFilterNamedSaveLoadTable(GetGoodsDesc());
	std::vector<SaveLoad> cargo_list_desc = SlFilterNamedSaveLoadTable(_cargo_list_desc);
	std::vector<SaveLoad> filtered_station_speclist_desc = SlFilterNamedSaveLoadTable(_station_speclist_desc);
	std::vector<SaveLoad> filtered_roadstop_speclist_desc = SlFilterNamedSaveLoadTable(_roadstop_speclist_desc);
	std::vector<SaveLoad> custom_roadstop_tile_data_desc = SlFilterNamedSaveLoadTable(_custom_roadstop_tile_data_desc);

	std::unique_ptr<GoodsEntryData> spare_ged;

	const uint num_cargo = GetSavedCargoCount();
	ReadBuffer *reader = ReadBuffer::GetCurrent();

	const bool read_restricted = !IsSavegameVersionBefore(SLV_187);

	int index;
	while ((index = SlIterateArray()) != -1) {
		bool waypoint = static_cast<StationFacilities>(SlReadByte()).Test(StationFacility::Waypoint);

		BaseStation *bst = waypoint ? (BaseStation *)Waypoint::CreateAtIndex(StationID(index)) : Station::CreateAtIndex(StationID(index));
		SlObjectLoadFiltered(bst, waypoint ? SaveLoadTable(filtered_waypoint_desc) : SaveLoadTable(filtered_station_desc));

		if (!waypoint) {
			Station *st = Station::From(bst);

			/* Before savegame version 161, persistent storages were not stored in a pool. */
			if (IsSavegameVersionBefore(SLV_161) && !IsSavegameVersionBefore(SLV_145) && st->facilities.Test(StationFacility::Airport)) {
				/* Store the old persistent storage. The GRFID will be added later. */
				assert(PersistentStorage::CanAllocateItem());
				st->airport.psa = PersistentStorage::Create(GrfID{}, GrfSpecFeature::Invalid, TileIndex{});
				std::copy(std::begin(_old_st_persistent_storage.storage), std::end(_old_st_persistent_storage.storage), std::begin(st->airport.psa->storage));
			}

			for (CargoType i{}; i < num_cargo; i++) {
				GoodsEntry &ge = st->goods[i];
				if (ge.data == nullptr) {
					if (spare_ged != nullptr) {
						ge.data = std::move(spare_ged);
					} else {
						ge.data.reset(new GoodsEntryData());
					}
				}
				SlObjectLoadFiltered(&ge, filtered_goods_desc);
				ge.data->cargo.LoadSetReservedCount(_cargo_reserved_count);
				StationID prev_source = StationID::Invalid();
				if (SlXvIsFeaturePresent(XSLFI_FLOW_STAT_FLAGS)) {
					ge.data->flows.reserve(_num_flows);
					for (uint32_t j = 0; j < _num_flows; ++j) {
						FlowSaveLoad flow;
						RawReadBuffer buf = reader->ReadRawBytes(2 + 4);
						flow.source = StationID(buf.RawReadUint16());
						uint32_t flow_count = buf.RawReadUint32();

						buf = reader->ReadRawBytes(2 + 4 + 1);
						flow.via = StationID(buf.RawReadUint16());
						flow.share = buf.RawReadUint32();
						flow.restricted = (buf.RawReadByte() != 0);
						FlowStat *fs = &(*(ge.data->flows.insert(ge.data->flows.end(), FlowStat(flow.source, flow.via, flow.share, flow.restricted))));
						for (uint32_t k = 1; k < flow_count; ++k) {
							buf = reader->ReadRawBytes(2 + 4 + 1);
							flow.via = StationID(buf.RawReadUint16());
							flow.share = buf.RawReadUint32();
							flow.restricted = (buf.RawReadByte() != 0);
							fs->AppendShare(flow.via, flow.share, flow.restricted);
						}
						fs->SetRawFlags(SlReadUint16());
					}
				} else if (SlXvIsFeatureMissing(XSLFI_CHILLPP)) {
					FlowSaveLoad flow;
					FlowStat *fs = nullptr;
					for (uint32_t j = 0; j < _num_flows; ++j) {
						// SlObject(&flow, _flow_desc); /* this is highly performance-sensitive, manually unroll */
						RawReadBuffer buf = reader->ReadRawBytes(2 + 2 + 4 + (read_restricted ? 1 : 0));
						flow.source = StationID(buf.RawReadUint16());
						flow.via = StationID(buf.RawReadUint16());
						flow.share = buf.RawReadUint32();
						if (read_restricted) flow.restricted = (buf.RawReadByte() != 0);

						if (fs == nullptr || prev_source != flow.source) {
							fs = &(*(ge.data->flows.insert(ge.data->flows.end(), FlowStat(flow.source, flow.via, flow.share, flow.restricted))));
						} else {
							fs->AppendShare(flow.via, flow.share, flow.restricted);
						}
						prev_source = flow.source;
					}
				}
				if (IsSavegameVersionBefore(SLV_183) && SlXvIsFeatureMissing(XSLFI_CHILLPP)) {
					SwapPackets(&ge);
				} else {
					if (SlXvIsFeaturePresent(XSLFI_CHILLPP)) {
						SlSkipBytes(8);
						uint num_links = SlReadUint16();
						uint num_flows = SlReadUint32();
						SlSkipBytes(6);
						SlSkipBytes(18 * num_links);
						SlSkipBytes(16 * num_flows);
					}

					StationCargoPair pair;
					for (uint j = 0; j < _num_dests; ++j) {
						SlObjectLoadFiltered(&pair, cargo_list_desc);
						const_cast<StationCargoPacketMap &>(*(ge.data->cargo.Packets()))[pair.first].swap(pair.second);
						assert(pair.second.empty());
					}
				}
				if (SlXvIsFeatureMissing(XSLFI_ST_LAST_VEH_TYPE)) ge.last_vehicle_type = _old_last_vehicle_type;
				if (ge.data->MayBeRemoved()) {
					spare_ged = std::move(ge.data);
				}
			}

			st->station_cargo_history.resize(CountBits(st->station_cargo_history_cargoes));
			LoadStationCargoHistoryData(st);
		}

		if (_num_specs != 0) {
			/* Allocate speclist memory when loading a game */
			bst->speclist.resize(_num_specs);
			for (uint i = 0; i < bst->speclist.size(); i++) {
				SlObjectLoadFiltered(&bst->speclist[i], filtered_station_speclist_desc);
			}
		}

		if (_num_roadstop_specs != 0) {
			/* Allocate speclist memory when loading a game */
			bst->roadstop_speclist.resize(_num_roadstop_specs);
			for (uint i = 0; i < bst->roadstop_speclist.size(); i++) {
				SlObjectLoadFiltered(&bst->roadstop_speclist[i], filtered_roadstop_speclist_desc);
			}
		}

		if (_num_roadstop_custom_tiles != 0) {
			/* Allocate custom road stop tile data memory when loading a game */
			bst->custom_roadstop_tile_data.resize(_num_roadstop_custom_tiles);
			for (uint i = 0; i < bst->custom_roadstop_tile_data.size(); i++) {
				SlObjectLoadFiltered(&bst->custom_roadstop_tile_data[i], custom_roadstop_tile_data_desc);
			}
		}

		PostLoadStation_STNN(bst);
	}
}

static void Ptrs_STNN()
{
	/* Don't run when savegame version lower than 123. */
	if (IsSavegameVersionBefore(SLV_123)) return;

	std::vector<SaveLoad> filtered_station_desc = SlFilterNamedSaveLoadTable(_station_desc);
	std::vector<SaveLoad> filtered_waypoint_desc = SlFilterNamedSaveLoadTable(_waypoint_desc);
	std::vector<SaveLoad> filtered_goods_desc = SlFilterNamedSaveLoadTable(GetGoodsDesc());
	std::vector<SaveLoad> cargolist_desc = SlFilterNamedSaveLoadTable(_cargo_list_desc);

	if (!IsSavegameVersionBefore(SLV_183)) {
		assert(filtered_goods_desc.size() == 0);
	}

	uint num_cargo = GetSavedCargoCount();
	for (Station *st : Station::Iterate()) {
		for (CargoType i{}; i < num_cargo; i++) {
			GoodsEntry *ge = &st->goods[i];
			if (IsSavegameVersionBefore(SLV_183) && SlXvIsFeatureMissing(XSLFI_CHILLPP)) {
				SwapPackets(ge);
				SlObjectPtrOrNullFiltered(ge, filtered_goods_desc);
				SwapPackets(ge);
			} else {
				//SlObject(ge, GetGoodsDesc());
				if (ge->data != nullptr) {
					for (StationCargoPacketMap::ConstMapIterator it = ge->data->cargo.Packets()->begin(); it != ge->data->cargo.Packets()->end(); ++it) {
						SlObjectPtrOrNullFiltered(const_cast<StationCargoPair *>(&(*it)), cargolist_desc);
					}
				}
			}
		}
		SlObjectPtrOrNullFiltered(st, filtered_station_desc);
	}

	for (Waypoint *wp : Waypoint::Iterate()) {
		SlObjectPtrOrNullFiltered(wp, filtered_waypoint_desc);
	}
}

static void Load_DOCK()
{
	extern void SlSkipArray();
	SlSkipArray();
}

static const ChunkHandler station_chunk_handlers[] = {
	{ 'STNS', nullptr,       Load_STNS,     Ptrs_STNS,     nullptr, ChunkType::ReadOnly },
	{ 'STNN', Save_STNN,     Load_STNN,     Ptrs_STNN,     nullptr, ChunkType::Table },
	MakeUpstreamChunkHandler<'ROAD', GeneralUpstreamChunkLoadInfo>(),
	{ 'DOCK', nullptr,       Load_DOCK,     nullptr,       nullptr, ChunkType::ReadOnly },
};

extern const ChunkHandlerTable _station_chunk_handlers(station_chunk_handlers);
