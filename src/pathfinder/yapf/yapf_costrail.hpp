/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file yapf_costrail.hpp Cost determination for rails. */

#ifndef YAPF_COSTRAIL_HPP
#define YAPF_COSTRAIL_HPP

#include <vector>
#include <functional>

#include "../../pbs.h"
#include "../../bridge_deck_rail.h"
#include "../../bridge_junction.h"
#include "../../bridge_signal.h"
#include "../../bridge_map.h"
#include "../../station_base.h"
#include "../../tunnelbridge_map.h"
#include "../../underground_rail.h"
#include "../../rail_platform_geometry.h"
#include "../../tracerestrict.h"
#include "../../tracerestrict_early_route.h"
#include "../follow_track.hpp"
#include "../pathfinder_type.h"
#include "yapf_type.hpp"
#include "yapf_costbase.hpp"

template <class Types>
class CYapfCostRailT : public CYapfCostBase {
public:
	typedef typename Types::Tpf Tpf; ///< the pathfinder class (derived from THIS class)
	typedef typename Types::TrackFollower TrackFollower;
	typedef typename Types::NodeList::Item Node; ///< this will be our node type
	typedef typename Node::Key Key; ///< key to hash tables
	typedef typename Node::CachedData CachedData;

protected:

	/** Structure used inside PfCalcCost() to keep basic tile information. */
	struct TILE {
		TileIndex   tile;
		Trackdir    td;
		TileType    tile_type;
		RailType    rail_type;
		bool        on_bridge_junction;

		TILE() : tile(INVALID_TILE), td(INVALID_TRACKDIR), tile_type(TileType::Void), rail_type(INVALID_RAILTYPE), on_bridge_junction(false) { }

		TILE(TileIndex tile, Trackdir td, bool bridge_junction = false)
			: tile(tile),
			  td(td),
			  tile_type(bridge_junction ? TileType::TunnelBridge : GetTileType(tile)),
			  rail_type((bridge_junction || (IsBridgeAbove(tile) && !IsBridgeTile(tile))) ? GetRailType(GetNorthernBridgeEnd(tile)) : GetTileRailTypeByTrack(tile, TrackdirToTrack(td))),
			  on_bridge_junction(bridge_junction) { }
	};

protected:
	/**
	 * @note maximum cost doesn't work with caching enabled
	 * @todo fix maximum cost failing with caching (e.g. FS#2900)
	 */
	int max_cost = 0;
	bool disable_cache = false;
	std::vector<int> sig_look_ahead_costs = {};
	bool treat_first_red_two_way_signal_as_eol = false;
	TraceRestrictProgramInputFlags tracerestrict_flags = {};
	std::function<bool(TileIndex, Trackdir)> rail_route_filter;
	TileIndex rail_route_target = INVALID_TILE;
	Trackdir rail_route_target_td = INVALID_TRACKDIR;
	TileIndex rail_route_required_point = INVALID_TILE;
	Trackdir rail_route_required_point_td = INVALID_TRACKDIR;

public:
	bool stopped_on_first_two_way_signal = false;

	bool AllowsRailRouteStep(TileIndex tile, Trackdir td) const { return !this->rail_route_filter || this->rail_route_filter(tile, td); }

	/** Directed route constraints are instance-local and never cached globally. */
	void SetRailRouteFilter(const std::function<bool(TileIndex, Trackdir)> &filter)
	{
		this->rail_route_filter = filter;
	}

	/** Close a segment at an explicit query endpoint, including plain signals. */
	void SetRailRouteTarget(TileIndex tile, Trackdir td)
	{
		this->rail_route_target = tile;
		this->rail_route_target_td = td;
	}

	/** Only the isolated required-point node type may carry this constraint. */
	void SetRailRouteRequiredPoint(TileIndex tile, Trackdir td)
	{
		if constexpr (requires(Node &n) { n.key.required_point_seen; }) {
			this->rail_route_required_point = tile;
			this->rail_route_required_point_td = td;
			this->disable_cache = true;
		} else {
			dbg_assert(tile == INVALID_TILE);
		}
	}

	bool RailRouteRequiredPointSatisfied(const Node &n) const
	{
		if constexpr (requires { n.key.required_point_seen; }) {
			return this->rail_route_required_point == INVALID_TILE || n.key.required_point_seen ||
					(n.GetTile() == this->rail_route_required_point && n.GetTrackdir() == this->rail_route_required_point_td);
		}
		return true;
	}

protected:
	static constexpr int MAX_SEGMENT_COST = 10000;

	CYapfCostRailT()
	{
		/* pre-compute look-ahead penalties into array */
		int p0 = Yapf().PfGetSettings().rail_look_ahead_signal_p0;
		int p1 = Yapf().PfGetSettings().rail_look_ahead_signal_p1;
		int p2 = Yapf().PfGetSettings().rail_look_ahead_signal_p2;
		this->sig_look_ahead_costs.clear();
		this->sig_look_ahead_costs.reserve(Yapf().PfGetSettings().rail_look_ahead_max_signals);
		for (uint i = 0; i < Yapf().PfGetSettings().rail_look_ahead_max_signals; i++) {
			this->sig_look_ahead_costs.push_back(std::max<int>(0, p0 + i * (p1 + i * p2)));
		}
	}

	/** @copydoc CYapfBaseT::Yapf */
	Tpf &Yapf()
	{
		return *static_cast<Tpf *>(this);
	}

public:
	/**
	 * Sets whether the first two-way signal should be treated as a dead end.
	 * @param enabled Whether to treat them as dead ends.
	 */
	void SetTreatFirstRedTwoWaySignalAsEOL(bool enabled)
	{
		this->treat_first_red_two_way_signal_as_eol = enabled;
	}

	/**
	 * Returns whether the first two-way signal should be treated as a dead end.
	 * @return \c true iff the `rail_firstred_twoway_eol` setting is enabled, and it is enabled for this instance.
	 */
	inline bool TreatFirstRedTwoWaySignalAsEOL()
	{
		return Yapf().PfGetSettings().rail_firstred_twoway_eol && this->treat_first_red_two_way_signal_as_eol;
	}

	/** Sets base trace restrict input flags */
	void SetTraceRestrictProgramInputFlags(TraceRestrictProgramInputFlags flags)
	{
		this->tracerestrict_flags = flags;
	}

	inline int SlopeCost(TileIndex tile, Trackdir td)
	{
		if (!stSlopeCost(tile, td)) return 0;
		return Yapf().PfGetSettings().rail_slope_penalty;
	}

	inline int CurveCost(Trackdir td1, Trackdir td2)
	{
		dbg_assert(IsValidTrackdir(td1));
		dbg_assert(IsValidTrackdir(td2));
		int cost = 0;
		if (TrackFollower::Allow90degTurns()
				&& HasTrackdir(TrackdirCrossesTrackdirs(td1), td2)) {
			/* 90-deg curve penalty */
			cost += Yapf().PfGetSettings().rail_curve90_penalty;
		} else if (td2 != NextTrackdir(td1)) {
			/* 45-deg curve penalty */
			cost += Yapf().PfGetSettings().rail_curve45_penalty;
		}
		return cost;
	}

	inline int SwitchCost(TileIndex tile1, TileIndex tile2, DiagDirection exitdir)
	{
		if (IsPlainRailTile(tile1) && IsPlainRailTile(tile2)) {
			bool t1 = KillFirstBit(GetTrackBits(tile1) & DiagdirReachesTracks(ReverseDiagDir(exitdir))) != TRACK_BIT_NONE;
			bool t2 = KillFirstBit(GetTrackBits(tile2) & DiagdirReachesTracks(exitdir)) != TRACK_BIT_NONE;
			if (t1 && t2) return Yapf().PfGetSettings().rail_doubleslip_penalty;
		}
		return 0;
	}

	/**
	 * Return one tile cost (base cost + level crossing penalty).
	 * @param tile The tile to consider.
	 * @param trackdir The direction of travel.
	 * @return The cost.
	 */
	inline int OneTileCost(TileIndex tile, Trackdir trackdir)
	{
		int cost = 0;
		/* set base cost */
		if (IsDiagonalTrackdir(trackdir)) {
			cost += YAPF_TILE_LENGTH;
			switch (GetTileType(tile)) {
				case TileType::Road:
					/* Increase the cost for level crossings */
					if (IsLevelCrossing(tile)) {
						cost += Yapf().PfGetSettings().rail_crossing_penalty;
					}
					break;

				default:
					break;
			}
		} else {
			/* non-diagonal trackdir */
			cost = YAPF_TILE_CORNER_LENGTH;
		}
		return cost;
	}

	/**
	 * Check for a reserved station platform.
	 * @param tile The tile to check.
	 * @param trackdir The direction to check in.
	 * @param distance The number of tiles to check.
	 * @return \c true iff there is any reserved tile in the given direction for the given distance.
	 */
	inline bool IsAnyStationTileReserved(TileIndex tile, Trackdir trackdir, int distance)
	{
		RailPlatformPosition p{tile, ReverseTrackdir(trackdir)};
		for (; distance >= 0; --distance, p = p.Next()) {
			if (HasReservedTracks(p.tile, TrackToTrackBits(p.GetTrack()))) return true;
		}
		return false;
	}

	/**
	 * Calculate the cost for reserved tiles, including skipped ones.
	 * @param n The current node.
	 * @param tile The start tile to look at.
	 * @param trackdir The chosen track direction at the tile.
	 * @param skipped The number of tiles the path follower skipped.
	 * @return The total reservation cost.
	 */
	inline int ReservationCost(Node &n, TileIndex tile, Trackdir trackdir, int skipped)
	{
		/* Choosing which end leads out of a station must not turn a temporary
		 * queue ahead into a detour via a depot. PBS still controls departure. */
		if (this->tracerestrict_flags.Test(TraceRestrictProgramInputFlag::StationDepartureDirection)) return 0;
		if (n.num_signals_passed >= this->sig_look_ahead_costs.size() / 2) return 0;
		if (!IsPbsSignal(n.last_signal_type)) return 0;

		if (IsRailStationTile(tile) && RailPlatformPosition{tile, trackdir}.IsPlatform() && IsAnyStationTileReserved(tile, trackdir, skipped)) {
			return Yapf().PfGetSettings().rail_pbs_station_penalty * (skipped + 1);
		} else if (TrackOverlapsTracks(GetReservedTrackbits(tile), TrackdirToTrack(trackdir))) {
			int cost = Yapf().PfGetSettings().rail_pbs_cross_penalty;
			if (!IsDiagonalTrackdir(trackdir)) cost = (cost * YAPF_TILE_CORNER_LENGTH) / YAPF_TILE_LENGTH;
			return cost * (skipped + 1);
		}
		return 0;
	}

private:
	inline bool IsWithinTraceRestrictExecuteDistance(Node& n)
	{
		return n.num_signals_passed < this->sig_look_ahead_costs.size();
	}

	/* Returns true if ExecuteTraceRestrict should be called. */
	inline bool ShouldCheckTraceRestrict(Node& n, TileIndex tile)
	{
		return this->IsWithinTraceRestrictExecuteDistance(n) && IsRestrictedSignal(tile);
	}

	/* Returns true if ExecuteTunnelBridgeTraceRestrict should be called. */
	inline bool ShouldCheckTunnelBridgeTraceRestrict(Node& n, TileIndex tile)
	{
		return this->IsWithinTraceRestrictExecuteDistance(n) && IsTunnelBridgeRestrictedSignal(tile);
	}

	/**
	 * This is called to retrieve the previous signal, as required
	 * This is not run all the time as it is somewhat expensive and most restrictions will not test for the previous signal
	 */
	static TraceRestrictPreviousSignal TraceRestrictPreviousSignalCallback(const Train *v, const void *node_ptr, TraceRestrictPBSEntrySignalAuxField mode)
	{
		if (mode == TRPESAF_RES_END_TILE) return {};

		const Node *node = static_cast<const Node *>(node_ptr);
		for (;;) {
			TileIndex last_signal_tile = node->last_non_reserve_through_signal_tile;
			if (last_signal_tile != INVALID_TILE) {
				Trackdir last_signal_trackdir = node->last_non_reserve_through_signal_td;
				if (node->last_non_reserve_through_signal_level != INT16_MIN) {
					return {last_signal_tile, last_signal_trackdir, node->last_non_reserve_through_signal_level};
				}
				if (HasPbsSignalOnTrackdir(last_signal_tile, last_signal_trackdir) ||
						(IsTileType(last_signal_tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationExit(last_signal_tile) && IsTunnelBridgeEffectivelyPBS(last_signal_tile) && TrackdirExitsTunnelBridge(last_signal_tile, last_signal_trackdir))) {
					return {last_signal_tile, last_signal_trackdir};
				} else {
					return {};
				}
			}

			if (node->parent != nullptr) {
				node = node->parent;
			} else {
				/* Scan forwards from vehicle position, for the case that train is waiting at/approaching PBS signal */

				/*
				 * TODO: can this be made more efficient?
				 * This track scan will have been performed upstack, however extracting the entry signal
				 * during that scan and passing it through to this point would likely require relatively
				 * invasive changes to the pathfinder code, or at least an extra param on a number of wrapper
				 * functions between there and here, which would be best avoided.
				 */

				TileIndex origin_tile = node->GetTile();
				Trackdir origin_trackdir = node->GetTrackdir();

				TraceRestrictPreviousSignal candidate;

				TileIndex tile;
				Trackdir  trackdir;
				if (mode == TRPESAF_RES_END && v->lookahead != nullptr) {
					tile = v->lookahead->reservation_end_tile;
					trackdir = v->lookahead->reservation_end_trackdir;
				} else {
					tile = v->tile;
					trackdir = v->GetVehicleTrackdir();
					if (IsRailDepotTile(v->tile)) {
						candidate = {v->tile};
					} else if (v->track & TRACK_BIT_WORMHOLE && IsTileType(v->tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationExit(v->tile) && IsTunnelBridgeEffectivelyPBS(v->tile)) {
						candidate = {v->tile, GetTunnelBridgeExitTrackdir(v->tile)};
					}
				}

				CFollowTrackRail ft(v);

				for (;;) {
					if (HasSignalOnTrackdir(tile, trackdir)) {
						if (HasPbsSignalOnTrackdir(tile, trackdir)) {
							// found PBS signal
							candidate = {tile, trackdir};
						} else {
							// wrong type of signal
							candidate = {};
						}
					}

					if (IsTileType(tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationExit(tile) && TrackdirExitsTunnelBridge(tile, trackdir)) {
						if (IsTunnelBridgeEffectivelyPBS(tile)) {
							// found PBS signal
							candidate = {tile, trackdir};
						} else {
							// wrong type of signal
							candidate = {};
						}
					}

					if (tile == origin_tile && trackdir == origin_trackdir) {
						// reached pathfinder origin
						return candidate;
					}

					// advance to next tile
					if (!ft.Follow(tile, trackdir)) {
						if (IsTrainOnBuriedRail(v->GetMovingFront()) || GetUndergroundApproach(tile, trackdir) != INVALID_TILE) {
							return VehiclePosTraceRestrictPreviousSignalCallback(v, nullptr, mode);
						}
						return {};
					}

					if (KillFirstBit(ft.new_td_bits) != TRACKDIR_BIT_NONE) {
						// reached a junction tile
						return {};
					}

					tile = ft.new_tile;
					trackdir = FindFirstTrackdir(ft.new_td_bits);
				}
			}
		}
		NOT_REACHED();
	}

private:
	void ExecutePathfindTraceRestrictProgram(const TraceRestrictProgram *prog, Node &n, TileIndex tile, Trackdir trackdir, TraceRestrictProgramResult &out)
	{
		TraceRestrictProgramInput input(tile, trackdir, &TraceRestrictPreviousSignalCallback, &n, this->tracerestrict_flags);
		if (prog->actions_used_flags & TRPAUF_DRIVE_DIR_CONDITIONALS) {
			Node *root = &n;
			while (root->parent != nullptr) {
				if (root->flags_u.flags_s.teleport || root->segment->end_segment_reason.Test(EndSegmentReason::Depot)) {
					/* Reverse in depot or behind signal, flip direction. */
					input.input_flags.Flip(TraceRestrictProgramInputFlag::InvertDrivingDirection);
				}
				root = root->parent;
			}

			/* Check if it was reversed origin. */
			if (root->cost != 0 && Yapf().HasReverseOrigin()) input.input_flags.Flip(TraceRestrictProgramInputFlag::InvertDrivingDirection);
		}
		prog->Execute(Yapf().GetVehicle(), input, out);
		if (input.input_flags.Test(TraceRestrictProgramInputFlag::NativeRouteChoice) && (out.flags & TRPRF_DENY)) {
			AutoYieldNativeRouteDenied(Yapf().GetVehicle(), tile, trackdir);
		}
	}

public:
	/* Returns true if dead end bit has been set. */
	bool ExecuteTraceRestrict(Node& n, TileIndex tile, Trackdir trackdir, int& cost, TraceRestrictProgramResult &out, bool *is_res_through, bool *no_pbs_back_penalty)
	{
		const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(tile, TrackdirToTrack(trackdir));
		TraceRestrictProgramActionsUsedFlags flags_to_check = TRPAUF_PF;
		if (is_res_through != nullptr) {
			*is_res_through = false;
			flags_to_check |= TRPAUF_RESERVE_THROUGH;
		}
		if (no_pbs_back_penalty != nullptr) {
			*no_pbs_back_penalty = false;
			flags_to_check |= TRPAUF_NO_PBS_BACK_PENALTY;
		}
		if (GetSignalType(tile, TrackdirToTrack(trackdir)) == SignalType::Path && !HasSignalOnTrackdir(tile, trackdir)) {
			flags_to_check |= TRPAUF_REVERSE_BEHIND;
		}
		if (prog != nullptr && prog->actions_used_flags & flags_to_check) {
			ExecutePathfindTraceRestrictProgram(prog, n, tile, trackdir, out);
			if (out.flags & TRPRF_RESERVE_THROUGH && is_res_through != nullptr) {
				*is_res_through = true;
			}
			if (out.flags & TRPRF_NO_PBS_BACK_PENALTY && no_pbs_back_penalty != nullptr) {
				*no_pbs_back_penalty = true;
			}
			if (out.flags & TRPRF_DENY) {
				n.segment->end_segment_reason.Set(EndSegmentReason::DeadEnd);
				return true;
			}
			if (out.flags & TRPRF_REVERSE_BEHIND && flags_to_check & TRPAUF_REVERSE_BEHIND && !n.flags_u.flags_s.reverse_pending) {
				n.flags_u.flags_s.reverse_pending = true;
				n.segment->end_segment_reason.Set(EndSegmentReason::Reverse);
			}
			cost += out.penalty;
		}
		return false;
	}

	/* Returns true if dead end bit has been set. */
	bool ExecuteTunnelBridgeTraceRestrict(Node& n, TileIndex tile, Trackdir trackdir, int& cost, TraceRestrictProgramResult &out)
	{
		const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(tile, TrackdirToTrack(trackdir));
		TraceRestrictProgramActionsUsedFlags flags_to_check = TRPAUF_PF;
		if (prog != nullptr && prog->actions_used_flags & flags_to_check) {
			ExecutePathfindTraceRestrictProgram(prog, n, tile, trackdir, out);
			if (out.flags & TRPRF_DENY) {
				n.segment->end_segment_reason.Set(EndSegmentReason::DeadEnd);
				return true;
			}
			cost += out.penalty;
		}
		return false;
	}

public:
	int SignalCost(Node &n, TileIndex tile, Trackdir trackdir)
	{
		int cost = 0;
		/* if there is one-way signal in the opposite direction, then it is not our way */
		if (HasSignals(tile)) {
			bool has_signal_against = HasSignalOnTrackdir(tile, ReverseTrackdir(trackdir));
			bool has_signal_along = HasSignalOnTrackdir(tile, trackdir);
			if (has_signal_against && !has_signal_along && IsOnewaySignal(tile, TrackdirToTrack(trackdir))) {
				/* one-way signal in opposite direction */
				n.segment->end_segment_reason.Set(EndSegmentReason::DeadEnd);
			} else {
				if (has_signal_along) {
					SignalState sig_state = GetSignalStateByTrackdir(tile, trackdir);
					SignalType sig_type = GetSignalType(tile, TrackdirToTrack(trackdir));

					if (IsNoEntrySignal(sig_type)) {
						n.segment->end_segment_reason.Set(EndSegmentReason::DeadEnd);
						return cost;
					}

					n.last_signal_type = sig_type;

					/* cache the look-ahead polynomial constant only if we didn't pass more signals than the look-ahead limit is */
					int look_ahead_cost = (n.num_signals_passed < this->sig_look_ahead_costs.size()) ? this->sig_look_ahead_costs[n.num_signals_passed] : 0;
					if (sig_state != SignalState::Red) {
						/* green signal */
						n.flags_u.flags_s.last_signal_was_red = false;
						/* negative look-ahead red-signal penalties would cause problems later, so use them as positive penalties for green signal */
						if (look_ahead_cost < 0) {
							/* add its negation to the cost */
							cost -= look_ahead_cost;
						}
					} else {
						/* we have a red signal in our direction
						 * was it first signal which is two-way? */
						if (!IsPbsSignal(sig_type) && Yapf().TreatFirstRedTwoWaySignalAsEOL() && n.flags_u.flags_s.choice_seen && has_signal_against && n.num_signals_passed == 0) {
							/* yes, the first signal is two-way red signal => DEAD END. Prune this branch... */
							Yapf().PruneIntermediateNodeBranch(&n);
							n.segment->end_segment_reason.Set(EndSegmentReason::DeadEnd);
							Yapf().stopped_on_first_two_way_signal = true;
							return -1;
						}
						n.last_red_signal_type = sig_type;
						n.flags_u.flags_s.last_signal_was_red = true;

						/* look-ahead signal penalty */
						if (!IsPbsSignal(sig_type) && look_ahead_cost > 0) {
							/* add the look ahead penalty only if it is positive */
							cost += look_ahead_cost;
						}

						/* special signal penalties */
						if (n.num_signals_passed == 0) {
							switch (sig_type) {
								case SignalType::Prog:
								case SignalType::Combo:
								case SignalType::Exit:   cost += Yapf().PfGetSettings().rail_firstred_exit_penalty; break; // first signal is red pre-signal-exit
								case SignalType::Block:
								case SignalType::Entry:  cost += Yapf().PfGetSettings().rail_firstred_penalty; break;
								default: break;
							}
						}
					}

					bool is_reserve_through = false;
					if (IsWithinTraceRestrictExecuteDistance(n)) {
						if (IsRestrictedSignal(tile)) {
							TraceRestrictProgramResult out;
							if (ExecuteTraceRestrict(n, tile, trackdir, cost, out, &is_reserve_through, nullptr)) {
								return -1;
							}
						}
						if (GetSignalAlwaysReserveThrough(tile, TrackdirToTrack(trackdir))) is_reserve_through = true;
					}
					if (!is_reserve_through) {
						n.last_non_reserve_through_signal_tile = tile;
						n.last_non_reserve_through_signal_level = INT16_MIN;
						n.last_non_reserve_through_signal_td = trackdir;
						if (n.flags_u.flags_s.reverse_pending) {
							n.segment->end_segment_reason.Set(EndSegmentReason::SafeTile);
						}
					}

					n.num_signals_passed++;
					n.segment->last_signal_tile = tile;
					n.segment->last_signal_td = trackdir;
				}

				if (has_signal_against) {
					SignalType sig_type = GetSignalType(tile, TrackdirToTrack(trackdir));
					if (IsNoEntrySignal(sig_type)) {
						if (ShouldCheckTraceRestrict(n, tile)) {
							const TraceRestrictProgram *prog = GetExistingTraceRestrictProgram(tile, TrackdirToTrack(trackdir));
							if (prog != nullptr && prog->actions_used_flags & TRPAUF_PF) {
								TraceRestrictProgramResult out;
								ExecutePathfindTraceRestrictProgram(prog, n, tile, trackdir, out);
								if (out.flags & TRPRF_DENY) {
									n.segment->end_segment_reason.Set(EndSegmentReason::DeadEnd);
									return -1;
								}
								cost += out.penalty;
							}
						}
					} else if (IsPbsSignal(sig_type)) {
						bool no_add_cost = false;

						if (ShouldCheckTraceRestrict(n, tile)) {
							TraceRestrictProgramResult out;
							if (ExecuteTraceRestrict(n, tile, trackdir, cost, out, nullptr, &no_add_cost)) {
								return -1;
							}
						}

						if (!no_add_cost) {
							cost += n.num_signals_passed < Yapf().PfGetSettings().rail_look_ahead_max_signals ? Yapf().PfGetSettings().rail_pbs_signal_back_penalty : 0;
						}
					}
				}
			}
		}
		if (IsTunnelBridgeWithSignalSimulation(tile)) {
			const bool entering = TrackdirEntersTunnelBridge(tile, trackdir);
			const bool exiting = TrackdirExitsTunnelBridge(tile, trackdir);
			if (IsTunnelBridgeSignalSimulationExitOnly(tile) && entering) {
				/* Entering a signalled bridge/tunnel from the wrong side, equivalent to encountering a one-way signal from the wrong side */
				n.segment->end_segment_reason.Set(EndSegmentReason::DeadEnd);
			}
			if (IsTunnelBridgeSignalSimulationExit(tile) && IsTunnelBridgeEffectivelyPBS(tile) && exiting) {
				/* Exiting a PBS signalled tunnel/bridge, record the last non-reserve through signal */
				n.last_non_reserve_through_signal_tile = tile;
				n.last_non_reserve_through_signal_level = INT16_MIN;
				n.last_non_reserve_through_signal_td = trackdir;
			}
			if (ShouldCheckTunnelBridgeTraceRestrict(n, tile)) {
				TraceRestrictProgramResult out;
				if (ExecuteTunnelBridgeTraceRestrict(n, tile, trackdir, cost, out)) {
					return -1;
				}
			}
			if ((TrackFollower::DoTrackMasking() || n.flags_u.flags_s.reverse_pending) && entering && IsTunnelBridgeSignalSimulationEntrance(tile)) {
				n.segment->end_segment_reason.Set(EndSegmentReason::SafeTile);
			}

			/* Record the entrance signal as a passed signal */
			if (entering) n.num_signals_passed++;
		}
		return cost;
	}

	inline int PlatformLengthPenalty(int platform_steps)
	{
		int cost = 0;
		const Train *v = Yapf().GetVehicle();
		dbg_assert(v != nullptr);
		dbg_assert(v->type == VehicleType::Train);
		dbg_assert(v->gcache.cached_total_length != 0);
		/* A half-tile platform can fall short even when both lengths round up to the same tile.
		 * Keep the original whole-tile scoring for excess capacity. */
		const int missing_steps = v->gcache.cached_total_length - platform_steps;
		const int missing_platform_length = missing_steps > 0 ? static_cast<int>(CeilDiv(missing_steps, TILE_SIZE)) : missing_steps / static_cast<int>(TILE_SIZE);
		if (missing_platform_length < 0) {
			/* apply penalty for longer platform than needed */
			cost += Yapf().PfGetSettings().rail_longer_platform_penalty + Yapf().PfGetSettings().rail_longer_platform_per_tile_penalty * -missing_platform_length;
		} else if (missing_platform_length > 0) {
			/* apply penalty for shorter platform than needed */
			cost += Yapf().PfGetSettings().rail_shorter_platform_penalty + Yapf().PfGetSettings().rail_shorter_platform_per_tile_penalty * missing_platform_length;
		}
		return cost;
	}

public:
	inline void SetMaxCost(int max_cost)
	{
		this->max_cost = max_cost;
	}

	/** @copydoc CYapfBaseT::PfCalcCostFunc */
	inline bool PfCalcCost(Node &n, const TrackFollower *follower)
	{
		dbg_assert(!n.flags_u.flags_s.target_seen);
		dbg_assert(follower->new_tile == n.key.tile);
		dbg_assert((HasTrackdir(follower->new_td_bits, n.key.td)));

		/* Does the node have some parent node? */
		bool has_parent = (n.parent != nullptr);

		/* Do we already have a cached segment? */
		CachedData &segment = *n.segment;
		bool is_cached_segment = (segment.cost >= 0);

		int parent_cost = has_parent ? n.parent->cost : 0;

		/* Each node cost contains 2 or 3 main components:
		 *  1. Transition cost - cost of the move from previous node (tile):
		 *    - curve cost (or zero for straight move)
		 *  2. Tile cost:
		 *    - base tile cost
		 *      - YAPF_TILE_LENGTH for diagonal tiles
		 *      - YAPF_TILE_CORNER_LENGTH for non-diagonal tiles
		 *    - tile penalties
		 *      - tile slope penalty (upward slopes)
		 *      - red signal penalty
		 *      - level crossing penalty
		 *      - speed-limit penalty (bridges)
		 *      - station platform penalty
		 *      - penalty for reversing in the depot
		 *      - etc.
		 *  3. Extra cost (applies to the last node only)
		 *    - last red signal penalty
		 *    - penalty for too long or too short platform on the destination station
		 */
		int transition_cost = 0;
		int extra_cost = 0;

		/* Segment: one or more tiles connected by contiguous tracks of the same type.
		 * Each segment cost includes 'Tile cost' for all its tiles (including the first
		 * and last), and the 'Transition cost' between its tiles. The first transition
		 * cost of segment entry (move from the 'parent' node) is not included!
		 */
		int64_t segment_entry_cost = 0;
		int segment_cost = 0;

		const Train *v = Yapf().GetVehicle();

		/* start at n.key.tile / n.key.td and walk to the end of segment */
		TILE cur(n.key.tile, n.key.td, n.flags_u.flags_s.on_bridge_junction);

		/* the previous tile will be needed for transition cost calculations */
		TILE prev = !has_parent ? TILE() : TILE(n.parent->GetLastTile(), n.parent->GetLastTrackdir(), n.parent->flags_u.flags_s.on_bridge_junction);

		EndSegmentReasons end_segment_reason{};

		TrackFollower follower_local{v, Yapf().GetCompatibleRailTypes()};

		if (!has_parent) {
			/* We will jump to the middle of the cost calculator assuming that segment cache is not used. */
			dbg_assert(!is_cached_segment);
			/* Skip the first transition cost calculation. */
			goto no_entry_cost;
		} else if (n.underground_entrance != INVALID_TILE) {
			segment_entry_cost = int64_t{n.underground_distance} * YAPF_TILE_LENGTH + static_cast<int64_t>(n.underground_penalty);
			goto no_entry_cost;
		} else if (n.flags_u.flags_s.teleport) {
			goto no_entry_cost;
		}

		for (;;) {
			/* Transition cost (cost of the move from previous tile) */
			transition_cost = Yapf().CurveCost(prev.td, cur.td);
			if (!prev.on_bridge_junction && !cur.on_bridge_junction) {
				transition_cost += Yapf().SwitchCost(prev.tile, cur.tile, TrackdirToExitdir(prev.td));
			}

			/* First transition cost counts against segment entry cost, other transitions
			 * inside segment will come to segment cost (and will be cached) */
			if (segment_cost == 0) {
				/* We just entered the loop. First transition cost goes to segment entry cost)*/
				segment_entry_cost = transition_cost;

				/* It is the right time now to look if we can reuse the cached segment cost. */
				if (is_cached_segment) {
					/* Yes, we already know the segment cost. */
					segment_cost = segment.cost;
					/* We know also the reason why the segment ends. */
					end_segment_reason = segment.end_segment_reason;
					/* We will need also some information about the last signal (if it was red). */
					if (segment.last_signal_tile != INVALID_TILE) {
						dbg_assert_tile(HasSignalOnTrackdir(segment.last_signal_tile, segment.last_signal_td), segment.last_signal_tile);
						SignalState sig_state = GetSignalStateByTrackdir(segment.last_signal_tile, segment.last_signal_td);
						bool is_red = (sig_state == SignalState::Red);
						n.flags_u.flags_s.last_signal_was_red = is_red;
						if (is_red) {
							n.last_red_signal_type = GetSignalType(segment.last_signal_tile, TrackdirToTrack(segment.last_signal_td));
						}
					}
					/* No further calculation needed. */
					cur = TILE(n.GetLastTile(), n.GetLastTrackdir());
					break;
				}
			} else {
				/* Other than first transition cost count as the regular segment cost. */
				segment_cost += transition_cost;
			}

no_entry_cost: // jump here at the beginning if the node has no parent (it is the first node)
			if constexpr (requires { n.key.required_point_seen; }) {
				/* Startup nodes have not passed through the cost calculator yet.
				 * Count an origin on the point, and carry the phase in the node key
				 * before AddNewNode performs its open/closed lookups. */
				if (this->rail_route_required_point != INVALID_TILE) {
					if ((n.parent != nullptr && n.parent->GetTile() == this->rail_route_required_point &&
							n.parent->GetTrackdir() == this->rail_route_required_point_td) ||
							(cur.tile == this->rail_route_required_point && cur.td == this->rail_route_required_point_td)) n.key.required_point_seen = true;
					if (follower->is_station && follower->tiles_skipped > 0) {
						auto p = RailPlatformPosition{cur.tile, cur.td}.Reverse();
						for (int skipped = follower->tiles_skipped; skipped > 0; --skipped) {
							p = p.Next();
							if (p.tile == this->rail_route_required_point && p.Reverse().td == this->rail_route_required_point_td) n.key.required_point_seen = true;
						}
					}
				}
			}
			if (this->rail_route_filter) {
				/* The native follower compresses a platform into its far-end tile.
				 * Reject all actual platform tiles as well, so a rejected target
				 * cannot be traversed as an intermediate stop on another route.
				 * A bridge/tunnel's skipped coordinates are ground, not its deck. */
				if (follower->is_station && follower->tiles_skipped > 0) {
					auto p = RailPlatformPosition{cur.tile, cur.td}.Reverse();
					for (int skipped = follower->tiles_skipped; skipped > 0; --skipped) {
						p = p.Next();
						if (!this->rail_route_filter(p.tile, p.Reverse().td)) return false;
					}
				}
				if (!this->rail_route_filter(cur.tile, cur.td)) return false;
			}

			/* All other tile costs will be calculated here. */
			const bool on_deck_tile = IsBridgeAbove(cur.tile) && !IsBridgeTile(cur.tile);
			if (cur.on_bridge_junction || on_deck_tile) {
				/* Bridge deck middle tiles mirror ground SignalCost/ReservationCost tile-by-tile.
				 * A PBS signal on a straight line does NOT end a segment on the ground: only a
				 * junction choice, a station strip end, or track masking (safe-tile search) does.
				 * Ending segments at every bridge signal made A* pick the signal tile itself as the
				 * path end and book straight through the signal in front of a full station. */
				segment_cost += IsDiagonalTrackdir(cur.td) ? YAPF_TILE_LENGTH : YAPF_TILE_CORNER_LENGTH;

				if (HasBridgeOnewaySignalBlockingTrackdir(cur.tile, cur.td)) {
					end_segment_reason.Set(EndSegmentReason::DeadEnd);
					break;
				}
				if (HasBridgeSignalOnTrackdir(cur.tile, cur.td)) {
					const bool sig_red = GetBridgeSignalStateByTrackdir(cur.tile, cur.td) == SignalState::Red;
					n.last_signal_type = SignalType::Path;
					n.flags_u.flags_s.last_signal_was_red = sig_red;
					if (sig_red) n.last_red_signal_type = SignalType::Path;
					if (n.flags_u.flags_s.reverse_pending) end_segment_reason.Set(EndSegmentReason::SafeTile);
					n.last_non_reserve_through_signal_tile = cur.tile;
					n.last_non_reserve_through_signal_td = cur.td;
					n.last_non_reserve_through_signal_level = INT16_MIN;
					n.num_signals_passed++;
					n.segment->last_signal_tile = cur.tile;
					n.segment->last_signal_td = cur.td;
					if (TrackFollower::DoTrackMasking()) end_segment_reason.Set(EndSegmentReason::SafeTile);
					if (end_segment_reason.Any()) break;
				}

				const Station *bst = GetBridgePlatform(cur.tile);
				if (bst != nullptr) segment_cost += Yapf().PfGetSettings().rail_station_penalty;

				/* Ground-equivalent reservation penalty against the virtual ledger. */
				if (n.num_signals_passed < this->sig_look_ahead_costs.size() / 2 && IsPbsSignal(n.last_signal_type)) {
					bool station_reserved = false;
					if (bst != nullptr) {
						const TileIndexDiff step = TileOffsByDiagDir(TrackdirToExitdir(cur.td));
						for (const TileIndexDiff dir : {step, -step}) {
							for (TileIndex t = cur.tile; IsValidTile(t) && GetBridgePlatform(t) == bst; t += dir) {
								if (GetBridgeDeckReservedTrackBits(t) != TRACK_BIT_NONE &&
										GetBridgeDeckReservationOwner(t) != v->Primary()->index) {
									station_reserved = true;
									break;
								}
							}
							if (station_reserved) break;
						}
					}
					if (station_reserved) {
						segment_cost += Yapf().PfGetSettings().rail_pbs_station_penalty;
					} else if (TrackOverlapsTracks(GetBridgeDeckReservedTrackBits(cur.tile), TrackdirToTrack(cur.td)) &&
							GetBridgeDeckReservationOwner(cur.tile) != v->Primary()->index) {
						int cost = Yapf().PfGetSettings().rail_pbs_cross_penalty;
						if (!IsDiagonalTrackdir(cur.td)) cost = (cost * YAPF_TILE_CORNER_LENGTH) / YAPF_TILE_LENGTH;
						segment_cost += cost;
					}
				}

				/* Close the segment at the far end of a bridge platform/waypoint strip
				 * so destination detection sees the strip as a possible target. */
				if (bst != nullptr && GetBridgePlatform(TileAddByDiagDir(cur.tile, TrackdirToExitdir(cur.td))) != bst) {
					end_segment_reason.Set(EndSegmentReason::Station);
				} else if (GetBridgeWaypoint(cur.tile) != nullptr &&
						GetBridgeWaypoint(TileAddByDiagDir(cur.tile, TrackdirToExitdir(cur.td))) != GetBridgeWaypoint(cur.tile)) {
					end_segment_reason.Set(EndSegmentReason::Waypoint);
				}
			}
			if (!on_deck_tile) {
				segment_cost += Yapf().OneTileCost(cur.tile, cur.td);

				/* If we skipped some tunnel/bridge/station tiles, add their base cost */
				segment_cost += (follower->is_station && !IsDiagonalTrackdir(cur.td) ? YAPF_TILE_CORNER_LENGTH : YAPF_TILE_LENGTH) * follower->tiles_skipped;

				/* Slope cost. */
				segment_cost += Yapf().SlopeCost(cur.tile, cur.td);

				/* Signal cost (routine can modify segment data). */
				segment_cost += Yapf().SignalCost(n, cur.tile, cur.td);

				/* Reserved tiles. */
				segment_cost += Yapf().ReservationCost(n, cur.tile, cur.td, follower->tiles_skipped);

			}
			if (!cur.on_bridge_junction && !on_deck_tile) end_segment_reason = segment.end_segment_reason;
			if (cur.tile_type == TileType::TunnelBridge && (GetBridgePlatformByRamp(cur.tile) != nullptr || GetBridgeWaypointByRamp(cur.tile) != nullptr) &&
					TrackdirToExitdir(cur.td) == GetTunnelBridgeDirection(cur.tile)) end_segment_reason.Set(EndSegmentReason::Waypoint);
			if (cur.tile == this->rail_route_target && (this->rail_route_target_td == INVALID_TRACKDIR || cur.td == this->rail_route_target_td)) {
				/* Reuse a non-station endpoint reason; no additional penalty is
				 * applied, and normal destination station costs remain intact. */
				end_segment_reason.Set(EndSegmentReason::Waypoint);
			}

			/* Tests for 'potential target' reasons to close the segment. */
			if (!on_deck_tile && !cur.on_bridge_junction && cur.tile == prev.tile) {
				/* Penalty for reversing in a depot. */
				dbg_assert_tile(IsRailDepot(cur.tile), cur.tile);
				segment_cost += Yapf().PfGetSettings().rail_depot_reverse_penalty;

			} else if (IsRailDepotTile(cur.tile)) {
				/* We will end in this pass (depot is possible target) */
				end_segment_reason.Set(EndSegmentReason::Depot);

			} else if (cur.tile_type == TileType::Station && IsRailWaypoint(cur.tile)) {
					const Waypoint *dest_wp = v->current_order.IsType(OT_GOTO_WAYPOINT) ? Waypoint::GetIfValid(v->current_order.GetDestination().ToStationID()) : nullptr;
					if (dest_wp != nullptr &&
							GetStationIndex(cur.tile) == v->current_order.GetDestination() &&
							!dest_wp->IsSingleTile()) {
					/* This waypoint is our destination; maybe this isn't an unreserved
					 * one, so check that and if so see that as the last signal being
					 * red. This way waypoints near stations should work better. */
					CFollowTrackRail ft(v);
					TileIndex t = cur.tile;
					Trackdir td = cur.td;
					/* Arbitrary maximum tiles to follow to avoid infinite loops. */
					uint max_tiles = 20;
					while (ft.Follow(t, td)) {
						dbg_assert(t != ft.new_tile);
						t = ft.new_tile;
						if (t == cur.tile || --max_tiles == 0) {
							/* We looped back on ourself or found another loop, bail out. */
							td = INVALID_TRACKDIR;
							break;
						}
						if (KillFirstBit(ft.new_td_bits) != TRACKDIR_BIT_NONE) {
							/* We encountered a junction; it's going to be too complex to
							 * handle this perfectly, so just bail out. There is no simple
							 * free path, so try the other possibilities. */
							td = INVALID_TRACKDIR;
							break;
						}
						td = RemoveFirstTrackdir(&ft.new_td_bits);
						/* If this is a safe waiting position we're done searching for it */
						if (IsSafeWaitingPosition(v, t, td, true, _settings_game.pf.forbid_90_deg)) break;
					}

					/* In the case this platform is (possibly) occupied we add penalty so the
					 * other platforms of this waypoint are evaluated as well, i.e. we assume
					 * that there is a red signal in the waypoint when it's occupied. */
					if (td == INVALID_TRACKDIR ||
							!IsSafeWaitingPosition(v, t, td, true, _settings_game.pf.forbid_90_deg) ||
							!IsWaitingPositionFree(v, t, td, _settings_game.pf.forbid_90_deg)) {
						extra_cost += Yapf().PfGetSettings().rail_lastred_penalty;
					}

					if (v->current_order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse) && HasStationReservation(cur.tile)) {
						extra_cost += Yapf().PfGetSettings().rail_pbs_station_penalty * 4;
					}
				}
				/* Waypoint is also a good reason to finish. */
				end_segment_reason.Set(EndSegmentReason::Waypoint);

			} else if (follower->is_station) {
				/* Station penalties. */
				segment.station_tiles = follower->tiles_skipped + 1;
				/* We don't know yet if the station is our target or not. Act like
				 * if it is pass-through station (not our destination). */
				segment_cost += Yapf().PfGetSettings().rail_station_penalty * segment.station_tiles;
				/* We will end in this pass (station is possible target) */
				end_segment_reason.Set(EndSegmentReason::Station);

			} else if (TrackFollower::DoTrackMasking() && cur.tile_type == TileType::Railway) {
				/* Searching for a safe tile? */
				if (HasSignalOnTrackdir(cur.tile, cur.td) && !IsPbsSignal(GetSignalType(cur.tile, TrackdirToTrack(cur.td)))) {
					end_segment_reason.Set(EndSegmentReason::SafeTile);
				}
			}

			/* Apply min/max speed penalties only when inside the look-ahead radius. Otherwise
			 * it would cause desync in MP. */
			if (n.num_signals_passed < this->sig_look_ahead_costs.size())
			{
				if (!on_deck_tile && !cur.on_bridge_junction) {
					int min_speed = 0;
					int max_speed = follower->GetSpeedLimit(&min_speed);
					int max_veh_speed = std::min<int>(v->GetDisplayMaxSpeed(), v->current_order.GetMaxSpeed());
					if (max_speed < max_veh_speed) {
						extra_cost += YAPF_TILE_LENGTH * (max_veh_speed - max_speed) * (4 + follower->tiles_skipped) / max_veh_speed;
					}
					if (min_speed > max_veh_speed) {
						extra_cost += YAPF_TILE_LENGTH * (min_speed - max_veh_speed);
					}
				}
			}

			/* Finish if we already exceeded the maximum path cost (i.e. when
			 * searching for the nearest depot). */
			if (this->max_cost > 0 && (parent_cost + segment_entry_cost + segment_cost) > this->max_cost) {
				end_segment_reason.Set(EndSegmentReason::PathTooLong);
			}

			/* Move to the next tile/trackdir. */
			follower = &follower_local;
			follower_local.Init(v, Yapf().GetCompatibleRailTypes());

			if (!follower_local.Follow(cur.tile, cur.td, cur.on_bridge_junction)) {
				dbg_assert(follower_local.err != TrackFollower::ErrorCode::None);
				/* A branching underground passage is expanded into separate surface
				 * successors by the normal station pathfinder. */
				if constexpr (requires { Yapf().CanExpandUnderground(); }) {
					if (Yapf().CanExpandUnderground() && GetUndergroundApproach(cur.tile, cur.td) != INVALID_TILE) {
						end_segment_reason.Set(EndSegmentReason::ChoiceFollows);
						break;
					}
				}
				/* Can't move to the next tile (EOL?). */
				if (!end_segment_reason.Any({EndSegmentReason::RailType, EndSegmentReason::DeadEnd})) end_segment_reason.Set(EndSegmentReason::DeadEndEol);
				if (follower_local.err == TrackFollower::ErrorCode::RailRoadType) {
					end_segment_reason.Set(EndSegmentReason::RailType);
				} else {
					end_segment_reason.Set(EndSegmentReason::DeadEnd);
				}

				if (TrackFollower::DoTrackMasking() && !HasOnewaySignalBlockingTrackdir(cur.tile, cur.td)) {
					end_segment_reason.Set(EndSegmentReason::SafeTile);
				}
				break;
			}

			/* Check if the next tile is not a choice or enters a floating bridge junction. */
			if (KillFirstBit(follower_local.new_td_bits) != TRACKDIR_BIT_NONE || follower_local.is_bridge_junction) {
				/* More than one segment will follow, or a bridge junction needs its own flagged node. */
				end_segment_reason.Set(EndSegmentReason::ChoiceFollows);
				break;
			}

			/* Gather the next tile/trackdir/tile_type/rail_type. */
			TILE next(follower_local.new_tile, (Trackdir)FindFirstBit(follower_local.new_td_bits));

			if (TrackFollower::DoTrackMasking() && IsTileType(next.tile, TileType::Railway)) {
				if (HasSignalOnTrackdir(next.tile, next.td) && IsPbsSignal(GetSignalType(next.tile, TrackdirToTrack(next.td)))) {
					/* Possible safe tile. */
					if (IsNoEntrySignal(next.tile, TrackdirToTrack(next.td))) {
						if (likely(_settings_game.pf.back_of_one_way_pbs_waiting_point)) {
							/* Possible safe tile, but not so good as it's the back of a signal... */
							end_segment_reason.Set(EndSegmentReason::SafeTile);
							end_segment_reason.Set(EndSegmentReason::DeadEnd);
							extra_cost += Yapf().PfGetSettings().rail_lastred_exit_penalty;
						}
					} else {
						end_segment_reason.Set(EndSegmentReason::SafeTile);
					}
				} else if (likely(_settings_game.pf.back_of_one_way_pbs_waiting_point) && HasSignalOnTrackdir(next.tile, ReverseTrackdir(next.td)) &&
						GetSignalType(next.tile, TrackdirToTrack(next.td)) == SignalType::PathOneWay) {
					/* Possible safe tile, but not so good as it's the back of a signal... */
					end_segment_reason.Set({EndSegmentReason::SafeTile, EndSegmentReason::DeadEnd});
					extra_cost += Yapf().PfGetSettings().rail_lastred_exit_penalty;
				}
			} else if (TrackFollower::DoTrackMasking() && IsBridgeAbove(next.tile) && !IsBridgeTile(next.tile) &&
					HasBridgeSignalOnTrackdir(next.tile, next.td)) {
				end_segment_reason.Set(EndSegmentReason::SafeTile);
			} else if (TrackFollower::DoTrackMasking() &&
					_settings_game.pf.back_of_one_way_pbs_waiting_point &&
					IsTunnelBridgeWithSignalSimulation(next.tile) &&
					IsTunnelBridgeSignalSimulationExitOnly(next.tile) &&
					IsTunnelBridgePBS(next.tile) &&
					TrackdirEntersTunnelBridge(next.tile, next.td)) {
				/* Possible safe tile, but not so good as it's the back of a signal... */
				end_segment_reason.Set(EndSegmentReason::SafeTile);
				end_segment_reason.Set(EndSegmentReason::DeadEnd);
				extra_cost += Yapf().PfGetSettings().rail_lastred_exit_penalty;
			}

			/* Check the next tile for the rail type. */
			if (next.rail_type != cur.rail_type) {
				/* Segment must consist from the same rail_type tiles. */
				end_segment_reason.Set(EndSegmentReason::RailType);
				break;
			}

			/* Avoid infinite looping. */
			if (next.tile == n.key.tile && next.td == n.key.td) {
				end_segment_reason.Set(EndSegmentReason::InfiniteLoop);
				break;
			}

			if (segment_cost > MAX_SEGMENT_COST) {
				/* Potentially in the infinite loop (or only very long segment?). We should
				 * not force it to finish prematurely unless we are on a regular tile. */
				if (IsTileType(follower->new_tile, TileType::Railway)) {
					end_segment_reason.Set(EndSegmentReason::SegmentTooLong);
					break;
				}
			}

			/* Any other reason bit set? */
			if (end_segment_reason.Any()) {
				break;
			}

			/* For the next loop set new prev and cur tile info. */
			prev = cur;
			cur = next;

		} // for (;;)

		/* Don't consider path any further it if exceeded max_cost. */
		if (end_segment_reason.Test(EndSegmentReason::PathTooLong)) return false;

		bool target_seen = false;
		if constexpr (requires { Yapf().ReachedBuriedFacility(n); }) target_seen = Yapf().ReachedBuriedFacility(n);
		if (end_segment_reason.Any(ESRF_POSSIBLE_TARGET)) {
			/* Depot, station or waypoint. */
			if (Yapf().PfDetectDestination(cur.tile, cur.td)) {
				/* Destination found. */
				target_seen = true;
			}
		}

		/* Update the segment if needed. */
		if (!is_cached_segment) {
			/* Write back the segment information so it can be reused the next time. */
			segment.cost = segment_cost;
			segment.end_segment_reason = end_segment_reason & ESRF_CACHED_MASK;
			/* Save end of segment back to the node. */
			n.SetLastTileTrackdir(cur.tile, cur.td);
		}

			/* Do we have an excuse why not to continue pathfinding in this direction? */
			if (!target_seen && end_segment_reason.Any(ESRF_ABORT_PF_MASK)) {
				/* A bridge platform/waypoint can lie between the parent deck
				 * node and this node's start, before the segment runs to a dead
				 * end. Do not reject the node before destination detection gets
				 * to see that transition. */
				bool crosses_bridge_destination = false;
				if constexpr (requires { Yapf().TransitionCrossesBridgeDestination(n); }) {
					crosses_bridge_destination = Yapf().TransitionCrossesBridgeDestination(n);
				}
				if (crosses_bridge_destination) {
					target_seen = true;
				} else if (likely(!n.flags_u.flags_s.reverse_pending || end_segment_reason.Any(ESRF_ABORT_PF_MASK_PENDING_REVERSE))) {
					/* Reason to not continue. Stop this PF branch. */
					return false;
				}
			}
			/* When trains are not allowed to temporarily stop in depots, prune any
			 * non-target depot branch here after updating the segment cache so the
			 * shared global cache still records static track topology. */
			if (!target_seen && _settings_game.vehicle.train_no_depot_temporary_stop && end_segment_reason.Test(EndSegmentReason::Depot)) {
				return false;
			}

		/* Special costs for the case we have reached our target. */
		if (target_seen) {
			/* This is the first active target reached on the candidate. Reject
			 * the branch here, rather than expanding past a real stop/waypoint
			 * and accepting a loop which visits the required point afterwards. */
			if (!this->RailRouteRequiredPointSatisfied(n)) return false;
			n.flags_u.flags_s.target_seen = true;
			/* Last-red and last-red-exit penalties. */
			if (n.flags_u.flags_s.last_signal_was_red) {
				if (n.last_red_signal_type == SignalType::Exit) {
					/* last signal was red pre-signal-exit */
					extra_cost += Yapf().PfGetSettings().rail_lastred_exit_penalty;
				} else if (!IsPbsSignal(n.last_red_signal_type)) {
					/* Last signal was red, but not exit or path signal. */
					extra_cost += Yapf().PfGetSettings().rail_lastred_penalty;
				}
			}

			/* Station platform-length penalty. */
			if (end_segment_reason.Test(EndSegmentReason::Station)) {
				const RailPlatformPosition end{n.GetLastTile(), ReverseTrackdir(n.GetLastTrackdir())};
				/* Refund just the pass-through cost charged to this (possibly cached) segment. */
				extra_cost -= Yapf().PfGetSettings().rail_station_penalty * segment.station_tiles;
				const int capacity = GetRailPlatformLengthAhead(end) + GetRailPlatformLengthAhead(end.Reverse()) - end.PieceLength();
				extra_cost += PlatformLengthPenalty(capacity);
			}
		}

		if (has_parent && n.flags_u.flags_s.teleport) {
			extra_cost += Yapf().TeleportCost(n.GetLastTile(), n.parent->GetLastTile());
		}

		/* total node cost */
		const int64_t cost = parent_cost + segment_entry_cost + segment_cost + extra_cost;
		if (!std::in_range<int>(cost)) return false;
		n.cost = static_cast<int>(cost);

		return true;
	}

	inline bool CanUseGlobalCache(Node &n)
	{
		/* A segment may start on plain rail and finish at a buried mouth.
		 * Orders that cannot expand it see a dead end there. Never share that
		 * local answer with station, waypoint or depot searches. */
		if constexpr (requires { Yapf().CanExpandUnderground(); }) {
			if (!_unfinished_portals.empty() && !Yapf().CanExpandUnderground()) return false;
		}
		return !this->disable_cache && !this->rail_route_filter && this->rail_route_target == INVALID_TILE && this->rail_route_required_point == INVALID_TILE
			&& (n.parent != nullptr)
			&& (n.parent->num_signals_passed >= this->sig_look_ahead_costs.size())
			&& !n.flags_u.flags_s.reverse_pending && n.underground_entrance == INVALID_TILE
			&& !n.flags_u.flags_s.on_bridge_junction && !n.parent->flags_u.flags_s.on_bridge_junction
			&& !HasBridgeJunction(n.GetTile()) && !HasBridgeSignal(n.GetTile())
			&& (_unfinished_portals.empty() || GetUndergroundApproach(n.GetTile(), n.GetTrackdir()) == INVALID_TILE);
	}

	inline void ConnectNodeToCachedData(Node &n, CachedData &ci)
	{
		n.segment = &ci;
		if (n.segment->cost < 0) {
			n.segment->last_tile = n.key.tile;
			n.segment->last_td = n.key.td;
		}
	}

	void DisableCache(bool disable)
	{
		this->disable_cache = disable;
	}
};

#endif /* YAPF_COSTRAIL_HPP */
