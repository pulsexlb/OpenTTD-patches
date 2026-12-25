/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file bridge_signal.cpp Physical single-tile PBS signals on rail bridge decks. */

#include "stdafx.h"
#include "bridge_signal.h"

#include "bridge_junction.h"
#include "bridge_deck_rail.h"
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
#include "settings_type.h"
#include "station_base.h"
#include "table/strings.h"
#include "tile_map.h"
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

uint GetBridgeSignalInfrastructureCount(const BridgeSignal &s)
{
	return CountBits(s.present);
}

uint CountBridgeSignalsOnSpan(TileIndex ramp_n, TileIndex ramp_s)
{
	if (_bridge_signals.empty()) return 0;
	const DiagDirection dir = GetTunnelBridgeDirection(ramp_n);
	const TileIndexDiff delta = TileOffsByDiagDir(dir);
	uint count = 0;
	for (TileIndex t = ramp_n + delta; t != ramp_s; t += delta) {
		if (const auto *s = GetBridgeSignalConst(t); s != nullptr) count += GetBridgeSignalInfrastructureCount(*s);
	}
	return count;
}

/** Check style validity and variant/type mask usability, matching stock CmdBuildSingleSignal. */
static bool IsBridgeSignalStyleUsable(SignalVariant sigvar, uint8_t style_id, SignalType sigtype)
{
	if (style_id == 0) return true;
	if (style_id > _num_new_signal_styles || !HasBit(_enabled_new_signal_styles_mask, style_id)) return false;
	const NewSignalStyle &style = _new_signal_styles[style_id - 1];
	const SignalTypeMask mask{sigtype};
	return ((sigvar == SignalVariant::Semaphore ? style.semaphore_mask : style.electric_mask) & mask) == mask;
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
	/* Lamp state only: the deck reservation ledger stays authoritative (head passing a signal turns it red
	 * while the train's tail still holds the tile reservation; Sync recomputes from the ledger on release). */
	MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, static_cast<int>(s->height) - static_cast<int>(TileHeight(tile)));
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
	if (s == nullptr || !IsValidDiagDirection(dir)) return;
	/* Deprecated compatibility shim: derive mirror bits from the ledger instead of writing s->seg_reserved. */
	const Trackdir td = DiagDirToDiagTrackdir(dir);
	if (TrackdirToTrack(td) != AxisToTrack(s->axis)) return;
	if (reserved) {
		TryReserveBridgeDeckTrackdir(nullptr, from, td);
	} else {
		UnreserveBridgeDeckTrackdir(from, td);
	}
}

bool TryReserveBridgeSignalApproach(TileIndex tile, Trackdir td)
{
	auto *s = GetBridgeSignal(tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return false;
	/* The signal tile is a single ground-like track: there is no separate approach half-segment.
	 * Only reject if the tile is already occupied by a conflicting track; do not add a reservation here
	 * (TryReserveBridgeSignalExit / deck trackdir reservation owns the tile). */
	if (HasBridgeOnewaySignalBlockingTrackdir(tile, td)) return false;
	if ((GetBridgeDeckReservedTrackBits(tile) & TrackToTrackBits(TrackdirToTrack(td))) != TRACK_BIT_NONE) return false;
	return true;
}

void UnreserveBridgeSignalApproach(TileIndex tile, Trackdir td)
{
	/* No independent approach half-segment exists; never clear the exit direction's reservation here. */
}

bool TryReserveBridgeSignalExit(TileIndex tile, Trackdir td)
{
	auto *s = GetBridgeSignal(tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return false;
	return TryReserveBridgeDeckTrackdir(nullptr, tile, td);
}

void UnreserveBridgeSignalExit(TileIndex tile, Trackdir td)
{
	auto *s = GetBridgeSignal(tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return;
	UnreserveBridgeDeckTrackdir(tile, td);
}

bool TryReserveBridgeSignalProceed(const Train *v, TileIndex sig_tile, Trackdir td)
{
	auto *s = GetBridgeSignal(sig_tile);
	if (s == nullptr || !IsValidTrackdir(td) || TrackdirToTrack(td) != AxisToTrack(s->axis)) return false;
	if (HasBridgeOnewaySignalBlockingTrackdir(sig_tile, td)) return false;

	const DiagDirection exit_dir = TrackdirToExitdir(td);
	const Track track = TrackdirToTrack(td);
	const TrackBits track_bits = TrackToTrackBits(track);
	if (HasBit(s->seg_reserved, to_underlying(exit_dir))) return false;
	if (HasTrainOnBridgeTile(sig_tile, s->height)) return false;

	const TileIndex next_end = GetBridgeRailSegmentEnd(sig_tile, exit_dir);
	if (!IsValidTile(next_end)) return false;
	if (!IsBridgeRailSegmentFree(sig_tile, next_end)) return false;

	/* When the train has an active destination, reserve a complete PBS path via YAPF all the way
	 * to the next safe waiting position (never stopping mid-junction or on an unsafe bridge ramp).
	 * Reserve the signal tile itself first: YAPF's TryReservePath only visits nodes with a parent,
	 * so the origin tile would otherwise stay unreserved and break chain continuity. */
	if (v != nullptr && !v->current_order.IsType(OT_NOTHING)) {
		if (!TryReserveBridgeDeckTrackdir(v, sig_tile, td)) return false;
		if (!YapfTrainReserveFromBridgeSignal(v, sig_tile, td)) {
			UnreserveBridgeDeckTrackdir(sig_tile, td);
			return false;
		}
		return true;
	}

	/* Fallback for orderless trains (e.g. unit tests / wandering trains): reserve the straight axial
	 * path tile-by-tile through the ledger until the next bridge signal or clear bridge ramp.
	 * Every reservation made here is rolled back if any step fails, so no bits leak. */
	if (!TryReserveBridgeDeckTrackdir(v, sig_tile, td)) return false;
	std::vector<TileIndex> reserved_tiles{sig_tile};
	bool ramp_reserved = false;
	TileIndex ramp_tile = INVALID_TILE;
	bool success = false;
	TileIndex prev = sig_tile;
	TileIndex cur = next_end;

	auto rollback = [&]() {
		for (auto it = reserved_tiles.rbegin(); it != reserved_tiles.rend(); ++it) {
			UnreserveBridgeDeckTrackdir(*it, td);
		}
		if (ramp_reserved) UnreserveRailBridgeHeadTrack(ramp_tile, track);
	};

	/* Each step advances strictly along exit_dir, so the loop terminates at a ramp or invalid tile. */
	while (IsValidTile(cur)) {
		if (!IsBridgeRailSegmentFree(prev, cur)) break;
		if (IsRailBridgeHeadTile(cur)) {
			if (HasAcrossBridgeReservation(cur) || !TryReserveRailBridgeHead(cur, track)) break;
			ramp_reserved = true;
			ramp_tile = cur;
			success = true;
			break;
		}
		if (HasBridgeSignal(cur)) {
			const auto *other = GetBridgeSignalConst(cur);
			if (other == nullptr || other->height != s->height || other->axis != s->axis ||
					HasTrainOnBridgeTile(cur, other->height) ||
					(GetBridgeDeckReservedTrackBits(cur) & track_bits) != TRACK_BIT_NONE ||
					!TryReserveBridgeDeckTrackdir(v, cur, td)) {
				break;
			}
			reserved_tiles.push_back(cur);
			success = true;
			break;
		}
		if (HasBridgeJunction(cur)) {
			const auto *j = GetBridgeJunctionConst(cur);
			if (j == nullptr || j->height != s->height || j->axis != s->axis ||
					HasTrainOnBridgeTile(cur, j->height) ||
					!TryReserveBridgeDeckTrackdir(v, cur, td)) {
				break;
			}
			reserved_tiles.push_back(cur);
			const TileIndex next = GetBridgeRailSegmentEnd(cur, exit_dir);
			if (!IsValidTile(next)) break;
			prev = cur;
			cur = next;
			continue;
		}
		break;
	}

	if (!success) {
		rollback();
		return false;
	}
	return true;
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
		if (const auto *s = GetBridgeSignalConst(t); s != nullptr) {
			removed += GetBridgeSignalInfrastructureCount(*s);
			_bridge_signals.erase(t);
			_bridge_deck_rail.erase(t);
			MarkTileDirtyByTile(t, VMDF_NOT_MAP_MODE);
		}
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
		if (s->seg_reserved != 0 || GetBridgeDeckReservedTrackBits(t) != TRACK_BIT_NONE ||
				HasTrainOnBridgeTile(t, s->height)) {
			return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}
	}
	return CommandCost();
}

void ClearBridgeSignals()
{
	_bridge_signals.clear();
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
	if (s.style > _num_new_signal_styles) return "Bridge signal has invalid style";
	const uint8_t allowed_mask = AxialSignalMask(s.axis);
	if (s.present == 0 || (s.present & ~allowed_mask) != 0) return "Bridge signal has invalid present bitmask";
	if (s.type == SignalType::PathOneWay && s.present == allowed_mask) return "One-way bridge signal present in both directions";
	if ((s.states & ~s.present) != 0) return "Bridge signal state outside present bitmask";
	const uint8_t axial_dirs = static_cast<uint8_t>((1u << to_underlying(AxisToDiagDir(s.axis))) | (1u << to_underlying(ReverseDiagDir(AxisToDiagDir(s.axis)))));
	if ((s.seg_reserved & ~axial_dirs) != 0) return "Bridge signal has invalid segment reservation bitmask";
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
		if (existing->seg_reserved != 0 || GetBridgeDeckReservedTrackBits(tile) != TRACK_BIT_NONE ||
				HasTrainOnBridgeTile(tile, height)) {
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
			if (Company *c = Company::GetIfValid(GetTileOwner(ramp_n)); c != nullptr) {
				c->infrastructure.signal -= GetBridgeSignalInfrastructureCount(*existing);
			}
			_bridge_signals.erase(tile);
			_bridge_deck_rail.erase(tile);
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

	if (existing == nullptr) {
		if (convert) return CommandCost(STR_ERROR_THERE_ARE_NO_SIGNALS);
		if (!IsBridgeSignalStyleUsable(sigvar, signal_style, sigtype)) return CMD_ERROR;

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
			auto &ledger = _bridge_deck_rail[tile];
			ledger.tracks = AxisToTrackBits(axis);
			SyncBridgeDeckNodeMirrors(tile);
			if (Company *c = Company::GetIfValid(GetTileOwner(ramp_n)); c != nullptr) {
				c->infrastructure.signal += GetBridgeSignalInfrastructureCount(_bridge_signals.at(tile));
			}
			YapfNotifyTrackLayoutChange(tile, AxisToTrack(axis));
			MarkBridgeDirty(ramp_n, ramp_s, VMDF_NOT_MAP_MODE);
			MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
		}
		return cost;
	}

	/* Existing signal: flipping direction or converting requires clear tile & reservations. */
	if (existing->seg_reserved != 0 || GetBridgeDeckReservedTrackBits(tile) != TRACK_BIT_NONE ||
			HasTrainOnBridgeTile(tile, height)) {
		return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
	}

	if (convert) {
		if (existing->type == sigtype && existing->variant == sigvar && existing->style == signal_style) {
			return CommandCost();
		}
		if (!IsBridgeSignalStyleUsable(sigvar, signal_style, sigtype)) return CMD_ERROR;
		/* Like stock signal conversion, changing variant or style costs build + clear; type-only is free. */
		CommandCost cost(ExpensesType::Construction);
		if (existing->variant != sigvar || existing->style != signal_style) {
			cost.AddCost(_price[Price::BuildSignals]);
			cost.AddCost(_price[Price::ClearSignals]);
		}
		if (flags.Test(DoCommandFlag::Execute)) {
			const uint8_t old_present = existing->present;
			existing->type = sigtype;
			existing->variant = sigvar;
			existing->style = signal_style;
			if (sigtype == SignalType::PathOneWay && existing->present == AxialSignalMask(axis)) {
				existing->present = InitialBridgeSignalPresent(axis, sigtype);
			}
			existing->states &= existing->present;
			if (existing->present != old_present) {
				if (Company *c = Company::GetIfValid(GetTileOwner(ramp_n)); c != nullptr) {
					c->infrastructure.signal -= CountBits(old_present);
					c->infrastructure.signal += GetBridgeSignalInfrastructureCount(*existing);
				}
			}
			YapfNotifyTrackLayoutChange(tile, AxisToTrack(axis));
			MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, static_cast<int>(height) - static_cast<int>(TileHeight(tile)));
		}
		return cost;
	}

	/* Clicking an existing bridge deck signal cycles/flips its direction at zero construction cost. */
	CommandCost cost(ExpensesType::Construction);
	if (flags.Test(DoCommandFlag::Execute)) {
		const uint8_t old_present = existing->present;
		existing->present = CycleBridgeSignalPresent(axis, existing->type, existing->present);
		existing->states &= existing->present;
		if (Company *c = Company::GetIfValid(GetTileOwner(ramp_n)); c != nullptr) {
			c->infrastructure.signal -= CountBits(old_present);
			c->infrastructure.signal += GetBridgeSignalInfrastructureCount(*existing);
		}
		YapfNotifyTrackLayoutChange(tile, AxisToTrack(axis));
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, static_cast<int>(height) - static_cast<int>(TileHeight(tile)));
	}
	return cost;
}

CommandCost CmdBridgeSignalDrag(DoCommandFlags flags, TileIndex start_tile, TileIndex end_tile, SignalType sigtype, SignalVariant sigvar, uint8_t signal_style, bool remove, uint8_t signal_density)
{
	if (!IsValidTile(start_tile) || !IsValidTile(end_tile)) return CMD_ERROR;
	if (!IsBridgeAbove(start_tile)) return CMD_ERROR;
	if (signal_density == 0 || signal_density > MAX_SIGNAL_DRAG_DISTANCE) return CMD_ERROR;
	if (!remove && !IsBridgeDeckSignalTypeAllowed(sigtype)) return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
	if (sigvar != SignalVariant::Electric && sigvar != SignalVariant::Semaphore) return CMD_ERROR;
	if (!remove && !IsBridgeSignalStyleUsable(sigvar, signal_style, sigtype)) return CMD_ERROR;

	const TileIndex ramp_n = GetNorthernBridgeEnd(start_tile);
	const TileIndex ramp_s = GetSouthernBridgeEnd(start_tile);
	if (GetTunnelBridgeTransportType(ramp_n) != TransportType::Rail) return CMD_ERROR;

	CommandCost ret = CheckTileOwnership(ramp_n);
	if (ret.Failed()) return ret;
	if (IsTunnelBridgeWithSignalSimulation(ramp_n) || IsTunnelBridgeWithSignalSimulation(ramp_s)) {
		return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);
	}

	const Axis axis = GetBridgeAxis(start_tile);
	const DiagDirection south_dir = AxisToDiagDir(axis);
	const DiagDirection north_dir = ReverseDiagDir(south_dir);
	const TileIndexDiff south_step = TileOffsByDiagDir(south_dir);

	/* Tolerate overshoot past the ramps or an off-span end tile: clamp both endpoints onto middle tiles
	 * of this bridge along the axis and derive the drag direction from the clamped target coordinate. */
	const int start_coord = (axis == Axis::X) ? static_cast<int>(TileX(start_tile)) : static_cast<int>(TileY(start_tile));
	const int end_coord = (axis == Axis::X) ? static_cast<int>(TileX(end_tile)) : static_cast<int>(TileY(end_tile));
	const int north_coord = (axis == Axis::X) ? static_cast<int>(TileX(ramp_n)) : static_cast<int>(TileY(ramp_n));
	const int south_coord = (axis == Axis::X) ? static_cast<int>(TileX(ramp_s)) : static_cast<int>(TileY(ramp_s));
	const int first_middle = std::min(north_coord + 1, south_coord - 1);
	const int last_middle = std::max(north_coord + 1, south_coord - 1);
	const int clamped_start = std::clamp(start_coord, first_middle, last_middle);
	const int clamped_end = std::clamp(end_coord, first_middle, last_middle);
	const TileIndex deck_start = ramp_n + south_step * (clamped_start - north_coord);
	const bool forward = clamped_end >= clamped_start;
	const DiagDirection drag_dir = forward ? south_dir : north_dir;
	const TileIndexDiff step = TileOffsByDiagDir(drag_dir);
	const uint dist = static_cast<uint>(std::abs(clamped_end - clamped_start));
	const uint stride = remove ? 1u : static_cast<uint>(signal_density);

	/* Dry-run pass over all stepped tiles first so execution is verified up-front. */
	std::vector<TileIndex> targets;
	CommandCost total_cost(ExpensesType::Construction);
	CommandCost last_error;
	DoCommandFlags test_flags = flags;
	test_flags.Reset(DoCommandFlag::Execute);

	for (uint i = 0; i <= dist; i += stride) {
		const TileIndex t = deck_start + step * static_cast<int>(i);
		if (GetNorthernBridgeEnd(t) != ramp_n || GetSouthernBridgeEnd(t) != ramp_s) continue;
		if (remove) {
			if (!HasBridgeSignal(t)) continue;
		} else {
			if (HasBridgeSignal(t) || HasBridgeJunction(t) || GetBridgePlatform(t) != nullptr || GetBridgeWaypoint(t) != nullptr) {
				last_error = HasBridgeJunction(t) ? CommandCost(STR_ERROR_MUST_REMOVE_RAILROAD_TRACK)
						: (GetBridgePlatform(t) != nullptr || GetBridgeWaypoint(t) != nullptr) ? CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST)
						: CommandCost(STR_ERROR_ALREADY_BUILT);
				continue;
			}
		}
		const CommandCost c = CmdBridgeSignal(test_flags, t, sigtype, sigvar, signal_style, remove, false);
		if (c.Failed()) {
			last_error = c;
			continue;
		}
		total_cost.AddCost(c.GetCost());
		targets.push_back(t);
	}

	if (targets.empty()) {
		return last_error.Failed() ? last_error : CommandCost(remove ? STR_ERROR_THERE_ARE_NO_SIGNALS : STR_ERROR_ALREADY_BUILT);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		CommandCost actual_cost(ExpensesType::Construction);
		uint successes = 0;
		for (TileIndex t : targets) {
			const CommandCost c = CmdBridgeSignal(flags, t, sigtype, sigvar, signal_style, remove, false);
			if (c.Failed()) continue;
			++successes;
			actual_cost.AddCost(c.GetCost());
			if (!remove && sigtype == SignalType::PathOneWay) {
				if (auto *s = GetBridgeSignal(t); s != nullptr) {
					const uint8_t desired = InitialBridgeSignalPresent(axis, sigtype, drag_dir);
					const uint8_t old_present = s->present;
					s->present = desired;
					SyncBridgeDeckNodeMirrors(t);
					if (s->present != old_present) {
						if (Company *owner = Company::GetIfValid(GetTileOwner(ramp_n)); owner != nullptr) {
							owner->infrastructure.signal -= CountBits(old_present);
							owner->infrastructure.signal += CountBits(s->present);
						}
					}
				}
			}
		}
		if (successes == 0) {
			return last_error.Failed() ? last_error : CommandCost(remove ? STR_ERROR_THERE_ARE_NO_SIGNALS : STR_ERROR_ALREADY_BUILT);
		}
		return actual_cost;
	}
	return total_cost;
}
