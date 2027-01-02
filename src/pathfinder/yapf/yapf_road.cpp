/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file yapf_road.cpp The road pathfinding. */

#include "../../stdafx.h"
#include "yapf.hpp"
#include "yapf_node_road.hpp"
#include "../../roadstop_base.h"
#include "../../vehicle_func.h"
#include "../../depot_base.h"
#include "../../underground_road.h"

#include "../../safeguards.h"

/**
 * This used to be MAX_MAP_SIZE, but is now its own constant.
 * This is due to the addition of the extra-large maps patch,
 * which increases MAX_MAP_SIZE by several orders of magnitude.
 * This is no longer a sensible value for pathfinding as it
 * leads to major performance issues if a path is not found.
 */
const uint MAX_RV_PF_TILES = 1 << 11;

const uint MAX_RV_LEADER_TARGETS = 4;

/** Join the ordinary surface follower after a buried section, or enter an immediately adjacent mouth. */
static bool FollowRoadPortalExit(CFollowTrackRoad &follower, const RoadVehicle *v, TileIndex exit)
{
	const DiagDirection into = GetRoadPortalDirection(exit);
	if (!IsRoadPortalEntrance(v, exit, into)) return false;
	const DiagDirection outward = ReverseDiagDir(into);
	if (follower.FollowFromUndergroundExit(exit, outward)) return true;
	const TileIndex next = AddTileIndexDiffCWrap(exit, TileIndexDiffCByDiagDir(outward));
	if (!IsRoadPortalEntrance(v, next, outward)) return false;
	follower.new_tile = next;
	follower.new_td_bits = TrackdirToTrackdirBits(DiagDirToDiagTrackdir(outward));
	follower.is_station = false;
	return true;
}

template <class Types>
class CYapfCostRoadT {
public:
	typedef typename Types::Tpf Tpf; ///< pathfinder (derived from THIS class)
	typedef typename Types::TrackFollower TrackFollower; ///< track follower helper
	typedef typename Types::NodeList::Item Node; ///< this will be our node type
	typedef typename Node::Key Key; ///< key to hash tables

protected:
	int max_cost;

	CYapfCostRoadT() : max_cost(0) {};

	/** @copydoc CYapfBaseT::Yapf */
	Tpf &Yapf()
	{
		/* use two lines to avoid false-positive Undefined Behavior Sanitizer warnings when alignof(Tpf) > alignof(*this) and *this does not meet alignof(Tpf) */
		Tpf *p = static_cast<Tpf *>(this);
		return *p;
	}

	int SlopeCost(TileIndex tile, TileIndex next_tile, Trackdir)
	{
		/* height of the center of the current tile */
		int x1 = TileX(tile) * TILE_SIZE;
		int y1 = TileY(tile) * TILE_SIZE;
		int z1 = GetSlopePixelZ(x1 + TILE_SIZE / 2, y1 + TILE_SIZE / 2, true);

		/* height of the center of the next tile */
		int x2 = TileX(next_tile) * TILE_SIZE;
		int y2 = TileY(next_tile) * TILE_SIZE;
		int z2 = GetSlopePixelZ(x2 + TILE_SIZE / 2, y2 + TILE_SIZE / 2, true);

		if (z2 - z1 > 1) {
			/* Slope up */
			return Yapf().PfGetSettings().road_slope_penalty;
		}
		return 0;
	}

	/**
	 * Return one tile cost.
	 * @param tile The tile to consider.
	 * @param trackdir The direction of travel.
	 * @return The cost.
	 */
	inline int OneTileCost(TileIndex tile, Trackdir trackdir, const TrackFollower *tf)
	{
		int cost = 0;

		bool predicted_occupied = false;
		for (uint i = 0; i < MAX_RV_LEADER_TARGETS && Yapf().leader_targets[i] != INVALID_TILE; ++i) {
			if (Yapf().leader_targets[i] != tile) continue;
			cost += Yapf().PfGetSettings().road_curve_penalty;
			predicted_occupied = true;
			break;
		}

		/* set base cost */
		if (IsDiagonalTrackdir(trackdir)) {
			cost += YAPF_TILE_LENGTH;
			switch (GetTileType(tile)) {
				case TileType::Road:
					/* Increase the cost for level crossings */
					if (IsLevelCrossing(tile)) {
						cost += Yapf().PfGetSettings().road_crossing_penalty;
					}
					break;

				case TileType::Station: {
					if (IsRoadWaypoint(tile)) break;

					const RoadStop *rs = RoadStop::GetByTile(tile, GetRoadStopType(tile));
					if (IsDriveThroughStopTile(tile)) {
						/* Increase the cost for drive-through road stops */
						cost += Yapf().PfGetSettings().road_stop_penalty;
						DiagDirection dir = TrackdirToExitdir(trackdir);
						if (!RoadStop::IsDriveThroughRoadStopContinuation(tile, tile - TileOffsByDiagDir(dir))) {
							/* When we're the first road stop in a 'queue' of them we increase
							 * cost based on the fill percentage of the whole queue. */
							const RoadStop::Entry &entry = rs->GetEntry(dir);
							if (GetDriveThroughStopDisallowedRoadDirections(tile) != DRD_NONE && !tf->IsTram()) {
								cost += (entry.GetOccupied() + rs->GetEntry(ReverseDiagDir(dir)).GetOccupied()) * Yapf().PfGetSettings().road_stop_occupied_penalty / (2 * entry.GetLength());
							} else {
								cost += entry.GetOccupied() * Yapf().PfGetSettings().road_stop_occupied_penalty / entry.GetLength();
							}
						}

						if (predicted_occupied) {
							cost += Yapf().PfGetSettings().road_stop_occupied_penalty;
						}
					} else {
						/* Increase cost for filled road stops */
						cost += Yapf().PfGetSettings().road_stop_bay_occupied_penalty * (!rs->IsFreeBay(0) + !rs->IsFreeBay(1)) / 2;
						if (predicted_occupied) {
							cost += Yapf().PfGetSettings().road_stop_bay_occupied_penalty;
						}
					}

					break;
				}

				default:
					break;
			}
		} else {
			/* non-diagonal trackdir */
			cost = YAPF_TILE_CORNER_LENGTH + Yapf().PfGetSettings().road_curve_penalty;
		}
		return cost;
	}

public:
	inline void SetMaxCost(int max_cost)
	{
		this->max_cost = max_cost;
	}

	/**
	 * Called by YAPF to calculate the cost from the origin to the given node.
	 *  Calculates only the cost of given node, adds it to the parent node cost
	 *  and stores the result into Node::cost member
	 */
	inline bool PfCalcCost(Node &n, const TrackFollower *tf)
	{
		/* this is to handle the case where the starting tile is a junction custom bridge head,
		 * and we have advanced across the bridge in the initial step */
		int segment_cost = tf->tiles_skipped * YAPF_TILE_LENGTH;

		/* A buried arc is one edge: charge its length here, the tile walk below
		 * starts at the exit mouth and sees only surface road. */
		if (n.buried_entrance != INVALID_TILE) segment_cost += int{n.buried_distance} * YAPF_TILE_LENGTH;

		uint tiles = 0;
		/* start at n.key.tile / n.key.td and walk to the end of segment */
		TileIndex tile = n.key.tile;
		Trackdir trackdir = n.key.td;
		int parent_cost = (n.parent != nullptr) ? n.parent->cost : 0;

		for (;;) {
			/* The buried stop's cost is included in the arc; do not inspect the surface above it. */
			if (n.buried_goal) break;

			/* base tile cost depending on distance between edges */
			segment_cost += Yapf().OneTileCost(tile, trackdir, tf);

			const RoadVehicle *v = Yapf().GetVehicle();
			/* we have reached the vehicle's destination - segment should end here to avoid target skipping */
			if (Yapf().PfDetectDestinationTile(tile, trackdir)) break;

			/* A road portal is the end of its surface segment: whatever the map holds
			 * beyond it is buried, or belongs to another level. See PfFollowBuried(). */
			if (_unfinished_road_portals.contains(tile)) break;

			/* Finish if we already exceeded the maximum path cost (i.e. when
			 * searching for the nearest depot). */
			if (this->max_cost > 0 && (parent_cost + segment_cost) > this->max_cost) {
				return false;
			}

			/* stop if we have just entered the depot */
			if (IsRoadDepotTile(tile) && trackdir == DiagDirToDiagTrackdir(ReverseDiagDir(GetRoadDepotDirection(tile)))) {
				/* next time we will reverse and leave the depot */
				break;
			}

			/* if there are no reachable trackdirs on new tile, we have end of road */
			TrackFollower follower_local{Yapf().GetVehicle()};
			if (!follower_local.Follow(tile, trackdir)) break;

			/* A road that ends at a portal mouth looks like a dead end, and the follower
			 * answers a dead end by bouncing back over the same tile. The segment has to
			 * stop here instead: the way on is the buried section, see PfFollowBuried(). */
			if (follower_local.new_tile == tile && GetRoadPortalApproach(tile, trackdir, v) != INVALID_TILE) break;

			/* if we skipped some tunnel tiles, add their cost */
			/* with custom bridge heads, this cost must be added before checking if the segment has ended */
			segment_cost += follower_local.tiles_skipped * YAPF_TILE_LENGTH;
			tiles += follower_local.tiles_skipped + 1;

			/* if there are more trackdirs available & reachable, we are at the end of segment */
			if (KillFirstBit(follower_local.new_td_bits) != TRACKDIR_BIT_NONE) break;
			if (tiles > MAX_RV_PF_TILES) break;

			Trackdir new_td = (Trackdir)FindFirstBit(follower_local.new_td_bits);

			/* stop if RV is on simple loop with no junctions */
			if (follower_local.new_tile == n.key.tile && new_td == n.key.td) return false;

			/* add hilly terrain penalty */
			segment_cost += Yapf().SlopeCost(tile, follower_local.new_tile, trackdir);

			/* add min/max speed penalties */
			int min_speed = 0;
			int max_veh_speed = std::min<int>(v->GetDisplayMaxSpeed(), v->current_order.GetMaxSpeed() * 2);
			int max_speed = follower_local.GetSpeedLimit(&min_speed);
			if (max_speed < max_veh_speed) segment_cost += YAPF_TILE_LENGTH * (max_veh_speed - max_speed) * (4 + follower_local.tiles_skipped) / max_veh_speed;
			if (min_speed > max_veh_speed) segment_cost += YAPF_TILE_LENGTH * (min_speed - max_veh_speed);

			/* move to the next tile */
			tile = follower_local.new_tile;
			trackdir = new_td;
		}

		/* Include the final tile even when it is an immediate destination. */
		if (this->max_cost > 0 && parent_cost + segment_cost > this->max_cost) return false;

		/* save end of segment back to the node */
		n.segment_last_tile = tile;
		n.segment_last_td = trackdir;

		/* save also tile cost */
		n.cost = parent_cost + segment_cost;
		return true;
	}
};


template <class Types>
class CYapfDestinationAnyDepotRoadT {
public:
	typedef typename Types::Tpf Tpf; ///< the pathfinder class (derived from THIS class)
	typedef typename Types::TrackFollower TrackFollower;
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
		if (n.buried_goal) return true;
		return IsRoadDepotTile(n.segment_last_tile) && !Depot::IsExternalConnection(n.segment_last_tile);
	}

	DepotID GetDestinationDepot() const { return DepotID::Invalid(); }
	bool GetAnyDepotSearch() const { return true; }

	/** @copydoc CYapfBaseT::PfDetectDestinationTileFunc */
	inline bool PfDetectDestinationTile(TileIndex tile, [[maybe_unused]] Trackdir td)
	{
		return IsRoadDepotTile(tile) && !Depot::IsExternalConnection(tile);
	}

	/** @copydoc CYapfBaseT::PfCalcEstimateFunc */
	inline bool PfCalcEstimate(Node &n)
	{
		n.estimate = n.cost;
		return true;
	}
};


template <class Types>
class CYapfDestinationTileRoadT {
public:
	typedef typename Types::Tpf Tpf; ///< the pathfinder class (derived from THIS class)
	typedef typename Types::TrackFollower TrackFollower;
	typedef typename Types::NodeList::Item Node; ///< this will be our node type
	typedef typename Node::Key Key; ///< key to hash tables

protected:
	TileIndex dest_tile;
	TrackdirBits dest_trackdirs;
	StationID dest_station;
	StationType station_type;
	DepotID dest_depot = DepotID::Invalid();
	bool non_artic;

public:
	DepotID GetDestinationDepot() const { return this->dest_depot; }
	bool GetAnyDepotSearch() const { return false; }

	void SetDestination(const RoadVehicle *v)
	{
		this->dest_depot = DepotID::Invalid();
		auto set_trackdirs = [&]() {
			DiagDirection dir = v->current_order.GetRoadVehTravelDirection();
			this->dest_trackdirs = (dir == DiagDirection::Invalid) ? INVALID_TRACKDIR_BIT : TrackdirToTrackdirBits(DiagDirToDiagTrackdir(dir));
		};
		if (v->current_order.IsType(OT_GOTO_STATION)) {
			this->SetDestinationStation(v, v->current_order.GetDestination().ToStationID(),
					v->current_order.GetRoadVehTravelDirection(), v->tile);
		} else if (v->current_order.IsType(OT_GOTO_WAYPOINT)) {
			this->dest_station   = v->current_order.GetDestination().ToStationID();
			set_trackdirs();
			this->station_type   = StationType::RoadWaypoint;
			this->dest_tile      = CalcClosestStationTile(this->dest_station, v->tile, this->station_type);
			this->non_artic      = !v->HasArticulatedPart();
		} else {
			this->dest_station   = StationID::Invalid();
			const Depot *buried = v->current_order.IsType(OT_GOTO_DEPOT) ? GetOrderedBuriedRoadDepot(v->current_order) : nullptr;
			if (buried != nullptr) {
				this->dest_depot = buried->index;
				this->dest_tile = buried->xy;
				this->dest_trackdirs = INVALID_TRACKDIR_BIT;
			} else {
				this->dest_tile      = (v->dest_tile == INVALID_TILE) ? TileIndex{} : v->dest_tile;
				this->dest_trackdirs = GetTileTrackdirBits(this->dest_tile, TransportType::Road, GetRoadTramType(v->roadtype));
			}
		}
	}

	/**
	 * Drive to a station, measured from a reference tile of our own choosing rather than from the
	 * vehicle's own tile. This is what a carried road vehicle needs: it is put down at a station, but
	 * the leg it cares about is the one *after* that station, which is not the order it is executing.
	 * @param v                the road vehicle the path is for
	 * @param station          the station to drive to
	 * @param travel_direction direction the vehicle must be travelling in on arrival
	 * @param reference        tile the distance to the station is measured from
	 */
	void SetDestinationStation(const RoadVehicle *v, StationID station, DiagDirection travel_direction, TileIndex reference)
	{
		this->dest_depot     = DepotID::Invalid();
		this->dest_station   = station;
		this->dest_trackdirs = (travel_direction == DiagDirection::Invalid) ? INVALID_TRACKDIR_BIT : TrackdirToTrackdirBits(DiagDirToDiagTrackdir(travel_direction));
		this->station_type   = v->IsBus() ? StationType::Bus : StationType::Truck;
		this->dest_tile      = CalcClosestStationTile(this->dest_station, reference, this->station_type);
		this->non_artic      = !v->HasArticulatedPart();
	}

	const Station *GetDestinationStation() const
	{
		return this->dest_station != StationID::Invalid() ? Station::GetIfValid(this->dest_station) : nullptr;
	}

	DiagDirection GetDestinationTravelDirection() const
	{
		return this->dest_trackdirs == INVALID_TRACKDIR_BIT ? DiagDirection::Invalid : TrackdirToExitdir(FindFirstTrackdir(this->dest_trackdirs));
	}

protected:
	/** @copydoc CYapfBaseT::Yapf */
	Tpf &Yapf()
	{
		return *static_cast<Tpf *>(this);
	}

public:
	/** @copydoc CYapfBaseT::PfDetectDestinationFunc */
	inline bool PfDetectDestination(Node &n)
	{
		if (n.buried_goal) return true;
		return this->PfDetectDestinationTile(n.segment_last_tile, n.segment_last_td);
	}

	/** @copydoc CYapfBaseT::PfDetectDestinationTileFunc */
	inline bool PfDetectDestinationTile(TileIndex tile, Trackdir td)
	{
		if (this->dest_station != StationID::Invalid()) {
			/* Deck tiles are skipped by the track follower, so a bridge stop can only
			 * be recognised at the ramp the vehicle enters the bridge through. */
			if (IsTileType(tile, TileType::TunnelBridge) &&
					GetTunnelBridgeTransportType(tile) == TransportType::Road &&
					TrackdirToExitdir(td) == GetTunnelBridgeDirection(tile)) {
				const Station *st = Station::GetIfValid(this->dest_station);
				if (st != nullptr) {
					const auto stop = GetBridgeRoadStopFromRamp(tile, st);
					const StationType stop_type = stop.type == RoadStopType::Bus ? StationType::Bus : StationType::Truck;
					if (stop.rs != nullptr && this->station_type == stop_type &&
							(this->dest_trackdirs == INVALID_TRACKDIR_BIT || HasTrackdir(this->dest_trackdirs, td))) return true;
				}
			}
			return IsTileType(tile, TileType::Station) &&
				GetStationIndex(tile) == this->dest_station &&
				(this->station_type == GetStationType(tile)) &&
				(this->non_artic || IsDriveThroughStopTile(tile)) &&
				(this->dest_trackdirs == INVALID_TRACKDIR_BIT ||
				(IsDriveThroughStopTile(tile) ? HasTrackdir(this->dest_trackdirs, td) : HasTrackdir(this->dest_trackdirs, DiagDirToDiagTrackdir(ReverseDiagDir(GetBayRoadStopDir(tile))))));
		}

		if (this->dest_depot != DepotID::Invalid()) return false;
		return tile == this->dest_tile && HasTrackdir(this->dest_trackdirs, td);
	}

	/** @copydoc CYapfBaseT::PfCalcEstimateFunc */
	inline bool PfCalcEstimate(Node &n)
	{
		if (this->PfDetectDestination(n)) {
			n.estimate = n.cost;
			return true;
		}

		n.estimate = n.cost + OctileDistanceCost(n.segment_last_tile, n.segment_last_td, this->dest_tile);
		assert(n.estimate >= n.parent->estimate);
		return true;
	}
};

template <class Types>
class CYapfFollowRoadT {
public:
	typedef typename Types::Tpf Tpf; ///< the pathfinder class (derived from THIS class)
	typedef typename Types::TrackFollower TrackFollower;
	typedef typename Types::NodeList::Item Node; ///< this will be our node type
	typedef typename Node::Key Key; ///< key to hash tables

protected:
	/** @copydoc CYapfBaseT::Yapf */
	inline Tpf &Yapf()
	{
		return *static_cast<Tpf *>(this);
	}

public:

	/** @copydoc CYapfBaseT::PfFollowNodeFunc */
	inline void PfFollowNode(Node &old_node)
	{
		if (old_node.buried_goal) return;
		const RoadVehicle *v = Yapf().GetVehicle();
		const TileIndex tile = old_node.segment_last_tile;
		const Trackdir td = old_node.segment_last_td;
		TrackFollower follower{v};
		if (!_unfinished_road_portals.contains(tile)) {
			if (follower.Follow(tile, td)) Yapf().AddMultipleNodes(&old_node, follower);
		} else if (TrackdirToExitdir(td) == ReverseDiagDir(GetRoadPortalDirection(tile))) {
			if (FollowRoadPortalExit(follower, v, tile)) Yapf().AddMultipleNodes(&old_node, follower);
			return;
		}
		this->PfFollowBuried(old_node);
	}

	/**
	 * A surface mouth is one edge in YAPF: the buried section is not expanded,
	 * only its length is charged. Every reachable mouth becomes a child node,
	 * exactly as rail does with its underground arcs.
	 */
	inline void PfFollowBuried(Node &old_node)
	{
		const RoadVehicle *v = Yapf().GetVehicle();
		if (v == nullptr) return;
		const TileIndex entrance = GetRoadPortalApproach(old_node.segment_last_tile, old_node.segment_last_td, v);
		if (entrance == INVALID_TILE) return;
		const DiagDirection into = GetRoadPortalDirection(entrance);
		/* Only the tile-destination search looks for stations or named depots. */
		const Station *goal = nullptr;
		DiagDirection goal_direction = DiagDirection::Invalid;
		DepotID goal_depot = DepotID::Invalid();
		if constexpr (requires { Yapf().GetDestinationStation(); }) {
			goal = Yapf().GetDestinationStation();
			if (goal != nullptr) goal_direction = Yapf().GetDestinationTravelDirection();
		}
		if constexpr (requires { Yapf().GetDestinationDepot(); }) goal_depot = Yapf().GetDestinationDepot();
		bool any_depot = false;
		if constexpr (requires { Yapf().GetAnyDepotSearch(); }) any_depot = Yapf().GetAnyDepotSearch();
		const auto network = FindBuriedRoadConnections(v, entrance, INT16_MIN, into, goal, INVALID_TILE, goal_direction, goal_depot);
		if (network.goal != INVALID_TILE) {
			TrackFollower target{v};
			target.FollowToBuriedGoal(network.goal, DiagDirToDiagTrackdir(network.goal_direction));
			Yapf().AddMultipleNodes(&old_node, target, [&](Node &n) {
				n.buried_entrance = entrance;
				n.buried_exit = network.goal;
				n.buried_distance = static_cast<uint16_t>(network.goal_distance + (entrance != old_node.segment_last_tile));
				n.buried_depot = network.goal_depot;
				n.buried_goal = true;
			});
		}
		if (any_depot) {
			const auto reach = FindNearestBuriedRoadDepot(v, entrance, INT16_MIN, into);
			if (reach.depot != DepotID::Invalid()) {
				TrackFollower target{v};
				target.FollowToBuriedGoal(reach.tile, DiagDirToDiagTrackdir(reach.direction));
				Yapf().AddMultipleNodes(&old_node, target, [&](Node &n) {
					n.buried_entrance = entrance;
					n.buried_exit = reach.tile;
					n.buried_distance = static_cast<uint16_t>(reach.distance + (entrance != old_node.segment_last_tile));
					n.buried_depot = reach.depot;
					n.buried_goal = true;
				});
			}
		}
		for (const auto &[exit, distance] : network.exits) {
			TrackFollower onward{v};
			if (!FollowRoadPortalExit(onward, v, exit)) continue;
			Yapf().AddMultipleNodes(&old_node, onward, [&](Node &n) {
				n.buried_entrance = entrance;
				n.buried_exit = exit;
				n.buried_distance = static_cast<uint16_t>(distance + (entrance != old_node.segment_last_tile));
			});
		}
	}

	/** @copydoc CYapfBaseT::TransportTypeCharFunc */
	inline char TransportTypeChar() const
	{
		return 'r';
	}

	static Trackdir stChooseRoadTrack(const RoadVehicle *v, TileIndex tile, DiagDirection enterdir, bool &path_found, RoadVehPathCache &path_cache)
	{
		Tpf pf;
		return pf.ChooseRoadTrack(v, tile, enterdir, path_found, path_cache);
	}

	/**
	 * How expensive it is to drive from a road tile to a station. Unlike ChooseRoadTrack() this
	 * neither reads nor writes anything of the vehicle: no path cache, no "pathfinder lost" handling.
	 * It exists to compare several possible starting points (e.g. the road stops a carried road
	 * vehicle could be put down at) cheaply.
	 * @param v                the road vehicle the path is for
	 * @param tile             the road tile to start from
	 * @param enterdir         diagonal direction the vehicle enters that tile from
	 * @param station          the station to drive to
	 * @param travel_direction direction the vehicle must be travelling in on arrival
	 * @param max_nodes        node budget for this search
	 * @param cost            [out] cost of the path, only valid when this returns true
	 * @return whether the station was reached; false means the node budget ran out or there is no
	 *         path at all, and \a cost then does not describe the distance to the station
	 */
	static bool stProbeToStation(const RoadVehicle *v, TileIndex tile, DiagDirection enterdir, StationID station,
			DiagDirection travel_direction, int max_nodes, int &cost)
	{
		Tpf pf;
		return pf.ProbeToStation(v, tile, enterdir, station, travel_direction, max_nodes, cost);
	}

	inline bool ProbeToStation(const RoadVehicle *v, TileIndex tile, DiagDirection enterdir, StationID station,
			DiagDirection travel_direction, int max_nodes, int &cost)
	{
		cost = 0;

		TrackdirBits src_trackdirs = GetTrackdirBitsForRoad(tile, GetRoadTramType(v->roadtype));
		src_trackdirs &= DiagdirReachesTrackdirs(enterdir);
		if (src_trackdirs == TRACKDIR_BIT_NONE) return false;

		Yapf().SetOrigin(tile, src_trackdirs);
		Yapf().SetDestinationStation(v, station, travel_direction, tile);
		Yapf().SetMaxSearchNodes(max_nodes);
		Yapf().leader_targets[0] = INVALID_TILE;

		/* Whether the station was really reached decides whether the cost means anything: when the
		 * node budget runs out first, GetBestNode() is the best *partial* path, and how expensive that
		 * is says more about how far the search got than about how far away the station is. */
		if (!Yapf().FindPath(v)) return false;

		Node *node = Yapf().GetBestNode();
		if (node == nullptr) return false;
		cost = node->GetCost();
		return true;
	}

	inline Trackdir ChooseRoadTrack(const RoadVehicle *v, TileIndex tile, DiagDirection enterdir, bool &path_found, RoadVehPathCache &path_cache)
	{
		/* Handle special case - when next tile is destination tile.
		 * However, when going to a station the (initial) destination
		 * tile might not be a station, but a junction, in which case
		 * this method forces the vehicle to jump in circles. */
		if (tile == v->dest_tile && !v->current_order.IsType(OT_GOTO_STATION)) {
			/* choose diagonal trackdir reachable from enterdir */
			return DiagDirToDiagTrackdir(enterdir);
		}
		/* our source tile will be the next vehicle tile (should be the given one) */
		TileIndex src_tile = tile;
		/* get available trackdirs on the start tile */
		TrackdirBits src_trackdirs = GetTrackdirBitsForRoad(tile, GetRoadTramType(v->roadtype));
		if (src_trackdirs == TRACKDIR_BIT_NONE && IsRoadPortalEntrance(v, tile, enterdir)) {
			/* The vehicle stands on a mouth: the only way on is into the buried section. */
			src_trackdirs = TrackdirToTrackdirBits(DiagDirToDiagTrackdir(enterdir));
		}
		/* select reachable trackdirs only */
		src_trackdirs &= DiagdirReachesTrackdirs(enterdir);

		/* set origin and destination nodes */
		Yapf().SetOrigin(src_tile, src_trackdirs);
		Yapf().SetDestination(v);

		bool multiple_targets = false;
		TileArea non_cached_area;
		const Station *st = Yapf().GetDestinationStation();
		if (st) {
			const RoadStop *stop = st->GetPrimaryRoadStop(v);
			if (stop != nullptr && (stop->IsDriveThroughStop() || stop->GetNextRoadStop(v) != nullptr)) {
				multiple_targets = true;
				non_cached_area = v->IsBus() ? st->bus_station : st->truck_station;
				non_cached_area.Expand(YAPF_ROADVEH_PATH_CACHE_DESTINATION_LIMIT);
			}
		}

		Yapf().leader_targets[0] = INVALID_TILE;
		if (multiple_targets && non_cached_area.Contains(tile)) {
			/* Destination station has at least 2 usable road stops, or first is a drive-through stop,
			 * check for other vehicles heading to the same destination directly in front */
			for (uint i = 1; i < MAX_RV_LEADER_TARGETS; ++i) {
				Yapf().leader_targets[i] = INVALID_TILE;
			}

			const RoadVehicle *origin_vehicle = v;
			for (const RoadVehicle *u : VehiclesOnTile<VehicleType::Road>(tile)) {
				const RoadVehicle *front = u->First();
				if (front == origin_vehicle) continue;

				/* only consider vehicles going to the same station as us */
				if (!front->current_order.IsType(OT_GOTO_STATION) || origin_vehicle->current_order.GetDestination() != front->current_order.GetDestination()) continue;

				TileIndex ti = u->tile + TileOffsByDir(u->direction);

				auto &targets = Yapf().leader_targets;
				for (uint i = 0; i < MAX_RV_LEADER_TARGETS; i++) {
					if (targets[i] == INVALID_TILE) {
						targets[i] = ti;
						break;
					}
					if (targets[i] == ti) {
						break;
					}
				}
			}
		}

		/* find the best path */
		path_found = Yapf().FindPath(v);

		/* if path not found - return INVALID_TRACKDIR */
		Trackdir next_trackdir = INVALID_TRACKDIR;
		Node *node = Yapf().GetBestNode();
		if (node != nullptr) {
			/* path was found or at least suggested
			 * walk through the path back to its origin */
			while (node->parent != nullptr) {
				if (node->buried_entrance != INVALID_TILE) {
					/* The buried arc is one YAPF edge; expand it back into physical
					 * tiles so the controller can drive through it tile by tile:
					 * the mouth, then the buried tiles, then the surface again. */
						const DiagDirection into = GetRoadPortalDirection(node->buried_entrance);
						const auto network = node->buried_goal ?
								FindBuriedRoadConnections(v, node->buried_entrance, INT16_MIN, into,
										Yapf().GetDestinationStation(), INVALID_TILE, Yapf().GetDestinationTravelDirection(), node->buried_depot) :
								FindBuriedRoadConnections(v, node->buried_entrance, INT16_MIN, into, nullptr, node->buried_exit);
						if (!network.route.empty()) {
						if (!node->buried_goal && node->GetIsChoice()) {
							path_cache.push_front(node->GetTile(), node->GetTrackdir(), INT16_MIN);
						}
						for (auto it = network.route.rbegin(); it != network.route.rend(); ++it) {
							path_cache.push_front(it->tile, DiagDirToDiagTrackdir(it->direction), it->entry_level);
						}
						path_cache.push_front(node->buried_entrance, DiagDirToDiagTrackdir(into), INT16_MIN);
					} else if (node->GetIsChoice()) {
						path_cache.push_front(node->GetTile(), node->GetTrackdir(), INT16_MIN);
					}
				} else if (node->GetIsChoice()) {
					path_cache.push_front(node->GetTile(), node->GetTrackdir(), INT16_MIN);
				}
				node = node->parent;
			}
			/* return trackdir from the best origin node (one of start nodes) */
			Node &best_next_node = *node;
			assert(best_next_node.GetTile() == tile);
			next_trackdir = best_next_node.GetTrackdir();
			/* remove last element for the special case when tile == dest_tile */
			if (path_found && !path_cache.empty() && tile == v->dest_tile) {
				path_cache.pop_back();
			}
			path_cache.layout_ctr = _road_layout_change_counter;

			/* Check if target is a station, and cached path ends within 8 tiles of the dest tile */
			if (multiple_targets) {
				/* Destination station has at least 2 usable road stops, or first is a drive-through stop,
				 * trim end of path cache within a number of tiles of road stop tile area */
				while (!path_cache.empty() && non_cached_area.Contains(path_cache.back_tile())) {
					path_cache.pop_back();
				}
			}
		}
		return next_trackdir;
	}

	static uint stCostToOrderFromPortal(const RoadVehicle *v, TileIndex tile, DiagDirection outward)
	{
		Tpf pf;
		pf.SetOrigin(tile, TrackdirToTrackdirBits(DiagDirToDiagTrackdir(outward)));
		pf.SetDestination(v);
		pf.leader_targets[0] = INVALID_TILE;
		return pf.FindPath(v) ? static_cast<uint>(pf.GetBestNode()->cost) : UINT_MAX;
	}

	static FindDepotData stFindNearestDepot(const RoadVehicle *v, TileIndex tile, Trackdir td, int max_distance)
	{
		Tpf pf;
		return pf.FindNearestDepot(v, tile, td, max_distance);
	}

	/**
	 * Find the best depot for a road vehicle.
	 * @param v Vehicle
	 * @param tile Tile of the vehicle.
	 * @param td Trackdir of the vehicle.
	 * @param max_distance max length (penalty) for paths.
	 * @return Information about the result of the search.
	 */
	inline FindDepotData FindNearestDepot(const RoadVehicle *v, TileIndex tile, Trackdir td, int max_distance)
	{
		/* Set origin. */
		Yapf().SetOrigin(tile, TrackdirToTrackdirBits(td));
		Yapf().SetMaxCost(max_distance);
		Yapf().leader_targets[0] = INVALID_TILE;

		/* Find the best path and return if no depot is found. */
		if (!Yapf().FindPath(v)) return FindDepotData();

		/* Return the cost of the best path and its depot. */
		Node *n = Yapf().GetBestNode();
		FindDepotData result(n->segment_last_tile, n->cost);
		result.buried_depot = n->buried_depot;
		return result;
	}
};

template <class Tpf_, template <class Types> class Tdestination>
struct CYapfRoad_TypesT {
	typedef CYapfRoad_TypesT<Tpf_, Tdestination>  Types;

	typedef Tpf_                              Tpf;
	typedef CFollowTrackRoad                  TrackFollower;
	typedef CRoadNodeList                     NodeList;
	typedef RoadVehicle                       VehicleType;
	typedef CYapfBaseT<Types>                 PfBase;
	typedef CYapfFollowRoadT<Types>           PfFollow;
	typedef CYapfOriginTileT<Types>           PfOrigin;
	typedef Tdestination<Types>               PfDestination;
	typedef CYapfSegmentCostCacheNoneT<Types> PfCache;
	typedef CYapfCostRoadT<Types>             PfCost;
};

template <class Types>
struct CYapfRoadCommon : CYapfT<Types> {
	TileIndex leader_targets[MAX_RV_LEADER_TARGETS]; ///< the tiles targeted by vehicles in front of the current vehicle
};

struct CYapfRoad : CYapfRoadCommon<CYapfRoad_TypesT<CYapfRoad, CYapfDestinationTileRoadT>> {};

struct CYapfRoadAnyDepot : CYapfRoadCommon<CYapfRoad_TypesT<CYapfRoadAnyDepot, CYapfDestinationAnyDepotRoadT>> {};


Trackdir YapfRoadVehicleChooseTrack(const RoadVehicle *v, TileIndex tile, DiagDirection enterdir, TrackdirBits trackdirs, bool &path_found, RoadVehPathCache &path_cache)
{
	Trackdir td_ret = CYapfRoad::stChooseRoadTrack(v, tile, enterdir, path_found, path_cache);

	return (td_ret != INVALID_TRACKDIR) ? td_ret : (Trackdir)FindFirstBit(trackdirs);
}

bool YapfRoadVehicleProbeToStation(const RoadVehicle *v, TileIndex tile, DiagDirection enterdir, StationID station,
		DiagDirection travel_direction, int max_nodes, int &cost)
{
	return CYapfRoad::stProbeToStation(v, tile, enterdir, station, travel_direction, max_nodes, cost);
}

TileIndex YapfRoadVehicleChooseBuriedExit(const RoadVehicle *v, const std::map<TileIndex, uint> &exits)
{
	TileIndex best_exit = INVALID_TILE;
	uint best_cost = UINT_MAX;
	for (const auto &[exit, distance] : exits) {
		const uint underground_cost = distance * YAPF_TILE_LENGTH;
		if (underground_cost >= best_cost) continue;
		const uint surface_cost = CYapfRoad::stCostToOrderFromPortal(v, exit, ReverseDiagDir(GetRoadPortalDirection(exit)));
		if (surface_cost < best_cost - underground_cost) {
			best_cost = underground_cost + surface_cost;
			best_exit = exit;
		}
	}
	return best_exit;
}

FindDepotData YapfRoadVehicleFindNearestDepot(const RoadVehicle *v, int max_distance)
{
	const TileIndex tile = v->tile;
	const Trackdir trackdir = v->GetVehicleTrackdir();
	if (!IsValidTrackdir(trackdir)) return FindDepotData();
	const DiagDirection travel = TrackdirToExitdir(trackdir);
	if (v->buried_level != INT16_MIN || IsRoadPortalEntrance(v, tile, travel)) {
		/* Surface depot tiles directly above a buried vehicle are not its origin.
		 * Resume the normal directed road search at each reachable surface mouth. */
		const auto network = FindBuriedRoadConnections(v, tile, v->buried_level, travel);
		FindDepotData best;
		const auto reach = FindNearestBuriedRoadDepot(v, tile, v->buried_level, travel);
		if (reach.depot != DepotID::Invalid()) {
			const uint cost = reach.distance * YAPF_TILE_LENGTH;
			if (max_distance <= 0 || cost <= static_cast<uint>(max_distance)) {
				best = FindDepotData(reach.tile, cost);
				best.buried_depot = reach.depot;
			}
		}
		for (const auto &[exit, distance] : network.exits) {
			const uint underground_cost = distance * YAPF_TILE_LENGTH;
			const int remaining = max_distance > 0 ? max_distance - static_cast<int>(underground_cost) : 0;
			if ((max_distance > 0 && remaining <= 0) || underground_cost >= best.best_length) continue;
			const Trackdir outward = DiagDirToDiagTrackdir(ReverseDiagDir(GetRoadPortalDirection(exit)));
			FindDepotData depot = CYapfRoadAnyDepot::stFindNearestDepot(v, exit, outward, remaining);
			if (depot.best_length < best.best_length - underground_cost) {
				depot.best_length += underground_cost;
				best = depot;
			}
		}
		return best;
	}

	if (_unfinished_road_portals.contains(tile) && IsRoadPortalEntrance(v, tile, ReverseDiagDir(travel))) {
		return CYapfRoadAnyDepot::stFindNearestDepot(v, tile, trackdir, max_distance);
	}
	if (!HasTrackdir(GetTrackdirBitsForRoad(tile, GetRoadTramType(v->roadtype)), trackdir)) return FindDepotData();
	return CYapfRoadAnyDepot::stFindNearestDepot(v, tile, trackdir, max_distance);
}

FindDepotData YapfRoadVehicleFindNearestDepotFrom(const RoadVehicle *v, TileIndex tile, Trackdir td, int max_distance)
{
	if (!IsValidTile(tile) || !IsValidTrackdir(td) ||
			!HasTrackdir(GetTrackdirBitsForRoad(tile, GetRoadTramType(v->roadtype)), td)) return FindDepotData();

	return CYapfRoadAnyDepot::stFindNearestDepot(v, tile, td, max_distance);
}
