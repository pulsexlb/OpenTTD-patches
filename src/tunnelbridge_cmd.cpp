/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/**
 * @file tunnelbridge_cmd.cpp This file deals with tunnels and bridges (non-gui stuff).
 * @todo separate this file into two.
 */

#include "stdafx.h"
#include "waypoint_func.h"
#include <set>
#include "newgrf_object.h"
#include "blueprint.h"
#include "viewport_func.h"
#include "command_func.h"
#include "town.h"
#include "train.h"
#include "ship.h"
#include "roadveh.h"
#include "pathfinder/yapf/yapf_cache.h"
#include "pathfinder/water_regions.h"
#include "newgrf_sound.h"
#include "autoslope.h"
#include "tunnelbridge_map.h"
#include "tunnelbridge_cmd.h"
#include "bridge_junction.h"
#include "bridge_signal_map.h"
#include "tunnel_base.h"
#include "strings_func.h"
#include "date_func.h"
#include "clear_func.h"
#include "vehicle_func.h"
#include "vehicle_gui.h"
#include "sound_func.h"
#include "tunnelbridge.h"
#include "cheat_type.h"
#include "elrail_func.h"
#include "pbs.h"
#include "company_base.h"
#include "newgrf_railtype.h"
#include "newgrf_roadtype.h"
#include "object_base.h"
#include "object.h"
#include "water.h"
#include "company_gui.h"
#include "viewport_func.h"
#include "station_map.h"
#include "rail_platform_geometry.h"
#include "industry_map.h"
#include "object_map.h"
#include "newgrf_station.h"
#include "station_func.h"
#include "tracerestrict.h"
#include <queue>
#include "tracerestrict_overtaking.h"
#include "train_speed_adaptation.h"
#include "newgrf_roadstop.h"
#include "newgrf_newsignals.h"
#include "spritecache.h"
#include "debug.h"
#include "landscape_cmd.h"
#include "terraform_cmd.h"
#include "tile_cmd.h"
#include "depot_bridge.h"
#include "rail_settings.h"
#include "road_layout_func.h"

#include "pathfinder/yapf/yapf.h"
#include "pathfinder/pathfinder_type.h"
#include "infrastructure_func.h"
#include "table/strings.h"
#include "table/bridge_land.h"

#include "roadstop_base.h"
#include "station_base.h"
#include "waypoint_base.h"
#include "buried_rail_depot.h"
#include "depot_base.h"
#include "underground_rail.h"
#include "underground_road.h"
#include "underground_reservation.h"
#include "legacy_tunnel_migration.h"
#include "safeguards.h"


BridgeSpec _bridge[MAX_BRIDGES]; ///< The specification of all bridges.
TileIndex _build_tunnel_endtile; ///< The end of a tunnel; as hidden return from the tunnel build command for GUI purposes.

/** Z position of the bridge sprites relative to bridge height (downwards) */
static const int BRIDGE_Z_START = 3;

extern void DrawTrackBits(TileInfo *ti, TrackBits track);
extern void DrawRoadBitsTunnelBridge(TileInfo *ti);
extern const std::array<NonSteepSlopeIndexArray<RoadBits>, 2> _invalid_tileh_slopes_road;

extern CommandCost IsRailStationBridgeAboveOk(TileIndex tile, const StationSpec *statspec, StationType station_type, uint8_t layout, BridgeAboveInfo bridge_above);
extern CommandCost IsRoadStopBridgeAboveOK(TileIndex tile, const RoadStopSpec *spec, StationType station_type, bool drive_through, DiagDirection entrance, BridgeAboveInfo bridge_above);
extern CommandCost IsDockBridgeAboveOK(TileIndex tile, BridgeAboveInfo bridge_above);
extern CommandCost IsLockBridgeAboveOK(TileIndex tile, LockPart lock_part, DiagDirection dir, BridgeAboveInfo bridge_above);

/**
 * Mark bridge tiles dirty.
 * Note: The bridge does not need to exist, everything is passed via parameters.
 * @param begin Start tile.
 * @param end End tile.
 * @param direction Direction from \a begin to \a end.
 * @param bridge_height Bridge height level.
 */
void MarkBridgeDirty(TileIndex begin, TileIndex end, DiagDirection direction, uint bridge_height, ViewportMarkDirtyFlags flags)
{
	TileIndexDiff delta = TileOffsByDiagDir(direction);
	for (TileIndex t = begin; t != end; t += delta) {
		MarkTileDirtyByTile(t, flags, bridge_height - TileHeight(t));
	}
	MarkTileDirtyByTile(end, flags);
}

/**
 * Mark bridge tiles dirty.
 * @param tile Bridge head.
 * @param end Other end bridge head.
 * @param flags To tell if an update is relevant or not (for example, animations in map mode are not)
 */
void MarkBridgeDirty(TileIndex tile, TileIndex end, ViewportMarkDirtyFlags flags)
{
	MarkBridgeDirty(tile, end, GetTunnelBridgeDirection(tile), GetBridgeHeight(tile), flags);
}

/**
 * Mark bridge or tunnel tiles dirty.
 * @param tile Bridge head or tunnel entrance.
 * @param end Other end bridge head or tunnel entrance.
 * @param flags To tell if an update is relevant or not (for example, animations in map mode are not)
 */
void MarkBridgeOrTunnelDirty(TileIndex tile, TileIndex end, ViewportMarkDirtyFlags flags)
{
	if (IsBridge(tile)) {
		MarkBridgeDirty(tile, end, flags);
	} else {
		MarkTileDirtyByTile(tile, flags);
		MarkTileDirtyByTile(end, flags);
	}
}

/**
 * Mark bridge or tunnel tiles dirty on tunnel/bridge head reservation change
 * @param tile Bridge head or tunnel entrance.
 * @param flags To tell if an update is relevant or not (for example, animations in map mode are not)
 */
void MarkBridgeOrTunnelDirtyOnReservationChange(TileIndex tile, ViewportMarkDirtyFlags flags)
{
	if (IsTunnelBridgeSignalSimulationBidirectional(tile)) {
		/* Redraw whole bridge/tunnel */
		MarkBridgeOrTunnelDirty(tile, GetOtherTunnelBridgeEnd(tile), flags);
	} else if (IsTunnelBridgeWithSignalSimulation(tile)) {
		if (IsBridge(tile)) {
			MarkTileDirtyByTile(tile, flags);
		} else {
			MarkTileGroundDirtyByTile(tile, flags);
		}
	} else if (IsBridge(tile)) {
		MarkBridgeDirty(tile, GetOtherTunnelBridgeEnd(tile), flags);
	} else {
		MarkTileGroundDirtyByTile(tile, flags);
	}
}

uint GetBestTunnelBridgeSignalSimulationSpacing(TileIndex begin, TileIndex end, int target)
{
	if (target <= 2) return target;
	int length = GetTunnelBridgeLength(begin, end);
	if (target > length || ((length + 1) % target) == 0) return target;

	int lower = target - (target / 4);
	int upper = std::min<int>(16, target + (target / 3));

	if ((target * 2) >= length) {
		/* See whether signal would be better in the middle */
		lower = (length + 1) / 2;
	}

	int best_gap = -1;
	int best_spacing = 0;
	for (int i = lower; i <= upper; i++) {
		int gap = length % i;
		if (gap > best_gap) {
			best_gap = gap;
			best_spacing = i;
		}
	}
	return best_spacing;
}

/** Whether an interior slot of the regular signal grid is usable, without renumbering other slots. */
bool IsTunnelBridgeMiddleSignalPosition(TileIndex entrance, uint offset)
{
	if (!IsBridge(entrance)) return true;
	const TileIndexDiff step = TileOffsByDiagDir(GetTunnelBridgeDirection(entrance));
	return GetBridgePlatform(entrance + step * static_cast<int>(offset)) == nullptr;
}

uint CountTunnelBridgeMiddleSignals(TileIndex entrance, TileIndex exit, uint spacing)
{
	const uint length = GetTunnelBridgeLength(entrance, exit);
	if (!IsBridge(entrance) || GetBridgePlatformByRamp(entrance) == nullptr) return length / spacing;

	uint count = 0;
	for (uint offset = spacing; offset <= length; offset += spacing) {
		if (IsTunnelBridgeMiddleSignalPosition(entrance, offset)) ++count;
	}
	return count;
}

/**
 * Get number of signals on bridge or tunnel with signal simulation.
 * @param begin The begin of the tunnel or bridge.
 * @param end   The end of the tunnel or bridge.
 * @pre IsTunnelBridgeWithSignalSimulation(begin)
 */
uint GetTunnelBridgeSignalSimulationSignalCount(TileIndex begin, TileIndex end)
{
	uint result = 0;
	for (TileIndex entrance : {begin, end}) {
		if (!IsTunnelBridgeSignalSimulationEntrance(entrance)) continue;
		const TileIndex exit = entrance == begin ? end : begin;
		result += 2 + CountTunnelBridgeMiddleSignals(entrance, exit, GetTunnelBridgeSignalSimulationSpacing(entrance));
	}
	return result;
}

/** Discard the signal state of this platform tile for each direction across the bridge. */
void ClearBridgeMiddleSignalsAtPlatform(TileIndex ramp, TileIndex tile)
{
	for (TileIndex entrance : {ramp, GetOtherBridgeEnd(ramp)}) {
		if (!IsTunnelBridgeSignalSimulationEntrance(entrance)) continue;
		const uint spacing = GetTunnelBridgeSignalSimulationSpacing(entrance);
		const uint offset = DistanceManhattan(entrance, tile);
		if (offset % spacing != 0) continue;
		const uint signal = offset / spacing - 1;
		if (GetBridgeEntranceSimulatedSignalState(entrance, signal) == SignalState::Red) {
			SetBridgeEntranceSimulatedSignalState(entrance, signal, SignalState::Green);
		}
	}
}

/** Refresh both ends when a platform changes the bridge's signal layout. */
void UpdateBridgeSignalsAfterPlatformChange(TileIndex ramp, TileIndex end, uint previous_count)
{
	const uint count = GetTunnelBridgeSignalSimulationSignalCount(ramp, end);
	if (count == previous_count) return;

	const Owner owner = GetTileOwner(ramp);
	if (auto *company = Company::GetIfValid(owner)) {
		company->infrastructure.signal -= previous_count;
		company->infrastructure.signal += count;
	}
	const Track track = DiagDirToDiagTrack(GetTunnelBridgeDirection(ramp));
	for (TileIndex head : {ramp, end}) {
		AddSideToSignalBuffer(head, DiagDirection::Invalid, owner);
		if (_extra_aspects > 0 && IsTunnelBridgeSignalSimulationEntrance(head)) {
			UpdateAspectDeferred(head, GetTunnelBridgeEntranceTrackdir(head));
		}
		YapfNotifyTrackLayoutChange(head, track);
		AutoYieldSignalChanged(head, track);
	}
	UpdateSignalsInBuffer();
	MarkBridgeDirty(ramp, end, VMDF_NOT_MAP_MODE);
	DirtyCompanyInfrastructureWindows(owner);
}

/** Reset the data been eventually changed by the grf loaded. */
void ResetBridges()
{
	std::ranges::copy(_orig_bridge, std::begin(_bridge));
}

/**
 * Calculate the price factor for building a long bridge.
 * Basically the cost delta is 1,1, 1, 2,2, 3,3,3, 4,4,4,4, 5,5,5,5,5, 6,6,6,6,6,6,  7,7,7,7,7,7,7,  8,8,8,8,8,8,8,8,
 * @param length Length of the bridge.
 * @return Price factor for the bridge.
 */
int CalcBridgeLenCostFactor(int length)
{
	if (length < 2) return length;

	length -= 2;
	int sum = 2;
	for (int delta = 1;; delta++) {
		for (int count = 0; count < delta; count++) {
			if (length == 0) return sum;
			sum += delta;
			length--;
		}
	}
}

/**
 * Get the foundation for a bridge.
 * @param tileh The slope to build the bridge on.
 * @param axis The axis of the bridge entrance.
 * @return The foundation required.
 */
Foundation GetBridgeFoundation(Slope tileh, Axis axis)
{
	if (tileh == SLOPE_FLAT ||
			((tileh == SLOPE_NE || tileh == SLOPE_SW) && axis == Axis::X) ||
			((tileh == SLOPE_NW || tileh == SLOPE_SE) && axis == Axis::Y)) return Foundation::None;

	return (HasSlopeHighestCorner(tileh) ? InclinedFoundation(axis) : FlatteningFoundation(tileh));
}

/**
 * Determines if the track on a bridge ramp is flat or goes up/down.
 *
 * @param tileh Slope of the tile under the bridge head
 * @param axis Orientation of bridge
 * @return true iff the track is flat.
 */
bool HasBridgeFlatRamp(Slope tileh, Axis axis)
{
	ApplyFoundationToSlope(GetBridgeFoundation(tileh, axis), tileh);
	/* If the foundation slope is flat the bridge has a non-flat ramp and vice versa. */
	return (tileh != SLOPE_FLAT);
}

/**
 * Test if bridge piece uses a custom sprite table.
 * @param bridge_type Bridge type.
 * @param piece Bridge piece.
 * @return True iff a custom sprite table is used for the bridge piece.
 */
static bool BridgeHasCustomSpriteTable(BridgeType bridge_type, BridgePieces piece)
{
	assert(piece < NUM_BRIDGE_PIECES);
	const BridgeSpec *bridge = GetBridgeSpec(bridge_type);
	return piece < bridge->sprite_table.size() && !bridge->sprite_table[piece].empty();
}

/**
 * Get the sprite table for a rail/road bridge piece.
 * @param bridge_type Bridge type.
 * @param piece Bridge piece.
 * @return Sprite table for the bridge piece.
 */
static std::span<const PalSpriteID> GetBridgeSpriteTable(BridgeType bridge_type, BridgePieces piece)
{
	const BridgeSpec *bridge = GetBridgeSpec(bridge_type);
	assert(piece < NUM_BRIDGE_PIECES);
	if (piece < bridge->sprite_table.size() && !bridge->sprite_table[piece].empty()) return bridge->sprite_table[piece];

	return _bridge_sprite_table[bridge_type][piece];
}


/**
 * Determines the foundation for the bridge head, and tests if the resulting slope is valid.
 *
 * @param bridge_piece Direction of the bridge head.
 * @param axis Axis of the bridge
 * @param tileh Slope of the tile under the north bridge head; returns slope on top of foundation
 * @param z TileZ corresponding to tileh, gets modified as well
 * @return Error or cost for bridge foundation
 */
static CommandCost CheckBridgeSlope(BridgePieces bridge_piece, Axis axis, Slope &tileh, int &z)
{
	assert(bridge_piece == BRIDGE_PIECE_NORTH || bridge_piece == BRIDGE_PIECE_SOUTH);

	Foundation f = GetBridgeFoundation(tileh, axis);
	z += ApplyFoundationToSlope(f, tileh);

	Slope valid_inclined;
	if (bridge_piece == BRIDGE_PIECE_NORTH) {
		valid_inclined = (axis == Axis::X ? SLOPE_NE : SLOPE_NW);
	} else {
		valid_inclined = (axis == Axis::X ? SLOPE_SW : SLOPE_SE);
	}
	if ((tileh != SLOPE_FLAT) && (tileh != valid_inclined)) return CMD_ERROR;

	if (f == Foundation::None) return CommandCost();

	return CommandCost(ExpensesType::Construction, _price[Price::BuildFoundation]);
}

/**
 * Is a bridge of the specified type and length available?
 * @param bridge_type Wanted type of bridge.
 * @param bridge_len  Wanted length of the bridge.
 * @param flags       Type of operation.
 * @return A succeeded (the requested bridge is available) or failed (it cannot be built) command.
 */
CommandCost CheckBridgeAvailability(BridgeType bridge_type, uint bridge_len, DoCommandFlags flags)
{
	if (flags.Test(DoCommandFlag::QueryCost)) {
		if (bridge_len <= _settings_game.construction.max_bridge_length) return CommandCost();
		return CommandCost(STR_ERROR_BRIDGE_TOO_LONG);
	}

	if (bridge_type >= MAX_BRIDGES) return CMD_ERROR;

	const BridgeSpec *b = GetBridgeSpec(bridge_type);
	if (b->avail_year > CalTime::CurYear()) return CMD_ERROR;

	uint max = std::min(b->max_length, _settings_game.construction.max_bridge_length);

	if (b->min_length > bridge_len) return CMD_ERROR;
	if (bridge_len <= max) return CommandCost();
	return CommandCost(STR_ERROR_BRIDGE_TOO_LONG);
}

bool MayTownBuildBridgeType(BridgeType bridge_type)
{
	if (bridge_type >= MAX_BRIDGES) return false;

	const BridgeSpec *b = GetBridgeSpec(bridge_type);
	return !HasBit(b->ctrl_flags, BSCF_NOT_AVAILABLE_TOWN);
}

/**
 * Calculate the base cost of clearing a tunnel/bridge per tile.
 * @param tile Start tile of the tunnel/bridge.
 * @param base_price The base cost for clearing the tile.
 * @return How much clearing this tunnel/bridge costs per tile.
 */
static Money TunnelBridgeClearCost(TileIndex tile, Price base_price)
{
	Money base_cost = _price[base_price];

	/* Add the cost of the transport that is on the tunnel/bridge. */
	switch (GetTunnelBridgeTransportType(tile)) {
		case TransportType::Road: {
			RoadType road_rt = GetRoadTypeRoad(tile);
			RoadType tram_rt = GetRoadTypeTram(tile);

			auto check_rtt = [&](RoadTramType rtt) -> bool {
				return IsTunnel(tile) || DiagDirToRoadBits(GetTunnelBridgeDirection(tile)).Any(GetCustomBridgeHeadRoadBits(tile, rtt));
			};

			if (road_rt != INVALID_ROADTYPE && check_rtt(RoadTramType::Road)) {
				base_cost += 2 * RoadClearCost(road_rt);
			}
			if (tram_rt != INVALID_ROADTYPE && check_rtt(RoadTramType::Tram)) {
				base_cost += 2 * RoadClearCost(tram_rt);
			}
		} break;

		case TransportType::Rail: base_cost += RailClearCost(GetRailType(tile)); break;
		/* Aqueducts have their own clear price. */
		case TransportType::Water: base_cost = _price[Price::ClearAqueduct]; break;
		default: break;
	}

	return base_cost;
}

/**
 * Return a filled in BridgeAboveInfo for a tile underneath an existing bridge.
 * @param tile Tile
 * @pre IsBridgeAbove(tile)
 * @return filled in BridgeAboveInfo.
 */
BridgeAboveInfo GetBridgeAboveInfo(TileIndex tile)
{
	TileIndex southern_bridge_end = GetSouthernBridgeEnd(tile);
	TileIndex northern_bridge_end = GetNorthernBridgeEnd(tile);
	return {
		.northern_end = northern_bridge_end,
		.southern_end = southern_bridge_end,
		.height = GetBridgeHeight(southern_bridge_end),
		.bridge_type = GetBridgeType(southern_bridge_end),
		.transport_type = GetTunnelBridgeTransportType(southern_bridge_end),
	};
}

/**
 * Build a Bridge
 * @param flags type of operation
 * @param tile_end end tile
 * @param tile_start start tile
 * @param transport_type transport type.
 * @param bridge_type bridge type (hi bh)
 * @param road_rail_type rail type or road types.
 * @param build_flags build bridge flags.
 * @return the cost of this operation or an error
 */
CommandCost CmdBuildBridge(DoCommandFlags flags, TileIndex tile_end, TileIndex tile_start, TransportType transport_type, BridgeType bridge_type, uint8_t road_rail_type, BuildBridgeFlags build_flags)
{
	CompanyID company = _current_company;

	RailType railtype = INVALID_RAILTYPE;
	RoadType roadtype = INVALID_ROADTYPE;

	for (TileIndex t : {tile_start, tile_end}) {
		if (!IsValidTile(t)) return CommandCost(STR_ERROR_BRIDGE_THROUGH_MAP_BORDER);
		/* User cannot modify height of tiles with one coordinate equal to zero, they are always at the sea level, and you can't build bridge in the sea.
		 * Furthermore, they are void tiles unless map is infinite water. If we don't return for them here, we will still fail as their slope is invalid. */
		if (TileX(t) == 0 || TileY(t) == 0) return CommandCost(transport_type == TransportType::Water ? STR_ERROR_BRIDGE_THROUGH_MAP_BORDER : STR_ERROR_TOO_CLOSE_TO_EDGE_OF_MAP);
	}

	/* type of bridge */
	switch (transport_type) {
		case TransportType::Road:
			roadtype = (RoadType)road_rail_type;
			if (!ValParamRoadType(roadtype)) return CMD_ERROR;
			break;

		case TransportType::Rail:
			railtype = (RailType)road_rail_type;
			if (!ValParamRailType(railtype)) return CMD_ERROR;
			break;

		case TransportType::Water:
			break;

		default:
			/* Airports don't have bridges. */
			return CMD_ERROR;
	}

	if (flags.Test(DoCommandFlag::Town) && !(MayTownModifyRoad(tile_start) && MayTownModifyRoad(tile_end))) return CMD_ERROR;

	if (company == OWNER_DEITY) {
		if (transport_type != TransportType::Road) return CMD_ERROR;
		const Town *town = CalcClosestTownFromTile(tile_start);

		company = OWNER_TOWN;

		/* If we are not within a town, we are not owned by the town */
		if (town == nullptr || DistanceSquare(tile_start, town->xy) > town->cache.squared_town_zone_radius[to_underlying(HouseZone::TownEdge)]) {
			company = OWNER_NONE;
		}
	}

	if (tile_start == tile_end) {
		return CommandCost(STR_ERROR_CAN_T_START_AND_END_ON);
	}

	Axis direction;
	if (TileX(tile_start) == TileX(tile_end)) {
		direction = Axis::Y;
	} else if (TileY(tile_start) == TileY(tile_end)) {
		direction = Axis::X;
	} else {
		return CommandCost(STR_ERROR_START_AND_END_MUST_BE_IN);
	}

	if (tile_end < tile_start) std::swap(tile_start, tile_end);

	uint bridge_len = GetTunnelBridgeLength(tile_start, tile_end);
	if (transport_type != TransportType::Water) {
		/* set and test bridge length, availability */
		CommandCost ret = CheckBridgeAvailability(bridge_type, bridge_len, flags);
		if (ret.Failed()) return ret;
		if (HasFlag(build_flags, BuildBridgeFlags::ScriptCommand) && HasBit(GetBridgeSpec(bridge_type)->ctrl_flags, BSCF_NOT_AVAILABLE_AI_GS)) return CMD_ERROR;
	} else {
		if (bridge_len > _settings_game.construction.max_bridge_length) return CommandCost(STR_ERROR_BRIDGE_TOO_LONG);
	}
	bridge_len += 2; // begin and end tiles/ramps

	auto [tileh_start, z_start] = GetTileSlopeZ(tile_start);
	auto [tileh_end, z_end] = GetTileSlopeZ(tile_end);

	CommandCost terraform_cost_north = CheckBridgeSlope(BRIDGE_PIECE_NORTH, direction, tileh_start, z_start);
	CommandCost terraform_cost_south = CheckBridgeSlope(BRIDGE_PIECE_SOUTH, direction, tileh_end,   z_end);

	/* Aqueducts can't be built of flat land. */
	if (transport_type == TransportType::Water && (tileh_start == SLOPE_FLAT || tileh_end == SLOPE_FLAT)) return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
	if (z_start != z_end) return CommandCost(STR_ERROR_BRIDGEHEADS_NOT_SAME_HEIGHT);

	const BridgeAboveInfo bridge_above{
		.northern_end = tile_start,
		.southern_end = tile_end,
		.height = z_start + 1,
		.bridge_type = bridge_type,
		.transport_type = transport_type
	};

	CommandCost cost(ExpensesType::Construction);
	Owner owner;
	bool is_new_owner;
	bool is_upgrade = false;
	std::vector<Train *> vehicles_affected;
	if (IsBridgeTile(tile_start) && IsBridgeTile(tile_end) &&
			GetOtherBridgeEnd(tile_start) == tile_end &&
			GetTunnelBridgeTransportType(tile_start) == transport_type) {
		/* Replace a current bridge. */

		/* If this is a railway bridge, make sure the railtypes match. */
		if (transport_type == TransportType::Rail && GetRailType(tile_start) != railtype) {
			return CommandCost(STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST);
		}

		/* If this is a road bridge, make sure the roadtype matches. */
		if (transport_type == TransportType::Road) {
			RoadType start_existing_rt = GetRoadType(tile_start, GetRoadTramType(roadtype));
			RoadType end_existing_rt = GetRoadType(tile_end, GetRoadTramType(roadtype));
			if ((start_existing_rt != roadtype && start_existing_rt != INVALID_ROADTYPE) || (end_existing_rt != roadtype && end_existing_rt != INVALID_ROADTYPE)) {
				return CommandCost(STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST);
			}
		}

		if (!flags.Test(DoCommandFlag::QueryCost)) {
			/* Do not replace the bridge with the same bridge type. */
			if ((bridge_type == GetBridgeType(tile_start)) && (transport_type != TransportType::Road || (GetRoadType(tile_start, GetRoadTramType(roadtype)) == roadtype && GetRoadType(tile_end, GetRoadTramType(roadtype)) == roadtype))) {
				return CommandCost(STR_ERROR_ALREADY_BUILT);
			}

			/* Do not replace town bridges with lower speed bridges, unless in scenario editor. */
			if (IsTileOwner(tile_start, OWNER_TOWN) && _game_mode != GameMode::Editor) {
				Town *t = ClosestTownFromTile(tile_start, UINT_MAX);
				if (t == nullptr) return CMD_ERROR;

				if (GetBridgeSpec(bridge_type)->speed < GetBridgeSpec(GetBridgeType(tile_start))->speed) {
					return CommandCostWithParam(STR_ERROR_LOCAL_AUTHORITY_REFUSES_TO_ALLOW_THIS, t->index);
				} else {
					ChangeTownRating(t, RATING_TUNNEL_BRIDGE_UP_STEP, RATING_MAXIMUM, flags);
				}
			}
		}

		/* Do not allow replacing another company's bridges. */
		if (!IsTileOwner(tile_start, company) && !IsTileOwner(tile_start, OWNER_TOWN) && !IsTileOwner(tile_start, OWNER_NONE)) {
			return CommandCost(STR_ERROR_AREA_IS_OWNED_BY_ANOTHER);
		}

		if (transport_type == TransportType::Rail && _settings_game.vehicle.train_braking_model == TBM_REALISTIC && GetBridgeSpec(bridge_type)->speed < GetBridgeSpec(GetBridgeType(tile_start))->speed) {
			CommandCost ret = CheckTrainInTunnelBridgePreventsTrackModification(tile_start, tile_end);
			if (ret.Failed()) return ret;
			for (TileIndex t : { tile_start, tile_end }) {
				TrackBits reserved = GetBridgeReservationTrackBits(t);
				Track track;
				while ((track = RemoveFirstTrack(&reserved)) != INVALID_TRACK) {
					Train *v = GetTrainForReservation(t, track);
					if (v != nullptr) {
						CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
						if (ret.Failed()) return ret;
						if (flags.Test(DoCommandFlag::Execute)) {
							FreeTrainTrackReservation(v);
							vehicles_affected.push_back(v);
						}
					}
				}
			}
		}

		/* The cost of clearing the current bridge. */
		cost.AddCost(bridge_len * TunnelBridgeClearCost(tile_start, Price::ClearBridge));
		owner = GetTileOwner(tile_start);

		/* If bridge belonged to bankrupt company, it has a new owner now */
		is_new_owner = (owner == OWNER_NONE);
		if (is_new_owner) owner = company;

		/* Check if the new bridge is compatible with tiles underneath. */
		TileIndexDiff delta = (direction == Axis::X ? TileDiffXY(1, 0) : TileDiffXY(0, 1));
		for (TileIndex tile = tile_start + delta; tile != tile_end; tile += delta) {
			if (IsTileType(tile, TileType::Station)) {
				const StationType station_type = GetStationType(tile);
				switch (station_type) {
					case StationType::Rail:
					case StationType::RailWaypoint: {
						CommandCost ret = IsRailStationBridgeAboveOk(tile, GetStationSpec(tile), station_type, GetStationGfx(tile), bridge_above);
						if (ret.Failed()) {
							if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
							ret = Command<Commands::LandscapeClear>::Do(flags, tile);
							if (ret.Failed()) return ret;
						}
						break;
					}

					case StationType::Bus:
					case StationType::Truck:
					case StationType::RoadWaypoint: {
						CommandCost ret = IsRoadStopBridgeAboveOK(tile, GetRoadStopSpec(tile), station_type, IsDriveThroughStopTile(tile),
								IsDriveThroughStopTile(tile) ? AxisToDiagDir(GetDriveThroughStopAxis(tile)) : GetBayRoadStopDir(tile), bridge_above);
						if (ret.Failed()) {
							if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
							ret = Command<Commands::LandscapeClear>::Do(flags, tile);
							if (ret.Failed()) return ret;
						}
						break;
					}

					case StationType::Buoy:
						/* Buoys are always allowed */
						break;

					case StationType::Dock: {
						CommandCost ret = IsDockBridgeAboveOK(tile, bridge_above);
						if (ret.Failed()) {
							if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
							ret = Command<Commands::LandscapeClear>::Do(flags, tile);
							if (ret.Failed()) return ret;
						}
						break;
					}

					default: {
						CommandCost ret = Command<Commands::LandscapeClear>::Do(flags, tile);
						if (ret.Failed()) return ret;
						break;
					}
				}
			}

			if (IsTileType(tile, TileType::Water) && IsLock(tile)) {
				CommandCost ret = IsLockBridgeAboveOK(tile, (LockPart)GetLockPart(tile), GetLockDirection(tile), bridge_above);
				if (ret.Failed()) {
					if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
					ret = Command<Commands::LandscapeClear>::Do(flags, tile);
					if (ret.Failed()) return ret;
				}
			}

			if (IsRailDepotTile(tile) || IsRoadDepotTile(tile) || IsShipDepotTile(tile)) {
				CommandCost ret = IsExistingDepotBridgeAboveOK(tile, bridge_above);
				if (ret.Failed()) {
					if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
					ret = Command<Commands::LandscapeClear>::Do(flags, tile);
					if (ret.Failed()) return ret;
				}
			}
		}

		is_upgrade = true;
	} else {
		/* Build a new bridge. */

		bool allow_on_slopes = (_settings_game.construction.build_on_slopes && transport_type != TransportType::Water);

		/* Try and clear the start landscape */
		CommandCost ret = Command<Commands::LandscapeClear>::Do(flags, tile_start);
		if (ret.Failed()) return ret;
		cost = ret;

		if (terraform_cost_north.Failed() || (terraform_cost_north.GetCost() != 0 && !allow_on_slopes)) return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
		cost.AddCost(terraform_cost_north.GetCost());

		/* Try and clear the end landscape */
		ret = Command<Commands::LandscapeClear>::Do(flags, tile_end);
		if (ret.Failed()) return ret;
		cost.AddCost(ret.GetCost());

		/* false - end tile slope check */
		if (terraform_cost_south.Failed() || (terraform_cost_south.GetCost() != 0 && !allow_on_slopes)) return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
		cost.AddCost(terraform_cost_south.GetCost());

		/* Check for bridges above the bridge ramps. */
		for (TileIndex tile : {tile_start, tile_end}) {
			if (!IsBridgeAbove(tile)) continue;

			if (direction == GetBridgeAxis(tile)) return CommandCost(STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST);

			if (z_start + 1 == GetBridgeHeight(GetNorthernBridgeEnd(tile))) return CommandCost(STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST);
		}

		TileIndexDiff delta = TileOffsByAxis(direction);
		for (TileIndex tile = tile_start + delta; tile != tile_end; tile += delta) {
			if (GetTileMaxZ(tile) > z_start) return CommandCost(STR_ERROR_BRIDGE_TOO_LOW_FOR_TERRAIN);

			if (z_start >= (GetTileZ(tile) + _settings_game.construction.max_bridge_height)) {
				/*
				 * Disallow too high bridges.
				 * Properly rendering a map where very high bridges (might) exist is expensive.
				 * See http://www.tt-forums.net/viewtopic.php?f=33&t=40844&start=980#p1131762
				 * for a detailed discussion. z_start here is one heightlevel below the bridge level.
				 */
				return CommandCost(STR_ERROR_BRIDGE_TOO_HIGH_FOR_TERRAIN);
			}

			if (IsBridgeAbove(tile)) {
				/* Disallow crossing bridges for the time being */
				return CommandCost(STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST);
			}

			switch (GetTileType(tile)) {
				case TileType::Water:
					if (IsLock(tile)) {
						CommandCost ret = IsLockBridgeAboveOK(tile, (LockPart)GetLockPart(tile), GetLockDirection(tile), bridge_above);
						if (ret.Failed()) {
							if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
							goto not_valid_below;
						}
					} else if (IsShipDepot(tile)) {
						CommandCost ret = IsExistingDepotBridgeAboveOK(tile, bridge_above);
						if (ret.Failed()) {
							if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
							goto not_valid_below;
						}
					} else if (!IsWater(tile) && !IsCoast(tile)) {
						goto not_valid_below;
					}
					break;

				case TileType::Railway:
					if (IsRailDepot(tile)) {
						CommandCost ret = IsExistingDepotBridgeAboveOK(tile, bridge_above);
						if (ret.Failed()) {
							if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
							goto not_valid_below;
						}
					} else if (!IsPlainRail(tile)) {
						goto not_valid_below;
					}
					break;

				case TileType::Road:
					if (IsRoadDepot(tile)) {
						CommandCost ret = IsExistingDepotBridgeAboveOK(tile, bridge_above);
						if (ret.Failed()) {
							if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
							goto not_valid_below;
						}
					}
					break;

				case TileType::TunnelBridge:
					if (IsTunnel(tile)) break;
					if (direction == DiagDirToAxis(GetTunnelBridgeDirection(tile))) goto not_valid_below;
					if (z_start < GetBridgeHeight(tile)) goto not_valid_below;
					break;

				case TileType::Object: {
					if (_settings_game.construction.allow_grf_objects_under_bridges && GetObjectType(tile) >= NEW_OBJECT_OFFSET) break;
					const ObjectSpec *spec = ObjectSpec::GetByTile(tile);
					if (!spec->flags.Test(ObjectFlag::AllowUnderBridge)) goto not_valid_below;

					int height_diff = GetTileMaxZ(tile) + spec->height - z_start;
					if (height_diff > 0) return CommandCostWithParam(STR_ERROR_BRIDGE_TOO_LOW_FOR_OBJECT, height_diff * TILE_HEIGHT_STEP);
					break;
				}

				case TileType::Station: {
					const StationType station_type = GetStationType(tile);
					switch (station_type) {
						case StationType::Airport:
							goto not_valid_below;

						case StationType::Rail:
						case StationType::RailWaypoint: {
							CommandCost ret = IsRailStationBridgeAboveOk(tile, GetStationSpec(tile), station_type, GetStationGfx(tile), bridge_above);
							if (ret.Failed()) {
								if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
								goto not_valid_below;
							}
							break;
						}

						case StationType::Bus:
						case StationType::Truck:
						case StationType::RoadWaypoint: {
							CommandCost ret = IsRoadStopBridgeAboveOK(tile, GetRoadStopSpec(tile), station_type, IsDriveThroughStopTile(tile),
									IsDriveThroughStopTile(tile) ? AxisToDiagDir(GetDriveThroughStopAxis(tile)) : GetBayRoadStopDir(tile), bridge_above);
							if (ret.Failed()) {
								if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
								goto not_valid_below;
							}
							break;
						}

						case StationType::Buoy:
							/* Buoys are always allowed */
							break;

						case StationType::Dock: {
							CommandCost ret = IsDockBridgeAboveOK(tile, bridge_above);
							if (ret.Failed()) {
								if (ret.GetErrorMessage() != INVALID_STRING_ID) return ret;
								goto not_valid_below;
							}
							break;
						}

						default:
							goto not_valid_below;
					}
					break;
				}

				case TileType::Clear:
					break;

				default:
	not_valid_below:;
					/* try and clear the middle landscape */
					ret = Command<Commands::LandscapeClear>::Do(flags, tile);
					if (ret.Failed()) return ret;
					cost.AddCost(ret.GetCost());
					break;
			}

			if (flags.Test(DoCommandFlag::Execute)) {
				/* We do this here because when replacing a bridge with another
				 * type calling SetBridgeMiddle isn't needed. After all, the
				 * tile already has the has_bridge_above bits set. */
				SetBridgeMiddle(tile, direction);
			}
		}

		owner = company;
		is_new_owner = true;
	}

	/* do the drill? */
	if (flags.Test(DoCommandFlag::Execute)) {
		DiagDirection dir = AxisToDiagDir(direction);

		Company *c = Company::GetIfValid(company);
		switch (transport_type) {
			case TransportType::Rail:
				if (is_upgrade) SubtractRailTunnelBridgeInfrastructure(tile_start, tile_end);
				/* Add to company infrastructure count if required. */
				MakeRailBridgeRamp(tile_start, owner, bridge_type, dir,                 railtype, is_upgrade);
				MakeRailBridgeRamp(tile_end,   owner, bridge_type, ReverseDiagDir(dir), railtype, is_upgrade);
				AddRailTunnelBridgeInfrastructure(tile_start, tile_end);
				break;

			case TransportType::Road: {
				if (is_upgrade) SubtractRoadTunnelBridgeInfrastructure(tile_start, tile_end);
				auto make_bridge_ramp = [company, owner, is_upgrade, is_new_owner, bridge_type, roadtype](TileIndex t, DiagDirection d) {
					RoadType road_rt = is_upgrade ? GetRoadTypeRoad(t) : INVALID_ROADTYPE;
					RoadType tram_rt = is_upgrade ? GetRoadTypeTram(t) : INVALID_ROADTYPE;
					bool hasroad = road_rt != INVALID_ROADTYPE;
					bool hastram = tram_rt != INVALID_ROADTYPE;
					if (RoadTypeIsRoad(roadtype)) road_rt = roadtype;
					if (RoadTypeIsTram(roadtype)) tram_rt = roadtype;
					if (is_new_owner) {
						/* Also give unowned present roadtypes to new owner */
						if (hasroad && GetRoadOwner(t, RoadTramType::Road) == OWNER_NONE) hasroad = false;
						if (hastram && GetRoadOwner(t, RoadTramType::Tram) == OWNER_NONE) hastram = false;
					}

					Owner owner_road = hasroad ? GetRoadOwner(t, RoadTramType::Road) : company;
					Owner owner_tram = hastram ? GetRoadOwner(t, RoadTramType::Tram) : company;

					if (is_upgrade) {
						RoadBits road_bits = GetCustomBridgeHeadRoadBits(t, RoadTramType::Road);
						RoadBits tram_bits = GetCustomBridgeHeadRoadBits(t, RoadTramType::Tram);
						MakeRoadBridgeRamp(t, owner, owner_road, owner_tram, bridge_type, d, road_rt, tram_rt);
						auto add_road_bits = [roadtype, d, t](RoadTramType rtt, RoadBits bits, RoadType build_rt) {
							if (GetRoadTramType(roadtype) == rtt) {
								bits |= DiagDirToRoadBits(d);
								if (HasAtMostOneBit(bits)) bits |= DiagDirToRoadBits(ReverseDiagDir(d));
							}
							if (build_rt != INVALID_ROADTYPE) SetCustomBridgeHeadRoadBits(t, rtt, bits);
						};
						add_road_bits(RoadTramType::Road, road_bits, road_rt);
						add_road_bits(RoadTramType::Tram, tram_bits, tram_rt);
					} else {
						MakeRoadBridgeRamp(t, owner, owner_road, owner_tram, bridge_type, d, road_rt, tram_rt);
					}
				};
				make_bridge_ramp(tile_start, dir);
				make_bridge_ramp(tile_end, ReverseDiagDir(dir));
				AddRoadTunnelBridgeInfrastructure(tile_start, tile_end);
				if (RoadLayoutChangeNotificationEnabled(true)) {
					if (IsRoadCustomBridgeHead(tile_start) || IsRoadCustomBridgeHead(tile_end)) {
						NotifyRoadLayoutChanged();
					} else {
						NotifyRoadLayoutChangedIfSimpleTunnelBridgeNonLeaf(tile_start, tile_end, dir, GetRoadTramType(roadtype));
					}
				}
				UpdateRoadCachedOneWayStatesAroundTile(tile_start);
				UpdateRoadCachedOneWayStatesAroundTile(tile_end);
				break;
			}

			case TransportType::Water:
				if (is_new_owner && c != nullptr) c->infrastructure.water += bridge_len * TUNNELBRIDGE_TRACKBIT_FACTOR;
				MakeAqueductBridgeRamp(tile_start, owner, dir);
				MakeAqueductBridgeRamp(tile_end,   owner, ReverseDiagDir(dir));
				CheckForDockingTile(tile_start);
				CheckForDockingTile(tile_end);
				InvalidateWaterRegion(tile_start);
				InvalidateWaterRegion(tile_end);
				break;

			default:
				NOT_REACHED();
		}

		/* Mark all tiles dirty */
		MarkBridgeDirty(tile_start, tile_end, AxisToDiagDir(direction), z_start);
		DirtyCompanyInfrastructureWindows(company);

		if (!is_upgrade) RecordBlueprintUndoTunnelBridge(tile_start, tile_end, true, transport_type);
	}

	if (flags.Test(DoCommandFlag::Execute) && transport_type == TransportType::Rail) {
		Track track = AxisToTrack(direction);
		AddSideToSignalBuffer(tile_start, DiagDirection::Invalid, company);
		YapfNotifyTrackLayoutChange(tile_start, track);
		for (uint i = 0; i < vehicles_affected.size(); ++i) {
			TryPathReserve(vehicles_affected[i], true);
		}
	}

	/* Human players that build bridges get a selection to choose from (DoCommandFlag::QueryCost)
	 * It's unnecessary to execute this command every time for every bridge.
	 * So it is done only for humans and cost is computed in bridge_gui.cpp.
	 * For (non-spectated) AI, Towns this has to be of course calculated. */
	Company *c = Company::GetIfValid(company);
	if (!flags.Test(DoCommandFlag::QueryCost) || (c != nullptr && c->is_ai && company != _local_company)) {
		switch (transport_type) {
			case TransportType::Road: {
				cost.AddCost(bridge_len * 2 * RoadBuildCost(roadtype));
				if (is_upgrade && DiagDirToRoadBits(GetTunnelBridgeDirection(tile_start)).Any(GetCustomBridgeHeadRoadBits(tile_start, OtherRoadTramType(GetRoadTramType(roadtype))))) {
					cost.AddCost(bridge_len * 2 * RoadBuildCost(GetRoadType(tile_start, OtherRoadTramType(GetRoadTramType(roadtype)))));
				}
				break;
			}

			case TransportType::Rail: cost.AddCost(bridge_len * RailBuildCost(railtype)); break;
			default: break;
		}

		if (c != nullptr) bridge_len = CalcBridgeLenCostFactor(bridge_len);

		if (transport_type != TransportType::Water) {
			cost.AddCost((int64_t)bridge_len * _price[Price::BuildBridge] * GetBridgeSpec(bridge_type)->price >> 8);
		} else {
			/* Aqueducts use a separate base cost. */
			cost.AddCost((int64_t)bridge_len * _price[Price::BuildAqueduct]);
		}

	}

	return cost;
}

static constexpr int CHUNNEL_MIN_RAMP_LENGTH = 4;
static constexpr int CHUNNEL_MAX_RAMP_LENGTH = 9;

/**
 * Check if the amount of tiles of the chunnel ramp is between allowed limits.
 * @param tile the actual tile.
 * @param ramp ramp_start tile.
 * @param delta the tile offset.
 * @return true if allowed.
 */
static inline bool IsRampBetweenLimits(TileIndex ramp_start, TileIndex tile, TileIndexDiff delta)
{
	constexpr int min_length = CHUNNEL_MIN_RAMP_LENGTH;
	constexpr int max_length = CHUNNEL_MAX_RAMP_LENGTH;
	if (Delta(ramp_start, tile) < abs(delta) * min_length || abs(delta) * max_length < Delta(ramp_start, tile)) {
		/* Add 1 in message to have consistency with cursor count in game. */
		return false;
	}

	return true;
}

static CommandCost GetRampBetweenLimitsError()
{
	CommandCost err(STR_ERROR_CHUNNEL_RAMP);
	err.SetEncodedMessage(GetEncodedString(STR_ERROR_CHUNNEL_RAMP, CHUNNEL_MIN_RAMP_LENGTH - 1, CHUNNEL_MAX_RAMP_LENGTH - 1));
	return err;
}

/* The crossing-tunnels cheat applies to native spans, not to physical buried
 * track or road. Neither layered vehicle can share a plane with a native span. */
static bool IsBuriedInfrastructureInWay(TileIndex tile, int level)
{
	return (!_buried_tracks.empty() && FindBuriedTile(level, tile) != _buried_tracks.end()) ||
			(!_buried_roads.empty() && FindBuriedRoadTile(level, tile) != _buried_roads.end()) ||
			((_unfinished_portals.contains(tile) || _unfinished_road_portals.contains(tile)) && GetTileZ(tile) == level);
}

static bool IsNativeTunnelBuildObstructed(TileIndex tile, int level)
{
	return IsBuriedInfrastructureInWay(tile, level) ||
			(!_cheats.crossing_tunnels.value && IsTunnelInWay(tile, level, ITIWF_IGNORE_BURIED_TRACK | ITIWF_IGNORE_BURIED_ROAD));
}

/**
 * See if chunnel building is possible.
 * All chunnel related issues are tucked away in one procedure
 * @pre   only on z level 0.
 * @param tile start tile of tunnel.
 * @param direction the direction we want to build.
 * @param is_chunnel pointer to set if chunnel is allowed or not.
 * @param sea_tiles pointer for the amount of tiles used to cross a sea.
 * @return an error message or if success the is_chunnel flag is set to true and the amount of tiles needed to cross the water is returned.
 */
static inline CommandCost CanBuildChunnel(TileIndex tile, DiagDirection direction, bool &is_chunnel, int &sea_tiles)
{
	const int start_z = 0;
	bool crossed_sea = false;
	TileIndex ramp_start = tile;

	if (GetTileZ(tile) > 0) return CommandCost(STR_ERROR_CHUNNEL_ONLY_OVER_SEA);

	const TileIndexDiff delta = TileOffsByDiagDir(direction);
	for (;;) {
		tile += delta;
		if (!IsValidTile(tile)) return CommandCost(STR_ERROR_CHUNNEL_THROUGH_MAP_BORDER);
		_build_tunnel_endtile = tile;
		Slope end_tileh;
		int end_z;
		std::tie(end_tileh, end_z) = GetTileSlopeZ(tile);

		if (start_z == end_z) {

			/* Handle chunnels only on sea level and only one time crossing. */
			if (!crossed_sea &&
					(IsCoastTile(tile) ||
					(IsValidTile(tile + delta) && HasTileWaterGround(tile + delta)) ||
					(IsValidTile(tile + delta * 2) && HasTileWaterGround(tile + delta * 2)))) {

				/* A shore was found, check if start ramp was too short or too long. */
				if (!IsRampBetweenLimits(ramp_start, tile, delta)) {
					return GetRampBetweenLimitsError();
				}

				/* Pass the water and find a proper shore tile that potentially
				 * could have a tunnel portal behind. */
				for (;;) {
					if (direction == DiagDirection::NE && (end_tileh & SLOPE_NE) == SLOPE_NE) break;
					if (direction == DiagDirection::SE && (end_tileh & SLOPE_SE) == SLOPE_SE) break;
					if (direction == DiagDirection::SW && (end_tileh & SLOPE_SW) == SLOPE_SW) break;
					if (direction == DiagDirection::NW && (end_tileh & SLOPE_NW) == SLOPE_NW) break;

					/* No drilling under oil rigs.*/
					if ((IsTileType(tile, TileType::Station) && (IsOilRig(tile) || IsBuiltInHeliportTile(tile))) ||
							(IsTileType(tile, TileType::Industry)               &&
							GetIndustryGfx(tile) >= GFX_OILRIG_1         &&
							GetIndustryGfx(tile) <= GFX_OILRIG_5)) return CommandCost(STR_ERROR_NO_DRILLING_ABOVE_CHUNNEL);

					if (IsTileType(tile, TileType::Water) && IsSea(tile)) crossed_sea = true;
					if (IsNativeTunnelBuildObstructed(tile, start_z)) return CommandCost(STR_ERROR_ANOTHER_TUNNEL_IN_THE_WAY);

					tile += delta;
					if (!IsValidTile(tile)) return CommandCost(STR_ERROR_CHUNNEL_THROUGH_MAP_BORDER);
					end_tileh = GetTileSlope(tile);
					_build_tunnel_endtile = tile;
					sea_tiles++;
				}
				if (!crossed_sea) return CommandCost(STR_ERROR_CHUNNEL_ONLY_OVER_SEA);
				ramp_start = tile;
			} else {
				/* Check if end ramp was too short or too long after crossing the sea. */
				if (crossed_sea && !IsRampBetweenLimits(ramp_start, tile, delta)) {
					return GetRampBetweenLimitsError();
				}

				break;
			}
		}
		if (IsNativeTunnelBuildObstructed(tile, start_z)) return CommandCost(STR_ERROR_ANOTHER_TUNNEL_IN_THE_WAY);
	}
	is_chunnel = crossed_sea;

	return CommandCost();
}

static CommandCost BuildStraightUndergroundRail(DoCommandFlags flags, TileIndex start, TileIndex end, uint8_t rail_type)
{
	const RailType rt = static_cast<RailType>(rail_type);
	if (!IsValidTile(start) || !IsValidTile(end) || !ValParamRailType(rt) || !Company::IsValidID(_current_company)) return CMD_ERROR;
	if (start == end || HasTunnelBends(start, end)) return CommandCost(STR_ERROR_UNDERGROUND_PORTALS);
	const uint distance = DistanceManhattan(start, end);
	if (distance < 2) return CommandCost(STR_ERROR_UNDERGROUND_PORTALS);
	if (distance - 1 > _settings_game.construction.max_tunnel_length) return CommandCost(STR_ERROR_TUNNEL_TOO_LONG);
	const auto direction = DiagdirBetweenTiles(start, end);
	const auto level = static_cast<int16_t>(GetTileZ(start));
	if (GetTileZ(end) != level || GetInclinedSlopeDirection(GetTileSlope(start)) != direction ||
			GetInclinedSlopeDirection(GetTileSlope(end)) != ReverseDiagDir(direction)) return CommandCost(STR_ERROR_UNDERGROUND_PORTALS);
	if (!Object::CanAllocateItem(2)) return CMD_ERROR;
	if (!flags.Any({DoCommandFlag::Auto, DoCommandFlag::Bankrupt}) && GB(Company::Get(_current_company)->clear_limit, 16, 16) < 2) {
		return CommandCost(STR_ERROR_CLEARING_LIMIT_REACHED);
	}

	for (auto tile = TileAddByDiagDir(start, direction); tile != end; tile = TileAddByDiagDir(tile, direction)) {
		if (GetTileZ(tile) <= level || GetUndergroundGround(level, tile) != std::pair{SLOPE_FLAT, int(level)}) return CommandCost(STR_ERROR_UNDERGROUND_COVER);
		if (FindBuriedRoadTile(level, tile) != _buried_roads.end()) return CommandCost(STR_ERROR_UNDERGROUND_NO_CROSSING);
		if (IsTunnelInWay(tile, level)) return CommandCost(STR_ERROR_ANOTHER_TUNNEL_IN_THE_WAY);
	}
	CommandCost cost(ExpensesType::Construction, TunnelExcavationCost(distance - 1) + (distance - 1) * RailBuildCost(rt));
	const auto test_flags = DoCommandFlags{flags}.Reset(DoCommandFlag::Execute);
	for (const auto tile : {start, end}) {
		auto portal = CmdUndergroundPortal(test_flags, tile, rail_type, INT16_MIN);
		if (portal.Failed()) return portal;
		cost.AddCost(portal.GetCost());
	}
	if (flags.Test(DoCommandFlag::Execute)) {
		for (const auto tile : {start, end}) {
			auto portal = CmdUndergroundPortal(flags, tile, rail_type, INT16_MIN);
			assert(portal.Succeeded());
		}
		const auto bits = static_cast<uint8_t>(TrackToTrackBits(DiagDirToDiagTrack(direction)));
		const auto label = FlattenNewGRFLabel(GetRailTypeInfo(rt)->label);
		for (auto tile = TileAddByDiagDir(start, direction); tile != end; tile = TileAddByDiagDir(tile, direction)) {
			_buried_tracks.emplace(std::pair{int(level), tile}, BuriedTrack{tile, level, label, bits, _current_company.base()});
			MarkTileDirtyByTile(tile);
		}
		NotifyBuriedTrackLayoutChange();
	}
	return cost;
}

static CommandCost BuildNativeTunnel(DoCommandFlags flags, TileIndex start_tile, TransportType transport_type, uint8_t road_rail_type);

/**
 * Calculate the excavation cost of a run of buried tunnel tiles.
 * Uses the same increasing-cost scheme as the vanilla tunnel builder. The
 * accumulator deliberately contains only excavation cost; portal and rail
 * costs are added by the callers.
 * @param tiles number of buried tiles
 * @return excavation cost
 */
Money TunnelExcavationCost(uint tiles)
{
	Money cost = 0;
	int tiles_coef = 3;
	int tiles_bump = 25;
	for (int i = 1; i <= static_cast<int>(tiles); i++) {
		if (i == tiles_bump) {
			tiles_coef++;
			tiles_bump *= 2;
		}
		cost += _price[Price::BuildTunnel];
		cost += cost >> tiles_coef;
	}
	return cost;
}

/**
 * Build Tunnel.
 * @param flags type of operation
 * @param start_tile start tile of tunnel
 * @param transport_type transport type
 * @param road_rail_type railtype or roadtype
 * @return the cost of this operation or an error
 */
CommandCost CmdBuildTunnel(DoCommandFlags flags, TileIndex start_tile, TransportType transport_type, uint8_t road_rail_type)
{
	/* Preserve start-tile construction for scripts and blueprints. The rail
	 * toolbar uses explicit portal or native tunnel commands. */
	if (transport_type == TransportType::Rail) {
		_build_tunnel_endtile = INVALID_TILE;
		if (!IsValidTile(start_tile)) return CMD_ERROR;
		const auto [slope, level] = GetTileSlopeZ(start_tile);
		const auto direction = GetInclinedSlopeDirection(slope);
		if (direction == DiagDirection::Invalid) return CommandCost(STR_ERROR_SITE_UNSUITABLE_FOR_TUNNEL);
		for (auto end = TileAddByDiagDir(start_tile, direction); IsValidTile(end); end = TileAddByDiagDir(end, direction)) {
			if (GetTileZ(end) < level) break;
			if (GetTileZ(end) == level) {
				_build_tunnel_endtile = end;
				return BuildStraightUndergroundRail(flags, start_tile, end, road_rail_type);
			}
		}
		return CommandCost(STR_ERROR_UNDERGROUND_PORTALS);
	}

	return BuildNativeTunnel(flags, start_tile, transport_type, road_rail_type);
}

/** Native rail construction uses a distinct command; whether the player's GUI uses it is a client-side setting. */
CommandCost CmdBuildLegacyRailTunnel(DoCommandFlags flags, TileIndex tile, uint8_t rail_type)
{
	_build_tunnel_endtile = INVALID_TILE;
	if (!Company::IsValidID(_current_company)) return CMD_ERROR;
	return BuildNativeTunnel(flags, tile, TransportType::Rail, rail_type);
}

/** Native tunnel construction, shared with the road tunnel tool. */
static CommandCost BuildNativeTunnel(DoCommandFlags flags, TileIndex start_tile, TransportType transport_type, uint8_t road_rail_type)
{
	CompanyID company = _current_company;
	const bool rail = transport_type == TransportType::Rail;
	RailType railtype = INVALID_RAILTYPE;
	RoadType roadtype = INVALID_ROADTYPE;
	_build_tunnel_endtile = INVALID_TILE;
	if (!IsValidTile(start_tile)) return CMD_ERROR;
	if (!Tunnel::CanAllocateItem()) return CommandCost(STR_ERROR_TUNNEL_TOO_MANY);
	if (rail && IsTileType(start_tile, TileType::TunnelBridge)) return CommandCost(STR_ERROR_SITE_UNSUITABLE_FOR_TUNNEL);
	switch (transport_type) {
		case TransportType::Rail:
			railtype = static_cast<RailType>(road_rail_type);
			if (!ValParamRailType(railtype)) return CMD_ERROR;
			break;

		case TransportType::Road:
			roadtype = (RoadType)road_rail_type;
			if (!ValParamRoadType(roadtype)) return CMD_ERROR;
			if (RoadNoTunnels(roadtype)) return CommandCost(STR_ERROR_TUNNEL_DISALLOWED_ROAD);
			break;

		default: return CMD_ERROR;
	}

	if (company == OWNER_DEITY) {
		if (transport_type != TransportType::Road) return CMD_ERROR;
		const Town *town = CalcClosestTownFromTile(start_tile);

		company = OWNER_TOWN;

		/* If we are not within a town, we are not owned by the town */
		if (town == nullptr || DistanceSquare(start_tile, town->xy) > town->cache.squared_town_zone_radius[to_underlying(HouseZone::TownEdge)]) {
			company = OWNER_NONE;
		}
	}

	auto [start_tileh, start_z] = GetTileSlopeZ(start_tile);
	DiagDirection direction = GetInclinedSlopeDirection(start_tileh);
	if (direction == DiagDirection::Invalid || IsBuriedInfrastructureInWay(start_tile, start_z)) return CommandCost(STR_ERROR_SITE_UNSUITABLE_FOR_TUNNEL);

	if (HasTileWaterGround(start_tile)) return CommandCost(STR_ERROR_CAN_T_BUILD_ON_WATER);

	CommandCost ret = Command<Commands::LandscapeClear>::Do(flags, start_tile);
	if (ret.Failed()) return ret;

	/* XXX - do NOT change 'ret' in the loop, as it is used as the price
	 * for the clearing of the entrance of the tunnel. Assigning it to
	 * cost before the loop will yield different costs depending on start-
	 * position, because of increased-cost-by-length: 'cost += cost >> 3' */

	TileIndexDiff delta = TileOffsByDiagDir(direction);

	TileIndex end_tile = start_tile;

	/* Number of tiles from start of tunnel */
	int tiles = 0;
	/* flags for chunnels. */
	bool is_chunnel = false;
	bool crossed_sea = false;
	/* Number of tiles counted for crossing sea */
	int sea_tiles = 0;

	if (start_z == 0 && _settings_game.construction.chunnel) {
		CommandCost chunnel_test = CanBuildChunnel(start_tile, direction, is_chunnel, sea_tiles);
		if (chunnel_test.Failed()) return chunnel_test;
	}

	Slope end_tileh;
	int end_z;
	for (;;) {
		end_tile += delta;
		if (!IsValidTile(end_tile)) return CommandCost(STR_ERROR_TUNNEL_THROUGH_MAP_BORDER);
		std::tie(end_tileh, end_z) = GetTileSlopeZ(end_tile);

		if (start_z == end_z) {
			if (is_chunnel && !crossed_sea){
				end_tile += sea_tiles * delta;
				tiles += sea_tiles;
				crossed_sea = true;
			} else {
				break;
			}
		}
		if (IsNativeTunnelBuildObstructed(end_tile, start_z)) {
			_build_tunnel_endtile = end_tile;
			return CommandCost(STR_ERROR_ANOTHER_TUNNEL_IN_THE_WAY);
		}
		tiles++;
	}
	/* The cost of the digging. */
	CommandCost cost(ExpensesType::Construction, TunnelExcavationCost(tiles));

	/* Add the cost of the entrance */
	cost.AddCost(_price[Price::BuildTunnel]);
	cost.AddCost(ret.GetCost());

	/* if the command fails from here on we want the end tile to be highlighted */
	_build_tunnel_endtile = end_tile;

	if (tiles > _settings_game.construction.max_tunnel_length) return CommandCost(STR_ERROR_TUNNEL_TOO_LONG);

	if (HasTileWaterGround(end_tile)) return CommandCost(STR_ERROR_CAN_T_BUILD_ON_WATER);
	if (IsBuriedInfrastructureInWay(end_tile, start_z) || (rail && IsTileType(end_tile, TileType::TunnelBridge))) {
		return CommandCost(STR_ERROR_SITE_UNSUITABLE_FOR_TUNNEL);
	}

	/* Clear the tile in any case */
	ret = Command<Commands::LandscapeClear>::Do(flags, end_tile);
	if (ret.Failed()) return CommandCost(STR_ERROR_UNABLE_TO_EXCAVATE_LAND);
	cost.AddCost(ret.GetCost());

	/* slope of end tile must be complementary to the slope of the start tile */
	if (end_tileh != ComplementSlope(start_tileh)) {
		/* Mark the tile as already cleared for the terraform command.
		 * Do this for all tiles (like trees), not only objects. */
		ClearedObjectArea *coa = FindClearedObject(end_tile);
		if (coa == nullptr) {
			coa = &_cleared_object_areas.emplace_back(end_tile, TileArea(end_tile, 1, 1));
		}

		/* Hide the tile from the terraforming command */
		TileIndex old_first_tile = coa->first_tile;
		coa->first_tile = INVALID_TILE;

		/* Commands::TerraformLand may append further items to _cleared_object_areas,
		 * however it will never erase or re-order existing items.
		 * _cleared_object_areas is a value-type self-resizing vector, therefore appending items
		 * may result in a backing-store re-allocation, which would invalidate the coa pointer.
		 * The index of the coa pointer into the _cleared_object_areas vector remains valid,
		 * and can be used safely after the Commands::TerraformLand operation.
		 * Deliberately clear the coa pointer to avoid leaving dangling pointers which could
		 * inadvertently be dereferenced.
		 */
		ClearedObjectArea *begin = _cleared_object_areas.data();
		assert(coa >= begin && coa < begin + _cleared_object_areas.size());
		size_t coa_index = coa - begin;
		assert(coa_index < UINT_MAX); // more than 2**32 cleared areas would be a bug in itself
		coa = nullptr;

		ret = Command<Commands::TerraformLand>::Do(flags, end_tile, end_tileh & start_tileh, false);
		_cleared_object_areas[(uint)coa_index].first_tile = old_first_tile;
		if (ret.Failed()) return CommandCost(STR_ERROR_UNABLE_TO_EXCAVATE_LAND);
		cost.AddCost(ret.GetCost());
	}
	cost.AddCost(_price[Price::BuildTunnel]);

	cost.AddCost((tiles + 2) * (rail ? RailBuildCost(railtype) : RoadBuildCost(roadtype) * 2));

	if (is_chunnel) cost.MultiplyCost(2);

	if (flags.Test(DoCommandFlag::Execute)) {
		Company *c = Company::GetIfValid(company);
		uint num_pieces = (tiles + 2) * TUNNELBRIDGE_TRACKBIT_FACTOR;

		/* The most northern tile first. */
		TileIndex tn = start_tile;
		TileIndex ts = end_tile;
		if(start_tile > end_tile) std::swap(tn, ts);

		const int height = TileHeight(tn);
		Tunnel *t = Tunnel::Create(tn, ts, height, is_chunnel);

		if (rail) {
			t->keep_native = true;
			if (c != nullptr) c->infrastructure.rail[railtype] += num_pieces;
			MakeRailTunnel(start_tile, company, t->index, direction, railtype);
			MakeRailTunnel(end_tile, company, t->index, ReverseDiagDir(direction), railtype);
			AddSideToSignalBuffer(start_tile, DiagDirection::Invalid, company);
			AddSideToSignalBuffer(end_tile, DiagDirection::Invalid, company);
			YapfNotifyTrackLayoutChange(start_tile, DiagDirToDiagTrack(direction));
			YapfNotifyTrackLayoutChange(end_tile, DiagDirToDiagTrack(direction));
		} else {
			if (c != nullptr) c->infrastructure.road[roadtype] += num_pieces * 2; // A full diagonal road has two road bits.
			if (RoadLayoutChangeNotificationEnabled(true)) NotifyRoadLayoutChangedIfSimpleTunnelBridgeNonLeaf(start_tile, end_tile, direction, GetRoadTramType(roadtype));
			RoadType road_rt = RoadTypeIsRoad(roadtype) ? roadtype : INVALID_ROADTYPE;
			RoadType tram_rt = RoadTypeIsTram(roadtype) ? roadtype : INVALID_ROADTYPE;
			MakeRoadTunnel(start_tile, company, t->index, direction,                 road_rt, tram_rt);
			MakeRoadTunnel(end_tile,   company, t->index, ReverseDiagDir(direction), road_rt, tram_rt);
			UpdateRoadCachedOneWayStatesAroundTile(start_tile);
			UpdateRoadCachedOneWayStatesAroundTile(end_tile);
		}
		DirtyCompanyInfrastructureWindows(company);
		ViewportMapStoreTunnel(tn, ts, height, true);
		if (_settings_client.gui.show_tunnels_on_map) MarkAllViewportMapLandscapesDirty();

		RecordBlueprintUndoTunnelBridge(start_tile, end_tile, false, transport_type);
	}

	return cost;
}


/** Install a surface mouth on a slope already validated by the caller. */
static void PlaceSurfaceRailPortal(TileIndex tile, CompanyID owner, uint32_t rail_label)
{
	BuildObject(OBJECT_OWNED_LAND, tile, owner);
	_unfinished_portals.emplace(tile, rail_label);
}

/** Check the deck and supports above the surface opening of an underground railway. */
static bool HasUndergroundPortalBridgeClearance(TileIndex tile, DiagDirection uphill)
{
	if (!IsBridgeAbove(tile)) return true;
	const auto bridge = GetBridgeAboveInfo(tile);
	if (bridge.height <= GetTileMaxZ(tile)) return false;

	/* As for an uncovered rail platform, supports across the two track ends
	 * obstruct the railway. Supports at the corners leave the opening clear. */
	const auto track_ends = DiagDirToAxis(uphill) == Axis::X ? BPPF_EDGE_NE | BPPF_EDGE_SW : BPPF_EDGE_NW | BPPF_EDGE_SE;
	return (GetBridgeTilePillarFlags(tile, bridge) & track_ends) == 0;
}

/** An isolated entrance occupies its slope, but offers no train path until rails reach another entrance. */
CommandCost CmdUndergroundPortal(DoCommandFlags flags, TileIndex tile, uint8_t type, int16_t level)
{
	const RailType rt = static_cast<RailType>(type);
	if (!Company::IsValidID(_current_company) || !ValParamRailType(rt) || !IsValidTile(tile) || !Object::CanAllocateItem()) return CMD_ERROR;
	if (level != INT16_MIN && (level < -16 || level > _settings_game.construction.map_height_limit)) return CMD_ERROR;
	if (level != INT16_MIN && int(GetTileZ(tile)) > level) {
		const auto [slope, z] = GetUndergroundGround(level, tile);
		auto rail = FindBuriedTile(z, tile);
		auto uphill = GetInclinedSlopeDirection(slope);
		if (rail != _buried_tracks.end() && rail->second.uphill != DiagDirection::Invalid) uphill = rail->second.uphill;
		if (uphill == DiagDirection::Invalid) return CommandCost(STR_ERROR_UNDERGROUND_PORTALS);
		const Track piece = DiagDirToDiagTrack(uphill);
		const uint32_t label = FlattenNewGRFLabel(GetRailTypeInfo(rt)->label);
		CommandCost cost(ExpensesType::Construction);
		if (rail == _buried_tracks.end() || rail->second.bits == 0) {
			const bool new_buried_tile = rail == _buried_tracks.end();
			auto ret = CmdBuriedTrack(flags, tile, tile, type, piece, level, false);
			if (ret.Failed()) return ret;
			cost.AddCost(ret.GetCost());
			/* A brand-new buried tile already paid the vanilla excavation cost in
			 * CmdBuriedTrack(); charging BuildTunnel again would double-charge
			 * the portal tile. An existing tile still needs the portal opening. */
			if (!new_buried_tile) cost.AddCost(_price[Price::BuildTunnel]);
			if (!flags.Test(DoCommandFlag::Execute)) return cost;
			rail = FindBuriedTile(z, tile);
		} else {
			if (rail->second.owner != _current_company.base() || rail->second.label != label || rail->second.bits != TrackToTrackBits(piece) ||
					rail->second.uphill != uphill || rail->second.signals != 0 || rail->second.HasFacility()) return CMD_ERROR;
			if (rail->second.portal_mouth) return CommandCost(STR_ERROR_ALREADY_BUILT);
			cost.AddCost(_price[Price::BuildTunnel]);
		}
		if (flags.Test(DoCommandFlag::Execute)) {
			rail->second.portal_mouth = true;
			RecordBlueprintUndoPortal(tile, level);
			MarkTileDirtyByTile(tile);
			if (_underground_rail_view) MarkWholeNonMapViewportsDirty();
		}
		return cost;
	}
	if (FindBuriedRoadTile(GetTileZ(tile), tile) != _buried_roads.end()) return CommandCost(STR_ERROR_UNDERGROUND_NO_CROSSING);
	const auto uphill = GetInclinedSlopeDirection(GetTileSlope(tile));
	if (uphill == DiagDirection::Invalid || HasTileWaterGround(tile) || !HasUndergroundPortalBridgeClearance(tile, uphill) ||
			_unfinished_portals.contains(tile) || IsTileType(tile, TileType::TunnelBridge) || IsTunnelInWay(tile, GetTileZ(tile))) return CommandCost(STR_ERROR_UNDERGROUND_PORTALS);
	auto clear = Command<Commands::LandscapeClear>::Do(flags, tile);
	if (clear.Failed()) return clear;
	if (flags.Test(DoCommandFlag::Execute)) {
		PlaceSurfaceRailPortal(tile, _current_company, FlattenNewGRFLabel(GetRailTypeInfo(rt)->label));
		RecordBlueprintUndoPortal(tile, INT16_MIN);
		NotifyBuriedTrackLayoutChange();
		MarkTileDirtyByTile(tile);
		if (_underground_rail_view) MarkWholeNonMapViewportsDirty();
	}
	clear.AddCost(_price[Price::BuildTunnel] + RailBuildCost(rt));
	return clear;
}

struct LegacyTunnelTrainMigration {
	Train *train = nullptr;
	std::vector<Train *> buried_parts;
	std::vector<UndergroundRouteStep> route;
	size_t first = 0;
};

/** Transfer one unambiguously owned block. An approaching tail can still
 * follow its original surface reservation into the replacement mouth. */
static LegacyTunnelTrainMigration PlanLegacyTunnelTrainMigration(const Tunnel &span, const std::vector<TileIndex> &path)
{
	if (!span.laid_route.empty() || !span.route_levels.empty()) return {};
	const auto start = path.front(), end = path.back();
	if (!HasTunnelReservation(start) || !HasTunnelReservation(end)) return {};

	Train *train = nullptr;
	for (const auto portal : {start, end}) {
		for (const auto *part : VehiclesOnTile<VehicleType::Train>(portal)) {
			if (IsTrainInUndergroundLayer(part)) continue;
			const auto id = part->Primary()->index;
			if (train != nullptr && train->index != id) return {};
			train = Train::Get(id);
		}
	}
	if (train == nullptr || train->vehstatus.Test(VehState::Crashed) || train->IsVirtualOrCarried() ||
			train->reverse_distance != 0 || train->flags.Test(VehicleRailFlag::Reversing) ||
			_underground_reservations.Claims().contains(train->index)) return {};
	auto *head = train->GetMovingFront();
	const TileIndex entry = head->tile;
	if (entry != start && entry != end) return {};
	const TileIndex exit = entry == start ? end : start;
	const auto dir = GetTunnelBridgeDirection(entry);
	const auto td = DiagDirToDiagTrackdir(dir);
	const Track track = TrackdirToTrack(td);
	if (GetTrainForReservation(start, track) != train || GetTrainForReservation(end, track) != train) return {};
	const auto approach = TileAddByDiagDir(entry, ReverseDiagDir(dir));
	const auto beyond_exit = TileAddByDiagDir(exit, dir);
	if (!IsValidTile(approach) || !IsValidTile(beyond_exit) || GetReservedTrackbits(beyond_exit) != TRACK_BIT_NONE) return {};
	const auto tracks = TrackToTrackBits(track);
	const auto protected_approach = GetReservedTrackbits(approach);
	if (protected_approach != TRACK_BIT_NONE &&
			(protected_approach != tracks || GetTrainForReservation(approach, track) != train)) return {};
	if (train->lookahead != nullptr && train->lookahead->reservation_end_tile != start && train->lookahead->reservation_end_tile != end) return {};

	LegacyTunnelTrainMigration plan;
	const auto level = static_cast<int16_t>(span.height);
	for (const auto tile : path) plan.route.push_back({tile, td, level, level});
	if (entry == end) std::ranges::reverse(plan.route);
	size_t previous = plan.route.size();
	bool surface_tail = false;
	TileIndex end_of_proven_approach = entry;
	for (Train *part = head; part != nullptr; part = part->GetMovingNext()) {
		if (DirToDiagDir(part->GetMovingDirection()) != dir) return {};
		const auto physical = TileVirtXY(part->x_pos, part->y_pos);
		if (part->tile != entry) {
			/* A same-consist tail must have a continuous, straight native
			 * reservation into this mouth. Leave those track bits intact. */
			if (plan.buried_parts.empty() || part->tile != physical || part->track != tracks ||
					part->vehstatus.Test(VehState::Hidden)) return {};
			const auto distance = DistanceManhattan(physical, end_of_proven_approach);
			const auto offset = TileIndexDiffCByDiagDir(ReverseDiagDir(dir));
			if (int(TileX(physical)) - int(TileX(end_of_proven_approach)) != offset.x * int(distance) ||
					int(TileY(physical)) - int(TileY(end_of_proven_approach)) != offset.y * int(distance)) return {};
			while (end_of_proven_approach != physical) {
				end_of_proven_approach = TileAddByDiagDir(end_of_proven_approach, ReverseDiagDir(dir));
				if (!IsPlainRailTile(end_of_proven_approach) || !HasReservedTracks(end_of_proven_approach, tracks) ||
						GetTrainForReservation(end_of_proven_approach, track) != train) return {};
			}
			surface_tail = true;
			continue;
		}
		const bool on_entry_rail = physical == entry && part->track == tracks && !part->vehstatus.Test(VehState::Hidden);
		if (surface_tail || part->z_pos != level * TILE_HEIGHT ||
				(!on_entry_rail && (part->track != TRACK_BIT_WORMHOLE || !IsTrainInsideRailTunnel(part)))) return {};
		const auto piece = std::ranges::find(plan.route, physical, &UndergroundRouteStep::tile);
		if (piece == plan.route.end()) return {};
		const size_t index = piece - plan.route.begin();
		if ((index == 0 && plan.buried_parts.empty()) || index >= plan.route.size() - 1 || index > previous) return {};
		previous = index;
		plan.buried_parts.push_back(part);
	}
	const Train *tail = train->GetMovingBack();
	const auto delta = TileIndexDiffCByDiagDir(dir);
	const auto x = tail->x_pos & TILE_UNIT_MASK, y = tail->y_pos & TILE_UNIT_MASK;
	const int depth = delta.x > 0 ? x : delta.x < 0 ? TILE_SIZE - 1 - x :
			delta.y > 0 ? y : TILE_SIZE - 1 - y;
	const bool rear_clear = depth >= static_cast<int>((tail->gcache.cached_veh_length + 1) / 2);
	plan.first = surface_tail || previous == 0 ? 0 : previous - !rear_clear;
	plan.train = train;
	return plan;
}

/** The saved bindings move with the signal. Keeping the program ID preserves
 * sharing with signals outside the tunnel and with other migrated signals. */
using LegacyTunnelProgramBindings = std::map<TraceRestrictRefId, TraceRestrictProgramID>;
using LegacyTunnelSpeedBindings = std::vector<std::pair<SignalSpeedKey, SignalSpeedKey>>;

static BuriedLegacySignal GetLegacySignalContext(const TraceRestrictProgram &program, TileIndex tile)
{
	if (IsTunnelBridgeSignalSimulationBidirectional(tile) && IsTunnelBridgeEffectivelyPBS(tile)) {
		return BuriedLegacySignal::Bidirectional;
	}
	const auto actions = program.actions_used_flags;
	if (IsTunnelBridgeSignalSimulationEntranceOnly(tile)) {
		if (actions & (TRPAUF_PBS_RES_END_WAIT | TRPAUF_PBS_RES_END_SLOT)) return BuriedLegacySignal::EntranceEnd;
		for (const auto &item : TraceRestrictInstructionIterateWrapper(program.items)) {
			if (item.Instruction().GetType() == TRIT_COND_PBS_ENTRY_SIGNAL && (actions & TRPAUF_SLOT_ACQUIRE)) {
				return BuriedLegacySignal::EntranceEnd;
			}
		}
	}
	if (IsTunnelBridgeSignalSimulationExitOnly(tile) && IsTunnelBridgeEffectivelyPBS(tile)) return BuriedLegacySignal::PbsOutlet;
	return BuriedLegacySignal::None;
}

static bool CanTransferLegacyTunnelProgram(const TraceRestrictProgram &program, TileIndex tile)
{
	const bool exit = IsTunnelBridgeSignalSimulationExit(tile);
	const auto legacy = GetLegacySignalContext(program, tile);
	const bool entrance = legacy == BuriedLegacySignal::EntranceEnd || legacy == BuriedLegacySignal::Bidirectional;
	/* Native simulated heads do not use reserve-through to select a PBS
	 * waiting position. Keep that instruction for other signals sharing the
	 * program. The physical head still controls its own block. */
	const auto supported = TRPAUF_PF | TRPAUF_SLOT_CONDITIONALS | TRPAUF_ORDER_CONDITIONALS |
			TRPAUF_COUNTER_CONDITIONALS | TRPAUF_DRIVE_DIR_CONDITIONALS | TRPAUF_SLOT_ACQUIRE |
			TRPAUF_SLOT_RELEASE_FRONT | TRPAUF_SLOT_RELEASE_BACK | TRPAUF_CHANGE_COUNTER | TRPAUF_SPEED_RESTRICTION |
			TRPAUF_RESERVE_THROUGH | TRPAUF_RESERVE_THROUGH_ALWAYS |
			((exit || entrance) ? TRPAUF_WAIT_AT_PBS : TRPAUF_NONE) |
			(entrance ?
					TRPAUF_PBS_RES_END_WAIT | TRPAUF_PBS_RES_END_SLOT | TRPAUF_PBS_RES_END_SIMULATE : TRPAUF_NONE);
	if (program.actions_used_flags & ~supported) return false;
	for (const auto &item : TraceRestrictInstructionIterateWrapper(program.items)) {
		/* Programs moving onto the buried head need equivalent execution context. */
		const auto instruction = item.Instruction();
		const auto type = instruction.GetType();
		if (entrance && !exit && type == TRIT_WAIT_AT_PBS && instruction.GetValue() < TRWAPVF_PBS_RES_END_WAIT) return false;
		if (type == TRIT_COND_PBS_ENTRY_SIGNAL) {
			/* The native PBS outlet supplies itself to YAPF and supplies no
			 * predecessor during reservation and passage. The entrance still
			 * needs the incoming PBS head for its reservation-end actions. */
			if (legacy == BuriedLegacySignal::PbsOutlet) continue;
			const auto live_entrance = TRPAUF_PBS_RES_END_WAIT | TRPAUF_PBS_RES_END_SLOT | TRPAUF_PBS_RES_END_SIMULATE | TRPAUF_SLOT_ACQUIRE | TRPAUF_WAIT_AT_PBS;
			const auto conditions = TRPAUF_SLOT_CONDITIONALS | TRPAUF_ORDER_CONDITIONALS |
					TRPAUF_COUNTER_CONDITIONALS | TRPAUF_DRIVE_DIR_CONDITIONALS;
			const auto supported_entrance = conditions | TRPAUF_PF | (entrance ? live_entrance : TRPAUF_NONE);
			/* Other front/back actions on a bidirectional mouth already use
			 * the native passage context on both faces. */
			const auto passage = legacy == BuriedLegacySignal::Bidirectional ?
					TRPAUF_SLOT_RELEASE_FRONT | TRPAUF_SLOT_RELEASE_BACK | TRPAUF_CHANGE_COUNTER | TRPAUF_SPEED_RESTRICTION : TRPAUF_NONE;
			if ((program.actions_used_flags & ~(supported_entrance | passage)) || instruction.GetAuxField() != TRPESAF_VEH_POS ||
					item.ItemIter() + 1 >= program.items.end()) return false;
			const auto ref = DecodeTraceRestrictPreviousSignal(TileIndex{item.Secondary()}, instruction.GetValue());
			if (!IsValidTile(ref.tile) || ref.level != INT16_MIN) return false;
			if (IsRailTunnelTile(ref.tile) && GetTunnelIndex(ref.tile) == GetTunnelIndex(tile) &&
					IsTunnelBridgeSignalSimulationExit(ref.tile) && IsTunnelBridgeEffectivelyPBS(ref.tile) &&
					(ref.direction == INVALID_TRACKDIR || ref.direction == GetTunnelBridgeExitTrackdir(ref.tile))) continue;
			if (!IsPlainRailTile(ref.tile) || !HasSignals(ref.tile)) return false;
			if (ref.direction != INVALID_TRACKDIR && (!IsValidTrackdir(ref.direction) ||
					!HasPbsSignalOnTrackdir(ref.tile, ref.direction))) return false;
		}
		/* These conditions currently look up a surface area in the interpreter. */
		if (type >= TRIT_COND_AUTO_YIELD_FASTER && type <= TRIT_COND_AUTO_YIELD_LEAVE) return false;
		if ((type == TRIT_COUNTER || type == TRIT_COND_COUNTER_VALUE) && instruction.GetValue() != INVALID_TRACE_RESTRICT_COUNTER_ID.base() &&
				TraceRestrictCounter::GetIfValid(instruction.GetValue()) == nullptr) return false;
	}
	return true;
}

static void PlanLegacyTunnelSignalHeads(TileIndex entry, TileIndex exit, const std::vector<TileIndex> &path,
		int16_t level, uint32_t label, Owner owner, const LegacyTunnelProgramBindings &bindings,
		bool bidirectional, std::vector<BuriedTrack> &rails, LegacyTunnelSpeedBindings &speeds)
{
	const auto trackdir = GetTunnelBridgeEntranceTrackdir(entry);
	const auto track = TrackdirToTrack(trackdir);
	const auto bits = static_cast<uint8_t>(TrackToTrackBits(track));
	const auto add_head = [&](BuriedTrack &rail, TileIndex source, Trackdir td) {
		SetBit(rail.signals, td);
		if (!bidirectional) rail.one_way = bits;
		if (IsTunnelBridgeSemaphore(source)) rail.semaphore = bits;
		rail.signal_styles[track] = GetTunnelBridgeSignalStyle(source);
	};
	const auto map_speed = [&](TileIndex source, uint16_t index, TileIndex target) {
		for (auto it = _signal_speeds.lower_bound({source, index, static_cast<Trackdir>(0)});
				it != _signal_speeds.end() && it->first.signal_tile == source && it->first.signal_track == index; ++it) {
			speeds.emplace_back(it->first, SignalSpeedKey{target, GetBuriedSignalSpeedKey(level, track), it->first.last_passing_train_dir});
		}
	};
	const auto middle_heads = [&](TileIndex source) {
		const size_t spacing = GetTunnelBridgeSignalSimulationSpacing(source);
		const auto td = GetTunnelBridgeEntranceTrackdir(source);
		uint16_t simulated_num = 0;
		for (size_t distance = spacing; distance + 1 < path.size(); distance += spacing) {
			const auto index = source == path.front() ? distance : path.size() - 1 - distance;
			add_head(rails[index - 1], source, td);
			map_speed(source, 0x100 + simulated_num++, path[index]);
		}
	};
	middle_heads(entry);
	if (bidirectional) middle_heads(exit);
	for (const TileIndex mouth : {entry, exit}) {
		BuriedTrack rail{mouth, level, label, bits, owner.base()};
		add_head(rail, mouth, trackdir);
		if (bidirectional) add_head(rail, mouth, ReverseTrackdir(trackdir));
		if (auto binding = bindings.find(MakeTraceRestrictRefId(mouth, track)); binding != bindings.end()) {
			rail.signal_programs[track] = binding->second.base() + 1;
			rail.legacy_signal = GetLegacySignalContext(*TraceRestrictProgram::Get(binding->second), mouth);
		}
		map_speed(mouth, track, mouth);
		rails.push_back(rail);
	}
}

std::set<TunnelID> _legacy_tunnel_migration_retries;

/** Recheck both a released tunnel and any tunnel reached directly from released approach rail. */
void QueueLegacyTunnelMigrationOnRailRelease(TileIndex tile)
{
	if (Tunnel::GetNumItems() == 0) return;
	if (IsRailTunnelTile(tile) && !Tunnel::GetByTile(tile)->keep_native) _legacy_tunnel_migration_retries.insert(GetTunnelIndex(tile));
	for (DiagDirection direction : EnumRange(DiagDirection::End)) {
		const TileIndex mouth = TileAddByDiagDir(tile, direction);
		if (IsValidTile(mouth) && IsRailTunnelTile(mouth) && GetTunnelBridgeDirection(mouth) == direction && !Tunnel::GetByTile(mouth)->keep_native) {
			_legacy_tunnel_migration_retries.insert(GetTunnelIndex(mouth));
		}
	}
}

/** Keep an already protected route on the mouth's surface approach intact. */
static bool HasReservedLegacyTunnelApproach(TileIndex mouth)
{
	const auto outward = ReverseDiagDir(GetTunnelBridgeDirection(mouth));
	const auto approach = TileAddByDiagDir(mouth, outward);
	return IsValidTile(approach) && HasReservedTracks(approach, TrackdirBitsToTrackBits(DiagdirReachesTrackdirs(outward)));
}

/** Upgrade a complete footprint only after validating its geometry, control
 * data and any live occupancy. Converted mouths leave the native Tunnel pool. */
void MigrateLegacyRailTunnels(bool during_load)
{
	/* The saved simulation tick and tunnel ID determine the retry schedule.
	 * Each peer derives it independently, including peers joining mid-game. */
	constexpr uint retry_interval = 128;
	constexpr uint retry_stripes = 8;
	const bool periodic = _scaled_tick_counter % retry_interval == 0;
	if (!during_load && !periodic && _legacy_tunnel_migration_retries.empty()) return;
	const auto stripe = (_scaled_tick_counter / retry_interval) % retry_stripes;
	/* Run after vehicle ticks in ID order. Notifications generated by this
	 * pass belong to the next tick, outside the current migration transaction. */
	const auto released = std::exchange(_legacy_tunnel_migration_retries, {});
	auto candidates = released;
	std::set<TileIndex> candidate_mouths;
	if (during_load || periodic) {
		for (const auto *span : Tunnel::Iterate()) {
			if (span->keep_native) continue;
			const auto start = span->tile_n, end = span->tile_s;
			if (!IsValidTile(start) || !IsRailTunnelTile(start)) continue;
			if (!during_load) {
				if (span->index.base() % retry_stripes != stripe || !IsValidTile(end) || !IsRailTunnelTile(end)) continue;
			}
			candidates.insert(span->index);
		}
	}
	if (candidates.empty()) return;
	for (const auto id : candidates) {
		if (const auto *span = Tunnel::GetIfValid(id); span != nullptr) {
			candidate_mouths.insert(span->tile_n);
			candidate_mouths.insert(span->tile_s);
		}
	}

	struct PreviousSignalReference {
		TraceRestrictProgramID program;
		size_t instruction;
	};
	std::multimap<TileIndex, PreviousSignalReference> referenced_signals;
	for (const auto *program : TraceRestrictProgram::Iterate()) {
		for (const auto &item : TraceRestrictInstructionIterateWrapper(program->items)) {
			if (item.Instruction().GetType() == TRIT_COND_PBS_ENTRY_SIGNAL && item.ItemIter() + 1 < program->items.end()) {
				const TileIndex target{item.Secondary()};
				if (candidate_mouths.contains(target)) {
					referenced_signals.emplace(target, PreviousSignalReference{program->index, size_t(item.ItemIter() - program->items.begin())});
				}
			}
		}
	}

	uint converted = 0;
	uint retained = 0;
	uint delayed = 0;
	for (const auto id : candidates) {
		auto *span = Tunnel::GetIfValid(id);
		if (span == nullptr || span->keep_native) continue;
		const TileIndex start = span->tile_n, end = span->tile_s;
		const auto skip = [&](std::string_view reason, bool retry = false) {
			++retained;
			delayed += retry;
			if (!during_load) return;
			Debug(misc, 0, "Rail tunnel {} ({},{}) to ({},{}) retained: {}", id.base(),
					TileX(start), TileY(start), TileX(end), TileY(end), reason);
		};
		if (!IsValidTile(start) || !IsValidTile(end) || start == end || !IsRailTunnelTile(start) || !IsRailTunnelTile(end) || GetTunnelIndex(start) != id || GetTunnelIndex(end) != id) {
			skip("portal pair does not match");
			continue;
		}
		const auto owner = GetTileOwner(start);
		const auto rail_type = GetRailType(start);
		const auto direction = GetTunnelBridgeDirection(start);
		const bool simulated = IsTunnelBridgeWithSignalSimulation(start) || IsTunnelBridgeWithSignalSimulation(end);
		LegacyTunnelProgramBindings bindings;
		std::vector<std::pair<PreviousSignalReference, Trackdir>> previous_signal_bindings;
		bool unsupported_control = false;
		for (const auto tile : {start, end}) {
			if (during_load && IsTunnelBridgeWithSignalSimulation(tile)) {
				const bool entrance = IsTunnelBridgeSignalSimulationEntrance(tile);
				const bool exit = IsTunnelBridgeSignalSimulationExit(tile);
				Debug(misc, 1, "Rail tunnel {} portal {} simulation direction={} entrance={} exit={} entrance_green={} exit_green={} pbs={} spacing={} style={}",
						id.base(), tile.base(), to_underlying(GetTunnelBridgeDirection(tile)), entrance, exit,
						entrance && GetTunnelBridgeEntranceSignalState(tile) == SignalState::Green,
						exit && GetTunnelBridgeExitSignalState(tile) == SignalState::Green,
						IsTunnelBridgePBS(tile), GetTunnelBridgeSignalSimulationSpacing(tile), GetTunnelBridgeSignalStyle(tile));
			}
			for (auto it = _tracerestrictprogram_mapping.lower_bound(MakeTraceRestrictRefId(tile, static_cast<Track>(0)));
					it != _tracerestrictprogram_mapping.end() && GetTraceRestrictRefIdTileIndex(it->first) == tile; ++it) {
				const auto *program = TraceRestrictProgram::GetIfValid(it->second.program_id);
				if (during_load) {
					Debug(misc, 0, "Rail tunnel {} portal {} found restriction program {}", id.base(), tile.base(), it->second.program_id.base());
					if (program != nullptr) Debug(misc, 1, "Rail tunnel {} portal {} restriction {} track={} bindings={} actions={}",
							id.base(), tile.base(), program->index.base(), GetTraceRestrictRefIdTrack(it->first),
							program->GetReferenceCount(), program->actions_used_flags);
				}
				if (!simulated || program == nullptr || GetTraceRestrictRefIdTrack(it->first) != DiagDirToDiagTrack(direction) ||
						!CanTransferLegacyTunnelProgram(*program, tile)) {
					unsupported_control = true;
				} else {
					bindings.emplace(it->first, it->second.program_id);
				}
			}
			const auto [first, last] = referenced_signals.equal_range(tile);
			for (auto it = first; it != last; ++it) {
				const auto &ref = it->second;
				const auto *program = TraceRestrictProgram::Get(ref.program);
				const auto &word = program->items[ref.instruction];
				const TraceRestrictInstructionItem instruction{word.base()};
				const auto target = DecodeTraceRestrictPreviousSignal(tile, instruction.GetValue());
				const auto exit_trackdir = GetTunnelBridgeExitTrackdir(tile);
				if (target.level != INT16_MIN || (target.direction != INVALID_TRACKDIR && target.direction != exit_trackdir)) continue;

				/* Only the outgoing simulated PBS head was visible to native YAPF.
				 * Live reservation callbacks have different visibility of the simulated
				 * interior, so keep programs with reservation or movement effects native. */
				const auto supported = TRPAUF_PF | TRPAUF_SLOT_CONDITIONALS | TRPAUF_ORDER_CONDITIONALS |
						TRPAUF_COUNTER_CONDITIONALS | TRPAUF_DRIVE_DIR_CONDITIONALS | TRPAUF_IS_BACKUP;
				const bool bound_only_to_this_tunnel = !program->GetReferences().empty() &&
						std::ranges::all_of(program->GetReferences(), [&](const auto &binding) {
							const auto head = GetTraceRestrictRefIdTileIndex(binding.ref);
							return binding.level == INT16_MIN && (head == start || head == end) && CanTransferLegacyTunnelProgram(*program, head);
						});
				if (instruction.GetAuxField() != TRPESAF_VEH_POS || !IsTunnelBridgeSignalSimulationExit(tile) ||
						!IsTunnelBridgeEffectivelyPBS(tile) || ((program->actions_used_flags & ~supported) && !bound_only_to_this_tunnel)) {
					if (during_load) Debug(misc, 0, "Rail tunnel {} portal {} keeps reference from program {}", id.base(), tile.base(), ref.program.base());
					unsupported_control = true;
					continue;
				}
				previous_signal_bindings.emplace_back(ref, exit_trackdir);
			}
		}
		if (unsupported_control) {
			skip("restriction uses an unsupported action or previous-signal binding");
			continue;
		}
		const bool busy = HasTunnelReservation(start) || HasTunnelReservation(end) || TunnelBridgeIsFree(start, end).Failed();
		if (!during_load && (busy ? released.contains(id) : HasReservedLegacyTunnelApproach(start) || HasReservedLegacyTunnelApproach(end))) {
			skip("release retry still has occupancy or a connected reservation", true);
			continue;
		}
		const bool bidirectional = simulated && IsTunnelBridgeSignalSimulationBidirectional(start) && IsTunnelBridgeSignalSimulationBidirectional(end);
		TileIndex signal_entry = INVALID_TILE;
		TileIndex signal_exit = INVALID_TILE;
		if (simulated) {
			if (bidirectional || (IsTunnelBridgeSignalSimulationEntranceOnly(start) && IsTunnelBridgeSignalSimulationExitOnly(end))) {
				signal_entry = start;
				signal_exit = end;
			} else if (IsTunnelBridgeSignalSimulationEntranceOnly(end) && IsTunnelBridgeSignalSimulationExitOnly(start)) {
				signal_entry = end;
				signal_exit = start;
			}
			if (signal_entry == INVALID_TILE) {
				skip("native bidirectional or asymmetric signal profile");
				continue;
			}
			if (!_settings_game.pf.reserve_paths && (!IsTunnelBridgeEffectivelyPBS(signal_exit) ||
					(bidirectional && !IsTunnelBridgeEffectivelyPBS(signal_entry)))) {
				skip("native exit uses block signalling");
				continue;
			}
			if (HasBit(_signal_style_masks.combined_normal_shunt, GetTunnelBridgeSignalStyle(signal_entry)) ||
					HasBit(_signal_style_masks.combined_normal_shunt, GetTunnelBridgeSignalStyle(signal_exit)) ||
					!span->laid_route.empty() || HasTunnelBends(start, end)) {
				skip("combined normal/shunt signal or saved alignment requires equivalent control");
				continue;
			}
			if (bidirectional && (GetTunnelBridgeSignalStyle(start) != GetTunnelBridgeSignalStyle(end) ||
					IsTunnelBridgeSemaphore(start) != IsTunnelBridgeSemaphore(end))) {
				skip("bidirectional heads need distinct variants or styles on the same track");
				continue;
			}
			if (busy || GetTunnelBridgeEntranceSignalState(signal_entry) != SignalState::Green ||
					(bidirectional && GetTunnelBridgeEntranceSignalState(signal_exit) != SignalState::Green)) {
				skip("signalled tunnel has active occupancy, reservation or entrance block", true);
				continue;
			}
		}
		const bool adjacent = DistanceManhattan(start, end) == 1;
		if (span->is_chunnel || (adjacent && (busy || !simulated))) {
			skip("underwater or adjacent mouths without a transferable signal block");
			continue;
		}
		const auto level = static_cast<int16_t>(span->height);
		const auto exit_direction = GetTunnelBridgeDirection(end);
		if (!Company::IsValidID(owner) || GetTileOwner(end) != owner || rail_type == INVALID_RAILTYPE ||
				GetRailType(end) != rail_type ||
				GetInclinedSlopeDirection(GetTileSlope(start)) != direction ||
				GetInclinedSlopeDirection(GetTileSlope(end)) != exit_direction ||
				GetTileZ(start) != level || GetTileZ(end) != level) {
			skip("owner, rail type, direction or portal elevation cannot be represented");
			continue;
		}
		if (Town::GetNumItems() == 0 || !Object::CanAllocateItem(2)) {
			skip("surface mouth objects could not be allocated");
			continue;
		}

		const auto label = FlattenNewGRFLabel(GetRailTypeInfo(rail_type)->label);
		const bool already_laid = !span->laid_route.empty();
		std::vector<TileIndex> path{start};
		if (already_laid) {
			path.insert(path.end(), span->laid_route.begin(), span->laid_route.end());
			path.push_back(end);
			if (!span->route_levels.empty() &&
					(span->route_levels.size() != path.size() - 1 || span->route_levels.front() != level || span->route_levels.back() != level)) {
				skip("saved underground boundary elevations do not match the portals");
				continue;
			}
		} else {
			UndergroundAlignment(start, end).Walk([&](TileIndex tile) {
				if (tile != start) path.push_back(tile);
				return true;
			});
		}
		const auto footprint_is_clear = [&](TileIndex tile, int height, IsTunnelInWayFlags flags) {
			return !((_unfinished_portals.contains(tile) || _unfinished_road_portals.contains(tile)) && GetTileZ(tile) == height) &&
					!IsTunnelInWay(tile, height, flags, span);
		};
		bool safe = path.size() >= (adjacent ? 2u : 3u) && path.back() == end &&
				path[1] == TileAddByDiagDir(start, direction) && path[path.size() - 2] == TileAddByDiagDir(end, exit_direction) &&
				footprint_is_clear(start, level, ITIWF_NONE) && footprint_is_clear(end, level, ITIWF_NONE);
		std::vector<BuriedTrack> new_rail;
		std::set<TileIndex> visited{start, end};
		for (size_t i = 1; safe && i + 1 < path.size(); ++i) {
			const auto tile = path[i];
			if (!IsValidTile(tile) || !visited.insert(tile).second ||
					DistanceManhattan(path[i - 1], tile) != 1 || DistanceManhattan(tile, path[i + 1]) != 1) {
				safe = false;
				break;
			}
			const auto enter = DiagdirBetweenTiles(path[i - 1], tile);
			const auto leave = DiagdirBetweenTiles(tile, path[i + 1]);
			const auto bits = static_cast<TrackBits>(DiagdirReachesTracks(enter) & DiagdirReachesTracks(ReverseDiagDir(leave)));
			const int in = span->route_levels.empty() ? int(level) : span->route_levels[i - 1];
			const int out = span->route_levels.empty() ? int(level) : span->route_levels[i];
			const int low = std::min(in, out);
			const auto flags = already_laid ? ITIWF_IGNORE_BURIED_TRACK : ITIWF_NONE;
			safe = HasExactlyOneBit(bits) && GetTileZ(tile) > std::max(in, out) &&
					footprint_is_clear(tile, in, flags) && footprint_is_clear(tile, out, flags);
			if (!safe) break;
			if (already_laid) {
				const auto existing = _buried_tracks.find({low, tile});
				const auto uphill = in == out ? DiagDirection::Invalid : in < out ? leave : ReverseDiagDir(enter);
				safe = existing != _buried_tracks.end() && existing->second.owner == owner.base() &&
						existing->second.label == label && existing->second.bits == bits &&
						existing->second.uphill == uphill && abs(in - out) <= 1;
			} else {
				safe = GetUndergroundGround(level, tile) == std::pair{SLOPE_FLAT, int(level)};
				if (safe) new_rail.push_back({tile, level, label, static_cast<uint8_t>(bits), owner.base()});
			}
		}
		if (!safe) {
			skip("saved route, underground cover, or overlapping track could not be represented");
			continue;
		}
		LegacyTunnelSpeedBindings speeds;
		if (simulated) PlanLegacyTunnelSignalHeads(signal_entry, signal_exit, path, level, label, owner, bindings, bidirectional, new_rail, speeds);

		LegacyTunnelTrainMigration transfer;
		if (busy) {
			transfer = PlanLegacyTunnelTrainMigration(*span, path);
			if (transfer.train == nullptr) {
				skip("train occupancy or native PBS reservation", true);
				continue;
			}
		}

		/* Stage only this tunnel's new rail. A simulated signal head may
		 * share a mouth coordinate with an existing underground facility. */
		size_t inserted = 0;
		for (const auto &rail : new_rail) {
			if (!_buried_tracks.emplace(std::pair{int(rail.level), rail.tile}, rail).second) break;
			++inserted;
		}
		const bool footprint_complete = inserted == new_rail.size();
		if (!footprint_complete || (transfer.train != nullptr &&
				!_underground_reservations.Restore(transfer.train->index, transfer.route, transfer.first))) {
			for (size_t i = 0; i < inserted; ++i) {
				_buried_tracks.erase({int(new_rail[i].level), new_rail[i].tile});
			}
			skip(footprint_complete ? "native PBS transfer failed" : "existing underground track at migration footprint", true);
			continue;
		}
		for (const auto &[old_key, new_key] : speeds) {
			const auto old = _signal_speeds.find(old_key);
			const auto value = old->second;
			_signal_speeds.erase(old);
			_signal_speeds[new_key] = value;
		}
		/* Rebind only after successful track and reservation staging. Updating the
		 * operand in place preserves every binding to the shared program. */
		for (const auto &[ref, trackdir] : previous_signal_bindings) {
			auto &word = TraceRestrictProgram::Get(ref.program)->items[ref.instruction];
			TraceRestrictInstructionItemRef{word.edit_base()}.SetValue(EncodeTraceRestrictPreviousSignal(trackdir, level));
		}
		/* Add the replacement before removing the original so a shared or
		 * uniquely bound program stays alive throughout the move. */
		for (const auto &[ref, program] : bindings) {
			auto *p = TraceRestrictProgram::Get(program);
			p->IncrementRefCount({ref, level});
			p->DecrementRefCount(ref);
			_tracerestrictprogram_mapping.erase(ref);
			Debug(misc, 0, "Rail tunnel {} moved restriction program {} to physical rail at tile {} level {}",
					id.base(), program.base(), GetTraceRestrictRefIdTileIndex(ref).base(), level);
		}
		if (!during_load) SubtractRailTunnelBridgeInfrastructure(start, end);
		delete span;
		for (const auto tile : {start, end}) {
			DoClearSquare(tile);
			PlaceSurfaceRailPortal(tile, owner, label);
		}
		if (simulated) {
			uint heads = 0;
			for (const auto &rail : new_rail) heads += std::popcount(rail.signals);
			Debug(misc, 1, "Rail tunnel {} migrated {} physical signal heads, {} restriction bindings and {} speed records ({})",
					id.base(), heads, bindings.size(), speeds.size(), during_load ? "load" : "run");
		}
		if (transfer.train != nullptr) {
			for (Train *part : transfer.buried_parts) {
				part->track = TrackToTrackBits(TrackdirToTrack(transfer.route.front().direction));
				part->flags.Set(VehicleRailFlag::OnBuriedTrack);
				if (!part->vehstatus.Test(VehState::Hidden)) {
					part->vehstatus.Set(VehState::Hidden);
					part->UpdateIsDrawn();
				}
			}
			/* This preview refers to the old tunnel endpoints. The new
			 * reservation supplies the braking horizon immediately. */
			transfer.train->lookahead.reset();
			Debug(misc, 0, "Rail tunnel {} transferred train {} and {} protected rail pieces in place",
					id.base(), transfer.train->index.base(), transfer.route.size() - transfer.first);
		}
		if (!during_load) {
			ViewportMapInvalidateTunnelCacheByTile(start, DiagDirToAxis(direction));
			DirtyCompanyInfrastructureWindows(owner);
			AddSideToSignalBuffer(start, ReverseDiagDir(direction), owner);
			AddSideToSignalBuffer(end, ReverseDiagDir(exit_direction), owner);
			Debug(misc, 0, "Rail tunnel {} ({},{}) to ({},{}) {}",
					id.base(), TileX(start), TileY(start), TileX(end), TileY(end),
					transfer.train == nullptr ? "converted after clearing" : "converted with an in-place train transfer");
		}
		++converted;
	}
	if (converted != 0) {
		NotifyBuriedTrackLayoutChange();
		if (!during_load) {
			UpdateSignalsInBuffer();
			MarkAllViewportMapLandscapesDirty();
		}
	}
	if (during_load) {
		Debug(misc, 0, "Legacy railway tunnels: {} converted, {} retained for compatibility ({} delayed, {} need compatible geometry or signals)",
				converted, retained, delayed, retained - delayed);
	}
}

/** Build a straight physical rail link for callers that supply two endpoints. */
CommandCost CmdUndergroundRail(DoCommandFlags flags, TileIndex start, TileIndex end, uint8_t rail_type)
{
	RailType rt = static_cast<RailType>(rail_type);
	if (!IsValidTile(start) || !IsValidTile(end) || !ValParamRailType(rt) || !Company::IsValidID(_current_company)) return CMD_ERROR;
	int dx = static_cast<int>(TileX(end)) - static_cast<int>(TileX(start));
	int dy = static_cast<int>(TileY(end)) - static_cast<int>(TileY(start));
	if (std::max(abs(dx), abs(dy)) < 3) return CMD_ERROR;
	uint length = DistanceManhattan(start, end);
	if (length - 1 > _settings_game.construction.max_tunnel_length) return CommandCost(STR_ERROR_TUNNEL_TOO_LONG);
	const int height = GetTileZ(start);
	const UndergroundAlignment alignment(start, end);
	const DiagDirection natural_dir = alignment.axis == Axis::X ? (dx > 0 ? DiagDirection::SW : DiagDirection::NE) : (dy > 0 ? DiagDirection::SE : DiagDirection::NW);
	const DiagDirection dir = GetInclinedSlopeDirection(GetTileSlope(start));
	if (dir == DiagDirection::Invalid || GetInclinedSlopeDirection(GetTileSlope(end)) != ReverseDiagDir(dir) || GetTileZ(end) != height) return CommandCost(STR_ERROR_UNDERGROUND_PORTALS);
	if (!Tunnel::CanAllocateItem()) return CommandCost(STR_ERROR_TUNNEL_TOO_MANY);
	std::vector<TileIndex> route;
	std::vector<int16_t> levels;
	int at_level = height;
	TileIndex next = TileAddByDiagDir(start, dir);
	const TileIndex last = TileAddByDiagDir(end, ReverseDiagDir(dir));
	if (_unfinished_portals.contains(start) && _unfinished_portals.contains(end)) {
		if (_unfinished_portals.at(start) != FlattenNewGRFLabel(GetRailTypeInfo(rt)->label)) return CMD_ERROR;
		std::vector<UndergroundRouteStep> steps;
		const auto network = FindUndergroundConnections(start, end, &steps);
		if (network.has_junction || steps.empty()) return CommandCost(STR_UNDERGROUND_ROUTE_INCOMPLETE);
		std::set<TileIndex> seen;
		for (const auto &step : steps) {
			if (!seen.insert(step.tile).second) return CommandCost(STR_UNDERGROUND_ROUTE_INCOMPLETE);
			if (GetTileZ(step.tile) <= std::max(step.entry_level, step.exit_level) ||
					IsTunnelInWay(step.tile, step.entry_level, ITIWF_IGNORE_BURIED_TRACK) ||
					IsTunnelInWay(step.tile, step.exit_level, ITIWF_IGNORE_BURIED_TRACK)) return CommandCost(STR_ERROR_UNDERGROUND_COVER);
			route.push_back(step.tile);
			levels.push_back(step.entry_level);
		}
		levels.push_back(steps.back().exit_level);
	} else if (FindBuriedTile(height, next) != _buried_tracks.end() || FindBuriedTile(height, last) != _buried_tracks.end()) {
		DiagDirection travel = dir;
		std::set<TileIndex> visited{start};
		while (next != end) {
			auto it = FindBuriedTile(at_level, next);
			if (it == _buried_tracks.end() || !visited.insert(next).second || it->second.owner != _current_company.base() ||
					it->second.label != FlattenNewGRFLabel(GetRailTypeInfo(rt)->label)) return CommandCost(STR_UNDERGROUND_ROUTE_INCOMPLETE);
			const auto &segment = it->second;
			const int low = segment.level;
			int exit_level = low;
			if (segment.uphill != DiagDirection::Invalid) {
				if (travel != segment.uphill && travel != ReverseDiagDir(segment.uphill)) return CommandCost(STR_UNDERGROUND_ROUTE_INCOMPLETE);
				exit_level += travel == segment.uphill;
				if (at_level == exit_level) return CommandCost(STR_UNDERGROUND_ROUTE_INCOMPLETE);
			} else if (at_level != low) return CommandCost(STR_UNDERGROUND_ROUTE_INCOMPLETE);
			levels.push_back(at_level);
			if (GetTileZ(next) <= std::max(at_level, exit_level) || IsTunnelInWay(next, at_level, ITIWF_IGNORE_BURIED_TRACK) || IsTunnelInWay(next, exit_level, ITIWF_IGNORE_BURIED_TRACK)) return CommandCost(STR_ERROR_UNDERGROUND_COVER);
			TrackBits possible = static_cast<TrackBits>(it->second.bits & DiagdirReachesTracks(travel));
			if (!HasExactlyOneBit(possible)) return CommandCost(STR_UNDERGROUND_ROUTE_INCOMPLETE);
			at_level = exit_level;
			route.push_back(next);
			if (route.size() > _settings_game.construction.max_tunnel_length) return CommandCost(STR_ERROR_TUNNEL_TOO_LONG);
			travel = TrackdirToExitdir(TrackEnterdirToTrackdir(TrackBitsToTrack(possible), travel));
			/* A trailing turnout also belongs to another path. A two-ended
			 * tunnel cannot reserve just one of its branches. */
			if (!HasExactlyOneBit(segment.bits & DiagdirReachesTracks(ReverseDiagDir(travel)))) return CommandCost(STR_UNDERGROUND_ROUTE_INCOMPLETE);
			next = TileAddByDiagDir(next, travel);
		}
		levels.push_back(at_level);
		if (at_level != height || route.back() != last || travel != dir) return CommandCost(STR_UNDERGROUND_ROUTE_INCOMPLETE);
	} else if (_unfinished_portals.contains(start) || _unfinished_portals.contains(end) || dir != natural_dir || alignment.FirstExposedTile(height) != INVALID_TILE) return CommandCost(STR_ERROR_UNDERGROUND_COVER);
	if (std::ranges::all_of(levels, [height](int z) { return z == height; })) levels.clear();
	if (start > end) { std::reverse(route.begin(), route.end()); std::reverse(levels.begin(), levels.end()); }

	if (IsTunnelInWay(start, height) || IsTunnelInWay(end, height) || (route.empty() && !alignment.Walk([&](TileIndex tile) { return !IsTunnelInWay(tile, height) && !_buried_tracks.contains({height, tile}); }))) {
		return CommandCost(STR_ERROR_ANOTHER_TUNNEL_IN_THE_WAY);
	}
	CommandCost cost(ExpensesType::Construction);
	if (route.empty()) {
		/* Direct dig through untouched hillside: this command creates the whole
		 * tunnel, so it must pay the same excavation, portal and rail costs as
		 * CmdBuildTunnel(). */
		cost.AddCost(TunnelExcavationCost(length - 1));
		cost.AddCost(2 * _price[Price::BuildTunnel]);
		cost.AddCost((length + 1) * RailBuildCost(rt));
	}
	/* A laid route already paid excavation in CmdBuriedTrack() and portal costs
	 * in CmdUndergroundPortal(); finalizing the tunnel adds no base cost. */
	for (TileIndex tile : {start, end}) {
		if (_unfinished_portals.contains(tile)) {
			if (!IsTileOwner(tile, _current_company) || !IsTileType(tile, TileType::Object)) return CMD_ERROR;
			continue;
		}
		if (HasTileWaterGround(tile) || IsTileType(tile, TileType::TunnelBridge) ||
				!HasUndergroundPortalBridgeClearance(tile, GetInclinedSlopeDirection(GetTileSlope(tile)))) return CMD_ERROR;
		CommandCost clear = Command<Commands::LandscapeClear>::Do(flags, tile);
		if (clear.Failed()) return clear;
		cost.AddCost(clear.GetCost());
	}
	if (flags.Test(DoCommandFlag::Execute)) {
		for (TileIndex tile : {start, end}) if (_unfinished_portals.contains(tile)) RemoveUnfinishedPortal(tile);
		const Tunnel *t = Tunnel::Create(std::min(start, end), std::max(start, end), height, false, std::move(route), std::move(levels));
		MakeRailTunnel(start, _current_company, t->index, dir, rt);
		MakeRailTunnel(end, _current_company, t->index, ReverseDiagDir(dir), rt);
		Company::Get(_current_company)->infrastructure.rail[rt] += (GetTunnelBridgeLength(start, end) + 2) * TUNNELBRIDGE_TRACKBIT_FACTOR;
		DirtyCompanyInfrastructureWindows(_current_company);
		for (TileIndex tile : {start, end}) {
			AddSideToSignalBuffer(tile, DiagDirection::Invalid, _current_company);
			YapfNotifyTrackLayoutChange(tile, DiagDirToDiagTrack(dir));
		}
		ViewportMapStoreTunnel(t->tile_n, t->tile_s, height, true);
		MarkAllViewportMapLandscapesDirty();
		MarkWholeScreenDirty();
		RecordBlueprintUndoTunnelBridge(start, end, false, TransportType::Rail);
	}
	return cost;
}

static bool IsWrongWayForBuriedRail(const BuriedTrack &rail, Trackdir td)
{
	return HasBit(rail.one_way, TrackdirToTrack(td)) && !HasBit(rail.signals, td);
}

bool IsWrongWayBuriedSignal(const UndergroundRouteStep &step)
{
	const auto rail = FindBuriedTile(std::min(step.entry_level, step.exit_level), step.tile);
	return rail != _buried_tracks.end() && IsWrongWayForBuriedRail(rail->second, step.direction);
}

/** Query the directed signal program without applying reservation actions. */
static std::optional<uint32_t> EvaluateUndergroundPathSignal(const BuriedTrack &rail, Trackdir td, const Train *train,
		const TraceRestrictPreviousSignal &previous)
{
	if (IsWrongWayForBuriedRail(rail, td)) return std::nullopt;
	const auto track = TrackdirToTrack(td);
	const bool facing = HasBit(rail.signals, td);
	if (train == nullptr) return 0;
	const auto *program = GetBuriedSignalProgram(rail, track);
	if (program == nullptr || !(program->actions_used_flags & TRPAUF_PF)) return 0;
	TraceRestrictProgramInput input(rail.tile, td, [](const Train *v, const void *context, TraceRestrictPBSEntrySignalAuxField mode) -> TraceRestrictPreviousSignal {
		if (mode == TRPESAF_RES_END_TILE) return {};
		const auto &signal = *static_cast<const TraceRestrictPreviousSignal *>(context);
		if (signal.tile != INVALID_TILE) {
			/* Native YAPF also records block signal heads in the route context.
			 * An observed non-PBS head is a known missing predecessor, so do
			 * not fall back to a different signal near the physical vehicle. */
			if (signal.level == INT16_MIN) {
				const bool native_pbs = IsValidTrackdir(signal.direction) &&
						(HasPbsSignalOnTrackdir(signal.tile, signal.direction) ||
								(IsTileType(signal.tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationExit(signal.tile) &&
										IsTunnelBridgeEffectivelyPBS(signal.tile) && TrackdirExitsTunnelBridge(signal.tile, signal.direction)));
				if (!native_pbs) return {};
			}
			return signal;
		}
		return VehiclePosTraceRestrictPreviousSignalCallback(v, nullptr, mode);
	}, &previous);
	input.buried_signal_owner = static_cast<Owner>(rail.owner);
	input.buried_signal_facing = facing;
	input.buried_signal_level = rail.level;
	TraceRestrictProgramResult result;
	program->Execute(train, input, result);
	if (result.flags & TRPRF_DENY) return std::nullopt;
	return result.penalty;
}

bool CanPassBuriedLegacyOutlet(const Train *train, const UndergroundRouteStep &step)
{
	assert(GetBuriedLegacySignal(step) == BuriedLegacySignal::PbsOutlet);
	const auto &rail = _buried_tracks.at({step.entry_level, step.tile});
	return EvaluateUndergroundPathSignal(rail, step.direction, train, {step.tile, step.direction, rail.level}).has_value();
}

/** Reservation-only occupancy cost for station/waypoint platform planning.
 * Buried signals have no stored block state, so an occupied platform is priced
 * like a reserved station tile and other occupied track like a reserved
 * crossing, mirroring native YAPF. This is deliberately not a red-signal
 * penalty: see the GetSignalAspect @todo in underground_reservation.h for the
 * deferred block-signal alignment. */
static uint32_t EvaluateBuriedOccupancyPenalty(const Train *train, const BuriedTrack &rail, const UndergroundRouteStep &step)
{
	if (train == nullptr || _underground_reservations.IsFreeFor(train->index, step)) return 0;
	const auto &settings = _settings_game.pf.yapf;
	if (rail.facility != UINT16_MAX && !rail.IsDepot() && GetBuriedPlatformPosition(step, rail.facility).has_value()) {
		return settings.rail_pbs_station_penalty;
	}
	int cost = settings.rail_pbs_cross_penalty;
	if (!IsDiagonalTrackdir(step.direction)) cost = (cost * YAPF_TILE_CORNER_LENGTH) / YAPF_TILE_LENGTH;
	return cost;
}

/* A topology-only search has no vehicle to constrain, but still needs a valid rail type. */
static bool CanSearchUndergroundRailLabel(uint32_t label, const RailTypes *compatible)
{
	const RailType type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(label));
	return type != INVALID_RAILTYPE && (compatible == nullptr || compatible->Test(type));
}

RailType GetBuriedPortalRailType(TileIndex portal)
{
	const auto found = _unfinished_portals.find(portal);
	if (found == _unfinished_portals.end()) return INVALID_RAILTYPE;
	return GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(found->second));
}

bool BuriedRail90DegTurnDisallowed(Trackdir previous_direction, RailType previous_type, const BuriedTrack &next, bool forbid_90_deg)
{
	dbg_assert(IsValidTrackdir(previous_direction));
	const RailType next_type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(next.label));
	return Rail90DegTurnDisallowed(previous_type, next_type, forbid_90_deg);
}

static bool IsSearchPortalExit(TileIndex tile, int level, DiagDirection travel, Owner owner, const Train *train, const RailTypes *compatible)
{
	if (!IsValidTile(tile) || level != GetTileZ(tile) || GetInclinedSlopeDirection(GetTileSlope(tile)) != ReverseDiagDir(travel)) return false;
	const auto target = _unfinished_portals.find(tile);
	if (target == _unfinished_portals.end() || !CanSearchUndergroundRailLabel(target->second, compatible)) return false;
	return train != nullptr ? IsInfraTileUsageAllowed(VehicleType::Train, train->owner, tile) : IsTileOwner(tile, owner);
}

/** Explore physical rail from a mouth, keeping direction and height distinct at crossings. */
static UndergroundConnections SearchUnderground(TileIndex entrance, TileIndex destination, std::vector<UndergroundRouteStep> *route, const Train *train, StationID station, const UndergroundRouteStep *from = nullptr, bool stop_before_signal = false, uint clearance = 0, bool follow_incoming = false,
		const std::function<bool(const UndergroundRouteStep &)> *visit = nullptr, const UndergroundRouteStep *goal = nullptr,
		TraceRestrictPreviousSignal first_signal = {}, std::map<TileIndex, UndergroundPathSignal> *exit_signals = nullptr,
		const std::function<bool(const UndergroundRouteStep &)> *allow_step = nullptr, uint64_t *goal_cost = nullptr, FindDepotData *workshop = nullptr,
		bool seek_workshop = false, DepotID depot_target = DepotID::Invalid())
{
	UndergroundConnections result;
	if (route != nullptr) route->clear();
	const auto portal = from == nullptr ? _unfinished_portals.find(entrance) :
			IsBuriedPortal(*from) ? _unfinished_portals.find(from->tile) : _unfinished_portals.end();
	const auto origin_rail = from == nullptr ? _buried_tracks.end() : FindBuriedTile(std::min(from->entry_level, from->exit_level), from->tile);
	if (portal == _unfinished_portals.end() && origin_rail == _buried_tracks.end()) return result;
	const DiagDirection dir = from == nullptr ? GetInclinedSlopeDirection(GetTileSlope(entrance)) : TrackdirToExitdir(from->direction);
	if (dir == DiagDirection::Invalid) return result;
	if (origin_rail != _buried_tracks.end() && origin_rail->second.IsDepot() &&
			origin_rail->second.depot_facing != dir) return result;
	const Owner owner = portal != _unfinished_portals.end() ? GetTileOwner(portal->first) : Owner{origin_rail->second.owner};
	if (train != nullptr && !IsInfraUsageAllowed(VehicleType::Train, train->owner, owner)) return result;
	const uint32_t label = portal != _unfinished_portals.end() ? portal->second : origin_rail->second.label;
	RailTypes compatible;
	if (train != nullptr) {
		if (train->railtypes.Any()) {
			compatible = train->GetIndirectCompatibleRailTypes();
		} else {
			/* A consist without a populated cache may continue on its current
			 * type, but do not let it choose a differently typed exit. */
			const RailType current = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(label));
			if (current == INVALID_RAILTYPE) return result;
			compatible.Set(current);
		}
	}
	const RailTypes *required_types = train == nullptr ? nullptr : &compatible;
	/* An already occupied piece is the origin of a continuation, not a
	 * new entry that has to be booked from the surface. */
	if (from == nullptr && !CanSearchUndergroundRailLabel(label, required_types)) return result;
	const auto can_use_rail = [&](const BuriedTrack &rail) {
		const bool allowed = train != nullptr ? IsInfraUsageAllowed(VehicleType::Train, train->owner, Owner{rail.owner}) : rail.owner == owner.base();
		return allowed && (rail.label == label || CanSearchUndergroundRailLabel(rail.label, required_types));
	};
	const bool forbid_90_deg = _settings_game.pf.forbid_90_deg;
	using Position = std::tuple<TileIndex, int, DiagDirection, TraceRestrictPreviousSignal, Trackdir, RailType>;
	uint32_t entry_penalty = 0;
	if (from == nullptr) {
		const auto rail = _buried_tracks.find({GetTileZ(entrance), entrance});
		if (rail != _buried_tracks.end() && rail->second.signals != 0) {
			const auto td = DiagDirToDiagTrackdir(follow_incoming ? ReverseDiagDir(dir) : dir);
			const UndergroundRouteStep step{entrance, td, rail->second.level, rail->second.level};
			const auto previous = GetBuriedLegacySignal(step) == BuriedLegacySignal::PbsOutlet ?
					TraceRestrictPreviousSignal{entrance, td, rail->second.level} : first_signal;
			const auto penalty = EvaluateUndergroundPathSignal(rail->second, td, train, previous);
			if (!penalty) return result;
			entry_penalty = *penalty;
			result.has_junction = true;
			if (train != nullptr && !follow_incoming && HasBit(rail->second.signals, td)) first_signal = {entrance, td, rail->second.level};
		}
	} else if (train != nullptr && !follow_incoming && origin_rail != _buried_tracks.end() && HasBit(origin_rail->second.signals, from->direction)) {
		first_signal = {from->tile, from->direction, origin_rail->second.level};
	}
	const Trackdir entry_direction = forbid_90_deg ? (from == nullptr ? DiagDirToDiagTrackdir(dir) : from->direction) : INVALID_TRACKDIR;
	const RailType entry_type = forbid_90_deg ? GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(label)) : INVALID_RAILTYPE;
	const Position first{AddTileIndexDiffCWrap(from == nullptr ? entrance : from->tile, TileIndexDiffCByDiagDir(dir)), from == nullptr ? GetTileZ(entrance) : int(from->exit_level), dir, first_signal, entry_direction, entry_type};
	/* A stable tie-break preserves track order on equal-cost routes. Keep physical
	 * depth separate: a programmed penalty is not extra track or braking distance. */
	struct Node {
		uint64_t cost;
		size_t sequence;
		Position position;
		uint depth;
		uint clearance_distance;
		bool operator<(const Node &other) const { return std::tie(cost, sequence) > std::tie(other.cost, other.sequence); }
	};
	std::priority_queue<Node> frontier;
	size_t sequence = 0;
	frontier.push({entry_penalty, sequence++, first, 0, 0});
	uint64_t best_facility_cost = UINT64_MAX;
	/* Occupancy pricing is a platform concern (stations and rail waypoints).
	 * Depot and exit searches compare raw distances, so leave their costs
	 * untouched; they always pass an invalid station here. */
	const bool priced_facility = train != nullptr && BaseStation::GetIfValid(station) != nullptr;
	/* Keep predecessors only when a caller needs the actual route. */
	std::map<Position, std::pair<Position, UndergroundRouteStep>> predecessors;
	std::map<Position, uint64_t> best_cost{{first, entry_penalty}};
	/* This search follows already-built track. The length limit is enforced by
	 * tunnel construction; visited (tile, layer, direction) bounds exploration. */
	while (!frontier.empty()) {
		const auto node = frontier.top();
		frontier.pop();
		if (node.cost >= best_facility_cost) break;
		const auto &[tile, level, travel, previous_signal, incoming_direction, incoming_type] = node.position;
		const uint depth = node.depth;
		if (!IsValidTile(tile) || best_cost.at(node.position) != node.cost) continue;
		if (_unfinished_portals.contains(tile) && level == GetTileZ(tile)) {
			const bool at_origin_portal = from == nullptr && tile == entrance;
			if (at_origin_portal) continue;
			if (!IsSearchPortalExit(tile, level, travel, owner, train, required_types)) {
				/* A portal facing the other way is an entrance mouth, not an
				 * outlet for this search direction. */
				continue;
			} else {
			const auto portal_level = static_cast<int16_t>(level);
			if (allow_step != nullptr && !(*allow_step)({tile, DiagDirToDiagTrackdir(travel), portal_level, portal_level})) continue;
			uint32_t exit_penalty = 0;
			auto last_signal = previous_signal;
			const auto rail = _buried_tracks.find({level, tile});
			if (rail != _buried_tracks.end() && rail->second.signals != 0) {
				const auto td = DiagDirToDiagTrackdir(follow_incoming ? ReverseDiagDir(travel) : travel);
				const UndergroundRouteStep step{tile, td, rail->second.level, rail->second.level};
				const auto previous = GetBuriedLegacySignal(step) == BuriedLegacySignal::PbsOutlet ?
						TraceRestrictPreviousSignal{tile, td, rail->second.level} : previous_signal;
				const auto penalty = EvaluateUndergroundPathSignal(rail->second, td, train, previous);
				if (!penalty) continue;
				exit_penalty = *penalty;
				result.has_junction = true;
				if (HasBit(rail->second.signals, td)) last_signal = {tile, td, rail->second.level};
			}
			/* Adjacent mouths link only when both have physical rail at the
			 * portal level. Bare portal objects cannot form a railway. */
			const auto entry = depth == 0 && from == nullptr ? FindBuriedTile(level, entrance) : _buried_tracks.end();
			const auto portal_track = DiagDirToDiagTrack(travel);
			const bool direct = entry != _buried_tracks.end() && rail != _buried_tracks.end() &&
					can_use_rail(entry->second) && can_use_rail(rail->second) &&
					HasBit(entry->second.bits, portal_track) && HasBit(rail->second.bits, portal_track) &&
					entry->second.uphill == DiagDirection::Invalid && rail->second.uphill == DiagDirection::Invalid;
			if ((depth > 0 || from != nullptr || direct) && result.exits.try_emplace(tile, depth + 1).second) {
				/* A mixed route cannot be flattened into one native rail type. */
				if (_unfinished_portals.at(tile) != label || (direct && (entry->second.label != label || rail->second.label != label))) result.has_junction = true;
				result.exit_penalty.emplace(tile, node.cost + exit_penalty - uint64_t(depth) * YAPF_TILE_LENGTH);
				if (exit_signals != nullptr && last_signal.tile != INVALID_TILE) {
					exit_signals->emplace(tile, UndergroundPathSignal{last_signal.tile, last_signal.direction, last_signal.level});
				}
				if (route != nullptr && tile == destination) {
					Position pos = node.position;
					while (pos != first) {
						const auto &previous = predecessors.at(pos);
						route->push_back(previous.second);
						pos = previous.first;
					}
					std::reverse(route->begin(), route->end());
				}
			}
			/* An exit immediately backed by an entrance is a portal-to-portal
			 * link, not a surface outlet. Continue on the buried rail beyond
			 * the entrance; otherwise the search would stop at a bare portal. */
			const TileIndex link_tile = AddTileIndexDiffCWrap(tile, TileIndexDiffCByDiagDir(travel));
			const TileIndex prev_tile = AddTileIndexDiffCWrap(tile, TileIndexDiffCByDiagDir(ReverseDiagDir(travel)));
			const TileIndex after_tile = IsValidTile(link_tile) ? AddTileIndexDiffCWrap(link_tile, TileIndexDiffCByDiagDir(travel)) : INVALID_TILE;
			const auto prev_rail = IsValidTile(prev_tile) ? _buried_tracks.find({level, prev_tile}) : _buried_tracks.end();
			const auto after_rail = IsValidTile(after_tile) ? _buried_tracks.find({level, after_tile}) : _buried_tracks.end();
			const auto link_portal = IsValidTile(link_tile) ? _unfinished_portals.find(link_tile) : _unfinished_portals.end();
			const bool link_ok = route == nullptr || tile != destination;
			if (link_ok && link_portal != _unfinished_portals.end() && GetTileZ(link_tile) == level &&
					GetInclinedSlopeDirection(GetTileSlope(link_tile)) == travel &&
					CanSearchUndergroundRailLabel(link_portal->second, required_types) &&
					(train != nullptr ? IsInfraTileUsageAllowed(VehicleType::Train, train->owner, link_tile) : IsTileOwner(link_tile, owner)) &&
					prev_rail != _buried_tracks.end() && after_rail != _buried_tracks.end() &&
					can_use_rail(prev_rail->second) && can_use_rail(after_rail->second) &&
					prev_rail->second.uphill == DiagDirection::Invalid && after_rail->second.uphill == DiagDirection::Invalid &&
					HasBit(prev_rail->second.bits, DiagDirToDiagTrack(travel)) &&
					HasBit(after_rail->second.bits, DiagDirToDiagTrack(travel)) &&
					(allow_step == nullptr || (*allow_step)({link_tile, DiagDirToDiagTrackdir(travel), portal_level, portal_level}))) {
				const auto link_type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(after_rail->second.label));
				const Trackdir link_td = DiagDirToDiagTrackdir(travel);
				const Position link_position{link_tile, static_cast<int>(level), travel, last_signal, link_td, link_type};
				const Position successor{after_tile, static_cast<int>(level), travel, last_signal, link_td, link_type};
				if (link_portal->second != label || prev_rail->second.label != link_portal->second ||
						after_rail->second.label != link_portal->second ||
						prev_rail->second.owner != after_rail->second.owner) result.has_junction = true;
				const uint64_t link_cost = node.cost + 2 * YAPF_TILE_LENGTH;
				const auto [best_link, fresh_link] = best_cost.try_emplace(successor, link_cost);
				const bool better_link = fresh_link || link_cost < best_link->second;
				if (better_link) {
					best_link->second = link_cost;
					if (route != nullptr) {
						predecessors.insert_or_assign(link_position,
								std::make_pair(node.position, UndergroundRouteStep{tile, link_td, portal_level, portal_level}));
						predecessors.insert_or_assign(successor,
								std::make_pair(link_position, UndergroundRouteStep{link_tile, link_td, portal_level, portal_level}));
					}
					frontier.push({link_cost, sequence++, successor, depth + 2, node.clearance_distance + 2 * TILE_SIZE});
				}
			}
			continue;
			}
		}
		auto it = FindBuriedTile(level, tile);
		if (it == _buried_tracks.end()) continue;
		const auto &rail = it->second;
		/* A mixed-type route needs per-piece reservations even on a straight line. */
		if (rail.owner == owner.base() ? rail.label != label : train != nullptr && IsInfrastructureSharingEnabled(VehicleType::Train)) result.has_junction = true;
		if (!can_use_rail(rail)) continue;
		const RailType rail_type = forbid_90_deg ? GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail.label)) : INVALID_RAILTYPE;
		TrackBits bits = static_cast<TrackBits>(rail.bits & DiagdirReachesTracks(travel));
		if (bits == TRACK_BIT_NONE) continue;
		if (forbid_90_deg && BuriedRail90DegTurnDisallowed(incoming_direction, incoming_type, rail, forbid_90_deg)) {
			/* The same mask as the surface follower applies when entering a tile. */
			bits &= TrackdirBitsToTrackBits(~TrackdirCrossesTrackdirs(incoming_direction));
			if (bits == TRACK_BIT_NONE) continue;
		}
		for (Track piece : SetTrackBitIterator(bits)) {
			const auto directed = TrackEnterdirToTrackdir(piece, travel);
			const auto physical = GetBuriedRailStep(rail, level, directed);
			if (!physical) continue;
			if (depth >= _settings_game.construction.max_tunnel_length || rail.signals != 0 || rail.HasFacility()) result.has_junction = true; // Signalled routes require per-piece reservations.
			const Trackdir signal_direction = follow_incoming ? ReverseTrackdir(directed) : directed;
			const bool prohibited = HasBit(rail.one_way, piece) && !HasBit(rail.signals, signal_direction);
			if (stop_before_signal && depth > 0 && (HasBit(rail.signals, directed) || prohibited)) {
				/* End on the approach side. Crossing the signal will still
				 * require a new non-conflicting reservation. */
				for (Position pos = node.position; pos != first;) {
					const auto &previous = predecessors.at(pos);
					route->push_back(previous.second);
					pos = previous.first;
				}
				std::reverse(route->begin(), route->end());
				return result;
			}
			const auto penalty = EvaluateUndergroundPathSignal(rail, signal_direction, train, previous_signal);
			if (!penalty) continue;
			const auto exit = TrackdirToExitdir(directed);
			const TileIndex next_tile = AddTileIndexDiffCWrap(tile, TileIndexDiffCByDiagDir(exit));
			const auto &current = *physical;
			const int next_level = current.exit_level;
			/* The back wall is closed even when the next tile carries matching rail.
			 * Check before exposing the step to incoming and outgoing searches. */
			const bool is_depot = rail.IsDepot();
			if (is_depot && (rail.depot_facing != ReverseDiagDir(exit) || level != next_level)) continue;
			if (visit != nullptr && !(*visit)(current)) return result;
			if (allow_step != nullptr && !(*allow_step)(current)) continue;
			const uint32_t occupancy = priced_facility ? EvaluateBuriedOccupancyPenalty(train, rail, current) : 0;
			const auto cost = node.cost + YAPF_TILE_LENGTH + *penalty + occupancy;
			/* Price workshops during the same directed search as outlets. Only
			 * compatible, signal-permitted rail reaches this point. */
			if (workshop != nullptr && train != nullptr && cost < workshop->best_length && is_depot) {
				if (IsInfraUsageAllowed(VehicleType::Train, train->owner, Owner{rail.owner})) {
					if (const auto *d = Depot::GetIfValid(DepotID{rail.depot})) {
						workshop->tile = tile;
						workshop->best_length = static_cast<uint>(cost);
						workshop->buried_depot = d->index;
					}
				}
			}
			const auto save_facility_route = [&]() {
				best_facility_cost = cost;
				route->clear();
				route->push_back(current);
				for (Position pos = node.position; pos != first;) {
					const auto &previous = predecessors.at(pos);
					route->push_back(previous.second);
					pos = previous.first;
				}
				if (from == nullptr) route->push_back({entrance, DiagDirToDiagTrackdir(dir), int16_t(GetTileZ(entrance)), int16_t(GetTileZ(entrance))});
				std::reverse(route->begin(), route->end());
			};
			/* Only a destination may consume this terminal step. Never enqueue
			 * its successor, including for a station or portal beyond the depot. */
			if (is_depot) {
				const bool matches = depot_target != DepotID::Invalid() ? rail.depot == depot_target.base() :
						(seek_workshop && station == StationID::Invalid());
				if (!matches || cost >= best_facility_cost ||
						(seek_workshop && depot_target == DepotID::Invalid() && from != nullptr && tile == from->tile && level == from->entry_level)) continue;
				const auto *d = Depot::GetIfValid(DepotID{rail.depot});
				if (d != nullptr && train != nullptr && IsInfraUsageAllowed(VehicleType::Train, train->owner, Owner{rail.owner})) save_facility_route();
				continue;
			}
			if (goal != nullptr && current.tile == goal->tile && current.direction == goal->direction &&
					current.entry_level == goal->entry_level && current.exit_level == goal->exit_level) {
				if (goal_cost != nullptr) *goal_cost = cost;
				route->push_back(current);
				for (Position pos = node.position; pos != first;) {
					const auto &previous = predecessors.at(pos);
					route->push_back(previous.second);
					pos = previous.first;
				}
				std::reverse(route->begin(), route->end());
				return result;
			}
			/* Detect facing and trailing junctions. A one-exit native tunnel must
			 * never consume a branch merely because it was approached backwards. */
			if (!HasExactlyOneBit(bits) || !HasExactlyOneBit(rail.bits & DiagdirReachesTracks(ReverseDiagDir(exit)))) result.has_junction = true;
			const auto next_signal = train != nullptr && !follow_incoming && HasBit(rail.signals, signal_direction) ?
					TraceRestrictPreviousSignal{tile, signal_direction, rail.level} : previous_signal;
			Position successor{next_tile, next_level, exit, next_signal,
					forbid_90_deg ? directed : INVALID_TRACKDIR,
					forbid_90_deg ? rail_type : INVALID_RAILTYPE};
			const uint distance = node.clearance_distance + (IsDiagonalTrackdir(directed) ? TILE_SIZE : TILE_SIZE / 2);
			const auto [best, fresh] = best_cost.try_emplace(successor, cost);
			const bool better = fresh || cost < best->second;
			if (better) {
				best->second = cost;
				if (route != nullptr) predecessors.insert_or_assign(successor, std::make_pair(node.position,
						UndergroundRouteStep{tile, directed, static_cast<int16_t>(level), static_cast<int16_t>(next_level)}));
			}
			if (clearance != 0) {
				if (distance >= clearance) {
					route->push_back({tile, directed, static_cast<int16_t>(level), static_cast<int16_t>(next_level)});
					for (Position pos = node.position; pos != first;) {
						const auto &previous = predecessors.at(pos);
						route->push_back(previous.second);
						pos = previous.first;
					}
					std::reverse(route->begin(), route->end());
					return result;
				}
			}
			if (station != StationID::Invalid() && rail.facility == station.base() && cost < best_facility_cost) {
				/* A diagonal station can also carry an ordinary track on the same
				 * tile. Stop only on its platform and at the end this train can reach. */
				const auto platform = GetBuriedPlatformPosition(current, rail.facility);
				if (platform.has_value()) {
					const auto following = NextBuriedPlatformPosition(next_level, *platform, rail.facility);
					const auto next_rail = following.has_value() ? FindBuriedTile(next_level, following->tile) : _buried_tracks.end();
					if (next_rail == _buried_tracks.end() || !can_use_rail(next_rail->second)) {
						save_facility_route();
						continue;
					}
				}
			}
			if (better) frontier.push({cost, sequence++, successor, depth + 1, distance});
		}
	}
	return result;
}

UndergroundConnections VisitBuriedRailAhead(const UndergroundRouteStep &from, const std::function<bool(const UndergroundRouteStep &)> &visit)
{
	return SearchUnderground(from.tile, INVALID_TILE, nullptr, nullptr, StationID::Invalid(), &from, false, 0, false, &visit);
}

std::vector<UndergroundRouteStep> PlanBuriedRailToStep(const Train *train, const UndergroundRouteStep &from, const UndergroundRouteStep &goal, size_t &budget,
		const std::function<bool(const UndergroundRouteStep &)> &allow_step, uint64_t *cost)
{
	std::vector<UndergroundRouteStep> route;
	const std::function<bool(const UndergroundRouteStep &)> spend = [&budget](const auto &) {
		if (budget == 0) return false;
		--budget;
		return true;
	};
	SearchUnderground(from.tile, INVALID_TILE, &route, train, StationID::Invalid(), &from, false, 0, false,
			&spend, &goal, {}, nullptr, allow_step ? &allow_step : nullptr, cost);
	return route;
}

UndergroundConnections FindUndergroundConnections(TileIndex entrance, TileIndex destination, std::vector<UndergroundRouteStep> *route, const Train *train)
{
	return SearchUnderground(entrance, destination, route, train, StationID::Invalid());
}

UndergroundConnections FindUndergroundConnectionsWithSignals(TileIndex entrance, TileIndex destination,
		std::vector<UndergroundRouteStep> *route, const Train *train, UndergroundPathSignal previous,
		std::map<TileIndex, UndergroundPathSignal> *exit_signals, FindDepotData *workshop)
{
	const auto [tile, direction, level] = previous;
	return SearchUnderground(entrance, destination, route, train, StationID::Invalid(), nullptr, false, 0, false,
			nullptr, nullptr, {tile, direction, level}, exit_signals, nullptr, nullptr, workshop);
}

/** Walk backwards from a mouth to find a structurally connected incoming route. */
bool HasIncomingUndergroundConnection(TileIndex mouth)
{
	return !SearchUnderground(mouth, INVALID_TILE, nullptr, nullptr, StationID::Invalid(), nullptr, false, 0, true).exits.empty();
}

static UndergroundRouteStep ReverseBuriedStep(UndergroundRouteStep step)
{
	step.direction = ReverseTrackdir(step.direction);
	std::swap(step.entry_level, step.exit_level);
	return step;
}

FindDepotData FindClosestDepotFromBuried(const Train *train, int max_distance)
{
	FindDepotData best;
	const int limit = max_distance > 0 ? max_distance : INT_MAX;
	const auto consider = [&](const FindDepotData &surface, uint64_t buried_cost, bool reverse) {
		if (surface.best_length == UINT_MAX) return;
		const uint64_t total = buried_cost + surface.best_length;
		if (total <= static_cast<uint64_t>(limit) && total < best.best_length) {
			best = surface;
			best.best_length = static_cast<uint>(total);
			best.reverse = reverse;
		}
	};

	for (bool reverse : {false, true}) {
		const Train *part = reverse ? train->GetMovingBack() : train->GetMovingFront();
		const auto position = GetTrainBuriedPosition(part);
		if (!position.has_value()) {
			/* A train entering the tunnel can still have its rear on the surface. */
			if (reverse && !IsTrainOnBuriedRail(part) && IsValidTile(part->tile)) {
				const auto td = part->GetVehicleTrackdir();
				if (IsValidTrackdir(td) && HasTrackdir(GetTileTrackdirBits(part->tile, TransportType::Rail, 0), ReverseTrackdir(td))) {
					consider(YapfTrainFindDepotFrom(train, part->tile, ReverseTrackdir(td), max_distance), 0, true);
				}
			}
			continue;
		}

		const auto from = reverse ? ReverseBuriedStep(*position) : *position;
		const auto find_from_exit = [&](TileIndex exit, uint64_t buried_cost, UndergroundPathSignal signal) {
			/* A zero YAPF budget means unlimited, not that no surface step is left. */
			if (buried_cost >= static_cast<uint64_t>(limit) || buried_cost >= best.best_length) return;
			const int remaining = max_distance > 0 ? limit - static_cast<int>(buried_cost) : 0;
			consider(YapfTrainFindDepotFromBuriedExit(train, exit, remaining, signal), buried_cost, reverse);
		};

		if (IsBuriedPortalExit(from)) {
			UndergroundPathSignal signal{INVALID_TILE, INVALID_TRACKDIR, INT16_MIN};
			if (const auto rail = _buried_tracks.find({from.entry_level, from.tile}); rail != _buried_tracks.end() && HasBit(rail->second.signals, from.direction)) {
				signal = {from.tile, from.direction, from.entry_level};
			}
			find_from_exit(from.tile, 0, signal);
			continue;
		}

		std::map<TileIndex, UndergroundPathSignal> signals;
		FindDepotData workshop;
		const auto network = SearchUnderground(from.tile, INVALID_TILE, nullptr, train, StationID::Invalid(), &from, false, 0, false,
				nullptr, nullptr, {}, &signals, nullptr, nullptr, &workshop);
		consider(workshop, 0, reverse);
		for (const auto &[exit, distance] : network.exits) {
			const auto previous = signals.find(exit);
			find_from_exit(exit, uint64_t(distance) * YAPF_TILE_LENGTH + network.exit_penalty.at(exit),
					previous != signals.end() ? previous->second : UndergroundPathSignal{INVALID_TILE, INVALID_TRACKDIR, INT16_MIN});
		}
	}
	return best;
}

struct BuriedRouteTarget {
	StationID station = StationID::Invalid();
	DepotID depot = DepotID::Invalid();

	bool Valid() const { return this->station != StationID::Invalid() || this->depot != DepotID::Invalid(); }
};

static BuriedRouteTarget GetBuriedRouteTarget(const Order &order)
{
	if (const auto *d = GetOrderedBuriedRailDepot(order)) return {StationID::Invalid(), d->index};
	return {order.GetDestination().ToStationID(), DepotID::Invalid()};
}

static BuriedRouteTarget GetBuriedRouteTarget(const Train *train)
{
	if (IsCoupleTargetBuried(train)) {
		const Train *target = Train::GetIfValid(train->Primary()->couple_target);
		return {GetTrainCouplingStation(target->Primary()), DepotID::Invalid()};
	}
	return GetBuriedRouteTarget(train->current_order);
}

/** A reversing train needs a legal block beyond the waypoint for its trailing end. */
static void FindBuriedFacilityRoute(const Train *train, TileIndex entrance, const BuriedRouteTarget &target, const UndergroundRouteStep *from,
		std::vector<UndergroundRouteStep> &route, const std::function<bool(const UndergroundRouteStep &)> *allow_step = nullptr)
{
	SearchUnderground(entrance, INVALID_TILE, &route, train, target.station, from, false, 0, false, nullptr, nullptr, {}, nullptr, allow_step,
			nullptr, nullptr, false, target.depot);
	if (route.empty() || !train->current_order.IsType(OT_GOTO_WAYPOINT) || !train->current_order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) return;
	std::vector<UndergroundRouteStep> runout;
	SearchUnderground(entrance, INVALID_TILE, &runout, train, StationID::Invalid(), &route.back(), false, train->gcache.cached_total_length,
			false, nullptr, nullptr, {}, nullptr, allow_step);
	route.insert(route.end(), runout.begin(), runout.end());
}

/** A previously booked through route can lead past the wrong branch after
 * the next order becomes known during a station stop. */
bool WaitForBuriedWaypointRoute(const Train *train)
{
	if (train->cur_speed != 0 || train->reverse_distance != 0 || !train->current_order.IsType(OT_GOTO_WAYPOINT)) return false;
	const auto *front = train->GetMovingFront();
	const TileIndex here = TileVirtXY(front->x_pos, front->y_pos);
	const auto rail = _buried_tracks.find({front->z_pos / int(TILE_HEIGHT), here});
	if (rail == _buried_tracks.end() || rail->second.facility == UINT16_MAX || rail->second.facility != train->last_station_visited.base()) return false;
	const auto target = GetBuriedRouteTarget(train);
	const auto *wp = Waypoint::GetIfValid(target.station);
	if (wp == nullptr || wp->buried_level == INT16_MIN) return false;

	const auto &path = _underground_reservations.Claims().at(train->index);
	const auto end = path.route.begin() + path.end;
	const auto head = std::find_if(path.route.begin() + path.first, end, [here, front](const auto &pc) { return pc.MatchesPosition(here, front->z_pos); });
	if (head == end || std::any_of(head, path.route.end(), [target](const auto &pc) {
		const auto tr = FindBuriedTile(pc.entry_level, pc.tile);
		return tr != _buried_tracks.end() && tr->second.facility == target.station.base();
	})) return false;
	const auto pivot = std::next(head) == end ? head : std::next(head);
	std::vector<UndergroundRouteStep> route;
	FindBuriedFacilityRoute(train, front->tile, target, &*pivot, route);
	/* If the target waypoint is not reachable from the current buried route
	 * without surfacing, do not hold the train at the waypoint platform: let
	 * it continue to the portal and replan on the surface. */
	if (route.empty()) return false;
	/* Stuck trains are re-examined from the 20-tick PBS retry; its phase may
	 * never hit this 16-tick modulo, so allow the retry tick through. */
	const bool stuck_retry = train->flags.Test(VehicleRailFlag::Stuck) && train->wait_counter != 0 &&
			_settings_game.pf.path_backoff_interval != 0 &&
			train->wait_counter % _settings_game.pf.path_backoff_interval == 0;
	if ((train->tick_counter & 15) != 0 && !stuck_retry) return true;
	return !_underground_reservations.RedirectAhead(train->index, pivot - path.route.begin(), route);
}

static bool HasBuriedStationDestination(const Train *train)
{
	const Order &order = train->current_order;
	if (order.IsBaseStationOrder() || GetOrderedBuriedRailDepot(order) != nullptr ||
			(order.IsType(OT_WAIT_COUPLE) && order.HasWaitCoupleStation())) return true;
	return IsCoupleTargetBuried(train);
}

static bool SameBuriedRouteStep(const UndergroundRouteStep &a, const UndergroundRouteStep &b);

static void FindUnassignedWorkshopRoute(const Train *train, TileIndex entrance, const UndergroundRouteStep *from,
		std::vector<UndergroundRouteStep> &route)
{
	SearchUnderground(entrance, INVALID_TILE, &route, train, StationID::Invalid(), from, false, 0, false,
			nullptr, nullptr, {}, nullptr, nullptr, nullptr, nullptr, true);
}

std::vector<UndergroundRouteStep> UndergroundStationApproach(const Train *train, TileIndex from, Trackdir td)
{
	std::vector<UndergroundRouteStep> route;
	const bool unordered = train->current_order.IsType(OT_NOTHING) && train->GetNumOrders() == 0;
	if ((!unordered && !HasBuriedStationDestination(train)) || _unfinished_portals.empty()) return route;
	const auto entrance = GetUndergroundApproach(from, td);
	if (entrance == INVALID_TILE || !CanUseUndergroundEntrance(train, entrance)) return route;
	if (unordered) {
		FindUnassignedWorkshopRoute(train, entrance, nullptr, route);
		return route;
	}
	if (train->current_order.IsType(OT_GOTO_COUPLE) && IsCoupleTargetBuried(train)) {
		const Train *target = Train::GetIfValid(train->Primary()->couple_target);
		if (target == nullptr) return route;
		const Train *waiting = target->Primary();
		const auto portal = GetBuriedRailPortal(entrance);
		if (!portal.has_value()) return route;

		std::multimap<TileIndex, UndergroundRouteStep> footprint;
		for (const Train *part = waiting->First(); part != nullptr; part = part->Next()) {
			if (const auto step = GetTrainBuriedPosition(part); step.has_value()) footprint.emplace(step->tile, *step);
		}

		std::set<const Train *> visited;
		std::optional<std::vector<UndergroundRouteStep>> best;
		std::tuple<uint64_t, uint32_t, Trackdir, bool> best_key{};
		const Train *const first = waiting->First();
		const Train *const last = waiting->Last();
		for (const Train *end : {first, last}) {
			if (!visited.insert(end).second) continue;
			const auto piece = GetTrainBuriedPosition(end);
			if (!piece.has_value()) continue;
			for (bool reverse : {false, true}) {
				const auto goal = reverse ? ReverseBuriedStep(*piece) : *piece;
				const std::function<bool(const UndergroundRouteStep &)> allow_step = [&](const auto &step) {
					if (SameBuriedRouteStep(step, goal)) return true;
					const auto [begin, overlap_end] = footprint.equal_range(step.tile);
					return std::none_of(begin, overlap_end, [&](const auto &part) { return step.ConflictsWith(part.second); });
				};
				size_t budget = std::max(1u, _settings_game.pf.yapf.max_search_nodes);
				uint64_t cost = 0;
				auto suffix = PlanBuriedRailToStep(train, *portal, goal, budget, allow_step, &cost);
				if (suffix.empty()) continue;
				const auto key = std::make_tuple(cost, end->index.base(), goal.direction, reverse);
				if (!best.has_value() || key < best_key) {
					best_key = key;
					best = std::move(suffix);
				}
			}
		}
		if (!best.has_value()) return route;
		route = {*portal};
		route.insert(route.end(), best->begin(), best->end());
		return route;
	}
	const auto target = GetBuriedRouteTarget(train);
	if (target.depot == DepotID::Invalid()) {
		const auto *station = BaseStation::GetIfValid(target.station);
		if (station == nullptr || station->buried_level == INT16_MIN) return route;
	}
	FindBuriedFacilityRoute(train, entrance, target, nullptr, route);
	return route;
}

static TileIndex PlanUndergroundExitFrom(const Train *train, TileIndex entrance, std::vector<UndergroundRouteStep> &route,
		const UndergroundRouteStep *from, int64_t *total_cost = nullptr, const std::function<bool(const UndergroundRouteStep &)> *allow_step = nullptr,
		bool force_route = false, bool surface_orders = false, StationID station_override = StationID::Invalid());

/** Compare paths from the two physical ends of a stopped consist. The portal
 * stored in Vehicle::tile is not the location of either driving cab. */
bool ShouldReverseForBuriedStation(const Train *train)
{
	if (!HasBuriedStationDestination(train) || train->cur_speed != 0 || train->flags.Test(VehicleRailFlag::JustDecoupled)) return false;
	const auto owned = _underground_reservations.Claims().find(train->index);
	if (owned == _underground_reservations.Claims().end()) return false;
	const auto *front = train->GetMovingFront();
	const auto head = GetTrainBuriedPosition(front);
	const auto tail = GetTrainBuriedPosition(train->GetMovingBack());
	if (!head.has_value() || !tail.has_value()) return false;
	const auto target = GetBuriedRouteTarget(train);
	if (target.station != StationID::Invalid() && target.station == train->last_station_visited) return false;
	const auto *st = target.station != StationID::Invalid() ? BaseStation::GetIfValid(target.station) : nullptr;
	if (target.station != StationID::Invalid() && st == nullptr) return false;
	std::vector<UndergroundRouteStep> forward, reverse;
	auto reversed = *tail;
	reversed.direction = ReverseTrackdir(reversed.direction);
	std::swap(reversed.entry_level, reversed.exit_level);
	if (target.depot != DepotID::Invalid() || (st != nullptr && st->buried_level != INT16_MIN)) {
		FindBuriedFacilityRoute(train, front->tile, target, &*head, forward);
		FindBuriedFacilityRoute(train, front->tile, target, &reversed, reverse);
		if (!forward.empty() || !reverse.empty()) return !reverse.empty() && (forward.empty() || reverse.size() < forward.size());
	}
	/* A surface destination may only be reachable through a portal behind
	 * the train. Compare complete routes beyond each portal as well. */
	int64_t forward_cost = INT64_MAX, reverse_cost = INT64_MAX;
	PlanUndergroundExitFrom(train, front->tile, forward, &*head, &forward_cost);
	PlanUndergroundExitFrom(train, front->tile, reverse, &reversed, &reverse_cost);
	return reverse_cost < forward_cost;
}

static bool SameBuriedRouteStep(const UndergroundRouteStep &a, const UndergroundRouteStep &b)
{
	return a.tile == b.tile && a.direction == b.direction && a.entry_level == b.entry_level && a.exit_level == b.exit_level;
}

struct BuriedCoupleRoute {
	const Train *contact;
	UndergroundRouteStep goal;
	std::vector<UndergroundRouteStep> suffix;
	uint64_t cost;
	bool reverse;
	bool surface_target = false;
};

/** Compare both physical ends of the approaching train, not a station ID or an exit. */
static std::optional<BuriedCoupleRoute> PlanBuriedCoupleRoute(const Train *train)
{
	const auto *front = train->GetMovingFront();
	const auto *back = train->GetMovingBack();
	const auto head = GetTrainBuriedPosition(front);
	const auto tail = GetTrainBuriedPosition(back);
	if (!head.has_value()) return std::nullopt;

	std::optional<BuriedCoupleRoute> best;
	std::tuple<uint64_t, bool, VehicleID, Trackdir, bool> best_key{};
	for (const Train *contact : GetBuriedCoupleContactEnds(train)) {
		const auto position = GetTrainBuriedPosition(contact);
		StationID surface_station = StationID::Invalid();
		if (!position.has_value()) {
			surface_station = GetTrainCouplingStation(contact->Primary());
			if (surface_station == StationID::Invalid()) continue;
		}
		const uint64_t preference = uint64_t(GetCoupleSpeedPreferencePenalty(train, contact)) * YAPF_TILE_LENGTH;
		if (position.has_value()) {
			const auto rail = FindBuriedTile(position->entry_level, position->tile);
			if (rail == _buried_tracks.end() || !GetBuriedPlatformPosition(*position, rail->second.facility).has_value()) continue;

			const auto *waiting = contact->Primary();
			const bool at_front = contact == waiting->GetMovingFront();
			const bool at_back = contact == waiting->GetMovingBack();
			std::multimap<TileIndex, UndergroundRouteStep> footprint;
			for (const Train *part = waiting->First(); part != nullptr; part = part->Next()) {
				if (const auto step = GetTrainBuriedPosition(part); step.has_value()) footprint.emplace(step->tile, *step);
			}
			for (bool face_waiting : {false, true}) {
				/* A rear contact follows the waiting train's direction; a front
				 * contact faces it. A single vehicle can be approached either way. */
				if (face_waiting ? !at_front : !at_back) continue;
				const auto goal = face_waiting ? ReverseBuriedStep(*position) : *position;
				const std::function<bool(const UndergroundRouteStep &)> allow_step = [&](const auto &step) {
					if (SameBuriedRouteStep(step, goal)) return true;
					const auto [begin, end] = footprint.equal_range(step.tile);
					return std::none_of(begin, end, [&](const auto &part) { return step.ConflictsWith(part.second); });
				};
				for (bool reverse : {false, true}) {
					if (reverse && !tail.has_value()) continue;
					const auto start = reverse ? ReverseBuriedStep(*tail) : *head;
					if (IsBuriedPortalExit(start)) continue;
					uint64_t cost = 0;
					std::vector<UndergroundRouteStep> suffix;
					if (SameBuriedRouteStep(start, goal)) {
						/* Both ends can be on this piece after a split. Check which
						 * side of the other vehicle this end actually occupies. */
						const auto *origin = reverse ? back : front;
						const auto heading = TileIndexDiffCByDiagDir(TrackdirToExitdir(goal.direction));
						if ((contact->x_pos - origin->x_pos) * heading.x + (contact->y_pos - origin->y_pos) * heading.y < 0) continue;
					} else {
						size_t budget = std::max(1u, _settings_game.pf.yapf.max_search_nodes);
						suffix = PlanBuriedRailToStep(train, start, goal, budget, allow_step, &cost);
						if (suffix.empty()) continue;
					}
					const auto key = std::make_tuple(cost + preference, reverse, contact->index, goal.direction, false);
					if (!best.has_value() || key < best_key) {
						best_key = key;
						best = BuriedCoupleRoute{contact, goal, std::move(suffix), cost, reverse};
					}
				}
			}
			continue;
		}

		for (bool reverse : {false, true}) {
			if (reverse && !tail.has_value()) continue;
			const auto start = reverse ? ReverseBuriedStep(*tail) : *head;
			if (IsBuriedPortalExit(start)) continue;
			std::vector<UndergroundRouteStep> suffix;
			int64_t exit_cost = INT64_MAX;
			const TileIndex exit = PlanUndergroundExitFrom(train, start.tile, suffix, &start, &exit_cost, nullptr, true, false, surface_station);
			if (exit == INVALID_TILE || exit_cost == INT64_MAX) continue;
			if (suffix.empty() || suffix.back().tile != exit) {
				const auto level = static_cast<int16_t>(GetTileZ(exit));
				suffix.push_back({exit, DiagDirToDiagTrackdir(ReverseDiagDir(GetInclinedSlopeDirection(GetTileSlope(exit)))), level, level});
			}
			if (exit_cost < 0) continue;
			const uint64_t cost = static_cast<uint64_t>(exit_cost) + preference;
			const auto key = std::make_tuple(cost, reverse, contact->index, suffix.back().direction, true);
			if (!best.has_value() || key < best_key) {
				best_key = key;
				best = BuriedCoupleRoute{contact, suffix.back(), std::move(suffix), cost, reverse, true};
			}
		}
	}
	return best;
}

static bool IsBuriedBufferEnd(const UndergroundRouteStep &step)
{
	if (IsBuriedPortal(step) || step.entry_level != step.exit_level) return false;
	const auto rail = FindBuriedTile(step.exit_level, step.tile);
	if (rail == _buried_tracks.end() || rail->second.HasFacility()) return false;
	const auto offset = TileIndexDiffCByDiagDir(TrackdirToExitdir(step.direction));
	const auto next = AddTileIndexDiffCWrap(step.tile, offset);
	if (!IsValidTile(next) || FindBuriedTile(step.exit_level, next) != _buried_tracks.end() ||
			(_unfinished_portals.contains(next) && GetTileZ(next) == step.exit_level)) return false;
	/* A single missing rail in an otherwise connected line is a break. */
	const auto beyond = AddTileIndexDiffCWrap(next, offset);
	return !IsValidTile(beyond) || FindBuriedTile(step.exit_level, beyond) == _buried_tracks.end();
}

/** Reverse at a stop only when a route towards the actual order is available behind us. */
bool ShouldReverseAtBuriedDeadEnd(const Train *train)
{
	if (train->cur_speed != 0 || train->reverse_distance != 0) return false;
	if (train->current_order.IsType(OT_GOTO_COUPLE)) {
		const auto plan = PlanBuriedCoupleRoute(train);
		return plan.has_value() && plan->reverse;
	}

	const auto head = GetTrainBuriedPosition(train->GetMovingFront());
	const auto tail = GetTrainBuriedPosition(train->GetMovingBack());
	if (!head.has_value() || !tail.has_value()) return false;
	std::vector<UndergroundRouteStep> route;
	if (train->current_order.IsType(OT_NOTHING) && train->GetNumOrders() == 0) {
		if (!IsBuriedBufferEnd(*head)) return false;
		const auto back = ReverseBuriedStep(*tail);
		FindUnassignedWorkshopRoute(train, back.tile, &back, route);
		return !route.empty();
	}
	if (PlanUndergroundExitFrom(train, head->tile, route, &*head) != INVALID_TILE) return false;
	const auto reversed = ReverseBuriedStep(*tail);
	return PlanUndergroundExitFrom(train, reversed.tile, route, &reversed) != INVALID_TILE;
}

static bool ExtendBuriedCoupleJourney(Train *train)
{
	if (train->cur_speed != 0 || train->reverse_distance != 0) return false;
	const auto plan = PlanBuriedCoupleRoute(train);
	if (!plan.has_value()) return false;
	const auto head = GetTrainBuriedPosition(train->GetMovingFront());
	if (!head.has_value()) return false;
	const auto pivot = [&]() -> std::optional<size_t> {
		const auto &claim = _underground_reservations.Claims().at(train->index);
		for (size_t i = claim.end; i != claim.first;) {
			--i;
			if (SameBuriedRouteStep(claim.route[i], *head)) return i;
		}
		return std::nullopt;
	}();
	if (!pivot.has_value()) return false;
	if (plan->reverse) {
		/* Drop an obsolete forward continuation so the stopped nose becomes
		 * the reversal boundary. Do not release a surface outlet here. */
		if (!IsBuriedPortal(*head)) _underground_reservations.TrimTo(train->index, *pivot);
		return false;
	}

	const auto cost = static_cast<uint32_t>(std::min<uint64_t>(plan->cost, UINT32_MAX));
	if (!ClaimBuriedCoupleTarget(train, plan->contact, cost)) return false;
	if (plan->surface_target) {
		/* The contact happens on the surface, but the claimed target still has
		 * to be reserved before the underground reservation is redirected. */
		_underground_reservations.CancelCoupleContact(train->index);
		if (_underground_reservations.RedirectAhead(train->index, *pivot, plan->suffix)) return true;
		_underground_reservations.CancelCoupleContact(train->index);
		return false;
	}
	if (plan->suffix.empty()) return _underground_reservations.TrimTo(train->index, *pivot);
	if (!_underground_reservations.AuthorizeCoupleContact(train->index, plan->contact->Primary()->index, plan->goal)) return false;
	if (_underground_reservations.RedirectAhead(train->index, *pivot, plan->suffix)) return true;
	_underground_reservations.CancelCoupleContact(train->index);
	return false;
}

/** Plan to the ordered facility, or to an outlet with a valid onward route. */
static std::vector<UndergroundRouteStep> FindBuriedContinuation(const Train *train, const UndergroundRouteStep &from,
		const std::function<bool(const UndergroundRouteStep &)> *allow_step = nullptr)
{
	std::vector<UndergroundRouteStep> route;
	const auto entrance = train->GetMovingFront()->tile;
	if (HasBuriedStationDestination(train)) {
		const auto target = GetBuriedRouteTarget(train);
		if (target.depot != DepotID::Invalid()) {
			FindBuriedFacilityRoute(train, entrance, target, &from, route, allow_step);
		} else {
			const auto *st = BaseStation::GetIfValid(target.station);
			if (st != nullptr && st->buried_level != INT16_MIN) FindBuriedFacilityRoute(train, entrance, target, &from, route, allow_step);
		}
	}
	if (!route.empty()) return route;
	/* Prefer an exit route that does not run through another train's
	 * reservation when the layout offers a free alternative (for example a
	 * passing loop around an occupied platform). Fall back to the ordinary
	 * search when every exit is blocked, so a following train can still
	 * approach its boundary and wait. */
	const std::function<bool(const UndergroundRouteStep &)> free_or_allowed = [train, allow_step](const UndergroundRouteStep &step) {
		return _underground_reservations.IsFreeFor(train->index, step) &&
				(allow_step == nullptr || (*allow_step)(step));
	};
	TileIndex exit = PlanUndergroundExitFrom(train, entrance, route, &from, nullptr, &free_or_allowed);
	if (exit == INVALID_TILE) exit = PlanUndergroundExitFrom(train, entrance, route, &from, nullptr, allow_step);
	if (exit != INVALID_TILE) {
		const auto level = static_cast<int16_t>(GetTileZ(exit));
		route.push_back({exit, DiagDirToDiagTrackdir(ReverseDiagDir(GetInclinedSlopeDirection(GetTileSlope(exit)))), level, level});
	}
	return route;
}

static bool HasOpposingBuriedReservation(const Train *train, std::span<const UndergroundRouteStep> route)
{
	return std::ranges::any_of(route, [train](const auto &step) {
		return _underground_reservations.HasOpposingReservation(train->index, step);
	});
}

static std::vector<UndergroundRouteStep> FindBuriedDetour(const Train *train, const UndergroundRouteStep &from)
{
	const std::function<bool(const UndergroundRouteStep &)> allow_step = [train](const auto &step) {
		return !_underground_reservations.HasOpposingReservation(train->index, step);
	};
	return FindBuriedContinuation(train, from, &allow_step);
}

/** Continue from the platform towards the next ordered underground facility. */
bool ExtendUndergroundStationJourney(Train *train)
{
	if (train->reverse_distance > 1) {
		const auto from = _underground_reservations.Claims().at(train->index).route.back();
		std::vector<UndergroundRouteStep> runout;
		SearchUnderground(from.tile, INVALID_TILE, &runout, train, StationID::Invalid(), &from, false, train->reverse_distance - 1);
		/* A short siding may have a few more usable pieces before its buffer. */
		if (runout.empty()) SearchUnderground(from.tile, INVALID_TILE, &runout, train, StationID::Invalid(), &from, false, 1);
		const bool appended = !runout.empty() && _underground_reservations.Append(train->index, runout);
		if (appended || train->tick_counter % 128 == 0) {
			const Train *primary = train->Primary();
			Debug(buried, 2, "unit={} company={} veh={} buried-reverse: runout at ({},{}) level={} remaining={} pieces={} appended={}",
					primary->unitnumber, primary->owner, primary->index, TileX(from.tile), TileY(from.tile), from.exit_level,
					train->reverse_distance, runout.size(), appended);
		}
		return appended;
	}
	if (train->current_order.IsType(OT_GOTO_COUPLE)) return ExtendBuriedCoupleJourney(train);
	if (train->current_order.IsType(OT_NOTHING) && train->GetNumOrders() == 0) {
		const auto from = _underground_reservations.Claims().at(train->index).route.back();
		std::vector<UndergroundRouteStep> home;
		FindUnassignedWorkshopRoute(train, from.tile, &from, home);
		return !home.empty() && _underground_reservations.Append(train->index, home);
	}
	const bool depot = train->current_order.IsType(OT_GOTO_DEPOT) && GetOrderedBuriedRailDepot(train->current_order) == nullptr;
	if (!depot && !HasBuriedStationDestination(train)) return false;
	const auto target = depot ? BuriedRouteTarget{} : GetBuriedRouteTarget(train);
	const auto *st = target.station != StationID::Invalid() ? BaseStation::GetIfValid(target.station) : nullptr;
	if (!depot && target.station != StationID::Invalid() && st == nullptr) return false;

	const auto from = _underground_reservations.Claims().at(train->index).route.back();
	const auto entrance = train->GetMovingFront()->tile;
	auto next = FindBuriedContinuation(train, from);
	if (next.empty()) SearchUnderground(entrance, INVALID_TILE, &next, train, StationID::Invalid(), &from, true);
	if (HasOpposingBuriedReservation(train, next)) {
		auto detour = FindBuriedDetour(train, from);
		if (!detour.empty() && _underground_reservations.Append(train->index, detour)) {
			const auto *primary = train->Primary();
			Debug(buried, 2, "unit={} company={} veh={} buried-rail: detour planned reason=opposing-reservation from={} level={} pieces={}",
					primary->unitnumber, primary->owner, primary->index, from.tile, from.exit_level, detour.size());
			return true;
		}
	}
	const bool appended = !next.empty() && _underground_reservations.Append(train->index, next);
	if (train->cur_speed == 0 && (appended || train->tick_counter % 128 == 0)) {
		const Train *primary = train->Primary();
		Debug(buried, 2, "unit={} company={} veh={} buried-rail: continuation order={} destination={} from=({},{}) level={} td={} pieces={} appended={}",
				primary->unitnumber, primary->owner, primary->index, static_cast<int>(train->current_order.GetType()), train->current_order.GetDestination(),
				TileX(from.tile), TileY(from.tile), from.exit_level, static_cast<int>(from.direction), next.size(), appended);
	}
	return appended;
}

/** Ticks between retries of a dropped suffix that cannot be planned yet, the
 * same cadence as a surface train retrying its reservation. */
static constexpr uint BURIED_SUFFIX_REPLAN_TICKS = 16;

/** Plan a continuation from the booked boundary after its unbooked suffix
 * was dropped, so the train does not wait at the boundary forever.
 * @param immediate Try at once instead of at the retry interval. */
bool ReplanBuriedSuffix(Train *train, bool immediate)
{
	if (train == nullptr) return false;
	const auto found = _underground_reservations.Claims().find(train->index);
	if (found == _underground_reservations.Claims().end()) return false;
	const auto &claim = found->second;
	/* Stations, waypoints, depots, reversing runouts, coupling and unassigned
	 * workshop trips all have their continuation planner. A consist in a
	 * transient order such as loading has no onward destination yet; it keeps
	 * its flag and is replanned once the order advances. */
	if (claim.end == 0 || claim.end != claim.route.size()) return false;
	const bool pending = claim.suffix_discarded;
	if (pending && !immediate && train->tick_counter % BURIED_SUFFIX_REPLAN_TICKS != 0) return false;
	if (ExtendUndergroundStationJourney(train)) return true;
	/* Nothing more to do for a consist that is about to reverse, or for an order without any planner. */
	if (!pending || train->reverse_distance > 0 || !train->current_order.IsBaseStationOrder()) return false;
	/* A station or waypoint on the surface: leave through the outlet with the best onward route. */
	const auto &current = _underground_reservations.Claims().at(train->index);
	const auto from = current.route.back();
	std::vector<UndergroundRouteStep> route;
	const auto exit = PlanUndergroundExitFrom(train, train->GetMovingFront()->tile, route, &from, nullptr, nullptr, false, true);
	if (exit == INVALID_TILE) return false;
	if (route.empty() || route.back().tile != exit) {
		const auto level = static_cast<int16_t>(GetTileZ(exit));
		route.push_back({exit, DiagDirToDiagTrackdir(ReverseDiagDir(GetInclinedSlopeDirection(GetTileSlope(exit)))), level, level});
	}
	return _underground_reservations.Append(train->index, route);
}

bool UndergroundRouteStep::MatchesPosition(TileIndex physical_tile, int pixel_z) const
{
	const auto [low, high] = std::minmax(this->entry_level, this->exit_level);
	return this->tile == physical_tile && pixel_z >= low * int(TILE_HEIGHT) && pixel_z <= high * int(TILE_HEIGHT);
}

bool UndergroundRouteStep::Continues(const UndergroundRouteStep &previous) const
{
	const auto exit = TrackdirToExitdir(previous.direction);
	return this->entry_level == previous.exit_level && DistanceManhattan(previous.tile, this->tile) == 1 &&
			TileAddByDiagDir(previous.tile, exit) == this->tile && (DiagdirReachesTrackdirs(exit) & TrackdirToTrackdirBits(this->direction));
}

/** Compare directed route pieces using native PBS overlap rules on the same height. */
bool UndergroundRouteStep::ConflictsWith(const UndergroundRouteStep &other) const
{
	if (tile != other.tile) return false;
	const auto [low, high] = std::minmax(entry_level, exit_level);
	const auto [other_low, other_high] = std::minmax(other.entry_level, other.exit_level);
	if (high < other_low || other_high < low) return false;
	return TrackOverlapsTracks(TrackToTrackBits(TrackdirToTrack(direction)), TrackdirToTrack(other.direction));
}

/** A surface track may only enter a mouth from its open side. */
bool IsTrainOnBuriedRail(const Train *part)
{
	if (!part->vehstatus.Test(VehState::Hidden) || part->IsVirtualOrCarried() ||
			!(part->track & TRACK_BIT_MASK) || (part->track & TRACK_BIT_WORMHOLE)) return false;
	return part->flags.Test(VehicleRailFlag::OnBuriedTrack) || _unfinished_portals.contains(part->tile) ||
			_underground_reservations.Claims().contains(part->Primary()->index);
}

bool IsTrainInsideRailTunnel(const Train *part)
{
	return IsTrainOnBuriedRail(part) || (part->vehstatus.Test(VehState::Hidden) && !part->IsVirtualOrCarried() &&
			part->track == TRACK_BIT_WORMHOLE && IsTunnelTile(part->tile));
}

bool IsTrainInUndergroundLayer(const Train *part)
{
	return part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) || IsTrainOnBuriedRail(part);
}

int GetUndergroundDisplayLevel(int pixel_height)
{
	return static_cast<int>(std::floor(double(pixel_height) / TILE_HEIGHT + 0.5));
}

TileIndex GetUndergroundApproach(TileIndex from, Trackdir direction)
{
	if (_unfinished_portals.empty()) return INVALID_TILE;
	const auto into = TrackdirToExitdir(direction);
	/* A depot is connected only at its door. A reservation ending at
	 * the back wall cannot continue into an adjacent underground portal. */
	if (IsValidTile(from) && IsRailDepotTile(from) && GetRailDepotDirection(from) != into) return INVALID_TILE;
	const TileIndex mouth = AddTileIndexDiffCWrap(from, TileIndexDiffCByDiagDir(into));
	return _unfinished_portals.contains(mouth) && GetInclinedSlopeDirection(GetTileSlope(mouth)) == into ? mouth : INVALID_TILE;
}

TileIndex GetReservedUndergroundExit(TileIndex from, Trackdir direction, const Train *owner, uint &length)
{
	if (_underground_reservations.Claims().empty()) return INVALID_TILE;
	const auto mouth = GetUndergroundApproach(from, direction);
	if (mouth == INVALID_TILE) return INVALID_TILE;
	for (const auto &[id, claim] : _underground_reservations.Claims()) {
		if (owner != nullptr && owner->Primary()->index != id) continue;
		if (claim.joined_exit == INVALID_TILE) continue;
		const auto &route = claim.route;
		const auto end = route.begin() + claim.end;
		auto entry = route.begin() + claim.first;
		while (entry != end) {
			entry = std::find_if(entry, end, [](const auto &step) {
				return IsBuriedPortal(step) && !IsBuriedPortalExit(step);
			});
			if (entry == end) break;
			const auto exit = std::find_if(std::next(entry), end, IsBuriedPortalExit);
			if (exit == end) break;
			if (claim.HasJoinedExit(exit->tile) && entry->tile == mouth && TrackdirToExitdir(entry->direction) == TrackdirToExitdir(direction)) {
				length = static_cast<uint>(exit - entry + 1);
				return exit->tile;
			}
			if (owner == nullptr && claim.HasJoinedExit(exit->tile) && exit->tile == mouth && ReverseTrackdir(exit->direction) == direction) {
				length = static_cast<uint>(exit - entry + 1);
				return entry->tile;
			}
			entry = std::next(exit);
		}
	}
	return INVALID_TILE;
}

static const Depot *FindShelteredBuriedRailDepot(const Train &part, const BuriedTrack **result_rail = nullptr)
{
	if (!part.flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) || part.track != TRACK_BIT_DEPOT ||
			!part.vehstatus.Test(VehState::Hidden) || part.z_pos % int(TILE_HEIGHT) != 0) return nullptr;
	const int level = part.z_pos / int(TILE_HEIGHT);
	if (level <= INT16_MIN || level > INT16_MAX || TileVirtXY(part.x_pos, part.y_pos) != part.tile ||
			(part.x_pos & TILE_UNIT_MASK) != TILE_SIZE / 2 || (part.y_pos & TILE_UNIT_MASK) != TILE_SIZE / 2) return nullptr;
	const auto level16 = static_cast<int16_t>(level);
	const auto it = _buried_tracks.find({level16, part.tile});
	if (it == _buried_tracks.end()) return nullptr;
	const auto &rail = it->second;
	if (!rail.IsDepot() || rail.depot_facing >= DiagDirection::End || rail.portal_mouth || rail.uphill != DiagDirection::Invalid ||
			rail.bits != TrackToTrackBits(DiagDirToDiagTrack(rail.depot_facing))) return nullptr;
	const auto *depot = Depot::GetIfValid(DepotID{rail.depot});
	if (depot == nullptr || !depot->IsBuried() || depot->xy != part.tile || depot->buried_level != level16) return nullptr;
	if (result_rail != nullptr) *result_rail = &rail;
	return depot;
}

/** Check the saved topology of a sheltered buried rail vehicle, ignoring infrastructure usage policy. */
bool IsShelteredBuriedRailDepotStateValid(const Train &part)
{
	return FindShelteredBuriedRailDepot(part) != nullptr;
}

const Depot *GetShelteredBuriedRailDepot(const Train &part)
{
	const BuriedTrack *rail = nullptr;
	const auto *depot = FindShelteredBuriedRailDepot(part, &rail);
	if (depot == nullptr || !IsInfraUsageAllowed(VehicleType::Train, part.owner, Owner{rail->owner})) return nullptr;
	return depot;
}

DiagDirection Train::GetDepotFacing() const
{
	if (this->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
		const auto *depot = GetShelteredBuriedRailDepot(*this);
		if (depot == nullptr) return DiagDirection::Invalid;
		return _buried_tracks.at({depot->buried_level, this->tile}).depot_facing;
	}
	return GetRailDepotDirection(this->tile);
}

RailType Train::GetUndergroundRunningRailType() const
{
	if (this->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
		const auto *depot = GetShelteredBuriedRailDepot(*this);
		if (depot == nullptr) return INVALID_RAILTYPE;
		return GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(_buried_tracks.at({depot->buried_level, this->tile}).label));
	}
	if (IsTrainOnBuriedRail(this)) {
		const auto segment = FindBuriedTile(GetUndergroundDisplayLevel(this->z_pos), TileVirtXY(this->x_pos, this->y_pos));
		if (segment != _buried_tracks.end()) return GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(segment->second.label));
		const auto portal = _unfinished_portals.find(this->tile);
		if (portal != _unfinished_portals.end()) return GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(portal->second));
	}
	return GetRailTypeByTrackBit(this->tile, this->track);
}

bool CanUseUndergroundEntrance(const Train *train, TileIndex entrance)
{
	const auto found = _unfinished_portals.find(entrance);
	if (found == _unfinished_portals.end() || !IsInfraTileUsageAllowed(VehicleType::Train, train->owner, entrance)) return false;
	const auto rt = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(found->second));
	return rt != INVALID_RAILTYPE && train->GetIndirectCompatibleRailTypes().Test(rt);
}

void AddUndergroundPortalSteps(std::vector<UndergroundRouteStep> &route, TileIndex entrance, TileIndex exit)
{
	const auto in = static_cast<int16_t>(GetTileZ(entrance));
	const auto out = static_cast<int16_t>(GetTileZ(exit));
	const auto inward = GetInclinedSlopeDirection(GetTileSlope(entrance));
	const auto outward = ReverseDiagDir(GetInclinedSlopeDirection(GetTileSlope(exit)));
	route.insert(route.begin(), {entrance, DiagDirToDiagTrackdir(inward), in, in});
	route.push_back({exit, DiagDirToDiagTrackdir(outward), out, out});
}

bool UndergroundRouteVisits(TileIndex entrance, TileIndex exit, uint16_t id, const Train *train)
{
	std::vector<UndergroundRouteStep> route;
	FindUndergroundConnections(entrance, exit, &route, train);
	return std::ranges::any_of(route, [id](const UndergroundRouteStep &step) {
		const auto rail = _buried_tracks.find({step.entry_level, step.tile});
		return rail != _buried_tracks.end() && rail->second.facility == id;
	});
}

bool BuriedRailRouteVisitsDepot(TileIndex entrance, TileIndex exit, DepotID depot, const Train *train)
{
	std::vector<UndergroundRouteStep> route;
	FindUndergroundConnections(entrance, exit, &route, train);
	return std::ranges::any_of(route, [depot](const UndergroundRouteStep &step) {
		const auto rail = _buried_tracks.find({step.entry_level, step.tile});
		return rail != _buried_tracks.end() && rail->second.depot == depot.base();
	});
}

/** A via point before a turnout must not commit the consist to a branch
 * which misses its next underground stop. Keep all alternatives when the
 * next order requires leaving and re-entering the underground network. */
std::vector<TileIndex> PreferredUndergroundExits(const Train *train, TileIndex entrance, const UndergroundConnections &network)
{
	std::vector<TileIndex> preferred;
	if (!train->current_order.IsBaseStationOrder() || train->GetNumOrders() < 2 || network.exits.size() < 2) return preferred;
	const auto first = train->current_order.GetDestination().ToStationID();
	const auto *st = BaseStation::GetIfValid(first);
	if (st == nullptr || st->buried_level == INT16_MIN) return preferred;
	const Order *next = train->GetOrder((train->cur_real_order_index + 1) % train->GetNumOrders());
	if (next == nullptr || !next->IsBaseStationOrder()) return preferred;
	const auto second = next->GetDestination().ToStationID();
	const auto *onward = BaseStation::GetIfValid(second);
	if (onward == nullptr || onward->buried_level == INT16_MIN || first == second) return preferred;
	for (const auto &[exit, distance] : network.exits) {
		std::vector<UndergroundRouteStep> route;
		FindUndergroundConnections(entrance, exit, &route, train);
		bool passed = false;
		for (const auto &step : route) {
			const auto rail = _buried_tracks.find({step.entry_level, step.tile});
			if (rail == _buried_tracks.end()) continue;
			if (rail->second.facility == first.base()) passed = true;
			if (passed && rail->second.facility == second.base()) { preferred.push_back(exit); break; }
		}
	}
	return preferred;
}

/** Compare the actual onward station routes from the reachable portals. This is a read-only search. */
static TileIndex PlanUndergroundExitFrom(const Train *train, TileIndex entrance, std::vector<UndergroundRouteStep> &route,
		const UndergroundRouteStep *from, int64_t *total_cost, const std::function<bool(const UndergroundRouteStep &)> *allow_step,
		bool force_route, bool surface_orders, StationID station_override)
{
	route.clear();
	const auto portal = from == nullptr ? _unfinished_portals.find(entrance) :
			IsBuriedPortal(*from) ? _unfinished_portals.find(from->tile) : _unfinished_portals.end();
	const bool depot = train->current_order.IsType(OT_GOTO_DEPOT) && GetOrderedBuriedRailDepot(train->current_order) == nullptr;
	const bool unordered = train->current_order.IsType(OT_NOTHING) && train->GetNumOrders() == 0 &&
			from != nullptr && GetBuriedRailDepot(from->tile, from->entry_level) != nullptr;
	const bool override_valid = station_override != StationID::Invalid();
	/* A station or waypoint on the surface has no underground facility to aim at;
	 * it only needs the outlet with the best onward route when asked for one. */
	if (!unordered && !depot && !override_valid && !HasBuriedStationDestination(train) &&
			!(surface_orders && train->current_order.IsBaseStationOrder())) return INVALID_TILE;
	uint32_t label;
	if (portal != _unfinished_portals.end()) {
		if (!IsInfraTileUsageAllowed(VehicleType::Train, train->owner, portal->first)) return INVALID_TILE;
		label = portal->second;
	} else {
		if (from == nullptr) return INVALID_TILE;
		const auto rail = FindBuriedTile(std::min(from->entry_level, from->exit_level), from->tile);
		if (rail == _buried_tracks.end() || !IsInfraUsageAllowed(VehicleType::Train, train->owner, Owner{rail->second.owner})) return INVALID_TILE;
		label = rail->second.label;
	}
	const RailType rt = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(label));
	const RailTypes compatible = train->GetIndirectCompatibleRailTypes();
	if (rt == INVALID_RAILTYPE || !compatible.Test(rt)) return INVALID_TILE;
	const auto network = SearchUnderground(entrance, INVALID_TILE, nullptr, train, StationID::Invalid(), from, false, 0,
			false, nullptr, nullptr, {}, nullptr, allow_step);
	TileIndex best = INVALID_TILE;
	int64_t best_cost = INT64_MAX;
	const auto preferred = from == nullptr && !override_valid ? PreferredUndergroundExits(train, entrance, network) : std::vector<TileIndex>{};
	const auto target = depot ? BuriedRouteTarget{} : override_valid ? BuriedRouteTarget{station_override, DepotID::Invalid()} : GetBuriedRouteTarget(train);
	for (const auto &[exit, distance] : network.exits) {
		if (!preferred.empty() && std::ranges::find(preferred, exit) == preferred.end()) continue;
		const auto outward = ReverseDiagDir(GetInclinedSlopeDirection(GetTileSlope(exit)));
		const auto next = AddTileIndexDiffCWrap(exit, TileIndexDiffCByDiagDir(outward));
		if (!IsValidTile(next) || !IsInfraTileUsageAllowed(VehicleType::Train, train->owner, next)) continue;
		const auto tracks = GetTileTrackdirBits(next, TransportType::Rail, 0) & DiagdirReachesTrackdirs(outward);
		if (!tracks) continue;
		const auto surface_type = GetTileRailTypeByEntryDir(next, outward);
		if (surface_type == INVALID_RAILTYPE || !compatible.Test(surface_type)) continue;
		/* An empty order list has no onward YAPF target. Rank usable outlets
		 * by underground cost and leave authorisation to the usual PBS checks. */
		if (unordered) {
			const int64_t cost = int64_t(distance) * YAPF_TILE_LENGTH + static_cast<int64_t>(network.exit_penalty.at(exit));
			if (cost < best_cost || (cost == best_cost && exit < best)) {
				best_cost = cost;
				best = exit;
			}
			continue;
		}
		const auto *st = target.station != StationID::Invalid() ? BaseStation::GetIfValid(target.station) : nullptr;
		if (!override_valid && from == nullptr && st != nullptr && st->buried_level != INT16_MIN &&
				UndergroundRouteVisits(entrance, exit, target.station.base(), train)) {
			const int64_t cost = int64_t(distance) * YAPF_TILE_LENGTH + static_cast<int64_t>(network.exit_penalty.at(exit));
			if (cost < best_cost) { best = exit; best_cost = cost; }
			continue;
		}
		for (auto direction : SetTrackdirBitIterator(static_cast<TrackdirBits>(tracks))) {
			const auto onward = override_valid ?
					YapfTrainPlanRoute(train, next, direction, std::max(1u, _settings_game.pf.yapf.max_search_nodes), {}, INVALID_TILE,
							INVALID_TRACKDIR, 16384, std::nullopt, {}, station_override) :
					YapfTrainPlanRoute(train, next, direction, std::max(1u, _settings_game.pf.yapf.max_search_nodes));
			/* A legal turnaround beyond the outlet can reach the order without
			 * having a single forward path to export. Only its native cost is
			 * needed to choose this outlet. PBS still books the actual tracks. */
			if ((!onward.complete && onward.reason != YapfRailRouteReason::UnsupportedReverse) || onward.destination_cost < 0) continue;
			const int64_t cost = int64_t(distance) * YAPF_TILE_LENGTH + static_cast<int64_t>(network.exit_penalty.at(exit)) + onward.destination_cost;
			if (cost < best_cost) {
				best_cost = cost;
				best = exit;
			}
		}
	}
	if (total_cost != nullptr) *total_cost = best_cost;
	if (best != INVALID_TILE && (total_cost == nullptr || force_route)) {
		SearchUnderground(entrance, best, &route, train, StationID::Invalid(), from, false, 0, false,
				nullptr, nullptr, {}, nullptr, allow_step);
	}
	return best;
}

/** Only send an unassigned consist to a buffer when it fits outside the
 * depot and a legal return exists. A red signal is never a buffer. */
static std::vector<UndergroundRouteStep> PlanBuriedBufferRun(const Train &train, const UndergroundRouteStep &start)
{
	std::optional<UndergroundRouteStep> goal;
	const std::function<bool(const UndergroundRouteStep &)> visit = [&](const auto &step) {
		if (!IsBuriedBufferEnd(step)) return true;
		goal = step;
		return false;
	};
	const std::function<bool(const UndergroundRouteStep &)> plain = [](const auto &step) {
		const auto rail = FindBuriedTile(std::min(step.entry_level, step.exit_level), step.tile);
		return rail != _buried_tracks.end() && !rail->second.HasFacility() && rail->second.one_way == 0;
	};
	SearchUnderground(start.tile, INVALID_TILE, nullptr, &train, StationID::Invalid(), &start, false, 0, false,
			&visit, nullptr, {}, nullptr, &plain);
	if (!goal) return {};
	std::vector<UndergroundRouteStep> run;
	SearchUnderground(start.tile, INVALID_TILE, &run, &train, StationID::Invalid(), &start, false, 0, false,
			nullptr, &*goal, {}, nullptr, &plain);
	uint length = 0;
	for (const auto &step : run) length += IsDiagonalTrackdir(step.direction) ? TILE_SIZE : TILE_SIZE / 2;
	if (length < train.gcache.cached_total_length + TILE_SIZE) return {};
	const auto back = ReverseBuriedStep(*goal);
	std::vector<UndergroundRouteStep> home;
	FindUnassignedWorkshopRoute(&train, back.tile, &back, home);
	if (home.empty() || home.back().tile != start.tile || home.back().entry_level != start.entry_level) return {};
	return run;
}

/** Preview departure from the physical underground workshop, without reserving
 * track or dispatching the train. A surface continuation ends at its actual
 * mouth so the caller can book native PBS before authorising departure. */
std::vector<UndergroundRouteStep> PlanBuriedRailDepotDeparture(const Train &train, TileIndex tile, int16_t level, uint64_t *cost)
{
	if (cost != nullptr) *cost = UINT64_MAX;
	const Depot *depot = FindBuriedRailDepot(tile, level);
	if (depot == nullptr) return {};

	const auto &rail = _buried_tracks.at({level, tile});
	const auto opening = rail.depot_facing;
	if (opening >= DiagDirection::End || rail.uphill != DiagDirection::Invalid || rail.portal_mouth ||
			rail.depot != depot->index.base() || !IsInfraUsageAllowed(VehicleType::Train, train.owner, Owner{rail.owner})) return {};

	if (rail.bits != TrackToTrackBits(DiagDirToDiagTrack(opening))) return {};
	const RailType type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail.label));
	if (type == INVALID_RAILTYPE || !train.GetIndirectCompatibleRailTypes().Test(type)) return {};

	const UndergroundRouteStep start{tile, DiagDirToDiagTrackdir(opening), level, level};
	if (IsBuriedPortal(start) || !EvaluateUndergroundPathSignal(rail, start.direction, &train, {})) return {};
	std::vector<UndergroundRouteStep> route;
	uint64_t estimated_cost = 0;
	const bool couple_target = train.current_order.IsType(OT_GOTO_COUPLE) &&
			(IsCoupleTargetBuried(&train) || train.current_order.HasCoupleCheckPoint());
	if (train.current_order.IsType(OT_NOTHING) && train.GetNumOrders() == 0) {
		FindUnassignedWorkshopRoute(&train, tile, &start, route);
		estimated_cost = uint64_t(route.size()) * YAPF_TILE_LENGTH;
	} else if (train.current_order.IsBaseStationOrder() || GetOrderedBuriedRailDepot(train.current_order) != nullptr ||
			couple_target) {
		const auto target = GetBuriedRouteTarget(&train);
		if (target.depot != DepotID::Invalid()) {
			FindBuriedFacilityRoute(&train, tile, target, &start, route);
			estimated_cost = uint64_t(route.size()) * YAPF_TILE_LENGTH;
		} else {
			const auto *station = BaseStation::GetIfValid(target.station);
			if (station != nullptr && station->buried_level != INT16_MIN) {
				FindBuriedFacilityRoute(&train, tile, target, &start, route);
				estimated_cost = uint64_t(route.size()) * YAPF_TILE_LENGTH;
			}
		}
	}
	if (route.empty()) {
		/* An outlet behind the back of another depot is not a through path. */
		const std::function<bool(const UndergroundRouteStep &)> outside_depots = [](const UndergroundRouteStep &step) {
			return FindBuriedRailDepot(step.tile, step.entry_level) == nullptr;
		};
		int64_t exit_cost = INT64_MAX;
		const TileIndex mouth = PlanUndergroundExitFrom(&train, tile, route, &start, &exit_cost,
				train.current_order.IsType(OT_NOTHING) ? &outside_depots : nullptr, true);
		if (mouth == INVALID_TILE) {
			if (!train.current_order.IsType(OT_NOTHING) || train.GetNumOrders() != 0) return {};
			route = PlanBuriedBufferRun(train, start);
			if (route.empty()) return {};
			estimated_cost = uint64_t(route.size()) * YAPF_TILE_LENGTH;
		} else {
			const auto outward = ReverseDiagDir(GetInclinedSlopeDirection(GetTileSlope(mouth)));
			const auto mouth_level = static_cast<int16_t>(GetTileZ(mouth));
			route.push_back({mouth, DiagDirToDiagTrackdir(outward), mouth_level, mouth_level});
			estimated_cost = exit_cost >= 0 ? uint64_t(exit_cost) : uint64_t(route.size()) * YAPF_TILE_LENGTH;
		}
	}
	route.insert(route.begin(), start);
	if (std::adjacent_find(route.begin(), route.end(), [](const auto &a, const auto &b) { return !b.Continues(a); }) != route.end()) return {};
	if (cost != nullptr) *cost = estimated_cost + YAPF_TILE_LENGTH;
	return route;
}

/** Retry a denied signal or a held opposing route without replacing a booked piece. */
bool ReplanBlockedUndergroundSignal(const Train *train)
{
	const auto &claim = _underground_reservations.Claims().at(train->index);
	if (claim.end >= claim.route.size()) return false;
	const auto pending = std::span(claim.route).subspan(claim.end);
	const bool can_detour = train->cur_speed == 0 && (HasBuriedStationDestination(train) || train->current_order.IsType(OT_GOTO_DEPOT));
	const bool opposing = can_detour && HasOpposingBuriedReservation(train, pending);
	const bool wrong_way = can_detour && std::ranges::any_of(pending, IsWrongWayBuriedSignal);
	/* A platform held by another train is not an opposing route, so it never
	 * triggered a replan before. The station search now prices occupied
	 * platforms, so running it again can pick a free one. */
	const auto target = GetBuriedRouteTarget(train);
	const bool occupied = can_detour && (target.depot != DepotID::Invalid() || BaseStation::GetIfValid(target.station) != nullptr) &&
			std::ranges::any_of(pending, [train](const auto &step) {
				return !_underground_reservations.IsFreeFor(train->index, step) &&
						!_underground_reservations.IsCoupleContactGoal(train->index, step);
			});
	if (!opposing && !wrong_way && !occupied) {
		const auto &blocked = claim.route[claim.end];
		const auto rail = FindBuriedTile(std::min(blocked.entry_level, blocked.exit_level), blocked.tile);
		if (rail == _buried_tracks.end() || !HasBit(rail->second.signals, blocked.direction)) return false;
		const auto *program = GetBuriedSignalProgram(rail->second, TrackdirToTrack(blocked.direction));
		if (program == nullptr) return false;
		TraceRestrictProgramInput input(blocked.tile, blocked.direction, &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
		input.buried_signal_owner = static_cast<Owner>(rail->second.owner);
		input.buried_signal_level = rail->second.level;
		TraceRestrictProgramResult result;
		program->Execute(train, input, result);
		/* A wait or a same-direction reservation still uses the normal PBS retry. */
		if (!(result.flags & TRPRF_DENY)) return false;
	}

	const auto from = claim.route[claim.end - 1];
	const auto route = opposing ? FindBuriedDetour(train, from) : FindBuriedContinuation(train, from);
	if (route.empty() || !_underground_reservations.TryReplaceUnreservedSuffixAndExtend(train->index, route)) return false;
	const auto *primary = train->Primary();
	const char *reason = wrong_way ? "wrong-way-signal" : opposing ? "opposing-reservation" : occupied ? "occupied-platform" : "signal-denied";
	Debug(buried, 2, "unit={} company={} veh={} buried-rail: detour reserved reason={} from={} level={} pieces={}",
			primary->unitnumber, primary->owner, primary->index, reason, from.tile, from.exit_level, route.size());
	return true;
}

TileIndex PlanUndergroundExit(const Train *train, TileIndex entrance, std::vector<UndergroundRouteStep> &route)
{
	return PlanUndergroundExitFrom(train, entrance, route, nullptr);
}

bool BuriedEntranceHasSurfaceExitRoute(const Train *train, TileIndex entrance)
{
	if (train == nullptr || !_unfinished_portals.contains(entrance)) return true;
	const auto &portal = _unfinished_portals.at(entrance);
	if (!IsInfraTileUsageAllowed(VehicleType::Train, train->owner, entrance)) return true;
	const RailType rt = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(portal));
	const RailTypes compatible = train->GetIndirectCompatibleRailTypes();
	if (rt == INVALID_RAILTYPE || !compatible.Test(rt)) return true;
	const auto network = SearchUnderground(entrance, INVALID_TILE, nullptr, train, StationID::Invalid());
	/* An empty or signal-restricted network is not proof of a missing route. */
	if (network.exits.empty()) return true;
	bool unknown = false;
	for (const auto &[exit, distance] : network.exits) {
		(void)distance;
		const auto outward = ReverseDiagDir(GetInclinedSlopeDirection(GetTileSlope(exit)));
		const auto next = AddTileIndexDiffCWrap(exit, TileIndexDiffCByDiagDir(outward));
		if (!IsValidTile(next) || !IsInfraTileUsageAllowed(VehicleType::Train, train->owner, next)) {
			unknown = true;
			continue;
		}
		const auto tracks = GetTileTrackdirBits(next, TransportType::Rail, 0) & DiagdirReachesTrackdirs(outward);
		if (!tracks) continue;
		const auto surface_type = GetTileRailTypeByEntryDir(next, outward);
		if (surface_type == INVALID_RAILTYPE || !compatible.Test(surface_type)) {
			unknown = true;
			continue;
		}
		for (Trackdir next_td : SetTrackdirBitIterator(tracks)) {
			const auto onward = YapfTrainPlanRouteForReachability(train, next, next_td, std::max(1u, _settings_game.pf.yapf.max_search_nodes));
			if (onward.destination_cost >= 0 && (onward.complete || onward.reason == YapfRailRouteReason::UnsupportedReverse)) return true;
			if (onward.reason != YapfRailRouteReason::NoPath) unknown = true;
		}
	}
	return unknown;
}

/** Resolve the visible surface for conversion just as the cut viewport does. INT16_MIN is ground view. */
bool IsSurfaceTileVisibleAtLevel(TileIndex tile, int level)
{
	if (level == INT16_MIN || GetTileMaxZ(tile) <= level) return true;
	if (GetTileZ(tile) != level) return false;
	return IsTunnelTile(tile) || (IsTileType(tile, TileType::Object) &&
			(_unfinished_portals.contains(tile) || _unfinished_road_portals.contains(tile)));
}

void NotifyBuriedTrackLayoutChange()
{
	InvalidateBuriedSignalBlocks();
	YapfNotifyTrackLayoutChange(INVALID_TILE, INVALID_TRACK);
	AutoYieldTrackLayoutChanged();
}

/**
 * Are we allowed to remove the tunnel or bridge at \a tile?
 * @param tile End point of the tunnel or bridge.
 * @return A succeeded command if the tunnel or bridge may be removed, a failed command otherwise.
 */
static inline CommandCost CheckAllowRemoveTunnelBridge(TileIndex tile)
{
	/* Floods can remove anything as well as the scenario editor */
	if (_current_company == OWNER_WATER || _game_mode == GameMode::Editor) return CommandCost();

	switch (GetTunnelBridgeTransportType(tile)) {
		case TransportType::Road: {
			RoadType road_rt = GetRoadTypeRoad(tile);
			RoadType tram_rt = GetRoadTypeTram(tile);
			Owner road_owner = _current_company;
			Owner tram_owner = _current_company;

			if (road_rt != INVALID_ROADTYPE) road_owner = GetRoadOwner(tile, RoadTramType::Road);
			if (tram_rt != INVALID_ROADTYPE) tram_owner = GetRoadOwner(tile, RoadTramType::Tram);

			/* We can remove unowned road and if the town allows it */
			if (road_owner == OWNER_TOWN && _current_company != OWNER_TOWN && !(_settings_game.construction.extra_dynamite || _cheats.magic_bulldozer.value)) {
				/* Town does not allow */
				return CheckTileOwnership(tile);
			}
			if (road_owner == OWNER_NONE || road_owner == OWNER_TOWN) road_owner = _current_company;
			if (tram_owner == OWNER_NONE) tram_owner = _current_company;

			CommandCost ret = CheckOwnership(road_owner, tile);
			if (ret.Succeeded()) ret = CheckOwnership(tram_owner, tile);
			return ret;
		}

		case TransportType::Rail:
			return CheckOwnership(GetTileOwner(tile));

		case TransportType::Water: {
			/* Always allow to remove aqueducts without owner. */
			Owner aqueduct_owner = GetTileOwner(tile);
			if (aqueduct_owner == OWNER_NONE) aqueduct_owner = _current_company;
			return CheckOwnership(aqueduct_owner);
		}

		default: NOT_REACHED();
	}
}

/**
 * Remove a tunnel from the game, update town rating, etc.
 * @param tile Tile containing one of the endpoints of the tunnel.
 * @param flags Command flags.
 * @return Succeeded or failed command.
 */
TileIndex FindLaidTunnelAt(TileIndex tile, int level)
{
	for (const auto *t : Tunnel::Iterate()) {
		const auto i = t->route_positions.find(tile);
		if (i == t->route_positions.end()) continue;
		const int z = t->route_levels.empty() ? t->height : std::min(t->route_levels[i->second], t->route_levels[i->second + 1]);
		if (level == z && GetTunnelBridgeTransportType(t->tile_n) == TransportType::Rail) return t->tile_n;
	}
	return INVALID_TILE;
}

static CommandCost DoClearTunnel(TileIndex tile, DoCommandFlags flags)
{
	CommandCost ret = CheckAllowRemoveTunnelBridge(tile);
	if (ret.Failed()) return ret;

	const Axis axis = DiagDirToAxis(GetTunnelBridgeDirection(tile));
	TileIndex endtile = GetOtherTunnelEnd(tile);

	ret = TunnelBridgeIsFree(tile, endtile);
	if (ret.Failed()) return ret;

	_build_tunnel_endtile = endtile;

	Town *t = nullptr;
	if (IsTileOwner(tile, OWNER_TOWN) && _game_mode != GameMode::Editor) {
		t = ClosestTownFromTile(tile, UINT_MAX); // town penalty rating

		/* Check if you are allowed to remove the tunnel owned by a town
		 * Removal depends on difficulty settings */
		ret = CheckforTownRating(flags, t, TownRatingCheckType::TunnelBridgeRemove);
		if (ret.Failed()) return ret;
	}

	if (GetTunnelBridgeTransportType(tile) == TransportType::Rail && _settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
		DiagDirection dir = GetTunnelBridgeDirection(tile);
		Track track = DiagDirToDiagTrack(dir);
		if (HasTunnelReservation(tile)) {
			CommandCost ret = CheckTrainReservationPreventsTrackModification(tile, track);
			if (ret.Failed()) return ret;
		}
		if (HasTunnelReservation(endtile)) {
			ret = CheckTrainReservationPreventsTrackModification(endtile, track);
			if (ret.Failed()) return ret;
		}
	}

	/* checks if the owner is town then decrease town rating by RATING_TUNNEL_BRIDGE_DOWN_STEP until
	 * you have a "Poor" (0) town rating */
	if (IsTileOwner(tile, OWNER_TOWN) && _game_mode != GameMode::Editor) {
		ChangeTownRating(t, RATING_TUNNEL_BRIDGE_DOWN_STEP, RATING_TUNNEL_BRIDGE_MINIMUM, flags);
	}

	const bool is_chunnel = Tunnel::GetByTile(tile)->is_chunnel;

	Money base_cost = TunnelBridgeClearCost(tile, Price::ClearTunnel);
	uint len = GetTunnelBridgeLength(tile, endtile) + 2; // Don't forget the end tiles.

	if (flags.Test(DoCommandFlag::Execute)) {
		if (GetTunnelBridgeTransportType(tile) == TransportType::Rail) {
			/* We first need to request values before calling DoClearSquare */
			DiagDirection dir = GetTunnelBridgeDirection(tile);
			Track track = DiagDirToDiagTrack(dir);
			Owner owner = GetTileOwner(tile);

			std::vector<Train *> vehicles_affected;
			auto check_tile = [&](TileIndex t) {
				if (HasTunnelReservation(t)) {
					Train *v = GetTrainForReservation(t, track);
					if (v != nullptr) {
						FreeTrainTrackReservation(v);
						vehicles_affected.push_back(v);
					}
				}
			};
			check_tile(tile);
			check_tile(endtile);

			if (Company::IsValidID(owner)) {
				Company *c = Company::Get(owner);
				c->infrastructure.rail[GetRailType(tile)] -= len * TUNNELBRIDGE_TRACKBIT_FACTOR;
				if (IsTunnelBridgeWithSignalSimulation(tile)) { // handle tunnel/bridge signals.
					c->infrastructure.signal -= GetTunnelBridgeSignalSimulationSignalCount(tile, endtile);
					TraceRestrictNotifySignalRemoval(tile, track);
					TraceRestrictNotifySignalRemoval(endtile, track);
				}
				DirtyCompanyInfrastructureWindows(owner);
			}

			delete Tunnel::GetByTile(tile);

			DoClearSquare(tile);
			DoClearSquare(endtile);

			/* cannot use DiagDirection::Invalid for signal update because the tunnel doesn't exist anymore */
			AddSideToSignalBuffer(tile,    ReverseDiagDir(dir), owner);
			AddSideToSignalBuffer(endtile, dir,                 owner);

			YapfNotifyTrackLayoutChange(tile,    track);
			YapfNotifyTrackLayoutChange(endtile, track);
			FlushAutoYieldAreaUpdates();

			for (Train *v : vehicles_affected) {
				TryPathReserve(v);
			}
		} else {
			/* A full diagonal road tile has two road bits. */
			UpdateCompanyRoadInfrastructure(GetRoadTypeRoad(tile), GetRoadOwner(tile, RoadTramType::Road), -(int)(len * 2 * TUNNELBRIDGE_TRACKBIT_FACTOR));
			UpdateCompanyRoadInfrastructure(GetRoadTypeTram(tile), GetRoadOwner(tile, RoadTramType::Tram), -(int)(len * 2 * TUNNELBRIDGE_TRACKBIT_FACTOR));
			if (RoadLayoutChangeNotificationEnabled(false)) {
				NotifyRoadLayoutChangedIfSimpleTunnelBridgeNonLeaf(tile, endtile, GetTunnelBridgeDirection(tile), RoadTramType::Road);
				NotifyRoadLayoutChangedIfSimpleTunnelBridgeNonLeaf(tile, endtile, GetTunnelBridgeDirection(tile), RoadTramType::Tram);
			}

			delete Tunnel::GetByTile(tile);

			DoClearSquare(tile);
			DoClearSquare(endtile);

			UpdateRoadCachedOneWayStatesAroundTile(tile);
			UpdateRoadCachedOneWayStatesAroundTile(endtile);
		}
		ViewportMapInvalidateTunnelCacheByTile(tile < endtile ? tile : endtile, axis);
		MarkAllViewportMapLandscapesDirty();
		if (_underground_rail_view) MarkWholeScreenDirty();
	}

	return CommandCost(ExpensesType::Construction, len * base_cost * (is_chunnel ? 2 : 1));
}

/** Preserve the hand-laid track and replace a free two-ended tunnel's native
 * portals with the independently routed mouths used by underground PBS. */
CommandCost OpenLaidTunnelForSignals(DoCommandFlags flags, TileIndex portal)
{
	const auto end = GetOtherTunnelEnd(portal);
	if (HasTunnelReservation(portal) || HasTunnelReservation(end)) return CommandCost(STR_ERROR_UNDERGROUND_TUNNEL_RESERVED);
	if (IsTunnelBridgeWithSignalSimulation(portal) || !Object::CanAllocateItem(2)) return CMD_ERROR;
	const uint32_t label = FlattenNewGRFLabel(GetRailTypeInfo(GetRailType(portal))->label);
	auto ret = DoClearTunnel(portal, flags);
	if (ret.Failed()) return ret;
	if (flags.Test(DoCommandFlag::Execute)) {
		for (TileIndex tile : {portal, end}) {
			BuildObject(OBJECT_OWNED_LAND, tile, _current_company);
			_unfinished_portals.emplace(tile, label);
		}
	}
	return CommandCost();
}



/**
 * Remove a bridge from the game, update town rating, etc.
 * @param tile Tile containing one of the endpoints of the bridge.
 * @param flags Command flags.
 * @return Succeeded or failed command.
 */
static CommandCost DoClearBridge(TileIndex tile, DoCommandFlags flags)
{
	CommandCost ret = CheckAllowRemoveTunnelBridge(tile);
	if (ret.Failed()) return ret;

	Station *deck = GetBridgePlatformByRamp(tile);
	if ((deck != nullptr || GetBridgeWaypointByRamp(tile) != nullptr) && !flags.Test(DoCommandFlag::Bankrupt)) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
	const bool has_road_stops = GetTunnelBridgeTransportType(tile) == TransportType::Road && BridgeHasRoadStop(tile);
	if (has_road_stops && !flags.Test(DoCommandFlag::Bankrupt)) return CommandCost(STR_ERROR_MUST_REMOVE_ROAD_STOP_FIRST);
	TileIndex endtile = GetOtherBridgeEnd(tile);

	ret = TunnelBridgeIsFree(tile, endtile);
	if (ret.Failed()) return ret;
	if (GetTunnelBridgeTransportType(tile) == TransportType::Rail) {
		ret = EnsureBridgeJunctionsFreeForDemolish(std::min(tile, endtile), std::max(tile, endtile));
		if (ret.Failed()) return ret;
	}

	DiagDirection direction = GetTunnelBridgeDirection(tile);
	TileIndexDiff delta = TileOffsByDiagDir(direction);

	Town *t = nullptr;
	if (IsTileOwner(tile, OWNER_TOWN) && _game_mode != GameMode::Editor) {
		t = ClosestTownFromTile(tile, UINT_MAX); // town penalty rating

		/* Check if you are allowed to remove the bridge owned by a town
		 * Removal depends on difficulty settings */
		ret = CheckforTownRating(flags, t, TownRatingCheckType::TunnelBridgeRemove);
		if (ret.Failed()) return ret;
	}

	/* checks if the owner is town then decrease town rating by RATING_TUNNEL_BRIDGE_DOWN_STEP until
	 * you have a "Poor" (0) town rating */
	if (IsTileOwner(tile, OWNER_TOWN) && _game_mode != GameMode::Editor) {
		ChangeTownRating(t, RATING_TUNNEL_BRIDGE_DOWN_STEP, RATING_TUNNEL_BRIDGE_MINIMUM, flags);
	}

	CommandCost cost(ExpensesType::Construction);

	const bool rail = GetTunnelBridgeTransportType(tile) == TransportType::Rail;
	TrackBits tile_tracks = TRACK_BIT_NONE;
	TrackBits endtile_tracks = TRACK_BIT_NONE;
	if (rail) {
		tile_tracks = GetCustomBridgeHeadTrackBits(tile);
		endtile_tracks = GetCustomBridgeHeadTrackBits(endtile);
		cost.AddCost(RailClearCost(GetRailType(tile)) * (CountBits(GetPrimaryTunnelBridgeTrackBits(tile)) + CountBits(GetPrimaryTunnelBridgeTrackBits(endtile)) - 2));
		for (TileIndex t : { tile, endtile }) {
			if (GetSecondaryTunnelBridgeTrackBits(t)) cost.AddCost(RailClearCost(GetSecondaryRailType(t)));
			if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
				TrackBits reserved = GetBridgeReservationTrackBits(t);
				Track track;
				while ((track = RemoveFirstTrack(&reserved)) != INVALID_TRACK) {
					CommandCost ret = CheckTrainReservationPreventsTrackModification(t, track);
					if (ret.Failed()) return ret;
				}
			}
		}
	}

	Money base_cost = TunnelBridgeClearCost(tile, Price::ClearBridge);
	uint middle_len = GetTunnelBridgeLength(tile, endtile);
	uint len = middle_len + 2; // Don't forget the end tiles.

	cost.AddCost(len * base_cost);

	if (flags.Test(DoCommandFlag::Execute)) {
		while (deck != nullptr) {
			RemoveRailBridgePlatform(deck, GetBridgePlatformArea(tile, deck));
			deck = GetBridgePlatformByRamp(tile);
		}
		while (auto *wp = GetBridgeWaypointByRamp(tile)) {
			if (Company *company = Company::GetIfValid(wp->owner)) company->infrastructure.station -= static_cast<uint>(wp->bridge_waypoint_tiles.size());
			delete wp;
		}
		/* Bus and truck stops on this deck go with the bridge in bankruptcy. */
		if (has_road_stops) {
			const TileIndex north = std::min(tile, endtile);
			for (TileIndex part = tile + delta; part != endtile; part += delta) {
				if (const BridgeRoadStopEntry entry = GetBridgeRoadStop(part); entry.rs != nullptr && entry.rs->deck_ramp == north) {
					RemoveBridgeRoadStop(entry.st, part);
				}
			}
		}
		/* read this value before actual removal of bridge */
		Owner owner = GetTileOwner(tile);
		int height = GetBridgeHeight(tile);
		std::vector<Train *> vehicles_affected;

		if (rail) {
			auto find_train_reservations = [&vehicles_affected](TileIndex tile) {
				TrackBits reserved = GetBridgeReservationTrackBits(tile);
				Track track;
				while ((track = RemoveFirstTrack(&reserved)) != INVALID_TRACK) {
					Train *v = GetTrainForReservation(tile, track);
					if (v != nullptr) {
						FreeTrainTrackReservation(v);
						vehicles_affected.push_back(v);
					}
				}
			};
			find_train_reservations(tile);
			find_train_reservations(endtile);
		}

		bool removetile = false;
		bool removeendtile = false;
		bool update_road = false;

		/* Update company infrastructure counts. */
		if (rail) {
			ClearBridgeJunctionsOnSpan(std::min(tile, endtile), std::max(tile, endtile));
			SubtractRailTunnelBridgeInfrastructure(tile, endtile);
			if (IsTunnelBridgeWithSignalSimulation(tile)) {
				TraceRestrictNotifySignalRemoval(tile, FindFirstTrack(GetAcrossTunnelBridgeTrackBits(tile)));
				TraceRestrictNotifySignalRemoval(endtile, FindFirstTrack(GetAcrossTunnelBridgeTrackBits(endtile)));
			}
		} else if (GetTunnelBridgeTransportType(tile) == TransportType::Road) {
			SubtractRoadTunnelBridgeInfrastructure(tile, endtile);
			if (RoadLayoutChangeNotificationEnabled(false)) {
				if (IsRoadCustomBridgeHead(tile) || IsRoadCustomBridgeHead(endtile)) {
					NotifyRoadLayoutChanged();
				} else {
					if (HasRoadTypeRoad(tile)) NotifyRoadLayoutChangedIfSimpleTunnelBridgeNonLeaf(tile, endtile, direction, RoadTramType::Road);
					if (HasRoadTypeTram(tile)) NotifyRoadLayoutChangedIfSimpleTunnelBridgeNonLeaf(tile, endtile, direction, RoadTramType::Tram);
				}
			}
			update_road = true;
		} else { // Aqueduct
			if (Company::IsValidID(owner)) Company::Get(owner)->infrastructure.water -= len * TUNNELBRIDGE_TRACKBIT_FACTOR;
			removetile    = IsDockingTile(tile);
			removeendtile = IsDockingTile(endtile);
		}
		DirtyAllCompanyInfrastructureWindows();

		if (IsTunnelBridgeWithSignalSimulation(tile)) {
			SetBridgeSignalStyle(tile, 0);
			SetBridgeSignalStyle(endtile, 0);
		}
		if (IsTunnelBridgeSignalSimulationEntrance(tile)) {
			ClearBridgeEntranceSimulatedSignals(tile);
		}
		if (IsTunnelBridgeSignalSimulationEntrance(endtile)) {
			ClearBridgeEntranceSimulatedSignals(endtile);
		}

		DoClearSquare(tile);
		DoClearSquare(endtile);

		if (removetile)    RemoveDockingTile(tile);
		if (removeendtile) RemoveDockingTile(endtile);
		for (TileIndex c = tile + delta; c != endtile; c += delta) {
			/* do not let trees appear from 'nowhere' after removing bridge */
			if (IsNormalRoadTile(c) && GetRoadside(c) == Roadside::Trees) {
				int minz = GetTileMaxZ(c) + 3;
				if (height < minz) SetRoadside(c, Roadside::Paved);
			}
			ClearBridgeMiddle(c);
			MarkTileDirtyByTile(c, VMDF_NOT_MAP_MODE, height - TileHeight(c));
		}

		if (rail) {
			/* cannot use DiagDirection::Invalid for signal update because the bridge doesn't exist anymore */

			auto notify_track_change = [owner](TileIndex tile, DiagDirection direction, TrackBits tracks) {
				auto check_dir = [&](DiagDirection d) {
					if (DiagdirReachesTracks(d) & tracks) AddSideToSignalBuffer(tile, d, owner);
				};
				check_dir(ChangeDiagDir(direction, DiagDirDiff::Right90));
				check_dir(ChangeDiagDir(direction, DiagDirDiff::Reverse));
				check_dir(ChangeDiagDir(direction, DiagDirDiff::Left90));
				YapfNotifyTrackLayoutChange(tile, tracks);
			};
			notify_track_change(tile, direction, tile_tracks);
			notify_track_change(endtile, ReverseDiagDir(direction), endtile_tracks);
			FlushAutoYieldAreaUpdates();

			for (uint i = 0; i < vehicles_affected.size(); ++i) {
				TryPathReserve(vehicles_affected[i], true);
			}
		}

		if (update_road) {
			UpdateRoadCachedOneWayStatesAroundTile(tile);
			UpdateRoadCachedOneWayStatesAroundTile(endtile);
		}
	}

	return cost;
}

/** @copydoc ClearTileProc */
static CommandCost ClearTile_TunnelBridge(TileIndex tile, DoCommandFlags flags)
{
	if (IsTunnel(tile)) {
		if (flags.Test(DoCommandFlag::Auto)) return CommandCost(STR_ERROR_MUST_DEMOLISH_TUNNEL_FIRST);
		return DoClearTunnel(tile, flags);
	} else { // IsBridge(tile)
		if (flags.Test(DoCommandFlag::Auto)) return CommandCost(STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST);
		return DoClearBridge(tile, flags);
	}
}

/**
 * Draw a single pillar sprite.
 * @param psid      Pillarsprite
 * @param x         Pillar X
 * @param y         Pillar Y
 * @param z         Pillar Z
 * @param w         Bounding box size in X direction
 * @param h         Bounding box size in Y direction
 * @param subsprite Optional subsprite for drawing halfpillars
 */
static inline void DrawPillar(const PalSpriteID &psid, int x, int y, int z, uint8_t w, uint8_t h, const SubSprite *subsprite)
{
	static const int PILLAR_Z_OFFSET = TILE_HEIGHT - BRIDGE_Z_START; ///< Start offset of pillar wrt. bridge (downwards)
	AddSortableSpriteToDraw(psid.sprite, psid.pal, x, y, z, {{0, 0, -PILLAR_Z_OFFSET}, {w, h, BB_HEIGHT_UNDER_BRIDGE}, {0, 0, PILLAR_Z_OFFSET}}, IsTransparencySet(TransparencyOption::Bridges), subsprite);
}

/**
 * Draw two bridge pillars (north and south).
 * @param z_bottom Bottom Z
 * @param z_top    Top Z
 * @param psid     Pillarsprite
 * @param x        Pillar X
 * @param y        Pillar Y
 * @param w        Bounding box size in X direction
 * @param h        Bounding box size in Y direction
 * @return Reached Z at the bottom
 */
static int DrawPillarColumn(int z_bottom, int z_top, const PalSpriteID &psid, int x, int y, int w, int h)
{
	int cur_z;
	for (cur_z = z_top; cur_z >= z_bottom; cur_z -= TILE_HEIGHT) {
		DrawPillar(psid, x, y, cur_z, w, h, nullptr);
	}
	return cur_z;
}

/**
 * Draws the pillars under high bridges.
 *
 * @param psid Image and palette of a bridge pillar.
 * @param ti #TileInfo of current bridge-middle-tile.
 * @param axis Orientation of bridge.
 * @param drawfarpillar Whether to draw the pillar at the back
 * @param x Sprite X position of front pillar.
 * @param y Sprite Y position of front pillar.
 * @param z_bridge Absolute height of bridge bottom.
 */
static void DrawBridgePillars(const PalSpriteID &psid, const TileInfo *ti, Axis axis, bool drawfarpillar, int x, int y, int z_bridge)
{
	static constexpr AxisIndexArray<int> bounding_box_size{16, 2}; ///< bounding box size of pillars along bridge direction
	static constexpr AxisIndexArray<int> back_pillar_offset{0, 9}; ///< sprite position offset of back facing pillar

	static const int INF = 1000; ///< big number compared to sprite size
	static constexpr AxisIndexArray<std::array<SubSprite, 2>> half_pillar_sub_sprite{{{
		{{ {  -14, -INF, INF, INF }, { -INF, -INF, -15, INF } }}, // X axis, north and south
		{{ { -INF, -INF,  15, INF }, {   16, -INF, INF, INF } }}, // Y axis, north and south
	}}};

	if (psid.sprite == 0) return;

	/* Determine ground height under pillars */
	DiagDirection south_dir = AxisToDiagDir(axis);
	auto [z_front_south, z_back_south] = GetSlopePixelZOnEdge(ti->tileh, south_dir, ti->z);
	auto [z_front_north, z_back_north] = GetSlopePixelZOnEdge(ti->tileh, ReverseDiagDir(south_dir), ti->z);

	/* Shared height of pillars */
	int z_front = std::max(z_front_north, z_front_south);
	int z_back = std::max(z_back_north, z_back_south);

	/* x and y size of bounding-box of pillars */
	int w = bounding_box_size[axis];
	int h = bounding_box_size[OtherAxis(axis)];
	/* sprite position of back facing pillar */
	int x_back = x - back_pillar_offset[axis];
	int y_back = y - back_pillar_offset[OtherAxis(axis)];

	/* Draw front pillars */
	int bottom_z = DrawPillarColumn(z_front, z_bridge, psid, x, y, w, h);
	if (z_front_north < z_front) DrawPillar(psid, x, y, bottom_z, w, h, &half_pillar_sub_sprite[axis][0]);
	if (z_front_south < z_front) DrawPillar(psid, x, y, bottom_z, w, h, &half_pillar_sub_sprite[axis][1]);

	/* Draw back pillars, skip top two parts, which are hidden by the bridge */
	int z_bridge_back = z_bridge - 2 * (int)TILE_HEIGHT;
	if (drawfarpillar && (z_back_north <= z_bridge_back || z_back_south <= z_bridge_back)) {
		bottom_z = DrawPillarColumn(z_back, z_bridge_back, psid, x_back, y_back, w, h);
		if (z_back_north < z_back) DrawPillar(psid, x_back, y_back, bottom_z, w, h, &half_pillar_sub_sprite[axis][0]);
		if (z_back_south < z_back) DrawPillar(psid, x_back, y_back, bottom_z, w, h, &half_pillar_sub_sprite[axis][1]);
	}
}

/**
 * Retrieve the sprites required for catenary on a road/tram bridge.
 * @param rti              RoadTypeInfo for the road or tram type to get catenary for
 * @param head_tile        Bridge head tile with roadtype information
 * @param offset           Sprite offset identifying flat to sloped bridge tiles
 * @param head             Are we drawing bridge head?
 * @param[out] spr_back    Back catenary sprite to use
 * @param[out] spr_front   Front catenary sprite to use
 */
static void GetBridgeRoadCatenary(const RoadTypeInfo *rti, TileIndex head_tile, int offset, bool head, SpriteID &spr_back, SpriteID &spr_front)
{
	static const SpriteID back_offsets[6]  = { 95,  96,  99, 102, 100, 101 };
	static const SpriteID front_offsets[6] = { 97,  98, 103, 106, 104, 105 };

	/* Simplified from DrawRoadTypeCatenary() to remove all the special cases required for regular ground road */
	spr_back = GetCustomRoadSprite(rti, head_tile, RoadSpriteType::CatenaryRear, head ? TileContext::Normal : TileContext::OnBridge);
	spr_front = GetCustomRoadSprite(rti, head_tile, RoadSpriteType::CatenaryFront, head ? TileContext::Normal : TileContext::OnBridge);
	if (spr_back == 0 && spr_front == 0) {
		spr_back = SPR_TRAMWAY_BASE + back_offsets[offset];
		spr_front = SPR_TRAMWAY_BASE + front_offsets[offset];
	} else {
		if (spr_back != 0) spr_back += 23 + offset;
		if (spr_front != 0) spr_front += 23 + offset;
	}
}

/**
 * Draw a drive-through road stop standing on the bridge deck.
 *
 * Its layout's ground sprite is plain paved road, which the bridge already supplies,
 * so only the kerbs and the stop's buildings are drawn.  Like the railway deck
 * platforms these are sprites of their own, drawn over the road and below the
 * bridge's front railing, and never inside the sprite combine: the deck and railing
 * are thin planes, and a flat sprite sharing their sort key would flip with the
 * viewport.
 * @param ti Middle bridge tile being drawn.
 * @param z Deck height.
 */
static void DrawBridgeRoadStop(const TileInfo *ti, int z)
{
	const BridgeRoadStopEntry entry = GetBridgeRoadStop(ti->tile);
	const Axis axis = GetBridgeAxis(ti->tile);
	const StationType type = entry.type == RoadStopType::Truck ? StationType::Truck : StationType::Bus;
	const int view = GFX_TRUCK_BUS_DRIVETHROUGH_OFFSET + static_cast<StationGfx>(to_underlying(axis));

	/* Buildings stand on the deck, so they are placed at its height rather than the map's.
	 * The layout's ground sprite would be drawn at the tile under the bridge; the
	 * bridge already supplies the road surface, so leave that sprite out. */
	TileInfo deck = *ti;
	/* Same anchor as a station built on the deck's terrain level. */
	deck.z = z;
	deck.tileh = SLOPE_FLAT;

	SpriteLayoutProcessor processor;
	DrawTileSpriteSpan span{PalSpriteID{}, GetStationTileLayout(type, view)->GetSequence()};
	const RoadStopSpec *spec = nullptr;
	if (entry.st != nullptr) {
		const auto it = std::lower_bound(entry.st->bridge_road_stop_tiles.begin(), entry.st->bridge_road_stop_tiles.end(), ti->tile);
		if (it != entry.st->bridge_road_stop_tiles.end() && *it == ti->tile) {
			const size_t index = it - entry.st->bridge_road_stop_tiles.begin();
			if (index < entry.st->bridge_road_stop_styles.size()) {
				const uint16_t style = entry.st->bridge_road_stop_styles[index];
				if (style > 0 && style < entry.st->roadstop_speclist.size()) spec = entry.st->roadstop_speclist[style].spec;
			}
		}
	}
	if (spec != nullptr) {
		const TileLayoutSpriteGroup *group = GetRoadStopLayout(&deck, spec, entry.st, type, view);
		if (group != nullptr) {
			processor = group->ProcessRegisters(nullptr);
			span = processor.GetLayout();
		}
	}

	DrawTileSpriteSpan groundless{PalSpriteID{}, span.GetSequence()};
	DrawRailTileSeq(&deck, &groundless, TransparencyOption::Buildings, 0, 0, GetCompanyPalette(entry.st->owner));
}

/**
 * @param deck_stop Stop standing on this deck tile, drawn over the road surface and
 *                  below the front railing; nullptr for a plain bridge tile.
 */
static void DrawBridgeRoadBits(TileIndex head_tile, int x, int y, int z, int offset, bool head, bool is_custom_layout, const TileInfo *deck_stop = nullptr)
{
	RoadType road_rt = GetRoadTypeRoad(head_tile);
	RoadType tram_rt = GetRoadTypeTram(head_tile);
	if (IsRoadCustomBridgeHeadTile(head_tile)) {
		RoadBits entrance_bit = DiagDirToRoadBits(GetTunnelBridgeDirection(head_tile));
		if (road_rt != INVALID_ROADTYPE && !GetCustomBridgeHeadRoadBits(head_tile, RoadTramType::Road).Any(entrance_bit)) road_rt = INVALID_ROADTYPE;
		if (tram_rt != INVALID_ROADTYPE && !GetCustomBridgeHeadRoadBits(head_tile, RoadTramType::Tram).Any(entrance_bit)) tram_rt = INVALID_ROADTYPE;
	}
	const RoadTypeInfo *road_rti = road_rt == INVALID_ROADTYPE ? nullptr : GetRoadTypeInfo(road_rt);
	const RoadTypeInfo *tram_rti = tram_rt == INVALID_ROADTYPE ? nullptr : GetRoadTypeInfo(tram_rt);

	SpriteID seq_back[5] = { 0 };
	bool trans_back[5] = { false };
	SpriteID seq_front[4] = { 0 };
	bool trans_front[4] = { false };

	static const SpriteID overlay_offsets[6] = {   0,   1,  11,  12,  13,  14 };
	if (head || !IsInvisibilitySet(TransparencyOption::Bridges)) {
		/* Road underlay takes precedence over tram */
		trans_back[0] = !head && IsTransparencySet(TransparencyOption::Bridges);
		if (road_rti != nullptr) {
			if (road_rti->UsesOverlay()) {
				seq_back[0] = GetCustomRoadSprite(road_rti, head_tile, RoadSpriteType::Bridge, head ? TileContext::Normal : TileContext::OnBridge) + offset;
			} else if (is_custom_layout) {
				/* For custom layouts draw a custom bridge deck. */
				seq_back[0] = SPR_BRIDGE_DECKS_ROAD + offset;
			}
		} else if (tram_rti != nullptr) {
			if (tram_rti->UsesOverlay()) {
				seq_back[0] = GetCustomRoadSprite(tram_rti, head_tile, RoadSpriteType::Bridge, head ? TileContext::Normal : TileContext::OnBridge) + offset;
			} else {
				seq_back[0] = SPR_TRAMWAY_BRIDGE + offset;
			}
		}

		/* Draw road overlay */
		trans_back[1] = !head && IsTransparencySet(TransparencyOption::Bridges);
		if (road_rti != nullptr) {
			if (road_rti->UsesOverlay()) {
				seq_back[1] = GetCustomRoadSprite(road_rti, head_tile, RoadSpriteType::Overlay, head ? TileContext::Normal : TileContext::OnBridge);
				if (seq_back[1] != 0) seq_back[1] += overlay_offsets[offset];
			}
		}

		/* Draw tram overlay */
		trans_back[2] = !head && IsTransparencySet(TransparencyOption::Bridges);
		if (tram_rti != nullptr) {
			if (tram_rti->UsesOverlay()) {
				seq_back[2] = GetCustomRoadSprite(tram_rti, head_tile, RoadSpriteType::Overlay, head ? TileContext::Normal : TileContext::OnBridge);
				if (seq_back[2] != 0) seq_back[2] += overlay_offsets[offset];
			} else if (road_rti != nullptr) {
				seq_back[2] = SPR_TRAMWAY_OVERLAY + overlay_offsets[offset];
			}
		}

		/* Both the road and tram catenary sprites need to be on their own layers so they can both be drawn */
		trans_back[3] = IsTransparencySet(TransparencyOption::Catenary);
		trans_back[4] = IsTransparencySet(TransparencyOption::Catenary);
		trans_front[0] = IsTransparencySet(TransparencyOption::Catenary);
		trans_front[1] = IsTransparencySet(TransparencyOption::Catenary);

		if (road_rti != nullptr && HasRoadCatenaryDrawn(road_rt)) {
			GetBridgeRoadCatenary(road_rti, head_tile, offset, head, seq_back[3], seq_front[0]);
		}

		if (tram_rti != nullptr && HasRoadCatenaryDrawn(tram_rt)) {
			GetBridgeRoadCatenary(tram_rti, head_tile, offset, head, seq_back[4], seq_front[1]);
		}
	}

	static constexpr SpriteBounds back_bounds[6] = {
		{{}, {0, TILE_SIZE, 40}, {}},
		{{}, {TILE_SIZE, 0, 40}, {}},
		{{}, {TILE_SIZE, 0, 40}, {}},
		{{}, {0, TILE_SIZE, 40}, {}},
		{{}, {TILE_SIZE, 0, 40}, {}},
		{{}, {0, TILE_SIZE, 40}, {}},
	};

	/* The sprites under the vehicles are drawn as SpriteCombine. StartSpriteCombine() has already been called
	 * The bounding boxes here are the same as for bridge front/roof */
	auto draw_back_sprite = [&](SpriteID spr, bool transparent) {
		if (spr != 0) {
			AddSortableSpriteToDraw(spr, PAL_NONE, x, y, z, back_bounds[offset], transparent);
		}
	};

	/* Draw first 3 back sprites, then any one-way sprite, then remaining back sprites (catenary) */
	for (uint i = 0; i < 3; ++i) {
		draw_back_sprite(seq_back[i], trans_back[i]);
	}
	if (head && road_rti != nullptr) {
		DisallowedRoadDirections drd = GetBridgeDisallowedRoadDirections(head_tile);
		if (drd != DRD_NONE) {
			SpriteID oneway = GetCustomRoadSprite(road_rti, head_tile, RoadSpriteType::Oneway);
			if (oneway == 0) oneway = SPR_ONEWAY_BASE;

			int z_offset = 0;
			if (offset == 2 || offset == 5) {        // SLOPE_NE, SLOPE_NW
				oneway += ONEWAY_SLOPE_N_OFFSET;
				z_offset = TILE_HEIGHT / 2;
			} else if (offset == 3 || offset == 4) { // SLOPE_SE, SLOPE_SW
				oneway += ONEWAY_SLOPE_S_OFFSET;
				z_offset = TILE_HEIGHT / 2;
			}
			static constexpr uint8_t is_x_axis = 0x16;
			AddSortableSpriteToDraw(oneway + drd.base() - 1 + (HasBit(is_x_axis, offset) ? 0 : 3), PAL_NONE,
					x + 8, y + 8, z + z_offset, back_bounds[offset], false);
		}
	}
	for (uint i = 3; i < lengthof(seq_back); ++i) {
		draw_back_sprite(seq_back[i], trans_back[i]);
	}

	/* A stop on this deck goes over the road and under the front railing, outside
	 * the combine so its sorting cannot tie with the deck's thin planes. */
	if (deck_stop != nullptr) {
		EndSpriteCombine();
		DrawBridgeRoadStop(deck_stop, z);
		StartSpriteCombine();
	}

	/* Start a new SpriteCombine for the front part */
	EndSpriteCombine();
	StartSpriteCombine();

	static constexpr SpriteBounds front_bounds[6] = {
		{{15, 0, 0}, {0, TILE_SIZE, 40}, {-15, 0, 0}},
		{{0, 15, 0}, {TILE_SIZE, 0, 40}, {0, -15, 0}},
		{{0, 15, 0}, {TILE_SIZE, 0, 40}, {0, -15, 0}},
		{{15, 0, 0}, {0, TILE_SIZE, 40}, {-15, 0, 0}},
		{{0, 15, 0}, {TILE_SIZE, 0, 40}, {0, -15, 0}},
		{{15, 0, 0}, {0, TILE_SIZE, 40}, {-15, 0, 0}},
	};

	for (uint i = 0; i < lengthof(seq_front); ++i) {
		if (seq_front[i] != 0) {
			AddSortableSpriteToDraw(seq_front[i], PAL_NONE, x, y, z, front_bounds[offset], trans_front[i]);
		}
	}
}

static void DrawTunnelBridgeRampSingleSignal(const TileInfo *ti, bool is_green, uint position, SignalType type, bool show_exit)
{
	bool side = IsTrainSignalSideRight();
	DiagDirection dir = GetTunnelBridgeDirection(ti->tile);

	uint8_t style = GetTunnelBridgeSignalStyle(ti->tile);
	side ^= HasBit(_signal_style_masks.signal_opposite_side, style);

	static const Point SignalPositions[2][4] = {
		{   /*  X         X         Y         Y     Signals on the left side */
			{13,  3}, { 2, 13}, { 3,  4}, {13, 14}
		}, {/*  X         X         Y         Y     Signals on the right side */
			{14, 13}, { 3,  3}, {13,  2}, { 3, 13}
		}
	};

	uint x = TileX(ti->tile) * TILE_SIZE + SignalPositions[side != show_exit][position ^ (show_exit ? 1 : 0)].x;
	uint y = TileY(ti->tile) * TILE_SIZE + SignalPositions[side != show_exit][position ^ (show_exit ? 1 : 0)].y;
	uint z = ti->z;

	if (ti->tileh == SLOPE_FLAT && side == show_exit && dir == DiagDirection::SE) z += 2;
	if (ti->tileh == SLOPE_FLAT && side != show_exit && dir == DiagDirection::SW) z += 2;

	if (ti->tileh != SLOPE_FLAT && IsBridge(ti->tile)) z += 8; // sloped bridge head
	SignalVariant variant = IsTunnelBridgeSemaphore(ti->tile) ? SignalVariant::Semaphore : SignalVariant::Electric;
	const RailTypeInfo *rti = GetRailTypeInfo(GetRailType(ti->tile));

	uint8_t aspect = 0;
	if (is_green) {
		if (_extra_aspects > 0) {
			aspect = show_exit ? GetTunnelBridgeExitSignalAspect(ti->tile) : GetTunnelBridgeEntranceSignalAspect(ti->tile);
		} else {
			aspect = 1;
		}
	}
	bool show_restricted = IsTunnelBridgeRestrictedSignal(ti->tile);
	const TraceRestrictProgram *prog = show_restricted ? GetExistingTraceRestrictProgram(ti->tile, FindFirstTrack(GetAcrossTunnelBridgeTrackBits(ti->tile))) : nullptr;
	CustomSignalSpriteContext ctx = { show_exit ? CSSC_TUNNEL_BRIDGE_EXIT : CSSC_TUNNEL_BRIDGE_ENTRANCE };
	if (IsTunnel(ti->tile)) ctx.ctx_flags |= CSSCF_TUNNEL;
	const CustomSignalSpriteResult result = GetCustomSignalSprite(rti, ti->tile, type, variant, aspect, ctx, style, prog, z);
	PalSpriteID sprite = result.sprite;
	bool is_custom_sprite = (sprite.sprite != 0);

	if (is_custom_sprite) {
		sprite.sprite += position;
	} else {
		if (variant == SignalVariant::Electric && type == SignalType::Block) {
			/* Normal electric signals are picked from original sprites. */
			sprite = { SPR_ORIGINAL_SIGNALS_BASE + ((position << 1) + is_green), PAL_NONE };
			if (_settings_client.gui.show_all_signal_default == SSDM_ON) sprite.sprite += SPR_DUP_ORIGINAL_SIGNALS_BASE - SPR_ORIGINAL_SIGNALS_BASE;
		} else {
			/* All other signals are picked from add on sprites. */
			sprite = { SPR_SIGNALS_BASE + ((to_underlying(type) - 1) * 16 + to_underlying(variant) * 64 + (position << 1) + is_green) + (IsSignalSpritePBS(type) ? 64 : 0), PAL_NONE };
			if (_settings_client.gui.show_all_signal_default == SSDM_ON) sprite.sprite += SPR_DUP_SIGNALS_BASE - SPR_SIGNALS_BASE;
		}
		SpriteFile *file = GetOriginFile(sprite.sprite);
		is_custom_sprite = (file != nullptr) && (file->flags & SFF_USERGRF);
	}

	if (is_custom_sprite && show_restricted && style == 0 && _settings_client.gui.show_restricted_signal_recolour &&
			_settings_client.gui.show_all_signal_default == SSDM_RESTRICTED_RECOLOUR && !result.restricted_valid && variant == SignalVariant::Electric) {
		/* Use duplicate sprite block, instead of GRF-specified signals */
		sprite = { (type == SignalType::Block && variant == SignalVariant::Electric) ? SPR_DUP_ORIGINAL_SIGNALS_BASE : SPR_DUP_SIGNALS_BASE - 16, PAL_NONE };
		sprite.sprite += to_underlying(type) * 16 + to_underlying(variant) * 64 + position * 2 + is_green + (IsSignalSpritePBS(type) ? 64 : 0);
		is_custom_sprite = false;
	}

	if (!is_custom_sprite && show_restricted && variant == SignalVariant::Electric && _settings_client.gui.show_restricted_signal_recolour) {
		extern void DrawRestrictedSignal(SignalType type, SpriteID sprite, int x, int y, int z, uint8_t dz, int8_t bb_offset_z);
		DrawRestrictedSignal(type, sprite.sprite, x, y, z, TILE_HEIGHT, BB_Z_SEPARATOR);
	} else {
		AddSortableSpriteToDraw(sprite.sprite, sprite.pal, x, y, z, {{0, 0, BB_Z_SEPARATOR}, {1, 1, TILE_HEIGHT}, {0, 0, -BB_Z_SEPARATOR}});
	}
}

SignalType GetTunnelBridgeDisplaySignalType(TileIndex tile)
{
	SignalType sig_type = SignalType::Block;
	if (IsTunnelBridgeSignalSimulationBidirectional(tile)) {
		sig_type = SignalType::Path;
	} else if (IsTunnelBridgePBS(tile)) {
		sig_type = SignalType::PathOneWay;
	}
	return sig_type;
}

/* Draws a signal on tunnel / bridge entrance tile. */
static void DrawTunnelBridgeRampSignal(const TileInfo *ti)
{
	DiagDirection dir = GetTunnelBridgeDirection(ti->tile);

	uint position;
	switch (dir) {
		default: NOT_REACHED();
		case DiagDirection::NE: position = 0; break;
		case DiagDirection::SE: position = 2; break;
		case DiagDirection::SW: position = 1; break;
		case DiagDirection::NW: position = 3; break;
	}

	if (IsTunnelBridgeSignalSimulationExit(ti->tile)) {
		DrawTunnelBridgeRampSingleSignal(ti, (GetTunnelBridgeExitSignalState(ti->tile) == SignalState::Green), position ^ 1, GetTunnelBridgeDisplaySignalType(ti->tile), true);
	}
	if (IsTunnelBridgeSignalSimulationEntrance(ti->tile)) {
		SignalState state = GetTunnelBridgeEntranceSignalState(ti->tile);
		if (state == SignalState::Green && IsTunnelBridgeSignalSimulationBidirectional(ti->tile) && _settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
			/* Bidirectional tunnel/bridge in realistic braking mode: display green entrance signals as visually red
			 * when entrance is not reserved, or exit signal is green. */
			if (!HasAcrossTunnelBridgeReservation(ti->tile) || GetTunnelBridgeExitSignalState(ti->tile) == SignalState::Green) {
				state = SignalState::Red;
			}
		}
		DrawTunnelBridgeRampSingleSignal(ti, (state == SignalState::Green), position, GetTunnelBridgeDisplaySignalType(ti->tile), false);
	}
}

static void GetBridgeSignalXY(TileIndex tile, DiagDirection bridge_direction, bool opposite_side, uint &position, uint &x, uint &y)
{
	bool side = IsTrainSignalSideRight() ^ opposite_side;

	static const Point SignalPositions[2][4] = {
		{   /*  X         X         Y         Y     Signals on the left side */
			{11,  3}, { 4, 13}, { 3,  4}, {11, 13}
		}, {/*  X         X         Y         Y     Signals on the right side */
			{11, 13}, { 4,  3}, {13,  4}, { 3, 11}
		}
	};

	switch (bridge_direction) {
		default: NOT_REACHED();
		case DiagDirection::NE: position = 0; break;
		case DiagDirection::SE: position = 2; break;
		case DiagDirection::SW: position = 1; break;
		case DiagDirection::NW: position = 3; break;
	}

	x = TileX(tile) * TILE_SIZE + SignalPositions[side][position].x;
	y = TileY(tile) * TILE_SIZE + SignalPositions[side][position].y;
}

/* Draws a signal on tunnel / bridge entrance tile. */
static void DrawBridgeSignalOnMiddlePart(const TileInfo *ti, TileIndex bridge_start_tile, TileIndex bridge_end_tile, uint z)
{
	uint bridge_signal_position = 0;
	int m2_position = 0;

	const uint bridge_section = GetTunnelBridgeLength(ti->tile, bridge_start_tile) + 1;
	if (!IsTunnelBridgeMiddleSignalPosition(bridge_start_tile, bridge_section)) return;
	const uint simulated_wormhole_signals = GetTunnelBridgeSignalSimulationSpacing(bridge_start_tile);

	while (bridge_signal_position <= bridge_section) {
		bridge_signal_position += simulated_wormhole_signals;
		if (bridge_signal_position == bridge_section) {
			uint8_t style = GetBridgeSignalStyle(bridge_start_tile);

			uint position, x, y;
			GetBridgeSignalXY(ti->tile, GetTunnelBridgeDirection(bridge_start_tile), HasBit(_signal_style_masks.signal_opposite_side, style), position, x, y);

			SignalVariant variant = IsTunnelBridgeSemaphore(bridge_start_tile) ? SignalVariant::Semaphore : SignalVariant::Electric;
			SignalState state = GetBridgeEntranceSimulatedSignalState(bridge_start_tile, m2_position);
			if (state == SignalState::Green && IsTunnelBridgeSignalSimulationBidirectional(bridge_start_tile) && _settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
				/* Bidirectional tunnel/bridge in realistic braking mode: display green middle signals as visually red when
				 * other end is reserved in incoming direction, or when both entrance signals are green and the entrance is not reserved. */
				if (HasAcrossTunnelBridgeReservation(bridge_end_tile) &&
						GetTunnelBridgeExitSignalState(bridge_end_tile) != SignalState::Green &&
						GetTunnelBridgeEntranceSignalState(bridge_end_tile) == SignalState::Green) {
					state = SignalState::Red;
				} else if (!HasAcrossTunnelBridgeReservation(bridge_start_tile) &&
						GetTunnelBridgeEntranceSignalState(bridge_start_tile) == SignalState::Green &&
						GetTunnelBridgeEntranceSignalState(bridge_end_tile) == SignalState::Green) {
					state = SignalState::Red;
				}
			}
			uint8_t aspect = 0;
			if (state == SignalState::Green) {
				aspect = 1;
				if (_extra_aspects > 0) {
					const uint bridge_length = GetTunnelBridgeLength(bridge_start_tile, bridge_end_tile) + 1;
					while (true) {
						bridge_signal_position += simulated_wormhole_signals;
						if (bridge_signal_position >= bridge_length) {
							if (GetTunnelBridgeExitSignalState(bridge_end_tile) == SignalState::Green) {
								aspect += GetTunnelBridgeExitSignalAspectForInternalPropagation(bridge_end_tile);
							}
							break;
						}
						m2_position++;
						if (!IsTunnelBridgeMiddleSignalPosition(bridge_start_tile, bridge_signal_position)) continue;
						if (GetBridgeEntranceSimulatedSignalState(bridge_start_tile, m2_position) != SignalState::Green) break;
						aspect++;
						if (aspect >= GetMaximumSignalAspect()) break;
					}
				}
			}

			const RailTypeInfo *rti = GetRailTypeInfo(GetRailType(bridge_start_tile));
			SignalType type = GetTunnelBridgeDisplaySignalType(bridge_start_tile);
			PalSpriteID sprite = GetCustomSignalSprite(rti, bridge_start_tile, type, variant, aspect, { CSSC_BRIDGE_MIDDLE }, style).sprite;

			if (sprite.sprite != 0) {
				sprite.sprite += position;
			} else {
				bool is_green = (state == SignalState::Green);
				if (variant == SignalVariant::Electric && type == SignalType::Block) {
					/* Normal electric signals are picked from original sprites. */
					sprite = { SPR_ORIGINAL_SIGNALS_BASE + ((position << 1) + is_green), PAL_NONE };
					if (_settings_client.gui.show_all_signal_default == SSDM_ON) sprite.sprite += SPR_DUP_ORIGINAL_SIGNALS_BASE - SPR_ORIGINAL_SIGNALS_BASE;
				} else {
					/* All other signals are picked from add on sprites. */
					sprite = { SPR_SIGNALS_BASE + ((to_underlying(type) - 1) * 16 + to_underlying(variant) * 64 + (position << 1) + is_green) + (IsSignalSpritePBS(type) ? 64 : 0), PAL_NONE };
					if (_settings_client.gui.show_all_signal_default == SSDM_ON) sprite.sprite += SPR_DUP_SIGNALS_BASE - SPR_SIGNALS_BASE;
				}
				sprite.pal = PAL_NONE;
			}

			AddSortableSpriteToDraw(sprite.sprite, sprite.pal, x, y, z + 5, {{0, 0, BB_Z_SEPARATOR}, {1, 1, TILE_HEIGHT}, {0, 0, -BB_Z_SEPARATOR}}, IsTransparencySet(TransparencyOption::Bridges) && !_settings_client.gui.always_show_bridge_middle_signals);
			break;
		}
		m2_position++;
	}
}

void MarkSingleBridgeSignalDirty(TileIndex tile, TileIndex bridge_start_tile)
{
	if (_signal_sprite_oversized) {
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
		return;
	}

	bool opposite_side = false;
	if (_signal_style_masks.signal_opposite_side != 0) {
		opposite_side = HasBit(_signal_style_masks.signal_opposite_side, GetTunnelBridgeSignalStyle(bridge_start_tile));
	}

	uint position, x, y;
	GetBridgeSignalXY(tile, GetTunnelBridgeDirection(bridge_start_tile), opposite_side, position, x, y);
	Point pt = RemapCoords(x, y, GetBridgePixelHeight(bridge_start_tile) + 5 - BRIDGE_Z_START);
	MarkAllViewportsDirty(
			pt.x - SIGNAL_DIRTY_LEFT,
			pt.y - SIGNAL_DIRTY_TOP,
			pt.x + SIGNAL_DIRTY_RIGHT,
			pt.y + SIGNAL_DIRTY_BOTTOM,
			VMDF_NOT_MAP_MODE
	);
}

static int GetTunnelBridgeSignalZNonRailCustom(TileIndex tile, bool side, bool exit, DiagDirection dir)
{
	int z;
	if (IsTunnel(tile)) {
		z = GetTileZ(tile) * TILE_HEIGHT;
	} else {
		Slope slope;
		std::tie(slope, z) = GetTilePixelSlope(tile);
		if (slope == SLOPE_FLAT) {
			if (side == exit && dir == DiagDirection::SE) z += 2;
			if (side != exit && dir == DiagDirection::SW) z += 2;
		} else {
			z += 8;
		}
	}

	return z;
}

int GetTunnelBridgeSignalZ(TileIndex tile, bool exit)
{
	if (IsRailCustomBridgeHeadTile(tile)) {
		return GetTileMaxPixelZ(tile);
	}

	bool opposite_side = false;
	if (_signal_style_masks.signal_opposite_side != 0) {
		opposite_side = HasBit(_signal_style_masks.signal_opposite_side, GetTunnelBridgeSignalStyle(tile));
	}

	bool side = IsTrainSignalSideRight() ^ opposite_side;

	return GetTunnelBridgeSignalZNonRailCustom(tile, side, exit, GetTunnelBridgeDirection(tile));
}

void MarkTunnelBridgeSignalDirty(TileIndex tile, bool exit)
{
	if (_signal_sprite_oversized) {
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
		return;
	}

	bool opposite_side = false;
	if (_signal_style_masks.signal_opposite_side != 0) {
		opposite_side = HasBit(_signal_style_masks.signal_opposite_side, GetTunnelBridgeSignalStyle(tile));
	}

	if (IsRailCustomBridgeHeadTile(tile)) {
		Trackdir td = exit ? GetTunnelBridgeExitTrackdir(tile) : GetTunnelBridgeEntranceTrackdir(tile);
		MarkSingleSignalDirtyAtZ(tile, td, opposite_side, GetTileMaxPixelZ(tile));
		return;
	}

	bool side = IsTrainSignalSideRight() ^ opposite_side;
	DiagDirection dir = GetTunnelBridgeDirection(tile);

	uint position;
	switch (dir) {
		default: NOT_REACHED();
		case DiagDirection::NE: position = 0; break;
		case DiagDirection::SE: position = 2; break;
		case DiagDirection::SW: position = 1; break;
		case DiagDirection::NW: position = 3; break;
	}

	static const Point SignalPositions[2][4] = {
		{   /*  X         X         Y         Y     Signals on the left side */
			{13,  3}, { 2, 13}, { 3,  4}, {13, 14}
		}, {/*  X         X         Y         Y     Signals on the right side */
			{14, 13}, { 3,  3}, {13,  2}, { 3, 13}
		}
	};

	uint x = TileX(tile) * TILE_SIZE + SignalPositions[side != exit][position].x;
	uint y = TileY(tile) * TILE_SIZE + SignalPositions[side != exit][position].y;

	int z = GetTunnelBridgeSignalZNonRailCustom(tile, side, exit, dir);

	Point pt = RemapCoords(x, y, z);
	MarkAllViewportsDirty(
			pt.x - SIGNAL_DIRTY_LEFT,
			pt.y - SIGNAL_DIRTY_TOP,
			pt.x + SIGNAL_DIRTY_RIGHT,
			pt.y + SIGNAL_DIRTY_BOTTOM,
			VMDF_NOT_MAP_MODE
	);
}

/**
 * @copydoc DrawTileProc
 *
 * Draws a tunnel of bridge tile.
 * For tunnels, this is rather simple, as you only need to draw the entrance.
 * Bridges are a bit more complex. base_offset is where the sprite selection comes into play
 * and it works a bit like a bitmask.<p> For bridge heads:
 * <ul><li>Bit 0: direction</li>
 * <li>Bit 1: northern or southern heads</li>
 * <li>Bit 2: Set if the bridge head is sloped</li>
 * <li>Bit 3 and more: Railtype Specific subset</li>
 * </ul>
 * Please note that in this code, "roads" are treated as railtype 1, whilst the real railtypes are 0, 2 and 3
 */
static constexpr DiagDirectionIndexArray<SpriteBounds> _tunnel_roof_bounds{{{
			{{0, 1, BB_Z_SEPARATOR}, {TILE_SIZE, TILE_SIZE - 1, 1}, {TILE_SIZE - 1, TILE_SIZE - 2, -BB_Z_SEPARATOR}}, // NE
			{{1, 0, BB_Z_SEPARATOR}, {TILE_SIZE - 1, TILE_SIZE, 1}, {TILE_SIZE - 2, TILE_SIZE - 1, -BB_Z_SEPARATOR}}, // SE
			{{0, 1, BB_Z_SEPARATOR}, {TILE_SIZE, TILE_SIZE - 1, 1}, {TILE_SIZE - 1, TILE_SIZE - 2, -BB_Z_SEPARATOR}}, // SW
			{{1, 0, BB_Z_SEPARATOR}, {TILE_SIZE - 1, TILE_SIZE, 1}, {TILE_SIZE - 2, TILE_SIZE - 1, -BB_Z_SEPARATOR}}, // NW
		}}};

static void DrawRailPortalMouth(TileInfo *ti, RailType rt, DiagDirection dir)
{
	const auto *rti = GetRailTypeInfo(rt == INVALID_RAILTYPE ? RAILTYPE_RAIL : rt);
	if (dir == DiagDirection::Invalid) return;
	const SpriteID overlay = rti->UsesOverlay() ? GetCustomRailSprite(rti, ti->tile, RailSpriteType::TunnelPortal) : 0;
	const SpriteID image = (overlay != 0 ? SPR_RAILTYPE_TUNNEL_BASE : rti->base_sprites.tunnel) + 2 * to_underlying(dir);
	DrawGroundSprite(image, PAL_NONE);
	if (rti->UsesOverlay()) {
		SpriteID surface = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Tunnel);
		if (surface != 0) DrawGroundSprite(surface + to_underlying(dir), PAL_NONE);
	}
	if (_game_mode != GameMode::Menu && _settings_client.gui.show_track_reservation &&
			HasBit(_underground_reservations.GetReservedTracks(ti->tile, GetTileZ(ti->tile)), DiagDirToDiagTrack(dir))) {
		const Axis axis = DiagDirToAxis(dir);
		const SpriteID track = rti->UsesOverlay() ?
				GetCustomRailSprite(rti, ti->tile, RailSpriteType::Overlay) + RTO_X + to_underlying(axis) :
				(axis == Axis::X ? rti->base_sprites.single_x : rti->base_sprites.single_y);
		DrawGroundSprite(track, PALETTE_CRASH);
	}
	if (overlay) StartSpriteCombine();
	AddSortableSpriteToDraw(image + 1, PAL_NONE, *ti, _tunnel_roof_bounds[dir]);
	if (overlay) { AddSortableSpriteToDraw(overlay + to_underlying(dir), PAL_NONE, *ti, _tunnel_roof_bounds[dir]); EndSpriteCombine(); }
}

void DrawUnfinishedPortal(TileInfo *ti, uint32_t label)
{
	DrawRailPortalMouth(ti, GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(label)), GetInclinedSlopeDirection(ti->tileh));
}

static void DrawTile_TunnelBridge(TileInfo *ti, DrawTileProcParams params)
{
	TransportType transport_type = GetTunnelBridgeTransportType(ti->tile);
	DiagDirection tunnelbridge_direction = GetTunnelBridgeDirection(ti->tile);

	if (IsTunnel(ti->tile)) {
		/* Front view of tunnel bounding boxes:
		 *
		 *   122223  <- BB_Z_SEPARATOR
		 *   1    3
		 *   1    3                1,3 = empty helper BB
		 *   1    3                  2 = SpriteCombine of tunnel-roof and catenary (tram & elrail)
		 *
		 */

		 /* Tunnel sprites are positioned at 15,15, but the bounding box covers most of the tile. */


		/* Catenary sprites are positioned at 0,0, with the same bounding box as above. */
		static constexpr DiagDirectionIndexArray<SpriteBounds> catenary_bounds{{{
			{{0, 1, BB_Z_SEPARATOR}, {TILE_SIZE, TILE_SIZE - 1, 1}, {0, -1, -BB_Z_SEPARATOR}}, // NE
			{{1, 0, BB_Z_SEPARATOR}, {TILE_SIZE - 1, TILE_SIZE, 1}, {-1, 0, -BB_Z_SEPARATOR}}, // SE
			{{0, 1, BB_Z_SEPARATOR}, {TILE_SIZE, TILE_SIZE - 1, 1}, {0, -1, -BB_Z_SEPARATOR}}, // SW
			{{1, 0, BB_Z_SEPARATOR}, {TILE_SIZE - 1, TILE_SIZE, 1}, {-1, 0, -BB_Z_SEPARATOR}}, // NW
		}}};

		static constexpr DiagDirectionIndexArray<SpriteBounds> rear_sep{{{
			{{}, {TILE_SIZE, 1, TILE_HEIGHT}, {}}, // NE
			{{}, {1, TILE_SIZE, TILE_HEIGHT}, {}}, // SE
			{{}, {TILE_SIZE, 1, TILE_HEIGHT}, {}}, // SW
			{{}, {1, TILE_SIZE, TILE_HEIGHT}, {}}, // NW
		}}};

		static constexpr DiagDirectionIndexArray<SpriteBounds> front_sep{{{
			{{0, TILE_SIZE - 1, 0}, {TILE_SIZE, 1, TILE_HEIGHT}, {}}, // NE
			{{TILE_SIZE - 1, 0, 0}, {1, TILE_SIZE, TILE_HEIGHT}, {}}, // SE
			{{0, TILE_SIZE - 1, 0}, {TILE_SIZE, 1, TILE_HEIGHT}, {}}, // SW
			{{TILE_SIZE - 1, 0, 0}, {1, TILE_SIZE, TILE_HEIGHT}, {}}, // NW
		}}};

		bool catenary = false;

		SpriteID image;
		SpriteID railtype_overlay = 0;
		if (transport_type == TransportType::Rail) {
			const RailTypeInfo *rti = GetRailTypeInfo(GetRailType(ti->tile));
			image = rti->base_sprites.tunnel;
			if (rti->UsesOverlay()) {
				/* Check if the railtype has custom tunnel portals. */
				railtype_overlay = GetCustomRailSprite(rti, ti->tile, RailSpriteType::TunnelPortal);
				if (railtype_overlay != 0) image = SPR_RAILTYPE_TUNNEL_BASE; // Draw blank grass tunnel base.
			}
		} else {
			image = SPR_TUNNEL_ENTRY_REAR_ROAD;
		}

		if (HasTunnelBridgeSnowOrDesert(ti->tile)) image += railtype_overlay != 0 ? 8 : 32;

		image += to_underlying(tunnelbridge_direction) * 2;
		DrawGroundSprite(image, PAL_NONE);

		if (transport_type == TransportType::Road) {
			RoadType road_rt = GetRoadTypeRoad(ti->tile);
			RoadType tram_rt = GetRoadTypeTram(ti->tile);
			const RoadTypeInfo *road_rti = road_rt == INVALID_ROADTYPE ? nullptr : GetRoadTypeInfo(road_rt);
			const RoadTypeInfo *tram_rti = tram_rt == INVALID_ROADTYPE ? nullptr : GetRoadTypeInfo(tram_rt);
			uint sprite_offset = DiagDirToAxis(tunnelbridge_direction) == Axis::X ? 1 : 0;
			bool draw_underlay = true;

			/* Road underlay takes precedence over tram */
			if (road_rti != nullptr) {
				if (road_rti->UsesOverlay()) {
					SpriteID ground = GetCustomRoadSprite(road_rti, ti->tile, RoadSpriteType::Tunnel);
					if (ground != 0) {
						DrawGroundSprite(ground + to_underlying(tunnelbridge_direction), PAL_NONE);
						draw_underlay = false;
					}
				}
			} else {
				if (tram_rti->UsesOverlay()) {
					SpriteID ground = GetCustomRoadSprite(tram_rti, ti->tile, RoadSpriteType::Tunnel);
					if (ground != 0) {
						DrawGroundSprite(ground + to_underlying(tunnelbridge_direction), PAL_NONE);
						draw_underlay = false;
					}
				}
			}

			DrawRoadOverlays(ti, PAL_NONE, road_rti, tram_rti, sprite_offset, sprite_offset, draw_underlay);

			/* Road catenary takes precedence over tram */
			SpriteID catenary_sprite_base = 0;
			if (road_rti != nullptr && HasRoadCatenaryDrawn(road_rt)) {
				catenary_sprite_base = GetCustomRoadSprite(road_rti, ti->tile, RoadSpriteType::CatenaryFront);
				if (catenary_sprite_base == 0) {
					catenary_sprite_base = SPR_TRAMWAY_TUNNEL_WIRES;
				} else {
					catenary_sprite_base += NUM_SLOPES;
				}
			} else if (tram_rti != nullptr && HasRoadCatenaryDrawn(tram_rt)) {
				catenary_sprite_base = GetCustomRoadSprite(tram_rti, ti->tile, RoadSpriteType::CatenaryFront);
				if (catenary_sprite_base == 0) {
					catenary_sprite_base = SPR_TRAMWAY_TUNNEL_WIRES;
				} else {
					catenary_sprite_base += NUM_SLOPES;
				}
			}

			if (catenary_sprite_base != 0) {
				catenary = true;
				StartSpriteCombine();
				AddSortableSpriteToDraw(catenary_sprite_base + to_underlying(tunnelbridge_direction), PAL_NONE, *ti, catenary_bounds[tunnelbridge_direction], IsTransparencySet(TransparencyOption::Catenary));
			}
		} else {
			const RailTypeInfo *rti = GetRailTypeInfo(GetRailType(ti->tile));
			if (rti->UsesOverlay()) {
				SpriteID surface = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Tunnel);
				if (surface != 0) DrawGroundSprite(surface + to_underlying(tunnelbridge_direction), PAL_NONE);
			}

			/* PBS debugging, draw reserved tracks darker */
			if (_game_mode != GameMode::Menu && _settings_client.gui.show_track_reservation && HasTunnelReservation(ti->tile)) {
				if (rti->UsesOverlay()) {
					SpriteID overlay = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Overlay);
					DrawGroundSprite(overlay + RTO_X + to_underlying(DiagDirToAxis(tunnelbridge_direction)), PALETTE_CRASH);
				} else {
					DrawGroundSprite(DiagDirToAxis(tunnelbridge_direction) == Axis::X ? rti->base_sprites.single_x : rti->base_sprites.single_y, PALETTE_CRASH);
				}
			}

			if (HasRailCatenaryDrawn(GetRailType(ti->tile))) {
				/* Maybe draw pylons on the entry side */
				DrawRailCatenary(ti);

				catenary = true;
				StartSpriteCombine();
				/* Draw wire above the ramp */
				DrawRailCatenaryOnTunnel(ti);
			}
		}

		if (railtype_overlay != 0 && !catenary) StartSpriteCombine();

		AddSortableSpriteToDraw(image + 1, PAL_NONE, *ti, _tunnel_roof_bounds[tunnelbridge_direction], false);
		/* Draw railtype tunnel portal overlay if defined. */
		if (railtype_overlay != 0) AddSortableSpriteToDraw(railtype_overlay + to_underlying(tunnelbridge_direction), PAL_NONE, *ti, _tunnel_roof_bounds[tunnelbridge_direction], false);

		if (catenary || railtype_overlay != 0) EndSpriteCombine();

		/* Add helper BB for sprite sorting that separates the tunnel from things beside of it. */
		AddSortableSpriteToDraw(SPR_EMPTY_BOUNDING_BOX, PAL_NONE, *ti, rear_sep[tunnelbridge_direction]);
		AddSortableSpriteToDraw(SPR_EMPTY_BOUNDING_BOX, PAL_NONE, *ti, front_sep[tunnelbridge_direction]);

		/* Draw signals for tunnel. */
		if (IsTunnelBridgeWithSignalSimulation(ti->tile)) DrawTunnelBridgeRampSignal(ti);

		DrawBridgeMiddle(ti);
	} else { // IsBridge(ti->tile)
		if (transport_type == TransportType::Road && IsRoadCustomBridgeHead(ti->tile)) {
			DrawRoadBitsTunnelBridge(ti);
			DrawBridgeMiddle(ti);
			return;
		}
		if (transport_type == TransportType::Rail && IsRailCustomBridgeHead(ti->tile)) {
			const RailTypeInfo *rti = GetRailTypeInfo(GetRailType(ti->tile));
			DrawTrackBits(ti, GetCustomBridgeHeadTrackBits(ti->tile));
			if (_display_opt.Test(DisplayOption::FullDetail)) {
				extern void DrawTrackDetails(const TileInfo *ti, const RailTypeInfo *rti, const RailGroundType rgt, PaletteID pal);
				DrawTrackDetails(ti, rti, GetTunnelBridgeGroundType(ti->tile), GetCompanyPalette(GetTileOwner(ti->tile)));
			}
			if (HasRailCatenaryDrawn(GetRailType(ti->tile), GetTileSecondaryRailTypeIfValid(ti->tile))) {
				DrawRailCatenary(ti);
			}

			if (IsTunnelBridgeWithSignalSimulation(ti->tile)) {
				extern void DrawSingleSignal(TileIndex tile, const RailTypeInfo *rti, Track track, SignalState condition,
						SignalOffsets image, uint pos, SignalType type, SignalVariant variant, const TraceRestrictProgram *prog, CustomSignalSpriteContext context);

				DiagDirection dir = GetTunnelBridgeDirection(ti->tile);
				SignalVariant variant = IsTunnelBridgeSemaphore(ti->tile) ? SignalVariant::Semaphore : SignalVariant::Electric;

				Track t = FindFirstTrack(GetAcrossTunnelBridgeTrackBits(ti->tile));
				auto draw_signals = [&](uint position, SignalOffsets image, DiagDirection towards) {
					if (dir == towards) {
						/* flip signal directions */
						position ^= 1;
						image = (SignalOffsets)(image ^ 1);
					}
					const TraceRestrictProgram *prog = IsTunnelBridgeRestrictedSignal(ti->tile) ? GetExistingTraceRestrictProgram(ti->tile, t) : nullptr;
					if (IsTunnelBridgeSignalSimulationEntrance(ti->tile)) {
						CustomSignalSpriteContext ctx = { CSSC_TUNNEL_BRIDGE_ENTRANCE };
						DrawSingleSignal(ti->tile, rti, t, GetTunnelBridgeEntranceSignalState(ti->tile), image, position, SignalType::Block, variant, prog, ctx);
					}
					if (IsTunnelBridgeSignalSimulationExit(ti->tile)) {
						SignalType type = SignalType::Block;
						if (IsTunnelBridgePBS(ti->tile)) {
							type = IsTunnelBridgeSignalSimulationEntrance(ti->tile) ? SignalType::Path : SignalType::PathOneWay;
						}
						CustomSignalSpriteContext ctx = { CSSC_TUNNEL_BRIDGE_EXIT };
						DrawSingleSignal(ti->tile, rti, t, GetTunnelBridgeExitSignalState(ti->tile), (SignalOffsets)(image ^ 1), position ^ 1, type, variant, prog, ctx);
					}
				};
				switch (t) {
					default: NOT_REACHED();
					case TRACK_X:     draw_signals( 8, SIGNAL_TO_SOUTHWEST, DiagDirection::SW); break;
					case TRACK_Y:     draw_signals(10, SIGNAL_TO_SOUTHEAST, DiagDirection::NW); break;
					case TRACK_UPPER: draw_signals( 4, SIGNAL_TO_WEST,      DiagDirection::NW); break;
					case TRACK_LOWER: draw_signals( 6, SIGNAL_TO_WEST,      DiagDirection::SW); break;
					case TRACK_LEFT:  draw_signals( 0, SIGNAL_TO_NORTH,     DiagDirection::NW); break;
					case TRACK_RIGHT: draw_signals( 2, SIGNAL_TO_NORTH,     DiagDirection::NE); break;
				}
			}

			DrawBridgeMiddle(ti);
			return;
		}

		const PalSpriteID *psid;
		int base_offset;
		bool ice = HasTunnelBridgeSnowOrDesert(ti->tile);

		if (transport_type == TransportType::Rail) {
			base_offset = GetRailTypeInfo(GetRailType(ti->tile))->bridge_offset;
			assert(base_offset != 8); // This one is used for roads
		} else {
			base_offset = 8;
		}

		/* as the lower 3 bits are used for other stuff, make sure they are clear */
		assert( (base_offset & 0x07) == 0x00);

		DrawFoundation(ti, GetBridgeFoundation(ti->tileh, DiagDirToAxis(tunnelbridge_direction)));
		bool is_custom_layout = false; // Set if rail/road bridge uses a custom layout.

		/* HACK Wizardry to convert the bridge ramp direction into a sprite offset */
		base_offset += (6 - to_underlying(tunnelbridge_direction)) % 4;

		/* Table number BRIDGE_PIECE_HEAD always refers to the bridge heads for any bridge type */
		if (transport_type != TransportType::Water) {
			BridgeType bridge_type = GetBridgeType(ti->tile);
			if (ti->tileh == SLOPE_FLAT) base_offset += 4; // sloped bridge head
			psid = &GetBridgeSpriteTable(bridge_type, BRIDGE_PIECE_HEAD)[base_offset];
			is_custom_layout = BridgeHasCustomSpriteTable(bridge_type, BRIDGE_PIECE_HEAD);
		} else {
			psid = _aqueduct_sprites + base_offset;
		}

		if (!ice) {
			TileIndex next = ti->tile + TileOffsByDiagDir(tunnelbridge_direction);
			if (ti->tileh != SLOPE_FLAT && ti->z == 0 && HasTileWaterClass(next) && GetWaterClass(next) == WaterClass::Sea) {
				DrawShoreTile(ti->tileh);
			} else {
				DrawClearLandTile(ti, 3);
			}
		} else {
			DrawGroundSprite(SPR_FLAT_SNOW_DESERT_TILE + SlopeToSpriteOffset(ti->tileh), PAL_NONE);
		}

		/* draw ramp */

		/* Draw Trambits and PBS Reservation as SpriteCombine */
		if (transport_type == TransportType::Road || transport_type == TransportType::Rail) StartSpriteCombine();

		/* HACK set the height of the BB of a sloped ramp to 1 so a vehicle on
		 * it doesn't disappear behind it
		 */
		/* Bridge heads are drawn solid no matter how invisibility/transparency is set */
		AddSortableSpriteToDraw(psid->sprite, psid->pal, *ti, {{}, {TILE_SIZE, TILE_SIZE, static_cast<uint8_t>(ti->tileh == SLOPE_FLAT ? 0 : TILE_HEIGHT)}, {}});

		if (transport_type == TransportType::Road) {
			uint offset = to_underlying(tunnelbridge_direction);
			int z = ti->z;
			if (ti->tileh != SLOPE_FLAT) {
				offset = (offset + 1) & 1;
				z += TILE_HEIGHT;
			} else {
				offset += 2;
			}

			/* DrawBridgeRoadBits() calls EndSpriteCombine() and StartSpriteCombine() */
			DrawBridgeRoadBits(ti->tile, ti->x, ti->y, z, offset, true, is_custom_layout);

			EndSpriteCombine();
		} else if (transport_type == TransportType::Rail) {
			const RailTypeInfo *rti = GetRailTypeInfo(GetRailType(ti->tile));
			if (is_custom_layout || rti->UsesOverlay()) {
				SpriteID surface = rti->UsesOverlay() ? GetCustomRailSprite(rti, ti->tile, RailSpriteType::Bridge) : rti->base_sprites.bridge_deck;
				if (surface != 0) {
					if (HasBridgeFlatRamp(ti->tileh, DiagDirToAxis(tunnelbridge_direction))) {
						AddSortableSpriteToDraw(surface + ((DiagDirToAxis(tunnelbridge_direction) == Axis::X) ? RTBO_X : RTBO_Y), PAL_NONE, *ti, {{0, 0, TILE_HEIGHT}, {TILE_SIZE, TILE_SIZE, 0}, {}});
					} else {
						AddSortableSpriteToDraw(surface + RTBO_SLOPE + to_underlying(tunnelbridge_direction), PAL_NONE, *ti, {{}, {TILE_SIZE, TILE_SIZE, TILE_HEIGHT}, {}});
					}
				}
			}

			/* PBS debugging, draw reserved tracks darker */
			if (_game_mode != GameMode::Menu && _settings_client.gui.show_track_reservation && GetBridgeReservationTrackBits(ti->tile) != TRACK_BIT_NONE) {
				if (rti->UsesOverlay()) {
					SpriteID overlay = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Overlay);
					if (HasBridgeFlatRamp(ti->tileh, DiagDirToAxis(tunnelbridge_direction))) {
						AddSortableSpriteToDraw(overlay + RTO_X + to_underlying(DiagDirToAxis(tunnelbridge_direction)), PALETTE_CRASH, *ti, {{0, 0, TILE_HEIGHT}, {TILE_SIZE, TILE_SIZE, 0}, {}});
					} else {
						AddSortableSpriteToDraw(overlay + RTO_SLOPE_NE + to_underlying(tunnelbridge_direction), PALETTE_CRASH, *ti, {{}, {TILE_SIZE, TILE_SIZE, TILE_HEIGHT}, {}});
					}
				} else {
					if (HasBridgeFlatRamp(ti->tileh, DiagDirToAxis(tunnelbridge_direction))) {
						AddSortableSpriteToDraw(DiagDirToAxis(tunnelbridge_direction) == Axis::X ? rti->base_sprites.single_x : rti->base_sprites.single_y, PALETTE_CRASH, *ti, {{0, 0, TILE_HEIGHT}, {TILE_SIZE, TILE_SIZE, 0}, {}});
					} else {
						AddSortableSpriteToDraw(rti->base_sprites.single_sloped + to_underlying(tunnelbridge_direction), PALETTE_CRASH, *ti, {{}, {TILE_SIZE, TILE_SIZE, TILE_HEIGHT}, {}});
					}
				}
			}

			EndSpriteCombine();
			if (HasRailCatenaryDrawn(GetRailType(ti->tile))) {
				DrawRailCatenary(ti);
			}
		}

		/* Draw signals for bridge ramps. */
		if (IsTunnelBridgeWithSignalSimulation(ti->tile)) DrawTunnelBridgeRampSignal(ti);

		DrawBridgeMiddle(ti);
	}
}


/**
 * Compute bridge piece. Computes the bridge piece to display depending on the position inside the bridge.
 * bridges pieces sequence (middle parts).
 * Note that it is not covering the bridge heads, which are always referenced by the same sprite table.
 * bridge len 1: BRIDGE_PIECE_NORTH
 * bridge len 2: BRIDGE_PIECE_NORTH  BRIDGE_PIECE_SOUTH
 * bridge len 3: BRIDGE_PIECE_NORTH  BRIDGE_PIECE_MIDDLE_ODD   BRIDGE_PIECE_SOUTH
 * bridge len 4: BRIDGE_PIECE_NORTH  BRIDGE_PIECE_INNER_NORTH  BRIDGE_PIECE_INNER_SOUTH  BRIDGE_PIECE_SOUTH
 * bridge len 5: BRIDGE_PIECE_NORTH  BRIDGE_PIECE_INNER_NORTH  BRIDGE_PIECE_MIDDLE_EVEN  BRIDGE_PIECE_INNER_SOUTH  BRIDGE_PIECE_SOUTH
 * bridge len 6: BRIDGE_PIECE_NORTH  BRIDGE_PIECE_INNER_NORTH  BRIDGE_PIECE_INNER_SOUTH  BRIDGE_PIECE_INNER_NORTH  BRIDGE_PIECE_INNER_SOUTH  BRIDGE_PIECE_SOUTH
 * bridge len 7: BRIDGE_PIECE_NORTH  BRIDGE_PIECE_INNER_NORTH  BRIDGE_PIECE_INNER_SOUTH  BRIDGE_PIECE_MIDDLE_ODD   BRIDGE_PIECE_INNER_NORTH  BRIDGE_PIECE_INNER_SOUTH  BRIDGE_PIECE_SOUTH
 * #0 - always as first, #1 - always as last (if len>1)
 * #2,#3 are to pair in order
 * for odd bridges: #5 is going in the bridge middle if on even position, #4 on odd (counting from 0)
 * @param north Northernmost tile of bridge
 * @param south Southernmost tile of bridge
 * @return Index of bridge piece
 */
static BridgePieces CalcBridgePiece(uint north, uint south)
{
	if (north == 1) {
		return BRIDGE_PIECE_NORTH;
	} else if (south == 1) {
		return BRIDGE_PIECE_SOUTH;
	} else if (north < south) {
		return north & 1 ? BRIDGE_PIECE_INNER_SOUTH : BRIDGE_PIECE_INNER_NORTH;
	} else if (north > south) {
		return south & 1 ? BRIDGE_PIECE_INNER_NORTH : BRIDGE_PIECE_INNER_SOUTH;
	} else {
		return north & 1 ? BRIDGE_PIECE_MIDDLE_EVEN : BRIDGE_PIECE_MIDDLE_ODD;
	}
}

BridgePiecePillarFlags GetBridgeTilePillarFlags(TileIndex tile, TileIndex northern_bridge_end, TileIndex southern_bridge_end, BridgeType bridge_type, TransportType bridge_transport_type)
{
	if (bridge_transport_type == TransportType::Water) return BPPF_ALL_CORNERS;

	BridgePieces piece = CalcBridgePiece(
		GetTunnelBridgeLength(tile, northern_bridge_end) + 1,
		GetTunnelBridgeLength(tile, southern_bridge_end) + 1
	);
	assert(piece < BRIDGE_PIECE_HEAD);

	const BridgeSpec *spec = GetBridgeSpec(bridge_type);
	const Axis axis = TileX(northern_bridge_end) == TileX(southern_bridge_end) ? Axis::Y : Axis::X;
	if (!HasBit(spec->ctrl_flags, BSCF_INVALID_PILLAR_FLAGS)) {
		return (BridgePiecePillarFlags) spec->pillar_flags[piece * 2 + (axis == Axis::X ? 1 : 0)];
	} else {
		uint base_offset;
		if (bridge_transport_type == TransportType::Rail) {
			base_offset = GetRailTypeInfo(GetRailType(southern_bridge_end))->bridge_offset;
		} else {
			base_offset = 8;
		}

		const PalSpriteID *psid = &GetBridgeSpriteTable(bridge_type, piece)[base_offset];
		if (axis == Axis::Y) psid += 4;
		return (BridgePiecePillarFlags) (psid[2].sprite != 0 ? BPPF_ALL_CORNERS : 0);
	}
}

BridgePieceDebugInfo GetBridgePieceDebugInfo(TileIndex tile)
{
	TileIndex rampnorth = GetNorthernBridgeEnd(tile);
	TileIndex rampsouth = GetSouthernBridgeEnd(tile);

	BridgePieces piece = CalcBridgePiece(
		GetTunnelBridgeLength(tile, rampnorth) + 1,
		GetTunnelBridgeLength(tile, rampsouth) + 1
	);
	BridgePiecePillarFlags pillar_flags = GetBridgeTilePillarFlags(tile, rampnorth, rampsouth, GetBridgeType(rampnorth), GetTunnelBridgeTransportType(rampnorth));
	const Axis axis = TileX(rampnorth) == TileX(rampsouth) ? Axis::Y : Axis::X;
	uint pillar_index = piece * 2 + (axis == Axis::Y ? 1 : 0);
	return { piece, pillar_flags, pillar_index };
}

/**
 * Draw the middle bits of a bridge.
 * @param ti Tile information of the tile to draw it on.
 */
void DrawBridgeMiddle(const TileInfo *ti)
{
	/* Sectional view of bridge bounding boxes:
	 *
	 *  1           2                                1,2 = SpriteCombine of Bridge front/(back&floor) and RoadCatenary
	 *  1           2                                  3 = empty helper BB
	 *  1     7     2                                4,5 = pillars under higher bridges
	 *  1 6 88888 6 2                                  6 = elrail-pylons
	 *  1 6 88888 6 2                                  7 = elrail-wire
	 *  1 6 88888 6 2  <- TILE_HEIGHT                  8 = rail-vehicle on bridge
	 *  3333333333333  <- BB_Z_SEPARATOR
	 *                 <- unused
	 *    4       5    <- BB_HEIGHT_UNDER_BRIDGE
	 *    4       5
	 *    4       5
	 *
	 */

	if (!IsBridgeAbove(ti->tile)) return;

	TileIndex rampnorth = GetNorthernBridgeEnd(ti->tile);
	TileIndex rampsouth = GetSouthernBridgeEnd(ti->tile);
	if (_underground_rail_view && GetBridgeHeight(rampnorth) > _rail_slice_level &&
			(GetTileMaxZ(rampnorth) > _rail_slice_level || GetTileMaxZ(rampsouth) > _rail_slice_level)) return;
	TransportType transport_type = GetTunnelBridgeTransportType(rampsouth);
	bool is_custom_layout; // Set if rail/road bridge uses a custom layout.

	Axis axis = GetBridgeAxis(ti->tile);
	BridgePieces piece = CalcBridgePiece(
		GetTunnelBridgeLength(ti->tile, rampnorth) + 1,
		GetTunnelBridgeLength(ti->tile, rampsouth) + 1
	);

	const PalSpriteID *psid;
	bool drawfarpillar;
	if (transport_type != TransportType::Water) {
		BridgeType type =  GetBridgeType(rampsouth);
		drawfarpillar = !HasBit(GetBridgeSpec(type)->flags, 0);

		uint base_offset;
		if (transport_type == TransportType::Rail) {
			base_offset = GetRailTypeInfo(GetRailType(rampsouth))->bridge_offset;
		} else {
			base_offset = 8;
		}

		psid = &GetBridgeSpriteTable(type, piece)[base_offset];
		is_custom_layout = BridgeHasCustomSpriteTable(type, piece);
	} else {
		drawfarpillar = true;
		psid = _aqueduct_sprites;
		is_custom_layout = false;
	}

	if (axis != Axis::X) psid += 4;

	int x = ti->x;
	int y = ti->y;
	uint bridge_z = GetBridgePixelHeight(rampsouth);
	int z = bridge_z - BRIDGE_Z_START;


	/* Add a bounding box that separates the bridge from things below it. */
	ViewportSortableSpriteSpecialFlags special_flags = VSSF_NONE;
	const TrackBits tracks_below = IsDiagonalRailStationTile(ti->tile) ? GetRailStationTrackBits(ti->tile) :
			IsPlainRailTile(ti->tile) ? GetTrackBits(ti->tile) : TRACK_BIT_NONE;
	if ((tracks_below & (TRACK_BIT_LEFT | TRACK_BIT_RIGHT | TRACK_BIT_LOWER)) != TRACK_BIT_NONE) {
		/* Problematic diagonal rail track is underneath this bridge */
		special_flags = VSSSF_SORT_SPECIAL | VSSSF_SORT_SORT_BRIDGE_BB;
	}
	AddSortableSpriteToDraw(SPR_EMPTY_BOUNDING_BOX, PAL_NONE, x, y, bridge_z - TILE_HEIGHT + BB_Z_SEPARATOR, {{}, {TILE_SIZE, TILE_SIZE, 1}, {}}, false, nullptr, special_flags);

	/* Draw Trambits as SpriteCombine */
	if (transport_type == TransportType::Road || transport_type == TransportType::Rail) StartSpriteCombine();

	const BridgeJunction *junction = (transport_type == TransportType::Rail) ? GetBridgeJunctionConst(ti->tile) : nullptr;
	const DiagDirection near_side = (axis == Axis::X) ? DiagDirection::SE : DiagDirection::SW;
	const DiagDirection far_side = ReverseDiagDir(near_side);
	const bool hide_far_rail = (junction != nullptr) && IsBridgeJunctionConnectionSide(*junction, far_side);
	const bool hide_near_rail = (junction != nullptr) && IsBridgeJunctionConnectionSide(*junction, near_side);

	/* Draw floor and far part of bridge*/
	if (!IsInvisibilitySet(TransparencyOption::Bridges)) {
		if (junction != nullptr && (hide_far_rail || hide_near_rail)) {
			AddSortableSpriteToDraw(SPR_FLAT_BARE_LAND, PAL_NONE, x, y, bridge_z, {{}, {TILE_SIZE, TILE_SIZE, 0}, {}}, IsTransparencySet(TransparencyOption::Bridges));
		} else if (axis == Axis::X) {
			AddSortableSpriteToDraw(psid->sprite, psid->pal, x, y, z, {{0, 0, BRIDGE_Z_START}, {TILE_SIZE, 1, 40}, {0, 0, -BRIDGE_Z_START}}, IsTransparencySet(TransparencyOption::Bridges));
		} else {
			AddSortableSpriteToDraw(psid->sprite, psid->pal, x, y, z, {{0, 0, BRIDGE_Z_START}, {1, TILE_SIZE, 40}, {0, 0, -BRIDGE_Z_START}}, IsTransparencySet(TransparencyOption::Bridges));
		}
	}

	psid++;

	if (transport_type == TransportType::Road) {
		const bool show_stop = GetBridgeRoadStop(ti->tile).rs != nullptr &&
				!IsInvisibilitySet(TransparencyOption::Bridges) && !IsInvisibilitySet(TransparencyOption::Buildings);
		/* DrawBridgeRoadBits() calls EndSpriteCombine() and StartSpriteCombine() */
		DrawBridgeRoadBits(rampsouth, x, y, bridge_z, to_underlying(OtherAxis(axis)), false, is_custom_layout, show_stop ? ti : nullptr);
	} else if (transport_type == TransportType::Rail) {
		const RailTypeInfo *rti = GetRailTypeInfo(GetRailType(rampsouth));
		if (junction != nullptr) {
			if (!IsInvisibilitySet(TransparencyOption::Bridges)) {
				const SpriteID track_sprites[] = {
					rti->base_sprites.single_x, rti->base_sprites.single_y,
					rti->base_sprites.single_n, rti->base_sprites.single_s,
					rti->base_sprites.single_w, rti->base_sprites.single_e,
				};
				const TrackBits res_bits = (_game_mode != GameMode::Menu && _settings_client.gui.show_track_reservation) ? junction->reserved : TRACK_BIT_NONE;
				const bool transparent = IsTransparencySet(TransparencyOption::Bridges);
				for (uint i = 0; i < 6; ++i) {
					if (!HasBit(junction->tracks, i)) continue;
					const PaletteID pal = HasBit(res_bits, i) ? PALETTE_CRASH : PAL_NONE;
					AddSortableSpriteToDraw(track_sprites[i], pal, x, y, bridge_z, {{}, {TILE_SIZE, TILE_SIZE, 0}, {}}, transparent);
				}
			}
		} else {
			if ((is_custom_layout || rti->UsesOverlay()) && !IsInvisibilitySet(TransparencyOption::Bridges)) {
				SpriteID surface = rti->UsesOverlay() ? GetCustomRailSprite(rti, rampsouth, RailSpriteType::Bridge, TileContext::OnBridge) : rti->base_sprites.bridge_deck;
				if (surface != 0) {
					AddSortableSpriteToDraw(surface + to_underlying(axis), PAL_NONE, x, y, bridge_z, {{}, {TILE_SIZE, TILE_SIZE, 0}, {}}, IsTransparencySet(TransparencyOption::Bridges));
				}
			}

			if (_game_mode != GameMode::Menu && _settings_client.gui.show_track_reservation && !IsInvisibilitySet(TransparencyOption::Bridges)
					&& !IsTunnelBridgeWithSignalSimulation(rampnorth) && IsBridgeRailMiddleTileReserved(ti->tile, rampnorth, rampsouth)) {
				if (rti->UsesOverlay()) {
					SpriteID overlay = GetCustomRailSprite(rti, rampnorth, RailSpriteType::Overlay, TileContext::OnBridge);
					AddSortableSpriteToDraw(overlay + RTO_X + to_underlying(axis), PALETTE_CRASH, ti->x, ti->y, bridge_z, {{}, {TILE_SIZE, TILE_SIZE, 0}, {}}, IsTransparencySet(TransparencyOption::Bridges));
				} else {
					AddSortableSpriteToDraw(axis == Axis::X ? rti->base_sprites.single_x : rti->base_sprites.single_y, PALETTE_CRASH, ti->x, ti->y, bridge_z, {{}, {TILE_SIZE, TILE_SIZE, 0}, {}}, IsTransparencySet(TransparencyOption::Bridges));
				}
			}
		}

		EndSpriteCombine();

		if (IsRailBridgeDeckBuildMode() && !IsInvisibilitySet(TransparencyOption::Bridges) &&
				GetRailBridgeDeckEditHeight() == static_cast<int>(GetBridgeHeight(rampnorth)) &&
				GetTileOwner(rampnorth) == _local_company &&
				GetBridgePlatform(ti->tile) == nullptr && GetBridgeWaypoint(ti->tile) == nullptr &&
				!IsTunnelBridgeWithSignalSimulation(rampnorth) && !IsTunnelBridgeWithSignalSimulation(rampsouth)) {
			const PaletteID zone_pal = IsRailBridgeDeckFlashPhase() ? SPR_ZONING_INNER_HIGHLIGHT_GREEN : SPR_ZONING_INNER_HIGHLIGHT_LIGHT_BLUE;
			AddSortableSpriteToDraw(SPR_SELECT_TILE, zone_pal, x, y, bridge_z + 7, {{0, 0, 44}, {TILE_SIZE, TILE_SIZE, 1}, {0, 0, -44}});
		}

		if (!IsInvisibilitySet(TransparencyOption::Bridges) && !IsInvisibilitySet(TransparencyOption::Buildings)) {
			if (auto *wp = GetBridgeWaypoint(ti->tile); wp != nullptr) {
				TileInfo deck = *ti;
				deck.z = bridge_z;
				deck.tileh = SLOPE_FLAT;
				DrawBuriedPlatform(deck, GetRailType(rampsouth), axis, *wp, wp->GetBridgeWaypointStyle(ti->tile));
				DrawBridgeWaypointSelection(deck, wp);
			} else if (const Station *platform = GetBridgePlatform(ti->tile); platform != nullptr) {
				const bool transparent = IsTransparencySet(TransparencyOption::Buildings) || IsTransparencySet(TransparencyOption::Bridges);
				PaletteID palette = GetCompanyPalette(platform->owner);
				TileInfo deck = *ti;
				deck.z = bridge_z;
				deck.tileh = SLOPE_FLAT;
				if (DrawBridgePlatformStyle(deck, GetRailType(rampsouth), axis, *platform)) {
					/* Drawn at rail height using the selected station layout. */
				} else if (axis == Axis::X) {
					AddSortableSpriteToDraw(SPR_RAIL_PLATFORM_X_REAR, palette, x, y, bridge_z, {{}, {16, 5, 2}, {}}, transparent);
					AddSortableSpriteToDraw(SPR_RAIL_PLATFORM_X_FRONT, palette, x, y + 11, bridge_z, {{}, {16, 5, 2}, {}}, transparent);
				} else {
					AddSortableSpriteToDraw(SPR_RAIL_PLATFORM_Y_REAR, palette, x, y, bridge_z, {{}, {5, 16, 2}, {}}, transparent);
					AddSortableSpriteToDraw(SPR_RAIL_PLATFORM_Y_FRONT, palette, x + 11, y, bridge_z, {{}, {5, 16, 2}, {}}, transparent);
				}
			}
		}

		if (HasRailCatenaryDrawn(GetRailType(rampsouth))) {
			DrawRailCatenaryOnBridge(ti);
		}
		if (!IsInvisibilitySet(TransparencyOption::Bridges) || _settings_client.gui.always_show_bridge_middle_signals) {
			if (IsTunnelBridgeSignalSimulationEntrance(rampsouth)) DrawBridgeSignalOnMiddlePart(ti, rampsouth, rampnorth, z);
			if (IsTunnelBridgeSignalSimulationEntrance(rampnorth)) DrawBridgeSignalOnMiddlePart(ti, rampnorth, rampsouth, z);
		}
	}

	/* draw roof, the component of the bridge which is logically between the vehicle and the camera */
	if (!IsInvisibilitySet(TransparencyOption::Bridges)) {
		if (axis == Axis::X) {
			y += 12;
			if (!hide_near_rail && (psid->sprite & SPRITE_MASK)) AddSortableSpriteToDraw(psid->sprite, psid->pal, x, y, z, {{0, 3, BRIDGE_Z_START}, {TILE_SIZE, 1, 40}, {0, -3, -BRIDGE_Z_START}}, IsTransparencySet(TransparencyOption::Bridges));
		} else {
			x += 12;
			if (!hide_near_rail && (psid->sprite & SPRITE_MASK)) AddSortableSpriteToDraw(psid->sprite, psid->pal, x, y, z, {{3, 0, BRIDGE_Z_START}, {1, TILE_SIZE, 40}, {-3, 0, -BRIDGE_Z_START}}, IsTransparencySet(TransparencyOption::Bridges));
		}
	}

	/* Draw TramFront as SpriteCombine */
	if (transport_type == TransportType::Road) EndSpriteCombine();

	/* Do not draw anything more if bridges are invisible */
	if (IsInvisibilitySet(TransparencyOption::Bridges)) return;

	psid++;
	DrawBridgePillars(*psid, ti, axis, drawfarpillar, x, y, z);
}


/** @copydoc GetSlopePixelZProc */
static int GetSlopePixelZ_TunnelBridge(TileIndex tile, uint x, uint y, bool ground_vehicle)
{
	auto [tileh, z] = GetTilePixelSlope(tile);

	x &= 0xF;
	y &= 0xF;

	if (IsTunnel(tile)) {
		/* In the tunnel entrance? */
		if (ground_vehicle) return z;
	} else { // IsBridge(tile)
		if (IsCustomBridgeHeadTile(tile)) {
			return z + TILE_HEIGHT + (IsSteepSlope(tileh) ? TILE_HEIGHT : 0);
		}

		DiagDirection dir = GetTunnelBridgeDirection(tile);
		z += ApplyPixelFoundationToSlope(GetBridgeFoundation(tileh, DiagDirToAxis(dir)), tileh);

		/* On the bridge ramp? */
		if (ground_vehicle) {
			if (tileh != SLOPE_FLAT) return z + TILE_HEIGHT;

			switch (dir) {
				default: NOT_REACHED();
				case DiagDirection::NE: tileh = SLOPE_NE; break;
				case DiagDirection::SE: tileh = SLOPE_SE; break;
				case DiagDirection::SW: tileh = SLOPE_SW; break;
				case DiagDirection::NW: tileh = SLOPE_NW; break;
			}
		}
	}

	return z + GetPartialPixelZ(x, y, tileh);
}

/** @copydoc GetFoundationProc */
static Foundation GetFoundation_TunnelBridge(TileIndex tile, Slope tileh)
{
	if (IsCustomBridgeHeadTile(tile)) return Foundation::Leveled;
	return IsTunnel(tile) ? Foundation::None : GetBridgeFoundation(tileh, DiagDirToAxis(GetTunnelBridgeDirection(tile)));
}

/** @copydoc GetTileDescProc */
static void GetTileDesc_TunnelBridge(TileIndex tile, TileDesc &td)
{
	TransportType tt = GetTunnelBridgeTransportType(tile);

	if (IsTunnel(tile)) {
		if (Tunnel::GetByTile(tile)->is_chunnel) {
			td.str = (tt == TransportType::Rail) ? IsTunnelBridgeWithSignalSimulation(tile) ? STR_LAI_TUNNEL_DESCRIPTION_RAILROAD_SIGNAL_CHUNNEL : STR_LAI_TUNNEL_DESCRIPTION_RAILROAD_CHUNNEL : STR_LAI_TUNNEL_DESCRIPTION_ROAD_CHUNNEL;
		} else {
			td.str = (tt == TransportType::Rail) ? IsTunnelBridgeWithSignalSimulation(tile) ? STR_LAI_TUNNEL_DESCRIPTION_RAILROAD_SIGNAL : STR_LAI_TUNNEL_DESCRIPTION_RAILROAD : STR_LAI_TUNNEL_DESCRIPTION_ROAD;
		}
	} else { // IsBridge(tile)
		td.str = (tt == TransportType::Water) ? STR_LAI_BRIDGE_DESCRIPTION_AQUEDUCT : IsTunnelBridgeWithSignalSimulation(tile) ? STR_LAI_BRIDGE_DESCRIPTION_RAILROAD_SIGNAL : GetBridgeSpec(GetBridgeType(tile))->transport_name[to_underlying(tt)];
	}

	if (tt == TransportType::Rail) {
		uint8_t style = GetTunnelBridgeSignalStyle(tile);
		if (style > 0) {
			/* Add suffix about signal style */
			td.dparam[0] = td.str;
			td.dparam[1] = _new_signal_styles[style - 1].name;
			td.str = STR_LAI_RAIL_DESCRIPTION_TRACK_SIGNAL_STYLE;
		}
		if (IsTunnelBridgeWithSignalSimulation(tile) && IsTunnelBridgeRestrictedSignal(tile)) {
			td.dparam[3] = td.dparam[2];
			td.dparam[2] = td.dparam[1];
			td.dparam[1] = td.dparam[0];
			td.dparam[0] = td.str;
			td.str = STR_LAI_RAIL_DESCRIPTION_RESTRICTED_SIGNAL;
		}
	}
	td.owner[0] = GetTileOwner(tile);

	if (tt == TransportType::Road) {
		Owner road_owner = INVALID_OWNER;
		Owner tram_owner = INVALID_OWNER;
		RoadType road_rt = GetRoadTypeRoad(tile);
		RoadType tram_rt = GetRoadTypeTram(tile);
		if (road_rt != INVALID_ROADTYPE) {
			const RoadTypeInfo *rti = GetRoadTypeInfo(road_rt);
			td.roadtype = rti->strings.name;
			td.road_speed = rti->max_speed / 2;
			road_owner = GetRoadOwner(tile, RoadTramType::Road);
		}
		if (tram_rt != INVALID_ROADTYPE) {
			const RoadTypeInfo *rti = GetRoadTypeInfo(tram_rt);
			td.tramtype = rti->strings.name;
			td.tram_speed = rti->max_speed / 2;
			tram_owner = GetRoadOwner(tile, RoadTramType::Tram);
		}

		/* Is there a mix of owners? */
		if ((tram_owner != INVALID_OWNER && tram_owner != td.owner[0]) ||
				(road_owner != INVALID_OWNER && road_owner != td.owner[0])) {
			uint i = 1;
			if (road_owner != INVALID_OWNER) {
				td.owner_type[i] = STR_LAND_AREA_INFORMATION_ROAD_OWNER;
				td.owner[i] = road_owner;
				i++;
			}
			if (tram_owner != INVALID_OWNER) {
				td.owner_type[i] = STR_LAND_AREA_INFORMATION_TRAM_OWNER;
				td.owner[i] = tram_owner;
			}
		}

		if (!IsTunnel(tile)) {
			uint16_t spd = GetBridgeSpec(GetBridgeType(tile))->speed;
			/* road speed special-cases 0 as unlimited, hides display of limit etc. */
			if (spd == UINT16_MAX) spd = 0;
			if (road_rt != INVALID_ROADTYPE && (td.road_speed == 0 || spd < td.road_speed)) td.road_speed = spd;
			if (tram_rt != INVALID_ROADTYPE && (td.tram_speed == 0 || spd < td.tram_speed)) td.tram_speed = spd;
		}
	}

	if (tt == TransportType::Rail) {
		RailType rt = GetRailType(tile);
		const RailTypeInfo *rti = GetRailTypeInfo(rt);
		td.rail_speed = rti->max_speed;
		td.railtype = rti->strings.name;
		RailType secondary_rt = GetTileSecondaryRailTypeIfValid(tile);
		if (secondary_rt != rt && secondary_rt != INVALID_RAILTYPE) {
			const RailTypeInfo *secondary_rti = GetRailTypeInfo(secondary_rt);
			td.rail_speed2 = secondary_rti->max_speed;
			td.railtype2 = secondary_rti->strings.name;
		}

		if (!IsTunnel(tile)) {
			uint16_t spd = GetBridgeSpec(GetBridgeType(tile))->speed;
			/* rail speed special-cases 0 as unlimited, hides display of limit etc. */
			if (spd == UINT16_MAX) spd = 0;
			if (td.rail_speed == 0 || spd < td.rail_speed) {
				td.rail_speed = spd;
			}
		}
	}
}

static const DiagDirectionIndexArray<std::array<RailGroundType, 5>> _tunnel_bridge_fence_table = {{{
	{ // DiagDirection::NE
		RailGroundType::FenceNW,
		RailGroundType::FenceSE,
		RailGroundType::FenceSW,
		RailGroundType::FenceVert2,
		RailGroundType::FenceHoriz1,
	},
	{ // DiagDirection::SE
		RailGroundType::FenceNW,
		RailGroundType::FenceNE,
		RailGroundType::FenceSW,
		RailGroundType::FenceVert2,
		RailGroundType::FenceHoriz2,
	},
	{ // DiagDirection::SW
		RailGroundType::FenceNW,
		RailGroundType::FenceSE,
		RailGroundType::FenceNE,
		RailGroundType::FenceVert1,
		RailGroundType::FenceHoriz2,
	},
	{ // DiagDirection::NW
		RailGroundType::FenceSE,
		RailGroundType::FenceNE,
		RailGroundType::FenceSW,
		RailGroundType::FenceVert1,
		RailGroundType::FenceHoriz1,
	},
}}};

RailGroundType GetTunnelBridgeGroundType(TileIndex tile)
{
	uint8_t ground_bits = GetTunnelBridgeGroundBits(tile);
	if (ground_bits == 0) return RailGroundType::Grass;
	if (ground_bits == 1) return RailGroundType::SnowOrDesert;
	if (ground_bits == 2) return RailGroundType::Barren;
	return _tunnel_bridge_fence_table[GetTunnelBridgeDirection(tile)][ground_bits - 3];
}

static uint8_t MapTunnelBridgeGroundTypeBits(TileIndex tile, RailGroundType type)
{
	uint8_t ground_bits;
	switch (type) {
		case RailGroundType::Barren:
			ground_bits = 2;
			break;

		case RailGroundType::Grass:
			ground_bits = 0;
			break;

		case RailGroundType::FenceNW:
			ground_bits = 3;
			break;

		case RailGroundType::FenceSE:
			ground_bits = GetTunnelBridgeDirection(tile) == DiagDirection::NW ? 3 : 4;
			break;

		case RailGroundType::FenceNE:
			ground_bits = GetTunnelBridgeDirection(tile) == DiagDirection::SW ? 5 : 4;
			break;

		case RailGroundType::FenceSW:
			ground_bits = 5;
			break;

		case RailGroundType::FenceVert1:
		case RailGroundType::FenceVert2:
			ground_bits = 6;
			break;

		case RailGroundType::FenceHoriz1:
		case RailGroundType::FenceHoriz2:
			ground_bits = 7;
			break;

		case RailGroundType::SnowOrDesert:
			ground_bits = 1;
			break;

		default:
			NOT_REACHED();
	}
	return ground_bits;
}

/** @copydoc TileLoopProc */
static void TileLoop_TunnelBridge(TileIndex tile)
{
	const uint8_t old_ground_bits = GetTunnelBridgeGroundBits(tile);
	bool snow_or_desert = false;
	switch (_settings_game.game_creation.landscape) {
		case LandscapeType::Arctic: {
			/* As long as we do not have a snow density, we want to use the density
			 * from the entry edge. For tunnels this is the lowest point for bridges the highest point.
			 * (Independent of foundations) */
			if (IsBridge(tile)) {
				snow_or_desert = IsTileMaxZAbove(tile, GetSnowLine());
			} else {
				snow_or_desert = IsTileZAbove(tile, GetSnowLine());
			}
			break;
		}

		case LandscapeType::Tropic:
			snow_or_desert = (GetTropicZone(tile) == TropicZone::Desert);
			break;

		default:
			break;
	}

	RailGroundType new_ground;
	if (snow_or_desert) {
		new_ground = RailGroundType::SnowOrDesert;
	} else {
		new_ground = RailGroundType::Grass;
		if (IsRailCustomBridgeHeadTile(tile) && old_ground_bits != 2) { // wait until bottom is green
			/* determine direction of fence */
			TrackBits rail = GetCustomBridgeHeadTrackBits(tile);
			extern RailGroundType RailTrackToFence(TileIndex tile, TrackBits rail);
			new_ground = RailTrackToFence(tile, rail);
		}
	}
	uint8_t ground_bits = MapTunnelBridgeGroundTypeBits(tile, new_ground);
	if (ground_bits != old_ground_bits) {
		SetTunnelBridgeGroundBits(tile, ground_bits);
		MarkTileDirtyByTile(tile);
	}
}

/** @copydoc ClickTileProc */
static bool ClickTile_TunnelBridge(TileIndex tile)
{
	if (_ctrl_pressed && IsTunnelBridgeWithSignalSimulation(tile)) {
		TrackBits trackbits = TrackdirBitsToTrackBits(GetTileTrackdirBits(tile, TransportType::Rail, 0));

		if (trackbits & TRACK_BIT_VERT) { // N-S direction
			trackbits = (_tile_fract_coords.x <= _tile_fract_coords.y) ? TRACK_BIT_RIGHT : TRACK_BIT_LEFT;
		}

		if (trackbits & TRACK_BIT_HORZ) { // E-W direction
			trackbits = (_tile_fract_coords.x + _tile_fract_coords.y <= 15) ? TRACK_BIT_UPPER : TRACK_BIT_LOWER;
		}

		Track track = FindFirstTrack(trackbits);
		if (HasTrack(GetAcrossTunnelBridgeTrackBits(tile), track)) {
			ShowTraceRestrictProgramWindow(tile, track);
			return true;
		}
	}

	/* Show vehicles found in tunnel. */
	if (IsTunnelTile(tile)) {
		TileIndex tile_end = GetOtherTunnelBridgeEnd(tile);
		VehicleType veh_type = GetTunnelBridgeTransportType(tile) == TransportType::Rail ? VehicleType::Train : VehicleType::Road;

		std::vector<const Vehicle *> candidates;
		for (TileIndex test_tile : { tile, tile_end }) {
			for (const Vehicle *v = GetFirstVehicleOnTile(test_tile, veh_type); v != nullptr; v = v->HashTileNext()) {
				if (veh_type == VehicleType::Train && IsTrainInUndergroundLayer(Train::From(v))) continue;
				if (v->IsMovingFront()) candidates.push_back(v->Primary());
			}
		}
		std::sort(candidates.begin(), candidates.end(), [&](const Vehicle *a, const Vehicle *b) {
			return a->index < b->index;
		});

		/* No more than 20 windows open */
		if (candidates.size() > 20) candidates.resize(20);

		for (const Vehicle *v : candidates) {
			ShowVehicleViewWindow(v);
		}

		if (!candidates.empty()) return true;
	}
	return false;
}

extern const TrackBits _road_trackbits[16];

/** @copydoc GetTileTrackStatusProc */
static TrackStatus GetTileTrackStatus_TunnelBridge(TileIndex tile, TransportType mode, uint sub_mode, DiagDirection side)
{
	TransportType transport_type = GetTunnelBridgeTransportType(tile);
	if (transport_type != mode || (transport_type == TransportType::Road && !HasTileRoadType(tile, static_cast<RoadTramType>(GB(sub_mode, 0, 8))))) return {};

	DiagDirection dir = GetTunnelBridgeDirection(tile);

	if (side != DiagDirection::Invalid && side == dir) return {};

	TrackBits bits;
	if (mode == TransportType::Road && IsRoadCustomBridgeHeadTile(tile)) {
		bits = _road_trackbits[GetCustomBridgeHeadRoadBits(tile, static_cast<RoadTramType>(GB(sub_mode, 0, 8))).base()];
	} else {
		bits = (mode == TransportType::Rail) ? GetTunnelBridgeTrackBits(tile) : DiagDirToDiagTrackBits(dir);
	}

	DisallowedRoadDirections drd = DRD_NONE;
	if (mode == TransportType::Road && static_cast<RoadTramType>(GB(sub_mode, 0, 8)) == RoadTramType::Road) {
		RoadCachedOneWayState rcows = GetRoadCachedOneWayState(tile);
		switch (rcows) {
			case RCOWS_NORMAL:
			case RCOWS_NON_JUNCTION_A:
			case RCOWS_NON_JUNCTION_B:
			case RCOWS_NO_ACCESS:
				drd = (DisallowedRoadDirections)rcows;
				break;

			default:
				NOT_REACHED();
		}
	}
	const uint drd_to_multiplier[DRD_END.base()] = { 0x101, 0x100, 0x1, 0x0 };
	return {static_cast<TrackdirBits>(bits * drd_to_multiplier[drd.base()]), TRACKDIR_BIT_NONE};
}

static void UpdateRoadTunnelBridgeInfrastructure(TileIndex begin, TileIndex end, bool add) {
	/* A full diagonal road has two road bits. */
	const uint half_middle_len = GetTunnelBridgeLength(begin, end) * TUNNELBRIDGE_TRACKBIT_FACTOR;
	const uint half_len = half_middle_len + (2 * TUNNELBRIDGE_TRACKBIT_FACTOR);

	for (TileIndex t : { begin, end }) {
		for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
			RoadType rt = GetRoadType(t, rtt);
			if (rt == INVALID_ROADTYPE) continue;
			Company * const c = Company::GetIfValid(GetRoadOwner(t, rtt));
			if (c != nullptr) {
				uint infra = 0;
				if (IsBridge(t)) {
					const RoadBits bits = GetCustomBridgeHeadRoadBits(t, rtt);
					infra += CountBits(bits) * TUNNELBRIDGE_TRACKBIT_FACTOR;
					if (bits.Any(DiagDirToRoadBits(GetTunnelBridgeDirection(t)))) {
						infra += half_middle_len;
					}
				} else {
					infra += half_len;
				}
				if (add) {
					c->infrastructure.road[rt] += infra;
				} else {
					c->infrastructure.road[rt] -= infra;
				}
			}
		}
	}
}

void AddRoadTunnelBridgeInfrastructure(TileIndex begin, TileIndex end) {
	UpdateRoadTunnelBridgeInfrastructure(begin, end, true);
}

void SubtractRoadTunnelBridgeInfrastructure(TileIndex begin, TileIndex end) {
	UpdateRoadTunnelBridgeInfrastructure(begin, end, false);
}

static void UpdateRailTunnelBridgeInfrastructure(Company *c, TileIndex begin, TileIndex end, bool add) {
	const uint middle_len = GetTunnelBridgeLength(begin, end) * TUNNELBRIDGE_TRACKBIT_FACTOR;

	if (c != nullptr) {
		uint primary_count = middle_len + GetTunnelBridgeHeadOnlyPrimaryRailInfrastructureCount(begin) + GetTunnelBridgeHeadOnlyPrimaryRailInfrastructureCount(end);
		if (add) {
			c->infrastructure.rail[GetRailType(begin)] += primary_count;
		} else {
			c->infrastructure.rail[GetRailType(begin)] -= primary_count;
		}

		auto add_secondary_railtype = [&](TileIndex t) {
			uint secondary_count = GetTunnelBridgeHeadOnlySecondaryRailInfrastructureCount(t);
			if (secondary_count) {
				if (add) {
					c->infrastructure.rail[GetSecondaryRailType(t)] += secondary_count;
				} else {
					c->infrastructure.rail[GetSecondaryRailType(t)] -= secondary_count;
				}
			}
		};
		add_secondary_railtype(begin);
		add_secondary_railtype(end);

		if (IsTunnelBridgeWithSignalSimulation(begin)) {
			if (add) {
				c->infrastructure.signal += GetTunnelBridgeSignalSimulationSignalCount(begin, end);
			} else {
				c->infrastructure.signal -= GetTunnelBridgeSignalSimulationSignalCount(begin, end);
			}
		}
	}
}

void AddRailTunnelBridgeInfrastructure(Company *c, TileIndex begin, TileIndex end) {
	UpdateRailTunnelBridgeInfrastructure(c, begin, end, true);
}

void SubtractRailTunnelBridgeInfrastructure(Company *c, TileIndex begin, TileIndex end) {
	UpdateRailTunnelBridgeInfrastructure(c, begin, end, false);
}

void AddRailTunnelBridgeInfrastructure(TileIndex begin, TileIndex end) {
	UpdateRailTunnelBridgeInfrastructure(Company::GetIfValid(GetTileOwner(begin)), begin, end, true);
}

void SubtractRailTunnelBridgeInfrastructure(TileIndex begin, TileIndex end) {
	UpdateRailTunnelBridgeInfrastructure(Company::GetIfValid(GetTileOwner(begin)), begin, end, false);
}

void SetTunnelBridgeSignalStyleExtended(TileIndex t, uint8_t style)
{
	if (IsTunnel(t)) {
		SetTunnelSignalStyle(t, style);
	} else {
		SetBridgeSignalStyle(t, style);
	}
	SetTunnelBridgeCombinedNormalShuntSignalStyle(t, HasBit(_signal_style_masks.combined_normal_shunt, style));
}

/** @copydoc ChangeTileOwnerProc */
static void ChangeTileOwner_TunnelBridge(TileIndex tile, Owner old_owner, Owner new_owner)
{
	const TileIndex other_end = GetOtherTunnelBridgeEnd(tile);
	const TransportType tt = GetTunnelBridgeTransportType(tile);

	if (tt == TransportType::Road && tile < other_end) {
		/* Only execute this for one of the two ends */
		SubtractRoadTunnelBridgeInfrastructure(tile, other_end);

		/* Road stops on the deck change hands with the bridge, or are removed on bankruptcy. */
		const TileIndexDiff delta = TileOffsByDiagDir(GetTunnelBridgeDirection(tile));
		for (TileIndex part = tile + delta; part != other_end; part += delta) {
			if (BridgeRoadStopEntry entry = GetBridgeRoadStop(part); entry.rs != nullptr && entry.rs->deck_ramp == tile && entry.st->owner == old_owner) {
				if (new_owner == INVALID_OWNER) {
					RemoveBridgeRoadStop(entry.st, part);
				} else {
					Company::Get(old_owner)->infrastructure.station--;
					Company::Get(new_owner)->infrastructure.station++;
				}
			}
		}

		for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
			/* Update all roadtypes, no matter if they are present */
			if (GetRoadOwner(tile, rtt) == old_owner) {
				SetRoadOwner(tile, rtt, new_owner == INVALID_OWNER ? OWNER_NONE : new_owner);
			}
			if (GetRoadOwner(other_end, rtt) == old_owner) {
				SetRoadOwner(other_end, rtt, new_owner == INVALID_OWNER ? OWNER_NONE : new_owner);
			}
		}

		AddRoadTunnelBridgeInfrastructure(tile, other_end);
	}

	if (!IsTileOwner(tile, old_owner)) return;

	/* Update company infrastructure counts for rail and water as well.
	 * No need to dirty windows here, we'll redraw the whole screen anyway. */

	Company *old = Company::Get(old_owner);
	if (tt == TransportType::Rail && tile < other_end) {
		/* Only execute this for one of the two ends */
		if (new_owner != INVALID_OWNER) {
			if (GetBridgePlatformByRamp(tile) != nullptr || GetBridgeWaypointByRamp(tile) != nullptr) {
				uint count = 0;
				const TileIndexDiff delta = TileOffsByDiagDir(GetTunnelBridgeDirection(tile));
				for (TileIndex part = tile + delta; part != other_end; part += delta) {
					if (GetBridgePlatform(part) != nullptr || GetBridgeWaypoint(part) != nullptr) ++count;
				}
				old->infrastructure.station -= count;
				Company::Get(new_owner)->infrastructure.station += count;
			}
		}
		SubtractRailTunnelBridgeInfrastructure(old, tile, other_end);
		if (new_owner != INVALID_OWNER) AddRailTunnelBridgeInfrastructure(Company::Get(new_owner), tile, other_end);
	}
	if (tt == TransportType::Water) {
		/* Set number of pieces to zero if it's the southern tile as we
		 * don't want to update the infrastructure counts twice. */
		const uint num_pieces = tile < other_end ? (GetTunnelBridgeLength(tile, other_end) + 2) * TUNNELBRIDGE_TRACKBIT_FACTOR : 0;
		old->infrastructure.water -= num_pieces;
		if (new_owner != INVALID_OWNER) Company::Get(new_owner)->infrastructure.water += num_pieces;
	}

	if (new_owner != INVALID_OWNER) {
		SetTileOwner(tile, new_owner);
	} else {
		if (tt == TransportType::Rail) {
			/* Since all of our vehicles have been removed, it is safe to remove the rail
			 * bridge / tunnel. */
			[[maybe_unused]] CommandCost ret = Command<Commands::LandscapeClear>::Do({DoCommandFlag::Execute, DoCommandFlag::Bankrupt}, tile);
			assert(ret.Succeeded());
		} else {
			/* In any other case, we can safely reassign the ownership to OWNER_NONE. */
			SetTileOwner(tile, OWNER_NONE);
		}
	}
}

/**
 * Helper to prepare the ground vehicle when entering a bridge. This get called
 * when entering the bridge, at the last frame of travel on the bridge head.
 * Our calling function gets called before UpdateInclination/UpdateZPosition,
 * which normally controls the Z-coordinate. However, in the wormhole of the
 * bridge the vehicle is in a strange state so UpdateInclination does not get
 * called for the wormhole of the bridge and as such the going up/down bits
 * would remain set. As such, this function clears those. In doing so, the call
 * to UpdateInclination will not update the Z-coordinate, so that has to be
 * done here as well.
 * @param gv The ground vehicle entering the bridge.
 */
template <typename T>
static void PrepareToEnterBridge(T *gv)
{
	if (gv->gv_flags.Test(GroundVehicleFlag::GoingUp)) {
		gv->z_pos++;
		gv->gv_flags.Reset(GroundVehicleFlag::GoingUp);
	} else {
		gv->gv_flags.Reset(GroundVehicleFlag::GoingDown);
	}
}

/**
 * Frame when the 'enter tunnel' sound should be played. This is the second
 * frame on a tile, so the sound is played shortly after entering the tunnel
 * tile, while the vehicle is still visible.
 */
static const uint8_t TUNNEL_SOUND_FRAME = 1;

/**
 * Frame when a vehicle should be hidden in a tunnel with a certain direction.
 * This differs per direction, because of visibility / bounding box issues.
 * Note that direction, in this case, is the direction leading into the tunnel.
 * When entering a tunnel, hide the vehicle when it reaches the given frame.
 * When leaving a tunnel, show the vehicle when it is one frame further
 * to the 'outside', i.e. at (TILE_SIZE-1) - (frame) + 1
 */
extern const DiagDirectionIndexArray<uint8_t> _tunnel_visibility_frame{12, 8, 8, 12};

extern const DiagDirectionIndexArray<uint8_t> _tunnel_turnaround_pre_visibility_frame{31, 27, 27, 31};

/** @copydoc VehicleEnterTileProc */
static VehicleEnterTileStates VehicleEnterTile_TunnelBridge(Vehicle *v, TileIndex tile, int x, int y)
{
	/* Direction into the wormhole */
	const DiagDirection dir = GetTunnelBridgeDirection(tile);
	/* New position of the vehicle on the tile */
	int pos = (DiagDirToAxis(dir) == Axis::X ? x - (TileX(tile) * TILE_SIZE) : y - (TileY(tile) * TILE_SIZE));
	/* Number of units moved by the vehicle since entering the tile */
	int frame = (dir == DiagDirection::NE || dir == DiagDirection::NW) ? TILE_SIZE - 1 - pos : pos;

	if (frame > (int) TILE_SIZE || frame < 0) return VehicleEnterTileState::CannotEnter;
	if (frame == TILE_SIZE) {
		TileIndexDiffC offset = TileIndexDiffCByDiagDir(ReverseDiagDir(dir));
		x += offset.x;
		y += offset.y;
	}

	int z = GetSlopePixelZ(x, y, true) - v->z_pos;

	if (abs(z) > 2) return VehicleEnterTileState::CannotEnter;

	if (IsTunnel(tile)) {
		/* Direction of the vehicle */
		if (v->type == VehicleType::Train) {
			Train *t = Train::From(v);
			const DiagDirection vdir = DirToDiagDir(v->GetMovingDirection());

			if (!(t->track & TRACK_BIT_WORMHOLE) && dir == vdir) {
				if (frame == TUNNEL_SOUND_FRAME && t->IsMovingFront()) {
					if (!PlayVehicleSound(t, VSE_TUNNEL) && RailVehInfo(t->engine_type)->engclass == EngineClass::Steam) {
						SndPlayVehicleFx(SND_05_TRAIN_THROUGH_TUNNEL, v);
					}
					return {};
				}
				if (frame == _tunnel_visibility_frame[dir]) {
					t->tile = tile;
					t->track = TRACK_BIT_WORMHOLE;
					if (Tunnel::GetByTile(tile)->is_chunnel) t->gv_flags.Set(GroundVehicleFlag::Chunnel);
					t->vehstatus.Set(VehState::Hidden);
					t->UpdateIsDrawn();
					return VehicleEnterTileState::EnteredWormhole;
				}
			}

			if (dir == ReverseDiagDir(vdir) && frame == (int) (_tunnel_visibility_frame[dir] - 1) && z == 0) {
				/* We're at the tunnel exit ?? */
				if (t->tile != tile && GetOtherTunnelEnd(t->tile) != tile) return {}; // In chunnel
				t->tile = tile;
				t->track = DiagDirToDiagTrackBits(vdir);
				assert(t->track);
				t->vehstatus.Reset(VehState::Hidden);
				t->UpdateIsDrawn();
				return VehicleEnterTileState::EnteredWormhole;
			}
		} else if (v->type == VehicleType::Road) {
			RoadVehicle *rv = RoadVehicle::From(v);
			const DiagDirection vdir = DirToDiagDir(rv->direction);

			/* Enter tunnel? */
			if (rv->state != RVSB_WORMHOLE && dir == vdir) {
				if (frame == _tunnel_visibility_frame[dir]) {
					/* Frame should be equal to the next frame number in the RV's movement */
					assert_msg(frame == rv->frame + 1 || rv->frame == _tunnel_turnaround_pre_visibility_frame[dir],
							"frame: {}, rv->frame: {}, dir: {}, _tunnel_turnaround_pre_visibility_frame[dir]: {}", frame, rv->frame, dir, _tunnel_turnaround_pre_visibility_frame[dir]);
					rv->tile = tile;
					rv->InvalidateImageCache();
					rv->state = RVSB_WORMHOLE;
					if (Tunnel::GetByTile(tile)->is_chunnel) rv->gv_flags.Set(GroundVehicleFlag::Chunnel);
					rv->vehstatus.Set(VehState::Hidden);
					rv->UpdateIsDrawn();
					return VehicleEnterTileState::EnteredWormhole;
				} else {
					return {};
				}
			}

			/* We're at the tunnel exit ?? */
			if (dir == ReverseDiagDir(vdir) && frame == (int) (_tunnel_visibility_frame[dir] - 1) && z == 0) {
				if (rv->tile != tile && GetOtherTunnelEnd(rv->tile) != tile) return {}; // In chunnel
				rv->tile = tile;
				rv->InvalidateImageCache();
				rv->state = DiagDirToDiagTrackdir(vdir);
				rv->frame = TILE_SIZE - (frame + 1);
				rv->vehstatus.Reset(VehState::Hidden);
				rv->UpdateIsDrawn();
				return VehicleEnterTileState::EnteredWormhole;
			}
		}
	} else { // IsBridge(tile)
		if (v->vehstatus.Test(VehState::Hidden)) return {}; // Building bridges between chunnel portals allowed.
		if (v->type != VehicleType::Ship) {
			/* modify speed of vehicle */
			uint16_t spd = GetBridgeSpec(GetBridgeType(tile))->speed;

			if (v->type == VehicleType::Road) spd *= 2;
			Vehicle *first = v->Primary();
			first->cur_speed = std::min(first->cur_speed, spd);
		}

		const Direction bridge_dir = DiagDirToDir(dir);
		const Direction vdir = v->GetMovingDirection();
		if (vdir == bridge_dir) {
			switch (v->type) {
				case VehicleType::Train: {
					/* Trains enter bridge at the first frame beyond this tile. */
					if (frame != TILE_SIZE) return {};
					Train *t = Train::From(v);
					t->track = TRACK_BIT_WORMHOLE;
					t->Primary()->flags.Set(VehicleRailFlag::ConsistSpeedReduction);

					/* Do not call PrepareToEnterBridge because that also increments z_pos if
					 * GroundVehicleFlag::GoingUp is set.
					 * That is not required because this is occurring at frame == TILE_SIZE,
					 * instead at TILE_SIZE - 1 */
					t->gv_flags.Reset(GroundVehicleFlag::GoingUp);
					t->gv_flags.Reset(GroundVehicleFlag::GoingDown);
					break;
				}

				case VehicleType::Road: {
					/* Non-train vehicles enter bridge at the last frame inside this tile. */
					if (frame != TILE_SIZE - 1) return {};
					RoadVehicle *rv = RoadVehicle::From(v);
					if (IsRoadCustomBridgeHeadTile(tile)) {
						RoadBits bits = ROAD_NONE;
						if (HasRoadTypeRoad(tile) && rv->compatible_roadtypes.Test(GetRoadTypeRoad(tile))) bits |= GetCustomBridgeHeadRoadBits(tile, RoadTramType::Road);
						if (HasRoadTypeTram(tile) && rv->compatible_roadtypes.Test(GetRoadTypeTram(tile))) bits |= GetCustomBridgeHeadRoadBits(tile, RoadTramType::Tram);
						if (!bits.Any(DiagDirToRoadBits(GetTunnelBridgeDirection(tile)))) return {};
					}
					rv->InvalidateImageCache();
					rv->state = RVSB_WORMHOLE;
					PrepareToEnterBridge(rv);
					break;
				}

				case VehicleType::Ship:
					/* Non-train vehicles enter bridge at the last frame inside this tile. */
					if (frame != TILE_SIZE - 1) return {};
					Ship::From(v)->state = TRACK_BIT_WORMHOLE;
					break;

				default: NOT_REACHED();
			}
			return VehicleEnterTileState::EnteredWormhole;
		} else if (vdir == ReverseDir(bridge_dir)) {
			switch (v->type) {
				case VehicleType::Train: {
					Train *t = Train::From(v);
					if (t->track & TRACK_BIT_WORMHOLE) {
						if (IsRailCustomBridgeHeadTile(tile)) {
							return VehicleEnterTileState::EnteredWormhole;
						} else {
							v->tile = tile;
							t->track = DiagDirToDiagTrackBits(DirToDiagDir(vdir));
						}
						return VehicleEnterTileState::EnteredWormhole;
					}
					break;
				}

				case VehicleType::Road: {
					v->tile = tile;
					RoadVehicle *rv = RoadVehicle::From(v);
					if (rv->state == RVSB_WORMHOLE) {
						rv->InvalidateImageCache();
						rv->state = DiagDirToDiagTrackdir(DirToDiagDir(vdir));
						rv->frame = 0;
						return VehicleEnterTileState::EnteredWormhole;
					}
					break;
				}

				case VehicleType::Ship: {
					v->tile = tile;
					Ship *ship = Ship::From(v);
					if (ship->state == TRACK_BIT_WORMHOLE) {
						ship->state = DiagDirToDiagTrackBits(DirToDiagDir(vdir));
						return VehicleEnterTileState::EnteredWormhole;
					}
					break;
				}

				default: NOT_REACHED();
			}
		} else if (v->type == VehicleType::Train && IsRailCustomBridgeHeadTile(tile)) {
			DirDiff dir_diff = DirDifference(vdir, bridge_dir);
			DirDiff reverse_dir_diff = DirDifference(vdir, ReverseDir(bridge_dir));

			if (dir_diff == DirDiff::Right45 || dir_diff == DirDiff::Left45) {
				if (frame != TILE_SIZE) return {};

				Train *t = Train::From(v);
				TileIndex other = GetOtherTunnelBridgeEnd(tile);
				if (GetTunnelBridgeLength(tile, other) == 0 && IsRailCustomBridgeHead(other))  {
					t->track |= TRACK_BIT_WORMHOLE;
				} else {
					t->SetMovingDirection(bridge_dir);
					t->track = TRACK_BIT_WORMHOLE;
				}
				t->Primary()->flags.Set(VehicleRailFlag::ConsistSpeedReduction);
				t->gv_flags.Reset(GroundVehicleFlag::GoingUp);
				t->gv_flags.Reset(GroundVehicleFlag::GoingDown);
				return VehicleEnterTileState::EnteredWormhole;
			}
			if (reverse_dir_diff == DirDiff::Right45 || reverse_dir_diff == DirDiff::Left45) {
				Train *t = Train::From(v);
				if (t->track & TRACK_BIT_WORMHOLE) return VehicleEnterTileState::EnteredWormhole;
			}
		}
	}
	return {};
}

/** @copydoc TerraformTileProc */
static CommandCost TerraformTile_TunnelBridge(TileIndex tile, DoCommandFlags flags, int z_new, Slope tileh_new)
{
	if (_settings_game.construction.build_on_slopes && AutoslopeEnabled() && IsBridge(tile) && GetTunnelBridgeTransportType(tile) != TransportType::Water) {
		DiagDirection direction = GetTunnelBridgeDirection(tile);
		Axis axis = DiagDirToAxis(direction);
		CommandCost res;
		auto [tileh_old, z_old] = GetTileSlopeZ(tile);

		if (IsRoadCustomBridgeHeadTile(tile)) {
			const RoadBits pieces = GetCustomBridgeHeadAllRoadBits(tile);
			const RoadBits entrance_piece = DiagDirToRoadBits(direction);

			/* Steep slopes behave the same as slopes with one corner raised. */
			const Slope normalised_tileh_new = IsSteepSlope(tileh_new) ? SlopeWithOneCornerRaised(GetHighestSlopeCorner(tileh_new)) : tileh_new;

			if ((_invalid_tileh_slopes_road[0][normalised_tileh_new & SLOPE_ELEVATED] & (pieces & ~entrance_piece)) != ROAD_NONE) {
				return Command<Commands::LandscapeClear>::Do(flags, tile);
			}
		}
		if (IsRailCustomBridgeHeadTile(tile)) {
			extern bool IsValidFlatRailBridgeHeadTrackBits(Slope normalised_slope, DiagDirection bridge_direction, TrackBits tracks);

			/* Steep slopes behave the same as slopes with one corner raised. */
			const Slope normalised_tileh_new = IsSteepSlope(tileh_new) ? SlopeWithOneCornerRaised(GetHighestSlopeCorner(tileh_new)) : tileh_new;

			if (!IsValidFlatRailBridgeHeadTrackBits(normalised_tileh_new, direction, GetCustomBridgeHeadTrackBits(tile))) {
				return Command<Commands::LandscapeClear>::Do(flags, tile);
			}
		}

		/* Check if new slope is valid for bridges in general (so we can safely call GetBridgeFoundation()) */
		if ((direction == DiagDirection::NW) || (direction == DiagDirection::NE)) {
			CheckBridgeSlope(BRIDGE_PIECE_SOUTH, axis, tileh_old, z_old);
			res = CheckBridgeSlope(BRIDGE_PIECE_SOUTH, axis, tileh_new, z_new);
		} else {
			CheckBridgeSlope(BRIDGE_PIECE_NORTH, axis, tileh_old, z_old);
			res = CheckBridgeSlope(BRIDGE_PIECE_NORTH, axis, tileh_new, z_new);
		}

		/* Surface slope is valid and remains unchanged? */
		if (res.Succeeded() && (z_old == z_new) && (tileh_old == tileh_new)) return CommandCost(ExpensesType::Construction, _price[Price::BuildFoundation]);
	}

	return Command<Commands::LandscapeClear>::Do(flags, tile);
}

/** TileTypeProcs definitions for TileType::TunnelBridge tiles. */
extern const TileTypeProcs _tile_type_tunnelbridge_procs = {
	.draw_tile_proc = DrawTile_TunnelBridge,
	.get_slope_pixel_z_proc = GetSlopePixelZ_TunnelBridge,
	.clear_tile_proc = ClearTile_TunnelBridge,
	.get_tile_desc_proc = GetTileDesc_TunnelBridge,
	.get_tile_track_status_proc = GetTileTrackStatus_TunnelBridge,
	.click_tile_proc = ClickTile_TunnelBridge,
	.tile_loop_proc = TileLoop_TunnelBridge,
	.change_tile_owner_proc = ChangeTileOwner_TunnelBridge,
	.vehicle_enter_tile_proc = VehicleEnterTile_TunnelBridge,
	.get_foundation_proc = GetFoundation_TunnelBridge,
	.terraform_tile_proc = TerraformTile_TunnelBridge,
};

bool IsBuriedPortal(const UndergroundRouteStep &step)
{
	return step.entry_level == step.exit_level && _unfinished_portals.contains(step.tile) && step.entry_level == GetTileZ(step.tile);
}

bool IsBuriedPortalExit(const UndergroundRouteStep &step)
{
	return IsBuriedPortal(step) &&
			GetInclinedSlopeDirection(GetTileSlope(step.tile)) == ReverseDiagDir(TrackdirToExitdir(step.direction));
}

std::optional<UndergroundRouteStep> GetBuriedRailPortal(TileIndex tile)
{
	if (!_unfinished_portals.contains(tile)) return std::nullopt;
	const auto inward = GetInclinedSlopeDirection(GetTileSlope(tile));
	if (inward == DiagDirection::Invalid) return std::nullopt;
	const auto level = static_cast<int16_t>(GetTileZ(tile));
	return UndergroundRouteStep{tile, DiagDirToDiagTrackdir(inward), level, level};
}

std::optional<UndergroundRouteStep> GetBuriedRailStep(const BuriedTrack &rail, int level, Trackdir direction)
{
	if (!HasBit(rail.bits, TrackdirToTrack(direction))) return std::nullopt;
	const auto travel = TrackdirToExitdir(direction);
	int next_level = level;
	if (rail.uphill != DiagDirection::Invalid) {
		if (travel != rail.uphill && travel != ReverseDiagDir(rail.uphill)) return std::nullopt;
		next_level = rail.level + (travel == rail.uphill);
		if (next_level == level && level != rail.level) return std::nullopt;
		if (next_level != level) {
			const TileIndex next = AddTileIndexDiffCWrap(rail.tile, TileIndexDiffCByDiagDir(travel));
			const auto mouth = GetBuriedRailPortal(next);
			/* Preserve a level passage at the low end of older grades, but
			 * keep the high end when it leads to a real surface outlet. */
			if ((!IsValidTile(next) || FindBuriedTile(next_level, next) == _buried_tracks.end()) &&
					(!mouth || mouth->entry_level != next_level || mouth->direction != ReverseTrackdir(direction))) next_level = level;
		}
	}
	return UndergroundRouteStep{rail.tile, direction, static_cast<int16_t>(level), static_cast<int16_t>(next_level)};
}
