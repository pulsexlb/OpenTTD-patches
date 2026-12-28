/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file yapf_rail.cpp The rail pathfinding. */

#include "../../stdafx.h"

#include "yapf.hpp"
#include "yapf_cache.h"
#include "yapf_node_rail.hpp"
#include "yapf_costrail.hpp"
#include "yapf_destrail.hpp"
#include "../../viewport_func.h"
#include "../../newgrf_station.h"
#include "../../tracerestrict.h"
#include "../../debug.h"
#include "../../underground_reservation.h"
#include "../../underground_detector.h"
#include "../../scope.h"
#include "../../misc/dbg_helpers.h"

#include "../../safeguards.h"

/* Station platform reservation repair, defined in train_cmd.cpp. */
bool TryClearOrphanedStationPlatform(TileIndex tile);
bool TryClearDetachedTurnback(const Train *train, TileIndex platform, Trackdir td);

#if defined(UNIX) && defined(__GLIBC__)
#include <unistd.h>
#endif

template <class Tpf>
static YapfRailRoute YapfBuildRailRoute(const Train *v, Tpf &pf, bool found, uint max_path_steps, const YapfRailRouteFilter &export_end = {});

static Trackdir YapfChooseNativeRailRoute(const Train *v, TileIndex tile, DiagDirection enterdir, TrackBits tracks,
		bool &path_found, bool reserve_track, PBSTileInfo *target, TileIndex *dest);

/** A save from before the continuous-reservation fix may retain two booked
 * crossings while the native link between them was rolled back. Reuse only
 * the exact, signal-free final crossing from the preceding unjoined outlet.
 * Native PBS still has to reserve every intervening rail and check the stop. */
static bool CanRejoinBookedCrossing(const Train *train, TileIndex origin, const std::vector<UndergroundRouteStep> &route)
{
	const auto &ahead = train->lookahead;
	if (!ahead || !ahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach) ||
			ahead->reservation_end_tile != origin || route.empty()) return false;
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto it = claims.find(train->index);
	if (it == claims.end()) return false;
	const auto &path = it->second;
	if (path.end != path.route.size() || path.first + route.size() >= path.end ||
			!IsBuriedPortalExit(route.back()) || path.HasJoinedExit(route.back().tile) || path.HasJoinedExit(origin)) return false;

	const size_t start = path.end - route.size();
	const auto &previous = path.route[start - 1];
	if (!IsBuriedPortalExit(previous) || previous.tile != origin || previous.direction != ahead->reservation_end_trackdir) return false;
	for (size_t i = 0; i < route.size(); ++i) {
		const auto &step = route[i];
		const auto &held = path.route[start + i];
		if (step.tile != held.tile || step.direction != held.direction ||
				step.entry_level != held.entry_level || step.exit_level != held.exit_level) return false;
		const auto *rail = FindExtraplanarRailPiece(step);
		if (rail != nullptr && HasBit(rail->signals, step.direction)) return false;
	}
	return true;
}

template <typename Tpf> void DumpState(Tpf &pf1, Tpf &pf2)
{
	DumpTarget dmp1, dmp2;
	pf1.DumpBase(dmp1);
	pf2.DumpBase(dmp2);

#if defined(UNIX) && defined(__GLIBC__)
	static unsigned int num = 0;
	int pid = getpid();
	std::string fn1;
	std::string fn2;
	std::optional<FileHandle> f1;
	std::optional<FileHandle> f2;
	for(;;) {
		fn1 = fmt::format("yapf-{}-{}-1.txt", pid, num);
		f1 = FileHandle::Open(fn1, "wx");
		if (!f1.has_value() && errno == EEXIST) {
			num++;
			continue;
		}
		fn2 = fmt::format("yapf-{}-{}-2.txt", pid, num);
		f2 = FileHandle::Open(fn2, "w");
		num++;
		break;
	}
	Debug(desync, 0, "Dumping YAPF state to {} and {}", fn1, fn2);
#else
	auto f1 = FileHandle::Open("yapf1.txt", "wt");
	auto f2 = FileHandle::Open("yapf2.txt", "wt");
#endif
	assert(f1.has_value());
	assert(f2.has_value());
	fwrite(dmp1.output_buffer.data(), 1, dmp1.output_buffer.size(), *f1);
	fwrite(dmp2.output_buffer.data(), 1, dmp2.output_buffer.size(), *f2);
}

template <class Node>
struct CYapfReserveTrackSafePositionNodes {
	static inline std::vector<Node *> safe_position_nodes;
};

template <class Types>
class CYapfReserveTrack {
public:
	typedef typename Types::Tpf Tpf; ///< the pathfinder class (derived from THIS class)
	typedef typename Types::TrackFollower TrackFollower;
	typedef typename Types::NodeList::Item Node; ///< this will be our node type

protected:
	/** @copydoc CYapfBaseT::Yapf */
	inline Tpf &Yapf()
	{
		return *static_cast<Tpf *>(this);
	}

private:
	TileIndex res_dest_tile;   ///< The reservation target tile
	Trackdir res_dest_td;      ///< The reservation target trackdir
	Node *res_dest_node;       ///< The reservation target node
	TileIndex res_fail_tile;   ///< The tile where the reservation failed
	Trackdir res_fail_td;      ///< The trackdir where the reservation failed
	TileIndex origin_tile;     ///< Tile our reservation will originate from

	bool FindSafePositionProc(TileIndex tile, Trackdir td)
	{
		if (IsSafeWaitingPosition(Yapf().GetVehicle(), tile, td, true, !TrackFollower::Allow90degTurns())) {
			this->res_dest_tile = tile;
			this->res_dest_td = td;
			return false;   // Stop iterating segment
		}
		return true;
	}

	bool FindSafeCouplePositionProc(TileIndex tile, Trackdir td)
	{
		if (IsRailDepotTile(tile)) return false;

		/* Reaching a tile occupied by the wait-for-couple partner IS the
		 * destination -- do not try to reserve its tiles. */
		for (const Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
			if (IsTrainInUndergroundLayer(t)) continue;
			if ((!IsDiagonalRailStationTile(tile) || HasBit(t->track, TrackdirToTrack(td))) &&
					ValidateCoupleCandidate(Yapf().GetVehicle(), t->First(), tile, true) != nullptr) return true;
		}
		TrackdirBits tdb = TrackdirToTrackdirBits(td);
		TrackBits tracks = TrackdirBitsToTrackBits(tdb);

		/* For station tiles, search for a waiting train directly across the
		 * entire platform, without requiring a reservation. Block signals do
		 * not create reservations, but a train waiting for coupling is a valid
		 * safe position regardless. */
		if (IsRailStationTile(tile) && RailPlatformPosition{tile, td}.IsPlatform()) {
			Train *best = nullptr;
			Train *second_best = nullptr;
			auto check_train_on_tile = [&](TileIndex t, Track track) {
				for (Train *tr : VehiclesOnTile<VehicleType::Train>(t)) {
					if (IsTrainInUndergroundLayer(tr)) continue;
					if (tr->vehstatus.Test(VehState::Crashed) || tr->Primary()->vehstatus.Test(VehState::Stopped)) continue;
					if (tr->track == TRACK_BIT_WORMHOLE || HasBit(tr->track, track)) {
						Train *head = tr->Primary();
						if (best != nullptr && head->index != best->index) second_best = head;
						if (best == nullptr || head->index < best->index) best = head;
					}
				}
			};
			const RailPlatformPosition end{tile, ReverseTrackdir(td)};
			for (auto p = end; p.IsContinuationOf(end); p = p.Next()) check_train_on_tile(p.tile, p.GetTrack());
			if (best != nullptr) {
				Vehicle *other_train = nullptr;
				FollowTrainReservation(best, &other_train);
				if (other_train != nullptr && other_train != best) {
					return false;
				}
			}
		} else if (HasReservedTracks(tile, tracks)) {
			Train *best = nullptr;
			Train *second_best = nullptr;
			auto check_train_on_tile = [&](TileIndex t) {
				for (Train *tr : VehiclesOnTile<VehicleType::Train>(t)) {
					if (IsTrainInUndergroundLayer(tr)) continue;
					if (tr->vehstatus.Test(VehState::Crashed) || tr->Primary()->vehstatus.Test(VehState::Stopped)) continue;
					if (tr->track == TRACK_BIT_WORMHOLE || HasBit((TrackBits)tr->track, TrackdirToTrack(td))) {
						Train *head = tr->Primary();
						if (best != nullptr && head->index != best->index) second_best = head;
						if (best == nullptr || head->index < best->index) best = head;
					}
				}
			};
			check_train_on_tile(tile);
			if (best != nullptr) {
				Vehicle *other_train = nullptr;
				FollowTrainReservation(best, &other_train);
				if (other_train != nullptr && other_train != best) {
					return false;
				}
			}
		} else if (GetReservedTrackbits(tile) != TRACK_BIT_NONE) {
			if (!TryReserveRailTrack(tile, TrackdirToTrack(td))) {
				return false;
			}
			UnreserveRailTrack(tile, TrackdirToTrack(td));
		}
		return true;
	}

	/**
	 * Reserve a railway platform. Tile contains the failed tile on abort.
	 * @param tile The start tile.
	 * @param dir The direction to reserve further tiles in.
	 * @return \c true iff reservation succeeded.
	 */
	bool ReserveRailStationPlatform(TileIndex tile, Trackdir td)
	{
		const RailPlatformPosition start{tile, ReverseTrackdir(td)};
		const Train *v = Yapf().GetVehicle();
		const bool couple = v->current_order.IsType(OT_GOTO_COUPLE);
		/* Every tile walked below belongs to the same continuous platform strip
		 * as \a start, so whether that strip is the couple partner's can be
		 * decided once instead of per tile (IsCouplePartnerTile walks the whole
		 * strip each call). */
		const bool partner_strip = couple && IsCouplePartnerTile(v, start.tile, start.GetTrack());
		/* The partner's own tiles are the contact point, not a safe waiting
		 * area. A foreign consist there is only in the way when the approach
		 * walk says the route is blocked, i.e. it sits between us and the
		 * contact end. When the approach is clear such a consist is behind the
		 * contact end -- a train queued on the far side of a long platform --
		 * and blocking on it strands a perfectly reachable partner. The walk is
		 * the same one used to rank candidates; here it only tightens the
		 * reservation, it never drops the claimed target. */
		const bool approach_clear = couple && IsCoupleApproachPathClear(v);

		/* Tiles of the claimed couple partner's own platform are shared: the
		 * partner's arrival reservation covers the whole strip, also the empty
		 * tiles in front of and behind its body. Any other reservation on the
		 * platform (another train standing in the same block) still blocks.
		 *
		 * A foreign consist standing on the part of the platform between us and
		 * the partner also blocks. Tiles on the far side of the partner are not
		 * travelled, so they are exempt: the walk goes from the far end towards
		 * the origin, so only tiles from the partner onwards are checked. */
		bool seen_partner = false;
		for (auto p = start; p.IsContinuationOf(start) && (p.tile == tile || p.tile != this->origin_tile); p = p.Next()) {
			const Track track = p.GetTrack();
			const Track occupancy_track = IsDiagonalRailStationTile(p.tile) ? track : INVALID_TRACK;
			const bool on_partner = partner_strip && IsCouplePartnerVehicleTile(v, p.tile, occupancy_track);
			if (on_partner) seen_partner = true;
			/* A foreign consist standing on a tile we reserve is in the way. On the
			 * partner's own strip only the part between the partner and the origin is
			 * travelled (including the partner's own tiles, which are the contact
			 * point); every other strip is traversed in full. On those contact tiles
			 * the approach walk has the final say: it reports a third train only when
			 * that train really sits between us and the contact end, so skipping the
			 * check there keeps a partner reachable when the queue is on its far side. */
			/* A reservation extending from a layered route can reach a
			 * platform still occupied by a reversing train. Its body is an
			 * obstacle even if its old forward reservation was released. */
			const bool check_foreign = couple ? (seen_partner || !partner_strip) && (!on_partner || !approach_clear) :
					GetExtraplanarReservations().Claims().contains(v->index);
			if (check_foreign && HasForeignConsistOnTile(v, p.tile, occupancy_track)) {
				this->res_fail_tile = p.tile;
				this->res_fail_td = p.Reverse().td;
				return false;
			}
			if (HasBit(GetStationReservationTrackBits(p.tile), track) && !partner_strip) {
				this->res_fail_tile = p.tile;
				this->res_fail_td = p.Reverse().td;
				return false;
			}
			if (!HasBit(GetStationReservationTrackBits(p.tile), track)) PortalExitReservationAttempt::Record(v, p.tile, p.td);
			SetRailStationReservation(p.tile, track, true);
			MarkTileDirtyByTile(p.tile, VMDF_NOT_MAP_MODE);
		}

		auto *st = Station::GetByTile(start.tile);
		TriggerStationRandomisation(st, start.tile, StationRandomTrigger::PathReservation);
		TriggerStationAnimation(st, start.tile, StationAnimationTrigger::PathReservation);

		return true;
	}

	/**
	 * Reserve a single track/platform.
	 * @param tile The start tile.
	 * @param td The track direction that is to be reserved.
	 * @return \c true iff reservation succeeded.
	 */
	bool ReserveSingleTrack(TileIndex tile, Trackdir td)
	{
		const Train *v = Yapf().GetVehicle();
		if (IsRailStationTile(tile) && RailPlatformPosition{tile, td}.IsPlatform()) {
			if (!ReserveRailStationPlatform(tile, td)) return false;
		} else {
			/* A goto-couple train may only travel towards its partner while no
			 * foreign consist stands on the track tile it passes. Plain-track
			 * reservations alone miss a foreign train on a crossing/parallel
			 * track bit, which then gets driven into. */
			if (v->current_order.IsType(OT_GOTO_COUPLE) && HasForeignConsistOnTile(v, tile, IsDiagonalRailStationTile(tile) ? TrackdirToTrack(td) : INVALID_TRACK)) {
				this->res_fail_tile = tile;
				this->res_fail_td = td;
				return false;
			}
			if (!TryReserveRailTrackdir(Yapf().GetVehicle(), tile, td)) {
				/* Tile couldn't be reserved, undo. */
				this->res_fail_tile = tile;
				this->res_fail_td = td;
				return false;
			}

			if (IsRailWaypointTile(tile)) {
				auto *st = BaseStation::GetByTile(tile);
				TriggerStationRandomisation(st, tile, StationRandomTrigger::PathReservation);
				TriggerStationAnimation(st, tile, StationAnimationTrigger::PathReservation);
			}
		}

		return tile != this->res_dest_tile || td != this->res_dest_td;
	}

	/**
	 * Unreserve a single track/platform. Stops when the previous failure is reached.
	 * @param tile The start tile.
	 * @param td The track direction that is to be unreserved.
	 * @return \c true iff the unreservation succeeded.
	 */
	bool UnreserveSingleTrack(TileIndex tile, Trackdir td)
	{
		if (IsRailStationTile(tile) && RailPlatformPosition{tile, td}.IsPlatform()) {
			const RailPlatformPosition start{tile, ReverseTrackdir(td)};
			const Train *v = Yapf().GetVehicle();
			for (auto p = start; p.IsContinuationOf(start); p = p.Next()) {
				if (p.tile == this->res_fail_tile && p.Reverse().td == this->res_fail_td) return false;
				if (p.tile == this->origin_tile) break;
				if (!IsCouplePartnerTile(v, p.tile, p.GetTrack())) UnreserveRailTrack(p.tile, p.GetTrack());
			}
		} else if (tile != this->res_fail_tile || td != this->res_fail_td) {
			UnreserveRailTrackdir(tile, td);
		}
		return (tile != this->res_dest_tile || td != this->res_dest_td) && (tile != this->res_fail_tile || td != this->res_fail_td);
	}

public:
	/**
	 * Set the target to where the reservation should be extended.
	 * @param node The destination node.
	 * @param tile The destination tile.
	 * @param td The destination track direction.
	 */
	inline void SetReservationTarget(Node *node, TileIndex tile, Trackdir td)
	{
		this->res_dest_node = node;
		this->res_dest_tile = tile;
		this->res_dest_td = td;
	}

	/**
	 * Check the node for a possible reservation target.
	 * @param node The node to check.
	 * Return true if found.
	 */
	inline bool FindSafePositionOnNode(Node *node)
	{
		dbg_assert(node->parent != nullptr);

		if (!node->IterateTiles(Yapf().GetVehicle(), Yapf(), *this, &CYapfReserveTrack<Types>::FindSafePositionProc)) {
			this->res_dest_node = node;
			return true;
		}
		return false;
	}

	/** Find a reservation target on the path ending at this node. */
	void FindSafePositionOnSafePositionNodes()
	{
		const auto &safe_position_nodes = CYapfReserveTrackSafePositionNodes<Node>::safe_position_nodes;
		for (auto it = safe_position_nodes.rbegin(); it != safe_position_nodes.rend(); ++it) {
			if ((*it)->extraplanar_signal_end == 0 && this->FindSafePositionOnNode(*it)) return;
		}
	}

	inline bool CheckSafePositionOnNode(Node *node)
	{
		dbg_assert(node->parent != nullptr);

		if (!node->IterateTiles(Yapf().GetVehicle(), Yapf(), *this, &CYapfReserveTrack<Types>::FindSafeCouplePositionProc)) {
			return false;
		}
		return true;
	}

	/**
	 * Try to reserve the path till the reservation target.
	 * @param target End location of the reservation.
	 * @param origin Start location of the reservation.
	 * @return \c true iff the path could be reserved.
	 */
	bool TryReservePath(PBSTileInfo *target, TileIndex origin, bool unsafe_pos = false, bool selected_route = false)
	{
		this->res_fail_tile = INVALID_TILE;
		this->origin_tile = origin;

		if (target != nullptr) {
			target->tile = this->res_dest_tile;
			target->trackdir = this->res_dest_td;
			target->okay = false;
		}

		/* Acquire the buried pieces as part of the same transaction as the
		 * ordinary surface track. A later signal or platform veto rolls back
		 * only the claim taken by this attempt. */
		const Train *train = Yapf().GetVehicle();
		std::optional<TraceRestrictSlotReservation> buried_slots;
		size_t acquired = 0;
		bool appended = false;
		struct Outlet {
			TileIndex exit;
			TileIndex surface;
			TrackdirBits directions;
			bool reserved = false;
		};
		std::vector<Outlet> outlets;
		bool require_safe_end = false;
		std::vector<size_t> admissions;
		TileIndex outlet_stop = INVALID_TILE;
		Trackdir outlet_td = INVALID_TRACKDIR;
		bool extend_from_own_track = false;
		bool committed = false;
		auto underground_guard = scope_guard([&] {
			if (committed || acquired == 0) return;
			if (appended) GetExtraplanarReservations().RollbackFollowingPortal(train->index, acquired);
			else GetExtraplanarReservations().ReleaseThrough(train->index, acquired);
		});
		auto set_reservation_end = [&](Node *node) {
			this->res_dest_node = node;
			this->res_dest_tile = node->GetLastTile();
			this->res_dest_td = node->GetLastTrackdir();
			if (target != nullptr) {
				target->tile = this->res_dest_tile;
				target->trackdir = this->res_dest_td;
			}
		};
		auto at_entrance = [&](TileIndex entrance) {
			return train->lookahead && IsValidTrackdir(train->lookahead->reservation_end_trackdir) &&
					train->lookahead->reservation_end_tile == origin &&
					FindExtraplanarPortalApproach(origin, train->lookahead->reservation_end_trackdir) == entrance;
		};
		/* Both through paths and destination platforms can follow a previous
		 * crossing. The first admission must start on the train's actual path. */
		auto can_follow = [&](const auto &path, TileIndex entrance, const Node *node, bool first) {
			if (path.end != path.route.size() || path.first >= path.end || !IsExtraplanarPortalExit(path.route.back())) return false;
			if (std::any_of(path.route.begin() + path.first, path.route.end(), [&](const auto &step) {
				return step.tile == entrance && IsExtraplanarPortal(step) && !IsExtraplanarPortalExit(step);
			})) return false;
			if (!first || at_entrance(entrance)) return true;
			const auto &exit = path.route.back();
			if (train->lookahead && train->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach) &&
					train->lookahead->reservation_end_tile == origin && exit.tile == origin &&
					train->lookahead->reservation_end_trackdir == exit.direction && !path.HasJoinedExit(origin)) return true;

			/* A retry after a red signal can have lost its lookahead. Prove
			 * continuity to the front in that case, then check the search root
			 * against the end of the directed native reservation as usual. */
			if (train->lookahead ? !BuriedReservationReachesLookAhead(train, exit.tile) :
					!ExtraplanarReservationReachesSurfaceFront(train, exit.tile)) return false;
			while (node->parent != nullptr) node = node->parent;
			const auto end = FollowTrainReservation(train, nullptr, FollowTrainReservationFlag::OkayUnused);
			return end.tile == origin && end.trackdir == node->GetLastTrackdir();
		};
		/* YAPF stores edges backwards. Acquire every crossing in travel
		 * order, retaining a single rollback boundary for the whole path. */
		std::vector<Node *> crossings;
		for (Node *node = this->res_dest_node; node != nullptr; node = node->parent) {
			if (node->underground_entrance != INVALID_TILE) crossings.push_back(node);
		}
		for (auto it = crossings.rbegin(); it != crossings.rend(); ++it) {
			Node *node = *it;
			const bool first = it == crossings.rbegin();
			TileIndex required_outlet = INVALID_TILE;
			const auto claim = GetExtraplanarReservations().Claims().find(train->index);
			const bool at_entry = at_entrance(node->underground_entrance);
			const bool fully_booked = claim != GetExtraplanarReservations().Claims().end() &&
					claim->second.end == claim->second.route.size() && IsBuriedPortalExit(claim->second.route.back());
			const bool following = fully_booked && can_follow(claim->second, node->underground_entrance, node, first);
			const bool same_exit = first && fully_booked && claim->second.route.back().tile == node->underground_exit;
			if (claim != GetExtraplanarReservations().Claims().end() && !following && !same_exit) {
				return false;
			} else {
				std::vector<UndergroundRouteStep> route;
				const auto *parent = node->parent;
				const auto previous = parent != nullptr ? UndergroundPathSignal{parent->last_non_reserve_through_signal_tile,
						parent->last_non_reserve_through_signal_td, parent->last_non_reserve_through_signal_level} :
						UndergroundPathSignal{INVALID_TILE, INVALID_TRACKDIR, INT16_MIN};
				const bool terminal = node->extraplanar_signal_end != 0 && node->underground_exit == INVALID_TILE;
				if (terminal) {
					uint64_t penalty = 0;
					route = PlanExtraplanarWaitingApproach(*train, node->underground_entrance, previous, penalty);
					if (route.empty() || route.size() != node->underground_distance || penalty != node->underground_penalty) return false;
				} else {
					const auto network = FindUndergroundConnectionsWithSignals(node->underground_entrance, node->underground_exit, &route, train, previous);
					if (!network.exits.contains(node->underground_exit) || route.size() + 2 != node->underground_distance) return false;
					AddUndergroundPortalSteps(route, node->underground_entrance, node->underground_exit);
				}
				/* Continuing past a via order can start another native search before
				 * the previous signal's lookahead is refreshed. Only the actual
				 * reserved root of this search can stand in for that cached end.
				 * The exact directed crossing must still match the held path below. */
				const bool via_entry = same_exit && !at_entry && selected_route && !unsafe_pos &&
						!claim->second.HasJoinedExit(node->underground_exit) && parent != nullptr && parent->parent == nullptr &&
						parent->GetLastTile() == origin && IsValidTrackdir(parent->GetLastTrackdir()) &&
						FindExtraplanarPortalApproach(origin, parent->GetLastTrackdir()) == node->underground_entrance &&
						HasReservedTracks(origin, TrackToTrackBits(TrackdirToTrack(parent->GetLastTrackdir()))) &&
						TrainReservationPassesThroughTrackdir(train, origin, parent->GetLastTrackdir());
				if (same_exit && !at_entry && !via_entry) {
					if (unsafe_pos || !CanRejoinBookedCrossing(train, origin, route) ||
							!IsSafeWaitingPosition(train, route.back().tile, route.back().direction, false, !TrackFollower::Allow90degTurns())) return false;
				} else if (same_exit) {
					const auto &path = claim->second;
					if (route.size() > path.end - path.first || !std::equal(route.rbegin(), route.rend(), path.route.rbegin(),
							[](const auto &a, const auto &b) { return a.tile == b.tile && a.direction == b.direction &&
									a.entry_level == b.entry_level && a.exit_level == b.exit_level; })) return false;
				} else {
					if (!buried_slots) buried_slots.emplace(train->index);
					const bool reserved = following ? GetExtraplanarReservations().TryReserveFollowingPortal(train->index, route, &required_outlet) :
							GetExtraplanarReservations().TryReserve(train->index, route, &required_outlet);
					if (!reserved) {
						if (selected_route) RecordBlockedDetectorApproach(train, route);
						return false;
					}
					if (acquired == 0) appended = following;
					admissions.push_back(acquired);
					acquired += route.size();
				}
				const auto &booked = GetExtraplanarReservations().Claims().at(train->index);
				/* Never use a preview to authorise a different block, even if
				 * a conditional restriction changed during the transaction. */
				if (node->extraplanar_signal_end != 0 && (required_outlet != INVALID_TILE ||
						booked.end != booked.route.size() - route.size() + node->extraplanar_signal_end)) return false;
				if (terminal || booked.end < booked.route.size()) {
					set_reservation_end(node->parent);
					/* The stopping point is inside the protected edge. Keep the
					 * surface prefix anchored at the parent, never at a fictitious outlet. */
					extend_from_own_track = acquired != 0 && this->res_dest_node->parent == nullptr &&
							this->res_dest_tile == origin && GetUndergroundApproach(origin, this->res_dest_td) == route.front().tile;
					break;
				}
				if (required_outlet == INVALID_TILE && !unsafe_pos &&
						IsSafeWaitingPosition(train, route.back().tile, route.back().direction, false, !TrackFollower::Allow90degTurns())) {
					/* A real surface signal can protect the exit itself. */
					outlet_stop = route.back().tile;
					outlet_td = route.back().direction;
					set_reservation_end(node->parent);
					break;
				}
				if (unsafe_pos) {
					if (required_outlet != INVALID_TILE || crossings.size() > 1) return false;
					break;
				}
				/* Do not mark an exit as connected until this very transaction
				 * has reserved its directed surface continuation. */
				require_safe_end |= required_outlet != INVALID_TILE;
				CFollowTrackRail follower(train);
				if (!follower.FollowFromUndergroundExit(route.back().tile, TrackdirToExitdir(route.back().direction))) return false;
				outlets.push_back({route.back().tile, follower.new_tile, follower.new_td_bits});
			}
		}
		/* A station or waypoint inside the next tunnel is represented by
		 * its surface approach. Book its next block in this transaction,
		 * even when the previous crossing is still occupied. */
		const auto prior = GetExtraplanarReservations().Claims().find(train->index);
		const bool append = prior != GetExtraplanarReservations().Claims().end();
		const bool next_approach = append && train->current_order.IsBaseStationOrder() && this->res_dest_node != nullptr &&
				prior->second.end == prior->second.route.size() && prior->second.first < prior->second.end &&
				IsExtraplanarPortalExit(prior->second.route.back()) && outlet_stop == INVALID_TILE &&
				(acquired == 0 || !outlets.empty()) && IsValidTrackdir(this->res_dest_td) &&
				FindExtraplanarPortalApproach(this->res_dest_tile, this->res_dest_td) != INVALID_TILE;
		if (!append || next_approach) {
			auto route = UndergroundStationApproach(train, this->res_dest_tile, this->res_dest_td);
			if (!route.empty()) {
				if (append && !can_follow(prior->second, route.front().tile, this->res_dest_node, acquired == 0)) return false;
				if (!buried_slots) buried_slots.emplace(train->index);
				if (append) {
					if (!GetExtraplanarReservations().TryReserveFollowingPortal(train->index, route)) return false;
					if (acquired == 0) appended = true;
				} else if (!GetExtraplanarReservations().TryReserve(train->index, route)) {
					return false;
				}
				admissions.push_back(acquired);
				acquired += route.size();
			}
		}
		if (require_safe_end &&
				!IsSafeWaitingPosition(train, this->res_dest_tile, this->res_dest_td, true, !TrackFollower::Allow90degTurns())) return false;
		/* Don't bother if the target is reserved. */
		PBSWaitingPositionRestrictedSignalState restricted_signal_state;
		restricted_signal_state.defer_test_if_slot_conditional = true;
		const TileIndex wait_tile = outlet_stop != INVALID_TILE ? outlet_stop : this->res_dest_tile;
		const Trackdir wait_td = outlet_stop != INVALID_TILE ? outlet_td : this->res_dest_td;
		if (!unsafe_pos && !IsWaitingPositionFree(train, wait_tile, wait_td, false, &restricted_signal_state, extend_from_own_track)) {
			/* The tile in front of the waiting position is reserved. If that is a
			 * station platform whose reservation no train can reach any more - the
			 * train holding it left without passing the platform end - release it
			 * and test the position again instead of dropping the whole path. */
			const TileIndex ahead = TileAddByDiagDir(wait_tile, TrackdirToExitdir(wait_td));
			/* A detached turnback beyond an empty platform blocks the same check.
			 * Never repair it from inside a pending underground reservation. */
			if (!TryClearOrphanedStationPlatform(ahead) && (acquired != 0 || !TryClearDetachedTurnback(train, wait_tile, wait_td))) return false;
			if (!IsWaitingPositionFree(train, wait_tile, wait_td, false, &restricted_signal_state, extend_from_own_track)) return false;
		}

		/* The temporary slot state only needs to be pushed to the stack (i.e. activated) on first use */
		static TraceRestrictSlotTemporaryState temporary_slot_state;
		assert(temporary_slot_state.IsEmpty() && !temporary_slot_state.IsActive());

		struct IntermediaryTraceRestrictSignalInfo {
			const TraceRestrictProgram *prog;
			TileIndex tile;
			Trackdir trackdir;
			bool front_side;
		};
		/* Nodes are iterated in reverse order (from the target), but tiles within the node are iterated in forward order (towards the target).
		 * intermediary_restricted_signals is in reverse order, (the first signal to evaluate at the end).
		 */
		static std::vector<IntermediaryTraceRestrictSignalInfo> intermediary_restricted_signals;
		intermediary_restricted_signals.clear();

		for (Node *node = this->res_dest_node; node->parent != nullptr; node = node->parent) {
			const size_t intermediary_restricted_signals_current_size = intermediary_restricted_signals.size();
			node->template IterateTiles<CYapfReserveTrack>(Yapf().GetVehicle(), Yapf(), [&](TileIndex tile, Trackdir td) -> bool {
				/* Cheapest tests first */
				if (HasSignals(tile) && IsRestrictedSignal(tile) && HasSignalOnTrack(tile, TrackdirToTrack(td))) {
					const bool front_side = HasSignalOnTrackdir(tile, td);

					TraceRestrictProgramActionsUsedFlags au_flags = TRPAUF_SLOT_ACQUIRE;
					if (front_side) {
						/* Passing through a signal from the front side */
						au_flags |= TRPAUF_WAIT_AT_PBS;
					}

					const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(tile, TrackdirToTrack(td));
					if (prog != nullptr && prog->actions_used_flags & au_flags) {
						/* Insert at intermediary_restricted_signals_current_size, such that if there are multiple signals for this node, they end up in reverse order */
						intermediary_restricted_signals.insert(intermediary_restricted_signals.begin() + intermediary_restricted_signals_current_size, { prog, tile, td, front_side });
					}
				}

				const bool keep_reserving = this->ReserveSingleTrack(tile, td);
				if (this->res_fail_tile == INVALID_TILE && !outlets.empty()) {
					for (auto &outlet : outlets) {
						if (tile == outlet.surface && HasBit(outlet.directions, td)) outlet.reserved = true;
					}
				}
				return keep_reserving;
			});
			if (!unsafe_pos && this->res_fail_tile != INVALID_TILE) {
				/* Reservation failed, undo. */
				Node *fail_node = this->res_dest_node;
				TileIndex stop_tile = this->res_fail_tile;
				do {
					/* If this is the node that failed, stop at the failed tile. */
					this->res_fail_tile = fail_node == node ? stop_tile : INVALID_TILE;
					fail_node->IterateTiles(Yapf().GetVehicle(), Yapf(), *this, &CYapfReserveTrack<Types>::UnreserveSingleTrack);
				} while (fail_node != node && (fail_node = fail_node->parent) != nullptr);

				if (temporary_slot_state.IsActive()) temporary_slot_state.PopFromChangeStackRevertTemporaryChanges(Yapf().GetVehicle()->index);
				return false;
			}
		}

		auto undo_reservation = [&]() {
			for (Node *node = this->res_dest_node; node->parent != nullptr; node = node->parent) {
				node->IterateTiles(Yapf().GetVehicle(), Yapf(), *this, &CYapfReserveTrack<Types>::UnreserveSingleTrack);
			}
			if (temporary_slot_state.IsActive()) temporary_slot_state.PopFromChangeStackRevertTemporaryChanges(Yapf().GetVehicle()->index);
		};

		if (std::ranges::any_of(outlets, [](const Outlet &outlet) { return !outlet.reserved; })) {
			undo_reservation();
			return false;
		}

		/* Iterate in reverse order */
		for (auto iter = intermediary_restricted_signals.rbegin(); iter != intermediary_restricted_signals.rend(); ++iter) {

			TraceRestrictProgramInput input(iter->tile, iter->trackdir, &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
			if (iter->prog->actions_used_flags & TRPAUF_SLOT_ACQUIRE) {
				input.permitted_slot_operations = TRPISP_ACQUIRE_TEMP_STATE;

				if (!temporary_slot_state.IsActive()) {
					/* The temporary slot state needs to be be pushed because permission to use it is granted by TRPISP_ACQUIRE_TEMP_STATE */
					temporary_slot_state.PushToChangeStack();
				}
			}

			TraceRestrictProgramResult out;
			iter->prog->Execute(Yapf().GetVehicle(), input, out);
			if (iter->front_side && out.flags & TRPRF_WAIT_AT_PBS) {
				/* Wait at PBS is set, take this as waiting at the start signal */
				undo_reservation();
				return false;
			}
		}

		if (restricted_signal_state.deferred_test) {
			/* The IsWaitingPositionFree restricted signal test was deferred due to possible slot changes during reservation, test it now */
			if (!restricted_signal_state.IsEndRuleSatisfied(Yapf().GetVehicle())) {
				/* Target is reserved, undo reservation */
				undo_reservation();
				return false;
			}
		}

		if (!restricted_signal_state.TryAcquireBridgeLane(Yapf().GetVehicle())) {
			undo_reservation();
			return false;
		}

		/* This must be done before calling TraceRestrictExecuteResEndSlot */
		TraceRestrictSlotTemporaryState::ClearChangeStackApplyAllTemporaryChanges(Yapf().GetVehicle());

		restricted_signal_state.TraceRestrictExecuteResEndSlot(Yapf().GetVehicle());

		for (const auto &outlet : outlets) GetExtraplanarReservations().SetJoinedExit(train->index, outlet.exit);
		if (acquired != 0) {
			const auto &route = GetExtraplanarReservations().Claims().at(train->index).route;
			for (size_t offset : admissions) AnnounceBuriedPortalReservation(train, route[route.size() - acquired + offset]);
		}
		if (buried_slots) buried_slots->Commit(train);
		committed = true;
		if (target != nullptr) target->okay = true;

		if (Yapf().CanUseGlobalCache(*this->res_dest_node)) {
			YapfNotifyTrackLayoutChange(INVALID_TILE, INVALID_TRACK);
		}

		return true;
	}

	static void stDesyncCheck(Tpf &pf1, Tpf &pf2, const char *name, bool check_res)
	{
		Node *n1 = pf1.GetBestNode();
		Node *n2 = pf2.GetBestNode();
		uint depth = 0;
		for (;;) {
			if ((n1 != nullptr) != (n2 != nullptr)) {
				Debug(desync, 0, "{}: node nonnull state at {} = [{}, {}]", name, depth, (n1 != nullptr), (n2 != nullptr));
				DumpState(pf1, pf2);
				return;
			}
			if (n1 == nullptr) break;

			if (n1->GetTile() != n2->GetTile()) {
				Debug(desync, 0, "{} tile mismatch at {} = [0x{:X}, 0x{:X}]", name, depth, n1->GetTile(), n2->GetTile());
				DumpState(pf1, pf2);
				return;
			}
			if (n1->GetTrackdir() != n2->GetTrackdir()) {
				Debug(desync, 0, "{} trackdir mismatch at {} = [0x{:X}, 0x{:X}]", name, depth, n1->GetTrackdir(), n2->GetTrackdir());
				DumpState(pf1, pf2);
				return;
			}
			n1 = n1->parent;
			n2 = n2->parent;
			depth++;
		}

		if (check_res && (pf1.res_dest_tile != pf2.res_dest_tile || pf1.res_dest_td != pf2.res_dest_td)) {
			Debug(desync, 0, "{} reservation target mismatch = [(0x{:X}, {}), (0x{:X}, {})]", name, pf1.res_dest_tile, pf1.res_dest_td, pf2.res_dest_tile, pf2.res_dest_td);
			DumpState(pf1, pf2);
			return;
		}
	}
};

template <class Types>
class CYapfFollowCoupleRailT : public CYapfReserveTrack<Types> {
public:
	typedef typename Types::Tpf Tpf;                     ///< the pathfinder class (derived from THIS class)
	typedef typename Types::TrackFollower TrackFollower;
	typedef typename Types::NodeList::Item Node;        ///< this will be our node type
	typedef typename Node::Key Key;                      ///< key to hash tables

protected:
	/** @copydoc CYapfBaseT::Yapf */
	inline Tpf &Yapf()
	{
		return *static_cast<Tpf *>(this);
	}

public:
	bool CanExpandUnderground() const { return HasAnyExtraplanarPortals(); }

	/**
	 * Called by YAPF to move from the given node to the next tile. For each
	 *  reachable trackdir on the new tile creates new node, initializes it
	 *  and adds it to the open list by calling Yapf().AddNewNode(n)
	 */
	inline void PfFollowNode(Node &old_node)
	{
		TrackFollower F(Yapf().GetVehicle(), Yapf().GetCompatibleRailTypes());
		if (F.Follow(old_node.GetLastTile(), old_node.GetLastTrackdir())) {
			Yapf().AddMultipleNodes(&old_node, F);
		} else if (this->CanExpandUnderground()) {
			ExpandUndergroundRailEdges(Yapf(), old_node, true);
		}
	}

	/** Return debug report character to identify the transportation type */
	inline char TransportTypeChar() const
	{
		return 't';
	}

	static Trackdir stFindNearestCoupleTrain(const Train *v, bool dont_reserve, Train **couple_target, uint32_t *couple_cost, const Order *criteria, const Train *only_target, uint32_t max_nodes)
	{
		/* Create pathfinder instance */
		Tpf pf1;
		pf1.DisableCache(true);
		if (only_target != nullptr) pf1.SetCoupleSpeedPreference(false);
		if (max_nodes != 0) {
			const uint32_t configured = _settings_game.pf.yapf.max_search_nodes;
			pf1.SetMaxSearchNodes(configured != 0 ? std::min(max_nodes, configured) : max_nodes);
		}
		Trackdir ret = pf1.FindNearestCoupleTrain(v, dont_reserve, criteria, only_target);
		Tpf *result = &pf1;
		std::unique_ptr<Tpf> fallback;
		/* If scoring exhausted the node budget or could not reserve its route,
		 * retain the original nearest-reachable search as a compatibility fallback. */
		if (ret == INVALID_TRACKDIR && pf1.HasCoupleSpeedPreference()) {
			fallback = std::make_unique<Tpf>();
			fallback->DisableCache(true);
			fallback->SetCoupleSpeedPreference(false);
			if (max_nodes != 0) {
				const uint32_t configured = _settings_game.pf.yapf.max_search_nodes;
				fallback->SetMaxSearchNodes(configured != 0 ? std::min(max_nodes, configured) : max_nodes);
			}
			ret = fallback->FindNearestCoupleTrain(v, dont_reserve, criteria, only_target);
			result = fallback.get();
		}
		if (couple_target != nullptr) {
			*couple_target = (ret != INVALID_TRACKDIR) ? result->couple_target_found : nullptr;
		}
		if (couple_cost != nullptr) {
			*couple_cost = (ret != INVALID_TRACKDIR) ? result->couple_cost_found : 0;
		}
		return ret;
	}

	static bool stCheckCoupleReverse(const Train *v, TileIndex t1, Trackdir td1, TileIndex t2, Trackdir td2,
			int reverse_penalty, TraceRestrictProgramInputFlags input_flags)
	{
		Tpf pf;
		pf.DisableCache(true);
		pf.SetOrigin(t1, td1, t2, td2, reverse_penalty);
		pf.SetTreatFirstRedTwoWaySignalAsEOL(false);
		pf.SetTraceRestrictProgramInputFlags(input_flags);
		pf.SetDestination(v, nullptr, Train::GetIfValid(v->Primary()->couple_target));
		if (!pf.FindPath(v)) return false;
		Node *node = pf.GetBestNode();
		while (node->parent != nullptr) node = node->parent;
		return node->cost != 0;
	}

	Train *couple_target_found = nullptr; ///< Contact-end vehicle of the waiting train found at the best node
	uint32_t couple_cost_found = 0;       ///< Path cost of the best node the couple target was found at

	Trackdir FindNearestCoupleTrain(const Train *v, bool dont_reserve, const Order *criteria, const Train *only_target)
	{
		this->couple_target_found = nullptr;

		PBSTileInfo origin = FollowTrainReservation(v, nullptr, FollowTrainReservationFlag::IgnoreLookahead);
		/* Set origin and destination. */
		Yapf().SetOrigin(origin.tile, origin.trackdir);
		Yapf().SetDestination(v, criteria, only_target);

		bool path_found = Yapf().FindPath(v);
		if (!path_found) return INVALID_TRACKDIR;

		/* Found a destination, set as reservation target. */
		Node *pNode = Yapf().GetBestNode();
		this->SetReservationTarget(pNode, pNode->GetLastTile(), pNode->GetLastTrackdir());
		this->couple_cost_found = static_cast<uint32_t>(pNode->GetCost());

		/* A path is not a successful probe unless its final node resolves to a
		 * concrete partner under the same criteria, claim cost and restriction. */
		this->couple_target_found = Yapf().GetCoupleDestination(*pNode, this->couple_cost_found);
		if (this->couple_target_found == nullptr) return INVALID_TRACKDIR;

		/* Walk through the path back to the origin. */
		Trackdir next_trackdir = INVALID_TRACKDIR;
		Node *pPrev = nullptr;
		int safe_checks = 0, safe_fails = 0;
		while (pNode->parent != nullptr) {
			pPrev = pNode;
			pNode = pNode->parent;

			if (!this->CheckSafePositionOnNode(pPrev)) {
				safe_fails++;
				break;
			}
			safe_checks++;
		}

		/* Destination is at the origin (path length 0). The reservation
		 * already reaches the waiting train. Return the origin's trackdir
		 * so the train can follow its existing reservation. */
		if (pPrev == nullptr) return origin.trackdir;

		next_trackdir = pPrev->GetTrackdir();
		if (!dont_reserve) {
			bool reserved = this->TryReservePath(nullptr, pNode->GetLastTile(), true);
			return reserved ? next_trackdir : INVALID_TRACKDIR;
		}

		return next_trackdir;
	}
};

/** Follow layered rail as separate arcs to each usable surface continuation. */
template <class Tpf>
static void ExpandUndergroundRailEdges(Tpf &pf, typename Tpf::Node &old_node, bool prefer_ordered_facilities, FindDepotData *workshop = nullptr)
{
	const Train *v = pf.GetVehicle();
	const Trackdir td = old_node.GetLastTrackdir();
	const TileIndex entrance = GetUndergroundApproach(old_node.GetLastTile(), td);
	if (entrance == INVALID_TILE || !CanUseUndergroundEntrance(v, entrance) ||
			!pf.AllowsRailRouteStep(entrance, DiagDirToDiagTrackdir(TrackdirToExitdir(td)))) return;

	std::map<TileIndex, UndergroundPathSignal> exit_signals;
	const UndergroundPathSignal previous{old_node.last_non_reserve_through_signal_tile,
			old_node.last_non_reserve_through_signal_td, old_node.last_non_reserve_through_signal_level};
	const auto network = FindUndergroundConnectionsWithSignals(entrance, INVALID_TILE, nullptr, v, previous, &exit_signals, workshop);
	/* An underground line can end before there is any surface successor.
	 * Compete with other branches in the native nearest-safe search only.
	 * The entrance keys the edge, it is not the stopping position. */
	if (Tpf::TrackFollower::DoTrackMasking() && network.exits.empty()) {
		uint64_t penalty = 0;
		const auto route = PlanExtraplanarWaitingApproach(*v, entrance, previous, penalty);
		if (route.empty()) return;
		const auto end = GetExtraplanarReservations().ProbeSignalEnd(*v, route);
		if (!end) return;
		typename Tpf::TrackFollower terminal(v, pf.GetCompatibleRailTypes());
		terminal.new_tile = entrance;
		terminal.new_td_bits = TrackdirToTrackdirBits(route.front().direction);
		pf.AddMultipleNodes(&old_node, terminal, [&](auto &n) {
			n.underground_entrance = entrance;
			n.underground_distance = static_cast<uint>(route.size());
			n.underground_penalty = penalty;
			n.extraplanar_signal_end = static_cast<uint>(*end == 0 ? route.size() : *end);
		});
		return;
	}
	const auto preferred = prefer_ordered_facilities ? PreferredUndergroundExits(v, entrance, network) : std::vector<TileIndex>{};
	for (const auto &[exit, distance] : network.exits) {
		if (!preferred.empty() && std::ranges::find(preferred, exit) == preferred.end()) continue;
		const auto outward = GetExtraplanarPortalOutwardDir(exit);
		typename Tpf::TrackFollower onward(v, pf.GetCompatibleRailTypes());
		if (outward == DiagDirection::Invalid) continue;
		const Trackdir out_td = DiagDirToDiagTrackdir(outward);
		if (!pf.AllowsRailRouteStep(exit, out_td)) continue;
		/* A signal inside the edge can be reached even if the surface
		 * beyond it is occupied. Compete in the same nearest-safe search
		 * without entering that surface rail or reserving during search. */
		const auto signal = exit_signals.find(exit);
		/* The next PBS signal may stand on the very first surface rail.
		 * The safe position then belongs to this edge too. Searching past
		 * that signal would make a free block depend on the one beyond it. */
		if (Tpf::TrackFollower::DoTrackMasking() && ((signal != exit_signals.end() && signal->second != previous) ||
				IsSafeWaitingPosition(v, exit, out_td, false, !Tpf::TrackFollower::Allow90degTurns()))) {
			std::vector<UndergroundRouteStep> route;
			const auto path = FindUndergroundConnectionsWithSignals(entrance, exit, &route, v, previous);
			if (!path.exits.contains(exit) || route.size() + 1 != distance) continue;
			AddUndergroundPortalSteps(route, entrance, exit);
			auto end = GetExtraplanarReservations().ProbeSignalEnd(*v, route);
			if (!end && v->lookahead && CanRejoinBookedCrossing(v, v->lookahead->reservation_end_tile, route) &&
					IsSafeWaitingPosition(v, exit, out_td, false, !Tpf::TrackFollower::Allow90degTurns()) &&
					IsWaitingPositionFree(v, exit, out_td, !Tpf::TrackFollower::Allow90degTurns())) end = route.size();
			if (!end) continue;
			if (*end != 0) {
				onward.new_tile = exit;
				onward.new_td_bits = TrackdirToTrackdirBits(out_td);
				pf.AddMultipleNodes(&old_node, onward, [&](auto &n) {
					n.underground_entrance = entrance;
					n.underground_exit = exit;
					n.underground_distance = distance + 1;
					n.underground_penalty = network.exit_penalty.at(exit);
					n.extraplanar_signal_end = static_cast<uint>(*end);
				});
				continue;
			}
		}
		if (!onward.FollowFromUndergroundExit(exit, outward)) continue;
		/* Nearest-safe-position searches mask occupied tracks on every
		 * surface step, including the first rail beyond a layered exit. */
		if (!onward.MaskReservedTracks()) continue;
		pf.AddMultipleNodes(&old_node, onward, [&](auto &n) {
			n.underground_entrance = entrance;
			n.underground_exit = exit;
			n.underground_distance = distance + 1;
			n.underground_penalty = network.exit_penalty.at(exit);
			if (signal != exit_signals.end()) {
				std::tie(n.last_non_reserve_through_signal_tile, n.last_non_reserve_through_signal_td,
						n.last_non_reserve_through_signal_level) = signal->second;
			}
		});
	}
}

template <class Types>
class CYapfFollowAnyDepotRailT {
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

private:
	std::optional<UndergroundPathSignal> buried_exit_origin;
	FindDepotData best_workshop;

public:
	/* Depot discovery is independent of the current order. */
	bool CanExpandUnderground() const { return HasAnyExtraplanarPortals(); }

	/** @copydoc CYapfBaseT::PfFollowNodeFunc */
	inline void PfFollowNode(Node &old_node)
	{
		const Train *v = Yapf().GetVehicle();
		TrackFollower follower(v);
		if (this->buried_exit_origin.has_value() && old_node.parent == nullptr) {
			const TileIndex exit = old_node.GetLastTile();
			if (follower.FollowFromUndergroundExit(exit, TrackdirToExitdir(old_node.GetLastTrackdir()))) {
				Yapf().AddMultipleNodes(&old_node, follower, [&](Node &n) {
					/* Zero-length macro arc: its buried cost was accounted for by the caller. */
					n.underground_entrance = n.underground_exit = exit;
					std::tie(n.last_non_reserve_through_signal_tile, n.last_non_reserve_through_signal_td,
							n.last_non_reserve_through_signal_level) = *this->buried_exit_origin;
				});
			}
			return;
		}
		if (old_node.flags_u.flags_s.reverse_pending && old_node.segment->end_segment_reason.Any({EndSegmentReason::SafeTile, EndSegmentReason::Depot, EndSegmentReason::DeadEnd})) {
			Node *rev_node = &old_node;
			uint length = 0;
			while (rev_node && !rev_node->segment->end_segment_reason.Test(EndSegmentReason::Reverse)) {
				length += rev_node->GetNodeLength(v, Yapf(), *this);
				rev_node = rev_node->parent;
			}
			if (rev_node && length >= v->gcache.cached_total_length) {
				if (follower.Follow(rev_node->GetLastTile(), ReverseTrackdir(rev_node->GetLastTrackdir()))) {
					Yapf().AddMultipleNodes(&old_node, follower, [&](Node &n) {
						n.flags_u.flags_s.reverse_pending = false;
						n.flags_u.flags_s.teleport = true;
					});
				}
				return;
			} else if (old_node.segment->end_segment_reason.Any({EndSegmentReason::Depot, EndSegmentReason::DeadEnd})) {
				return;
			}
		}
		if (follower.Follow(old_node.GetLastTile(), old_node.GetLastTrackdir())) {
			Yapf().AddMultipleNodes(&old_node, follower);
		} else if (this->CanExpandUnderground()) {
			FindDepotData workshop;
			ExpandUndergroundRailEdges(Yapf(), old_node, false, &workshop);
			if (workshop.best_length == UINT_MAX) return;
			/* Include the entry mouth once, just as for a through arc. */
			const int64_t total = int64_t{old_node.cost} + YAPF_TILE_LENGTH + workshop.best_length;
			if (total >= this->best_workshop.best_length || total > INT_MAX) return;
			const Node *origin = &old_node;
			while (origin->parent != nullptr) origin = origin->parent;
			this->best_workshop = workshop;
			this->best_workshop.best_length = static_cast<uint>(total);
			this->best_workshop.reverse = origin->cost != 0;
		}
	}

	/** @copydoc CYapfBaseT::TransportTypeCharFunc */
	inline char TransportTypeChar() const
	{
		return 't';
	}

	static FindDepotData stFindNearestDepotFromBuriedExit(const Train *v, TileIndex exit, Trackdir td, int max_cost, UndergroundPathSignal previous)
	{
		Tpf pf;
		pf.buried_exit_origin = previous;
		if (max_cost > 0) pf.DisableCache(true);
		return pf.FindNearestDepotTwoWay(v, exit, td, INVALID_TILE, INVALID_TRACKDIR, max_cost, 0);
	}

	static FindDepotData stFindNearestDepotTwoWay(const Train *v, TileIndex t1, Trackdir td1, TileIndex t2, Trackdir td2, int max_penalty, int reverse_penalty)
	{
		Tpf pf1;
		/*
		 * With caching enabled it simply cannot get a reliable result when you
		 * have limited the distance a train may travel. This means that the
		 * cached result does not match uncached result in all cases and that
		 * causes desyncs. So disable caching when finding for a depot that is
		 * nearby. This only happens with automatic servicing of vehicles,
		 * so it will only impact performance when you do not manually set
		 * depot orders and you do not disable automatic servicing.
		 */
		if (max_penalty != 0) pf1.DisableCache(true);
		FindDepotData result1 = pf1.FindNearestDepotTwoWay(v, t1, td1, t2, td2, max_penalty, reverse_penalty);

		if (GetDebugLevel(DebugLevelID::yapfdesync) > 0 || GetDebugLevel(DebugLevelID::desync) >= 2) {
			Tpf pf2;
			pf2.DisableCache(true);
			FindDepotData result2 = pf2.FindNearestDepotTwoWay(v, t1, td1, t2, td2, max_penalty, reverse_penalty);
			if (result1.tile != result2.tile || result1.buried_depot != result2.buried_depot || result1.reverse != result2.reverse) {
				Debug(desync, 0, "CACHE ERROR: FindNearestDepotTwoWay() = [{}, {}]",
						result1.tile != INVALID_TILE ? "T" : "F",
						result2.tile != INVALID_TILE ? "T" : "F");
				DumpState(pf1, pf2);
			}
		}

		return result1;
	}

	inline FindDepotData FindNearestDepotTwoWay(const Train *v, TileIndex t1, Trackdir td1, TileIndex t2, Trackdir td2, int max_penalty, int reverse_penalty)
	{
		/* set origin and destination nodes */
		Yapf().SetOrigin(t1, td1, t2, td2, reverse_penalty);
		Yapf().SetTreatFirstRedTwoWaySignalAsEOL(true);
		Yapf().SetDestination(v);
		Yapf().SetMaxCost(max_penalty);

		/* find the best path */
		const bool found_surface = Yapf().FindPath(v);
		if (this->best_workshop.best_length != UINT_MAX &&
				(max_penalty <= 0 || this->best_workshop.best_length <= static_cast<uint>(max_penalty)) &&
				(!found_surface || this->best_workshop.best_length < static_cast<uint>(Yapf().GetBestNode()->cost))) {
			return this->best_workshop;
		}
		if (!found_surface) return FindDepotData();

		Node *n = Yapf().GetBestNode();

		/* walk through the path back to the origin */
		Node *node = n;
		while (node->parent != nullptr) {
			node = node->parent;
		}

		/* if the origin node is our front vehicle tile/Trackdir then we didn't reverse
		 * but we can also look at the cost (== 0 -> not reversed, == reverse_penalty -> reversed) */
		return FindDepotData(n->GetLastTile(), n->cost, node->cost != 0);
	}
};

template <class Types>
class CYapfFollowAnySafeTileRailT : public CYapfReserveTrack<Types> {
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
	bool CanExpandUnderground() const { return HasAnyExtraplanarPortals(); }

	/** @copydoc CYapfBaseT::PfFollowNodeFunc */
	inline void PfFollowNode(Node &old_node)
	{
		TrackFollower follower{Yapf().GetVehicle(), Yapf().GetCompatibleRailTypes()};
		if (follower.Follow(old_node.GetLastTile(), old_node.GetLastTrackdir())) {
			if (follower.MaskReservedTracks()) Yapf().AddMultipleNodes(&old_node, follower);
		} else if (this->CanExpandUnderground()) {
			ExpandUndergroundRailEdges(Yapf(), old_node, false);
		}
	}

	/** @copydoc CYapfBaseT::TransportTypeCharFunc */
	inline char TransportTypeChar() const
	{
		return 't';
	}

	static bool stFindNearestSafeTile(const Train *v, TileIndex t1, Trackdir td, bool override_railtype)
	{
		/* Create pathfinder instance */
		Tpf pf1;
		bool result1;
		if (GetDebugLevel(DebugLevelID::yapfdesync) < 1 && GetDebugLevel(DebugLevelID::desync) < 2) {
			result1 = pf1.FindNearestSafeTile(v, t1, td, override_railtype, false);
		} else {
			bool found_path_1, found_path_2;
			pf1.FindNearestSafeTile(v, t1, td, override_railtype, true, &found_path_1);
			Tpf pf2;
			pf2.DisableCache(true);
			result1 = pf2.FindNearestSafeTile(v, t1, td, override_railtype, false, &found_path_2);
			if (found_path_1 != found_path_2) {
				Debug(desync, 0, "CACHE ERROR: FindSafeTile() = [{}, {}]", found_path_1 ? "T" : "F", found_path_2 ? "T" : "F");
				DumpState(pf1, pf2);
			} else if (found_path_2) {
				CYapfFollowAnySafeTileRailT::stDesyncCheck(pf1, pf2, "CACHE ERROR: FindSafeTile()", true);
			}
		}

		return result1;
	}

	bool FindNearestSafeTile(const Train *v, TileIndex t1, Trackdir td, bool override_railtype, bool dont_reserve, bool *found_path = nullptr)
	{
		/* Set origin and destination. */
		Yapf().SetOrigin(t1, td);
		Yapf().SetTreatFirstRedTwoWaySignalAsEOL(true);
		Yapf().SetDestination(v, override_railtype);

		bool bFound = Yapf().FindPath(v);
		if (found_path) *found_path = bFound;
		if (!bFound) return false;

		/* Found a destination, set as reservation target. */
		Node *node = Yapf().GetBestNode();
		this->SetReservationTarget(node, node->GetLastTile(), node->GetLastTrackdir());

		/* Walk through the path back to the origin. */
		auto &safe_position_nodes = CYapfReserveTrackSafePositionNodes<Node>::safe_position_nodes;
		safe_position_nodes.clear();
		Node *prev = nullptr;
		while (node->parent != nullptr) {
			prev = node;
			node = node->parent;

			safe_position_nodes.push_back(prev);
		}
		this->FindSafePositionOnSafePositionNodes();

		return dont_reserve || this->TryReservePath(nullptr, node->GetLastTile());
	}
};

template <class Types>
class CYapfFollowRailT : public CYapfReserveTrack<Types> {
public:
	typedef typename Types::Tpf Tpf; ///< the pathfinder class (derived from THIS class)
	typedef typename Types::TrackFollower TrackFollower;
	typedef typename Types::NodeList::Item Node; ///< this will be our node type
	typedef typename Node::Key Key; ///< key to hash tables
	bool native_route_search_delegated = false; ///< A fresh typed search owns the final route, not this obsolete tree.

protected:
	/** @copydoc CYapfBaseT::Yapf */
	inline Tpf &Yapf()
	{
		return *static_cast<Tpf *>(this);
	}

public:
	bool CanExpandUnderground()
	{
		const Train *v = Yapf().GetVehicle();
		/* A claimed surface partner can be on the far side of a tunnel.
		 * Destination detection still requires that partner's own platform. */
		return HasAnyExtraplanarPortals() && (v->current_order.IsBaseStationOrder() || v->current_order.IsType(OT_GOTO_DEPOT) ||
				(v->current_order.IsType(OT_GOTO_COUPLE) && Train::GetIfValid(v->Primary()->couple_target) != nullptr));
	}

	/** @copydoc CYapfBaseT::PfFollowNodeFunc */
	inline void PfFollowNode(Node &old_node)
	{
		const Train *v = Yapf().GetVehicle();
		/* Startup nodes bypass PfCalcCost: reject an already reached target
		 * before its required point, rather than continuing past the stop. */
		if (!Yapf().RailRouteRequiredPointSatisfied(old_node) && Yapf().PfDetectDestination(old_node.GetLastTile(), old_node.GetLastTrackdir())) return;
		TrackFollower follower(v);
		if (old_node.flags_u.flags_s.reverse_pending && old_node.segment->end_segment_reason.Any({EndSegmentReason::SafeTile, EndSegmentReason::Depot, EndSegmentReason::DeadEnd})) {
			Node *rev_node = &old_node;
			uint length = 0;
			while (rev_node != nullptr && !rev_node->segment->end_segment_reason.Test(EndSegmentReason::Reverse)) {
				length += rev_node->GetNodeLength(v, Yapf(), *this);
				rev_node = rev_node->parent;
			}
			if (rev_node != nullptr && length >= v->gcache.cached_total_length) {
				if (follower.Follow(rev_node->GetLastTile(), ReverseTrackdir(rev_node->GetLastTrackdir()))) {
					Yapf().AddMultipleNodes(&old_node, follower, [&](Node &n) {
						n.flags_u.flags_s.reverse_pending = false;
						n.flags_u.flags_s.teleport = true;
					});
				}
				return;
			} else if (old_node.segment->end_segment_reason.Any({EndSegmentReason::Depot, EndSegmentReason::DeadEnd})) {
				return;
			}
		}
		if (follower.Follow(old_node.GetLastTile(), old_node.GetLastTrackdir())) {
			Yapf().AddMultipleNodes(&old_node, follower);
		} else if (this->CanExpandUnderground()) {
			ExpandUndergroundRailEdges(Yapf(), old_node, true);
		}
	}

	/** @copydoc CYapfBaseT::TransportTypeCharFunc */
	inline char TransportTypeChar() const
	{
		return 't';
	}

	static Trackdir stChooseRailTrack(const Train *v, TileIndex tile, DiagDirection enterdir, TrackBits tracks, bool &path_found, bool reserve_track, PBSTileInfo *target, TileIndex *dest,
			std::optional<std::pair<TileIndex, Trackdir>> required_point = std::nullopt)
	{
		/* create pathfinder instance */
		Tpf pf1;
		if (required_point) pf1.SetRailRouteRequiredPoint(required_point->first, required_point->second);
		Trackdir result1;

		if (GetDebugLevel(DebugLevelID::yapfdesync) < 1 && GetDebugLevel(DebugLevelID::desync) < 2) {
			result1 = pf1.ChooseRailTrack(v, tile, enterdir, tracks, path_found, reserve_track, target, dest);
		} else {
			result1 = pf1.ChooseRailTrack(v, tile, enterdir, tracks, path_found, false, nullptr, nullptr);
			if (pf1.native_route_search_delegated) {
				/* Discovery may have selected a required-point node type. The
				 * comparison and actual reservation must use that final type too. */
				return YapfChooseNativeRailRoute(v, tile, enterdir, tracks, path_found, reserve_track, target, dest);
			}
			Tpf pf2;
			pf2.DisableCache(true);
			if (required_point) pf2.SetRailRouteRequiredPoint(required_point->first, required_point->second);
			Trackdir result2 = pf2.ChooseRailTrack(v, tile, enterdir, tracks, path_found, reserve_track, target, dest);
			if (result1 != result2) {
				Debug(desync, 0, "CACHE ERROR: ChooseRailTrack() = [{}, {}]", result1, result2);
				DumpState(pf1, pf2);
			} else if (result1 != INVALID_TRACKDIR && !pf1.native_route_search_delegated && !pf2.native_route_search_delegated) {
				CYapfFollowRailT::stDesyncCheck(pf1, pf2, "CACHE ERROR: ChooseRailTrack()", true);
			}
		}

		return result1;
	}

	inline Trackdir ChooseRailTrack(const Train *v, TileIndex tile, DiagDirection enterdir, TrackBits tracks, bool &path_found, bool reserve_track, PBSTileInfo *target, TileIndex *dest)
	{
		if (target != nullptr) *target = PBSTileInfo();
		if (dest != nullptr) *dest = INVALID_TILE;
		path_found = false;
		Yapf().SetDestination(v);
		if (!Yapf().HasDestination()) return INVALID_TRACKDIR;

		/* set origin and destination nodes */
		PBSTileInfo origin = FollowTrainReservation(v, nullptr, FollowTrainReservationFlag::OkayUnused);
		AutoYieldNativeRouteScope route_scope(v, origin.tile, origin.trackdir);
		route_scope.PrepareFromContext(origin.tile, origin.trackdir);
		Yapf().SetTraceRestrictProgramInputFlags({TraceRestrictProgramInputFlag::NativeRouteChoice});
		if (AutoYieldHasNativeRoute(v)) Yapf().SetRailRouteFilter([v](TileIndex here, Trackdir td) { return AutoYieldNativeRouteAllows(v, here, td); });
		Yapf().SetOrigin(origin.tile, origin.trackdir, INVALID_TILE, INVALID_TRACKDIR, 1);
		Yapf().SetTreatFirstRedTwoWaySignalAsEOL(true);

		/* find the best path */
		path_found = Yapf().FindPath(v);
		/* A route filter cannot change halfway through A*. A detector on the
		 * completed winning corridor establishes the decision, which a fresh
		 * native search applies from the unchanged PBS origin. */
		const YapfRailRouteFilter export_end = [&](TileIndex here, Trackdir direction) { return route_scope.ExportEnd(here, direction); };
		if ((path_found && route_scope.NeedsSelection() && route_scope.Select(YapfBuildRailRoute(v, Yapf(), true, 2048, export_end))) ||
				(!path_found && route_scope.RelaxForReplan())) {
			/* The fresh dispatch performs its own cached/uncached comparison.
			 * Comparing this superseded discovery tree with its final constrained
			 * counterpart would report a false cache error after a platform change. */
			this->native_route_search_delegated = true;
			return YapfChooseNativeRailRoute(v, tile, enterdir, tracks, path_found, reserve_track, target, dest);
		}

		/* Replace any previous prediction only during a real route request. */
		if (reserve_track) _underground_detector_approaches.erase(v->index);
		/* if path not found - return INVALID_TRACKDIR */
		Trackdir next_trackdir = INVALID_TRACKDIR;
		Node *node = Yapf().GetBestNode();
		if (node != nullptr) {
			/* reserve till end of path */
			this->SetReservationTarget(node, node->GetLastTile(), node->GetLastTrackdir());

			/* path was found or at least suggested
			 * walk through the path back to the origin */
			auto &safe_position_nodes = CYapfReserveTrackSafePositionNodes<Node>::safe_position_nodes;
			safe_position_nodes.clear();
			Node *prev = nullptr;
			while (node->parent != nullptr) {
				prev = node;
				node = node->parent;

				safe_position_nodes.push_back(prev);
			}
			this->FindSafePositionOnSafePositionNodes();

			/* If the best PF node has no parent, then there is no (valid) best next trackdir to return.
			 * This occurs when the PF is called while the train is already at its destination. */
			if (prev == nullptr) return INVALID_TRACKDIR;

			/* return trackdir from the best origin node (one of start nodes) */
			Node &best_next_node = *prev;
			next_trackdir = best_next_node.GetTrackdir();

			if (reserve_track && path_found) {
				if (dest != nullptr) *dest = Yapf().GetBestNode()->GetLastTile();
				const bool reserved = this->TryReservePath(target, node->GetLastTile(), false, true);
				if (reserved && route_scope.NeedsInspection()) route_scope.Commit(YapfBuildRailRoute(v, Yapf(), path_found, 2048, export_end));
				if (!reserved && route_scope.ReplanForSplit()) {
					/* Native failure has rolled back this attempted extension. Keep
					 * the existing owned prefix and apply split evidence only in a
					 * new search, with one retry shared by this scoped transaction. */
					this->native_route_search_delegated = true;
					return YapfChooseNativeRailRoute(v, tile, enterdir, tracks, path_found, reserve_track, target, dest);
				}
			}
		}

		/* Treat the path as found if stopped on the first two way signal(s). */
		path_found |= Yapf().stopped_on_first_two_way_signal;
		return next_trackdir;
	}

	static std::optional<bool> stCheckReverseTrain(const Train *v, TileIndex t1, Trackdir td1, TileIndex t2, Trackdir td2, int reverse_penalty, TraceRestrictProgramInputFlags tracerestrict_flags)
	{
		Tpf pf1;
		const auto result1 = pf1.CheckReverseTrain(v, t1, td1, t2, td2, reverse_penalty, tracerestrict_flags);
		if (!result1.has_value()) return std::nullopt;

		if (GetDebugLevel(DebugLevelID::yapfdesync) > 0 || GetDebugLevel(DebugLevelID::desync) >= 2) {
			Tpf pf2;
			pf2.DisableCache(true);
			const bool result2 = pf2.CheckReverseTrain(v, t1, td1, t2, td2, reverse_penalty, tracerestrict_flags).value_or(false);
			if (*result1 != result2) {
				Debug(desync, 2, "CACHE ERROR: CheckReverseTrain() = [{}, {}]", *result1, result2);
				DumpState(pf1, pf2);
			} else if (*result1) {
				CYapfFollowRailT::stDesyncCheck(pf1, pf2, "CACHE ERROR: CheckReverseTrain()", false);
			}
		}

		return result1;
	}

	inline std::optional<bool> CheckReverseTrain(const Train *v, TileIndex t1, Trackdir td1, TileIndex t2, Trackdir td2, int reverse_penalty, TraceRestrictProgramInputFlags tracerestrict_flags)
	{
		/* create pathfinder instance
		 * set origin and destination nodes */
		Yapf().SetOrigin(t1, td1, t2, td2, reverse_penalty);
		Yapf().SetTreatFirstRedTwoWaySignalAsEOL(false);
		Yapf().SetTraceRestrictProgramInputFlags(tracerestrict_flags);
		Yapf().SetDestination(v);
		if (!Yapf().HasDestination()) return std::nullopt;

		/* find the best path */
		if (!Yapf().FindPath(v)) return false;

		/* path was found
		 * walk through the path back to the origin */
		Node *node = Yapf().GetBestNode();
		while (node->parent != nullptr) {
			node = node->parent;
		}

		/* check if it was reversed origin */
		bool reversed = (node->cost != 0);
		return reversed;
	}
};

template <class Tpf_, class Ttrack_follower, template <class Types> class TdestinationT, template <class Types> class TfollowT, class TNodeList = CRailNodeList>
struct CYapfRail_TypesT {
	typedef CYapfRail_TypesT<Tpf_, Ttrack_follower, TdestinationT, TfollowT, TNodeList>  Types;

	typedef Tpf_                                Tpf;
	typedef Ttrack_follower                     TrackFollower;
	typedef TNodeList                           NodeList;
	typedef Train                               VehicleType;
	typedef CYapfBaseT<Types>                   PfBase;
	typedef TfollowT<Types>                     PfFollow;
	typedef CYapfOriginTileTwoWayT<Types>       PfOrigin;
	typedef TdestinationT<Types>                PfDestination;
	typedef CYapfSegmentCostCacheGlobalT<Types> PfCache;
	typedef CYapfCostRailT<Types>               PfCost;
};

template <typename Types>
struct CYapfRailBase : CYapfT<Types> {
	/* Declare TrackFollower here so a qualified lookup through a composed
	 * YAPF type (Tpf::TrackFollower) is unambiguous: CYapfT inherits several
	 * bases that each declare this typedef, which GCC rejects as ambiguous
	 * while clang accepts. */
	typedef typename Types::TrackFollower TrackFollower;
	typedef typename Types::NodeList::Item Node;

	/**
	 * In some cases an intermediate node branch should be pruned.
	 * The most prominent case is when a red EOL signal is encountered, but
	 * there was a segment change (e.g. a rail type change) before that. If
	 * the branch would not be pruned, the rail type change location would
	 * remain the best intermediate node, and thus the vehicle would still
	 * go towards the red EOL signal.
	 * @param n The node to start pruning at.
	 */
	void PruneIntermediateNodeBranch(Node *n)
	{
		bool intermediate_on_branch = false;
		while (n != nullptr && !n->segment->end_segment_reason.Test(EndSegmentReason::ChoiceFollows)) {
			if (n == this->best_intermediate_node) intermediate_on_branch = true;
			n = n->parent;
		}
		if (intermediate_on_branch) this->best_intermediate_node = n;
	}
};

struct CYapfRail         : CYapfRailBase<CYapfRail_TypesT<CYapfRail        , CFollowTrackRail    , CYapfDestinationTileOrStationRailT, CYapfFollowRailT>> {};
struct CYapfRailNo90     : CYapfRailBase<CYapfRail_TypesT<CYapfRailNo90    , CFollowTrackRailNo90, CYapfDestinationTileOrStationRailT, CYapfFollowRailT>> {};

/* Only a multi-outlet plan with a still-future mandatory Clear uses these
 * separate nodes. All unplanned and single-outlet searches retain CRailNodeList. */
struct CYapfRailRequiredPoint : CYapfRailBase<CYapfRail_TypesT<CYapfRailRequiredPoint, CFollowTrackRail, CYapfDestinationTileOrStationRailT, CYapfFollowRailT, CRailRequiredPointNodeList>> {};
struct CYapfRailRequiredPointNo90 : CYapfRailBase<CYapfRail_TypesT<CYapfRailRequiredPointNo90, CFollowTrackRailNo90, CYapfDestinationTileOrStationRailT, CYapfFollowRailT, CRailRequiredPointNodeList>> {};

static Trackdir YapfChooseNativeRailRoute(const Train *v, TileIndex tile, DiagDirection enterdir, TrackBits tracks,
		bool &path_found, bool reserve_track, PBSTileInfo *target, TileIndex *dest)
{
	const PBSTileInfo origin = FollowTrainReservation(v, nullptr, FollowTrainReservationFlag::OkayUnused);
	AutoYieldNativeRouteScope route_scope(v, origin.tile, origin.trackdir);
	route_scope.PrepareFromContext(origin.tile, origin.trackdir);
	const auto required = AutoYieldNativeRouteRequiredPoint(v, origin.tile, origin.trackdir);
	if (required) {
		return _settings_game.pf.forbid_90_deg
				? CYapfRailRequiredPointNo90::stChooseRailTrack(v, tile, enterdir, tracks, path_found, reserve_track, target, dest, required)
				: CYapfRailRequiredPoint::stChooseRailTrack(v, tile, enterdir, tracks, path_found, reserve_track, target, dest, required);
	}
	return _settings_game.pf.forbid_90_deg
			? CYapfRailNo90::stChooseRailTrack(v, tile, enterdir, tracks, path_found, reserve_track, target, dest)
			: CYapfRail::stChooseRailTrack(v, tile, enterdir, tracks, path_found, reserve_track, target, dest);
}

struct CYapfAnyDepotRail     : CYapfRailBase<CYapfRail_TypesT<CYapfAnyDepotRail,     CFollowTrackRail    , CYapfDestinationAnyDepotRailT     , CYapfFollowAnyDepotRailT>> {};
struct CYapfAnyDepotRailNo90 : CYapfRailBase<CYapfRail_TypesT<CYapfAnyDepotRailNo90, CFollowTrackRailNo90, CYapfDestinationAnyDepotRailT     , CYapfFollowAnyDepotRailT>> {};

struct CYapfAnySafeTileRail     : CYapfRailBase<CYapfRail_TypesT<CYapfAnySafeTileRail    , CFollowTrackFreeRail    , CYapfDestinationAnySafeTileRailT , CYapfFollowAnySafeTileRailT>> {};
struct CYapfAnySafeTileRailNo90 : CYapfRailBase<CYapfRail_TypesT<CYapfAnySafeTileRailNo90, CFollowTrackFreeRailNo90, CYapfDestinationAnySafeTileRailT , CYapfFollowAnySafeTileRailT>> {};

static const int RVTRANSPORT_YAPF_PROBE_MAX_NODES = 10000; // bounds the cost of one platform probe

/* Vehicle transport: probe whether a dropped train leaving a platform end can reach a specific
 * rail station. Uses the same real-world follower as the engine's own reversal decision
 * (CFollowTrackRail + CYapfFollowRailT), so signal states are honoured exactly as the train
 * will experience them when departing. */
struct CYapfReachStationRail     : CYapfRailBase<CYapfRail_TypesT<CYapfReachStationRail    , CFollowTrackRail    , CYapfDestinationTileOrStationRailT, CYapfFollowRailT>> {};
struct CYapfReachStationRailNo90 : CYapfRailBase<CYapfRail_TypesT<CYapfReachStationRailNo90, CFollowTrackRailNo90, CYapfDestinationTileOrStationRailT, CYapfFollowRailT>> {};

template <class Tpf_>
static bool YapfCanReachStation(const Train *v, TileIndex tile, Trackdir td, StationID station,
		uint max_nodes = RVTRANSPORT_YAPF_PROBE_MAX_NODES, bool admission_probe = false, uint *nodes_used = nullptr)
{
	Tpf_ pf;
	pf.SetOrigin(tile, td, INVALID_TILE, INVALID_TRACKDIR, 1);
	/* A temporary red block cannot disprove a parking lane's continuation.
	 * Actual departure still requires the normal PBS reservation checks. */
	pf.SetTreatFirstRedTwoWaySignalAsEOL(!admission_probe);
	pf.SetDestinationStation(v, station, tile);
	if (!pf.HasDestination()) {
		if (nodes_used != nullptr) *nodes_used = 0;
		return false;
	}
	pf.SetMaxSearchNodes(max_nodes);
	/* The search is capped by max_nodes, so its result must not depend on a peer's
	 * local cache history. See the explanation in stFindNearestDepotTwoWay. */
	pf.DisableCache(true);
	const bool found = pf.FindPath(v);
	if (nodes_used != nullptr) *nodes_used = std::min(max_nodes, std::max(1u, uint(pf.num_steps)));
	return found;
}

bool YapfTrainCanReachStation(const Train *v, TileIndex tile, Trackdir td, StationID station)
{
	return _settings_game.pf.forbid_90_deg
		? YapfCanReachStation<CYapfReachStationRailNo90>(v, tile, td, station)
		: YapfCanReachStation<CYapfReachStationRail>(v, tile, td, station);
}

bool YapfTrainCanReachStationBounded(const Train *v, TileIndex tile, Trackdir td, StationID station, uint max_nodes, uint &nodes_used)
{
	nodes_used = 0;
	if (max_nodes == 0 || !IsValidTile(tile) || !IsValidTrackdir(td) || !Station::IsValidID(station)) return false;
	/* The success of a capped search cannot depend on a client's local cache
	 * history. Use the ordinary destination/follower/cost rules, without a
	 * reservation transaction or speculative modification of the vehicle. */
	return _settings_game.pf.forbid_90_deg
		? YapfCanReachStation<CYapfReachStationRailNo90>(v, tile, td, station, max_nodes, true, &nodes_used)
		: YapfCanReachStation<CYapfReachStationRail>(v, tile, td, station, max_nodes, true, &nodes_used);
}

/** Export a completed native node chain without confusing skipped platforms
 * with bridge/tunnel arcs or silently dropping a turnaround. */
template <class Tpf>
static YapfRailRouteReason YapfExportRailRoute(const Train *v, Tpf &pf, uint max_path_steps, std::vector<YapfRailRouteStep> &path, const YapfRailRouteFilter &export_end)
{
	using Node = typename Tpf::Node;
	using TrackFollower = typename Tpf::TrackFollower;
	std::vector<const Node *> nodes;
	for (const Node *node = pf.GetBestNode(); node != nullptr; node = node->parent) {
		if (nodes.size() >= max_path_steps) return YapfRailRouteReason::RouteLimit;
		if (node->flags_u.flags_s.teleport || node->flags_u.flags_s.reverse_pending) return YapfRailRouteReason::UnsupportedReverse;
		nodes.push_back(node);
	}
	if (nodes.empty()) return YapfRailRouteReason::InvalidTrace;
	std::reverse(nodes.begin(), nodes.end());
	if (export_end) for (const Node *node : nodes) {
		if (node->parent == nullptr) continue;
		/* A local prefix must not hide a later depot/platform turnaround.
		 * Check every selected native node boundary even beyond export_end;
		 * this is O(native nodes), not a replay of the distant tile corridor. */
		const Node *parent = node->parent;
		if (node->underground_entrance != INVALID_TILE) continue;
		TrackFollower follower{v, pf.GetCompatibleRailTypes()};
		if (!follower.Follow(parent->GetLastTile(), parent->GetLastTrackdir())) return YapfRailRouteReason::InvalidTrace;
		if (follower.new_tile == parent->GetLastTile()) return YapfRailRouteReason::UnsupportedReverse;
		if (follower.new_tile != node->GetTile() || !HasTrackdir(follower.new_td_bits, node->GetTrackdir())) return YapfRailRouteReason::InvalidTrace;
	}

	bool exported = false;
	auto append = [&](YapfRailRouteStep step) {
		if (path.size() >= max_path_steps) return false;
		path.push_back(step);
		exported = export_end && export_end(step.tile, step.trackdir);
		return true;
	};
	if (!append({nodes.front()->GetTile(), nodes.front()->GetTrackdir()})) return YapfRailRouteReason::RouteLimit;
	if (exported) return YapfRailRouteReason::Complete;

	/* Each node starts after one follower transition from its parent and then
	 * contains a non-branching native segment. Replay exactly those transitions;
	 * no new path choice is made while exporting the selected chain. */
	auto follow = [&](TileIndex target, Trackdir target_td, bool branch) {
		const YapfRailRouteStep previous = path.back();
		TrackFollower follower{v, pf.GetCompatibleRailTypes()};
		if (!follower.Follow(previous.tile, previous.trackdir)) return YapfRailRouteReason::InvalidTrace;
		if (follower.new_tile == previous.tile) return YapfRailRouteReason::UnsupportedReverse;
		if (branch) {
			if (follower.new_tile != target || !HasTrackdir(follower.new_td_bits, target_td)) return YapfRailRouteReason::InvalidTrace;
		} else {
			if (KillFirstBit(follower.new_td_bits) != TRACKDIR_BIT_NONE) return YapfRailRouteReason::InvalidTrace;
			target = follower.new_tile;
			target_td = FindFirstTrackdir(follower.new_td_bits);
		}
		if (follower.is_station && follower.tiles_skipped > 0) {
			auto p = RailPlatformPosition{target, target_td}.Reverse();
			for (int i = 0; i < follower.tiles_skipped; ++i) p = p.Next();
			p = p.Reverse();
			for (int i = 0; i < follower.tiles_skipped; ++i, p = p.Next()) {
				if (!append({p.tile, p.td})) return YapfRailRouteReason::RouteLimit;
				if (exported) return YapfRailRouteReason::Complete;
			}
		}
		YapfRailRouteStep next{target, target_td};
		if (follower.is_bridge || follower.is_tunnel) {
			next.wormhole_from = previous.tile;
			next.wormhole_from_trackdir = previous.trackdir;
			next.wormhole_tiles = follower.tiles_skipped;
		}
		return append(next) ? YapfRailRouteReason::Complete : YapfRailRouteReason::RouteLimit;
	};

	for (const Node *node : nodes) {
		if (node->underground_entrance != INVALID_TILE) {
			const Trackdir into = DiagDirToDiagTrackdir(GetExtraplanarPortalInwardDir(node->underground_entrance));
			const Trackdir out = DiagDirToDiagTrackdir(GetExtraplanarPortalOutwardDir(node->underground_exit));
			if (!append({node->underground_entrance, into})) return YapfRailRouteReason::RouteLimit;
			if (exported) return YapfRailRouteReason::Complete;
			if (!append({node->underground_exit, out, node->underground_entrance, into, node->underground_distance - 2})) return YapfRailRouteReason::RouteLimit;
			if (exported) return YapfRailRouteReason::Complete;
			TrackFollower onward(v);
			const auto outward = TrackdirToExitdir(out);
			if (!onward.FollowFromUndergroundExit(node->underground_exit, outward) || onward.new_tile != node->GetTile()) return YapfRailRouteReason::InvalidTrace;
			if (onward.is_station) {
				const TileIndexDiff offset = TileOffsByDiagDir(outward);
				for (int skipped = onward.tiles_skipped; skipped > 0; --skipped) {
					if (!append({onward.new_tile - offset * skipped, node->GetTrackdir()})) return YapfRailRouteReason::RouteLimit;
					if (exported) return YapfRailRouteReason::Complete;
				}
			}
			if (!append({node->GetTile(), node->GetTrackdir()})) return YapfRailRouteReason::RouteLimit;
			if (exported) return YapfRailRouteReason::Complete;
		} else if (node->parent != nullptr) {
			const auto reason = follow(node->GetTile(), node->GetTrackdir(), true);
			if (reason != YapfRailRouteReason::Complete) return reason;
			if (exported) return YapfRailRouteReason::Complete;
		}
		while (path.back().tile != node->GetLastTile() || path.back().trackdir != node->GetLastTrackdir()) {
			const auto reason = follow(INVALID_TILE, INVALID_TRACKDIR, false);
			if (reason != YapfRailRouteReason::Complete) return reason;
			if (exported) return YapfRailRouteReason::Complete;
		}
	}
	return YapfRailRouteReason::Complete;
}

/** Export an already executed native search; never invokes a second search. */
template <class Tpf>
static YapfRailRoute YapfBuildRailRoute(const Train *v, Tpf &pf, bool found, uint max_path_steps, const YapfRailRouteFilter &export_end)
{
	YapfRailRoute result;
	result.nodes = uint(pf.num_steps);
	if (!found) {
		result.reason = pf.nodes.OpenCount() != 0 ? YapfRailRouteReason::NodeBudget : YapfRailRouteReason::NoPath;
		return result;
	}
	result.destination_cost = pf.GetBestNode()->cost;
	result.reason = YapfExportRailRoute(v, pf, max_path_steps, result.path, export_end);
	result.complete = result.reason == YapfRailRouteReason::Complete;
	if (result.complete) {
		result.cost = result.destination_cost;
	} else {
		/* A partial trace is never presented as a usable selected corridor. */
		result.path.clear();
	}
	return result;
}

template <class Tpf>
static YapfRailRoute YapfPlanRailRoute(const Train *v, TileIndex origin, Trackdir td, uint max_nodes,
		const YapfRailRouteFilter &filter, TileIndex exact_target, Trackdir exact_td, uint max_path_steps,
		std::optional<std::pair<TileIndex, Trackdir>> required_point, const YapfRailRouteFilter &export_end,
		StationID station_override, bool first_red_eol)
{
	YapfRailRoute result;
	Tpf pf;
	if (required_point) pf.SetRailRouteRequiredPoint(required_point->first, required_point->second);
	pf.SetOrigin(origin, td, INVALID_TILE, INVALID_TRACKDIR, 1);
	pf.SetTreatFirstRedTwoWaySignalAsEOL(first_red_eol);
	if (station_override != StationID::Invalid()) {
		pf.SetDestinationStation(v, station_override, origin, Waypoint::IsValidID(station_override) ? StationType::RailWaypoint : StationType::Rail);
	} else if (exact_target != INVALID_TILE) {
		pf.SetDestinationTile(v, exact_target, exact_td);
		pf.SetRailRouteTarget(exact_target, exact_td);
	} else {
		/* A future departure query has a different origin from the live train.
		 * Use that origin for the native nearest-station heuristic as well. */
		if (v->current_order.IsType(OT_GOTO_STATION) || v->current_order.IsType(OT_GOTO_WAYPOINT)) {
			pf.SetDestinationStation(v, v->current_order.GetDestination().ToStationID(), origin,
					v->current_order.IsType(OT_GOTO_STATION) ? StationType::Rail : StationType::RailWaypoint);
		} else {
			pf.SetDestination(v);
		}
	}
	if (!pf.HasDestination()) {
		result.reason = YapfRailRouteReason::NoPath;
		return result;
	}
	pf.SetRailRouteFilter(filter);
	/* A bounded result must never depend on a client's segment cache history.
	 * This also keeps query-specific filters and endpoints out of that cache. */
	pf.DisableCache(true);
	pf.SetMaxSearchNodes(max_nodes);
	if (filter && !filter(origin, td)) {
		result.reason = YapfRailRouteReason::NoPath;
		return result;
	}
	const bool found = pf.FindPath(v);
	result = YapfBuildRailRoute(v, pf, found, max_path_steps, export_end);
	result.nodes = std::min(max_nodes, std::max(1u, result.nodes));
	return result;
}

YapfRailRoute YapfTrainPlanRoute(const Train *v, TileIndex origin, Trackdir td, uint max_nodes,
		const YapfRailRouteFilter &filter, TileIndex exact_target, Trackdir exact_td, uint max_path_steps,
		std::optional<std::pair<TileIndex, Trackdir>> required_point, const YapfRailRouteFilter &export_end,
		StationID station_override, bool first_red_eol)
{
	YapfRailRoute result;
	if (v == nullptr || max_nodes == 0 || max_nodes > uint(std::numeric_limits<int>::max()) || max_path_steps == 0 ||
			!IsValidTile(origin) || !IsValidTrackdir(td) || !HasTrackdir(GetTileTrackdirBits(origin, TransportType::Rail, 0), td)) return result;
	if (station_override != StationID::Invalid() && !Station::IsValidID(station_override) && !Waypoint::IsValidID(station_override)) return result;
	if (required_point && (!IsValidTile(required_point->first) || !IsValidTrackdir(required_point->second) ||
			!HasTrackdir(GetTileTrackdirBits(required_point->first, TransportType::Rail, 0), required_point->second))) return result;
	if (station_override != StationID::Invalid()) {
		/* The override supplies the entire destination; exact_target belongs to a
		 * different query mode and is not silently combined with it. */
	} else if (exact_target != INVALID_TILE) {
		if (!IsValidTile(exact_target) || (exact_td != INVALID_TRACKDIR &&
				(!IsValidTrackdir(exact_td) || !HasTrackdir(GetTileTrackdirBits(exact_target, TransportType::Rail, 0), exact_td)))) return result;
		if (HasStationTileRail(exact_target)) {
			/* The native follower compresses a platform to its directed far end.
			 * Do not fabricate a complete path to a tile that it skipped over. */
			const RailPlatformPosition target{exact_target, exact_td};
			if (exact_td == INVALID_TRACKDIR || (target.IsPlatform() && target.Next().IsContinuationOf(target))) {
				result.reason = YapfRailRouteReason::UnsupportedTarget;
				return result;
			}
		}
	} else {
		switch (v->current_order.GetType()) {
			case OT_GOTO_STATION:
				if (!Station::IsValidID(v->current_order.GetDestination().ToStationID())) return result;
				break;
			case OT_GOTO_WAYPOINT:
				if (!Waypoint::IsValidID(v->current_order.GetDestination().ToStationID())) return result;
				break;
			case OT_GOTO_DEPOT:
				if (!IsValidTile(v->dest_tile)) return result;
				break;
			default:
				return result;
		}
	}
	if (required_point) {
		return _settings_game.pf.forbid_90_deg
				? YapfPlanRailRoute<CYapfRailRequiredPointNo90>(v, origin, td, max_nodes, filter, exact_target, exact_td, max_path_steps, required_point, export_end, station_override, first_red_eol)
				: YapfPlanRailRoute<CYapfRailRequiredPoint>(v, origin, td, max_nodes, filter, exact_target, exact_td, max_path_steps, required_point, export_end, station_override, first_red_eol);
	}
	return _settings_game.pf.forbid_90_deg
		? YapfPlanRailRoute<CYapfRailNo90>(v, origin, td, max_nodes, filter, exact_target, exact_td, max_path_steps, std::nullopt, export_end, station_override, first_red_eol)
		: YapfPlanRailRoute<CYapfRail>(v, origin, td, max_nodes, filter, exact_target, exact_td, max_path_steps, std::nullopt, export_end, station_override, first_red_eol);
}

YapfRailRoute YapfTrainPlanRouteForReachability(const Train *v, TileIndex origin, Trackdir td, uint max_nodes)
{
	return YapfTrainPlanRoute(v, origin, td, max_nodes, {}, INVALID_TILE, INVALID_TRACKDIR, 16384,
			std::nullopt, {}, StationID::Invalid(), false);
}


Track YapfTrainChooseTrack(const Train *v, TileIndex tile, DiagDirection enterdir, TrackBits tracks, bool &path_found, bool reserve_track, PBSTileInfo *target, TileIndex *dest)
{
	Trackdir td_ret = YapfChooseNativeRailRoute(v, tile, enterdir, tracks, path_found, reserve_track, target, dest);


	return (td_ret != INVALID_TRACKDIR) ? TrackdirToTrack(td_ret) : FindFirstTrack(tracks);
}

struct CYapfCoupleRail     : CYapfRailBase<CYapfRail_TypesT<CYapfCoupleRail,     CFollowTrackRail,     CYapfDestinationTrainRailT, CYapfFollowCoupleRailT>> {};
struct CYapfCoupleRailNo90 : CYapfRailBase<CYapfRail_TypesT<CYapfCoupleRailNo90, CFollowTrackRailNo90, CYapfDestinationTrainRailT, CYapfFollowCoupleRailT>> {};

/**
 * Find the track to take when approaching another train to couple with.
 * @param v The train to find a track for.
 * @param dont_reserve Whether to skip making a reservation.
 * @param couple_target Contact-end vehicle found, if requested.
 * @param couple_cost Physical route cost, if requested.
 * @param criteria Optional future coupling order; never replaces the vehicle's active order.
 * @param only_target Optional exclusive destination for a read-only comparison query.
 * @param max_nodes Optional additional node limit; zero uses the normal setting.
 * @return The track to take, or #INVALID_TRACK if no path was found.
 */
Track YapfTrainCoupleTrack(const Train *v, bool dont_reserve, Train **couple_target, uint32_t *couple_cost, const Order *criteria, const Train *only_target, uint32_t max_nodes)
{
	if (couple_target != nullptr) *couple_target = nullptr;
	if (couple_cost != nullptr) *couple_cost = 0;
	Trackdir ret = _settings_game.pf.forbid_90_deg
		? CYapfCoupleRailNo90::stFindNearestCoupleTrain(v, dont_reserve, couple_target, couple_cost, criteria, only_target, max_nodes)
		: CYapfCoupleRail::stFindNearestCoupleTrain(v, dont_reserve, couple_target, couple_cost, criteria, only_target, max_nodes);

	return (ret != INVALID_TRACKDIR) ? TrackdirToTrack(ret) : INVALID_TRACK;
}

static bool YapfTrainCheckReverse(const Train *v, TileIndex tile, Trackdir td, TileIndex tile_rev, Trackdir td_rev, int reverse_penalty, bool station_departure = false)
{
	TraceRestrictProgramInputFlags input_flags{};
	if (station_departure) input_flags.Set(TraceRestrictProgramInputFlag::StationDepartureDirection);
	bool swapped = false;
	if (reverse_penalty < 0) {
		reverse_penalty = -reverse_penalty;
		swapped = true;
		input_flags.Set(TraceRestrictProgramInputFlag::InvertDrivingDirection);

		std::swap(tile, tile_rev);
		std::swap(td, td_rev);
	} else if (reverse_penalty == 0) {
		/* slightly hackish: If the pathfinders finds a path, the cost of the first node is tested to distinguish between forward- and reverse-path. */
		reverse_penalty = 1;
	}

	if (v->current_order.IsType(OT_GOTO_COUPLE)) {
		const bool reverse = _settings_game.pf.forbid_90_deg
				? CYapfCoupleRailNo90::stCheckCoupleReverse(v, tile, td, tile_rev, td_rev, reverse_penalty, input_flags)
				: CYapfCoupleRail::stCheckCoupleReverse(v, tile, td, tile_rev, td_rev, reverse_penalty, input_flags);
		return reverse != swapped;
	}

	const auto reverse = _settings_game.pf.forbid_90_deg
		? CYapfRailNo90::stCheckReverseTrain(v, tile, td, tile_rev, td_rev, reverse_penalty, input_flags)
		: CYapfRail::stCheckReverseTrain(v, tile, td, tile_rev, td_rev, reverse_penalty, input_flags);

	return reverse.has_value() && *reverse != swapped;
}

constexpr int DRIVING_BACKWARDS_PENALTY = 100 * YAPF_TILE_LENGTH;

bool YapfTrainCheckReverse(const Train *v, bool station_departure)
{
	/* A couple order without a destination is re-evaluated by ProcessOrders
	 * every tick. Prove that a potential partner exists before walking both
	 * ends of the entire rail network just to find none again. */
	if (v->current_order.IsType(OT_GOTO_COUPLE) && !HasPotentialCoupleTarget(v)) return false;
	const Train *moving_front = v->GetMovingFront();
	const Train *moving_back = v->GetMovingBack();

	/* get trackdirs of both ends */
	Trackdir td = moving_front->GetVehicleTrackdir();
	Trackdir td_rev = ReverseTrackdir(moving_back->GetVehicleTrackdir());

	/* tiles where front and back are */
	TileIndex tile = moving_front->tile;
	TileIndex tile_rev = moving_back->tile;

	int reverse_penalty = 0;

	/* Consider whether the train might change its speed by backing up instead
	 * of flipping: each end leads in one direction, and only ends without a
	 * driving cab restrict the speed. */
	const bool driving_backwards = v->vehicle_flags.Test(VehicleFlag::DrivingBackwards);
	const bool leading_end_fast = driving_backwards ? v->Last()->CanLeadTrain() : v->First()->CanLeadTrain();
	const bool flipped_end_fast = driving_backwards ? v->First()->CanLeadTrain() : v->Last()->CanLeadTrain();
	if (_settings_game.difficulty.train_flip_reverse_allowed == TrainFlipReversingAllowed::None
			&& leading_end_fast != flipped_end_fast
			&& moving_front->track != TRACK_BIT_DEPOT && moving_back->track != TRACK_BIT_DEPOT) {
		if (leading_end_fast) {
			/* We're currently driving at full speed, and would rather not reverse if possible. */
			reverse_penalty += DRIVING_BACKWARDS_PENALTY;
		} else {
			/* We're currently driving slowly, prefer reversing. */
			reverse_penalty -= DRIVING_BACKWARDS_PENALTY;
		}
	}

	if (moving_front->track & TRACK_BIT_WORMHOLE) {
		/* front in tunnel / on bridge */
		DiagDirection dir_into_wormhole = GetTunnelBridgeDirection(tile);

		/* Current position of the train in the wormhole */
		TileIndex cur_tile = TileVirtXY(moving_front->x_pos, moving_front->y_pos);

		/* Add distance to drive in the wormhole as penalty for the forward path, i.e. bonus for the reverse path
		 * Note: Negative penalties are ok for the start tile. */
		if (TrackdirToExitdir(td) == dir_into_wormhole) {
			reverse_penalty += DistanceManhattan(cur_tile, tile) * YAPF_TILE_LENGTH;
		} else {
			reverse_penalty -= DistanceManhattan(cur_tile, tile) * YAPF_TILE_LENGTH;
		}
	}

	if (moving_back->track & TRACK_BIT_WORMHOLE) {
		/* back in tunnel / on bridge */
		DiagDirection dir_into_wormhole = GetTunnelBridgeDirection(tile_rev);

		/* Current position of the last wagon in the wormhole */
		TileIndex cur_tile = TileVirtXY(moving_back->x_pos, moving_back->y_pos);

		/* Add distance to drive in the wormhole as penalty for the revere path. */
		if (TrackdirToExitdir(td_rev) == dir_into_wormhole) {
			reverse_penalty -= DistanceManhattan(cur_tile, tile_rev) * YAPF_TILE_LENGTH;
		} else {
			reverse_penalty += DistanceManhattan(cur_tile, tile_rev) * YAPF_TILE_LENGTH;
		}
	}

	return YapfTrainCheckReverse(v, tile, td, tile_rev, td_rev, reverse_penalty, station_departure);
}

bool YapfTrainCheckDepotReverse(const Train *v, TileIndex forward_depot, TileIndex reverse_depot)
{
	int reverse_penalty = 1;
	/* Prefer the exit orientation whose leading end has a driving cab;
	 * a preference only exists when exactly one end can lead. */
	const bool front_can_lead_d = v->First()->CanLeadTrain();
	const bool back_can_lead_d = v->Last()->CanLeadTrain();
	if (_settings_game.difficulty.train_flip_reverse_allowed == TrainFlipReversingAllowed::None && front_can_lead_d != back_can_lead_d) {
		/* Apply penalties to prefer driving out in forward direction. */
		if (v->vehicle_flags.Test(VehicleFlag::DrivingBackwards)) {
			/* Prefer reverse depot. */
			reverse_penalty = -DRIVING_BACKWARDS_PENALTY;
		} else {
			/* Prefer forward depot. */
			reverse_penalty = DRIVING_BACKWARDS_PENALTY;
		}
	}

	return YapfTrainCheckReverse(v, forward_depot, DiagDirToDiagTrackdir(GetRailDepotDirection(forward_depot)),
			reverse_depot, DiagDirToDiagTrackdir(GetRailDepotDirection(reverse_depot)), reverse_penalty);
}

/** Search the surface continuation of an underground route from its exit. */
FindDepotData YapfTrainFindDepotFrom(const Train *v, TileIndex tile, Trackdir td, int max_cost)
{
	return _settings_game.pf.forbid_90_deg
		? CYapfAnyDepotRailNo90::stFindNearestDepotTwoWay(v, tile, td, tile, td, max_cost, YAPF_INFINITE_PENALTY)
		: CYapfAnyDepotRail::stFindNearestDepotTwoWay(v, tile, td, tile, td, max_cost, YAPF_INFINITE_PENALTY);
}

FindDepotData YapfTrainFindDepotFromBuriedExit(const Train *v, TileIndex exit, int max_cost, UndergroundPathSignal previous)
{
	const auto outward = GetExtraplanarPortalOutwardDir(exit);
	if (outward == DiagDirection::Invalid || !CanUseExtraplanarEntrance(v, exit)) return {};
	const auto td = DiagDirToDiagTrackdir(outward);
	return _settings_game.pf.forbid_90_deg
		? CYapfAnyDepotRailNo90::stFindNearestDepotFromBuriedExit(v, exit, td, max_cost, previous)
		: CYapfAnyDepotRail::stFindNearestDepotFromBuriedExit(v, exit, td, max_cost, previous);
}

FindDepotData YapfTrainFindNearestDepot(const Train *v, int max_penalty)
{
	const Train *moving_back = v->GetMovingBack();

	PBSTileInfo origin = FollowTrainReservation(v, nullptr, FollowTrainReservationFlag::OkayUnused);
	/* A buried tail's cached vehicle tile is a portal, not a native origin. */
	const Trackdir rear_direction = IsTrainOnBuriedRail(moving_back) ? INVALID_TRACKDIR : moving_back->GetVehicleTrackdir();
	const Trackdir td_rev = IsValidTrackdir(rear_direction) ? ReverseTrackdir(rear_direction) : INVALID_TRACKDIR;
	const TileIndex last_tile = td_rev == INVALID_TRACKDIR ? INVALID_TILE : moving_back->tile;

	return _settings_game.pf.forbid_90_deg
		? CYapfAnyDepotRailNo90::stFindNearestDepotTwoWay(v, origin.tile, origin.trackdir, last_tile, td_rev, max_penalty, YAPF_INFINITE_PENALTY)
		: CYapfAnyDepotRail::stFindNearestDepotTwoWay(v, origin.tile, origin.trackdir, last_tile, td_rev, max_penalty, YAPF_INFINITE_PENALTY);
}

bool YapfTrainFindNearestSafeTile(const Train *v, TileIndex tile, Trackdir td, bool override_railtype)
{
	return _settings_game.pf.forbid_90_deg
		? CYapfAnySafeTileRailNo90::stFindNearestSafeTile(v, tile, td, override_railtype)
		: CYapfAnySafeTileRail::stFindNearestSafeTile(v, tile, td, override_railtype);
}

/** if any track changes, this counter is incremented - that will invalidate segment cost cache */
int CSegmentCostCacheBase::s_rail_change_counter = 0;

void YapfCheckRailSignalPenalties()
{
	bool negative = false;
	int p0 = _settings_game.pf.yapf.rail_look_ahead_signal_p0;
	int p1 = _settings_game.pf.yapf.rail_look_ahead_signal_p1;
	int p2 = _settings_game.pf.yapf.rail_look_ahead_signal_p2;
	for (int i = 0; i < (int) _settings_game.pf.yapf.rail_look_ahead_max_signals; i++) {
		if (p0 + i * (p1 + i * p2) < 0) negative = true;
	}
	if (negative) {
		Debug(misc, 0, "Settings: pf.yapf.rail_look_ahead_signal_p0, pf.yapf.rail_look_ahead_signal_p1, pf.yapf.rail_look_ahead_signal_p2 and pf.yapf.rail_look_ahead_max_signal "
				"are set to incorrect values (i.e. resulting in negative penalties), negative penalties will be truncated");
	}
}
