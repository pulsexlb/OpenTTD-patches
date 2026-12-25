/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file bridge_junction.cpp Mid-bridge rail junctions represented as floating custom bridge heads. */

#include "stdafx.h"
#include "bridge_junction.h"

#include "bridge_deck_rail.h"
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
#include "rail_cmd.h"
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
	/* Deprecated compatibility shim: derive mirror bits from the ledger instead of writing j->seg_reserved. */
	const Trackdir td = DiagDirToDiagTrackdir(dir);
	if (reserved) {
		TryReserveBridgeDeckTrackdir(nullptr, from, td);
	} else {
		UnreserveBridgeDeckTrackdir(from, td);
	}
}

bool TryReserveBridgeJunctionTrack(TileIndex tile, Track track)
{
	auto *j = GetBridgeJunction(tile);
	if (j == nullptr || !HasTrack(j->tracks, track)) return false;
	const Trackdir td = TrackToTrackdir(track);
	if (!IsValidTrackdir(td)) return false;
	return TryReserveBridgeDeckTrackdir(nullptr, tile, td);
}

void UnreserveBridgeJunctionTrack(TileIndex tile, Track track)
{
	auto *j = GetBridgeJunction(tile);
	if (j == nullptr) return;
	const Trackdir td = TrackToTrackdir(track);
	if (IsValidTrackdir(td)) UnreserveBridgeDeckTrackdir(tile, td);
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
	if (!IsValidTile(from) || !IsValidDiagDirection(dir)) return INVALID_TILE;
	const TileIndexDiff delta = TileOffsByDiagDir(dir);
	const DiagDirection rev = ReverseDiagDir(dir);
	TileIndex tile = from;
	for (uint i = 0; i < 512; ++i) {
		const TileIndex next = TileAddByDiagDir(tile, dir);
		if (!IsValidTile(next) || next == tile) return INVALID_TILE;
		tile = next;
		if (HasBridgeJunction(tile) || HasBridgeSignal(tile)) return tile;
		if (IsBridgeTile(tile) && GetTunnelBridgeDirection(tile) == rev) return tile;
		if (!IsBridgeAbove(tile)) return INVALID_TILE;
	}
	return INVALID_TILE;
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
		_bridge_deck_rail.erase(t);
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
		if (j->reserved != TRACK_BIT_NONE || j->seg_reserved != 0 ||
				GetBridgeDeckReservedTrackBits(t) != TRACK_BIT_NONE || HasTrainOnBridgeTile(t, j->height)) {
			return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}
	}
	return CommandCost();
}

void ClearBridgeJunctions()
{
	_bridge_junctions.clear();
	_bridge_deck_rail.clear();
	for (const auto &[tile, j] : _bridge_junctions) {
		(void)j;
		SyncBridgeDeckNodeMirrors(tile);
	}
	for (const auto &[tile, s] : _bridge_signals) {
		(void)s;
		SyncBridgeDeckNodeMirrors(tile);
	}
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
		const DiagDirection dir = GetTunnelBridgeDirection(ramp_n);
		const TileIndexDiff delta = TileOffsByDiagDir(dir);
		for (TileIndex t = ramp_n + delta; t != ramp_s && IsValidTile(t); t += delta) {
			if (GetBridgeDeckReservedTrackBits(t) != TRACK_BIT_NONE) return true;
		}
		return HasAcrossBridgeReservation(ramp_n) || HasAcrossBridgeReservation(ramp_s);
	}
	const Axis axis = GetBridgeAxis(tile);
	const DiagDirection south_dir = AxisToDiagDir(axis);
	const DiagDirection north_dir = ReverseDiagDir(south_dir);
	const TileIndex seg_n = GetBridgeRailSegmentEnd(tile, north_dir);
	const TileIndex seg_s = GetBridgeRailSegmentEnd(tile, south_dir);
	if (!IsValidTile(seg_n) || !IsValidTile(seg_s)) return false;
	const TileIndexDiff delta = TileOffsByDiagDir(south_dir);
	for (TileIndex t = seg_n + delta; t != seg_s && IsValidTile(t); t += delta) {
		if (GetBridgeDeckReservedTrackBits(t) != TRACK_BIT_NONE) return true;
	}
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
			if (existing->reserved != TRACK_BIT_NONE || GetBridgeDeckReservedTrackBits(tile) != TRACK_BIT_NONE ||
					HasTrainOnBridgeTile(tile, height)) {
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
			_bridge_deck_rail[tile].tracks = GetBridgeJunctionTrackBits(tile);
			SyncBridgeDeckNodeMirrors(tile);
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
	if (existing->reserved != TRACK_BIT_NONE || GetBridgeDeckReservedTrackBits(tile) != TRACK_BIT_NONE ||
			HasTrainOnBridgeTile(tile, height)) {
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
			auto it = _bridge_deck_rail.find(tile);
			if (it != _bridge_deck_rail.end() && it->second.reserved == TRACK_BIT_NONE && it->second.reserved_dirs == 0) {
				_bridge_deck_rail.erase(it);
			} else if (it != _bridge_deck_rail.end()) {
				it->second.tracks = axial_bits;
			}
		} else {
			existing->tracks = future;
			_bridge_deck_rail[tile].tracks = future;
			SyncBridgeDeckNodeMirrors(tile);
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
	const Axis target_axis = GetBridgeAxis(start_tile);

	/* Use the same validation and trackdir stepping as CmdBuildRailroadTrack. */
	Trackdir trackdir = TrackToTrackdir(track);
	CommandCost drag_ret = ValidateAutoDrag(&trackdir, start_tile, end_tile);
	if (drag_ret.Failed()) return drag_ret;

	struct Step {
		TileIndex tile;
		Track track;
	};
	std::vector<Step> targets;
	CommandCost total_cost(ExpensesType::Construction);
	CommandCost last_error;
	DoCommandFlags test_flags = flags;
	test_flags.Reset(DoCommandFlag::Execute);

	TileIndex t = start_tile;
	for (;;) {
		if (IsBridgeAbove(t)) {
			const TileIndex rn = GetNorthernBridgeEnd(t);
			if (GetTunnelBridgeTransportType(rn) == TransportType::Rail &&
					GetBridgeAxis(t) == target_axis && GetBridgeHeight(rn) == target_height) {
				const Track step_track = TrackdirToTrack(trackdir);
				const CommandCost c = CmdBridgeJunctionTrack(test_flags, t, railtype, step_track, remove);
				if (c.Succeeded()) {
					total_cost.AddCost(c.GetCost());
					targets.push_back({t, step_track});
				} else {
					last_error = c;
				}
			}
		}
		if (t == end_tile) break;
		t += TileOffsByDiagDir(TrackdirToExitdir(trackdir));
		if (!IsDiagonalTrackdir(trackdir)) trackdir = static_cast<Trackdir>(to_underlying(trackdir) ^ 1);
		if (!IsValidTile(t)) break;
	}

	if (targets.empty()) {
		return last_error.Failed() ? last_error : CommandCost(remove ? STR_ERROR_THERE_IS_NO_RAILROAD_TRACK : STR_ERROR_ALREADY_BUILT);
	}

	if (!flags.Test(DoCommandFlag::Execute)) return total_cost;

	CommandCost actual_cost(ExpensesType::Construction);
	CommandCost execute_error = last_error;
	bool any_success = false;
	for (const auto &s : targets) {
		const CommandCost c = CmdBridgeJunctionTrack(flags, s.tile, railtype, s.track, remove);
		if (c.Succeeded()) {
			actual_cost.AddCost(c.GetCost());
			any_success = true;
		} else {
			execute_error = c;
		}
	}
	if (any_success) return actual_cost;
	return execute_error.Failed() ? execute_error : CommandCost(remove ? STR_ERROR_THERE_IS_NO_RAILROAD_TRACK : STR_ERROR_ALREADY_BUILT);
}
