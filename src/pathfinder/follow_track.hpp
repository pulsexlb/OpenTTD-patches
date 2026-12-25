/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file follow_track.hpp Template function for track followers. */

#ifndef  FOLLOW_TRACK_HPP
#define  FOLLOW_TRACK_HPP

#include "../pbs.h"
#include "../roadveh.h"
#include "../station_base.h"
#include "../train.h"
#include "../tunnelbridge.h"
#include "../tunnelbridge_map.h"
#include "../bridge_junction.h"
#include "../bridge_signal.h"
#include "../bridge_deck_rail.h"
#include "../depot_map.h"
#include "../infrastructure_func.h"
#include "../air_map.h"
#include "../air.h"
#include "../settings_type.h"
#include "../underground_rail.h"
#include "pathfinder_func.h"

/**
 * Track follower helper template class (can serve pathfinders and vehicle
 *  controllers). See 6 different typedefs below for 3 different transport
 *  types w/ or w/o 90-deg turns allowed
 */
template <TransportType Ttr_type_, typename VehicleType, bool T90deg_turns_allowed_ = true, bool Tmask_reserved_tracks = false>
struct CFollowTrackT {
	/** Errors encountered when attempting to follow tracks. */
	enum class ErrorCode : uint8_t {
		None, ///< No error.
		Owner, ///< Wrong owner.
		RailRoadType, ///< Incompatible rail or road type.
		SharpTurn, ///< 90 degree turn.
		NoWay, ///< Tile cannot be entered.
		Reserved, ///< Path reserved track.
	};

	const VehicleType   *veh;          ///< moving vehicle
	TileIndex           old_tile;      ///< the origin (vehicle moved from) before move
	TileIndex           new_tile;      ///< the new tile (the vehicle has entered)
	Owner               veh_owner;     ///< owner of the vehicle
	Trackdir            old_td;        ///< the trackdir (the vehicle was on) before move
	TrackdirBits        new_td_bits;   ///< the new set of available trackdirs
	DiagDirection       exitdir;       ///< exit direction (leaving the old tile)
	bool                is_tunnel;     ///< last turn passed tunnel
	bool                is_bridge;     ///< last turn passed bridge ramp
	bool                is_station;    ///< last turn passed station
	bool                is_bridge_junction = false;   ///< new_tile is a floating mid-bridge rail junction
	bool                from_bridge_junction = false; ///< old_tile is a floating mid-bridge rail junction
	bool                from_bridge_deck = false;     ///< old_tile is a virtual rail bridge deck middle tile
	int                 tiles_skipped; ///< number of skipped tunnel or station tiles
	ErrorCode           err;
	RailTypes           railtypes;

	inline CFollowTrackT(const VehicleType *v = nullptr, RailTypes railtype_override = INVALID_RAILTYPES)
	{
		Init(v, railtype_override);
	}

	inline CFollowTrackT(Owner o, RailTypes railtype_override = INVALID_RAILTYPES)
	{
		dbg_assert(IsRailTT() || IsAirTT());
		this->veh = nullptr;
		Init(o, railtype_override);
	}

	inline void Init(const VehicleType *v, RailTypes railtype_override)
	{
		dbg_assert(!IsRailTT() || (v != nullptr && v->type == ::VehicleType::Train));
		this->veh = v;
		Init(v != nullptr ? v->owner : INVALID_OWNER, IsRailTT() && railtype_override == INVALID_RAILTYPES ? Train::From(v)->compatible_railtypes : railtype_override);
	}

	inline void Init(Owner o, RailTypes railtype_override)
	{
		dbg_assert(!IsRoadTT() || this->veh != nullptr);
		dbg_assert(!IsRailTT() || railtype_override != INVALID_RAILTYPES);
		this->veh_owner = o;
		/* don't worry, all is inlined so compiler should remove unnecessary initializations */
		this->old_tile = INVALID_TILE;
		this->old_td = INVALID_TRACKDIR;
		this->new_tile = INVALID_TILE;
		this->new_td_bits = TRACKDIR_BIT_NONE;
		this->exitdir = DiagDirection::Invalid;
		this->is_station = false;
		this->is_bridge = false;
		this->is_tunnel = false;
		this->from_bridge_deck = false;
		this->from_bridge_junction = false;
		this->is_bridge_junction = false;
		this->tiles_skipped = 0;
		this->err = ErrorCode::None;
		this->railtypes = railtype_override;
	}

	[[debug_inline]] static inline TransportType TT() { return Ttr_type_; }
	[[debug_inline]] static inline bool IsWaterTT() { return TT() == TransportType::Water; }
	[[debug_inline]] static inline bool IsRailTT() { return TT() == TransportType::Rail; }
	inline bool IsTram() const { return IsRoadTT() && RoadTypeIsTram(RoadVehicle::From(this->veh)->roadtype); }
	[[debug_inline]] static inline bool IsRoadTT() { return TT() == TransportType::Road; }
	[[debug_inline]] static inline bool IsAirTT() { return TT() == TransportType::Air; }
	static inline bool Allow90degTurns() { return T90deg_turns_allowed_; }
	static inline bool DoTrackMasking() { return Tmask_reserved_tracks; }

	/**
	 * Tests if a tile is a road tile with a single tramtrack (tram can reverse).
	 * @param tile The tile to get this for.
	 * @return The direction of the tram bit, or \c DiagDirection::Invalid when there are no or multiple tram bits.
	 */
	inline DiagDirection GetSingleTramBit(TileIndex tile)
	{
		dbg_assert(this->IsTram()); // this function shouldn't be called in other cases

		const bool is_bridge = IsRoadCustomBridgeHeadTile(tile);
		if (is_bridge || IsNormalRoadTile(tile)) {
			RoadBits rb = is_bridge ? GetCustomBridgeHeadRoadBits(tile, RoadTramType::Tram) : GetRoadBits(tile, RoadTramType::Tram);
			switch (rb.base()) {
				case ROAD_NW.base(): return DiagDirection::NW;
				case ROAD_SW.base(): return DiagDirection::SW;
				case ROAD_SE.base(): return DiagDirection::SE;
				case ROAD_NE.base(): return DiagDirection::NE;
				default: break;
			}
		}
		return DiagDirection::Invalid;
	}

	/**
	 * Main follower routine. Tries to follow the given track direction
	 * onto the next tile (\c new_tile), while updating the internal state.
	 * @param old_tile The previous tile.
	 * @param old_td The track direction on the previous tile.
	 * @return \c true iff there are one or more tracks to follow on the next tile (\c new_tile).
	 */
	inline bool Follow(TileIndex old_tile, Trackdir old_td, bool on_bridge_junction = false)
	{
		this->old_tile = old_tile;
		this->old_td = old_td;
		this->err = ErrorCode::None;
		this->from_bridge_deck = IsRailTT() && IsBridgeDeckRailTile(old_tile);
		this->from_bridge_junction = !this->from_bridge_deck && IsRailTT() && on_bridge_junction && (HasBridgeJunction(old_tile) || HasBridgeSignal(old_tile));
		this->is_bridge_junction = false;
		if constexpr (Ttr_type_ == TransportType::Rail) {
			if (!this->from_bridge_junction && IsTileType(old_tile, TileType::Object) && this->veh != nullptr && this->veh->Primary()->lookahead &&
					this->veh->Primary()->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach) && _unfinished_portals.contains(old_tile) &&
					old_td == DiagDirToDiagTrackdir(ReverseDiagDir(GetInclinedSlopeDirection(GetTileSlope(old_tile))))) {
				return this->FollowFromUndergroundExit(old_tile, TrackdirToExitdir(old_td));
			}
		}

		dbg_assert_tile([&]() {
			if (this->from_bridge_deck) {
				return (GetBridgeDeckTrackBits(this->old_tile) & TrackToTrackBits(TrackdirToTrack(this->old_td))) != TRACK_BIT_NONE;
			}
			if (this->from_bridge_junction) {
				if (const auto *s = GetBridgeSignalConst(this->old_tile); s != nullptr) {
					return TrackdirToTrack(this->old_td) == AxisToTrack(s->axis);
				}
				return (GetBridgeJunctionTrackBits(this->old_tile) & TrackToTrackBits(TrackdirToTrack(this->old_td))) != TRACK_BIT_NONE;
			}
			if (this->IsTram() && GetSingleTramBit(this->old_tile) != DiagDirection::Invalid) return true; // Skip the check for single tram bits
			const uint sub_mode = (IsRoadTT() && this->veh != nullptr) ? to_underlying(this->IsTram() ? RoadTramType::Tram : RoadTramType::Road) : 0;
			const TrackdirBits old_tile_valid_dirs = GetTileTrackdirBits(this->old_tile, TT(), sub_mode);
			return (old_tile_valid_dirs & TrackdirToTrackdirBits(this->old_td)) != TRACKDIR_BIT_NONE;
		}(), this->old_tile);

		this->exitdir = TrackdirToExitdir(this->old_td);
		if (this->ForcedReverse()) return true;
		if (!this->CanExitOldTile()) return false;
		this->FollowTileExit();
		if (this->from_bridge_junction && !IsValidTile(this->new_tile)) {
			this->err = ErrorCode::NoWay;
			return false;
		}
		if (!this->QueryNewTileTrackStatus()) return TryReverse();
		if (IsAirTT() && !this->CanEnterNewTile()) return false;
		this->new_td_bits &= DiagdirReachesTrackdirs(this->exitdir);
		if (this->new_td_bits == TRACKDIR_BIT_NONE || !this->CanEnterNewTile()) {
			/* In case we can't enter the next tile, but are
			 * a normal road vehicle, then we can actually
			 * try to reverse as this is the end of the road.
			 * Trams can only turn on the appropriate bits in
			 * which case reaching this would mean a dead end
			 * near a building and in that case there would
			 * a "false" QueryNewTileTrackStatus result and
			 * as such reversing is already tried. The fact
			 * that function failed can have to do with a
			 * missing road bit, or inability to connect the
			 * different bits due to slopes. */
			if (IsRoadTT() && !this->IsTram() && this->TryReverse()) return true;

			/* CanEnterNewTile already set a reason.
			 * Do NOT overwrite it (important for example for ErrorCode::RailRoadType).
			 * Only set a reason if CanEnterNewTile was not called */
			if (this->new_td_bits == TRACKDIR_BIT_NONE) this->err = ErrorCode::NoWay;

			return false;
		}
		if (this->tiles_skipped == 0 && ((!IsRailTT() && !Allow90degTurns()) || (IsRailTT() && [&]() {
			if (this->from_bridge_junction || this->is_bridge_junction) return !Allow90degTurns();
			const RailType rt1 = this->from_bridge_deck ? GetRailType(GetNorthernBridgeEnd(this->old_tile)) :
					GetTileRailTypeByEntryDir(this->old_tile, ReverseDiagDir(this->exitdir));
			const RailType rt2 = IsBridgeDeckRailTile(this->new_tile) ? GetRailType(GetNorthernBridgeEnd(this->new_tile)) :
					GetTileRailTypeByEntryDir(this->new_tile, this->exitdir);
			return Rail90DegTurnDisallowed(rt1, rt2, !Allow90degTurns());
		}()))) {
			this->new_td_bits &= ~TrackdirCrossesTrackdirs(this->old_td);
			if (this->new_td_bits == TRACKDIR_BIT_NONE) {
				this->err = ErrorCode::SharpTurn;
				return false;
			}
		}
		return true;
	}

	/** Resume on ordinary surface track after a directed underground arc. */
	inline bool FollowFromUndergroundExit(TileIndex portal, DiagDirection outward)
	{
		this->old_tile = portal;
		this->old_td = DiagDirToDiagTrackdir(outward);
		this->exitdir = outward;
		this->is_station = this->is_bridge = this->is_tunnel = false;
		this->tiles_skipped = 0;
		this->from_bridge_deck = false;
		this->from_bridge_junction = false;
		this->is_bridge_junction = false;
		this->new_td_bits = TRACKDIR_BIT_NONE;
		this->err = ErrorCode::None;
		this->new_tile = AddTileIndexDiffCWrap(portal, TileIndexDiffCByDiagDir(outward));
		if (!IsValidTile(this->new_tile) || !this->QueryNewTileTrackStatus()) {
			this->err = ErrorCode::NoWay;
			return false;
		}
		this->new_td_bits &= DiagdirReachesTrackdirs(outward);
		if (this->new_td_bits == TRACKDIR_BIT_NONE) {
			this->err = ErrorCode::NoWay;
			return false;
		}
		if (IsRailTT() && Rail90DegTurnDisallowed(GetBuriedPortalRailType(portal), GetTileRailTypeByEntryDir(this->new_tile, outward), _settings_game.pf.forbid_90_deg || !Allow90degTurns())) {
			this->new_td_bits &= ~TrackdirCrossesTrackdirs(this->old_td);
			if (this->new_td_bits == TRACKDIR_BIT_NONE) {
				this->err = ErrorCode::SharpTurn;
				return false;
			}
		}
		this->is_station = IsRailTT() ? HasStationTileRail(this->new_tile) : IsStationRoadStopTile(this->new_tile);
		return this->CanEnterNewTile();
	}

	/** Place the follower on a buried destination tile: the node stands on that tile itself. */
	inline bool FollowToBuriedGoal(TileIndex tile, Trackdir td)
	{
		this->old_tile = tile;
		this->old_td = td;
		this->exitdir = TrackdirToExitdir(td);
		this->new_tile = tile;
		this->new_td_bits = TrackdirToTrackdirBits(td);
		this->is_station = true;
		this->is_bridge = this->is_tunnel = false;
		this->tiles_skipped = 0;
		this->from_bridge_deck = false;
		this->from_bridge_junction = false;
		this->is_bridge_junction = false;
		this->err = ErrorCode::None;
		return true;
	}

	/** Follow a booked surface path through the actual exit selected by its owner. */
	inline bool FollowReservationStep(TileIndex tile, Trackdir td, const Train *owner, uint *buried_length = nullptr, bool on_bridge_junction = false)
	{
		if (this->Follow(tile, td, on_bridge_junction)) return true;
		if (on_bridge_junction) return false;
		uint length = 0;
		const TileIndex exit = GetReservedUndergroundExit(tile, td, owner, length);
		if (exit == INVALID_TILE) return false;
		if (!this->FollowFromUndergroundExit(exit, ReverseDiagDir(GetInclinedSlopeDirection(GetTileSlope(exit))))) return false;
		if (buried_length != nullptr) *buried_length = length;
		return true;
	}

	inline bool MaskReservedTracks()
	{
		if (!DoTrackMasking()) return true;

		if (this->is_station) {
			/* Check skipped station tiles as well. */
			auto p = RailPlatformPosition{this->new_tile, FindFirstTrackdir(this->new_td_bits)}.Reverse();
			for (int i = 0; i < this->tiles_skipped; ++i) {
				p = p.Next();
				if (HasReservedTracks(p.tile, TrackToTrackBits(p.GetTrack()))) {
					this->new_td_bits = TRACKDIR_BIT_NONE;
					this->err = ErrorCode::Reserved;
					return false;
				}
			}
		}

		TrackBits reserved = GetReservedTrackbits(this->new_tile);
		/* Mask already reserved trackdirs. */
		this->new_td_bits &= ~TrackBitsToTrackdirBits(reserved);
		/* Mask out all trackdirs that conflict with the reservation. */
		for (Track t : SetTrackBitIterator(TrackdirBitsToTrackBits(this->new_td_bits))) {
			if (TracksOverlap(reserved | TrackToTrackBits(t))) this->new_td_bits &= ~TrackToTrackdirBits(t);
		}
		if (this->new_td_bits == TRACKDIR_BIT_NONE) {
			this->err = ErrorCode::Reserved;
			return false;
		}
		return true;
	}

protected:
	/** Follow the exitdir from old_tile and fill new_tile and tiles_skipped */
	inline void FollowTileExit()
	{
		this->is_station = false;
		this->is_bridge = false;
		this->is_tunnel = false;
		this->is_bridge_junction = false;
		this->tiles_skipped = 0;

		/* Floating mid-bridge rail deck node exit (junction or physical signal). */
		if (IsRailTT() && this->from_bridge_junction) {
			if (const auto *s = GetBridgeSignalConst(this->old_tile); s != nullptr) {
				if (DiagDirToAxis(this->exitdir) == s->axis) {
					this->is_bridge = true;
					this->new_tile = GetBridgeRailSegmentEnd(this->old_tile, this->exitdir);
					this->is_bridge_junction = IsValidTile(this->new_tile) && (HasBridgeJunction(this->new_tile) || HasBridgeSignal(this->new_tile));
					this->tiles_skipped = IsValidTile(this->new_tile) ? GetTunnelBridgeLength(this->new_tile, this->old_tile) : 0;
				} else {
					this->new_tile = INVALID_TILE;
				}
				return;
			}
			const auto *j = GetBridgeJunctionConst(this->old_tile);
			if (j != nullptr && DiagDirToAxis(this->exitdir) == j->axis) {
				this->is_bridge = true;
				this->new_tile = GetBridgeRailSegmentEnd(this->old_tile, this->exitdir);
				this->is_bridge_junction = IsValidTile(this->new_tile) && (HasBridgeJunction(this->new_tile) || HasBridgeSignal(this->new_tile));
				this->tiles_skipped = IsValidTile(this->new_tile) ? GetTunnelBridgeLength(this->new_tile, this->old_tile) : 0;
				return;
			}
			this->new_tile = TileAddByDiagDir(this->old_tile, this->exitdir);
			if (CanConnectBridgeJunctions(this->old_tile, this->exitdir, this->new_tile)) {
				this->is_bridge_junction = true;
			} else {
				this->new_tile = INVALID_TILE;
			}
			return;
		}

		/* extra handling for tunnels and bridges in our direction */
		if (IsTileType(this->old_tile, TileType::TunnelBridge)) {
			DiagDirection enterdir = GetTunnelBridgeDirection(this->old_tile);
			if (enterdir == this->exitdir) {
				/* we are entering the tunnel / bridge */
				if (IsTunnel(this->old_tile)) {
					this->is_tunnel = true;
					this->new_tile = GetOtherTunnelEnd(this->old_tile);
				} else { // IsBridge(old_tile)
					this->is_bridge = true;
					if (IsRailTT() && IsBridgeDeckRailTile(TileAddByDiagDir(this->old_tile, enterdir))) {
						/* Bridge deck middle tiles are ordinary, individually stepped rail tiles. */
						this->new_tile = TileAddByDiagDir(this->old_tile, enterdir);
					} else {
						this->new_tile = IsRailTT() ? GetBridgeRailSegmentEnd(this->old_tile, enterdir) : GetOtherBridgeEnd(this->old_tile);
					}
					this->is_bridge_junction = false;
				}
				this->tiles_skipped = (IsRailTT() && this->is_bridge && this->new_tile == TileAddByDiagDir(this->old_tile, enterdir)) ? 0 : GetTunnelBridgeLength(this->new_tile, this->old_tile);
				return;
			}
			if (!IsRoadCustomBridgeHeadTile(this->old_tile) && !IsRailCustomBridgeHeadTile(this->old_tile)) {
				dbg_assert(ReverseDiagDir(enterdir) == this->exitdir);
			}
		}

		/* normal or station tile, do one step */
		this->new_tile = TileAddByDiagDir(this->old_tile, this->exitdir);

		/* special handling for stations */
		if (IsRailTT() && HasStationTileRail(this->new_tile)) {
			this->is_station = true;
		} else if (IsRoadTT() && IsStationRoadStopTile(this->new_tile)) {
			this->is_station = true;
		}
	}

	/**
	 * Stores track status (available trackdirs) for the new tile into new_td_bits.
	 * @return \c true when at least one trackdir bit exists on the new tile.
	 */
	inline bool QueryNewTileTrackStatus()
	{
		if (IsAirTT()) {
			if (!IsAirportTile(this->new_tile) ||
					!MayHaveAirTracks(this->new_tile)) return false;
			this->new_td_bits = TrackBitsToTrackdirBits(GetAirportTileTracks(this->new_tile));
			return this->new_td_bits != TRACKDIR_BIT_NONE;
		}
		if (IsRailTT() && IsBridgeDeckRailTile(this->new_tile)) {
			this->new_td_bits = TrackBitsToTrackdirBits(GetBridgeDeckTrackBits(this->new_tile));
			return this->new_td_bits != TRACKDIR_BIT_NONE;
		}
		if (IsRailTT() && this->is_bridge_junction) {
			if (const auto *s = GetBridgeSignalConst(this->new_tile); s != nullptr) {
				this->new_td_bits = TrackBitsToTrackdirBits(AxisToTrackBits(s->axis));
				return (this->new_td_bits != TRACKDIR_BIT_NONE);
			}
			this->new_td_bits = TrackBitsToTrackdirBits(GetBridgeJunctionTrackBits(this->new_tile));
			return (this->new_td_bits != TRACKDIR_BIT_NONE);
		}
		if (IsRailTT() && IsPlainRailTile(this->new_tile)) {
			this->new_td_bits = TrackBitsToTrackdirBits(GetTrackBits(this->new_tile));
		} else if (IsRoadTT()) {
			this->new_td_bits = GetTrackdirBitsForRoad(this->new_tile, this->IsTram() ? RoadTramType::Tram : RoadTramType::Road);
		} else {
			this->new_td_bits = GetTileTrackdirBits(this->new_tile, TT(), 0);
		}
		return (this->new_td_bits != TRACKDIR_BIT_NONE);
	}

	/**
	 * Check whether we can leave the old tile.
	 * @return \c true iff we can leave old_tile in exitdir.
	 */
	inline bool CanExitOldTile()
	{
		/* hangar can be left at one direction */
		if (IsAirTT()) {
			if (IsHangarTile(this->old_tile)) {
				DiagDirection exitdir = GetHangarDirection(this->old_tile);
				if (exitdir != this->exitdir) {
					this->err = ErrorCode::NoWay;
					return false;
				}
			} else if (IsHeliportTile(this->old_tile)) {
					this->err = ErrorCode::NoWay;
					return false;
			}
		}

		/* road stop can be left at one direction only unless it's a drive-through stop */
		if (IsRoadTT() && IsBayRoadStopTile(this->old_tile)) {
			DiagDirection exitdir = GetBayRoadStopDir(this->old_tile);
			if (exitdir != this->exitdir) {
				this->err = ErrorCode::NoWay;
				return false;
			}
		}

		/* single tram bits can only be left in one direction */
		if (this->IsTram()) {
			DiagDirection single_tram = GetSingleTramBit(this->old_tile);
			if (single_tram != DiagDirection::Invalid && single_tram != this->exitdir) {
				this->err = ErrorCode::NoWay;
				return false;
			}
		}

		/* road depots can be also left in one direction only */
		if (IsRoadTT() && IsDepotTypeTile(this->old_tile, TT())) {
			DiagDirection exitdir = GetRoadDepotDirection(this->old_tile);
			if (exitdir != this->exitdir) {
				this->err = ErrorCode::NoWay;
				return false;
			}
		}
		return true;
	}

	/**
	 * Checks whether we can enter the next tile.
	 * @return \c true iff we can enter new_tile from exitdir.
	 */
	inline bool CanEnterNewTile()
	{
		/* hangar can be entered from its door direction only; the back side
		 * shares the same diagonal track, so alignment alone is not enough */
		if (IsAirTT() && IsHangarTile(this->new_tile)) {
			DiagDirection doordir = GetHangarDirection(this->new_tile);
			if (ReverseDiagDir(doordir) != this->exitdir) {
				this->err = ErrorCode::NoWay;
				return false;
			}
		}

		if (IsRoadTT() && IsBayRoadStopTile(this->new_tile)) {
			/* road stop can be entered from one direction only unless it's a drive-through stop */
			DiagDirection exitdir = GetBayRoadStopDir(this->new_tile);
			if (ReverseDiagDir(exitdir) != this->exitdir) {
				this->err = ErrorCode::NoWay;
				return false;
			}
			/* road stops shouldn't be entered unless allowed to */
			if (!IsInfraTileUsageAllowed(::VehicleType::Road, this->veh_owner, this->new_tile)) {
				this->err = ErrorCode::Owner;
				return false;
			}
		}

		/* single tram bits can only be entered from one direction */
		if (this->IsTram()) {
			DiagDirection single_tram = this->GetSingleTramBit(this->new_tile);
			if (single_tram != DiagDirection::Invalid && single_tram != ReverseDiagDir(this->exitdir)) {
				this->err = ErrorCode::NoWay;
				return false;
			}
		}

		/* road and rail depots can also be entered from one direction only */
		if (IsRoadTT() && IsDepotTypeTile(this->new_tile, TT())) {
			DiagDirection exitdir = GetRoadDepotDirection(this->new_tile);
			if (ReverseDiagDir(exitdir) != this->exitdir) {
				this->err = ErrorCode::NoWay;
				return false;
			}
			/* don't try to enter other company's depots if not allowed */
			if (!IsInfraTileUsageAllowed(::VehicleType::Road, this->veh_owner, this->new_tile)) {
				this->err = ErrorCode::Owner;
				return false;
			}
		}
			if (IsRailTT() && IsDepotTypeTile(this->new_tile, TT())) {
				DiagDirection exitdir = GetRailDepotDirection(this->new_tile);
				if (ReverseDiagDir(exitdir) != this->exitdir) {
					this->err = ErrorCode::NoWay;
					return false;
				}
			}

		if (IsRailTT() && (this->is_bridge_junction || IsBridgeDeckRailTile(this->new_tile))) {
			const TileIndex ramp = GetNorthernBridgeEnd(this->new_tile);
			if (!IsInfraTileUsageAllowed(::VehicleType::Train, this->veh_owner, ramp)) {
				this->err = ErrorCode::NoWay;
				return false;
			}
			if (!this->railtypes.Test(GetRailType(ramp))) {
				this->err = ErrorCode::RailRoadType;
				return false;
			}
			return true;
		}
		/* rail transport is possible only on allowed tiles */
		if (IsRailTT() && !IsInfraTileUsageAllowed(::VehicleType::Train, this->veh_owner, this->new_tile)) {
			/* different owner */
			this->err = ErrorCode::NoWay;
			return false;
		}

		/* rail transport is possible only on compatible rail types */
		if (IsRailTT()) {
			RailType rail_type = GetTileRailTypeByEntryDir(this->new_tile, this->exitdir);
			if (!this->railtypes.Test(rail_type)) {
				/* incompatible rail type */
				this->err = ErrorCode::RailRoadType;
				return false;
			}
		}

		/* road transport is possible only on compatible road types */
		if (IsRoadTT()) {
			const RoadVehicle *v = RoadVehicle::From(this->veh);
			RoadType roadtype = GetRoadType(this->new_tile, GetRoadTramType(v->roadtype));
			if (!v->compatible_roadtypes.Test(roadtype)) {
				/* incompatible road type */
				this->err = ErrorCode::RailRoadType;
				return false;
			}
		}

		/* tunnel holes and bridge ramps can be entered only from proper direction */
		if (IsTileType(this->new_tile, TileType::TunnelBridge)) {
			if (IsTunnel(this->new_tile)) {
				if (!this->is_tunnel) {
					DiagDirection tunnel_enterdir = GetTunnelBridgeDirection(this->new_tile);
					if (tunnel_enterdir != this->exitdir) {
						this->err = ErrorCode::NoWay;
						return false;
					}
				}
			} else { // IsBridge(this->new_tile)
				DiagDirection ramp_enderdir = GetTunnelBridgeDirection(this->new_tile);
				const bool from_deck = IsRailTT() && IsBridgeDeckRailTile(this->old_tile) &&
						DiagDirToAxis(ramp_enderdir) == DiagDirToAxis(this->exitdir);
				if (from_deck) {
					return true;
				}
				if (!this->is_bridge && ramp_enderdir == ReverseDiagDir(this->exitdir)) {
					this->err = ErrorCode::NoWay;
					return false;
				}
				if (!this->is_bridge && IsRoadTT() && IsRoadCustomBridgeHeadTile(this->new_tile)) {
					if ((DiagDirToRoadBits(ReverseDiagDir(this->exitdir)) & GetCustomBridgeHeadRoadBits(this->new_tile, this->IsTram() ? RoadTramType::Tram : RoadTramType::Road)).None()) {
						this->err = ErrorCode::NoWay;
						return false;
					}
				} else if (!this->is_bridge && IsRailTT() && IsRailCustomBridgeHeadTile(this->new_tile)) {
					if (!(DiagdirReachesTracks(this->exitdir) & GetCustomBridgeHeadTrackBits(this->new_tile))) {
						this->err = ErrorCode::NoWay;
						return false;
					}
				} else if (!this->is_bridge) {
					if (ramp_enderdir != this->exitdir) {
						this->err = ErrorCode::NoWay;
						return false;
					}
				}
			}
		}

		/* special handling for rail stations - get to the end of platform */
		if (IsRailTT() && this->is_station) {
			RailPlatformPosition entry{this->new_tile, FindFirstTrackdir(this->new_td_bits)};
			this->is_station = entry.IsPlatform();
			if (this->is_station && IsRailStationTile(entry.tile)) {
				auto end = entry;
				for (auto next = entry.Next(); next.IsContinuationOf(entry); next = next.Next()) {
					end = next;
					++this->tiles_skipped;
				}
				this->new_tile = end.tile;
				this->new_td_bits = TrackdirToTrackdirBits(end.td);
			}
		}

		return true;
	}

	/**
	 * Are we forced to reverse the vehicle?
	 * @return \c true iff we must reverse (in depots and single tram bits).
	 */
	inline bool ForcedReverse()
	{
		/* rail and road depots cause reversing */
		if (IsAirTT()) return false;
		if (!IsWaterTT() && IsDepotTypeTile(this->old_tile, TT())) {
			DiagDirection exitdir = IsRailTT() ? GetRailDepotDirection(this->old_tile) : GetRoadDepotDirection(this->old_tile);
			if (exitdir != this->exitdir) {
				/* reverse */
				this->new_tile = this->old_tile;
				this->new_td_bits = TrackdirToTrackdirBits(ReverseTrackdir(this->old_td));
				this->exitdir = exitdir;
				this->tiles_skipped = 0;
				this->is_tunnel = false;
				this->is_bridge = false;
				this->is_station = false;
				return true;
			}
		}

		/* Single tram bits and standard road stops cause reversing. */
		if (IsRoadTT() && ((this->IsTram() && GetSingleTramBit(this->old_tile) == ReverseDiagDir(this->exitdir)) ||
				(IsBayRoadStopTile(this->old_tile) && GetBayRoadStopDir(this->old_tile) == ReverseDiagDir(this->exitdir)))) {
			/* reverse */
			this->new_tile = this->old_tile;
			this->new_td_bits = TrackdirToTrackdirBits(ReverseTrackdir(this->old_td));
			this->exitdir = ReverseDiagDir(this->exitdir);
			this->tiles_skipped = 0;
			this->is_tunnel = false;
			this->is_bridge = false;
			this->is_station = false;
			return true;
		}

		return false;
	}

	/**
	 * Try whether we can reverse our road vehicle.
	 * @return \c true iff we successfully reversed at end of road/track.
	 */
	inline bool TryReverse()
	{
		if (IsRoadTT() && !this->IsTram()) {
			/* if we reached the end of road, we can reverse the RV and continue moving */
			this->exitdir = ReverseDiagDir(this->exitdir);
			/* new tile will be the same as old one */
			this->new_tile = this->old_tile;
			/* set new trackdir bits to all reachable trackdirs */
			QueryNewTileTrackStatus();
			this->new_td_bits &= DiagdirReachesTrackdirs(this->exitdir);
			if (this->new_td_bits != TRACKDIR_BIT_NONE) {
				/* we have some trackdirs reachable after reversal */
				return true;
			}
		}
		this->err = ErrorCode::NoWay;
		return false;
	}

public:
	/**
	 * Helper for pathfinders - get min/max speed on the old_tile/old_td.
	 * @param[out] pmin_speed Optional pointer to location to store the minimum speed to.
	 * @return The speed limit.
	 */
	int GetSpeedLimit(int *pmin_speed = nullptr) const
	{
		int min_speed = 0;
		int max_speed = INT_MAX; // no limit

		/* Check for on-bridge speed limit */
		if (!IsWaterTT() && (IsBridgeTile(this->old_tile) || this->from_bridge_junction || this->from_bridge_deck)) {
			const TileIndex ramp = (this->from_bridge_junction || this->from_bridge_deck) ? GetNorthernBridgeEnd(this->old_tile) : this->old_tile;
			int spd = GetBridgeSpec(GetBridgeType(ramp))->speed;
			if (IsRoadTT()) spd *= 2;
			max_speed = std::min(max_speed, spd);
		}
		/* Check for speed limit imposed by railtype */
		if (IsRailTT()) {
			const RailType rt = (this->from_bridge_junction || this->from_bridge_deck) ? GetRailType(GetNorthernBridgeEnd(this->old_tile)) : GetRailTypeByTrack(this->old_tile, TrackdirToTrack(this->old_td));
			uint16_t rail_speed = GetRailTypeInfo(rt)->max_speed;
			if (rail_speed > 0) max_speed = std::min<int>(max_speed, rail_speed);
		}
		if (IsRoadTT()) {
			/* max_speed is already in roadvehicle units, no need to further modify (divide by 2) */
			uint16_t road_speed = GetRoadTypeInfo(GetRoadType(this->old_tile, GetRoadTramType(RoadVehicle::From(this->veh)->roadtype)))->max_speed;
			if (road_speed > 0) max_speed = std::min<int>(max_speed, road_speed);
		}

		/* if min speed was requested, return it */
		if (pmin_speed != nullptr) *pmin_speed = min_speed;
		return max_speed;
	}
};

typedef CFollowTrackT<TransportType::Water, Ship, true> CFollowTrackWater;
typedef CFollowTrackT<TransportType::Road, RoadVehicle, true> CFollowTrackRoad;
typedef CFollowTrackT<TransportType::Rail, Train, true> CFollowTrackRail;
typedef CFollowTrackT<TransportType::Air, Aircraft, true> CFollowTrackAirport;

typedef CFollowTrackT<TransportType::Rail, Train, false> CFollowTrackRailNo90;

typedef CFollowTrackT<TransportType::Rail, Train, true, true> CFollowTrackFreeRail;
typedef CFollowTrackT<TransportType::Rail, Train, false, true> CFollowTrackFreeRailNo90;

#endif /* FOLLOW_TRACK_HPP */
