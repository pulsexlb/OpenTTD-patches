/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file bridge_junction.cpp Mid-bridge rail junctions represented as floating custom bridge heads. */

#include "stdafx.h"
#include "bridge_junction.h"

#include "bridge_map.h"
#include "bridge_signal.h"
#include "command_func.h"
#include "company_base.h"
#include "company_func.h"
#include "direction_func.h"
#include "economy_func.h"
#include "landscape.h"
#include "map_func.h"
#include "pathfinder/yapf/yapf.h"
#include "pathfinder/yapf/yapf_cache.h"
#include "rail.h"
#include "station_base.h"
#include "table/strings.h"
#include "track_func.h"
#include "train.h"
#include "tunnelbridge.h"
#include "tunnelbridge_map.h"
#include "vehicle_base.h"
#include "vehicle_func.h"
#include "viewport_func.h"
#include "waypoint_base.h"
#include "waypoint_func.h"

#include "safeguards.h"

std::map<TileIndex, BridgeJunction> _bridge_junctions;

TrackBits GetBridgeJunctionTrackBits(TileIndex tile)
{
	const auto *j = GetBridgeJunctionConst(tile);
	return j != nullptr ? j->tracks : TRACK_BIT_NONE;
}

TrackBits GetBridgeJunctionReservedTrackBits(TileIndex tile)
{
	const auto *j = GetBridgeJunctionConst(tile);
	return j != nullptr ? j->reserved : TRACK_BIT_NONE;
}

uint8_t GetBridgeJunctionHeight(TileIndex tile)
{
	const auto *j = GetBridgeJunctionConst(tile);
	return j != nullptr ? j->height : 0;
}

bool IsBridgeJunctionSegmentReserved(TileIndex from, DiagDirection dir)
{
	const auto *j = GetBridgeJunctionConst(from);
	if (j == nullptr || !IsValidDiagDirection(dir)) return false;
	return HasBit(j->seg_reserved, to_underlying(dir));
}

void SetBridgeJunctionSegmentReserved(TileIndex from, DiagDirection dir, bool reserved)
{
	auto *j = GetBridgeJunction(from);
	if (j == nullptr || !IsValidDiagDirection(dir)) return;
	AssignBit(j->seg_reserved, to_underlying(dir), reserved);
}

static void UpdateBridgeJunctionSegmentReservation(BridgeJunction &j)
{
	j.seg_reserved = 0;
	const DiagDirection south = AxisToDiagDir(j.axis);
	const DiagDirection north = ReverseDiagDir(south);
	if ((j.reserved & DiagdirReachesTracks(south)) != TRACK_BIT_NONE) SetBit(j.seg_reserved, to_underlying(north));
	if ((j.reserved & DiagdirReachesTracks(north)) != TRACK_BIT_NONE) SetBit(j.seg_reserved, to_underlying(south));
}

bool TryReserveBridgeJunctionTrack(TileIndex tile, Track track)
{
	auto *j = GetBridgeJunction(tile);
	if (j == nullptr || !HasTrack(j->tracks, track)) return false;
	const TrackBits bits = TrackToTrackBits(track);
	if ((j->reserved & bits) != TRACK_BIT_NONE) return false;
	const TrackBits next = j->reserved | bits;
	if (TracksOverlap(next)) return false;
	j->reserved = next;
	UpdateBridgeJunctionSegmentReservation(*j);
	if (_settings_client.gui.show_track_reservation) {
		if (IsBridgeAbove(tile)) {
			MarkBridgeDirty(GetNorthernBridgeEnd(tile), GetSouthernBridgeEnd(tile), VMDF_NOT_MAP_MODE);
		}
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	}
	return true;
}

void UnreserveBridgeJunctionTrack(TileIndex tile, Track track)
{
	auto *j = GetBridgeJunction(tile);
	if (j == nullptr) return;
	j->reserved &= ~TrackToTrackBits(track);
	UpdateBridgeJunctionSegmentReservation(*j);
	if (_settings_client.gui.show_track_reservation) {
		if (IsBridgeAbove(tile)) {
			MarkBridgeDirty(GetNorthernBridgeEnd(tile), GetSouthernBridgeEnd(tile), VMDF_NOT_MAP_MODE);
		}
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	}
}

TrackBits GetBridgeJunctionSideTrackBits(const BridgeJunction &j, DiagDirection side)
{
	return j.tracks & DiagdirReachesTracks(ReverseDiagDir(side));
}

bool CanConnectBridgeJunctions(TileIndex from, DiagDirection exitdir, TileIndex to)
{
	if (!IsValidTile(from) || !IsValidTile(to) || !IsValidDiagDirection(exitdir)) return false;
	const auto *a = GetBridgeJunctionConst(from);
	const auto *b = GetBridgeJunctionConst(to);
	if (a == nullptr || b == nullptr || a->height != b->height) return false;
	if (DiagDirToAxis(exitdir) == a->axis || DiagDirToAxis(exitdir) == b->axis) return false;
	if ((GetBridgeJunctionSideTrackBits(*a, exitdir)) == TRACK_BIT_NONE) return false;
	if ((b->tracks & DiagdirReachesTracks(exitdir)) == TRACK_BIT_NONE) return false;
	return true;
}

bool IsBridgeJunctionConnectionSide(const BridgeJunction &j, DiagDirection side)
{
	if (!IsValidDiagDirection(side) || DiagDirToAxis(side) == j.axis) return false;
	if (GetBridgeJunctionSideTrackBits(j, side) == TRACK_BIT_NONE) return false;
	const TileIndexDiffC offs = TileIndexDiffCByDiagDir(side);
	const TileIndex next = TileAddWrap(j.tile, offs.x, offs.y);
	return IsValidTile(next) && CanConnectBridgeJunctions(j.tile, side, next);
}

TileIndex GetBridgeRailSegmentEnd(TileIndex from, DiagDirection dir)
{
	const TileIndexDiff delta = TileOffsByDiagDir(dir);
	const DiagDirection rev = ReverseDiagDir(dir);
	TileIndex tile = from;
	do {
		tile += delta;
		if (!IsValidTile(tile)) return INVALID_TILE;
		if (HasBridgeJunction(tile) || HasBridgeSignal(tile)) return tile;
	} while (!IsBridgeTile(tile) || GetTunnelBridgeDirection(tile) != rev);
	return tile;
}

bool HasTrainOnBridgeTile(TileIndex tile, uint8_t height)
{
	const int z = static_cast<int>(height) * static_cast<int>(TILE_HEIGHT);
	for (const Train *t : Train::Iterate()) {
		if (t->vehstatus.Test(VehState::Hidden) || t->IsVirtualOrCarried()) continue;
		if (!(t->track & TRACK_BIT_WORMHOLE)) continue;
		if (TileVirtXY(t->x_pos, t->y_pos) == tile && std::abs(t->z_pos - z) < static_cast<int>(TILE_HEIGHT)) {
			return true;
		}
	}
	return false;
}

bool IsBridgeRailSegmentFree(TileIndex a, TileIndex b)
{
	if (!IsValidTile(a) || !IsValidTile(b) || a == b) return true;
	const DiagDirection dir = DiagdirBetweenTiles(a, b);
	if (!IsValidDiagDirection(dir)) return true;
	const TileIndexDiff delta = TileOffsByDiagDir(dir);
	const TileIndex ramp = IsBridgeTile(a) ? a : (IsBridgeTile(b) ? b : GetNorthernBridgeEnd(a));
	const int z = GetBridgeHeight(ramp) * static_cast<int>(TILE_HEIGHT);
	for (TileIndex t = a + delta; t != b; t += delta) {
		for (const Train *v : Train::Iterate()) {
			if (v->vehstatus.Test(VehState::Hidden) || v->IsVirtualOrCarried()) continue;
			if (!(v->track & TRACK_BIT_WORMHOLE)) continue;
			if (TileVirtXY(v->x_pos, v->y_pos) == t && std::abs(v->z_pos - z) < static_cast<int>(TILE_HEIGHT)) {
				return false;
			}
		}
	}
	return true;
}

bool BridgeHasJunctions(TileIndex ramp_n, TileIndex ramp_s)
{
	if (_bridge_junctions.empty()) return false;
	const DiagDirection dir = GetTunnelBridgeDirection(ramp_n);
	const TileIndexDiff delta = TileOffsByDiagDir(dir);
	for (TileIndex t = ramp_n + delta; t != ramp_s; t += delta) {
		if (HasBridgeJunction(t)) return true;
	}
	return false;
}

void ClearBridgeJunctionsOnSpan(TileIndex ramp_n, TileIndex ramp_s)
{
	if (_bridge_junctions.empty()) return;
	const DiagDirection dir = GetTunnelBridgeDirection(ramp_n);
	const TileIndexDiff delta = TileOffsByDiagDir(dir);
	for (TileIndex t = ramp_n + delta; t != ramp_s; t += delta) {
		_bridge_junctions.erase(t);
	}
}

CommandCost EnsureBridgeJunctionsFreeForDemolish(TileIndex ramp_n, TileIndex ramp_s)
{
	if (_bridge_junctions.empty()) return CommandCost();
	const DiagDirection dir = GetTunnelBridgeDirection(ramp_n);
	const TileIndexDiff delta = TileOffsByDiagDir(dir);
	for (TileIndex t = ramp_n + delta; t != ramp_s; t += delta) {
		const auto *j = GetBridgeJunctionConst(t);
		if (j == nullptr) continue;
		if (j->reserved != TRACK_BIT_NONE || j->seg_reserved != 0 || HasTrainOnBridgeTile(t, j->height)) {
			return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}
	}
	return CommandCost();
}

void ClearBridgeJunctions()
{
	_bridge_junctions.clear();
}

bool HasAnyBridgeJunctions()
{
	return !_bridge_junctions.empty();
}

const char *ValidateBridgeJunctionForLoad(const BridgeJunction &j)
{
	if (j.tile >= Map::Size() || !IsValidAxis(j.axis) || !IsBridgeAbove(j.tile) || GetBridgeAxis(j.tile) != j.axis) {
		return "Invalid bridge junction tile";
	}
	const TileIndex ramp = GetNorthernBridgeEnd(j.tile);
	if (GetTunnelBridgeTransportType(ramp) != TransportType::Rail || j.height != static_cast<uint8_t>(GetBridgeHeight(ramp))) {
		return "Invalid bridge junction height or bridge type";
	}
	const TrackBits axial = AxisToTrackBits(j.axis);
	if ((j.tracks & ~TRACK_BIT_MASK) != 0 || (j.tracks & axial) == TRACK_BIT_NONE || (j.reserved & ~j.tracks) != 0 || TracksOverlap(j.reserved)) {
		return "Invalid bridge junction tracks or reservations";
	}
	return nullptr;
}

const char *InsertLoadedBridgeJunction(const BridgeJunction &j)
{
	if (const char *err = ValidateBridgeJunctionForLoad(j); err != nullptr) return err;
	if (!_bridge_junctions.emplace(j.tile, j).second) return "Duplicate bridge junction tile";
	return nullptr;
}

TrackdirBits GetBridgeJunctionReachableTrackdirs(TileIndex tile, DiagDirection enterdir)
{
	const auto *j = GetBridgeJunctionConst(tile);
	if (j == nullptr || !IsValidDiagDirection(enterdir)) return TRACKDIR_BIT_NONE;
	return TrackBitsToTrackdirBits(j->tracks) & DiagdirReachesTrackdirs(enterdir);
}

Trackdir ChooseBridgeJunctionTrackdir(const Train *train, TileIndex tile, DiagDirection enterdir)
{
	const auto *j = GetBridgeJunctionConst(tile);
	if (j == nullptr) return INVALID_TRACKDIR;
	TrackdirBits raw_candidates = GetBridgeJunctionReachableTrackdirs(tile, enterdir);
	if (raw_candidates == TRACKDIR_BIT_NONE) return INVALID_TRACKDIR;

	/* Never steer a wormhole train off the side of a bridge onto a non-connected dead-end diagonal. */
	TrackdirBits candidates = TRACKDIR_BIT_NONE;
	for (Trackdir td : SetTrackdirBitIterator(raw_candidates)) {
		const DiagDirection exitdir = TrackdirToExitdir(td);
		if (DiagDirToAxis(exitdir) == j->axis || CanConnectBridgeJunctions(tile, exitdir, TileAddByDiagDir(tile, exitdir))) {
			candidates |= TrackdirToTrackdirBits(td);
		}
	}
	if (candidates == TRACKDIR_BIT_NONE) return INVALID_TRACKDIR;
	if (HasExactlyOneBit(candidates)) return FindFirstTrackdir(candidates);

	/* Prefer a reserved track matching our entry direction (PBS reservation). */
	const TrackdirBits reserved = candidates & TrackBitsToTrackdirBits(j->reserved);
	if (reserved != TRACKDIR_BIT_NONE) return FindFirstTrackdir(reserved);

	/* Without a pre-existing PBS reservation, ask YAPF which branch leads to the train's destination. */
	if (train != nullptr) {
		const Trackdir chosen = YapfTrainChooseBridgeJunctionTrackdir(train, tile, candidates);
		if (chosen != INVALID_TRACKDIR && HasTrackdir(candidates, chosen)) return chosen;
	}

	/* Prefer continuing straight along the bridge axis as the default fallback. */
	const Trackdir straight = DiagDirToDiagTrackdir(enterdir);
	if (HasTrackdir(candidates, straight)) return straight;
	return FindFirstTrackdir(candidates);
}

static bool IsBridgeEndpointReservedToward(TileIndex endpoint, DiagDirection toward_tile)
{
	if (!IsValidTile(endpoint)) return false;
	if (IsRailBridgeHeadTile(endpoint)) {
		return HasAcrossBridgeReservation(endpoint);
	}
	if (const auto *j = GetBridgeJunctionConst(endpoint); j != nullptr) {
		return HasBit(j->seg_reserved, to_underlying(toward_tile));
	}
	if (const auto *s = GetBridgeSignalConst(endpoint); s != nullptr) {
		return HasBit(s->seg_reserved, to_underlying(toward_tile));
	}
	return false;
}

bool IsBridgeRailMiddleTileReserved(TileIndex tile, TileIndex ramp_n, TileIndex ramp_s)
{
	if (!BridgeHasJunctions(ramp_n, ramp_s) && !BridgeHasSignals(ramp_n, ramp_s)) {
		return HasAcrossBridgeReservation(ramp_n) || HasAcrossBridgeReservation(ramp_s);
	}
	const Axis axis = GetBridgeAxis(tile);
	const DiagDirection south_dir = AxisToDiagDir(axis);
	const DiagDirection north_dir = ReverseDiagDir(south_dir);
	const TileIndex seg_n = GetBridgeRailSegmentEnd(tile, north_dir);
	const TileIndex seg_s = GetBridgeRailSegmentEnd(tile, south_dir);
	return IsBridgeEndpointReservedToward(seg_n, south_dir) || IsBridgeEndpointReservedToward(seg_s, north_dir);
}

static void MarkBridgeJunctionAreaDirty(TileIndex tile, TileIndex ramp_n, TileIndex ramp_s, Axis axis)
{
	MarkBridgeDirty(ramp_n, ramp_s, VMDF_NOT_MAP_MODE);
	MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	const DiagDirection far_side = (axis == Axis::X) ? DiagDirection::NW : DiagDirection::NE;
	for (DiagDirection side : {far_side, ReverseDiagDir(far_side)}) {
		const TileIndex adj = TileAddByDiagDir(tile, side);
		if (IsValidTile(adj) && HasBridgeJunction(adj)) {
			MarkTileDirtyByTile(adj, VMDF_NOT_MAP_MODE);
		}
	}
}

BridgeJunctionCatenaryLayout ComputeBridgeJunctionCatenaryLayout(const BridgeJunction &junction, uint num, uint length, bool tlg_flip)
{
	BridgeJunctionCatenaryLayout layout;
	layout.diagonal_wires = junction.tracks & ~AxisToTrackBits(junction.axis);

	const DiagDirection far_side = (junction.axis == Axis::X) ? DiagDirection::NW : DiagDirection::NE;
	const DiagDirection near_side = ReverseDiagDir(far_side);
	const bool far_conn = IsBridgeJunctionConnectionSide(junction, far_side);
	const bool near_conn = IsBridgeJunctionConnectionSide(junction, near_side);
	if (far_conn && near_conn) return layout;

	Direction pref = DiagDirToDir(far_side);
	if (tlg_flip) pref = ReverseDir(pref);
	const bool pref_is_far = (pref == DiagDirToDir(far_side));
	if ((pref_is_far && far_conn) || (!pref_is_far && near_conn)) {
		pref = ReverseDir(pref);
	}

	if ((num % 2) != 0) {
		layout.draw_north_pylon = true;
		layout.north_pylon_dir = pref;
	}
	if (num == length) {
		layout.draw_south_pylon = true;
		layout.south_pylon_dir = pref;
	}
	return layout;
}

CommandCost CmdBridgeJunctionTrack(DoCommandFlags flags, TileIndex tile, RailType railtype, Track track, bool remove)
{
	if (!IsValidTile(tile) || !ValParamRailType(railtype) || !IsValidTrack(track) || !Company::IsValidID(_current_company)) {
		return CMD_ERROR;
	}
	if (!IsBridgeAbove(tile)) return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);

	const TileIndex ramp_n = GetNorthernBridgeEnd(tile);
	const TileIndex ramp_s = GetSouthernBridgeEnd(tile);
	if (GetTunnelBridgeTransportType(ramp_n) != TransportType::Rail) {
		return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
	}

	CommandCost ret = CheckTileOwnership(ramp_n);
	if (ret.Failed()) return ret;

	/* Stay clear of platform, waypoint, or physical signal tiles on the deck. */
	if (GetBridgePlatform(tile) != nullptr || GetBridgeWaypoint(tile) != nullptr) {
		return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
	}
	if (HasBridgeSignal(tile)) {
		return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);
	}
	/* Stay clear of bridges with JGRPP simulated signals (mirrors CustomBridgeHead restriction). */
	if (IsTunnelBridgeWithSignalSimulation(ramp_n) || IsTunnelBridgeWithSignalSimulation(ramp_s)) {
		return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);
	}

	const Axis axis = GetBridgeAxis(tile);
	const TrackBits axial_bits = AxisToTrackBits(axis);
	const TrackBits track_bit = TrackToTrackBits(track);
	const uint8_t height = static_cast<uint8_t>(GetBridgeHeight(ramp_n));
	const DiagDirection north_dir = ReverseDiagDir(AxisToDiagDir(axis));
	const DiagDirection south_dir = AxisToDiagDir(axis);

	if (!remove) {
		const RailType bridge_rt = GetRailType(ramp_n);
		if (!IsCompatibleRail(bridge_rt, railtype)) return CommandCost(STR_ERROR_IMPOSSIBLE_TRACK_COMBINATION);
		if (bridge_rt != railtype && !HasPowerOnRail(railtype, bridge_rt)) return CommandCost(STR_ERROR_CAN_T_CONVERT_RAIL);

		BridgeJunction *existing = GetBridgeJunction(tile);
		if (existing != nullptr) {
			if ((existing->tracks & track_bit) != TRACK_BIT_NONE) return CommandCost(STR_ERROR_ALREADY_BUILT);
			if (existing->reserved != TRACK_BIT_NONE || HasTrainOnBridgeTile(tile, height)) {
				return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
			}
		} else {
			if (track_bit == axial_bits) return CommandCost(STR_ERROR_ALREADY_BUILT);
			/* Creating a new split node requires the surrounding segment to be clear of trains and reservations. */
			const TileIndex end_n = GetBridgeRailSegmentEnd(tile, north_dir);
			const TileIndex end_s = GetBridgeRailSegmentEnd(tile, south_dir);
			if (!IsValidTile(end_n) || !IsValidTile(end_s)) return CMD_ERROR;
			if (!IsBridgeRailSegmentFree(end_n, end_s) || HasTrainOnBridgeTile(tile, height)) {
				return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
			}
			if (IsBridgeEndpointReservedToward(end_n, south_dir) || IsBridgeEndpointReservedToward(end_s, north_dir)) {
				return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
			}
		}

		CommandCost cost(ExpensesType::Construction, RailBuildCost(railtype));
		if (flags.Test(DoCommandFlag::Execute)) {
			if (existing == nullptr) {
				_bridge_junctions.emplace(tile, BridgeJunction{tile, height, axis, axial_bits | track_bit, TRACK_BIT_NONE, 0});
			} else {
				existing->tracks |= track_bit;
			}
			YapfNotifyTrackLayoutChange(tile, track);
			MarkBridgeJunctionAreaDirty(tile, ramp_n, ramp_s, axis);
		}
		return cost;
	}

	/* remove == true */
	BridgeJunction *existing = GetBridgeJunction(tile);
	if (existing == nullptr || (existing->tracks & track_bit) == TRACK_BIT_NONE) {
		return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
	}
	if (track_bit == axial_bits) {
		return CommandCost(STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST);
	}
	if (existing->reserved != TRACK_BIT_NONE || HasTrainOnBridgeTile(tile, height)) {
		return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
	}

	const TrackBits future = existing->tracks ^ track_bit;
	const bool will_merge = (future == axial_bits);
	if (will_merge) {
		/* Decision #2: deterministic conditional auto-merge. Reject if either adjacent segment is occupied or reserved. */
		const TileIndex end_n = GetBridgeRailSegmentEnd(tile, north_dir);
		const TileIndex end_s = GetBridgeRailSegmentEnd(tile, south_dir);
		if (!IsValidTile(end_n) || !IsValidTile(end_s)) return CMD_ERROR;
		if (existing->seg_reserved != 0 || !IsBridgeRailSegmentFree(end_n, tile) || !IsBridgeRailSegmentFree(tile, end_s)) {
			return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}
		if (IsBridgeEndpointReservedToward(end_n, south_dir) || IsBridgeEndpointReservedToward(end_s, north_dir)) {
			return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}
	}

	CommandCost cost(ExpensesType::Construction, RailClearCost(GetRailType(ramp_n)));
	if (flags.Test(DoCommandFlag::Execute)) {
		if (will_merge) {
			_bridge_junctions.erase(tile);
		} else {
			existing->tracks = future;
		}
		YapfNotifyTrackLayoutChange(tile, track);
		MarkBridgeJunctionAreaDirty(tile, ramp_n, ramp_s, axis);
	}
	return cost;
}

/**
 * Build or remove a continuous line of bridge deck tracks across parallel rail bridges
 * at the same absolute elevation (mirrors CmdBuildRailroadTrack line stepping).
 */
CommandCost CmdBridgeJunctionTrackDrag(DoCommandFlags flags, TileIndex start_tile, TileIndex end_tile, RailType railtype, Track track, bool remove)
{
	if (!IsValidTile(start_tile) || !IsValidTile(end_tile) || !IsValidTrack(track)) return CMD_ERROR;
	if (!IsBridgeAbove(start_tile)) return CMD_ERROR;
	const TileIndex start_ramp = GetNorthernBridgeEnd(start_tile);
	if (GetTunnelBridgeTransportType(start_ramp) != TransportType::Rail) return CMD_ERROR;
	const uint8_t target_height = GetBridgeHeight(start_ramp);

	int x = TileX(start_tile);
	int y = TileY(start_tile);
	const int ex = TileX(end_tile);
	const int ey = TileY(end_tile);

	/* Compute track-aligned stepping matching OpenTTD's CmdBuildRailroadTrack. */
	int dx = ex - x;
	int dy = ey - y;
	Track cur_track = track;
	auto step_next = [&](int &cx, int &cy, Track &tr) -> bool {
		if (cx == ex && cy == ey) return false;
		if (tr == TRACK_X) {
			cx += (dx > 0) ? 1 : -1;
			return true;
		}
		if (tr == TRACK_Y) {
			cy += (dy > 0) ? 1 : -1;
			return true;
		}
		/* Diagonal track alternates paired tracks across neighbouring tiles:
		 * LEFT (NE<->SE) <-> RIGHT (NW<->SW): net step (+1,+1) or (-1,-1)
		 * UPPER (NE<->NW) <-> LOWER (SW<->SE): net step (+1,-1) or (-1,+1) */
		const bool lr_pos = (dx > 0 || dy > 0);
		const bool ul_x_pos = (dx > 0 || dy < 0);
		if (tr == TRACK_RIGHT) {
			if (lr_pos) { ++cx; } else { --cy; }
			tr = TRACK_LEFT;
			return true;
		}
		if (tr == TRACK_LEFT) {
			if (lr_pos) { ++cy; } else { --cx; }
			tr = TRACK_RIGHT;
			return true;
		}
		if (tr == TRACK_LOWER) {
			if (ul_x_pos) { ++cx; } else { ++cy; }
			tr = TRACK_UPPER;
			return true;
		}
		if (tr == TRACK_UPPER) {
			if (ul_x_pos) { --cy; } else { --cx; }
			tr = TRACK_LOWER;
			return true;
		}
		return false;
	};

	struct Step {
		TileIndex tile;
		Track track;
	};
	std::vector<Step> targets;
	CommandCost total_cost(ExpensesType::Construction);
	CommandCost last_error;
	DoCommandFlags test_flags = flags;
	test_flags.Reset(DoCommandFlag::Execute);

	const int max_steps = static_cast<int>(DistanceManhattan(start_tile, end_tile)) + 2;
	for (int iter = 0; iter < max_steps; ++iter) {
		if (x < 0 || y < 0 || static_cast<uint>(x) >= Map::SizeX() || static_cast<uint>(y) >= Map::SizeY()) break;
		const TileIndex t = TileXY(x, y);
		if (IsBridgeAbove(t)) {
			const TileIndex rn = GetNorthernBridgeEnd(t);
			if (GetTunnelBridgeTransportType(rn) == TransportType::Rail && GetBridgeHeight(rn) == target_height) {
				const CommandCost c = CmdBridgeJunctionTrack(test_flags, t, railtype, cur_track, remove);
				if (c.Succeeded()) {
					total_cost.AddCost(c.GetCost());
					targets.push_back({t, cur_track});
				} else {
					last_error = c;
				}
			}
		}
		if (!step_next(x, y, cur_track)) break;
	}

	if (targets.empty()) {
		return last_error.Failed() ? last_error : CommandCost(remove ? STR_ERROR_THERE_IS_NO_RAILROAD_TRACK : STR_ERROR_ALREADY_BUILT);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		for (const auto &s : targets) {
			CmdBridgeJunctionTrack(flags, s.tile, railtype, s.track, remove);
		}
	}
	return total_cost;
}
