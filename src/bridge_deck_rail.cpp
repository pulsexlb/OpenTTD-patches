/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file bridge_deck_rail.cpp Implementation of the virtual bridge deck track layer. */

#include "stdafx.h"
#include "bridge_deck_rail.h"

#include "bridge_junction.h"
#include "bridge_signal.h"
#include "bridge_map.h"
#include "tile_map.h"
#include "track_func.h"
#include "direction_func.h"
#include "rail_map.h"
#include "settings_type.h"
#include "date_func.h"
#include "signal_func.h"
#include "station_base.h"
#include "train.h"
#include "tunnelbridge_map.h"
#include "viewport_func.h"

std::map<TileIndex, BridgeDeckRail> _bridge_deck_rail;

static void RefreshDeckTile(TileIndex tile)
{
	if (IsBridgeAbove(tile) && _settings_client.gui.show_track_reservation) {
		MarkBridgeDirty(GetNorthernBridgeEnd(tile), GetSouthernBridgeEnd(tile), VMDF_NOT_MAP_MODE);
	}
	MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
}

bool IsBridgeDeckRailTile(TileIndex tile)
{
	if (!IsValidTile(tile) || IsBridgeTile(tile) || !IsBridgeAbove(tile)) return false;
	const TileIndex ramp = GetNorthernBridgeEnd(tile);
	if (!IsRailBridgeHeadTile(ramp)) return false;
	return true;
}

TrackBits GetBridgeDeckTrackBits(TileIndex tile)
{
	if (const auto it = _bridge_deck_rail.find(tile); it != _bridge_deck_rail.end()) return it->second.tracks;
	if (const auto *j = GetBridgeJunctionConst(tile); j != nullptr) return j->tracks;
	if (const auto *s = GetBridgeSignalConst(tile); s != nullptr) return AxisToTrackBits(s->axis);
	if (IsBridgeDeckRailTile(tile)) return AxisToTrackBits(GetBridgeAxis(tile));
	return TRACK_BIT_NONE;
}

TrackBits GetBridgeDeckReservedTrackBits(TileIndex tile)
{
	const auto it = _bridge_deck_rail.find(tile);
	return it != _bridge_deck_rail.end() ? it->second.reserved : TRACK_BIT_NONE;
}

uint8_t GetBridgeDeckReservedDirs(TileIndex tile)
{
	const auto it = _bridge_deck_rail.find(tile);
	return it != _bridge_deck_rail.end() ? it->second.reserved_dirs : 0;
}

VehicleID GetBridgeDeckReservationOwner(TileIndex tile)
{
	const auto it = _bridge_deck_rail.find(tile);
	return it != _bridge_deck_rail.end() ? it->second.owner : VehicleID::Invalid();
}

void SyncBridgeDeckNodeMirrors(TileIndex tile)
{
	const TrackBits res = GetBridgeDeckReservedTrackBits(tile);
	const uint8_t dirs = GetBridgeDeckReservedDirs(tile);

	if (auto *j = GetBridgeJunction(tile); j != nullptr) {
		j->reserved = res & j->tracks;
		j->seg_reserved = dirs;
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	}

	if (auto *s = GetBridgeSignal(tile); s != nullptr) {
		/* Only clear lamp bits whose direction lost its booking; setting green is
		 * done by TryReserveBridgeDeckTrackdir so a front-passed red aspect (tail
		 * still on the signal tile) is never overwritten back to green. */
		uint8_t allowed = 0;
		const Trackdir base = DiagDirToDiagTrackdir(AxisToDiagDir(s->axis));
		for (Trackdir td : {base, ReverseTrackdir(base)}) {
			const DiagDirection exit_d = TrackdirToExitdir(td);
			if ((dirs & (1u << to_underlying(exit_d))) != 0 && (res & TrackToTrackBits(TrackdirToTrack(td))) != TRACK_BIT_NONE) {
				allowed |= SignalAlongTrackdir(td);
			}
		}
		s->seg_reserved = dirs;
		s->states &= allowed;
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	}
}

bool TryReserveBridgeDeckTrackdir(const Train *v, TileIndex tile, Trackdir td)
{
	if (!IsBridgeDeckRailTile(tile) || !IsValidTrackdir(td) || TrackdirToTrack(td) >= TRACK_END) {
		return false;
	}
	const Track track = TrackdirToTrack(td);
	const TrackBits bits = TrackToTrackBits(track);
	if ((GetBridgeDeckTrackBits(tile) & bits) == TRACK_BIT_NONE) {
		return false;
	}
	if (HasBridgeOnewaySignalBlockingTrackdir(tile, td)) {
		return false;
	}

	const VehicleID owner = v != nullptr ? (v->Primary() != nullptr ? v->Primary()->index : v->index) : VehicleID::Invalid();
	const uint8_t dir_mask = static_cast<uint8_t>(1u << to_underlying(TrackdirToExitdir(td)));
	auto it = _bridge_deck_rail.find(tile);
	if (it != _bridge_deck_rail.end()) {
		const TrackBits next = it->second.reserved | bits;
		if (TracksOverlap(next)) {
			return false;
		}
		if ((it->second.reserved & bits) != TRACK_BIT_NONE) {
			/* Same track already booked: only idempotent re-entry by the same owner
			 * along the exact same exit direction is allowed (ground TryReserveTrack
			 * rejects any already-reserved track bit outright). */
			if ((it->second.reserved_dirs & dir_mask) == 0) {
				return false;
			}
			if (it->second.owner != owner && owner != VehicleID::Invalid() && it->second.owner != VehicleID::Invalid()) {
				return false;
			}
		} else if (it->second.reserved != TRACK_BIT_NONE && owner != VehicleID::Invalid() &&
				it->second.owner != VehicleID::Invalid() && it->second.owner != owner) {
			/* Ledger carries one owner per tile; never mix two consists on one tile. */
			return false;
		}
	} else {
		it = _bridge_deck_rail.emplace(tile, BridgeDeckRail{GetBridgeDeckTrackBits(tile), TRACK_BIT_NONE, 0, VehicleID::Invalid()}).first;
	}
	it->second.tracks = GetBridgeDeckTrackBits(tile);
	it->second.reserved |= bits;
	it->second.reserved_dirs |= dir_mask;
	if (owner != VehicleID::Invalid() || it->second.owner == VehicleID::Invalid()) it->second.owner = owner;
	SyncBridgeDeckNodeMirrors(tile);
	if (const auto *s = GetBridgeSignalConst(tile); s != nullptr) {
		SetBridgeSignalStateByTrackdir(tile, td, SignalState::Green);
	}
	RefreshDeckTile(tile);
	return true;
}

void UnreserveBridgeDeckTrackdir(TileIndex tile, Trackdir td)
{
	auto it = _bridge_deck_rail.find(tile);
	if (it == _bridge_deck_rail.end() || !IsValidTrackdir(td)) return;
	const Track track = TrackdirToTrack(td);
	const DiagDirection exit_d = TrackdirToExitdir(td);
	it->second.reserved_dirs &= ~static_cast<uint8_t>(1u << to_underlying(exit_d));
	if ((it->second.reserved_dirs & (1u << to_underlying(ReverseDiagDir(exit_d)))) == 0) {
		it->second.reserved &= ~TrackToTrackBits(track);
	}
	if (it->second.reserved == TRACK_BIT_NONE && it->second.reserved_dirs == 0) {
		_bridge_deck_rail.erase(it);
		SyncBridgeDeckNodeMirrors(tile);
	} else {
		if (it->second.reserved == TRACK_BIT_NONE) it->second.owner = VehicleID::Invalid();
		SyncBridgeDeckNodeMirrors(tile);
	}
	SetBridgeSignalStateByTrackdir(tile, td, SignalState::Red);
	RefreshDeckTile(tile);
}

void UnreserveBridgeDeckTrackdirIfOwner(TileIndex tile, Trackdir td, VehicleID owner)
{
	const auto it = _bridge_deck_rail.find(tile);
	if (it == _bridge_deck_rail.end()) return;
	if (owner != VehicleID::Invalid() && it->second.owner != owner) return;
	UnreserveBridgeDeckTrackdir(tile, td);
}

void ReleaseBridgeDeckReservationsForOwner(VehicleID owner)
{
	if (owner == VehicleID::Invalid()) return;
	for (auto it = _bridge_deck_rail.begin(); it != _bridge_deck_rail.end();) {
		const TileIndex tile = it->first;
		if (it->second.owner == owner) {
			it = _bridge_deck_rail.erase(it);
			SyncBridgeDeckNodeMirrors(tile);
			RefreshDeckTile(tile);
		} else {
			++it;
		}
	}
}

void ClearBridgeDeckRailOnSpan(TileIndex ramp_n, TileIndex ramp_s)
{
	const DiagDirection dir = GetTunnelBridgeDirection(ramp_n);
	const TileIndexDiff delta = TileOffsByDiagDir(dir);
	for (TileIndex t = ramp_n + delta; t != ramp_s; t += delta) {
		_bridge_deck_rail.erase(t);
	}
}

void ReconcileLoadedBridgeDeckReservations()
{
	/* Saves from another session may carry stale ledger reservations whose owning
	 * consist has already moved on, or come from pre-ledger saves with no BDRL chunk.
	 * Keep only forward chains reachable tile-by-tile from a live train's current
	 * bridge deck position; drop every other orphaned bit so no signal is stuck red
	 * on load and no consist starts with a broken partial chain. */
	const std::map<TileIndex, BridgeDeckRail> saved = _bridge_deck_rail;

	_bridge_deck_rail.clear();
	for (auto &[tile, j] : _bridge_junctions) {
		j.reserved = TRACK_BIT_NONE;
		j.seg_reserved = 0;
	}
	for (auto &[tile, s] : _bridge_signals) {
		s.states = 0;
		s.seg_reserved = 0;
	}

	for (Train *t : Train::Iterate()) {
		if (t->Primary() != t || t->vehstatus.Test(VehState::Hidden) || t->IsVirtualOrCarried()) continue;
		const Train *front = t->GetMovingFront();
		if (front == nullptr || !(front->track & TRACK_BIT_WORMHOLE) || !IsRailBridgeHeadTile(front->tile)) continue;

		const TileIndex cur = TileVirtXY(front->x_pos, front->y_pos);
		if (!IsBridgeDeckRailTile(cur)) continue;
		const Axis axis = DiagDirToAxis(GetTunnelBridgeDirection(front->tile));
		const DiagDirection dir = DirToDiagDirAlongAxis(front->GetMovingDirection(), axis);
		if (!IsValidDiagDirection(dir)) continue;

		/* Walk forward from the physical deck position through consecutively booked
		 * tiles belonging to this route in the snapshot. The current tile itself is
		 * kept reserved if still owned by this consist so the chain stays anchored. */
		Trackdir td = DiagDirToDiagTrackdir(dir);
		TileIndex tile = cur;
		for (uint i = 0; i < 512; ++i) {
			const Track track = TrackdirToTrack(td);
			const TrackBits bits = TrackToTrackBits(track);
			auto sit = saved.find(tile);
			if (sit == saved.end() || (sit->second.reserved & bits) == TRACK_BIT_NONE ||
					(sit->second.reserved_dirs & (1u << to_underlying(dir))) == 0) break;

			if (!TryReserveBridgeDeckTrackdir(t, tile, td)) break;

			/* Advance one deck tile in `dir`; stop at junctions only if the chosen
			 * branch continues booking the same straight direction, else follow trackdir. */
			const TileIndex next = TileAddByDiagDir(tile, dir);
			if (!IsValidTile(next)) break;
			if (IsBridgeDeckRailTile(next)) {
				if ((GetBridgeDeckTrackBits(next) & bits) == TRACK_BIT_NONE) break;
				tile = next;
				continue;
			}
			if (IsRailBridgeHeadTile(next) && GetTunnelBridgeDirection(next) == ReverseDiagDir(dir)) {
				/* Far ramp reservation stays on the ground bridge-head bit, not the middle-tile ledger. */
				if ((GetBridgeDeckReservedTrackBits(tile) & bits) == TRACK_BIT_NONE) break;
				break;
			}
			break;
		}
	}

	/* Reset lookahead on bridge trains so FollowTrainReservation and braking
	 * rebuild cleanly from the reconciled chains on the next tick. */
	for (Train *t : Train::Iterate()) {
		if (t->Primary() != t) continue;
		const Train *front = t->GetMovingFront();
		if (front != nullptr && (front->track & TRACK_BIT_WORMHOLE)) t->lookahead.reset();
	}
}
