/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file bridge_signal.cpp Physical single-tile PBS signals on rail bridge decks. */

#include "stdafx.h"
#include "bridge_signal.h"

#include "bridge_junction.h"
#include "bridge_map.h"
#include "command_func.h"
#include "company_base.h"
#include "company_func.h"
#include "economy_func.h"
#include "map_func.h"
#include "newgrf_newsignals.h"
#include "pathfinder/yapf/yapf.h"
#include "pathfinder/yapf/yapf_cache.h"
#include "rail.h"
#include "rail_map.h"
#include "station_base.h"
#include "table/strings.h"
#include "train.h"
#include "tunnelbridge_map.h"
#include "viewport_func.h"
#include "waypoint_base.h"
#include "waypoint_func.h"

#include "safeguards.h"

std::map<TileIndex, BridgeSignal> _bridge_signals;

static uint8_t AxialSignalMask(Axis axis)
{
	return SignalOnTrack(AxisToTrack(axis));
}

bool HasBridgeSignalOnTrackdir(TileIndex tile, Trackdir td)
{
	const auto *s = GetBridgeSignalConst(tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return false;
	return (s->present & SignalAlongTrackdir(td)) != 0;
}

bool HasBridgeOnewaySignalBlockingTrackdir(TileIndex tile, Trackdir td)
{
	const auto *s = GetBridgeSignalConst(tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return false;
	if (s->type != SignalType::PathOneWay) return false;
	return HasBridgeSignalOnTrackdir(tile, ReverseTrackdir(td)) && !HasBridgeSignalOnTrackdir(tile, td);
}

SignalState GetBridgeSignalStateByTrackdir(TileIndex tile, Trackdir td)
{
	const auto *s = GetBridgeSignalConst(tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return SignalState::Red;
	return (s->states & SignalAlongTrackdir(td)) != 0 ? SignalState::Green : SignalState::Red;
}

void SetBridgeSignalStateByTrackdir(TileIndex tile, Trackdir td, SignalState state)
{
	auto *s = GetBridgeSignal(tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return;
	const uint8_t mask = SignalAlongTrackdir(td);
	if (state == SignalState::Green) {
		s->states |= mask;
	} else {
		s->states &= ~mask;
	}
	MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
}

bool IsBridgeSignalSegmentReserved(TileIndex from, DiagDirection dir)
{
	const auto *s = GetBridgeSignalConst(from);
	if (s == nullptr) return false;
	return HasBit(s->seg_reserved, to_underlying(dir));
}

void SetBridgeSignalSegmentReserved(TileIndex from, DiagDirection dir, bool reserved)
{
	auto *s = GetBridgeSignal(from);
	if (s == nullptr) return;
	AssignBit(s->seg_reserved, to_underlying(dir), reserved);
	if (_settings_client.gui.show_track_reservation && IsBridgeAbove(from)) {
		MarkBridgeDirty(GetNorthernBridgeEnd(from), GetSouthernBridgeEnd(from), VMDF_NOT_MAP_MODE);
	}
}

bool TryReserveBridgeSignalApproach(TileIndex tile, Trackdir td)
{
	auto *s = GetBridgeSignal(tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return false;
	const DiagDirection enter_edge = ReverseDiagDir(TrackdirToExitdir(td));
	if (HasBit(s->seg_reserved, to_underlying(enter_edge))) return false;
	SetBridgeSignalSegmentReserved(tile, enter_edge, true);
	return true;
}

void UnreserveBridgeSignalApproach(TileIndex tile, Trackdir td)
{
	auto *s = GetBridgeSignal(tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return;
	const DiagDirection enter_edge = ReverseDiagDir(TrackdirToExitdir(td));
	SetBridgeSignalSegmentReserved(tile, enter_edge, false);
}

bool TryReserveBridgeSignalExit(TileIndex tile, Trackdir td)
{
	auto *s = GetBridgeSignal(tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return false;
	const DiagDirection exit_edge = TrackdirToExitdir(td);
	if (HasBit(s->seg_reserved, to_underlying(exit_edge))) return false;
	SetBridgeSignalSegmentReserved(tile, exit_edge, true);
	if (HasBridgeSignalOnTrackdir(tile, td)) {
		SetBridgeSignalStateByTrackdir(tile, td, SignalState::Green);
	}
	return true;
}

void UnreserveBridgeSignalExit(TileIndex tile, Trackdir td)
{
	auto *s = GetBridgeSignal(tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return;
	const DiagDirection exit_edge = TrackdirToExitdir(td);
	SetBridgeSignalSegmentReserved(tile, exit_edge, false);
	if (HasBridgeSignalOnTrackdir(tile, td)) {
		SetBridgeSignalStateByTrackdir(tile, td, SignalState::Red);
	}
}

bool TryReserveBridgeSignalProceed(const Train *v, TileIndex sig_tile, Trackdir td)
{
	auto *s = GetBridgeSignal(sig_tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return false;
	if (HasBridgeOnewaySignalBlockingTrackdir(sig_tile, td)) return false;

	const DiagDirection exit_dir = TrackdirToExitdir(td);
	if (HasBit(s->seg_reserved, to_underlying(exit_dir))) return false;
	if (HasTrainOnBridgeTile(sig_tile, s->height)) return false;

	const TileIndex next_end = GetBridgeRailSegmentEnd(sig_tile, exit_dir);
	if (!IsValidTile(next_end)) return false;
	if (!IsBridgeRailSegmentFree(sig_tile, next_end)) return false;

	/* When the train has an active destination, reserve a complete PBS path via YAPF all the way
	 * to the next safe waiting position (never stopping mid-junction or on an unsafe bridge ramp). */
	if (v != nullptr && !v->current_order.IsType(OT_NOTHING)) {
		return YapfTrainReserveFromBridgeSignal(v, sig_tile, td);
	}

	/* Fallback for orderless trains (e.g. unit tests / wandering trains): reserve only to a safe
	 * next endpoint (bridge signal or clear bridge ramp), never stopping at an intermediate junction. */
	const DiagDirection rev_dir = ReverseDiagDir(exit_dir);
	if (IsRailBridgeHeadTile(next_end)) {
		if (HasAcrossBridgeReservation(next_end)) return false;
		if (!TryReserveRailBridgeHead(next_end, TrackdirToTrack(td))) return false;
		SetBridgeSignalSegmentReserved(sig_tile, exit_dir, true);
		if (HasBridgeSignalOnTrackdir(sig_tile, td)) {
			SetBridgeSignalStateByTrackdir(sig_tile, td, SignalState::Green);
		}
		if (_settings_client.gui.show_track_reservation) {
			MarkBridgeDirty(GetNorthernBridgeEnd(sig_tile), GetSouthernBridgeEnd(sig_tile), VMDF_NOT_MAP_MODE);
		}
		return true;
	}
	if (HasBridgeSignal(next_end)) {
		if (IsBridgeSignalSegmentReserved(next_end, rev_dir) || HasTrainOnBridgeTile(next_end, s->height)) return false;
		SetBridgeSignalSegmentReserved(sig_tile, exit_dir, true);
		SetBridgeSignalSegmentReserved(next_end, rev_dir, true);
		if (HasBridgeSignalOnTrackdir(sig_tile, td)) {
			SetBridgeSignalStateByTrackdir(sig_tile, td, SignalState::Green);
		}
		return true;
	}
	return false;
}

bool BridgeHasSignals(TileIndex ramp_n, TileIndex ramp_s)
{
	if (_bridge_signals.empty()) return false;
	const DiagDirection dir = GetTunnelBridgeDirection(ramp_n);
	const TileIndexDiff delta = TileOffsByDiagDir(dir);
	for (TileIndex t = ramp_n + delta; t != ramp_s; t += delta) {
		if (HasBridgeSignal(t)) return true;
	}
	return false;
}

void ClearBridgeSignalsOnSpan(TileIndex ramp_n, TileIndex ramp_s)
{
	if (_bridge_signals.empty()) return;
	const DiagDirection dir = GetTunnelBridgeDirection(ramp_n);
	const TileIndexDiff delta = TileOffsByDiagDir(dir);
	uint removed = 0;
	for (TileIndex t = ramp_n + delta; t != ramp_s; t += delta) {
		if (_bridge_signals.erase(t) > 0) ++removed;
	}
	if (removed > 0) {
		if (Company *c = Company::GetIfValid(GetTileOwner(ramp_n)); c != nullptr) {
			c->infrastructure.signal -= removed;
		}
	}
}

CommandCost EnsureBridgeSignalsFreeForDemolish(TileIndex ramp_n, TileIndex ramp_s)
{
	if (_bridge_signals.empty()) return CommandCost();
	const DiagDirection dir = GetTunnelBridgeDirection(ramp_n);
	const TileIndexDiff delta = TileOffsByDiagDir(dir);
	for (TileIndex t = ramp_n + delta; t != ramp_s; t += delta) {
		const auto *s = GetBridgeSignalConst(t);
		if (s == nullptr) continue;
		if (s->seg_reserved != 0 || HasTrainOnBridgeTile(t, s->height)) {
			return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}
	}
	return CommandCost();
}

void ClearBridgeSignals()
{
	_bridge_signals.clear();
}

bool HasAnyBridgeSignals()
{
	return !_bridge_signals.empty();
}

const char *ValidateBridgeSignalForLoad(const BridgeSignal &s)
{
	if (!IsValidTile(s.tile) || !IsBridgeAbove(s.tile)) return "Bridge signal on non-bridge tile";
	const TileIndex ramp_n = GetNorthernBridgeEnd(s.tile);
	const TileIndex ramp_s = GetSouthernBridgeEnd(s.tile);
	if (GetTunnelBridgeTransportType(ramp_n) != TransportType::Rail) return "Bridge signal on non-rail bridge";
	if (s.axis != GetBridgeAxis(s.tile)) return "Bridge signal axis mismatch";
	if (s.height != GetBridgeHeight(ramp_n)) return "Bridge signal height mismatch";
	if (!IsBridgeDeckSignalTypeAllowed(s.type)) return "Bridge signal has non-PBS type";
	if (s.variant != SignalVariant::Electric && s.variant != SignalVariant::Semaphore) return "Bridge signal has invalid variant";
	const uint8_t allowed_mask = AxialSignalMask(s.axis);
	if (s.present == 0 || (s.present & ~allowed_mask) != 0) return "Bridge signal has invalid present bitmask";
	if (s.type == SignalType::PathOneWay && s.present == allowed_mask) return "One-way bridge signal present in both directions";
	if ((s.states & ~s.present) != 0) return "Bridge signal state outside present bitmask";
	if (HasBridgeJunction(s.tile)) return "Bridge signal overlaps bridge junction";
	if (GetBridgePlatform(s.tile) != nullptr || GetBridgeWaypoint(s.tile) != nullptr) return "Bridge signal overlaps bridge platform";
	if (IsTunnelBridgeWithSignalSimulation(ramp_n) || IsTunnelBridgeWithSignalSimulation(ramp_s)) return "Bridge signal on simulated-signal bridge";
	return nullptr;
}

const char *InsertLoadedBridgeSignal(const BridgeSignal &s)
{
	if (const char *err = ValidateBridgeSignalForLoad(s); err != nullptr) return err;
	if (_bridge_signals.contains(s.tile)) return "Duplicate bridge signal tile";
	_bridge_signals.emplace(s.tile, s);
	return nullptr;
}

static bool IsBridgeEndpointReservedTowardLocal(TileIndex endpoint, DiagDirection toward_tile)
{
	if (!IsValidTile(endpoint)) return false;
	if (IsRailBridgeHeadTile(endpoint)) return HasAcrossBridgeReservation(endpoint);
	if (const auto *j = GetBridgeJunctionConst(endpoint); j != nullptr) return HasBit(j->seg_reserved, to_underlying(toward_tile));
	if (const auto *s = GetBridgeSignalConst(endpoint); s != nullptr) return HasBit(s->seg_reserved, to_underlying(toward_tile));
	return false;
}

static uint8_t CycleBridgeSignalPresent(Axis axis, SignalType type, uint8_t current)
{
	const DiagDirection south = AxisToDiagDir(axis);
	const DiagDirection north = ReverseDiagDir(south);
	const uint8_t bit_s = SignalAlongTrackdir(DiagDirToDiagTrackdir(south));
	const uint8_t bit_n = SignalAlongTrackdir(DiagDirToDiagTrackdir(north));
	const uint8_t both = bit_s | bit_n;

	if (type == SignalType::PathOneWay) {
		return (current == bit_s) ? bit_n : bit_s;
	}
	if (current == both) return bit_s;
	if (current == bit_s) return bit_n;
	return both;
}

static uint8_t InitialBridgeSignalPresent(Axis axis, SignalType type, DiagDirection preferred_dir = DiagDirection::Invalid)
{
	const DiagDirection south = AxisToDiagDir(axis);
	const DiagDirection north = ReverseDiagDir(south);
	const uint8_t bit_s = SignalAlongTrackdir(DiagDirToDiagTrackdir(south));
	const uint8_t bit_n = SignalAlongTrackdir(DiagDirToDiagTrackdir(north));
	if (type == SignalType::PathOneWay) {
		if (preferred_dir == north) return bit_n;
		return bit_s;
	}
	return bit_s | bit_n;
}

CommandCost CmdBridgeSignal(DoCommandFlags flags, TileIndex tile, SignalType sigtype, SignalVariant sigvar, uint8_t signal_style, bool remove, bool convert)
{
	/* Explicitly never touch bridge ramp tiles; physical deck signals live strictly on bridge middle tiles. */
	if (!IsValidTile(tile) || !IsBridgeAbove(tile)) return CMD_ERROR;
	if (sigvar != SignalVariant::Electric && sigvar != SignalVariant::Semaphore) return CMD_ERROR;

	const TileIndex ramp_n = GetNorthernBridgeEnd(tile);
	const TileIndex ramp_s = GetSouthernBridgeEnd(tile);
	if (GetTunnelBridgeTransportType(ramp_n) != TransportType::Rail) return CMD_ERROR;

	CommandCost ret = CheckTileOwnership(ramp_n);
	if (ret.Failed()) return ret;

	/* Soft mutual exclusion with legacy JGRPP simulated signals on bridge ramps. */
	if (IsTunnelBridgeWithSignalSimulation(ramp_n) || IsTunnelBridgeWithSignalSimulation(ramp_s)) {
		return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);
	}
	if (HasBridgeJunction(tile)) {
		return CommandCost(STR_ERROR_MUST_REMOVE_RAILROAD_TRACK);
	}
	if (GetBridgePlatform(tile) != nullptr || GetBridgeWaypoint(tile) != nullptr) {
		return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
	}

	const Axis axis = GetBridgeAxis(tile);
	const uint8_t height = GetBridgeHeight(ramp_n);
	const DiagDirection south_dir = AxisToDiagDir(axis);
	const DiagDirection north_dir = ReverseDiagDir(south_dir);
	BridgeSignal *existing = GetBridgeSignal(tile);

	if (remove) {
		if (existing == nullptr) return CommandCost(STR_ERROR_THERE_ARE_NO_SIGNALS);
		if (existing->seg_reserved != 0 || HasTrainOnBridgeTile(tile, height)) {
			return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}
		const TileIndex end_n = GetBridgeRailSegmentEnd(tile, north_dir);
		const TileIndex end_s = GetBridgeRailSegmentEnd(tile, south_dir);
		if (!IsValidTile(end_n) || !IsValidTile(end_s)) return CMD_ERROR;
		if (!IsBridgeRailSegmentFree(end_n, tile) || !IsBridgeRailSegmentFree(tile, end_s) ||
				IsBridgeEndpointReservedTowardLocal(end_n, south_dir) || IsBridgeEndpointReservedTowardLocal(end_s, north_dir)) {
			return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}

		CommandCost cost(ExpensesType::Construction, _price[Price::ClearSignals]);
		if (flags.Test(DoCommandFlag::Execute)) {
			_bridge_signals.erase(tile);
			if (Company *c = Company::GetIfValid(GetTileOwner(ramp_n)); c != nullptr) {
				c->infrastructure.signal -= 1;
			}
			YapfNotifyTrackLayoutChange(tile, AxisToTrack(axis));
			MarkBridgeDirty(ramp_n, ramp_s, VMDF_NOT_MAP_MODE);
			MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
		}
		return cost;
	}

	/* Build, convert, or flip: strictly PBS signals only. */
	if (!IsBridgeDeckSignalTypeAllowed(sigtype)) {
		return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
	}
	if (signal_style > _num_new_signal_styles) return CMD_ERROR;

	if (existing == nullptr) {
		if (convert) return CommandCost(STR_ERROR_THERE_ARE_NO_SIGNALS);

		const TileIndex end_n = GetBridgeRailSegmentEnd(tile, north_dir);
		const TileIndex end_s = GetBridgeRailSegmentEnd(tile, south_dir);
		if (!IsValidTile(end_n) || !IsValidTile(end_s)) return CMD_ERROR;
		if (HasTrainOnBridgeTile(tile, height) || !IsBridgeRailSegmentFree(end_n, end_s) ||
				IsBridgeEndpointReservedTowardLocal(end_n, south_dir) || IsBridgeEndpointReservedTowardLocal(end_s, north_dir)) {
			return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}

		CommandCost cost(ExpensesType::Construction, _price[Price::BuildSignals]);
		if (flags.Test(DoCommandFlag::Execute)) {
			const uint8_t present = InitialBridgeSignalPresent(axis, sigtype);
			_bridge_signals.emplace(tile, BridgeSignal{tile, height, axis, sigtype, sigvar, signal_style, present, 0, 0});
			if (Company *c = Company::GetIfValid(GetTileOwner(ramp_n)); c != nullptr) {
				c->infrastructure.signal += 1;
			}
			YapfNotifyTrackLayoutChange(tile, AxisToTrack(axis));
			MarkBridgeDirty(ramp_n, ramp_s, VMDF_NOT_MAP_MODE);
			MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
		}
		return cost;
	}

	/* Existing signal: flipping direction or converting requires clear tile & reservations. */
	if (existing->seg_reserved != 0 || HasTrainOnBridgeTile(tile, height)) {
		return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
	}

	if (convert) {
		if (existing->type == sigtype && existing->variant == sigvar && existing->style == signal_style) {
			return CommandCost();
		}
		CommandCost cost(ExpensesType::Construction);
		if (flags.Test(DoCommandFlag::Execute)) {
			existing->type = sigtype;
			existing->variant = sigvar;
			existing->style = signal_style;
			if (sigtype == SignalType::PathOneWay && existing->present == AxialSignalMask(axis)) {
				existing->present = InitialBridgeSignalPresent(axis, sigtype);
			}
			existing->states &= existing->present;
			YapfNotifyTrackLayoutChange(tile, AxisToTrack(axis));
			MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
		}
		return cost;
	}

	/* Clicking an existing bridge deck signal cycles/flips its direction at zero construction cost. */
	CommandCost cost(ExpensesType::Construction);
	if (flags.Test(DoCommandFlag::Execute)) {
		existing->present = CycleBridgeSignalPresent(axis, existing->type, existing->present);
		existing->states &= existing->present;
		YapfNotifyTrackLayoutChange(tile, AxisToTrack(axis));
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	}
	return cost;
}

CommandCost CmdBridgeSignalDrag(DoCommandFlags flags, TileIndex start_tile, TileIndex end_tile, SignalType sigtype, SignalVariant sigvar, uint8_t signal_style, bool remove, uint8_t signal_density, bool convert, bool autofill)
{
	if (!IsValidTile(start_tile) || !IsValidTile(end_tile)) return CMD_ERROR;
	if (!IsBridgeAbove(start_tile) || !IsBridgeAbove(end_tile)) return CMD_ERROR;
	if (!remove && !IsBridgeDeckSignalTypeAllowed(sigtype)) return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
	if (sigvar != SignalVariant::Electric && sigvar != SignalVariant::Semaphore) return CMD_ERROR;
	if (!remove && signal_style > _num_new_signal_styles) return CMD_ERROR;

	const TileIndex ramp_n = GetNorthernBridgeEnd(start_tile);
	const TileIndex ramp_s = GetSouthernBridgeEnd(start_tile);
	if (GetNorthernBridgeEnd(end_tile) != ramp_n || GetSouthernBridgeEnd(end_tile) != ramp_s) return CMD_ERROR;
	if (GetTunnelBridgeTransportType(ramp_n) != TransportType::Rail) return CMD_ERROR;

	CommandCost ret = CheckTileOwnership(ramp_n);
	if (ret.Failed()) return ret;
	if (IsTunnelBridgeWithSignalSimulation(ramp_n) || IsTunnelBridgeWithSignalSimulation(ramp_s)) {
		return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);
	}

	const Axis axis = GetBridgeAxis(start_tile);
	const DiagDirection south_dir = AxisToDiagDir(axis);
	const DiagDirection north_dir = ReverseDiagDir(south_dir);
	const bool forward = (axis == Axis::X) ? (TileX(end_tile) >= TileX(start_tile)) : (TileY(end_tile) >= TileY(start_tile));
	const DiagDirection drag_dir = forward ? south_dir : north_dir;
	const TileIndexDiff step = TileOffsByDiagDir(drag_dir);
	const TileIndex stop_ramp = forward ? ramp_s : ramp_n;
	const uint max_span_dist = DistanceManhattan(start_tile, stop_ramp) > 0 ? DistanceManhattan(start_tile, stop_ramp) - 1 : 0;
	const uint dist = autofill ? max_span_dist : std::min(DistanceManhattan(start_tile, end_tile), max_span_dist);
	const uint stride = (remove || convert) ? 1u : static_cast<uint>(Clamp<uint8_t>(signal_density, 1, 16));

	/* If dragging to build from an existing bridge signal, inherit its facing direction (matching vanilla CmdBuildSignalTrack). */
	uint8_t target_present = InitialBridgeSignalPresent(axis, sigtype, drag_dir);
	if (!remove && !convert) {
		if (const auto *start_sig = GetBridgeSignalConst(start_tile); start_sig != nullptr) {
			if (sigtype != SignalType::PathOneWay || HasExactlyOneBit(start_sig->present)) {
				target_present = start_sig->present;
			}
		}
	}

	/* Dry-run pass over all stepped tiles first so execution is verified up-front. */
	std::vector<TileIndex> targets;
	CommandCost total_cost(ExpensesType::Construction);
	CommandCost last_error;
	DoCommandFlags test_flags = flags;
	test_flags.Reset(DoCommandFlag::Execute);

	for (uint i = 0; i <= dist; i += stride) {
		const TileIndex t = start_tile + step * static_cast<int>(i);
		if (!IsBridgeAbove(t) || GetNorthernBridgeEnd(t) != ramp_n) continue;
		if (remove || convert) {
			if (!HasBridgeSignal(t)) continue;
		} else {
			if (HasBridgeSignal(t) || HasBridgeJunction(t) || GetBridgePlatform(t) != nullptr || GetBridgeWaypoint(t) != nullptr) {
				last_error = HasBridgeJunction(t) ? CommandCost(STR_ERROR_MUST_REMOVE_RAILROAD_TRACK)
						: (GetBridgePlatform(t) != nullptr || GetBridgeWaypoint(t) != nullptr) ? CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST)
						: CommandCost(STR_ERROR_ALREADY_BUILT);
				continue;
			}
		}
		const CommandCost c = CmdBridgeSignal(test_flags, t, sigtype, sigvar, signal_style, remove, convert);
		if (c.Failed()) {
			last_error = c;
			continue;
		}
		total_cost.AddCost(c.GetCost());
		targets.push_back(t);
	}

	if (targets.empty()) {
		return last_error.Failed() ? last_error : CommandCost((remove || convert) ? STR_ERROR_THERE_ARE_NO_SIGNALS : STR_ERROR_ALREADY_BUILT);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		for (TileIndex t : targets) {
			CmdBridgeSignal(flags, t, sigtype, sigvar, signal_style, remove, convert);
			if (!remove && !convert) {
				if (auto *s = GetBridgeSignal(t); s != nullptr) {
					s->present = target_present;
					s->states = 0;
				}
			}
		}
	}
	return total_cost;
}
