/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file yapf_destrail.hpp Determining the destination for rail vehicles. */

#ifndef YAPF_DESTRAIL_HPP
#define YAPF_DESTRAIL_HPP

#include "../../train.h"
#include "../../depot_base.h"
#include "../../buried_rail_depot.h"
#include "../../depot_map.h"
#include "../../pbs.h"
#include "../../tracerestrict.h"
#include "../../vehicle_func.h"
#include "../../infrastructure_func.h"
#include "../../station_base.h"
#include "../../waypoint_base.h"
#include "../../waypoint_func.h"
#include "../../bridge_map.h"
#include "../../bridge_signal.h"
#include "../../bridge_junction.h"
#include "../pathfinder_func.h"
#include "../pathfinder_type.h"

class CYapfDestinationRailBase {
protected:
	RailTypes compatible_railtypes;

public:
	void SetDestination(const Train *v, bool override_rail_type = false)
	{
		this->compatible_railtypes = v->compatible_railtypes;
		if (override_rail_type) this->compatible_railtypes.Set(GetAllCompatibleRailTypes(v->railtypes));
	}

	bool IsCompatibleRailType(RailType rt)
	{
		return this->compatible_railtypes.Test(rt);
	}

	RailTypes GetCompatibleRailTypes() const
	{
		return this->compatible_railtypes;
	}
};

template <class Types>
class CYapfDestinationAnyDepotRailT : public CYapfDestinationRailBase {
public:
	typedef typename Types::Tpf Tpf; ///< the pathfinder class (derived from THIS class)
	typedef typename Types::NodeList::Item Node; ///< this will be our node type
	typedef typename Node::Key Key; ///< key to hash tables

	/** @copydoc CYapfBaseT::Yapf */
	Tpf &Yapf()
	{
		return *static_cast<Tpf *>(this);
	}

	/** @copydoc CYapfBaseT::PfDetectDestinationFunc */
	inline bool PfDetectDestination(Node &n)
	{
		return this->PfDetectDestination(n.GetLastTile(), n.GetLastTrackdir());
	}

	/** @copydoc CYapfBaseT::PfDetectDestinationTileFunc */
	inline bool PfDetectDestination(TileIndex tile, [[maybe_unused]] Trackdir td)
	{
		/* External entrances are journey targets, never automatic workshops. */
		return IsRailDepotTile(tile) && !Depot::IsExternalConnection(tile);
	}

	/** @copydoc CYapfBaseT::PfCalcEstimateFunc */
	inline bool PfCalcEstimate(Node &n)
	{
		n.estimate = n.cost;
		return true;
	}

	inline int TeleportCost(TileIndex cur_tile, TileIndex prev_tile)
	{
		return 0;
	}
};

template <class Types>
class CYapfDestinationAnySafeTileRailT : public CYapfDestinationRailBase {
public:
	typedef typename Types::Tpf Tpf; ///< the pathfinder class (derived from THIS class)
	typedef typename Types::NodeList::Item Node; ///< this will be our node type
	typedef typename Node::Key Key; ///< key to hash tables
	typedef typename Types::TrackFollower TrackFollower; ///< TrackFollower. Need to typedef for gcc 2.95

	/** @copydoc CYapfBaseT::Yapf */
	Tpf &Yapf()
	{
		return *static_cast<Tpf *>(this);
	}

	/** @copydoc CYapfBaseT::PfDetectDestinationFunc */
	inline bool PfDetectDestination(Node &n)
	{
		return this->PfDetectDestination(n.GetLastTile(), n.GetLastTrackdir());
	}

	/** @copydoc CYapfBaseT::PfDetectDestinationTileFunc */
		inline bool PfDetectDestination(TileIndex tile, Trackdir td)
		{
			if (_settings_game.vehicle.train_no_depot_temporary_stop && IsRailDepotTile(tile)) {
				const Train *v = Yapf().GetVehicle();
				if (!(v->current_order.IsType(OT_GOTO_DEPOT) &&
						((v->dest_tile == tile && GetOrderedBuriedRailDepot(v->current_order) == nullptr) || (v->current_order.GetDepotActionType() & ODATFB_NEAREST_DEPOT) != 0))) {
					return false;
				}
			}
			return IsSafeWaitingPosition(Yapf().GetVehicle(), tile, td, true, !TrackFollower::Allow90degTurns()) &&
					IsWaitingPositionFree(Yapf().GetVehicle(), tile, td, !TrackFollower::Allow90degTurns());
		}

	/** @copydoc CYapfBaseT::PfCalcEstimateFunc */
	inline bool PfCalcEstimate(Node &n)
	{
		n.estimate = n.cost;
		return true;
	}

	inline int TeleportCost(TileIndex cur_tile, TileIndex prev_tile)
	{
		return 0;
	}
};

template <class Types>
class CYapfDestinationTileOrStationRailT : public CYapfDestinationRailBase {
public:
	typedef typename Types::Tpf Tpf; ///< the pathfinder class (derived from THIS class)
	typedef typename Types::NodeList::Item Node; ///< this will be our node type
	typedef typename Node::Key Key; ///< key to hash tables

protected:
	TileIndex dest_tile;
	TrackdirBits dest_trackdirs;
	StationID dest_station_id;
	DepotID dest_depot_id = DepotID::Invalid();
	bool any_depot;
	bool couple_dest = false; ///< goto-couple order with a plain-track partner: detect the partner anywhere in the segment
	bool couple_station_dest = false; ///< goto-couple order with a station partner: only the partner's own platform counts as the destination

	/** @copydoc CYapfBaseT::Yapf */
	Tpf &Yapf()
	{
		return *static_cast<Tpf *>(this);
	}

public:
	typedef typename Types::TrackFollower TrackFollower; ///< track follower, needed for node tile iteration

	/** Explicit endpoint for a read-only route query; never changes the train. */
	void SetDestinationTile(const Train *v, TileIndex tile, Trackdir td)
	{
		this->dest_tile = IsValidTile(tile) ? tile : INVALID_TILE;
		this->dest_station_id = StationID::Invalid();
		this->dest_depot_id = DepotID::Invalid();
		this->dest_trackdirs = this->dest_tile == INVALID_TILE ? TRACKDIR_BIT_NONE :
				(td == INVALID_TRACKDIR ? GetTileTrackdirBits(tile, TransportType::Rail, 0) : TrackdirToTrackdirBits(td));
		this->any_depot = false;
		this->couple_dest = false;
		this->couple_station_dest = false;
		this->CYapfDestinationRailBase::SetDestination(v);
	}

	bool ReachedBuriedFacility(const Node &n)
	{
		const Train *train = Yapf().GetVehicle();
		const Order &order = train->current_order;
		StationID expected_station = StationID::Invalid();
		bool buried_couple = false;
		if (order.IsType(OT_WAIT_COUPLE) && order.HasWaitCoupleStation()) {
			expected_station = order.GetWaitCoupleStation();
		} else if (order.IsType(OT_GOTO_COUPLE)) {
			const Train *target = Train::GetIfValid(train->Primary()->couple_target);
			if (target != nullptr && IsCoupleTargetBuried(train)) {
				expected_station = GetTrainCouplingStation(target->Primary());
				buried_couple = true;
			}
		}
		if (n.underground_entrance == INVALID_TILE) {
			if (order.IsBaseStationOrder()) {
				if (this->dest_station_id == StationID::Invalid() || order.GetDestination().ToStationID() != this->dest_station_id) return false;
			} else if (buried_couple || (order.IsType(OT_WAIT_COUPLE) && expected_station != StationID::Invalid())) {
				if (expected_station == StationID::Invalid() || this->dest_station_id != expected_station) return false;
			} else {
				const auto *depot = GetOrderedBuriedRailDepot(order);
				if (depot == nullptr || depot->index != this->dest_depot_id) return false;
			}
			return !UndergroundStationApproach(train, n.GetLastTile(), n.GetLastTrackdir()).empty();
		}
		if (this->dest_depot_id != DepotID::Invalid()) {
			const auto *depot = Depot::GetIfValid(this->dest_depot_id);
			return depot != nullptr && depot->IsBuried() &&
					BuriedRailRouteVisitsDepot(n.underground_entrance, n.underground_exit, depot->index, Yapf().GetVehicle());
		}
		if (expected_station != StationID::Invalid()) {
			const auto *st = BaseStation::GetIfValid(expected_station);
			return st != nullptr && st->buried_level != INT16_MIN &&
					UndergroundRouteVisits(n.underground_entrance, n.underground_exit, st->index.base(), Yapf().GetVehicle());
		}
		const auto *st = BaseStation::GetIfValid(this->dest_station_id);
		return st != nullptr && st->buried_level != INT16_MIN && UndergroundRouteVisits(n.underground_entrance, n.underground_exit, st->index.base(), Yapf().GetVehicle());
	}

	/** Set the destination to a specific station or waypoint with rail facilities. */
	void SetDestinationStation(const Train *v, StationID station, TileIndex near_tile, StationType station_type = StationType::Rail)
	{
		const BaseStation *st = BaseStation::GetIfValid(station);
		if (st == nullptr || (station_type == StationType::Rail ? !Station::IsValidID(station) : !Waypoint::IsValidID(station)) ||
				st->GetTileArea(station_type).IsEmpty()) {
			this->SetDestinationTile(v, INVALID_TILE, INVALID_TRACKDIR);
			return;
		}
		this->SetDestinationTile(v, CalcClosestStationTile(station, near_tile, station_type), INVALID_TRACKDIR);
		this->dest_station_id = station;
	}

	bool HasDestination() const { return this->any_depot || this->dest_tile != INVALID_TILE; }

	void SetDestination(const Train *v)
	{
		switch (v->current_order.GetType()) {
			case OT_GOTO_WAYPOINT:
				if (const Waypoint *wp = Waypoint::GetIfValid(v->current_order.GetDestination().ToStationID()); wp != nullptr && !wp->IsSingleTile()) {
					/* In case of 'complex' waypoints we need to do a look
					 * ahead. This look ahead messes a bit about, which
					 * means that it 'corrupts' the cache. To prevent this
					 * we disable caching when we're looking for a complex
					 * waypoint. */
					Yapf().DisableCache(true);
				}
				[[fallthrough]];

			case OT_GOTO_STATION:
				this->SetDestinationStation(v, v->current_order.GetDestination().ToStationID(), v->GetMovingFront()->tile,
						v->current_order.IsType(OT_GOTO_STATION) ? StationType::Rail : StationType::RailWaypoint);
				break;

			case OT_GOTO_COUPLE: {
				/* Only the claimed partner (or its continuous platform strip)
				 * may satisfy a coupling destination. */
				const Train *tgt = Train::GetIfValid(v->Primary()->couple_target);
				const bool buried = tgt != nullptr && IsTrainOnBuriedRail(tgt->Primary()->First());
				this->SetDestinationTile(v, tgt != nullptr && (buried || IsValidTile(tgt->tile)) ? v->dest_tile : INVALID_TILE, INVALID_TRACKDIR);
				if (!this->HasDestination()) break;
				const StationID station = tgt != nullptr ? GetTrainCouplingStation(tgt->Primary()) : StationID::Invalid();
				if (station != StationID::Invalid()) {
					/* Buried consists have no reachable tile-map platform; keep the
					 * origin-derived destination tile for the surface approach. */
					this->SetDestinationStation(v, station, buried ? v->GetMovingFront()->tile : tgt->tile, StationType::Rail);
					this->dest_station_id = station;
					/* A bridge deck needs the dedicated ramp branch; every other
					 * station platform uses the same-strip partner check. */
					this->couple_station_dest = !IsTileType(tgt->tile, TileType::TunnelBridge);
					break;
				}
				if (IsRailStationTile(tgt->tile)) {
					this->dest_station_id = GetStationIndex(tgt->tile);
					this->couple_station_dest = true;
				} else {
					this->couple_dest = true;
				}
				break;
			}

			case OT_WAIT_COUPLE:
				if (v->current_order.HasWaitCoupleStation()) {
					this->SetDestinationStation(v, v->current_order.GetWaitCoupleStation(), v->GetMovingFront()->tile, StationType::Rail);
				} else {
					this->SetDestinationTile(v, INVALID_TILE, INVALID_TRACKDIR);
				}
				break;

			case OT_GOTO_DEPOT: {
				/* The surface at the same XY is never the endpoint of a buried depot order.
				 * Match the exact facility through an accessible portal, including dead ends. */
				if (const auto *depot = GetOrderedBuriedRailDepot(v->current_order)) {
					this->SetDestinationTile(v, depot->xy, INVALID_TRACKDIR);
					this->dest_depot_id = depot->index;
					break;
				}
				const bool any_depot = (v->current_order.GetDepotActionType() & ODATFB_NEAREST_DEPOT) != 0;
				const TileIndex tile = v->dest_tile;
				this->SetDestinationTile(v, IsValidTile(tile) && IsRailDepotTile(tile) &&
						GetDepotIndex(tile) == v->current_order.GetDestination().ToDepotID() ? tile : INVALID_TILE, INVALID_TRACKDIR);
				this->any_depot = any_depot;
				break;
			}

			default:
				this->SetDestinationTile(v, v->dest_tile, INVALID_TRACKDIR);
				break;
		}
	}

	/** @copydoc CYapfBaseT::PfDetectDestinationFunc */
	inline bool PfDetectDestination(Node &n)
	{
		if (!this->HasDestination() || !Yapf().RailRouteRequiredPointSatisfied(n)) return false;
		if (this->ReachedBuriedFacility(n)) return true;
		if (this->TransitionCrossesBridgeDestination(n)) return true;
		if (this->couple_dest) {
			/* Plain-track couple partner: it stands mid-block, so the
			 * destination must be detected on any tile of the segment. */
			const Train *v = Yapf().GetVehicle();
			bool found = false;
			n.template IterateTiles<CYapfDestinationTileOrStationRailT<Types>>(v, Yapf(), [&](TileIndex tile, Trackdir td) {
				if (IsCouplePartnerVehicleTile(v, tile, IsDiagonalRailStationTile(tile) ? TrackdirToTrack(td) : INVALID_TRACK)) {
					found = true;
					return false;
				}
				return true;
			});
			return found;
		}
		return this->PfDetectDestination(n.GetLastTile(), n.GetLastTrackdir());
	}

	/**
	 * A bridge deck platform or waypoint can lie between two floating deck
	 * nodes (signals/junctions). The follower jumps from node to node, so no
	 * node's own segment contains the platform; check the transition from the
	 * parent node's end to this node's start.
	 */
	inline bool TransitionCrossesBridgeDestination(const Node &n) const
	{
		if (n.parent == nullptr || this->dest_station_id == StationID::Invalid()) return false;
		const TileIndex from = n.parent->GetLastTile();
		if (!IsValidTile(from) || (!IsBridgeTile(from) && !IsBridgeAbove(from))) return false;
		const Station *st = Station::GetIfValid(this->dest_station_id);
		const Waypoint *wp = Waypoint::GetIfValid(this->dest_station_id);
		const bool station_bridge = st != nullptr && st->platform_bridge != INVALID_TILE;
		const bool waypoint_bridge = wp != nullptr && wp->bridge_ramp != INVALID_TILE;
		if (!station_bridge && !waypoint_bridge) return false;

		const TileIndex to = n.GetTile();
		const Trackdir from_td = n.parent->GetLastTrackdir();
		if (!IsValidTile(from) || !IsValidTile(to) || from == to || !IsValidTrackdir(from_td)) return false;
		if (IsBridgeAbove(to) && !IsBridgeTile(to)) {
			if (station_bridge && GetBridgePlatform(to) == st) return true;
			if (waypoint_bridge && GetBridgeWaypoint(to) == wp) return true;
		}
		const DiagDirection dir = TrackdirToExitdir(from_td);
		if (!IsValidDiagDirection(dir)) return false;

		TileIndex tile = from;
		for (uint steps = 0; steps < 512 && tile != to; ++steps) {
			tile = TileAddByDiagDir(tile, dir);
			if (!IsValidTile(tile)) return false;
			if (station_bridge && GetBridgePlatform(tile) == st) return true;
			if (waypoint_bridge && GetBridgeWaypoint(tile) == wp) return true;
		}
		return false;
	}

	/**
	 * When approaching a bridge platform/waypoint, the near ramp is only a
	 * valid reservation target while no physical deck node (signal/junction)
	 * lies between the ramp and the platform. Otherwise the reservation must
	 * continue through those nodes so their signals are reserved in advance.
	 */
	inline bool BridgeDestinationBeforeDeckNode(TileIndex ramp, Trackdir td, const Station *st, const Waypoint *wp) const
	{
		const DiagDirection dir = TrackdirToExitdir(td);
		if (!IsValidDiagDirection(dir)) return false;
		TileIndex tile = ramp;
		for (uint steps = 0; steps < 512; ++steps) {
			if (!IsBridgeTile(tile) && !IsBridgeAbove(tile)) return false;
			tile = TileAddByDiagDir(tile, dir);
			if (!IsValidTile(tile)) return false;
			if (st != nullptr && GetBridgePlatform(tile) == st) return true;
			if (wp != nullptr && GetBridgeWaypoint(tile) == wp) return true;
			if (HasBridgeSignal(tile) || HasBridgeJunction(tile)) return false;
			if (!IsBridgeTile(tile) && !IsBridgeAbove(tile)) return false;
		}
		return false;
	}

	/** @copydoc CYapfBaseT::PfDetectDestinationTileFunc */
	inline bool PfDetectDestination(TileIndex tile, Trackdir td)
	{
		if (!this->HasDestination()) return false;
		if (this->dest_depot_id != DepotID::Invalid()) return false;
		if (this->dest_station_id != StationID::Invalid()) {
			if (IsBridgeAbove(tile) && !IsBridgeTile(tile) && !this->couple_station_dest) {
				const Station *st = Station::GetIfValid(this->dest_station_id);
				if (st != nullptr && st->platform_bridge != INVALID_TILE && GetBridgePlatform(tile) == st) {
					const DiagDirection bridge_dir = GetTunnelBridgeDirection(st->platform_bridge);
					return TrackdirToExitdir(td) == bridge_dir || TrackdirToExitdir(td) == ReverseDiagDir(bridge_dir);
				}
				const Waypoint *wp = Waypoint::GetIfValid(this->dest_station_id);
				if (wp != nullptr && wp->bridge_ramp != INVALID_TILE && GetBridgeWaypoint(tile) == wp) {
					const DiagDirection bridge_dir = GetTunnelBridgeDirection(wp->bridge_ramp);
					return TrackdirToExitdir(td) == bridge_dir || TrackdirToExitdir(td) == ReverseDiagDir(bridge_dir);
				}
			}
			if (IsTileType(tile, TileType::TunnelBridge) && !this->couple_station_dest) {
				const auto *wp = Waypoint::GetIfValid(this->dest_station_id);
				if (wp != nullptr && wp->IsInUse() && wp->bridge_ramp != INVALID_TILE && IsRailBridgeHeadTile(tile) &&
						wp->bridge_ramp == std::min(tile, GetOtherBridgeEnd(tile))) {
					return TrackdirToExitdir(td) == GetTunnelBridgeDirection(tile) &&
							this->BridgeDestinationBeforeDeckNode(tile, td, nullptr, wp);
				}
				const Station *st = Station::GetIfValid(this->dest_station_id);
				if (st != nullptr && st->platform_bridge != INVALID_TILE && IsBridge(tile) &&
						!GetBridgePlatformArea(tile, st).IsEmpty()) {
					/* A bridge-head one-way signal forbids entering from this side. The
					 * normal signal cost applies when the follower continues past the
					 * head, but reaching the station is decided here first, so honour
					 * it explicitly or the wrong side counts as a valid destination. */
					if (HasOnewaySignalBlockingTrackdir(tile, td)) return false;
					return TrackdirToExitdir(td) == GetTunnelBridgeDirection(tile) &&
							this->BridgeDestinationBeforeDeckNode(tile, td, st, nullptr);
				}
			}
			if (!HasStationTileRail(tile) || GetStationIndex(tile) != this->dest_station_id) return false;
			if (!RailPlatformPosition{tile, td}.IsPlatform()) return false;
			/* For a goto-couple order only the partner's own continuous
			 * platform strip is the destination; another platform of the same
			 * station passes the checks above but is a separate strip. */
			if (this->couple_station_dest) return IsCouplePartnerTile(Yapf().GetVehicle(), tile, TrackdirToTrack(td));
			return true;
		}

		if (this->any_depot) {
			return IsRailDepotTile(tile);
		}

		return (tile == this->dest_tile) && HasTrackdir(this->dest_trackdirs, td);
	}

	/** @copydoc CYapfBaseT::PfCalcEstimateFunc */
	inline bool PfCalcEstimate(Node &n)
	{
		if (this->dest_depot_id != DepotID::Invalid()) {
			n.estimate = n.cost;
			return true;
		}
		if (const auto *st = BaseStation::GetIfValid(this->dest_station_id); st != nullptr && st->buried_level != INT16_MIN) {
			n.estimate = n.cost;
			return true;
		}
		/* The cheap tile-based check only: the segment-scanning couple
		 * detection runs when the node is evaluated as the best node. */
		if (!this->HasDestination()) return false;
		if (this->dest_tile == INVALID_TILE || this->PfDetectDestination(n.GetLastTile(), n.GetLastTrackdir())) {
			n.estimate = n.cost;
			return true;
		}

		if (const auto *wp = Waypoint::GetIfValid(this->dest_station_id); wp != nullptr && wp->bridge_ramp != INVALID_TILE) {
			n.estimate = n.cost;
			return true;
		}
		/* A deck station has two possible destination ramps. Distance to a tile
		 * beneath the span could overestimate the cost of reaching either ramp. */
		if (const Station *st = Station::GetIfValid(this->dest_station_id); st != nullptr && st->platform_bridge != INVALID_TILE) {
			n.estimate = n.cost;
			return true;
		}
		n.estimate = n.cost + OctileDistanceCost(n.GetLastTile(), n.GetLastTrackdir(), this->dest_tile);
		assert(n.estimate >= n.parent->estimate);
		return true;
	}

	inline int TeleportCost(TileIndex cur_tile, TileIndex prev_tile)
	{
		if (this->any_depot || this->dest_tile == INVALID_TILE) return 0;
		auto calculate_distance_cost = [&](TileIndex t, int d_adjust) -> int {
			int x1 = 2 * TileX(t);
			int y1 = 2 * TileY(t);
			int x2 = 2 * TileX(this->dest_tile);
			int y2 = 2 * TileY(this->dest_tile);
			int dx = abs(x1 - x2) + d_adjust;
			int dy = abs(y1 - y2);
			int dmin = std::min(dx, dy) + d_adjust; // up to 2x track exit dir tile offsets in opposite directions
			int dxy = abs(dx - dy) + d_adjust; // "
			return dmin * YAPF_TILE_CORNER_LENGTH + (dxy - 1) * (YAPF_TILE_LENGTH / 2);
		};
		return std::max<int>(0, calculate_distance_cost(prev_tile, 8) - calculate_distance_cost(cur_tile, 0));
	}
};

template <class Types>
class CYapfDestinationTrainRailT : public CYapfDestinationRailBase {
public:
	typedef typename Types::Tpf Tpf;              ///< the pathfinder class (derived from THIS class)
	typedef typename Types::NodeList::Item Node; ///< this will be our node type
	typedef typename Node::Key Key;               ///< key to hash tables

protected:
	Order dest_order;
	const Train *couple_target_filter = nullptr;
	bool prefer_matching_speed = true;
	bool speed_preference_applied = false;

public:
	void SetCoupleSpeedPreference(bool enabled) { this->prefer_matching_speed = enabled; }
	bool HasCoupleSpeedPreference() const { return this->speed_preference_applied; }

	/** @copydoc CYapfBaseT::Yapf */
	Tpf &Yapf()
	{
		return *static_cast<Tpf *>(this);
	}

	void SetDestination(const Train *v, const Order *criteria = nullptr, const Train *only_target = nullptr)
	{
		dest_order.AssignOrder(criteria != nullptr ? *criteria : v->current_order);
		this->couple_target_filter = only_target != nullptr ? only_target->Primary() : nullptr;
		this->CYapfDestinationRailBase::SetDestination(v);
	}

	/** @copydoc CYapfBaseT::PfDetectDestinationFunc */
	inline bool PfDetectDestination(Node &n)
	{
		return this->GetCoupleDestination(n, n.GetCost()) != nullptr;
	}

	/**
	 * Coarse segment-level check used by the cost calculation. The challenger's
	 * node cost is not final yet, so only a free (or self-claimed) waiting
	 * train counts here; the exact claim comparison happens when the node is
	 * evaluated as the destination.
	 */
	inline bool PfDetectDestination(TileIndex tile, Trackdir td)
	{
		return this->PfDetectDestination(tile, td, UINT32_MAX);
	}

	/** @copydoc CYapfBaseT::PfDetectDestinationTileFunc */
	inline bool PfDetectDestination(TileIndex tile, Trackdir td, uint32_t claim_cost)
	{
		return this->GetCoupleDestination(tile, td, claim_cost) != nullptr;
	}

	Train *GetCoupleDestination(TileIndex tile, Trackdir td, uint32_t claim_cost)
	{
		if (IsRailStationTile(tile) && RailPlatformPosition{tile, td}.IsPlatform()) {
			/* Station tile: search the entire platform for a waiting train
			 * directly, without requiring a reservation. Cross-company trains
			 * that arrived via block signals do not leave reservations.
			 * All order/permission/validity checks live in the shared resolver.
			 * A waiting train already claimed by another approaching consist is
			 * not a destination unless the claim belongs to this consist. */
			return ResolveCoupleTargetStation(Yapf().GetVehicle(), tile, td, true, claim_cost, &this->dest_order, this->couple_target_filter);
		}

		if (IsTileType(tile, TileType::TunnelBridge)) {
			Train *target = ResolveCoupleTargetBridge(Yapf().GetVehicle(), tile, td, true, claim_cost, &this->dest_order, this->couple_target_filter);
			if (target != nullptr) return target;
		}

		/* Non-station tiles: require reservation as usual. */
		TrackdirBits tdb = TrackdirToTrackdirBits(td);
		if (!HasReservedTracks(tile, TrackdirBitsToTrackBits(tdb))) return nullptr;
		/* Reservation ownership may resolve a distant train. Only its physical
		 * presence on this track proves that the search has reached it. Walk the
		 * reservation only if a waiting train actually occupies the tile. */
		const Train *owner = nullptr;
		for (Train *part : VehiclesOnTile<VehicleType::Train>(tile)) {
			const Train *primary = part->Primary();
			if (!primary->current_order.IsType(OT_WAIT_COUPLE) || part->vehstatus.Test(VehState::Crashed) ||
					(this->couple_target_filter != nullptr && primary != this->couple_target_filter)) continue;
			if (part->track & TRACK_BIT_WORMHOLE) {
				if (!IsTileType(tile, TileType::TunnelBridge) || !IsTrackAcrossTunnelBridge(tile, TrackdirToTrack(td)) ||
						TileVirtXY(part->x_pos, part->y_pos) != tile) continue;
			} else if ((part->track & TrackdirBitsToTrackBits(tdb)) == TRACK_BIT_NONE) {
				continue;
			}
			if (owner == nullptr) {
				owner = GetTrainForReservation(tile, TrackdirToTrack(td));
				if (owner == nullptr) return nullptr;
			}
			if (owner->Primary() == primary) return ValidateCoupleCandidate(Yapf().GetVehicle(), part->First(), tile, true, claim_cost, &this->dest_order);
		}
		return nullptr;
	}

	Train *GetCoupleDestination(const Node &n, uint32_t claim_cost)
	{
		if (n.underground_entrance != INVALID_TILE) {
			Train *target = ResolveCoupleTargetBuried(Yapf().GetVehicle(), n.underground_entrance, true, claim_cost, &this->dest_order, this->couple_target_filter);
			if (target != nullptr) return target;
		}
		const TileIndex entrance = GetUndergroundApproach(n.GetLastTile(), n.GetLastTrackdir());
		if (entrance != INVALID_TILE) {
			Train *target = ResolveCoupleTargetBuried(Yapf().GetVehicle(), entrance, true, claim_cost, &this->dest_order, this->couple_target_filter);
			if (target != nullptr) return target;
		}
		return this->GetCoupleDestination(n.GetLastTile(), n.GetLastTrackdir(), claim_cost);
	}

	/** @copydoc CYapfBaseT::PfCalcEstimateFunc */
	inline bool PfCalcEstimate(Node &n)
	{
		n.estimate = n.cost;
		if (this->prefer_matching_speed && n.flags_u.flags_s.target_seen) {
			Train *target = this->GetCoupleDestination(n, n.GetCost());
			if (target != nullptr) {
				const uint penalty = GetCoupleSpeedPreferencePenalty(Yapf().GetVehicle(), target, &this->dest_order) * YAPF_TILE_LENGTH;
				this->speed_preference_applied |= penalty != 0;
				n.estimate = std::min<int64_t>(int64_t(n.cost) + penalty, INT_MAX);
			}
		}
		return true;
	}

	inline int TeleportCost(TileIndex cur_tile, TileIndex prev_tile)
	{
		return 0;
	}
};

#endif /* YAPF_DESTRAIL_HPP */
