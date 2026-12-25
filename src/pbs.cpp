/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file pbs.cpp PBS support routines. */

#include "stdafx.h"
#include "waypoint_func.h"
#include "waypoint_base.h"
#include <deque>
#include <queue>
#include "debug.h"
#include "pbs.h"
#include "bridge_junction.h"
#include "bridge_signal.h"
#include "underground_rail.h"
#include "underground_reservation.h"
#include "viewport_func.h"
#include "vehicle_func.h"
#include "newgrf_station.h"
#include "rail_platform_geometry.h"
#include "pathfinder/follow_track.hpp"
#include "pathfinder/pathfinder_func.h"
#include "tracerestrict.h"
#include "tracerestrict_overtaking.h"
#include "newgrf_newsignals.h"
#include "train_speed_adaptation.h"
#include "bridge_signal_map.h"
#include "3rdparty/cpp-btree/btree_set.h"

#include "table/strings.h"

#include "safeguards.h"

/**
 * Get the reserved trackbits for any tile, regardless of type.
 * @param t the tile
 * @return the reserved trackbits. TRACK_BIT_NONE on nothing reserved or
 *     a tile without rail.
 */
TrackBits GetReservedTrackbits(TileIndex t)
{
	switch (GetTileType(t)) {
		case TileType::Railway:
			if (IsRailDepot(t)) return GetDepotReservationTrackBits(t);
			if (IsPlainRail(t)) return GetRailReservationTrackBits(t);
			break;

		case TileType::Road:
			if (IsLevelCrossing(t)) return GetCrossingReservationTrackBits(t);
			break;

		case TileType::Station:
			if (HasStationRail(t)) return GetStationReservationTrackBits(t);
			break;

		case TileType::TunnelBridge:
			if (GetTunnelBridgeTransportType(t) == TransportType::Rail) return GetTunnelBridgeReservationTrackBits(t);
			break;

		default:
			break;
	}
	return TRACK_BIT_NONE;
}

/**
 * Set the reservation for a complete station platform.
 * @pre IsRailStationTile(start)
 * @param start starting tile of the platform
 * @param td the track and direction in which to follow the platform
 * @param b the state the reservation should be set to
 */
void SetRailStationPlatformReservation(TileIndex start, Trackdir td, bool b)
{
	const RailPlatformPosition origin{start, td};
	if (!IsRailStationTile(start) || !origin.IsPlatform()) return;

	for (auto p = origin; p.IsContinuationOf(origin); p = p.Next()) {
		if (!b) PortalExitReservationAttempt::Forget(p.tile, p.GetTrack());
		SetRailStationReservation(p.tile, p.GetTrack(), b);
		MarkTileDirtyByTile(p.tile, VMDF_NOT_MAP_MODE);
	}
}

/** Check whether a station platform is free of any other train. */
bool IsRailStationPlatformFree(const Train *v, TileIndex start, Trackdir td)
{
	const RailPlatformPosition origin{start, td};
	for (auto p = origin; p.IsContinuationOf(origin); p = p.Next()) {
		for (const Train *t : VehiclesOnTile<VehicleType::Train>(p.tile)) {
			if (IsTrainInUndergroundLayer(t)) continue;
			if (t->vehstatus.Any({VehState::Crashed, VehState::Hidden})) continue;
			if (t->Primary() == v->Primary()) continue;
			if (HasBit(t->track, p.GetTrack())) return false;
		}
	}
	return true;
}

PortalExitReservationAttempt *PortalExitReservationAttempt::current = nullptr;

PortalExitReservationAttempt::PortalExitReservationAttempt(const Train *owner) : previous(current), owner(owner)
{
	current = this;
}

void PortalExitReservationAttempt::Record(const Train *owner, TileIndex tile, Trackdir td)
{
	if (current == nullptr) return;
	Forget(tile, TrackdirToTrack(td));
	if (current->owner == owner) current->acquired.emplace_back(tile, td);
}

void PortalExitReservationAttempt::Forget(TileIndex tile, Track track)
{
	/* Once freed, the original booking no longer belongs to this transaction.
	 * A later native booking may acquire the same track without a transaction. */
	for (auto *attempt = current; attempt != nullptr; attempt = attempt->previous) {
		std::erase_if(attempt->acquired, [&](const auto &entry) {
			return entry.first == tile && TrackdirToTrack(entry.second) == track;
		});
	}
}

PortalExitReservationAttempt::~PortalExitReservationAttempt()
{
	current = this->previous;
	if (this->committed) return;
	for (auto it = this->acquired.rbegin(); it != this->acquired.rend(); ++it) {
		const auto [tile, td] = *it;
		if (HasReservedTracks(tile, TrackToTrackBits(TrackdirToTrack(td)))) UnreserveRailTrackdir(tile, td);
	}
}

/**
 * Try to reserve a specific track on a tile
 * This also sets PBS signals to green if reserving through the facing track direction
 * @param v the train performing the reservation
 * @param tile the tile
 * @param td the track direction
 * @param trigger_stations whether to call station randomisation trigger
 * @return \c true if reservation was successful, i.e. the track was
 *     free and didn't cross any other reserved tracks.
 */
bool TryReserveRailTrackdir(const Train *v, TileIndex tile, Trackdir td, bool trigger_stations)
{
	if (IsApproachToReservedUndergroundExit(tile, td)) return false;
	if (v != nullptr && (IsPlainRailTile(tile) || HasStationTileRail(tile)) && _underground_reservations.Claims().contains(v->Primary()->index) &&
			HasForeignConsistOnTile(v, tile, TrackdirToTrack(td))) return false;
	bool success = TryReserveRailTrack(tile, TrackdirToTrack(td), trigger_stations);
	if (success) PortalExitReservationAttempt::Record(v, tile, td);
	if (success && HasPbsSignalOnTrackdir(tile, td)) {
		SetSignalStateByTrackdir(tile, td, SignalState::Green);
		MarkSingleSignalDirty(tile, td);
		if (_extra_aspects > 0) {
			SetSignalAspect(tile, TrackdirToTrack(td), 0);
			UpdateAspectDeferredWithVehicleRail(v, tile, td);
		}
	}
	return success;
}

/** An incoming path cannot use the sole surface entrance while the same mouth is booked for exit. */
bool IsApproachToReservedUndergroundExit(TileIndex tile, Trackdir td)
{
	if (_underground_reservations.Claims().empty()) return false;
	const TileIndex portal = GetUndergroundApproach(tile, td);
	if (portal == INVALID_TILE) return false;
	const auto direction = TrackdirToExitdir(td);
	const auto offset = TileIndexDiffCByDiagDir(direction);
	const int x = int(TileX(tile) * TILE_SIZE + TILE_SIZE / 2) + offset.x * (int(TILE_SIZE / 2) - (offset.x > 0));
	const int y = int(TileY(tile) * TILE_SIZE + TILE_SIZE / 2) + offset.y * (int(TILE_SIZE / 2) - (offset.y > 0));
	const int level = GetTileZ(portal);
	return abs(GetSlopePixelZ(x, y, true) - level * int(TILE_HEIGHT)) <= 1 &&
			_underground_reservations.IsDirectionReserved(portal, level, DiagDirToDiagTrackdir(ReverseDiagDir(direction)));
}

/**
 * Try to reserve a specific track on a tile
 * @param tile the tile
 * @param track the track
 * @param trigger_stations whether to call station randomisation trigger
 * @return \c true if reservation was successful, i.e. the track was
 *     free and didn't cross any other reserved tracks.
 */
bool TryReserveRailTrack(TileIndex tile, Track track, bool trigger_stations)
{
	assert_msg_tile((TrackdirBitsToTrackBits(GetTileTrackdirBits(tile, TransportType::Rail, 0)) & TrackToTrackBits(track)) != 0, tile,
			"{:X}, {:X}, {:X}", TrackdirBitsToTrackBits(GetTileTrackdirBits(tile, TransportType::Rail, 0)), track, TrackToTrackBits(track));

	switch (GetTileType(tile)) {
		case TileType::Railway:
			if (IsPlainRail(tile)) {
				bool changed = TryReserveTrack(tile, track);
				if (changed && _settings_client.gui.show_track_reservation) MarkTileGroundDirtyByTile(tile, VMDF_NOT_MAP_MODE);
				return changed;
			}
			if (IsRailDepot(tile)) {
				if (!HasDepotReservation(tile)) {
					SetDepotReservation(tile, true);
					MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE); // some GRFs change their appearance when tile is reserved
					return true;
				}
			}
			break;

		case TileType::Road:
			if (IsLevelCrossing(tile) && !HasCrossingReservation(tile)) {
				if (_settings_game.vehicle.safer_crossings) {
					if (IsCrossingOccupiedByRoadVehicle(tile)) return false;
					if (_settings_game.vehicle.adjacent_crossings) {
						const Axis axis = GetCrossingRoadAxis(tile);
						for (TileIndex t = tile; t < Map::Size() && IsLevelCrossingTile(t) && GetCrossingRoadAxis(t) == axis; t = TileAddByDiagDir(t, AxisToDiagDir(GetCrossingRoadAxis(t)))) {
							if (IsCrossingOccupiedByRoadVehicle(t)) return false;
						}
						for (TileIndex t = tile; t < Map::Size() && IsLevelCrossingTile(t) && GetCrossingRoadAxis(t) == axis; t = TileAddByDiagDir(t, ReverseDiagDir(AxisToDiagDir(GetCrossingRoadAxis(t))))) {
							if (IsCrossingOccupiedByRoadVehicle(t)) return false;
						}
					}
				}
				SetCrossingReservation(tile, true);
				UpdateLevelCrossing(tile, false);
				if (_settings_client.gui.show_track_reservation) MarkTileGroundDirtyByTile(tile, VMDF_NOT_MAP_MODE);
				return true;
			}
			break;

		case TileType::Station:
			if (HasStationRail(tile) && !HasBit(GetStationReservationTrackBits(tile), track)) {
				SetRailStationReservation(tile, track, true);
				if (trigger_stations) {
					auto *st = BaseStation::GetByTile(tile);
					TriggerStationRandomisation(st, tile, StationRandomTrigger::PathReservation);
					TriggerStationAnimation(st, tile, StationAnimationTrigger::PathReservation);
				}
				MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE); // some GRFs need redraw after reserving track
				return true;
			}
			break;

		case TileType::TunnelBridge:
			if (GetTunnelBridgeTransportType(tile) == TransportType::Rail) {
				if (IsTunnel(tile) && !HasTunnelReservation(tile)) {
					SetTunnelReservation(tile, true);
					MarkBridgeOrTunnelDirtyOnReservationChange(tile, VMDF_NOT_MAP_MODE);
					return true;
				}
				if (IsBridge(tile) && TryReserveRailBridgeHead(tile, track)) {
					MarkBridgeOrTunnelDirtyOnReservationChange(tile, VMDF_NOT_MAP_MODE);
					return true;
				}
			}
			break;

		default:
			break;
	}
	return false;
}

/**
 * Lift the reservation of a specific trackdir on a tile
 * This also sets PBS signals to red if unreserving through the facing track direction
 * @param tile the tile
 * @param t the track
 */
void UnreserveRailTrackdir(TileIndex tile, Trackdir td)
{
	if (HasPbsSignalOnTrackdir(tile, td)) {
		SetSignalStateByTrackdir(tile, td, SignalState::Red);
		MarkSingleSignalDirty(tile, td);
	}
	UnreserveRailTrack(tile, TrackdirToTrack(td));
}

/**
 * Lift the reservation of a specific track on a tile
 * @param tile the tile
 * @param t the track
 */
void UnreserveRailTrack(TileIndex tile, Track t)
{
	assert_msg_tile(TrackdirBitsToTrackBits(GetTileTrackdirBits(tile, TransportType::Rail, 0)) & TrackToTrackBits(t), tile, "track: {:X}", t);
	PortalExitReservationAttempt::Forget(tile, t);

	switch (GetTileType(tile)) {
		case TileType::Railway:
			if (IsRailDepot(tile)) {
				SetDepotReservation(tile, false);
				MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
				break;
			}
			if (IsPlainRail(tile)) {
				UnreserveTrack(tile, t);
				if (_settings_client.gui.show_track_reservation) MarkTileGroundDirtyByTile(tile, VMDF_NOT_MAP_MODE);
			}
			break;

		case TileType::Road:
			if (IsLevelCrossing(tile)) {
				SetCrossingReservation(tile, false);
				UpdateLevelCrossing(tile);
				if (_settings_client.gui.show_track_reservation) MarkTileGroundDirtyByTile(tile, VMDF_NOT_MAP_MODE);
			}
			break;

		case TileType::Station:
			if (HasStationRail(tile)) {
				SetRailStationReservation(tile, t, false);
				MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
			}
			break;

		case TileType::TunnelBridge:
			if (GetTunnelBridgeTransportType(tile) == TransportType::Rail) {
				if (IsTunnel(tile)) {
					SetTunnelReservation(tile, false);
				} else {
					UnreserveRailBridgeHeadTrack(tile, t);
				}
				if (IsTunnelBridgeSignalSimulationExit(tile) && IsTunnelBridgeEffectivelyPBS(tile) && IsTrackAcrossTunnelBridge(tile, t)) {
					if (IsTunnelBridgePBS(tile)) {
						SetTunnelBridgeExitSignalState(tile, SignalState::Red);
						if (_extra_aspects > 0) PropagateAspectChange(tile, GetTunnelBridgeExitTrackdir(tile), 0);
					} else {
						UpdateSignalsOnSegment(tile, DiagDirection::Invalid, GetTileOwner(tile));
					}
				}
				MarkBridgeOrTunnelDirtyOnReservationChange(tile, VMDF_NOT_MAP_MODE);
			}
			break;

		default:
			break;
	}
}

/** Release an unsignalled crossing as a unit, ignoring only a vehicle that is leaving it. */
bool TryClearUnsignalledRailTunnelBridgeReservation(TileIndex tile, const Train *leaving)
{
	const TileIndex end = GetOtherTunnelBridgeEnd(tile);
	if (IsTunnelBridgeWithSignalSimulation(tile) || IsTunnelBridgeWithSignalSimulation(end)) return false;
	if (IsBridge(tile) && (BridgeHasJunctions(std::min(tile, end), std::max(tile, end)) || BridgeHasSignals(std::min(tile, end), std::max(tile, end)))) {
		/* A bridge split by mid-bridge junctions or physical signals releases each ramp's logical sub-segment independently. */
		const DiagDirection bridge_dir = GetTunnelBridgeDirection(tile);
		const TileIndex seg_end = GetBridgeRailSegmentEnd(tile, bridge_dir);
		if (!IsBridgeRailSegmentFree(tile, seg_end)) return false;
		for (const Train *u : VehiclesOnTile<VehicleType::Train>(tile)) {
			if (u->Primary() == (leaving != nullptr ? leaving->Primary() : nullptr)) continue;
			if (!u->vehstatus.Test(VehState::Hidden) && !u->IsVirtualOrCarried() &&
					(!(u->track & TRACK_BIT_WORMHOLE) || TileVirtXY(u->x_pos, u->y_pos) == tile)) return false;
		}
		if (HasBridgeSignal(seg_end)) {
			SetBridgeSignalSegmentReserved(seg_end, ReverseDiagDir(bridge_dir), false);
		} else if (HasBridgeJunction(seg_end)) {
			SetBridgeJunctionSegmentReserved(seg_end, ReverseDiagDir(bridge_dir), false);
		}
		if (!HasAcrossTunnelBridgeReservation(tile)) return true;
		UnreserveAcrossRailTunnelBridge(tile);
		MarkBridgeOrTunnelDirtyOnReservationChange(tile, VMDF_NOT_MAP_MODE);
		return true;
	}
	/* Wormhole vehicles are indexed at their entrance. Test the real crossing
	 * and both ramps, not surface tiles along its projected map coordinates. */
	if (TunnelBridgeIsFree(tile, end, leaving, TBIFM_ACROSS_ONLY).Failed()) return false;
	if (!HasAcrossTunnelBridgeReservation(tile) && !HasAcrossTunnelBridgeReservation(end)) return true;

	UnreserveAcrossRailTunnelBridge(tile);
	UnreserveAcrossRailTunnelBridge(end);
	MarkBridgeOrTunnelDirtyOnReservationChange(tile, VMDF_NOT_MAP_MODE);
	MarkBridgeOrTunnelDirtyOnReservationChange(end, VMDF_NOT_MAP_MODE);
	return true;
}

/** Release a wreck's crossing without swallowing an attached approach reservation. */
bool TryClearUnsignalledRailTunnelBridgeReservationAfterWreck(TileIndex tile, const Train *remaining_wreck)
{
	const TileIndex end = GetOtherTunnelBridgeEnd(tile);
	for (TileIndex portal : {tile, end}) {
		for (Track track : SetTrackBitIterator(GetAcrossTunnelBridgeReservationTrackBits(portal))) {
			const Trackdir into = TrackExitdirToTrackdir(track, GetTunnelBridgeDirection(portal));
			const DiagDirection out = TrackdirToExitdir(ReverseTrackdir(into));
			const TileIndexDiffC delta = TileIndexDiffCByDiagDir(out);
			const TileIndex approach = TileAddWrap(portal, delta.x, delta.y);
			if (!IsValidTile(approach)) continue;
			const TrackBits attached = GetReservedTrackbits(approach) & DiagdirReachesTracks(out);
			if (attached == TRACK_BIT_NONE) continue;

			/* With no live ownership metadata, keep any attached reservation
			 * unless it is physically blocked by the rest of this wreck. */
			TrackBits wreck_tracks = TRACK_BIT_NONE;
			if (remaining_wreck != nullptr) {
				for (const Train *part : VehiclesOnTile<VehicleType::Train>(approach)) {
					if (IsTrainInUndergroundLayer(part)) continue;
					if (part->First() == remaining_wreck) {
						wreck_tracks |= part->track;
					} else if ((part->track & (attached | TRACK_BIT_WORMHOLE)) != TRACK_BIT_NONE) {
						return false;
					}
				}
			}
			if ((attached & ~wreck_tracks) != TRACK_BIT_NONE) return false;
		}
	}
	return TryClearUnsignalledRailTunnelBridgeReservation(tile);
}

/** Repair an incomplete bridge reservation only when no live path can reach it. */
bool TryClearDetachedRailBridgeReservation(TileIndex tile)
{
	if (!IsRailBridgeHeadTile(tile) || !HasAcrossBridgeReservation(tile)) return false;

	const TileIndex other_end = GetOtherBridgeEnd(tile);
	if (HasAcrossBridgeReservation(other_end)) return false;
	if (BridgeHasJunctions(std::min(tile, other_end), std::max(tile, other_end)) || BridgeHasSignals(std::min(tile, other_end), std::max(tile, other_end))) return false;

	if (IsTunnelBridgeWithSignalSimulation(tile) || IsTunnelBridgeWithSignalSimulation(other_end)) {
		/* A one-way entrance may legitimately be the end of a reservation
		 * while the exit ramp is unreserved. Require a break on its actual
		 * approach as well as an empty span before discarding the lone bit. */
		if (!IsTunnelBridgeSignalSimulationEntranceOnly(tile) || !IsTunnelBridgeSignalSimulationExitOnly(other_end) ||
				GetTunnelBridgeEntranceSignalState(tile) != SignalState::Green ||
				IsTunnelBridgeRestrictedSignal(tile) || IsTunnelBridgeRestrictedSignal(other_end)) return false;

		const Trackdir into = GetTunnelBridgeEntranceTrackdir(tile);
		const Track track = TrackdirToTrack(into);
		if (GetAcrossBridgeReservationTrackBits(tile) != TrackToTrackBits(track)) return false;
		const auto out = TrackdirToExitdir(ReverseTrackdir(into));
		const auto delta = TileIndexDiffCByDiagDir(out);
		const TileIndex approach = TileAddWrap(tile, delta.x, delta.y);
		if (!IsValidTile(approach) || _unfinished_portals.contains(approach) ||
				(GetReservedTrackbits(approach) & DiagdirReachesTracks(out)) != TRACK_BIT_NONE ||
				TunnelBridgeIsFree(tile, other_end, nullptr, TBIFM_ACROSS_ONLY).Failed() ||
				GetTrainForReservation(tile, track) != nullptr) return false;

		UnreserveRailTrackdir(tile, into);
		return true;
	}

	/* The wreck cleanup with no ignored vehicle also checks every attached
	 * approach and both heads for live traffic. Clear only the across bits. */
	return TryClearUnsignalledRailTunnelBridgeReservationAfterWreck(tile, nullptr);
}

/** Flags for FollowReservation */
enum FollowReservationFlags {
	FRF_NONE                 = 0,        ///< No flags
	FRF_IGNORE_ONEWAY        = 0x01,     ///< Ignore one way signals in the opposite direction
	FRF_TB_EXIT_FREE         = 0x02,     ///< Exit of starting tunnel/bridge is free
	FRF_PROVE_CONTIGUOUS    = 0x04,     ///< Stop at gaps in skipped platforms or ambiguous reservations
};
DECLARE_ENUM_AS_BIT_SET(FollowReservationFlags)

static void CheckCurveLookAhead(const Train *v, TrainReservationLookAhead *lookahead, int end_position, int z, RailType rt)
{
	/* Coarse filter: remove curves beyond train length */
	while (!lookahead->curves.empty() && lookahead->curves.front().position < end_position - v->gcache.cached_total_length) {
		lookahead->curves.pop_front();
	}

	if (lookahead->curves.empty() || v->Next() == nullptr) return;

	static const int absolute_max_speed = UINT16_MAX;
	int max_speed = absolute_max_speed;

	int curvecount[2] = {0, 0};

	/* first find the curve speed limit */
	int numcurve = 0;
	int sum = 0;
	int pos = 0;
	int lastpos = -1;
	const Train *u = v->Next();
	int veh_offset = v->CalcNextVehicleOffset();
	for (auto iter = lookahead->curves.rbegin(); iter != lookahead->curves.rend(); ++iter) {
		const TrainReservationLookAheadCurve &curve = *iter;
		int delta = end_position - curve.position;
		while (delta >= veh_offset) {
			if (u->Next() != nullptr) {
				veh_offset += u->CalcNextVehicleOffset();
				u = u->Next();
				pos++;
			} else {
				u = nullptr;
				break;
			}
		}
		if (u == nullptr) break;

		if (curve.dir_diff == DirDiff::Left45) curvecount[0]++;
		if (curve.dir_diff == DirDiff::Right45) curvecount[1]++;
		if (curve.dir_diff == DirDiff::Left45 || curve.dir_diff == DirDiff::Right45) {
			if (lastpos != -1) {
				numcurve++;
				sum += pos - lastpos;
				if (pos - lastpos == 1 && max_speed > 88) {
					max_speed = 88;
				}
			}
			lastpos = pos;
		}

		/* if we have a 90 degree turn, fix the speed limit to 60 */
		if (curve.dir_diff == DirDiff::Left90 || curve.dir_diff == DirDiff::Right90) {
			max_speed = 61;
		}
	}

	if (numcurve > 0 && max_speed > 88) {
		if (curvecount[0] == 1 && curvecount[1] == 1) {
			max_speed = absolute_max_speed;
		} else {
			sum /= numcurve;
			max_speed = 232 - (13 - Clamp(sum, 1, 12)) * (13 - Clamp(sum, 1, 12));
		}
	}

	if (max_speed != absolute_max_speed) {
		/* Apply the engine's rail type curve speed advantage, if it slowed by curves */
		const RailTypeInfo *rti = GetRailTypeInfo(rt);
		max_speed += (max_speed / 2) * rti->curve_speed;

		if (v->tcache.cached_tflags & TCF_TILT) {
			/* Apply max_speed bonus of 20% for a tilting train */
			max_speed += max_speed / 5;
		}

		lookahead->AddCurveSpeedLimit(max_speed, 4, z);
	}
}

static int LookaheadTileHeightForChunnel(int length, int offset)
{
	if (offset == 0) return 0;
	if (offset < 3) return -1 * (int)TILE_HEIGHT;
	if (offset < length - 3) return -2 * (int)TILE_HEIGHT;
	if (offset < length) return -1 * (int)TILE_HEIGHT;
	return 0;
}

static uint16_t ApplyTunnelBridgeLookaheadSignalSpeedRestriction(TileIndex tile, Trackdir trackdir, const Train *consist,
		uint16_t initial_speed_restriction, TrainReservationLookAhead *lookahead, int offset, int16_t z)
{
	uint16_t speed_restriction = initial_speed_restriction;

	if (consist != nullptr && IsTunnelBridgeRestrictedSignal(tile)) {
		if (trackdir == INVALID_TRACKDIR) {
			trackdir = GetTunnelBridgeExitTrackdir(tile);
		}
		const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(tile, TrackdirToTrack(trackdir));
		if (prog != nullptr && prog->actions_used_flags & TRPAUF_SPEED_RESTRICTION) {
			TraceRestrictProgramResult out;
			TraceRestrictProgramInput input(tile, trackdir, nullptr, nullptr);
			prog->Execute(consist, input, out);
			if (out.flags & TRPRF_SPEED_RESTRICTION_SET) {
				int duration;
				if (TrackdirEntersTunnelBridge(tile, trackdir)) {
					duration = 4 + (IsDiagonalTrackdir(trackdir) ? 16 : 8);
				} else {
					duration = 4;
				}
				lookahead->AddSpeedRestriction(out.speed_restriction, offset, duration, z);
				if (out.speed_restriction != 0 && (speed_restriction == 0 || out.speed_restriction < speed_restriction)) {
					/* lower of the speed restrictions before or after the signal */
					speed_restriction = out.speed_restriction;
				}
			}
		}
	}

	return speed_restriction;
}

static uint16_t GetTrainSpeedLimitForRailtype(const Train *consist, RailType rt, TileIndex tile, Track track)
{
	uint16_t speed = GetRailTypeInfo(rt)->max_speed;
	if (consist->tcache.cached_tflags & TCF_SPD_RAILTYPE) {
		for (const Train *u = consist; u != nullptr; u = u->Next()) {
			if (u->GetEngine()->callbacks_used & SGCU_CB36_SPEED_RAILTYPE) {
				const TileIndex prev_tile = u->tile;
				const TrackBits prev_track = u->track;
				const_cast<Train *>(u)->tile = tile;
				const_cast<Train *>(u)->track = TrackToTrackBits(track);
				uint16_t cb_speed = GetVehicleProperty(u, PROP_TRAIN_SPEED, speed);
				if (cb_speed != 0 && (cb_speed < speed || speed == 0)) speed = cb_speed;
				const_cast<Train *>(u)->tile = prev_tile;
				const_cast<Train *>(u)->track = prev_track;
			}
		}
	}
	return speed;
}

uint16_t GetSignalLookAheadFlags(uint8_t style)
{
	uint16_t flags = uint16_t(style) << 8;
	AssignBit(flags, TRSLAI_NO_ASPECT_INC, HasBit(_signal_style_masks.non_aspect_inc, style));
	AssignBit(flags, TRSLAI_NEXT_ONLY, HasBit(_signal_style_masks.next_only, style));
	AssignBit(flags, TRSLAI_COMBINED, HasBit(_signal_style_masks.combined_normal_shunt, style));
	return flags;
}

static void AddSignalToLookAhead(TrainReservationLookAhead *lookahead, uint16_t signal_speed, uint16_t signal_flags, TileIndex signal_tile, uint16_t signal_track, int offset, int16_t z_pos)
{
	lookahead->AddSignal(signal_speed, offset, z_pos, signal_flags);
	if (_settings_game.vehicle.train_speed_adaptation) {
		lookahead->AddSpeedAdaptation(signal_tile, signal_track, offset, z_pos);
	}
}

/** Add platform intervals in deck order among the simulated signals. */
class BridgePlatformLookAhead {
	TileIndex start_tile;
	TileIndex ramp;
	TileIndexDiff step;
	int first_offset;
	int length;
	int next = 0;

public:
	BridgePlatformLookAhead(TileIndex start_tile, DiagDirection dir, int first_offset, int length) :
			start_tile(start_tile),
			ramp(IsBridgeTile(start_tile) ? start_tile : (IsBridgeAbove(start_tile) ? GetNorthernBridgeEnd(start_tile) : INVALID_TILE)),
			step(this->ramp != INVALID_TILE ? TileOffsByDiagDir(dir) : 0),
			first_offset(first_offset),
			length(step != 0 && (GetBridgePlatformByRamp(this->ramp) != nullptr || GetBridgeWaypointByRamp(this->ramp) != nullptr) ? length : 0)
	{
	}

	BridgePlatformLookAhead(TileIndex ramp, int first_offset, int length) :
			BridgePlatformLookAhead(ramp, IsBridgeTile(ramp) ? GetTunnelBridgeDirection(ramp) : DiagDirection::Begin, first_offset, length)
	{
	}

	void AddBefore(TrainReservationLookAhead &ahead, int offset)
	{
		while (this->next < this->length && this->first_offset + this->next * int(TILE_SIZE) <= offset) {
			const TileIndex tile = this->start_tile + (this->next + 1) * this->step;
			const auto *station = GetBridgePlatform(tile);
			const auto *waypoint = GetBridgeWaypoint(tile);
			if (station == nullptr && waypoint == nullptr) {
				++this->next;
				continue;
			}
			const auto area = waypoint != nullptr ? GetBridgeWaypointArea(tile, waypoint) : GetBridgePlatformArea(tile, station);
			if (area.IsEmpty()) {
				++this->next;
				continue;
			}
			const int tiles = area.w + area.h - 1;
			const int start = ahead.RealEndPosition() + this->first_offset + this->next * int(TILE_SIZE);
			ahead.items.push_back({start, start + tiles * int(TILE_SIZE), static_cast<int16_t>(GetBridgePixelHeight(this->ramp)),
					(waypoint != nullptr ? waypoint->index : station->index).base(), LOOKAHEAD_BRIDGE_PLATFORM, TRLIT_STATION});
			this->next += tiles;
		}
	}
};

/** A signed underground passage cannot confer ownership of an opposing surface approach. */
static bool IsForeignReservedPortalApproach(const Train *train, const CFollowTrackRail &ft)
{
	if (train == nullptr) return false;
	const auto reserved = ft.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(ft.new_tile));
	if (!HasExactlyOneBit(reserved)) return false;
	const Train *holder = GetTrainForReservation(ft.new_tile, TrackdirToTrack(FindFirstTrackdir(reserved)));
	return holder != nullptr && holder->Primary() != train->Primary();
}

/** Record the physical platform once, even if the reservation reaches it in several straight runs. */
static void AddPlatformToLookAhead(TrainReservationLookAhead &lookahead, RailPlatformPosition piece, int entry, int16_t z)
{
	const StationID station = GetStationIndex(piece.tile);
	/* The last station item may precede curve and speed limit items within this platform. */
	for (auto it = lookahead.items.rbegin(); it != lookahead.items.rend(); ++it) {
		if (it->type != TRLIT_STATION) continue;
		if (it->data_id == station.base() && it->start <= entry && entry < it->end) return;
		break;
	}
	const int start = entry - (GetRailPlatformLengthAhead(piece.Reverse()) - piece.PieceLength());
	const int end = entry + GetRailPlatformLengthAhead(piece);
	lookahead.items.push_back({start, end, z, station.base(), 0, TRLIT_STATION});
}

enum class BridgeDeckAnchor : uint8_t {
	None,           ///< No rewrite needed.
	DeckNode,       ///< Anchored at a floating bridge deck node (signal or junction).
	BridgeRamp,     ///< Anchored at the far bridge ramp (ordinary surface follower).
	UnanchoredDeck, ///< Moving front is mid-bridge with no reserved deck anchor.
};

/**
 * On a rail bridge split by mid-bridge junctions or physical signals, the
 * moving front's tile is the bridge ramp whose reservation may already have
 * been released behind the train. Find the actual deck position or next
 * logical segment end to start following the owned reservation from.
 */
static BridgeDeckAnchor AnchorFollowOnBridgeDeck(const Train *v, TileIndex &tile, Trackdir &trackdir)
{
	if (v == nullptr) return BridgeDeckAnchor::None;
	const Train *moving_front = v->GetMovingFront();
	if (moving_front == nullptr || moving_front->tile != tile || moving_front->track != TRACK_BIT_WORMHOLE ||
			!IsRailBridgeHeadTile(tile)) return BridgeDeckAnchor::None;

	const TileIndex other_end = GetOtherBridgeEnd(tile);
	const TileIndex north = std::min(tile, other_end);
	const TileIndex south = std::max(tile, other_end);
	if (!BridgeHasJunctions(north, south) && !BridgeHasSignals(north, south)) return BridgeDeckAnchor::None;

	const TileIndex cur_tile = TileVirtXY(moving_front->x_pos, moving_front->y_pos);
	const Axis axis = DiagDirToAxis(GetTunnelBridgeDirection(tile));
	const DiagDirection axial_dir = DirToDiagDirAlongAxis(moving_front->GetMovingDirection(), axis);
	if (HasBridgeSignal(cur_tile) && IsValidDiagDirection(axial_dir)) {
		tile = cur_tile;
		trackdir = DiagDirToDiagTrackdir(axial_dir);
		return BridgeDeckAnchor::DeckNode;
	}
	if (const auto *j = GetBridgeJunctionConst(cur_tile); j != nullptr) {
		const TrackBits res = j->reserved;
		if (res != TRACK_BIT_NONE && HasExactlyOneBit(res)) {
			const Track tr = FindFirstTrack(res);
			const Trackdir cand_td = TrackDirectionToTrackdir(tr, moving_front->GetMovingDirection());
			if (IsValidTrackdir(cand_td)) {
				tile = cur_tile;
				trackdir = cand_td;
				return BridgeDeckAnchor::DeckNode;
			}
		}
	}
	if (IsValidDiagDirection(axial_dir)) {
		const TileIndex ahead = GetBridgeRailSegmentEnd(cur_tile, axial_dir);
		if (HasBridgeSignal(ahead)) {
			if (IsBridgeSignalSegmentReserved(ahead, ReverseDiagDir(axial_dir))) {
				tile = ahead;
				trackdir = DiagDirToDiagTrackdir(axial_dir);
				return BridgeDeckAnchor::DeckNode;
			}
		} else if (HasBridgeJunction(ahead)) {
			const TrackBits r = GetBridgeJunctionReservedTrackBits(ahead) & DiagdirReachesTracks(axial_dir);
			if (r != TRACK_BIT_NONE && HasExactlyOneBit(r)) {
				tile = ahead;
				trackdir = TrackEnterdirToTrackdir(FindFirstTrack(r), axial_dir);
				return BridgeDeckAnchor::DeckNode;
			}
		} else if (IsRailBridgeHeadTile(ahead) && HasAcrossBridgeReservation(ahead)) {
			tile = ahead;
			trackdir = GetTunnelBridgeExitTrackdir(ahead);
			return BridgeDeckAnchor::BridgeRamp;
		}
	}
	/* No reserved deck anchor exists: report the actual deck position so
	 * callers never mistake the northern bridge ramp for the reservation end. */
	tile = cur_tile;
	trackdir = IsValidDiagDirection(axial_dir) ? DiagDirToDiagTrackdir(axial_dir) : INVALID_TRACKDIR;
	return BridgeDeckAnchor::UnanchoredDeck;
}

/** True when a floating bridge deck node holds the directed reservation needed to start a walk there. */
static bool IsBridgeDeckNodeReserved(TileIndex tile, Trackdir trackdir, FollowReservationFlags flags)
{
	if (const auto *s = GetBridgeSignalConst(tile); s != nullptr) {
		if (TrackdirToTrack(trackdir) != AxisToTrack(s->axis)) return false;
		if (!(flags & FRF_IGNORE_ONEWAY) && HasBridgeOnewaySignalBlockingTrackdir(tile, trackdir)) return false;
		/* Arriving at the signal means its approach sub-segment is reserved;
		 * once past it, the exit sub-segment carries the reservation onwards. */
		return IsBridgeSignalSegmentReserved(tile, ReverseDiagDir(TrackdirToExitdir(trackdir))) ||
				IsBridgeSignalSegmentReserved(tile, TrackdirToExitdir(trackdir));
	}
	if (const auto *j = GetBridgeJunctionConst(tile); j != nullptr) {
		return (j->reserved & TrackToTrackBits(TrackdirToTrack(trackdir))) != TRACK_BIT_NONE;
	}
	return true;
}

/**
 * Follow a reservation starting from a specific tile to the end.
 * @param o The owner of the track to follow; tracks of other owners are excluded.
 * @param rts The rail types to follow the reservation for; rail types not in the mask are excluded.
 * @param tile The start tile.
 * @param trackdir The start trackdir on the tile.
 * @param ignore_oneway Whether one way signals are to be ignored.
 * @return The end of the path.
 */
static PBSTileInfo FollowReservation(Owner o, RailTypes rts, TileIndex tile, Trackdir trackdir, FollowReservationFlags flags, const Train *v, TrainReservationLookAhead *lookahead, bool *stopped_at_portal = nullptr, bool start_on_bridge_deck = false)
{
	TileIndex start_tile = tile;
	Trackdir  start_trackdir = trackdir;
	bool      first_loop = true;

	/* Start track not reserved? This can happen if two trains
	 * are on the same tile. The reservation on the next tile
	 * is not ours in this case, so exit. */
	const bool buried_origin = v != nullptr && v->lookahead && v->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach) &&
			_unfinished_portals.contains(tile) && v->lookahead->reservation_end_tile == tile && v->lookahead->reservation_end_trackdir == trackdir;
	if (!start_on_bridge_deck && !buried_origin && !(flags & FRF_TB_EXIT_FREE) && !HasReservedTracks(tile, TrackToTrackBits(TrackdirToTrack(trackdir)))) return PBSTileInfo(tile, trackdir, false);

	RailType rt = INVALID_RAILTYPE;
	Direction dir = Direction::Invalid;
	int z = 0;
	auto update_z = [&](TileIndex t, Trackdir td, bool force) {
		if (force || TrackdirToTrack(td) == TRACK_X || TrackdirToTrack(td) == TRACK_Y) {
			if (IsBridgeTile(t) && TrackdirToExitdir(td) == GetTunnelBridgeDirection(t)) {
				z = GetBridgePixelHeight(t);
			} else {
				int x = (TileX(t) * TILE_SIZE) + 8;
				int y = (TileY(t) * TILE_SIZE) + 8;
				if (!IsTunnelTile(tile)) {
					switch (TrackdirToExitdir(td)) {
						case DiagDirection::NE: x -= 8; break;
						case DiagDirection::SE: y += 7; break;
						case DiagDirection::SW: x += 7; break;
						case DiagDirection::NW: y -= 8; break;
						default: NOT_REACHED();
					}
				}
				z = GetSlopePixelZ(x, y, true);
			}
		}
	};

	if (lookahead != nullptr) {
		rt = start_on_bridge_deck ? GetRailType(GetNorthernBridgeEnd(tile)) : (buried_origin ? v->GetMovingFront()->GetUndergroundRunningRailType() : GetRailTypeByTrack(tile, TrackdirToTrack(trackdir)));
		dir = TrackdirToDirection(trackdir);
		if (start_on_bridge_deck) {
			/* A floating deck node sits over arbitrary ground; use the deck height
			 * while keeping the rail type inherited from the bridge ramp. */
			z = GetBridgePixelHeight(GetNorthernBridgeEnd(tile));
		} else {
			update_z(tile, trackdir, true);
		}
	}

	auto check_rail_type = [&](TileIndex t, Trackdir td, int offset) {
		RailType new_rt = GetRailTypeByTrack(t, TrackdirToTrack(td));
		if (new_rt != rt) {
			uint16_t rail_speed = GetTrainSpeedLimitForRailtype(v, new_rt, t, TrackdirToTrack(td));
			if (rail_speed > 0) lookahead->AddTrackSpeedLimit(rail_speed, offset, 4, z);
			if (GetRailTypeInfo(rt)->curve_speed != GetRailTypeInfo(new_rt)->curve_speed) {
				CheckCurveLookAhead(v, lookahead, lookahead->RealEndPosition() + 4 + offset, z, new_rt);
			}
			rt = new_rt;
		}
	};

	auto check_direction = [&](Direction new_dir, int offset, TileIndex tile) {
		if (dir == new_dir) return;
		DirDiff dirdiff = DirDifference(dir, new_dir);
		int32_t end = lookahead->RealEndPosition() + 4;
		lookahead->curves.push_back({ end + offset, dirdiff });
		dir = new_dir;
		CheckCurveLookAhead(v, lookahead, end + offset, z, rt);
	};

	/* Do not disallow 90 deg turns as the setting might have changed between reserving and now. */
	CFollowTrackRail ft(o, rts);
	auto check_tunnel_bridge = [&]() -> bool {
		if (IsTunnelBridgeWithSignalSimulation(tile) && TrackdirEntersTunnelBridge(tile, trackdir)) {
			if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && IsTunnelBridgeSignalSimulationEntrance(tile)) {
				TileIndex end = GetOtherTunnelBridgeEnd(tile);
				if (HasAcrossTunnelBridgeReservation(end) && GetTunnelBridgeExitSignalState(end) == SignalState::Green &&
						((flags & FRF_TB_EXIT_FREE) || TunnelBridgeIsFree(tile, end, nullptr, TBIFM_ACROSS_ONLY).Succeeded())) {
					/* skip far end */
					if (lookahead != nullptr) {
						lookahead->reservation_end_position += (DistanceManhattan(tile, end) - 1) * TILE_SIZE;
					}
					Trackdir end_trackdir = GetTunnelBridgeExitTrackdir(end);
					if (lookahead != nullptr) {
						if ((flags & FRF_TB_EXIT_FREE) && GetTunnelBridgeLength(tile, end) > 1) {
							/* middle part of bridge is in wormhole direction */
							dir = DiagDirToDir(GetTunnelBridgeDirection(tile));
						}
						check_direction(TrackdirToDirection(end_trackdir), 0, end);
						lookahead->reservation_end_position += (IsDiagonalTrackdir(end_trackdir) ? 16 : 8);
						update_z(end, end_trackdir, false);
					}
					tile = end;
					trackdir = end_trackdir;
					return true;
				}
			}
			if ((flags & FRF_IGNORE_ONEWAY) && _settings_game.vehicle.train_braking_model == TBM_REALISTIC && IsTunnelBridgeSignalSimulationExit(tile) &&
					GetTunnelBridgeExitSignalState(tile) == SignalState::Green) {
				TileIndex end = GetOtherTunnelBridgeEnd(tile);
				if (HasAcrossTunnelBridgeReservation(end) && TunnelBridgeIsFree(tile, end, nullptr, TBIFM_ACROSS_ONLY).Succeeded()) {
					/* skip far end */
					tile = end;
					trackdir = GetTunnelBridgeExitTrackdir(tile);
					return true;
				}
			}
			return false;
		}
		return true;
	};
	uint buried_length = 0;
	bool on_bridge_junction = start_on_bridge_deck;
	while ((on_bridge_junction || check_tunnel_bridge()) && ((first_loop && buried_origin) ? ft.FollowFromUndergroundExit(tile, TrackdirToExitdir(trackdir)) : ft.FollowReservationStep(tile, trackdir, v, &buried_length, on_bridge_junction))) {
		if (buried_length != 0 && stopped_at_portal != nullptr) {
			*stopped_at_portal = true;
			break;
		}
		if (buried_length != 0 && IsForeignReservedPortalApproach(v, ft)) break;
		if (lookahead != nullptr && buried_length != 0) {
			lookahead->reservation_end_position += AddBookedUndergroundLookAhead(*lookahead, v, tile, trackdir, buried_length);
		}
		buried_length = 0;
		flags &= ~FRF_TB_EXIT_FREE;
		TrackdirBits reserved = TRACKDIR_BIT_NONE;
		if (ft.is_bridge_junction) {
			if (HasBridgeSignal(ft.new_tile)) {
				if (IsBridgeSignalSegmentReserved(ft.new_tile, ReverseDiagDir(ft.exitdir))) {
					reserved = ft.new_td_bits;
				}
			} else {
				reserved = ft.new_td_bits & TrackBitsToTrackdirBits(GetBridgeJunctionReservedTrackBits(ft.new_tile));
			}
		} else {
			reserved = ft.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(ft.new_tile));
		}

		/* No reservation --> path end found */
		if (reserved == TRACKDIR_BIT_NONE) {
			if (ft.is_station) {
				/* Check skipped station tiles as well, maybe our reservation ends inside the station. */
				auto p = RailPlatformPosition{ft.new_tile, FindFirstTrackdir(ft.new_td_bits)}.Reverse();
				for (int remaining = ft.tiles_skipped; remaining > 0; --remaining) {
					p = p.Next();
					if (!HasReservedTracks(p.tile, TrackToTrackBits(p.GetTrack()))) continue;
					if (lookahead != nullptr) {
						const int length = remaining * p.PieceLength();
						AddPlatformToLookAhead(*lookahead, p.Reverse(), lookahead->RealEndPosition() + length - p.PieceLength(), z);
						lookahead->reservation_end_position += length;
					}
					tile = p.tile;
					trackdir = p.Reverse().td;
					break;
				}
			}
			break;
		}

		/* Can't have more than one reserved trackdir */
		Trackdir new_trackdir = FindFirstTrackdir(reserved);

		/* One-way signal against us. The reservation can't be ours as it is not
		 * a safe position from our direction and we can never pass the signal. */
		if (!ft.is_bridge_junction && !(flags & FRF_IGNORE_ONEWAY) && HasOnewaySignalBlockingTrackdir(ft.new_tile, new_trackdir)) break;

		tile = ft.new_tile;
		trackdir = new_trackdir;
		on_bridge_junction = ft.is_bridge_junction;
		if (on_bridge_junction) {
			if (const auto *s = GetBridgeSignalConst(tile); s != nullptr) {
				if (!(flags & FRF_IGNORE_ONEWAY) && HasBridgeOnewaySignalBlockingTrackdir(tile, trackdir)) break;
				if (lookahead != nullptr) {
					lookahead->reservation_end_position += ft.tiles_skipped * TILE_SIZE;
					if (HasBridgeSignalOnTrackdir(tile, trackdir)) {
						const TileIndex rn = GetNorthernBridgeEnd(tile);
						uint16_t bridge_speed = GetBridgeSpec(GetBridgeType(rn))->speed;
						uint16_t signal_speed = GetRailTypeInfo(GetRailType(rn))->max_speed;
						if (signal_speed == 0 || (bridge_speed != 0 && bridge_speed < signal_speed)) signal_speed = bridge_speed;
						AddSignalToLookAhead(lookahead, signal_speed, GetSignalLookAheadFlags(s->style), tile, TrackdirToTrack(trackdir), 0, s->height * static_cast<int>(TILE_HEIGHT));
					}
					lookahead->reservation_end_position += TILE_SIZE;
				}
				/* Stop here if reservation ends at this bridge deck signal (exit sub-segment not reserved). */
				if (!IsBridgeSignalSegmentReserved(tile, TrackdirToExitdir(trackdir))) {
					break;
				}
				if (lookahead != nullptr) {
					const DiagDirection exit_dir = TrackdirToExitdir(trackdir);
					const TileIndex seg_end = GetBridgeRailSegmentEnd(tile, exit_dir);
					if (IsValidTile(seg_end)) {
						const int length = GetTunnelBridgeLength(tile, seg_end);
						BridgePlatformLookAhead platforms(tile, exit_dir, 0, length);
						platforms.AddBefore(*lookahead, TILE_SIZE * length);
					}
				}
				first_loop = false;
				continue;
			}
			if (lookahead != nullptr) {
				lookahead->reservation_end_position += ft.tiles_skipped * TILE_SIZE + (IsDiagonalTrackdir(trackdir) ? 16 : 8);
				check_direction(TrackdirToDirection(trackdir), 0, tile);
			}
			first_loop = false;
			continue;
		}

		if (lookahead != nullptr) {
			const RailPlatformPosition end{tile, trackdir};
			const int skipped_distance = ft.tiles_skipped * (ft.is_station ? end.PieceLength() : TILE_SIZE);
			if (ft.is_station) {
				auto start = end.Reverse();
				for (int i = 0; i < ft.tiles_skipped; ++i) start = start.Next();
				start = start.Reverse();
				check_direction(TrackdirToDirection(start.td), 0, start.tile);
				for (int i = 0; i <= ft.tiles_skipped; ++i, start = start.Next()) {
					check_rail_type(start.tile, start.td, i * end.PieceLength());
				}
				AddPlatformToLookAhead(*lookahead, end, lookahead->RealEndPosition() + skipped_distance, z);
			} else {
				if (ft.tiles_skipped > 0) check_direction(DiagDirToDir(TrackdirToExitdir(trackdir)), 0, tile);
				check_rail_type(tile, trackdir, 0);
			}
			check_direction(TrackdirToDirection(trackdir), skipped_distance, tile);
			if (IsTileType(tile, TileType::TunnelBridge) && TrackdirEntersTunnelBridge(tile, trackdir)) {
				uint16_t bridge_speed = 0;
				if (IsBridge(tile)) {
					bridge_speed = GetBridgeSpec(GetBridgeType(tile))->speed;
					lookahead->AddTrackSpeedLimit(bridge_speed, 0, 8, z);
				}
				const int start_offset = (IsDiagonalTrackdir(trackdir) ? 16 : 8);
				const Tunnel *tunnel = IsTunnel(tile) ? Tunnel::GetByTile(tile) : nullptr;
				const TileIndex other_end = IsTunnel(tile) ? tunnel->GetOtherEnd(tile) : GetOtherBridgeEnd(tile);
				const TileIndex end = (IsBridge(tile) && (BridgeHasJunctions(std::min(tile, other_end), std::max(tile, other_end)) || BridgeHasSignals(std::min(tile, other_end), std::max(tile, other_end))))
						? GetBridgeRailSegmentEnd(tile, GetTunnelBridgeDirection(tile))
						: other_end;
				const int length = GetTunnelBridgeLength(tile, end);
				BridgePlatformLookAhead platforms(tile, start_offset, length);
				if (IsTunnelBridgeSignalSimulationEntrance(tile)) {
					const int spacing = GetTunnelBridgeSignalSimulationSpacing(tile);
					const int signals = length / spacing;

					uint16_t speed_restriction = ApplyTunnelBridgeLookaheadSignalSpeedRestriction(tile, trackdir, v, lookahead->speed_restriction, lookahead, 0, z);

					uint16_t signal_speed = GetRailTypeInfo(rt)->max_speed;
					if (signal_speed == 0 || (speed_restriction != 0 && speed_restriction < signal_speed)) signal_speed = speed_restriction;
					if (signal_speed == 0 || (bridge_speed != 0 && bridge_speed < signal_speed)) signal_speed = bridge_speed;

					const uint16_t entrance_signal_flags = ((tunnel != nullptr) ? tunnel->GetSignalStyle(tile) : GetBridgeSignalStyle(tile)) << 8;

					/* Entrance signal */
					AddSignalToLookAhead(lookahead, signal_speed, entrance_signal_flags, tile, TrackdirToTrack(trackdir), 0, z);

					update_z(tile, trackdir, false);

					if (length > 1) {
						check_direction(DiagDirToDir(GetTunnelBridgeDirection(tile)), start_offset, tile);
					}

					bool chunnel = (tunnel != nullptr) && tunnel->is_chunnel;

					/* Middle signals */
					int offset = start_offset - TILE_SIZE;
					for (int i = 0; i < signals; i++) {
						offset += TILE_SIZE * spacing;
						platforms.AddBefore(*lookahead, offset);
						const int signal_z = chunnel ? LookaheadTileHeightForChunnel(length, i * spacing) : z;
						AddSignalToLookAhead(lookahead, signal_speed, entrance_signal_flags, tile, 0x100 + i, offset, signal_z);
					}

					/* Exit signal */
					const int end_offset = start_offset + (TILE_SIZE * length);
					platforms.AddBefore(*lookahead, end_offset);
					const uint8_t exit_signal_style = ((tunnel != nullptr) ? tunnel->GetSignalStyle(end) : GetBridgeSignalStyle(end));
					uint16_t exit_signal_flags = exit_signal_style << 8;

					uint16_t exit_speed_restriction = ApplyTunnelBridgeLookaheadSignalSpeedRestriction(end, INVALID_TRACKDIR, v, lookahead->speed_restriction, lookahead, end_offset, z);
					if (exit_speed_restriction != speed_restriction) {
						speed_restriction = exit_speed_restriction;
						signal_speed = GetRailTypeInfo(rt)->max_speed;
						if (signal_speed == 0 || (speed_restriction != 0 && speed_restriction < signal_speed)) signal_speed = speed_restriction;
						if (signal_speed == 0 || (bridge_speed != 0 && bridge_speed < signal_speed)) signal_speed = bridge_speed;
					}

					if (HasBit(_signal_style_masks.combined_normal_shunt, exit_signal_style)) {
						SetBit(exit_signal_flags, TRSLAI_COMBINED);
						lookahead->flags.Set(TrainReservationLookAheadFlag::TunnelBridgeCombinedDefer);
					}
					AddSignalToLookAhead(lookahead, signal_speed, exit_signal_flags, end, FindFirstTrack(GetAcrossTunnelBridgeTrackBits(end)), end_offset, z);

					lookahead->SetNextExtendPositionIfUnset();
				} else {
					platforms.AddBefore(*lookahead, start_offset + TILE_SIZE * length);
					update_z(tile, trackdir, false);
					if (length > 1) {
						check_direction(DiagDirToDir(GetTunnelBridgeDirection(tile)), start_offset, tile);
					}
				}
			} else if (on_bridge_junction) {
				if (const auto *j = GetBridgeJunctionConst(tile); j != nullptr) {
					const DiagDirection exit_dir = TrackdirToExitdir(trackdir);
					if (DiagDirToAxis(exit_dir) == j->axis) {
						const TileIndex seg_end = GetBridgeRailSegmentEnd(tile, exit_dir);
						if (IsValidTile(seg_end)) {
							const int start_offset = (IsDiagonalTrackdir(trackdir) ? 16 : 8);
							const int length = GetTunnelBridgeLength(tile, seg_end);
							BridgePlatformLookAhead platforms(tile, exit_dir, start_offset, length);
							platforms.AddBefore(*lookahead, start_offset + TILE_SIZE * length);
						}
					}
				}
			}

			if (HasSignalOnTrack(tile, TrackdirToTrack(trackdir))) {
				TraceRestrictProgramActionsUsedFlags au_flags;
				if (HasSignalOnTrackdir(tile, trackdir)) {
					/* Passing through a signal from the front side */
					au_flags = TRPAUF_SPEED_RESTRICTION;
				} else {
					/* Passing through a signal from the rear side */
					au_flags = TRPAUF_SPEED_RESTRICTION | TRPAUF_REVERSE_BEHIND;
				}
				uint16_t speed_restriction = lookahead->speed_restriction;
				if (v != nullptr) {
					const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(tile, TrackdirToTrack(trackdir));
					if (prog != nullptr && prog->actions_used_flags & au_flags) {
						TraceRestrictProgramResult out;
						TraceRestrictProgramInput input(tile, trackdir, nullptr, nullptr);
						prog->Execute(v, input, out);
						if (out.flags & TRPRF_REVERSE_BEHIND && au_flags & TRPAUF_REVERSE_BEHIND) {
							lookahead->AddReverse(z);
						}
						if (out.flags & TRPRF_SPEED_RESTRICTION_SET) {
							lookahead->AddSpeedRestriction(out.speed_restriction, 0, 0, z);
							if (out.speed_restriction != 0 && (speed_restriction == 0 || out.speed_restriction < speed_restriction)) {
								/* lower of the speed restrictions before or after the signal */
								speed_restriction = out.speed_restriction;
							}
						}
					}
				}
				if (!(au_flags & TRPAUF_REVERSE_BEHIND)) {
					/* Passing through a signal from the front side */
					uint16_t signal_speed = GetRailTypeInfo(rt)->max_speed;
					if (signal_speed == 0 || (speed_restriction != 0 && speed_restriction < signal_speed)) signal_speed = speed_restriction;
					uint8_t signal_style = GetSignalStyle(tile, TrackdirToTrack(trackdir));
					uint16_t signal_flags = GetSignalLookAheadFlags(signal_style);
					if (HasBit(signal_flags, TRSLAI_COMBINED)) {
						UpdateLookaheadCombinedNormalShuntSignalDeferred(tile, trackdir, lookahead->RealEndPosition());
					}
					AddSignalToLookAhead(lookahead, signal_speed, signal_flags, tile, TrackdirToTrack(trackdir), 0, z);
					lookahead->SetNextExtendPositionIfUnset();
				}
			}

			lookahead->reservation_end_position += end.PieceLength() + skipped_distance;
			update_z(tile, trackdir, false);
		}

		if (first_loop) {
			/* Update the start tile after we followed the track the first
			 * time. This is necessary because the track follower can skip
			 * tiles (in stations for example) which means that we might
			 * never visit our original starting tile again. */
			start_tile = tile;
			start_trackdir = trackdir;
			first_loop = false;
		} else {
			/* Loop encountered? */
			if (tile == start_tile && trackdir == start_trackdir) break;
		}
		/* Depot tile? Can't continue. */
		if (IsRailDepotTile(tile)) {
			if (lookahead != nullptr) lookahead->flags.Set(TrainReservationLookAheadFlag::DepotEnd);
			break;
		}
		/* Non-pbs signal? Reservation can't continue. */
		if (HasBlockSignalOnTrackdir(tile, trackdir)) break;
	}

	if (lookahead != nullptr) {
		lookahead->reservation_end_z = z;
		lookahead->flags.Set(TrainReservationLookAheadFlag::BridgeDeckEnd, on_bridge_junction);
	}

	return PBSTileInfo(tile, trackdir, false, on_bridge_junction);
}

/**
 * Follow a reservation starting from a specific tile to the end, invoking
 * \a handler for every tile and directed trackdir on the owned chain,
 * including floating bridge deck signals and junctions, before deciding
 * whether the chain continues past that tile.
 *
 * On a bridge deck signal, the approach sub-segment proves arrival at the
 * signal; continuation past it additionally requires one-way compatibility
 * and a reserved exit sub-segment. On a bridge deck junction, the reserved
 * junction track carries the chosen route.
 *
 * @return true if the handler asked to stop the enumeration early.
 */
template <typename T>
static void FollowReservationEnumerate(const Train *train, Owner o, RailTypes rts, TileIndex tile, Trackdir trackdir, FollowReservationFlags flags, T handler)
{
	/* Starting at a moving front on a split bridge ramp anchors at its actual
	 * deck node, matching FollowTrainReservation's surface chain. */
	const TileIndex orig_tile = tile;
	const Trackdir orig_trackdir = trackdir;
	const BridgeDeckAnchor anchor = AnchorFollowOnBridgeDeck(train, tile, trackdir);
	if (anchor == BridgeDeckAnchor::UnanchoredDeck) {
		tile = orig_tile;
		trackdir = orig_trackdir;
	}
	const bool anchored_on_deck = anchor == BridgeDeckAnchor::DeckNode;
	TileIndex start_tile = tile;
	Trackdir  start_trackdir = trackdir;
	bool      first_loop = true;
	bool      on_bridge_junction = anchored_on_deck;

	/* Start track not reserved? This can happen if two trains
	 * are on the same tile. The reservation on the next tile
	 * is not ours in this case, so exit. */
	if (on_bridge_junction) {
		if (!IsBridgeDeckNodeReserved(tile, trackdir, flags)) return;
	} else if (!(flags & FRF_TB_EXIT_FREE) && !HasReservedTracks(tile, TrackToTrackBits(TrackdirToTrack(trackdir)))) {
		return;
	}

	if (handler(start_tile, start_trackdir)) return;

	if (on_bridge_junction && HasBridgeSignal(tile) &&
			!(flags & FRF_IGNORE_ONEWAY) && !IsBridgeSignalSegmentReserved(tile, TrackdirToExitdir(trackdir))) return;

	/* Do not disallow 90 deg turns as the setting might have changed between reserving and now. */
	CFollowTrackRail ft(o, rts);
	auto check_tunnel_bridge = [&]() -> bool {
		if (IsTunnelBridgeWithSignalSimulation(tile) && TrackdirEntersTunnelBridge(tile, trackdir)) {
			if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && IsTunnelBridgeSignalSimulationEntrance(tile)) {
				TileIndex end = GetOtherTunnelBridgeEnd(tile);
				if (HasAcrossTunnelBridgeReservation(end) && GetTunnelBridgeExitSignalState(end) == SignalState::Green &&
						((flags & FRF_TB_EXIT_FREE) || TunnelBridgeIsFree(tile, end, nullptr, TBIFM_ACROSS_ONLY).Succeeded())) {
					/* skip far end */
					Trackdir end_trackdir = GetTunnelBridgeExitTrackdir(end);
					tile = end;
					trackdir = end_trackdir;
					if (handler(tile, trackdir)) return false;
					return true;
				}
			}
			if ((flags & FRF_IGNORE_ONEWAY) && _settings_game.vehicle.train_braking_model == TBM_REALISTIC && IsTunnelBridgeSignalSimulationExit(tile) &&
					GetTunnelBridgeExitSignalState(tile) == SignalState::Green) {
				TileIndex end = GetOtherTunnelBridgeEnd(tile);
				if (HasAcrossTunnelBridgeReservation(end) && TunnelBridgeIsFree(tile, end, nullptr, TBIFM_ACROSS_ONLY).Succeeded()) {
					/* skip far end */
					tile = end;
					trackdir = GetTunnelBridgeExitTrackdir(tile);
					if (handler(tile, trackdir)) return false;
					return true;
				}
			}
			return false;
		}
		return true;
	};
	uint buried_length = 0;
	while ((on_bridge_junction || check_tunnel_bridge()) && ft.FollowReservationStep(tile, trackdir, train, &buried_length, on_bridge_junction)) {
		if (buried_length != 0 && IsForeignReservedPortalApproach(train, ft)) break;
		buried_length = 0;
		flags &= ~FRF_TB_EXIT_FREE;
		TrackdirBits reserved = TRACKDIR_BIT_NONE;
		if (ft.is_bridge_junction) {
			if (HasBridgeSignal(ft.new_tile)) {
				if (IsBridgeSignalSegmentReserved(ft.new_tile, ReverseDiagDir(ft.exitdir))) {
					reserved = ft.new_td_bits;
				}
			} else {
				reserved = ft.new_td_bits & TrackBitsToTrackdirBits(GetBridgeJunctionReservedTrackBits(ft.new_tile));
			}
		} else {
			reserved = ft.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(ft.new_tile));
		}

		if (ft.is_station) {
			/* Check skipped station tiles as well, maybe our reservation ends inside the station. */
			auto p = RailPlatformPosition{ft.new_tile, FindFirstTrackdir(ft.new_td_bits)}.Reverse();
			for (int i = 0; i < ft.tiles_skipped; ++i) p = p.Next();
			p = p.Reverse();
			for (int i = 0; i < ft.tiles_skipped; ++i, p = p.Next()) {
				if (!HasReservedTracks(p.tile, TrackToTrackBits(p.GetTrack()))) break;
				if (handler(p.tile, p.td)) return;
			}
		}

		/* No reservation --> path end found */
		if (reserved == TRACKDIR_BIT_NONE || ((flags & FRF_PROVE_CONTIGUOUS) && !HasExactlyOneBit(reserved))) {
			break;
		}

		/* Can't have more than one reserved trackdir */
		Trackdir new_trackdir = FindFirstTrackdir(reserved);

		/* One-way signal against us. The reservation can't be ours as it is not
		 * a safe position from our direction and we can never pass the signal. */
		if (!ft.is_bridge_junction && !(flags & FRF_IGNORE_ONEWAY) && HasOnewaySignalBlockingTrackdir(ft.new_tile, new_trackdir)) break;
		if (ft.is_bridge_junction && HasBridgeSignal(ft.new_tile) && !(flags & FRF_IGNORE_ONEWAY) &&
				HasBridgeOnewaySignalBlockingTrackdir(ft.new_tile, new_trackdir)) break;

		tile = ft.new_tile;
		trackdir = new_trackdir;
		on_bridge_junction = ft.is_bridge_junction;
		if (handler(tile, trackdir)) return;
		if (on_bridge_junction) {
			/* Deck signals and junctions are visible to the handler; a signal
			 * only passes the chain onwards when its exit sub-segment is reserved. */
			if (HasBridgeSignal(tile) && !(flags & FRF_IGNORE_ONEWAY) &&
					!IsBridgeSignalSegmentReserved(tile, TrackdirToExitdir(trackdir))) return;
			first_loop = false;
			continue;
		}

		if (first_loop) {
			/* Update the start tile after we followed the track the first
			 * time. This is necessary because the track follower can skip
			 * tiles (in stations for example) which means that we might
			 * never visit our original starting tile again. */
			start_tile = tile;
			start_trackdir = trackdir;
			first_loop = false;
		} else {
			/* Loop encountered? */
			if (tile == start_tile && trackdir == start_trackdir) break;
		}
		/* Depot tile? Can't continue. */
		if (IsRailDepotTile(tile)) {
			break;
		}
		/* Non-pbs signal? Reservation can't continue. */
		if (HasSignalOnTrackdir(tile, trackdir) && !IsPbsSignal(GetSignalType(tile, TrackdirToTrack(trackdir)))) break;
	}
}

/**
 * Helper struct for finding the best matching vehicle on a specific track.
 */
struct FindTrainOnTrackInfo {
	PBSTileInfo res; ///< Information about the track.
	Train *best;     ///< The currently "best" vehicle we have found.

	/** Init the best location to nullptr always! */
	FindTrainOnTrackInfo() : best(nullptr) {}
};

/**
 * Find the best matching vehicle on a tile.
 * @param[in,out] info State of the finding a vehicle on a reservation.
 * @param tile The tile to search for.
 * @param departing Train whose geometrically separated split partner can be ignored.
 */
static void CheckTrainsOnTrack(FindTrainOnTrackInfo &info, TileIndex tile, const Train *departing = nullptr, Track track = INVALID_TRACK)
{
	if (track == INVALID_TRACK) track = TrackdirToTrack(info.res.trackdir);
	for (Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (IsTrainInUndergroundLayer(t)) continue;
		if (t->vehstatus.Test(VehState::Crashed)) continue;
		if (departing != nullptr && IsDecoupledPartBehindDeparture(departing, t)) continue;

		if (t->track & TRACK_BIT_WORMHOLE) {
			/* Do not find trains inside bridges, when the search track is a bridge-bypassing custom bridge head track. */
			if (IsCustomBridgeHeadTile(info.res.tile) && !IsTrackAcrossTunnelBridge(info.res.tile, TrackdirToTrack(info.res.trackdir))) {
				continue;
			}

			/* Do not find trains inside signalled bridge/tunnels.
			 * Trains on the ramp/entrance itself are found though.
			 */
			if (IsTileType(info.res.tile, TileType::TunnelBridge) && IsTunnelBridgeWithSignalSimulation(info.res.tile) && info.res.tile != TileVirtXY(t->x_pos, t->y_pos)) {
				continue;
			}
		}
		if (t->track & TRACK_BIT_WORMHOLE || HasBit(t->track, track)) {
			t = t->Primary();

			/* ALWAYS return the lowest ID (anti-desync!) */
			if (info.best == nullptr || t->index < info.best->index) info.best = t;
		}
	}
}

void TrainReservationLookAhead::SetNextExtendPosition()
{
	int32_t threshold = this->current_position + 24;
	for (const TrainReservationLookAheadItem &item : this->items) {
		if (item.type == TRLIT_SIGNAL && item.start > threshold) {
			this->next_extend_position = item.start - 24;
			return;
		}
	}
	this->next_extend_position = this->current_position;
}

bool ValidateLookAhead(const Train *v)
{
	TileIndex tile = v->lookahead->reservation_end_tile;
	Trackdir trackdir = v->lookahead->reservation_end_trackdir;

	if (v->lookahead->flags.Test(TrainReservationLookAheadFlag::TunnelBridgeExitFree)) {
		if (!likely(IsRailTunnelBridgeTile(tile) && TrackdirEntersTunnelBridge(tile, trackdir))) {
			return false;
		}
	}
	if (v->lookahead->flags.Test(TrainReservationLookAheadFlag::DepotEnd) && !IsRailDepotTile(tile)) return false;

	/* Floating bridge deck nodes have no ground rail: validate against the deck
	 * signal's axis or the junction's laid tracks instead of ground trackdirs. */
	if (const auto *s = GetBridgeSignalConst(tile); s != nullptr) {
		return TrackdirToTrack(trackdir) == AxisToTrack(s->axis);
	}
	if (const auto *j = GetBridgeJunctionConst(tile); j != nullptr) {
		return (j->tracks & TrackToTrackBits(TrackdirToTrack(trackdir))) != TRACK_BIT_NONE;
	}

	TrackdirBits trackdirbits = GetTileTrackdirBits(tile, TransportType::Rail, 0);
	if (!HasTrackdir(trackdirbits, trackdir)) return false;

	return true;
}

/**
 * Follow a train reservation to the last tile.
 *
 * @param v the vehicle
 * @param train_on_res Is set to a train we might encounter
 * @returns The last tile of the reservation or the current train tile if no reservation present.
 */
PBSTileInfo FollowTrainReservation(const Train *v, Vehicle **train_on_res, FollowTrainReservationFlags flags)
{
	assert(v->type == VehicleType::Train);

	TileIndex tile;
	Trackdir  trackdir;
	bool      start_on_bridge_deck = false;

	if (!flags.Test(FollowTrainReservationFlag::IgnoreLookahead) && v->lookahead != nullptr &&
			(_settings_game.vehicle.train_braking_model == TBM_REALISTIC || v->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach))) {
		tile = v->lookahead->reservation_end_tile;
		trackdir = v->lookahead->reservation_end_trackdir;
		start_on_bridge_deck = v->lookahead->flags.Test(TrainReservationLookAheadFlag::BridgeDeckEnd);
		if (v->lookahead->flags.Test(TrainReservationLookAheadFlag::DepotEnd)) return PBSTileInfo(tile, trackdir, false);
		if (v->lookahead->flags.Test(TrainReservationLookAheadFlag::TunnelBridgeExitFree)) {
			TileIndex exit_tile = GetOtherTunnelBridgeEnd(tile);
			if (IsTunnelBridgeSignalSimulationExit(exit_tile) && GetTunnelBridgeExitSignalState(exit_tile) == SignalState::Green && HasAcrossTunnelBridgeReservation(exit_tile)) {
				tile = exit_tile;
				trackdir = GetTunnelBridgeExitTrackdir(exit_tile);
				start_on_bridge_deck = false;
			}
		}
	} else {
		const Train *moving_front = v->GetMovingFront();

		tile = moving_front->tile;
		trackdir = moving_front->GetVehicleTrackdir();

		/* Anchor FollowReservation at the train's actual deck position or next logical segment end. */
		const BridgeDeckAnchor anchor = AnchorFollowOnBridgeDeck(v, tile, trackdir);
		if (anchor == BridgeDeckAnchor::UnanchoredDeck) return PBSTileInfo(tile, trackdir, false, true);
		start_on_bridge_deck = anchor == BridgeDeckAnchor::DeckNode;
	}

	/* A layered train can be between surface reservation anchors. Its
	 * underground claim is still tracked separately, but a native follower
	 * cannot walk a missing surface tile or direction. */
	if (!IsValidTile(tile) || !IsValidTrackdir(trackdir)) return PBSTileInfo(tile, trackdir, false);

	if (!start_on_bridge_deck && IsRailDepotTile(tile) && !GetDepotReservationTrackBits(tile)) return PBSTileInfo(tile, trackdir, false);

	FindTrainOnTrackInfo ftoti;
	ftoti.res = FollowReservation(v->owner, v->GetIndirectCompatibleRailTypes(), tile, trackdir, FRF_NONE, v, nullptr, nullptr, start_on_bridge_deck);
	ftoti.res.okay = flags.Test(FollowTrainReservationFlag::OkayUnused) ? false : IsSafeWaitingPosition(v, ftoti.res.tile, ftoti.res.trackdir, true, _settings_game.pf.forbid_90_deg);
	if (train_on_res != nullptr) {
		CheckTrainsOnTrack(ftoti, ftoti.res.tile, v);
		if (ftoti.best != nullptr) *train_on_res = ftoti.best->Primary();
		if (*train_on_res == nullptr && IsRailStationTile(ftoti.res.tile)) {
			/* The follower skips platform tiles. Check back towards the entry,
			 * but never past our moving front on this platform: a split partner
			 * behind it is not standing on the path we are about to take. */
			const Train *moving_front = v->GetMovingFront();
			const RailPlatformPosition end{ftoti.res.tile, ReverseTrackdir(ftoti.res.trackdir)};
			for (auto p = end; *train_on_res == nullptr && p.IsContinuationOf(end); p = p.Next()) {
				if (p.tile == moving_front->tile && HasBit(moving_front->track, p.GetTrack())) break;
				CheckTrainsOnTrack(ftoti, p.tile, v, p.GetTrack());
				if (ftoti.best != nullptr) *train_on_res = ftoti.best->Primary();
			}
		}
		if (*train_on_res == nullptr && IsTileType(ftoti.res.tile, TileType::TunnelBridge) && IsTrackAcrossTunnelBridge(ftoti.res.tile, TrackdirToTrack(ftoti.res.trackdir)) && !IsTunnelBridgeWithSignalSimulation(ftoti.res.tile)) {
			/* The target tile is a bridge/tunnel, also check the other end tile. */
			CheckTrainsOnTrack(ftoti, GetOtherTunnelBridgeEnd(ftoti.res.tile));
			if (ftoti.best != nullptr) *train_on_res = ftoti.best->Primary();
		}
	}
	return ftoti.res;
}

bool ReservationChainVisitsBridgeJunctionTrack(const Train *v, TileIndex junction_tile, Track track)
{
	if (v == nullptr || v->Primary() != v) return false;
	const Train *front = v->GetMovingFront();
	if (front == nullptr || !IsValidTile(front->tile) || !IsValidTrackdir(front->GetVehicleTrackdir())) return false;
	bool found = false;
	FollowReservationEnumerate(v, v->owner, v->GetIndirectCompatibleRailTypes(), front->tile, front->GetVehicleTrackdir(), FRF_NONE,
			[&](TileIndex tile, Trackdir td) -> bool {
				if (tile == junction_tile && TrackdirToTrack(td) == track) {
					found = true;
					return true;
				}
				return false;
			});
	return found;
}

/** Ordinary track geometry can distinguish disjoint paths on the same tile. */
static bool OccupiesRequestedTrack(const Train *part, TileIndex tile, Track track)
{
	return track == INVALID_TRACK || !IsPlainRailTile(tile) || part->track == TRACK_BIT_NONE ||
			(part->track & TRACK_BIT_MASK) != part->track || TrackOverlapsTracks(part->track, track);
}

/**
 * Find a foreign consist physically occupying the track of the reservation
 * chain that starts at the given train's moving front.
 * @param v The train whose reserved path is inspected.
 * @return a vehicle of the first foreign consist found on the chain, or nullptr.
 */
Train *FindForeignTrainOnReservation(const Train *v)
{
	const Train *front = v->GetMovingFront();
	if (!HasReservedTracks(front->tile, front->track) && !IsRailStationTile(front->tile)) {
		/* A split bridge may have already released its entry ramp while the
		 * moving front still holds a reservation anchored at a deck node. */
		const bool split_bridge = front->track == TRACK_BIT_WORMHOLE && IsRailBridgeHeadTile(front->tile) &&
				[&]() {
					const TileIndex other_end = GetOtherBridgeEnd(front->tile);
					const TileIndex north = std::min(front->tile, other_end);
					const TileIndex south = std::max(front->tile, other_end);
					return BridgeHasJunctions(north, south) || BridgeHasSignals(north, south);
				}();
		if (!split_bridge) return nullptr;
	}
	Train *result = nullptr;
	FollowReservationEnumerate(v, v->owner, v->GetIndirectCompatibleRailTypes(), front->tile, front->GetVehicleTrackdir(), FRF_NONE,
			[&](TileIndex tile, Trackdir td) -> bool {
				if (HasBridgeSignal(tile) || HasBridgeJunction(tile)) {
					/* Wormhole trains are indexed at their ramp, so inspect deck
					 * occupancy at the floating node's elevation. */
					const uint8_t height = HasBridgeSignal(tile) ? GetBridgeSignalConst(tile)->height : GetBridgeJunctionConst(tile)->height;
					const int z = height * static_cast<int>(TILE_HEIGHT);
					for (Train *u : Train::Iterate()) {
						if (u->vehstatus.Test(VehState::Hidden) || u->IsVirtualOrCarried() || !(u->track & TRACK_BIT_WORMHOLE)) continue;
						if (u->Primary() == v->Primary() || IsDecoupledPartBehindDeparture(v, u)) continue;
						if (TileVirtXY(u->x_pos, u->y_pos) == tile && std::abs(u->z_pos - z) < static_cast<int>(TILE_HEIGHT)) {
							result = u;
							return true;
						}
					}
					return false;
				}
				for (Train *u : VehiclesOnTile<VehicleType::Train>(tile)) {
					if (IsTrainInUndergroundLayer(u)) continue;
					if (u->Primary() == v->Primary()) continue;
					/* Sheltered depot parts do not occupy the entrance track.
					 * Parts still entering or leaving keep ordinary track bits
					 * and must continue to block the reservation. */
					if (u->track == TRACK_BIT_DEPOT) continue;
					if (IsDecoupledPartBehindDeparture(v, u)) continue;
					if (!OccupiesRequestedTrack(u, tile, TrackdirToTrack(td))) continue;
					/* The geometric split-part check above is authoritative: even on
					 * the cut tile, a real vehicle ahead must block the reservation. */
					result = u;
					return true;
				}
				return false;
			});
	return result;
}

void ApplyAvailableFreeTunnelBridgeTiles(TrainReservationLookAhead *lookahead, int free_tiles, TileIndex tile, TileIndex end)
{
	lookahead->flags.Set(TrainReservationLookAheadFlag::TunnelBridgeExitFree, free_tiles == INT_MAX);
	if (free_tiles == INT_MAX) {
		/* whole tunnel/bridge is empty */
		if (unlikely(end == INVALID_TILE)) end = GetOtherTunnelBridgeEnd(tile);
		free_tiles = DistanceManhattan(tile, end) - 1;
	} else {
		if (free_tiles > 0) {
			int spacing = GetTunnelBridgeSignalSimulationSpacing(tile);
			free_tiles = (((free_tiles - 1) / spacing) * spacing) - 1;
		} else {
			free_tiles = -1;
		}
	}
	lookahead->reservation_end_position += ((free_tiles - lookahead->tunnel_bridge_reserved_tiles) * TILE_SIZE);
	lookahead->tunnel_bridge_reserved_tiles = free_tiles;
	if (lookahead->flags.Test(TrainReservationLookAheadFlag::Chunnel)) {
		if (unlikely(end == INVALID_TILE)) end = GetOtherTunnelBridgeEnd(tile);
		lookahead->reservation_end_z = LookaheadTileHeightForChunnel(GetTunnelBridgeLength(tile, end), free_tiles + 1);
	}
}

static void FillLookAheadCurveDataFromTrainPosition(Train *moving_front, TrainReservationLookAhead &lookahead)
{
	TileIndex tile = TileVirtXY(moving_front->x_pos, moving_front->y_pos);
	Direction dir = moving_front->direction;
	int32_t current_pos = lookahead.reservation_end_position + 4 - (IsDiagonalDirection(dir) ? 16 : 8);
	for (Train *u = moving_front->GetMovingNext(); u != nullptr; u = u->GetMovingNext()) {
		TileIndex cur_tile = TileVirtXY(u->x_pos, u->y_pos);
		if (cur_tile == tile) continue;
		tile = cur_tile;
		Direction u_dir = u->GetMovingDirection();
		if (u_dir != dir) {
			DirDiff dirdiff = DirDifference(u_dir, dir);
			lookahead.curves.push_front({ current_pos, dirdiff });
			dir = u_dir;
		}
		current_pos -= (IsDiagonalDirection(dir) ? 16 : 8);
	}
}

static int ScanTrainPositionForLookAheadStation(Train *moving_front, TileIndex start_tile)
{
	StationID prev = StationID::Invalid();
	int offset = 0;
	int start_offset_tiles = 0;
	TileIndex cur_tile = start_tile;
	for (const Train *u = moving_front; u != nullptr; u = u->GetMovingNext()) {
		if (u != moving_front) {
			TileIndex u_tile = TileVirtXY(u->x_pos, u->y_pos);
			if (u_tile != cur_tile) {
				offset += (IsDiagonalTrackdir(u->GetVehicleTrackdir()) ? 16 : 8);
				cur_tile = u_tile;
			}
		}
		const RailPlatformPosition origin{u->tile, u->GetVehicleTrackdir()};
		if (origin.IsPlatform()) {
			StationID current = GetStationIndex(u->tile);
			if (current != prev) {
				const int piece_length = origin.PieceLength();
				RailType rt = GetRailTypeByTrack(origin.tile, origin.GetTrack());
				int z = GetTileMaxPixelZ(origin.tile);
				const uint forward_length = IsRailStationTile(origin.tile) ? origin.CountAhead() : 1;
				TrainReservationLookAhead &lookahead = *moving_front->Primary()->lookahead;

				if (u == moving_front) {
					auto p = origin.Next();
					for (uint i = 1; i < forward_length; ++i, p = p.Next()) {
						RailType new_rt = GetRailTypeByTrack(p.tile, p.GetTrack());
						if (new_rt != rt) {
							uint16_t rail_speed = GetTrainSpeedLimitForRailtype(moving_front->First(), new_rt, p.tile, p.GetTrack());
							if (rail_speed > 0) lookahead.AddTrackSpeedLimit(rail_speed, (i - 1) * piece_length, 4, z);
							rt = new_rt;
						}
					}
					start_offset_tiles = forward_length - 1;
				}

				AddPlatformToLookAhead(lookahead, origin, lookahead.RealEndPosition() - offset - piece_length, z);
				prev = current;
			}
		} else {
			prev = StationID::Invalid();
		}
		if (!u->flags.Test(VehicleRailFlag::BeyondPlatformEnd)) break;
	}
	return start_offset_tiles;
}

static void TryCreateLookAheadForTrainInTunnelBridge(Train *consist, Train *moving_front)
{
	if (IsTunnelBridgeSignalSimulationExitOnly(moving_front->tile)) return;

	const TileIndex tile = moving_front->tile;
	const DiagDirection tb_dir = GetTunnelBridgeDirection(tile);
	if (DirToDiagDirAlongAxis(moving_front->GetMovingDirection(), DiagDirToAxis(tb_dir)) == tb_dir) {
		/* Going in the right direction, allocate a new lookahead. */
		consist->lookahead.reset(new TrainReservationLookAhead());
		TrainReservationLookAhead &lookahead = *(consist->lookahead);
		lookahead.reservation_end_tile = tile;
		lookahead.reservation_end_trackdir = GetTunnelBridgeEntranceTrackdir(tile);
		lookahead.reservation_end_z = moving_front->z_pos;
		lookahead.current_position = 0;
		lookahead.next_extend_position = 0;
		lookahead.tunnel_bridge_reserved_tiles = DistanceManhattan(tile, TileVirtXY(moving_front->x_pos, moving_front->y_pos));
		lookahead.reservation_end_position = GetTileMarginInFrontOfTrain(moving_front);
		lookahead.flags = {};
		lookahead.speed_restriction = consist->speed_restriction;
		lookahead.cached_zpos = consist->CalculateOverallZPos();
		lookahead.zpos_refresh_remaining = consist->GetZPosCacheUpdateInterval();
		if (IsTunnel(tile) && Tunnel::GetByTile(tile)->is_chunnel) lookahead.flags.Set(TrainReservationLookAheadFlag::Chunnel);

		const TileIndex end = GetOtherTunnelBridgeEnd(tile);
		const int length = GetTunnelBridgeLength(tile, end);
		BridgePlatformLookAhead platforms(tile, 0, length);
		if (IsTunnelBridgeSignalSimulationEntrance(tile)) {
			const uint16_t bridge_speed = IsBridge(tile) ? GetBridgeSpec(GetBridgeType(tile))->speed : 0;
			const int spacing = GetTunnelBridgeSignalSimulationSpacing(tile);
			const int signals = length / spacing;

			const RailType rt = GetRailTypeByTrack(tile, TrackdirToTrack(lookahead.reservation_end_trackdir));
			uint16_t signal_speed = GetRailTypeInfo(rt)->max_speed;
			if (signal_speed == 0 || (consist->speed_restriction != 0 && consist->speed_restriction < signal_speed)) signal_speed = consist->speed_restriction;
			if (signal_speed == 0 || (bridge_speed != 0 && bridge_speed < signal_speed)) signal_speed = bridge_speed;

			int z = IsBridge(tile) ? GetBridgeHeight(tile) : GetTilePixelZ(tile);

			const uint16_t signal_flags = GetTunnelBridgeSignalStyle(tile) << 8;

			/* Middle signals */
			int offset = -(int)TILE_SIZE;
			for (int i = 0; i < signals; i++) {
				offset += TILE_SIZE * spacing;
				platforms.AddBefore(lookahead, offset);
				const int signal_z = lookahead.flags.Test(TrainReservationLookAheadFlag::Chunnel) ? LookaheadTileHeightForChunnel(length, i * spacing) : z;
				AddSignalToLookAhead(&lookahead, signal_speed, signal_flags, tile, 0x100 + i, offset, signal_z);
			}

			/* Exit signal */
			const int end_offset = TILE_SIZE * length;
			platforms.AddBefore(lookahead, end_offset);

			uint16_t exit_speed_restriction = ApplyTunnelBridgeLookaheadSignalSpeedRestriction(end, INVALID_TRACKDIR, consist, consist->speed_restriction, &lookahead, end_offset, z);
			if (exit_speed_restriction != consist->speed_restriction) {
				signal_speed = GetRailTypeInfo(rt)->max_speed;
				if (signal_speed == 0 || (exit_speed_restriction != 0 && exit_speed_restriction < signal_speed)) signal_speed = exit_speed_restriction;
				if (signal_speed == 0 || (bridge_speed != 0 && bridge_speed < signal_speed)) signal_speed = bridge_speed;
			}

			AddSignalToLookAhead(&lookahead, signal_speed, signal_flags, end, FindFirstTrack(GetAcrossTunnelBridgeTrackBits(end)), end_offset, z);

			lookahead.SetNextExtendPositionIfUnset();
		} else {
			platforms.AddBefore(lookahead, TILE_SIZE * length);
		}

		FillLookAheadCurveDataFromTrainPosition(moving_front, lookahead);
		int raw_free_tiles = GetAvailableFreeTilesInSignalledTunnelBridgeWithStartOffset(tile, end, lookahead.tunnel_bridge_reserved_tiles + 1);
		ApplyAvailableFreeTunnelBridgeTiles(&lookahead, raw_free_tiles, tile, end);
		ScanTrainPositionForLookAheadStation(moving_front, TileVirtXY(moving_front->x_pos, moving_front->y_pos));
	}
}

int AdvanceTrainReservationLookaheadEnd(const Train *v, int lookahead_end_position)
{
	return AdvanceTrainReservationLookaheadEnd(*v->lookahead, lookahead_end_position, v->IsInDepot());
}

int AdvanceTrainReservationLookaheadEnd(const TrainReservationLookAhead &ahead, int lookahead_end_position, bool in_depot)
{
	if (_settings_game.vehicle.realistic_braking_aspect_limited != TRBALM_ON || _extra_aspects == 0) {
		return ahead.reservation_end_position + 1;
	}

	if (lookahead_end_position > ahead.reservation_end_position) return lookahead_end_position;

	int32_t threshold = ahead.current_position + 24;
	uint8_t known_signals_ahead = 1;
	bool allow_skip_no_aspect_inc = false;
	if (in_depot) {
		if (_default_signal_style_lookahead_extra_aspects == 0xFF) {
			/* Default signal style (depot) has unlimited lookahead */
			return ahead.reservation_end_position + 1;
		}
		known_signals_ahead = _default_signal_style_lookahead_extra_aspects + 1;
		allow_skip_no_aspect_inc = true;
	}
	for (const TrainReservationLookAheadItem &item : ahead.items) {
		if (item.end >= ahead.reservation_end_position) break;
		if (item.type == TRLIT_SIGNAL) {
			if (HasBit(item.data_aux, TRSLAI_COMBINED_SHUNT)) {
				/* Combined normal/shunt in shunt mode */
				allow_skip_no_aspect_inc = false;
				if (item.start <= threshold) {
					known_signals_ahead = 1;
					continue;
				} else {
					if (item.start > lookahead_end_position) lookahead_end_position = item.start;
					return lookahead_end_position;
				}
			}

			if (item.start <= threshold) {
				/* Signal is within visual range */
				uint8_t style = item.data_aux >> 8;
				uint8_t max_aspect = (style == 0) ? _default_signal_style_lookahead_extra_aspects : _new_signal_styles[style - 1].lookahead_extra_aspects;
				if (max_aspect == 0xFF) {
					/* This signal has unlimited lookahead */
					return ahead.reservation_end_position + 1;
				}
				if (!HasBit(item.data_aux, TRSLAI_NEXT_ONLY)) allow_skip_no_aspect_inc = true;
				max_aspect += ((HasBit(item.data_aux, TRSLAI_NO_ASPECT_INC) && allow_skip_no_aspect_inc) ? 1 : 2);
				if (max_aspect > known_signals_ahead) known_signals_ahead = max_aspect;
			}
			if (!HasBit(item.data_aux, TRSLAI_NO_ASPECT_INC) || !allow_skip_no_aspect_inc) {
				known_signals_ahead--;
				if (known_signals_ahead == 0) {
					if (item.start > lookahead_end_position) lookahead_end_position = item.start;
					return lookahead_end_position;
				}
			}
		}
	}

	/* Didn't need to stop at a signal along the reservation */
	if (ahead.reservation_end_position >= lookahead_end_position) {
		lookahead_end_position = ahead.reservation_end_position;
		if (known_signals_ahead > 1) lookahead_end_position++;
	}
	return lookahead_end_position;
}

void SetTrainReservationLookaheadEnd(Train *v)
{
	v->lookahead->lookahead_end_position = AdvanceTrainReservationLookaheadEnd(v, v->lookahead->lookahead_end_position);
}

void FillTrainReservationLookAhead(Train *v)
{
	Train *moving_front = nullptr;
	bool start_on_bridge_deck = false;
	if (v->lookahead == nullptr) {
		moving_front = v->GetMovingFront();
		if (moving_front->track & TRACK_BIT_WORMHOLE) {
			bool physical_deck_nodes = false;
			if (IsBridgeTile(moving_front->tile)) {
				const TileIndex other_end = GetOtherBridgeEnd(moving_front->tile);
				const TileIndex north = std::min(moving_front->tile, other_end);
				const TileIndex south = std::max(moving_front->tile, other_end);
				physical_deck_nodes = BridgeHasSignals(north, south) || BridgeHasJunctions(north, south);
			}
			if (!physical_deck_nodes) {
				TryCreateLookAheadForTrainInTunnelBridge(v, moving_front);
				if (v->lookahead == nullptr) return;
			}
		}
	}

	int32_t old_reservation_end_position = 0;

	TileIndex tile;
	Trackdir  trackdir;
	TrainReservationLookAhead *lookahead = v->lookahead.get();
	if (lookahead == nullptr) {
		v->lookahead.reset(new TrainReservationLookAhead());
		lookahead = v->lookahead.get();
		lookahead->current_position = 0;
		lookahead->next_extend_position = 0;

		/* Special case, if called from TrainController,
		 * v->tile, v->track and v->direction can be updated to the new tile,
		 * but v->x_pos and v->y_pos can still use the coordinates on the old tile,
		 * GetTileMarginInFrontOfTrain could erroneously return -5 if the old and
		 * new directions don't match. */
		lookahead->reservation_end_position = std::max(GetTileMarginInFrontOfTrain(moving_front), -4);

		lookahead->tunnel_bridge_reserved_tiles = 0;
		lookahead->flags = {};
		lookahead->speed_restriction = v->speed_restriction;
		lookahead->cached_zpos = v->CalculateOverallZPos();
		lookahead->zpos_refresh_remaining = v->GetZPosCacheUpdateInterval();
		FillLookAheadCurveDataFromTrainPosition(moving_front, *lookahead);
		tile = moving_front->tile;
		trackdir = moving_front->GetVehicleTrackdir();
		TileIndex virt_tile = TileVirtXY(moving_front->x_pos, moving_front->y_pos);
		/* Physical bridge deck nodes split the reservation; anchor at the
		 * actual/next deck node instead of reconstructing from the ramp. */
		bool anchored = false;
		if ((moving_front->track & TRACK_BIT_WORMHOLE) && IsBridgeTile(moving_front->tile)) {
			const TileIndex saved_tile = tile;
			const Trackdir saved_trackdir = trackdir;
			const BridgeDeckAnchor anchor = AnchorFollowOnBridgeDeck(v, tile, trackdir);
			if (anchor == BridgeDeckAnchor::UnanchoredDeck) {
				tile = saved_tile;
				trackdir = saved_trackdir;
			} else if (anchor != BridgeDeckAnchor::None) {
				anchored = true;
				if (anchor == BridgeDeckAnchor::DeckNode) start_on_bridge_deck = true;
				const int anchor_tiles = DistanceManhattan(virt_tile, tile);
				if (anchor_tiles > 1) lookahead->reservation_end_position += (anchor_tiles - 1) * TILE_SIZE;
			}
		}
		if (!anchored && tile != virt_tile) {
			lookahead->reservation_end_position += (IsDiagonalDirection(moving_front->direction) ? 16 : 8);
		}
		int station_offset_tiles = ScanTrainPositionForLookAheadStation(moving_front, tile);
		if (station_offset_tiles > 0) {
			RailPlatformPosition p{tile, trackdir};
			for (int i = 0; i < station_offset_tiles; ++i) p = p.Next();
			tile = p.tile;
			trackdir = p.td;
			lookahead->reservation_end_position += station_offset_tiles * p.PieceLength();
		}
	} else {
		old_reservation_end_position = lookahead->reservation_end_position;
		tile = lookahead->reservation_end_tile;
		trackdir = lookahead->reservation_end_trackdir;
		start_on_bridge_deck = lookahead->flags.Test(TrainReservationLookAheadFlag::BridgeDeckEnd);
		if (IsTunnelBridgeSignalSimulationEntranceTile(tile) && TrackdirEntersTunnelBridge(tile, trackdir)) {
			TileIndex end = GetOtherTunnelBridgeEnd(tile);
			int raw_free_tiles;
			if (lookahead->flags.Test(TrainReservationLookAheadFlag::TunnelBridgeExitFree)) {
				raw_free_tiles = INT_MAX;
			} else {
				raw_free_tiles = GetAvailableFreeTilesInSignalledTunnelBridgeWithStartOffset(tile, end, lookahead->tunnel_bridge_reserved_tiles + 1);
				ApplyAvailableFreeTunnelBridgeTiles(lookahead, raw_free_tiles, tile, end);
			}
			if (!(HasAcrossTunnelBridgeReservation(end) && GetTunnelBridgeExitSignalState(end) == SignalState::Green && raw_free_tiles == INT_MAX)) {
				/* do not attempt to follow through a signalled tunnel/bridge if it is not empty or the far end is not reserved */
				FlushDeferredDetermineCombineNormalShuntMode(v);
				SetTrainReservationLookaheadEnd(v);
				return;
			}
			if (lookahead->flags.Test(TrainReservationLookAheadFlag::TunnelBridgeCombinedDefer) && IsTunnelBridgeSignalSimulationExitTile(end)) {
				for (auto iter = lookahead->items.rbegin(); iter != lookahead->items.rend(); ++iter) {
					const TrainReservationLookAheadItem &item = *iter;
					if (item.type == TRLIT_SIGNAL && HasBit(item.data_aux, TRSLAI_COMBINED)) {
						UpdateLookaheadCombinedNormalShuntSignalDeferred(end, GetTunnelBridgeExitTrackdir(end), lookahead->reservation_end_position);
						break;
					}
				}
				lookahead->flags.Reset(TrainReservationLookAheadFlag::TunnelBridgeCombinedDefer);
			}
		}
	}

	if (IsRailDepotTile(tile) && !GetDepotReservationTrackBits(tile)) {
		FlushDeferredDetermineCombineNormalShuntMode(v);
		SetTrainReservationLookaheadEnd(v);
		return;
	}

	FollowReservationFlags flags = FRF_NONE;
	if (lookahead->flags.Test(TrainReservationLookAheadFlag::TunnelBridgeExitFree)) flags |= FRF_TB_EXIT_FREE;
	PBSTileInfo res = FollowReservation(v->owner, v->GetIndirectCompatibleRailTypes(), tile, trackdir, flags, v, lookahead, nullptr,
			start_on_bridge_deck);

	if (IsTunnelBridgeWithSignalSimulation(res.tile) && TrackdirEntersTunnelBridge(res.tile, res.trackdir)) {
		lookahead->flags.Set(TrainReservationLookAheadFlag::Chunnel, IsTunnel(res.tile) && Tunnel::GetByTile(res.tile)->is_chunnel);
		if (lookahead->current_position < lookahead->reservation_end_position - ((int)TILE_SIZE * (1 + lookahead->tunnel_bridge_reserved_tiles))) {
			/* Vehicle is not itself in this tunnel/bridge, scan how much is available */
			TileIndex end = INVALID_TILE;
			int free_tiles;
			if (GetTunnelBridgeEntranceSignalState(res.tile) == SignalState::Green) {
				end = GetOtherTunnelBridgeEnd(res.tile);
				free_tiles = GetAvailableFreeTilesInSignalledTunnelBridge(res.tile, end, res.tile);
			} else {
				free_tiles = -1;
			}
			ApplyAvailableFreeTunnelBridgeTiles(lookahead, free_tiles, res.tile, end);
		}
	} else {
		lookahead->flags.Reset(TrainReservationLookAheadFlag::TunnelBridgeExitFree);
		lookahead->flags.Reset(TrainReservationLookAheadFlag::Chunnel);
		if (lookahead->tunnel_bridge_reserved_tiles != 0) {
			lookahead->reservation_end_position -= (lookahead->tunnel_bridge_reserved_tiles * (int)TILE_SIZE);
			lookahead->tunnel_bridge_reserved_tiles = 0;
		}
	}

	lookahead->reservation_end_tile = res.tile;
	lookahead->reservation_end_trackdir = res.trackdir;

	FlushDeferredDetermineCombineNormalShuntMode(v);
	SetTrainReservationLookaheadEnd(v);

	if (_settings_game.vehicle.train_speed_adaptation && v->signal_speed_restriction > 0 && lookahead->reservation_end_position > old_reservation_end_position) {
		for (const TrainReservationLookAheadItem &item : lookahead->items) {
			if (item.type == TRLIT_SPEED_ADAPTATION && item.end + 1 >= old_reservation_end_position && item.end + 1 < lookahead->reservation_end_position) {
				uint16_t signal_speed = GetLowestSpeedTrainAdaptationSpeedAtSignal(TileIndex{item.data_id}, item.data_aux);

				if (signal_speed == 0) {
					/* unrestricted signal ahead, remove current speed adaptation */
					v->UpdateTrainSpeedAdaptationLimit(0);
					break;
				}
				if (signal_speed > v->signal_speed_restriction) {
					/* signal ahead with higher speed, increase current speed adaptation */
					v->UpdateTrainSpeedAdaptationLimit(signal_speed);
				}
			}
		}
	}
}

static Train *FindReservationEndpointTrain(TileIndex tile, Track track, bool *stopped_at_portal = nullptr)
{
	assert_msg_tile(HasReservedTracks(tile, TrackToTrackBits(track)), tile, "track: {:X}", track);
	Trackdir  trackdir = TrackToTrackdir(track);

	RailTypes rts = GetRailTypeInfo(GetTileRailTypeByTrack(tile, track))->indirect_compatible_railtypes;

	/* Follow the path from tile to both ends, one of the end tiles should
	 * have a train on it. We need FollowReservation to ignore one-way signals
	 * here, as one of the two search directions will be the "wrong" way. */
	for (int i = 0; i < 2; ++i, trackdir = ReverseTrackdir(trackdir)) {
		/* If the tile has a one-way block signal in the current trackdir, skip the
		 * search in this direction as the reservation can't come from this side.*/
		if (HasOnewaySignalBlockingTrackdir(tile, ReverseTrackdir(trackdir)) && !HasPbsSignalOnTrackdir(tile, trackdir)) continue;

		FindTrainOnTrackInfo ftoti;
		ftoti.res = FollowReservation(GetTileOwner(tile), rts, tile, trackdir, FRF_IGNORE_ONEWAY, nullptr, nullptr, stopped_at_portal);

		CheckTrainsOnTrack(ftoti, ftoti.res.tile);
		if (ftoti.best != nullptr) return ftoti.best;

		/* At a layered mouth the physical train can still be underground. The
		 * committed outward approach owns the connected surface reservation. */
		if (!_underground_reservations.Claims().empty()) {
			const auto mouth = GetUndergroundApproach(ftoti.res.tile, ftoti.res.trackdir);
			if (mouth != INVALID_TILE) {
				for (const auto &[id, path] : _underground_reservations.Claims()) {
					if (!path.HasJoinedExit(mouth)) continue;
					const auto exit = std::find_if(path.route.begin() + path.first, path.route.begin() + path.end,
							[mouth](const auto &piece) { return piece.tile == mouth; });
					if (exit == path.route.begin() + path.end || exit->direction != ReverseTrackdir(ftoti.res.trackdir)) continue;
					Train *owner = Train::GetIfValid(id);
					if (owner != nullptr) return owner;
				}
			}
		}

		/* Special case for stations: check the whole platform for a vehicle. */
		if (IsRailStationTile(ftoti.res.tile)) {
			const RailPlatformPosition end{ftoti.res.tile, ReverseTrackdir(ftoti.res.trackdir)};
			for (auto p = end.Next(); p.IsContinuationOf(end); p = p.Next()) {
				CheckTrainsOnTrack(ftoti, p.tile, nullptr, p.GetTrack());
				if (ftoti.best != nullptr) return ftoti.best;
			}
		}

		if (IsTileType(ftoti.res.tile, TileType::TunnelBridge) && IsTrackAcrossTunnelBridge(ftoti.res.tile, TrackdirToTrack(ftoti.res.trackdir))) {
			if (IsTunnelBridgeWithSignalSimulation(ftoti.res.tile)) {
				/* Special case for signalled bridges/tunnels: find best train on bridge/tunnel if exit reserved. */
				if (IsTunnelBridgeSignalSimulationExit(ftoti.res.tile) && !(IsTunnelBridgeEffectivelyPBS(ftoti.res.tile) && GetTunnelBridgeExitSignalState(ftoti.res.tile) == SignalState::Red)) {
					ftoti.best = GetTrainClosestToTunnelBridgeEnd(ftoti.res.tile, GetOtherTunnelBridgeEnd(ftoti.res.tile));
				}
			} else {
				const TileIndex other = GetOtherTunnelBridgeEnd(ftoti.res.tile);
				if (IsCustomBridgeHeadTile(ftoti.res.tile) || IsCustomBridgeHeadTile(other)) {
					/* A curved head may use a different track from the opposite
					 * ramp. Match the actual reserved crossing track there, so
					 * a train's last vehicle remains visible on the exit ramp. */
					const Trackdir into = TrackdirEntersTunnelBridge(ftoti.res.tile, ftoti.res.trackdir) ?
						ftoti.res.trackdir : ReverseTrackdir(ftoti.res.trackdir);
					CFollowTrackRail crossing(GetTileOwner(ftoti.res.tile), rts);
					if (crossing.Follow(ftoti.res.tile, into) && crossing.is_bridge && crossing.new_tile == other) {
						const auto tracks = crossing.new_td_bits & TrackBitsToTrackdirBits(GetAcrossBridgeReservationTrackBits(other));
						if (HasExactlyOneBit(tracks)) {
							ftoti.res = PBSTileInfo(other, FindFirstTrackdir(tracks), false);
							CheckTrainsOnTrack(ftoti, other);
						}
					}
				} else {
					CheckTrainsOnTrack(ftoti, other);
				}
			}
			if (ftoti.best != nullptr) return ftoti.best;
		}
	}

	return nullptr;
}

/**
 * Find the train which has reserved a specific path.
 *
 * @param tile A tile on the path.
 * @param track A reserved track on the tile.
 * @return The vehicle holding the reservation or nullptr if the path is stray.
 */
Train *GetTrainForReservation(TileIndex tile, Track track)
{
	/* A surface approach may run into an already signed underground passage.
	 * Prefer its local endpoint over a train waiting in the opposite direction
	 * beyond the other mouth. Keep the full walk for cars still underground. */
	bool stopped_at_portal = false;
	Train *endpoint = FindReservationEndpointTrain(tile, track, &stopped_at_portal);
	if (endpoint == nullptr && stopped_at_portal) endpoint = FindReservationEndpointTrain(tile, track);
	if (endpoint == nullptr || _underground_reservations.Claims().empty()) return endpoint;

	const Train *front = endpoint->GetMovingFront();
	const Trackdir td = front->GetVehicleTrackdir();
	if (front->tile == tile || !IsValidTrackdir(td) || IsTrainOnBuriedRail(front) ||
			(endpoint->lookahead && (endpoint->lookahead->reservation_end_tile != front->tile ||
			endpoint->lookahead->reservation_end_trackdir != td))) return endpoint;

	/* An anonymous walk can cross another train's signed passage and find
	 * the following train waiting just outside its entrance. Its own PBS
	 * ends here. Resolve only the booked surface track beyond that passage. */
	uint length = 0;
	const TileIndex exit = GetReservedUndergroundExit(front->tile, td, nullptr, length);
	if (exit == INVALID_TILE || GetReservedUndergroundExit(front->tile, td, endpoint, length) != INVALID_TILE) return endpoint;
	Train *proven = nullptr;
	const auto direction = TrackToTrackdir(track);
	for (const auto &[id, path] : _underground_reservations.Claims()) {
		if (!path.HasJoinedExit(exit)) continue;
		Train *candidate = Train::GetIfValid(id);
		if (candidate == nullptr || GetReservedUndergroundExit(front->tile, td, candidate, length) != exit) continue;
		if (!BuriedExitReservationPassesThroughTrackdir(candidate, tile, direction, exit) &&
				!BuriedExitReservationPassesThroughTrackdir(candidate, tile, ReverseTrackdir(direction), exit)) continue;
		if (proven != nullptr) return endpoint;
		proven = candidate;
	}
	return proven != nullptr ? proven : endpoint;
}

/** Discard a stale surface continuation if the opposing train's physical reservation
 * endpoint independently identifies the very first track outside this mouth.
 * The surface track and all underground occupancy remain reserved. */
void ReconcileLoadedPortalExitReservations()
{
	std::vector<std::pair<VehicleID, TileIndex>> stale;
	for (const auto &[id, path] : _underground_reservations.Claims()) {
		const Train *train = Train::GetIfValid(id);
		if (train == nullptr || path.joined_exit == INVALID_TILE || path.first != 0 || path.end != path.route.size() ||
				!path.earlier_exits.empty() || path.route.empty()) continue;
		const auto &entry = path.route.front();
		const auto &exit = path.route.back();
		if (!IsBuriedPortal(entry) || IsBuriedPortalExit(entry) || !IsBuriedPortalExit(exit) ||
				exit.tile != path.joined_exit || IsTrainOnBuriedRail(train->GetMovingFront())) continue;
		const auto approach = TileAddByDiagDir(entry.tile, ReverseDiagDir(TrackdirToExitdir(entry.direction)));
		if (!TrainReservationPassesThroughTrackdir(train, approach, entry.direction)) continue;
		CFollowTrackRail ft(train);
		if (!ft.FollowFromUndergroundExit(exit.tile, TrackdirToExitdir(exit.direction))) continue;
		const auto tracks = ft.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(ft.new_tile));
		if (!HasExactlyOneBit(tracks)) continue;
		const auto td = FindFirstTrackdir(tracks);
		const Train *other = GetTrainForReservation(ft.new_tile, TrackdirToTrack(td));
		if (other == nullptr || other->Primary() == train) continue;
		const auto opposing = FollowTrainReservation(other, nullptr, {FollowTrainReservationFlag::IgnoreLookahead, FollowTrainReservationFlag::OkayUnused});
		if (opposing.tile != ft.new_tile || opposing.trackdir != ReverseTrackdir(td) ||
				!TrainReservationPassesThroughTrackdir(other, ft.new_tile, opposing.trackdir)) continue;
		stale.emplace_back(id, exit.tile);
	}
	for (const auto &[id, exit] : stale) {
		Train *train = Train::Get(id);
		_underground_reservations.ForgetJoinedExit(id, exit);
		train->lookahead.reset();
		if (train->UsingRealisticBraking()) FillTrainReservationLookAhead(train);
	}
}

/** Follow the actual rail geometry, but do not jump over platform reservation or occupancy. */
static bool FollowHoldReservationStep(CFollowTrackRail &ft, TileIndex tile, Trackdir td, PBSTileInfo &next)
{
	next = {};
	const DiagDirection dir = TrackdirToExitdir(td);
	const auto delta = TileIndexDiffCByDiagDir(dir);
	const TileIndex adjacent = TileAddWrap(tile, delta.x, delta.y);
	const bool crossing = IsRailTunnelBridgeTile(tile) && TrackdirEntersTunnelBridge(tile, td);
	if (!crossing && !IsValidTile(adjacent)) return true;
	TrackdirBits directions;
	if (IsRailStationTile(tile) && IsCompatibleTrainStationTile(adjacent, tile)) {
		/* Avoid asking the follower to rescan the rest of a long platform at each tile. */
		next.tile = adjacent;
		directions = TrackdirToTrackdirBits(DiagDirToDiagTrackdir(dir));
	} else {
		if (!ft.Follow(tile, td)) {
			/* An incompatible piece of rail can still link us to a foreign
			 * reservation. Only a missing physical continuation is an end. */
			const TileIndex neighbour = crossing ? GetOtherTunnelBridgeEnd(tile) : adjacent;
			return !HasReservedTracks(neighbour, DiagdirReachesTracks(dir));
		}
		next.tile = ft.is_station ? adjacent : ft.new_tile;
		directions = ft.new_td_bits;
	}

	const TrackdirBits reserved = directions & TrackBitsToTrackdirBits(GetReservedTrackbits(next.tile));
	if (reserved == TRACKDIR_BIT_NONE) {
		if (IsRailStationTile(next.tile)) {
			/* The normal follower can jump a hole in the platform bits. Do not
			 * release anything if we cannot account for that continuation. */
			for (TileIndex t = TileAddWrap(next.tile, delta.x, delta.y); IsValidTile(t) && IsCompatibleTrainStationTile(t, next.tile);
					t = TileAddWrap(t, delta.x, delta.y)) {
				if (HasStationReservation(t)) return false;
			}
		}
		next = {};
		return true;
	}
	if (KillFirstBit(reserved) != TRACKDIR_BIT_NONE) return false;
	next.trackdir = FindFirstTrackdir(reserved);
	return true;
}

/** Only the entrance bit belongs to this reservation. Leave the span and
 * the far portal to normal signal simulation. Reject ambiguous boundaries. */
static bool IsLegacyReservedCrossingEntrance(TileIndex tile, Trackdir td)
{
	if (!IsRailTunnelBridgeTile(tile) || !TrackdirEntersTunnelBridge(tile, td) ||
			!IsTunnelBridgeSignalSimulationEntranceOnly(tile) || !HasAcrossTunnelBridgeReservation(tile) ||
			GetTunnelBridgeEntranceSignalState(tile) != SignalState::Green) return false;
	const TileIndex far = GetOtherTunnelBridgeEnd(tile);
	return IsTunnelBridgeSignalSimulationExitOnly(far) && !HasAcrossTunnelBridgeReservation(far) &&
			TunnelBridgeIsFree(tile, far, nullptr, TBIFM_ACROSS_ONLY).Succeeded();
}

/** A pre-v15 save can contain a booked native continuation and its train's
 * approach preview, but has no field for the portal which booked it. */
static bool ProveLegacyPortalExit(const Train *train, const UndergroundRouteStep &mouth)
{
	const auto *ahead = train->lookahead.get();
	if (ahead == nullptr || !ahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach) ||
			!IsValidTile(ahead->reservation_end_tile) || !IsValidTrackdir(ahead->reservation_end_trackdir)) return false;

	CFollowTrackRail follower(train);
	if (!follower.FollowFromUndergroundExit(mouth.tile, TrackdirToExitdir(mouth.direction))) return false;
	const TileIndex first = follower.new_tile;
	if (DistanceManhattan(mouth.tile, first) != 1) return false;
	const TrackdirBits initial = follower.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(first));
	if (!HasExactlyOneBit(initial)) return false;
	const Trackdir first_td = FindFirstTrackdir(initial);
	TileIndex tile = first;
	Trackdir td = first_td;
	std::set<TileIndex> visited;
	for (;;) {
		if (!visited.insert(tile).second || GetTileOwner(tile) != train->owner ||
				(!IsPlainRailTile(tile) && !HasStationTileRail(tile) &&
					!(tile == ahead->reservation_end_tile && td == ahead->reservation_end_trackdir && IsLegacyReservedCrossingEntrance(tile, td)))) return false;
		const Track track = TrackdirToTrack(td);
		const auto *owner = GetTrainForReservation(tile, track);
		if ((owner != nullptr && owner->Primary() != train) || HasForeignConsistOnTile(train, tile, track)) return false;
		if (tile == ahead->reservation_end_tile && td == ahead->reservation_end_trackdir) break;
		PBSTileInfo next, reverse;
		if (!FollowHoldReservationStep(follower, tile, td, next) || !IsValidTrackdir(next.trackdir) ||
				DistanceManhattan(tile, next.tile) != 1 ||
				!FollowHoldReservationStep(follower, next.tile, ReverseTrackdir(next.trackdir), reverse) ||
				reverse.tile != tile || reverse.trackdir != ReverseTrackdir(td)) return false;
		tile = next.tile;
		td = next.trackdir;
	}

	for (const auto *other : Train::IterateFrontOnly()) {
		if (other == train) continue;
		if ((other->lookahead && other->lookahead->reservation_end_tile == tile && other->lookahead->reservation_end_trackdir == td) ||
				TrainReservationPassesThroughTrackdir(other, first, first_td) ||
				TrainReservationPassesThroughTrackdir(other, first, ReverseTrackdir(first_td))) return false;
	}
	return true;
}

void RestoreLegacyPortalExitRecords()
{
	const auto &claims = _underground_reservations.Claims();
	std::vector<std::pair<VehicleID, TileIndex>> proven;
	for (const auto &[id, claim] : claims) {
		const auto *train = Train::GetIfValid(id);
		if (train == nullptr || train->Primary() != train || claim.joined_exit != INVALID_TILE ||
				claim.first >= claim.end || claim.end != claim.route.size()) continue;
		const auto *front = train->GetMovingFront();
		const auto &mouth = claim.route.back();
		if (!IsTrainOnBuriedRail(front) || !IsBuriedPortalExit(mouth)) continue;
		const TileIndex head = TileVirtXY(front->x_pos, front->y_pos);
		const auto reserved = std::span(claim.route).subspan(claim.first);
		const auto here = std::ranges::find_if(reserved, [&](const auto &piece) {
			return piece.MatchesPosition(head, front->z_pos) && piece.direction == front->GetVehicleTrackdir();
		});
		if (here == reserved.end() || std::any_of(here, reserved.end() - 1, [](const auto &piece) { return IsBuriedPortalExit(piece); })) continue;
		const bool contested = std::ranges::any_of(claims, [&](const auto &entry) {
			const auto &[other_id, other] = entry;
			return other_id != id && std::any_of(other.route.begin() + other.first, other.route.begin() + other.end, [&](const auto &piece) {
				return piece.tile == mouth.tile && piece.direction == mouth.direction;
			});
		});
		if (!contested && ProveLegacyPortalExit(train, mouth)) proven.emplace_back(id, mouth.tile);
	}
	/* Resolve all candidates against the same loaded state. The track bits,
	 * signal aspects, slot operations and tail release history already exist. */
	for (const auto &[id, tile] : proven) _underground_reservations.SetJoinedExit(id, tile);
}

/** Inspect the real span and ramps, not projected surface tiles. */
static bool HoldCrossingIsClear(TileIndex tile, TileIndex far, const Train *keep_body)
{
	if (keep_body == nullptr) return TunnelBridgeIsFree(tile, far, nullptr, TBIFM_ACROSS_ONLY).Succeeded();

	for (TileIndex portal : {tile, far}) {
		for (const Train *part : VehiclesOnTile<VehicleType::Train>(portal)) {
			if (IsTrainInUndergroundLayer(part)) continue;
			if (part->Primary() == keep_body) continue;
			if (!IsBridge(portal) || (part->track & (TRACK_BIT_WORMHOLE | GetAcrossBridgePossibleTrackBits(portal))) != TRACK_BIT_NONE) return false;
		}
	}
	return true;
}

/**
 * Prove the complete continuous reservation in both directions from the
 * moving front. The map has no reservation owner, so a first matching train
 * (or a cached lookahead) is not proof. Do not change the map while walking.
 */
static bool ProveTrainHoldReservation(const Train *v, TrainHoldReservation &path, const Train *sibling = nullptr)
{
	const Train *front = v->GetMovingFront();
	if (!IsValidTile(front->tile) || front->IsVirtualOrCarried() || front->vehstatus.Test(VehState::Crashed) ||
			(front->track & (TRACK_BIT_WORMHOLE | TRACK_BIT_DEPOT)) != TRACK_BIT_NONE || (front->track & TRACK_BIT_ALL) == TRACK_BIT_NONE) return false;
	const Trackdir front_td = front->GetVehicleTrackdir();
	if (!IsValidTrackdir(front_td) || !HasTrackdir(GetTileTrackdirBits(front->tile, TransportType::Rail, 0), front_td) ||
			!HasReservedTracks(front->tile, TrackToTrackBits(TrackdirToTrack(front_td)))) return false;

	path.emplace_back(front->tile, front_td);
	btree::btree_set<std::pair<TileIndex, Track>> visited;
	CFollowTrackRail ft(v->owner, v->GetIndirectCompatibleRailTypes());
	for (const bool forwards : {true, false}) {
		TileIndex tile = front->tile;
		Trackdir td = forwards ? front_td : ReverseTrackdir(front_td);
		bool at_front = true;
		bool kept_crossing_exit = false;
		for (;;) {
			const Track track = TrackdirToTrack(td);
			if ((forwards || !at_front) && !visited.emplace(tile, track).second) return false;
			if (TracksOverlap(GetReservedTrackbits(tile) | TrackToTrackBits(track))) return false;
			for (const Train *part : VehiclesOnTile<VehicleType::Train>(tile)) {
				if (part->IsVirtualOrCarried() || IsTrainInUndergroundLayer(part)) continue;
				if (part->Primary() == v && (at_front || !forwards || kept_crossing_exit)) continue;
				if (sibling != nullptr && !forwards && !at_front && part->Primary() == sibling) continue;
				const bool uses_portal = IsRailTunnelBridgeTile(tile) && IsTrackAcrossTunnelBridge(tile, track);
				if ((part->track & TRACK_BIT_WORMHOLE) != TRACK_BIT_NONE ? uses_portal :
						IsRailDepotTile(tile) || TrackOverlapsTracks(part->track & TRACK_BIT_ALL, track)) return false;
			}
			if (forwards && !at_front) {
				const Trackdir opposing = ReverseTrackdir(td);
				if (HasOnewaySignalBlockingTrackdir(tile, td) ||
						(HasPbsSignalOnTrackdir(tile, td) && GetSignalStateByTrackdir(tile, td) == SignalState::Red) ||
						(HasPbsSignalOnTrackdir(tile, opposing) && GetSignalStateByTrackdir(tile, opposing) == SignalState::Green)) return false;
			}
			if (IsRailDepotTile(tile)) break;

			PBSTileInfo next;
			if (!FollowHoldReservationStep(ft, tile, td, next)) return false;
			bool crossing = IsRailTunnelBridgeTile(tile) && TrackdirEntersTunnelBridge(tile, td);
			if (crossing) {
				const TileIndex far = GetOtherTunnelBridgeEnd(tile);
				const bool simulated = IsTunnelBridgeWithSignalSimulation(tile) || IsTunnelBridgeWithSignalSimulation(far);
				if (!HoldCrossingIsClear(tile, far, at_front ? v : nullptr)) return false;
				if (!IsValidTrackdir(next.trackdir)) {
					/* Unlike an unsignalled crossing, a simulated entrance can
					 * own just its local bit, with no reservation at the far end. */
					if (!simulated || HasAcrossTunnelBridgeReservation(far) ||
							!(forwards ? IsTunnelBridgeSignalSimulationEntrance(tile) : IsTunnelBridgeSignalSimulationExit(tile))) return false;
					break;
				}
				if (next.tile != far || !TrackdirExitsTunnelBridge(far, next.trackdir)) return false;
				if (simulated) {
					const TileIndex entrance = forwards ? tile : far;
					const TileIndex exit = forwards ? far : tile;
					if (_settings_game.vehicle.train_braking_model != TBM_REALISTIC ||
							!IsTunnelBridgeSignalSimulationEntrance(entrance) || !IsTunnelBridgeSignalSimulationExit(exit) ||
							GetTunnelBridgeExitSignalState(exit) != SignalState::Green ||
							(IsTunnelBridgeSignalSimulationExit(entrance) && GetTunnelBridgeExitSignalState(entrance) == SignalState::Green)) return false;
				}
			}
			if (!IsValidTrackdir(next.trackdir)) break;
			if (forwards && !at_front && HasBlockSignalOnTrackdir(tile, td)) return false;

			/* A unique forward choice can still merge with another reserved
			 * approach. Require the exact same link when followed backwards. */
			PBSTileInfo previous;
			if (!FollowHoldReservationStep(ft, next.tile, ReverseTrackdir(next.trackdir), previous) ||
					previous.tile != tile || previous.trackdir != ReverseTrackdir(td)) return false;
			kept_crossing_exit = at_front && crossing;
			at_front = false;
			tile = next.tile;
			td = next.trackdir;
			if (forwards) path.emplace_back(tile, td);
		}
	}
	return true;
}

bool GetTrainHoldReservation(const Train *v, TrainHoldReservation &path)
{
	path.clear();
	if (ProveTrainHoldReservation(v, path)) return true;
	path.clear();
	return false;
}

bool TryReleaseTrainReservationForHold(const Train *v, const TrainHoldReservation *before_split, const Train *sibling)
{
	if (v->flags.Test(VehicleRailFlag::SameDirDecouplePending)) return false;
	TrainHoldReservation path;
	if (!ProveTrainHoldReservation(v, path, before_split != nullptr ? sibling : nullptr) ||
			(before_split != nullptr && path != *before_split)) return false;

	/* Leave the occupied origin, including both ends of a crossing it holds.
	 * An unoccupied crossing is released only after both ramps and the entire
	 * suffix were proven above. Use the native signal and redraw handling. */
	const auto [front_tile, front_td] = path.front();
	size_t index = 1;
	if (path.size() > 1 && IsRailTunnelBridgeTile(front_tile) && TrackdirEntersTunnelBridge(front_tile, front_td) &&
			path[1].first == GetOtherTunnelBridgeEnd(front_tile)) ++index;
	for (; index < path.size(); ++index) {
		const auto [tile, td] = path[index];
		if (IsRailTunnelBridgeTile(tile) && TrackdirEntersTunnelBridge(tile, td) && !IsTunnelBridgeWithSignalSimulation(tile)) {
			const bool cleared = TryClearUnsignalledRailTunnelBridgeReservation(tile);
			assert(cleared);
			++index;
			continue;
		}
		if (HasPbsSignalOnTrackdir(tile, td) && GetSignalType(tile, TrackdirToTrack(td)) == SignalType::Block) {
			UnreserveRailTrack(tile, TrackdirToTrack(td));
			AddSideToSignalBuffer(tile, TrackdirToExitdir(td), GetTileOwner(tile));
			UpdateSignalsInBuffer();
		} else {
			UnreserveRailTrackdir(tile, td);
		}
	}
	return true;
}

/** Recover an older split's already reserved exit only from a unique physical anchor. */
bool HasExclusiveSplitDepartureReservation(const Train *v, TileIndex exit_tile)
{
	TrainHoldReservation path;
	return GetTrainHoldReservation(v, path) && std::ranges::any_of(path, [&](const auto &step) { return step.first == exit_tile; });
}

CommandCost CheckTrainReservationPreventsTrackModification(TileIndex tile, Track track)
{
	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && !_settings_game.vehicle.track_edit_ignores_realistic_braking) {
		return CheckTrainReservationPreventsTrackModification(GetTrainForReservation(tile, track));
	}
	return CommandCost();
}

CommandCost CheckTrainReservationPreventsTrackModification(const Train *v)
{
	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && !_settings_game.vehicle.track_edit_ignores_realistic_braking &&
			v != nullptr && v->UsingRealisticBraking() && (v->cur_speed > 0 || !v->vehstatus.Any({VehState::Stopped, VehState::Crashed}))) {
		return CommandCost(STR_ERROR_CANNOT_MODIFY_TRACK_TRAIN_APPROACHING);
	}
	return CommandCost();
}

CommandCost CheckTrainInTunnelBridgePreventsTrackModification(TileIndex start, TileIndex end)
{
	if (_settings_game.vehicle.train_braking_model != TBM_REALISTIC || _settings_game.vehicle.track_edit_ignores_realistic_braking) return CommandCost();

	auto handler = [&](const Train *t) -> bool {
		if (IsTrainInUndergroundLayer(t)) return false;
		return CheckTrainReservationPreventsTrackModification(t->First()).Failed();
	};
	if (HasVehicleOnTile<VehicleType::Train>(start, handler) || HasVehicleOnTile<VehicleType::Train>(end, handler)) {
		return CommandCost(STR_ERROR_CANNOT_MODIFY_TRACK_TRAIN_APPROACHING);
	}
	return CommandCost();
}

/**
 * This is called to retrieve the previous signal, as required
 * This is not run all the time as it is somewhat expensive and most restrictions will not test for the previous signal
 */
TraceRestrictPreviousSignal VehiclePosTraceRestrictPreviousSignalCallback(const Train *v, const void *, TraceRestrictPBSEntrySignalAuxField mode)
{
	if (mode == TRPESAF_RES_END_TILE) return {};

	TileIndex tile;
	Trackdir  trackdir;
	const Train *moving_front = v->GetMovingFront();
	const auto claim = _underground_reservations.Claims().find(v->index);
	auto buried_signal = [&](auto first, auto end) -> TraceRestrictPreviousSignal {
		for (; first != end; ++first) {
			const auto rail = _buried_tracks.find({std::min(first->entry_level, first->exit_level), first->tile});
			if (rail != _buried_tracks.end() && HasBit(rail->second.signals, first->direction)) {
				return {first->tile, first->direction, rail->second.level};
			}
			if (IsBuriedPortalExit(*first)) break;
		}
		return {};
	};

	if (mode == TRPESAF_RES_END && v->lookahead != nullptr) {
		tile = v->lookahead->reservation_end_tile;
		trackdir = v->lookahead->reservation_end_trackdir;
	} else {
		if (IsTrainOnBuriedRail(moving_front)) {
			if (claim == _underground_reservations.Claims().end()) return {};
			const auto &path = claim->second;
			const auto end = path.route.begin() + path.end;
			const auto first = std::find_if(path.route.begin() + path.first, end, [&](const auto &piece) {
				return piece.MatchesPosition(TileVirtXY(moving_front->x_pos, moving_front->y_pos), moving_front->z_pos) &&
						piece.direction == moving_front->GetVehicleTrackdir();
			});
			if (first == end) return {};
			if (mode == TRPESAF_RES_END) {
				if (end == path.route.end() || IsBuriedPortalExit(*std::prev(end)) || !end->Continues(*std::prev(end))) return {};
				return buried_signal(end, std::next(end));
			}
			return buried_signal(first, end);
		}
		if (IsRailDepotTile(moving_front->tile)) {
			return {moving_front->tile};
		}
		if (moving_front->track & TRACK_BIT_WORMHOLE && IsTileType(moving_front->tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationExit(moving_front->tile) && IsTunnelBridgeEffectivelyPBS(moving_front->tile)) {
			return {moving_front->tile, GetTunnelBridgeExitTrackdir(moving_front->tile)};
		}
		tile = moving_front->tile;
		trackdir = moving_front->GetVehicleTrackdir();
	}

	// scan forwards from vehicle position, for the case that train is waiting at/approaching PBS signal

	CFollowTrackRail ft(v);

	if (!IsValidTile(tile) || !IsValidTrackdir(trackdir)) return {};
	for (;;) {
		if (HasSignalOnTrackdir(tile, trackdir)) {
			if (HasPbsSignalOnTrackdir(tile, trackdir)) {
				// found PBS signal
				return {tile, trackdir};
			} else {
				// wrong type of signal
				return {};
			}
		}

		if (IsTileType(tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationExit(tile) && IsTunnelBridgeEffectivelyPBS(tile) && TrackdirExitsTunnelBridge(tile, trackdir)) {
			return {tile, trackdir};
		}

		// advance to next tile
		if (!ft.Follow(tile, trackdir)) {
			// ran out of track
			if (claim == _underground_reservations.Claims().end()) return {};
			const auto mouth = GetUndergroundApproach(tile, trackdir);
			if (mouth == INVALID_TILE) return {};
			const auto &path = claim->second;
			const auto end = path.route.begin() + path.end;
			const auto entry = std::find_if(path.route.begin() + path.first, end, [&](const auto &piece) {
				return piece.tile == mouth && IsBuriedPortal(piece) && TrackdirToExitdir(piece.direction) == TrackdirToExitdir(trackdir);
			});
			return buried_signal(entry, end);
		}

		if (KillFirstBit(ft.new_td_bits) != TRACKDIR_BIT_NONE) {
			// reached a junction tile
			return {};
		}

		tile = ft.new_tile;
		trackdir = FindFirstTrackdir(ft.new_td_bits);
	}
}

/**
 * Test whether a train's reservation passes through a given tile and, optionally, track.
 */
bool TrainReservationPassesThroughTile(const Train *v, TileIndex search_tile, Track search_track)
{
	bool found = false;
	const Train *moving_front = v->GetMovingFront();
	FollowReservationEnumerate(v, v->owner, v->GetIndirectCompatibleRailTypes(), moving_front->tile, moving_front->GetVehicleTrackdir(), FRF_NONE, [&](TileIndex tile, Trackdir trackdir) -> bool {
		if (tile == search_tile && (search_track == INVALID_TRACK || TrackdirToTrack(trackdir) == search_track)) {
			found = true;
			return true;
		}
		return false;
	});
	return found;
}

/** Test an exact directed point on the continuous reservation ahead of the train. */
bool TrainReservationPassesThroughTrackdir(const Train *v, TileIndex search_tile, Trackdir search_trackdir)
{
	if (v == nullptr || !IsValidTile(search_tile) || !IsValidTrackdir(search_trackdir)) return false;
	bool found = false;
	const Train *moving_front = v->GetMovingFront();
	FollowReservationEnumerate(v, v->owner, v->GetIndirectCompatibleRailTypes(), moving_front->tile, moving_front->GetVehicleTrackdir(), FRF_NONE, [&](TileIndex tile, Trackdir trackdir) -> bool {
		if (tile != search_tile || trackdir != search_trackdir) return false;
		found = true;
		return true;
	});
	return found;
}

bool BuriedExitReservationPassesThroughTrackdir(const Train *v, TileIndex search_tile, Trackdir search_trackdir, TileIndex outlet)
{
	if (v == nullptr || !IsValidTile(search_tile) || !IsValidTrackdir(search_trackdir)) return false;
	const auto claim = _underground_reservations.Claims().find(v->index);
	if (claim == _underground_reservations.Claims().end() || claim->second.joined_exit == INVALID_TILE) return false;
	const auto &path = claim->second;
	const auto reserved = std::span(path.route).subspan(path.first, path.end - path.first);
	/* YAPF can book both sides while the front is still on the surface.
	 * The committed outlet is valid for the lifetime of the buried claim. */
	for (auto exit = reserved.begin(); exit != reserved.end(); ++exit) {
		if (outlet != INVALID_TILE && exit->tile != outlet) continue;
		if (!path.HasJoinedExit(exit->tile) || !IsBuriedPortalExit(*exit)) continue;
		const auto next = std::next(exit);
		const bool connects_portals = next != reserved.end() && IsBuriedPortal(*next) && !IsBuriedPortalExit(*next);
		if (!connects_portals && (!v->lookahead || exit->tile != path.joined_exit)) continue;
		CFollowTrackRail follower(v);
		if (!follower.FollowFromUndergroundExit(exit->tile, TrackdirToExitdir(exit->direction))) continue;
		const auto start = follower.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(follower.new_tile));
		if (!HasExactlyOneBit(start)) continue;
		bool found = false, reached_end = false;
		FollowReservationEnumerate(nullptr, v->owner, v->GetIndirectCompatibleRailTypes(), follower.new_tile, FindFirstTrackdir(start), FRF_NONE,
				[&](TileIndex tile, Trackdir td) {
					found |= tile == search_tile && td == search_trackdir;
					reached_end = connects_portals ?
							TrackdirToExitdir(td) == TrackdirToExitdir(next->direction) && GetUndergroundApproach(tile, td) == next->tile :
							tile == v->lookahead->reservation_end_tile && td == v->lookahead->reservation_end_trackdir;
					return reached_end;
				});
		if (found && reached_end) return true;
	}
	return false;
}

/** Follow a committed outlet and all subsequent bookings belonging to this train. */
bool BuriedReservationReachesLookAhead(const Train *v, TileIndex outlet)
{
	const auto *ahead = v->lookahead.get();
	if (ahead == nullptr || !IsValidTrackdir(ahead->reservation_end_trackdir)) return false;
	const auto claim = _underground_reservations.Claims().find(v->index);
	if (claim == _underground_reservations.Claims().end() || !claim->second.HasJoinedExit(outlet)) return false;
	const auto &path = claim->second;
	const auto reserved = std::span(path.route).subspan(path.first, path.end - path.first);
	const auto exit = std::ranges::find_if(reserved, [outlet](const auto &step) {
		return step.tile == outlet && IsBuriedPortalExit(step);
	});
	if (exit == reserved.end()) return false;

	CFollowTrackRail ft(v);
	if (!ft.FollowFromUndergroundExit(outlet, TrackdirToExitdir(exit->direction))) return false;
	const auto start = ft.new_td_bits & TrackBitsToTrackdirBits(GetReservedTrackbits(ft.new_tile));
	if (!HasExactlyOneBit(start) || IsForeignReservedPortalApproach(v, ft)) return false;
	const auto td = FindFirstTrackdir(start);
	if (HasOnewaySignalBlockingTrackdir(ft.new_tile, td)) return false;

	bool reached = false;
	FollowReservationEnumerate(v, v->owner, v->GetIndirectCompatibleRailTypes(), ft.new_tile, td, FRF_PROVE_CONTIGUOUS,
			[&](TileIndex tile, Trackdir direction) {
				reached = tile == ahead->reservation_end_tile && direction == ahead->reservation_end_trackdir;
				return reached || HasBlockSignalOnTrackdir(tile, direction);
			});
	return reached;
}

bool GetTrainReservationPathTo(const Train *v, TileIndex tile, Trackdir td, size_t max_steps,
		std::vector<std::pair<TileIndex, Trackdir>> &path, bool from_native_tunnel_exit)
{
	path.clear();
	if (v == nullptr || !IsValidTile(tile) || !IsValidTrackdir(td) || max_steps == 0) return false;
	bool found = false;
	const Train *front = v->GetMovingFront();
	TileIndex start_tile = front->tile;
	Trackdir start_td = front->GetVehicleTrackdir();
	if (from_native_tunnel_exit) {
		if (!IsValidTile(start_tile) || !IsValidTrackdir(start_td) || !IsRailTunnelBridgeTile(start_tile) ||
				!IsTunnel(start_tile) || !IsTrainInsideRailTunnel(front) || IsTrainOnBuriedRail(front) ||
				!TrackdirEntersTunnelBridge(start_tile, start_td)) return false;
		start_tile = GetOtherTunnelEnd(start_tile);
		start_td = GetTunnelBridgeExitTrackdir(start_tile);
		const Track track = TrackdirToTrack(start_td);
		if (!HasReservedTracks(start_tile, TrackToTrackBits(track)) || GetTrainForReservation(start_tile, track) != v->Primary()) return false;
	}
	FollowReservationEnumerate(v, v->owner, v->GetIndirectCompatibleRailTypes(), start_tile, start_td, FRF_NONE, [&](TileIndex here, Trackdir direction) {
		if (path.size() == max_steps) return true;
		path.emplace_back(here, direction);
		found = here == tile && direction == td;
		return found;
	});
	if (!found) path.clear();
	return found;
}

bool GetTrainReservationPathTo(const Train *v, TileIndex tile, Trackdir td, size_t max_steps,
		std::vector<std::pair<TileIndex, Trackdir>> &path)
{
	return GetTrainReservationPathTo(v, tile, td, max_steps, path, false);
}

/**
 * Determine whether a certain track on a tile is a safe position to end a path.
 *
 * @param v the vehicle to test for
 * @param tile The tile
 * @param trackdir The trackdir to test
 * @param include_line_end Should end-of-line tiles be considered safe?
 * @param forbid_90deg Don't allow trains to make 90 degree turns
 * @return True if it is a safe position
 */
/**
 * Check whether a vehicle of the couple partner of \a v stands on \a tile.
 * Only meaningful for trains with a goto-couple order and a claimed target.
 */
bool IsCouplePartnerVehicleTile(const Train *v, TileIndex tile, Track track)
{
	if (!v->current_order.IsType(OT_GOTO_COUPLE)) return false;
	const Train *tgt = Train::GetIfValid(v->Primary()->couple_target);
	if (tgt == nullptr) return false;
	const Train *partner = tgt->Primary();
	for (const Train *u : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (IsTrainInUndergroundLayer(u)) continue;
		if (u->Primary() == partner && (track == INVALID_TRACK || HasBit(u->track, track))) return true;
	}
	return false;
}

/**
 * Check whether a vehicle that is neither \a v's own consist nor its claimed
 * couple partner stands on \a tile. On plain rail, a request for a particular
 * track can pass a train on the disjoint parallel track of the same tile.
 * Whole-platform checks and vehicles without ordinary track geometry still
 * protect the whole tile.
 */
bool HasForeignConsistOnTile(const Train *v, TileIndex tile, Track track)
{
	const Train *mover = v->Primary();
	const Train *partner = nullptr;
	if (v->current_order.IsType(OT_GOTO_COUPLE)) {
		const Train *tgt = Train::GetIfValid(mover->couple_target);
		if (tgt != nullptr) partner = tgt->Primary();
	}
	for (const Train *u : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (IsTrainInUndergroundLayer(u)) continue;
		const Train *up = u->Primary();
		if (up == mover || up == partner) continue;
		if (!OccupiesRequestedTrack(u, tile, track)) continue;
		return true;
	}
	return false;
}

/**
 * Check whether the continuous station platform strip containing \a tile
 * also holds a vehicle of \a partner. Two parallel platforms of the same
 * station are separate strips: walking along the track axis from \a tile
 * can never reach a different platform, unlike a mere compatibility check
 * (which only compares station, axis and direction).
 */
static bool CouplePlatformStripHasPartner(const Train *partner, TileIndex tile, Track track)
{
	const RailPlatformPosition origin{tile, TrackToTrackdir(track)};
	if (!origin.IsPlatform()) return false;
	for (auto direction : {origin, origin.Reverse()}) {
		for (auto p = direction; p.IsContinuationOf(direction); p = p.Next()) {
			for (const Train *u : VehiclesOnTile<VehicleType::Train>(p.tile)) {
				if (IsTrainInUndergroundLayer(u)) continue;
				if (u->Primary() == partner && HasBit(u->track, p.GetTrack())) return true;
			}
		}
	}
	return false;
}

bool IsCouplePartnerTile(const Train *v, TileIndex tile, Track track)
{
	if (IsCouplePartnerVehicleTile(v, tile, track)) return true;
	if (!v->current_order.IsType(OT_GOTO_COUPLE) || !IsRailStationTile(tile)) return false;
	const Train *tgt = Train::GetIfValid(v->Primary()->couple_target);
	if (tgt == nullptr) return false;
	if (track != INVALID_TRACK) return CouplePlatformStripHasPartner(tgt->Primary(), tile, track);
	for (Track platform : SetTrackBitIterator(GetRailStationPlatformBits(tile))) {
		if (CouplePlatformStripHasPartner(tgt->Primary(), tile, platform)) return true;
	}
	return false;
}

/** Tile budget for the couple approach walk. */
static constexpr uint COUPLE_APPROACH_BUDGET = 2048;

enum class CoupleApproachOutcome {
	Unreachable,     ///< the partner could not be reached at all
	Reached,         ///< the route to the partner holds nothing but the partner and ourselves
	Blocked,         ///< a foreign consist stands on the route to the partner
};

/**
 * Walk from the approaching consist towards \a tgt and report whether it is reached with nothing
 * but ourselves in between (see #IsCoupleApproachPathClearTo).
 *
 * The train would drive the shortest route the track layout offers to the partner. Every other
 * consist standing on that route -- on the track the train travels, before the partner itself --
 * is in the way, and the couple has to wait for it to move instead of driving around it. A detour
 * the layout forces (a loop, or a station platform only reachable from its far end) is fine: it is
 * simply the shortest route that exists, and it is the foreign consists met *on* it that block.
 *
 * The route is measured in moves and every other consist is passed through, so the search finds
 * the route the train would naturally drive even when a foreign consist stands on it (that is what
 * is then reported). A clean and a blocked state of the same tile are kept apart so a clean route
 * is never discarded in favour of a blocked one.
 *
 * @param v the approaching consist with a goto-couple order.
 * @param tgt the claimed partner.
 */
static CoupleApproachOutcome CoupleApproachSearch(const Train *v, const Train *tgt)
{
	const Train *partner = tgt->Primary();
	const Train *mover = v->Primary();
	const Train *moving_front = mover->GetMovingFront();
	const Train *moving_back = mover->GetMovingBack();

	auto partner_on = [&](TileIndex t) {
		for (const Train *u : VehiclesOnTile<VehicleType::Train>(t)) {
			if (IsTrainInUndergroundLayer(u)) continue;
			if (u->Primary() == partner) return true;
		}
		return false;
	};
	auto foreign_on = [&](TileIndex t, TrackBits mover_track) {
		/* Trains standing in the same depot tile hold the very same
		 * TRACK_BIT_DEPOT bit: they are parked side by side inside the shed,
		 * not on a track we have to drive along. Treating them as blocking
		 * made a consist leaving a depot that also holds another train unable
		 * to find any couple partner at all -- the approach was reported as
		 * blocked before the search ever left the depot. They only compete for
		 * the depot exit, which the ordinary departure logic handles. */
		if (IsRailDepotTile(t)) return false;
		for (const Train *u : VehiclesOnTile<VehicleType::Train>(t)) {
			if (IsTrainInUndergroundLayer(u)) continue;
			const Train *up = u->Primary();
			if (up == partner || up == mover) continue;
			/* Only a foreign consist occupying the track bit we travel blocks;
			 * one on a different track sharing the same tile does not. */
			if ((u->track & mover_track) != TRACK_BIT_NONE) return true;
		}
		return false;
	};

	/* Already touching the partner: that contact is the whole point of the order. */
	if (partner_on(moving_front->tile) || partner_on(moving_back->tile)) {
		return CoupleApproachOutcome::Reached;
	}

	/* Anything else sharing one of our tiles is already in the way. */
	if (foreign_on(moving_front->tile, moving_front->track) || foreign_on(moving_back->tile, moving_back->track)) {
		return CoupleApproachOutcome::Blocked;
	}

	/* The way between us and the partner, walked from both ends of the consist: a couple is
	 * very often made by reversing into the partner, and a walk from the leading vehicle alone
	 * never looks that way. */
	Trackdir front_td = moving_front->GetVehicleTrackdir();
	Trackdir back_td = moving_back->GetVehicleTrackdir();
	if (back_td != INVALID_TRACKDIR) back_td = ReverseTrackdir(back_td);
	if (front_td == INVALID_TRACKDIR && back_td == INVALID_TRACKDIR) {
		return CoupleApproachOutcome::Unreachable;
	}

	struct CoupleWalkNode {
		TileIndex tile;
		Trackdir td;
		uint cost;         ///< moves taken to reach this step
		bool met_foreign;  ///< a foreign consist was passed on the way here
	};

	auto visit_key = [](TileIndex t, Trackdir td) {
		return ((uint64_t)t.base() << 8) | (uint8_t)td;
	};
	auto node_greater = [](const CoupleWalkNode &a, const CoupleWalkNode &b) {
		if (a.cost != b.cost) return a.cost > b.cost;
		return a.met_foreign > b.met_foreign;      // a clean route is explored before a blocked one
	};
	std::priority_queue<CoupleWalkNode, std::vector<CoupleWalkNode>, decltype(node_greater)> todo(node_greater);
	btree::btree_map<uint64_t, uint> best;
	auto relax = [&](TileIndex t, Trackdir td, uint cost, bool met_foreign) {
		/* The clean and the blocked state of a tile are distinct nodes. */
		uint64_t key = visit_key(t, td) * 2 + (met_foreign ? 1 : 0);
		auto it = best.find(key);
		if (it != best.end()) {
			if (it->second <= cost) return;
		} else if (best.size() >= COUPLE_APPROACH_BUDGET) {
			return;
		}
		best[key] = cost;
		todo.push({t, td, cost, met_foreign});
	};
	relax(moving_front->tile, front_td, 0, false);
	relax(moving_back->tile, back_td, 0, false);

	CFollowTrackRail ft(v, v->GetIndirectCompatibleRailTypes());
	while (!todo.empty()) {
		CoupleWalkNode n = todo.top();
		todo.pop();

		if (!ft.Follow(n.tile, n.td)) continue;
		if (!IsValidTile(ft.new_tile) || IsRailDepotTile(ft.new_tile)) continue;

		/* The follower jumps whole station platforms in one step and lands past them, so a
		 * partner standing on one is stepped over and never seen. Look at every tile the step
		 * covered, from the first skipped one up to where it landed. A tunnel or bridge
		 * interior is jumped the same way, but those tiles are virtual for the crossing and
		 * are not travelled: a station lying under a bridge or above a tunnel keeps its own
		 * vehicles there, so only the far end of the crossing may be scanned. */
		TileIndexDiff step = TileOffsByDiagDir(ft.exitdir);
		TrackBits mover_track = TrackToTrackBits(TrackdirToTrack(n.td));

		/* Travel direction of this step, used to order vehicles along the track
		 * when several consists share a tile. */
		const int dir_x = static_cast<int>(TileX(ft.new_tile)) - static_cast<int>(TileX(n.tile));
		const int dir_y = static_cast<int>(TileY(ft.new_tile)) - static_cast<int>(TileY(n.tile));
		auto along = [dir_x, dir_y](const Train *u) {
			return static_cast<int64_t>(u->x_pos) * dir_x + static_cast<int64_t>(u->y_pos) * dir_y;
		};

		bool saw_foreign = false;
		bool reached = false;
		const bool diagonal_platform = IsDiagonalRailStationTile(ft.new_tile);
		RailPlatformPosition pos{ft.new_tile, FindFirstTrackdir(ft.new_td_bits)};
		if (diagonal_platform) {
			pos = pos.Reverse();
			for (int i = 0; i < ft.tiles_skipped; ++i) pos = pos.Next();
			pos = pos.Reverse();
		}
		const uint scan_start = (ft.is_bridge || ft.is_tunnel) ? ft.tiles_skipped + 1 : 1;
		for (uint i = scan_start; i <= ft.tiles_skipped + 1; i++) {
			TileIndex t = ft.new_tile - step * (ft.tiles_skipped + 1 - i);
			if (diagonal_platform) {
				t = pos.tile;
				mover_track = TrackToTrackBits(pos.GetTrack());
				pos = pos.Next();
			}
			if (!IsValidTile(t) || t == n.tile) continue;
			/* The contact happens where the partner is met; tiles past it are not travelled. */
			if (partner_on(t)) {
				/* Vehicles of several consists can share the partner's tile when their
				 * ends meet (queued trains, short vehicles). Only a foreign vehicle
				 * lying between us and the partner's contact end is in the way: one
				 * beyond the contact end is behind the partner, and the couple is
				 * made past it, not through it. Compare along-track positions
				 * instead of treating every foreign vehicle on the tile as blocking. */
				int64_t contact = 0;
				bool have_contact = false;
				for (const Train *u : VehiclesOnTile<VehicleType::Train>(t)) {
					if (IsTrainInUndergroundLayer(u)) continue;
					if (u->Primary() != partner || (u->track & mover_track) == TRACK_BIT_NONE) continue;
					const int64_t pos = along(u);
					if (!have_contact || pos < contact) {
						contact = pos;
						have_contact = true;
					}
				}
				if (!have_contact) {
					if (diagonal_platform) {
						if (foreign_on(t, mover_track)) saw_foreign = true;
						continue;
					}
					/* Partner shares the tile but not our track: keep the old
					 * conservative rule. */
					if (foreign_on(t, mover_track)) saw_foreign = true;
				} else {
					for (const Train *u : VehiclesOnTile<VehicleType::Train>(t)) {
						if (IsTrainInUndergroundLayer(u)) continue;
						const Train *up = u->Primary();
						if (up == partner || up == mover) continue;
						if ((u->track & mover_track) == TRACK_BIT_NONE) continue;
						if (along(u) < contact) saw_foreign = true;
					}
				}
				reached = true;
				break;
			}
			if (foreign_on(t, mover_track)) saw_foreign = true;
		}
		if (reached) {
			/* This is the first (shortest) route to the partner. A foreign consist met on the way
			 * is in the way even though the route got past it. */
			return (n.met_foreign || saw_foreign) ? CoupleApproachOutcome::Blocked : CoupleApproachOutcome::Reached;
		}
		const bool met_foreign = n.met_foreign || saw_foreign;

		TrackdirBits tdb = ft.new_td_bits;
		for (Trackdir ntd : SetTrackdirBitIterator(tdb)) {
			relax(ft.new_tile, ntd, n.cost + 1, met_foreign);
		}
	}

	return CoupleApproachOutcome::Unreachable;
}

/**
 * Check whether the way from the approaching consist to the claimed couple partner is free of
 * other consists, that is, whether nothing but the partner and ourselves stands on it.
 *
 * The shortest route the track layout offers to the partner is walked and the first consist met on
 * it decides: the partner means the approach is clear, any other consist means it is blocked and
 * the couple has to wait for that consist to move instead of driving around it. A detour the layout
 * forces (a loop, or a platform only reachable from its far end) is that shortest route and thus
 * accepted; only consists standing *on* it block.
 *
 * @param v the approaching consist with a goto-couple order.
 * @param tgt the claimed partner.
 * @return true iff the partner can be approached without a foreign consist in the way.
 */
bool IsCoupleApproachPathClearTo(const Train *v, const Train *tgt)
{
	if (tgt == nullptr) return false;

	return CoupleApproachSearch(v, tgt) == CoupleApproachOutcome::Reached;
}

bool IsCoupleApproachPathClear(const Train *v)
{
	return IsCoupleApproachPathClearTo(v, Train::GetIfValid(v->Primary()->couple_target));
}

/** At a layered outlet the first surface signal can protect the mouth itself. */
static bool FollowWaitingPosition(CFollowTrackRail &ft, TileIndex tile, Trackdir td)
{
	if (IsTileType(tile, TileType::Object) && _unfinished_portals.contains(tile)) {
		const auto outward = ReverseDiagDir(GetInclinedSlopeDirection(GetTileSlope(tile)));
		return td == DiagDirToDiagTrackdir(outward) && ft.FollowFromUndergroundExit(tile, outward);
	}
	return ft.Follow(tile, td);
}

/** A native entrance-end action remains attached to its physical head.
 * An approach with an already booked underground continuation is not an
 * endpoint for that head. */
static PBSWaitingPositionRestrictedSignalState GetLegacyEntranceEnd(const Train *v, TileIndex approach, Trackdir td)
{
	const auto mouth = GetUndergroundApproach(approach, td);
	if (mouth == INVALID_TILE) return {};
	const auto level = static_cast<int16_t>(GetTileZ(mouth));
	const auto rail = _buried_tracks.find({level, mouth});
	if (rail == _buried_tracks.end() || GetBuriedLegacySignal({mouth, td, level, level}) != BuriedLegacySignal::EntranceEnd ||
			!CanUseUndergroundEntrance(v, mouth)) return {};
	const auto *program = GetBuriedSignalProgram(rail->second, TrackdirToTrack(td));
	if (program == nullptr) return {};
	const auto claim = _underground_reservations.Claims().find(v->Primary()->index);
	if (claim != _underground_reservations.Claims().end()) {
		const auto &path = claim->second;
		const auto booked = std::span(path.route).subspan(path.first, path.end - path.first);
		if (std::ranges::any_of(booked, [&](const auto &piece) {
			return piece.tile == mouth && piece.direction == td && piece.entry_level == level && IsBuriedPortal(piece);
		})) return {};
	}
	PBSWaitingPositionRestrictedSignalState endpoint;
	endpoint.prog = program;
	endpoint.tile = mouth;
	endpoint.trackdir = td;
	endpoint.buried_level = level;
	return endpoint;
}

bool IsRailDepotImpassableForTrain(const Train *v, TileIndex tile)
{
	if (!_settings_game.vehicle.train_no_depot_temporary_stop || !IsRailDepotTile(tile) || v == nullptr) return false;
	const Train *consist = v->Primary();
	return !(consist->current_order.IsType(OT_GOTO_DEPOT) &&
			(consist->dest_tile == tile ||
			 (consist->current_order.GetDepotActionType() & ODATFB_NEAREST_DEPOT) != 0));
}

bool IsSafeWaitingPosition(const Train *v, TileIndex tile, Trackdir trackdir, bool include_line_end, bool forbid_90deg)
{
	if (HasBridgeSignalOnTrackdir(tile, trackdir)) return true;
	if (IsRailDepotTile(tile)) return !IsRailDepotImpassableForTrain(v, tile);

	/* A train going to couple may stop on its partner's platform: the tile
	 * holding the partner, a tile of the same continuous platform strip, or
	 * the tile directly in front of the partner. The contact happens en
	 * route. */
	if (v->current_order.IsType(OT_GOTO_COUPLE)) {
		const Train *tgt = Train::GetIfValid(v->Primary()->couple_target);
		if (tgt != nullptr) {
			const Train *partner = tgt->Primary();
			bool found = IsRailStationTile(tile) && CouplePlatformStripHasPartner(partner, tile, TrackdirToTrack(trackdir));
			if (!found) {
				CFollowTrackRail cft(v, v->GetIndirectCompatibleRailTypes());
				if (cft.Follow(tile, trackdir)) {
					for (const Train *u : VehiclesOnTile<VehicleType::Train>(cft.new_tile)) {
						if (IsTrainInUndergroundLayer(u)) continue;
						if (u->Primary() == partner && (!IsDiagonalRailStationTile(cft.new_tile) || (u->track & TrackdirBitsToTrackBits(cft.new_td_bits)) != 0)) found = true;
					}
				}
			}
			if (found) return true;
		}
	}

	/* For non-pbs signals, stop on the signal tile. */
	if (HasBlockSignalOnTrackdir(tile, trackdir)) return true;

	if (IsTunnelBridgeSignalSimulationEntranceTile(tile) && IsTrackAcrossTunnelBridge(tile, TrackdirToTrack(trackdir))) {
		return true;
	}

	/* Check next tile. For performance reasons, we check for 90 degree turns ourself. */
	CFollowTrackRail ft(v, v->GetIndirectCompatibleRailTypes());

	/* End of track? */
	if (!FollowWaitingPosition(ft, tile, trackdir)) {
		const auto legacy_end = GetLegacyEntranceEnd(v, tile, trackdir);
		if (legacy_end.prog != nullptr) return legacy_end.IsEndRuleSatisfied(v);
		if (v->current_order.IsType(OT_GOTO_STATION) || v->current_order.IsType(OT_GOTO_WAYPOINT)) {
			const auto mouth = GetUndergroundApproach(tile, trackdir);
			if (mouth != INVALID_TILE && CanUseUndergroundEntrance(v, mouth)) {
				const auto claim = _underground_reservations.Claims().find(v->Primary()->index);
				/* While extending from this directed, booked approach the
				 * entrance itself cannot satisfy the request for a new safe
				 * stopping point. Keep the current block until the following
				 * underground and surface pieces have actually been booked. */
				if (claim != _underground_reservations.Claims().end() &&
						!(v->lookahead && v->lookahead->reservation_end_tile == tile &&
						v->lookahead->reservation_end_trackdir == trackdir)) return include_line_end;
				/* A depot departure chooses its underground route at the mouth. */
				if (claim == _underground_reservations.Claims().end() &&
						v->GetMovingFront()->track == TRACK_BIT_DEPOT) return include_line_end;
				/* A through mouth is not a dead end. A train waiting with its
				 * nose here would block another train's exit from the tunnel. */
				if (!FindUndergroundConnections(mouth).exits.empty()) return false;
			}
		}
		/* Last tile of a terminus station is a safe position. */
		if (include_line_end) return true;
	}

	/* Treat an impassable depot ahead as end of line so PBS reservations stop
	 * before entering the depot tile. */
	if (IsRailDepotImpassableForTrain(v, ft.new_tile)) return include_line_end;

	/* Check for reachable tracks. */
	if (ft.tiles_skipped == 0 && Rail90DegTurnDisallowedTilesFromTrackdir(ft.old_tile, ft.new_tile, ft.old_td, forbid_90deg)) ft.new_td_bits &= ~TrackdirCrossesTrackdirs(trackdir);
	if (ft.new_td_bits == TRACKDIR_BIT_NONE) return include_line_end;

	if (ft.new_td_bits != TRACKDIR_BIT_NONE && KillFirstBit(ft.new_td_bits) == TRACKDIR_BIT_NONE) {
		Trackdir td = FindFirstTrackdir(ft.new_td_bits);
		if (ft.is_bridge_junction && HasBridgeSignal(ft.new_tile)) {
			if (HasBridgeSignalOnTrackdir(ft.new_tile, td)) return true;
			if (HasBridgeOnewaySignalBlockingTrackdir(ft.new_tile, td)) return include_line_end;
			return false;
		}
		/* PBS signal on next trackdir? Conditionally safe position. */
		if (HasPbsSignalOnTrackdir(ft.new_tile, td)) {
			const Track track = TrackdirToTrack(td);
			if (GetSignalType(ft.new_tile, track) == SignalType::NoEntry) return include_line_end;
			if (GetSignalAlwaysReserveThrough(ft.new_tile, track)) return false;
			if (GetSignalSpecialPropagationFlag(ft.new_tile, track)) {
				const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(ft.new_tile, track);
				if (prog != nullptr && prog->actions_used_flags & TRPAUF_RESERVE_THROUGH) {
					TraceRestrictProgramResult out;
					prog->Execute(v, TraceRestrictProgramInput(ft.new_tile, td, &VehiclePosTraceRestrictPreviousSignalCallback, nullptr), out);
					if (out.flags & TRPRF_RESERVE_THROUGH) {
						return false;
					}
				}
			}
			return true;
		}
		/* One-way PBS signal against us? Safe if end-of-line is allowed. */
		if (HasSignalOnTrackdir(ft.new_tile, ReverseTrackdir(td)) &&
				GetSignalType(ft.new_tile, TrackdirToTrack(td)) == SignalType::PathOneWay) {
			return include_line_end;
		}
		if (IsRailTunnelBridgeTile(ft.new_tile) &&
				IsTrackAcrossTunnelBridge(ft.new_tile, TrackdirToTrack(td)) &&
				IsTunnelBridgeSignalSimulationExitOnly(ft.new_tile) && IsTunnelBridgeEffectivelyPBS(ft.new_tile)) {
			return include_line_end;
		}
	}

	return false;
}

static TraceRestrictProgramInput MakeWaitingPositionInput(const PBSWaitingPositionRestrictedSignalState &position)
{
	TraceRestrictProgramInput input(position.tile, position.trackdir, &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
	input.buried_signal_level = position.buried_level;
	if (position.buried_level != INT16_MIN) {
		input.buried_signal_owner = static_cast<Owner>(_buried_tracks.at({position.buried_level, position.tile}).owner);
	}
	return input;
}

void PBSWaitingPositionRestrictedSignalState::TraceRestrictExecuteResEndSlotIntl(const Train *v)
{
	TraceRestrictProgramActionsUsedFlags actions_used_flags = TRPAUF_PBS_RES_END_SLOT;
	const bool tb_entrance_slots = _settings_game.vehicle.train_braking_model == TBM_REALISTIC &&
			(this->buried_level != INT16_MIN || IsTunnelBridgeSignalSimulationEntranceTile(this->tile));
	if (tb_entrance_slots) actions_used_flags |= TRPAUF_SLOT_ACQUIRE;

	if (prog->actions_used_flags & actions_used_flags) {
		TraceRestrictProgramResult out;
		auto input = MakeWaitingPositionInput(*this);
		const bool staged = !TraceRestrictSlotTemporaryState::GetChangeStack().empty();
		input.permitted_slot_operations = staged ? TRPISP_PBS_RES_END_TEMP : TRPISP_PBS_RES_END_ACQUIRE;
		if (tb_entrance_slots) input.permitted_slot_operations |= staged ? TRPISP_ACQUIRE_TEMP_STATE : TRPISP_ACQUIRE;
		prog->Execute(v, input, out);
	}
}

bool PBSWaitingPositionRestrictedSignalState::TryAcquireBridgeLane(const Train *v) const
{
	return this->bridge_lane_entrance == INVALID_TILE ||
			CheckAutoYieldBridgeLane(v, this->bridge_lane_entrance, this->bridge_lane_direction, true);
}

bool PBSWaitingPositionRestrictedSignalState::IsEndRuleSatisfied(const Train *v) const
{
	if (this->prog == nullptr || !(this->prog->actions_used_flags & TRPAUF_PBS_RES_END_WAIT)) return true;
	auto input = MakeWaitingPositionInput(*this);
	input.permitted_slot_operations = TRPISP_PBS_RES_END_ACQ_DRY;
	TraceRestrictProgramResult result;
	this->prog->Execute(v, input, result);
	return !(result.flags & TRPRF_PBS_RES_END_WAIT);
}

bool IsWaitingPositionFreeTraceRestrictExecute(const TraceRestrictProgram *prog, const Train *v, TileIndex tile, Trackdir trackdir)
{
	PBSWaitingPositionRestrictedSignalState endpoint;
	endpoint.prog = prog;
	endpoint.tile = tile;
	endpoint.trackdir = trackdir;
	return endpoint.IsEndRuleSatisfied(v);
}

/** A short, unbranched station throat cannot store an arriving train clear of
 * the points while another consist occupies its destination platform. */
static bool HasOccupiedPlatformBeyondShortPortal(const Train *v, TileIndex tile, Trackdir td)
{
	if (!v->current_order.IsType(OT_GOTO_STATION)) return false;
	const TileIndex entrance = GetUndergroundApproach(tile, td);
	if (entrance == INVALID_TILE) return false;
	const auto station = v->current_order.GetDestination().ToStationID();
	const TileIndex nearest = CalcClosestStationTile(station, entrance, StationType::Rail);
	const uint length = v->gcache.cached_total_length;
	if (nearest == INVALID_TILE || DistanceManhattan(entrance, nearest) * (TILE_SIZE / 2) >= length) return false;

	const auto network = FindUndergroundConnections(entrance);
	if (network.has_junction || network.exits.size() != 1) return false;
	const auto [exit, distance] = *network.exits.begin();
	const auto outward = ReverseDiagDir(GetInclinedSlopeDirection(GetTileSlope(exit)));
	/* Limit this check to straight passages. The distance returned by the
	 * connectivity search counts internal rail pieces and the exit. */
	if (TrackdirToExitdir(td) != outward || distance != DistanceManhattan(entrance, exit)) return false;
	uint used = (distance + 1) * TILE_SIZE;
	CFollowTrackRail follower(v);
	if (!follower.FollowFromUndergroundExit(exit, outward)) return false;
	while (used < length && HasExactlyOneBit(follower.new_td_bits)) {
		const Trackdir next = FindFirstTrackdir(follower.new_td_bits);
		TileIndex pos = follower.new_tile;
		if (IsRailStationTile(pos) && GetStationIndex(pos) == station) {
			const auto step = TileOffsByDiagDir(ReverseDiagDir(TrackdirToExitdir(next)));
			/* Follow() skips to the last platform tile, but immediately after
			 * the portal the follower is still on the first platform tile. */
			pos += step * follower.tiles_skipped;
			const TileIndex first = pos;
			do {
				if (HasForeignConsistOnTile(v, pos, TrackdirToTrack(next))) return true;
				pos -= step;
			} while (IsCompatibleTrainStationTile(pos, first));
			return false;
		}
		if (!IsPlainRailTile(pos)) return false;
		used += IsDiagonalTrackdir(next) ? TILE_SIZE : TILE_SIZE / 2;
		if (!follower.Follow(pos, next)) return false;
	}
	return false;
}

/** Would a departing consist waiting behind an occupied simulated block
 * leave its tail on the approach points? */
static bool WouldFoulPointsAtOccupiedEntrance(const Train *v, TileIndex entrance, Trackdir td)
{
	if (!TrackdirEntersTunnelBridge(entrance, td) || !IsRailStationTile(v->GetMovingFront()->tile)) return false;
	const int gap = GetAvailableFreeTilesInSignalledTunnelBridge(entrance, GetOtherTunnelBridgeEnd(entrance), entrance);
	if (gap == INT_MAX) return false;
	const int spacing = GetTunnelBridgeSignalSimulationSpacing(entrance);
	/* Only complete simulated blocks ahead of the entrance are available.
	 * With the first block occupied the stopping point is before the mouth. */
	uint room = GetTunnelBridgeEntranceSignalState(entrance) == SignalState::Green ?
			std::max(0, gap - 1) / spacing * spacing * TILE_SIZE : 0;
	CFollowTrackRail ft(v);
	TileIndex tile = entrance;
	Trackdir reverse = ReverseTrackdir(td);
	while (room < v->gcache.cached_total_length && ft.Follow(tile, reverse)) {
		tile = ft.new_tile;
		if (!IsPlainRailTile(tile)) break;
		if (!HasExactlyOneBit(ft.new_td_bits)) return ft.new_td_bits != TRACKDIR_BIT_NONE;
		reverse = FindFirstTrackdir(ft.new_td_bits);
		const Track track = TrackdirToTrack(reverse);
		for (Track other : SetTrackBitIterator(GetTrackBits(tile))) {
			if (other != track && TracksOverlap(TrackToTrackBits(other) | TrackToTrackBits(track))) return true;
		}
		room += IsDiagonalTrackdir(reverse) ? TILE_SIZE : TILE_SIZE / 2;
	}
	return false;
}

/**
 * Check if a safe position is free.
 *
 * @param v the vehicle to test for
 * @param tile The tile
 * @param trackdir The trackdir to test
 * @param forbid_90deg Don't allow trains to make 90 degree turns
 * @param restricted_signal_state Restricted signal state in/out
 * @param extend_from_own_track A new underground block extends the train's existing reservation from this tile.
 * @return True if the position is free
 */
bool IsWaitingPositionFree(const Train *v, TileIndex tile, Trackdir trackdir, bool forbid_90deg, PBSWaitingPositionRestrictedSignalState *restricted_signal_state, bool extend_from_own_track)
{
	/* Floating bridge deck nodes hold their own reservations and sub-segment
	 * flags; the ground tile underneath carries no related state. */
	if (const auto *s = GetBridgeSignalConst(tile); s != nullptr) {
		if (TrackdirToTrack(trackdir) != AxisToTrack(s->axis)) return false;
		if (HasTrainOnBridgeTile(tile, s->height)) return false;
		const DiagDirection enter_edge = ReverseDiagDir(TrackdirToExitdir(trackdir));
		if (!IsValidDiagDirection(enter_edge)) return false;
		if (IsBridgeSignalSegmentReserved(tile, enter_edge)) {
			/* A train extending its own booking up to this deck signal already owns
			 * the approach sub-segment; any other holder blocks the waiting position. */
			const bool own_approach = extend_from_own_track && v != nullptr && v->lookahead != nullptr &&
					v->lookahead->flags.Test(TrainReservationLookAheadFlag::BridgeDeckEnd) &&
					v->lookahead->reservation_end_tile == tile &&
					v->lookahead->reservation_end_trackdir == trackdir;
			if (!own_approach) return false;
		}
		const TileIndex prev_end = GetBridgeRailSegmentEnd(tile, enter_edge);
		return IsBridgeRailSegmentFree(prev_end, tile);
	}
	if (const auto *j = GetBridgeJunctionConst(tile); j != nullptr) {
		const Track track = TrackdirToTrack(trackdir);
		if (!HasTrack(j->tracks, track) || HasTrainOnBridgeTile(tile, j->height)) return false;
		if (TrackOverlapsTracks(j->reserved, track)) return false;
		const DiagDirection enter_edge = ReverseDiagDir(TrackdirToExitdir(trackdir));
		if (!IsValidDiagDirection(enter_edge)) return false;
		if (DiagDirToAxis(enter_edge) == j->axis &&
				!IsBridgeRailSegmentFree(GetBridgeRailSegmentEnd(tile, enter_edge), tile)) return false;
		return true;
	}

	Track     track = TrackdirToTrack(trackdir);
	TrackBits reserved = GetReservedTrackbits(tile);

	if (HasOccupiedPlatformBeyondShortPortal(v, tile, trackdir)) return false;

	if (extend_from_own_track) {
		if (HasForeignConsistOnTile(v, tile, track)) return false;
		if (HasBit(reserved, track) && GetTrainForReservation(tile, track) == v->Primary()) {
			reserved &= ~TrackToTrackBits(track);
		}
	}

	/* Tile reserved? Can never be a free waiting position. */
	if (TrackOverlapsTracks(reserved, track)) {
		/* A train going to couple may share its partner's platform reservation,
		 * but only while the way from us to the partner is free of other
		 * consists: a train on the far side of the partner does not block, a
		 * train between us and the partner does. */
		if (v->current_order.IsType(OT_GOTO_COUPLE) && IsCouplePartnerTile(v, tile, IsDiagonalRailStationTile(tile) ? track : INVALID_TRACK)) {
			if (IsCoupleApproachPathClear(v)) return true;
		}
		return false;
	}

	/* Not reserved and depot or not a pbs signal -> free. */
	if (IsRailDepotTile(tile)) return true;

	auto pbs_res_end_wait_test = [v, restricted_signal_state](TileIndex t, Trackdir td, bool tunnel_bridge) -> bool {
		if (tunnel_bridge ? IsTunnelBridgeRestrictedSignal(t) : IsRestrictedSignal(t)) {
			const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(t, TrackdirToTrack(td));
			if (restricted_signal_state != nullptr && prog != nullptr) {
				restricted_signal_state->prog = prog;
				restricted_signal_state->tile = t;
				restricted_signal_state->trackdir = td;
				if (restricted_signal_state->defer_test_if_slot_conditional && (prog->actions_used_flags & TRPAUF_SLOT_CONDITIONALS) && (prog->actions_used_flags & TRPAUF_PBS_RES_END_WAIT)) {
					restricted_signal_state->deferred_test = true;
					return true;
				}
			}
			return IsWaitingPositionFreeTraceRestrictExecute(prog, v, t, td);
		}
		return true;
	};

	if (HasSignalOnTrackdir(tile, trackdir) && !IsPbsSignal(GetSignalType(tile, track))) {
		return pbs_res_end_wait_test(tile, trackdir, false);
	}

	if (IsTunnelBridgeSignalSimulationEntranceTile(tile) && IsTrackAcrossTunnelBridge(tile, TrackdirToTrack(trackdir))) {
		if (WouldFoulPointsAtOccupiedEntrance(v, tile, trackdir)) return false;
		bool free = pbs_res_end_wait_test(tile, trackdir, true);
		if (free && IsBridgeTile(tile) && TrackdirEntersTunnelBridge(tile, trackdir)) {
			free = CheckAutoYieldBridgeLane(v, tile, trackdir, false);
			if (free && restricted_signal_state != nullptr) {
				restricted_signal_state->bridge_lane_entrance = tile;
				restricted_signal_state->bridge_lane_direction = trackdir;
			}
		}
		if (free && IsTunnelBridgeSignalSimulationBidirectional(tile)) {
			TileIndex other_end = GetOtherTunnelBridgeEnd(tile);
			if (HasAcrossTunnelBridgeReservation(other_end) && GetTunnelBridgeExitSignalState(other_end) == SignalState::Red) return false;
			const Direction dir = DiagDirToDir(GetTunnelBridgeDirection(other_end));
			for (const Train *u : VehiclesOnTile<VehicleType::Train>(other_end)) {
				if (IsTrainInUndergroundLayer(u)) continue;
				DirDiff diff = DirDifference(u->direction, dir);
				if (diff == DirDiff::Same) return false;
				if (diff == DirDiff::Right45 || diff == DirDiff::Left45) {
					if (GetAcrossTunnelBridgeTrackBits(other_end) & u->track) return false;
				}
			}
		}
		return free;
	}

	/* Check the next tile, if it's a PBS signal, it has to be free as well. */
	CFollowTrackRail ft(v, v->GetIndirectCompatibleRailTypes());

	if (!FollowWaitingPosition(ft, tile, trackdir)) {
		auto endpoint = GetLegacyEntranceEnd(v, tile, trackdir);
		if (endpoint.prog == nullptr) return true;
		if (HasForeignConsistOnTile(v, tile, track)) return false;
		if (restricted_signal_state != nullptr) {
			endpoint.defer_test_if_slot_conditional = restricted_signal_state->defer_test_if_slot_conditional;
			endpoint.deferred_test = endpoint.defer_test_if_slot_conditional &&
					(endpoint.prog->actions_used_flags & TRPAUF_SLOT_CONDITIONALS) &&
					(endpoint.prog->actions_used_flags & TRPAUF_PBS_RES_END_WAIT);
			*restricted_signal_state = endpoint;
		}
		return endpoint.deferred_test || endpoint.IsEndRuleSatisfied(v);
	}

	/* Check for reachable tracks. */
	if (Rail90DegTurnDisallowedTilesFromTrackdir(ft.old_tile, ft.new_tile, ft.old_td, forbid_90deg)) ft.new_td_bits &= ~TrackdirCrossesTrackdirs(trackdir);

	if (HasReservedTracks(ft.new_tile, TrackdirBitsToTrackBits(ft.new_td_bits))) {
		/* A tile of the claimed couple partner's platform is the contact point:
		 * stopping there is allowed, but only while the way from us to the
		 * partner is free of other consists. */
		if (v->current_order.IsType(OT_GOTO_COUPLE) && IsCouplePartnerTile(v, ft.new_tile, IsDiagonalRailStationTile(ft.new_tile) ? TrackdirToTrack(FindFirstTrackdir(ft.new_td_bits)) : INVALID_TRACK)) {
			return IsCoupleApproachPathClear(v);
		}
		return false;
	}

	if (ft.new_td_bits != TRACKDIR_BIT_NONE && KillFirstBit(ft.new_td_bits) == TRACKDIR_BIT_NONE) {
		Trackdir td = FindFirstTrackdir(ft.new_td_bits);
		/* PBS signal on next trackdir? */
		if (HasPbsSignalOnTrackdir(ft.new_tile, td)) {
			return pbs_res_end_wait_test(ft.new_tile, td, false);
		}
	}

	return true;
}
