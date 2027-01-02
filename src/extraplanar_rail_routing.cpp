/* SPDX-License-Identifier: GPL-2.0-or-later */
/** @file extraplanar_rail_routing.cpp Shared routing, path planning, and portal/facility traversal for extraplanar rail networks. */

#include "stdafx.h"
#include "extraplanar_rail.h"
#include "extraplanar_reservation.h"

#include <algorithm>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <tuple>
#include <vector>

#include "buried_rail_depot.h"
#include "company_base.h"
#include "debug.h"
#include "depot_base.h"
#include "direction_func.h"
#include "infrastructure_func.h"
#include "newgrf_railtype.h"
#include "order_func.h"
#include "pathfinder/pathfinder_type.h"
#include "pathfinder/yapf/yapf.h"
#include "pbs.h"
#include "rail.h"
#include "rail_map.h"
#include "rail_platform_geometry.h"
#include "settings_type.h"
#include "station_base.h"
#include "tile_map.h"
#include "tracerestrict.h"
#include "track_func.h"
#include "train.h"
#include "tunnelbridge_map.h"
#include "underground_rail.h"
#include "waypoint_base.h"

#include "safeguards.h"

static bool IsWrongWayForBuriedRail(const BuriedTrack &rail, Trackdir td)
{
	return HasBit(rail.one_way, TrackdirToTrack(td)) && !HasBit(rail.signals, td);
}

bool IsWrongWayBuriedSignal(const ExtraplanarRouteStep &step)
{
	const auto *rail = FindExtraplanarRailPiece(step);
	return rail != nullptr && IsWrongWayForBuriedRail(*rail, step.direction);
}

/** Query the directed signal program without applying reservation actions. */
static std::optional<uint32_t> EvaluateUndergroundPathSignal(const BuriedTrack &rail, Trackdir td, const Train *train,
		const TraceRestrictPreviousSignal &previous)
{
	if (IsWrongWayForBuriedRail(rail, td)) return std::nullopt;
	const auto track = TrackdirToTrack(td);
	const bool facing = HasBit(rail.signals, td);
	if (train == nullptr) return 0;
	const auto *program = GetBuriedSignalProgram(rail, track);
	if (program == nullptr || !(program->actions_used_flags & TRPAUF_PF)) return 0;
	TraceRestrictProgramInput input(rail.tile, td, [](const Train *v, const void *context, TraceRestrictPBSEntrySignalAuxField mode) -> TraceRestrictPreviousSignal {
		if (mode == TRPESAF_RES_END_TILE) return {};
		const auto &signal = *static_cast<const TraceRestrictPreviousSignal *>(context);
		if (signal.tile != INVALID_TILE) {
			/* Native YAPF also records block signal heads in the route context.
			 * An observed non-PBS head is a known missing predecessor, so do
			 * not fall back to a different signal near the physical vehicle. */
			if (signal.level == INT16_MIN) {
				const bool native_pbs = IsValidTrackdir(signal.direction) &&
						(HasPbsSignalOnTrackdir(signal.tile, signal.direction) ||
								(IsTileType(signal.tile, TileType::TunnelBridge) && IsTunnelBridgeSignalSimulationExit(signal.tile) &&
										IsTunnelBridgeEffectivelyPBS(signal.tile) && TrackdirExitsTunnelBridge(signal.tile, signal.direction)));
				if (!native_pbs) return {};
			}
			return signal;
		}
		return VehiclePosTraceRestrictPreviousSignalCallback(v, nullptr, mode);
	}, &previous);
	input.buried_signal_owner = static_cast<Owner>(rail.owner);
	input.buried_signal_facing = facing;
	input.buried_signal_level = rail.level;
	TraceRestrictProgramResult result;
	program->Execute(train, input, result);
	if (result.flags & TRPRF_DENY) return std::nullopt;
	return result.penalty;
}

bool CanPassBuriedLegacyOutlet(const Train *train, const ExtraplanarRouteStep &step)
{
	assert(GetBuriedLegacySignal(step) == ExtraplanarLegacySignal::PbsOutlet);
	const auto *rail = GetExtraplanarRailPieceExact(step.entry_level, step.tile);
	assert(rail != nullptr);
	return EvaluateUndergroundPathSignal(*rail, step.direction, train, {step.tile, step.direction, rail->level}).has_value();
}

/** Reservation-only occupancy cost for station/waypoint platform planning.
 * Buried signals have no stored block state, so an occupied platform is priced
 * like a reserved station tile and other occupied track like a reserved
 * crossing, mirroring native YAPF. This is deliberately not a red-signal
 * penalty: see the GetSignalAspect @todo in underground_reservation.h for the
 * deferred block-signal alignment. */
static uint32_t EvaluateBuriedOccupancyPenalty(const Train *train, const BuriedTrack &rail, const UndergroundRouteStep &step)
{
	if (train == nullptr || GetExtraplanarReservations().IsFreeFor(train->index, step)) return 0;
	const auto &settings = _settings_game.pf.yapf;
	if (rail.facility != UINT16_MAX && !rail.IsDepot() && GetBuriedPlatformPosition(step, rail.facility).has_value()) {
		return settings.rail_pbs_station_penalty;
	}
	int cost = settings.rail_pbs_cross_penalty;
	if (!IsDiagonalTrackdir(step.direction)) cost = (cost * YAPF_TILE_CORNER_LENGTH) / YAPF_TILE_LENGTH;
	return cost;
}

/* A topology-only search has no vehicle to constrain, but still needs a valid rail type. */
static bool CanSearchUndergroundRailLabel(uint32_t label, const RailTypes *compatible)
{
	const RailType type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(label));
	return type != INVALID_RAILTYPE && (compatible == nullptr || compatible->Test(type));
}

bool BuriedRail90DegTurnDisallowed(Trackdir previous_direction, RailType previous_type, const BuriedTrack &next, bool forbid_90_deg)
{
	dbg_assert(IsValidTrackdir(previous_direction));
	const RailType next_type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(next.label));
	return Rail90DegTurnDisallowed(previous_type, next_type, forbid_90_deg);
}

static bool IsSearchPortalExit(TileIndex tile, int level, DiagDirection travel, Owner owner, const Train *train, const RailTypes *compatible)
{
	return IsExtraplanarPortalExitMatch(tile, level, travel, owner, train, compatible);
}

/* A stopped train may be able to reach a free passing track even if all
 * branches share an occupied block beyond their exit signals. Restrict only
 * the block being retried, including the facing signal at its far end. */
struct BuriedStepFilter {
	const std::function<bool(const UndergroundRouteStep &)> *allow_step;
	TraceRestrictPreviousSignal retry_signal;

	BuriedStepFilter(const std::function<bool(const UndergroundRouteStep &)> *allow_step = nullptr, TraceRestrictPreviousSignal retry_signal = {}) :
			allow_step(allow_step), retry_signal(retry_signal) {}

	bool Allows(const UndergroundRouteStep &step, const TraceRestrictPreviousSignal &previous, const Train *train) const
	{
		if (this->allow_step != nullptr && !(*this->allow_step)(step)) return false;
		if (this->retry_signal.tile == INVALID_TILE || previous != this->retry_signal) return true;
		const auto &reservations = GetExtraplanarReservations();
		return reservations.IsFreeFor(train->index, step) || reservations.IsCoupleContactGoal(train->index, step);
	}
};

/** Explore physical rail from a mouth, keeping direction and height distinct at crossings. */
static UndergroundConnections SearchUnderground(TileIndex entrance, TileIndex destination, std::vector<UndergroundRouteStep> *route, const Train *train, StationID station, const UndergroundRouteStep *from = nullptr, bool stop_before_signal = false, uint clearance = 0, bool follow_incoming = false,
		const std::function<bool(const UndergroundRouteStep &)> *visit = nullptr, const UndergroundRouteStep *goal = nullptr,
		TraceRestrictPreviousSignal first_signal = {}, std::map<TileIndex, UndergroundPathSignal> *exit_signals = nullptr,
		BuriedStepFilter filter = {}, uint64_t *goal_cost = nullptr, FindDepotData *workshop = nullptr,
		bool seek_workshop = false, DepotID depot_target = DepotID::Invalid(), bool surface_exits_only = false)
{
	ExtraplanarConnections result;
	if (route != nullptr) route->clear();
	const auto portal = from == nullptr ? GetExtraplanarPortalInfo(entrance) :
			IsExtraplanarPortal(*from) ? GetExtraplanarPortalInfo(from->tile) : std::nullopt;
	const auto *origin_rail = from == nullptr ? nullptr : FindExtraplanarRailPiece(*from);
	if (!portal.has_value() && origin_rail == nullptr) return result;
	const DiagDirection dir = from == nullptr ? portal->inward_dir : TrackdirToExitdir(from->direction);
	if (dir == DiagDirection::Invalid) return result;
	if (origin_rail != nullptr && origin_rail->IsDepot() &&
			origin_rail->depot_facing != dir) return result;
	const Owner owner = portal.has_value() ? portal->owner : Owner{origin_rail->owner};
	if (train != nullptr && !IsInfraUsageAllowed(VehicleType::Train, train->owner, owner)) return result;
	const uint32_t label = portal.has_value() ? portal->rail_label : origin_rail->label;
	RailTypes compatible;
	if (train != nullptr) {
		if (train->railtypes.Any()) {
			compatible = train->GetIndirectCompatibleRailTypes();
		} else {
			/* A consist without a populated cache may continue on its current
			 * type, but do not let it choose a differently typed exit. */
			const RailType current = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(label));
			if (current == INVALID_RAILTYPE) return result;
			compatible.Set(current);
		}
	}
	const RailTypes *required_types = train == nullptr ? nullptr : &compatible;
	/* An already occupied piece is the origin of a continuation, not a
	 * new entry that has to be booked from the surface. */
	if (from == nullptr && !CanSearchUndergroundRailLabel(label, required_types)) return result;
	const auto can_use_rail = [&](const BuriedTrack &rail) {
		const bool allowed = train != nullptr ? IsInfraUsageAllowed(VehicleType::Train, train->owner, Owner{rail.owner}) : rail.owner == owner.base();
		return allowed && (rail.label == label || CanSearchUndergroundRailLabel(rail.label, required_types));
	};
	const bool forbid_90_deg = _settings_game.pf.forbid_90_deg;
	using Position = std::tuple<TileIndex, int, DiagDirection, TraceRestrictPreviousSignal, Trackdir, RailType>;
	const auto portal_signal = [&](TileIndex tile, int level, DiagDirection travel, TraceRestrictPreviousSignal &last) -> std::optional<uint32_t> {
		const auto *rail = GetExtraplanarRailPieceExact(level, tile);
		if (rail == nullptr || rail->signals == 0) return 0;
		const auto td = DiagDirToDiagTrackdir(follow_incoming ? ReverseDiagDir(travel) : travel);
		const ExtraplanarRouteStep step{tile, td, rail->level, rail->level};
		const auto previous = GetBuriedLegacySignal(step) == ExtraplanarLegacySignal::PbsOutlet ?
				TraceRestrictPreviousSignal{tile, td, rail->level} : last;
		const auto penalty = EvaluateUndergroundPathSignal(*rail, td, train, previous);
		if (!penalty) return std::nullopt;
		result.has_junction = true;
		if (HasBit(rail->signals, td)) last = {tile, td, rail->level};
		return penalty;
	};
	uint32_t entry_penalty = 0;
	if (from == nullptr) {
		const auto *rail = GetExtraplanarRailPieceExact(portal->level, entrance);
		if (rail != nullptr && rail->signals != 0) {
			const auto td = DiagDirToDiagTrackdir(follow_incoming ? ReverseDiagDir(dir) : dir);
			const ExtraplanarRouteStep step{entrance, td, rail->level, rail->level};
			const auto previous = GetBuriedLegacySignal(step) == ExtraplanarLegacySignal::PbsOutlet ?
					TraceRestrictPreviousSignal{entrance, td, rail->level} : first_signal;
			const auto penalty = EvaluateUndergroundPathSignal(*rail, td, train, previous);
			if (!penalty) return result;
			entry_penalty = *penalty;
			result.has_junction = true;
			if (train != nullptr && !follow_incoming && HasBit(rail->signals, td)) first_signal = {entrance, td, rail->level};
		}
	} else if (train != nullptr && !follow_incoming && origin_rail != nullptr && HasBit(origin_rail->signals, from->direction)) {
		first_signal = {from->tile, from->direction, origin_rail->level};
	}
	const Trackdir entry_direction = forbid_90_deg ? (from == nullptr ? DiagDirToDiagTrackdir(dir) : from->direction) : INVALID_TRACKDIR;
	const RailType entry_type = forbid_90_deg ? GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(label)) : INVALID_RAILTYPE;
	const Position first{AddTileIndexDiffCWrap(from == nullptr ? entrance : from->tile, TileIndexDiffCByDiagDir(dir)), from == nullptr ? int(portal->level) : int(from->exit_level), dir, first_signal, entry_direction, entry_type};
	/* A stable tie-break preserves track order on equal-cost routes. Keep physical
	 * depth separate: a programmed penalty is not extra track or braking distance. */
	struct Node {
		uint64_t cost;
		size_t sequence;
		Position position;
		uint depth;
		uint clearance_distance;
		bool operator<(const Node &other) const { return std::tie(cost, sequence) > std::tie(other.cost, other.sequence); }
	};
	std::priority_queue<Node> frontier;
	size_t sequence = 0;
	frontier.push({entry_penalty, sequence++, first, 0, 0});
	uint64_t best_facility_cost = UINT64_MAX;
	/* Occupancy pricing is a platform concern (stations and rail waypoints).
	 * Depot and exit searches compare raw distances, so leave their costs
	 * untouched; they always pass an invalid station here. */
	const bool priced_facility = train != nullptr && BaseStation::GetIfValid(station) != nullptr;
	/* Keep predecessors only when a caller needs the actual route. */
	std::map<Position, std::pair<Position, UndergroundRouteStep>> predecessors;
	std::map<Position, uint64_t> best_cost{{first, entry_penalty}};
	/* This search follows already-built track. The length limit is enforced by
	 * tunnel construction; visited (tile, layer, direction) bounds exploration. */
	while (!frontier.empty()) {
		const auto node = frontier.top();
		frontier.pop();
		if (node.cost >= best_facility_cost) break;
		const auto &[tile, level, travel, previous_signal, incoming_direction, incoming_type] = node.position;
		const uint depth = node.depth;
		if (!IsValidTile(tile) || best_cost.at(node.position) != node.cost) continue;
		if (const auto exit_portal = GetExtraplanarPortalInfo(tile); exit_portal.has_value() && level == exit_portal->level) {
			const bool at_origin_portal = from == nullptr && tile == entrance;
			if (at_origin_portal) continue;
			if (!IsSearchPortalExit(tile, level, travel, owner, train, required_types)) {
				/* A portal facing the other way is an entrance mouth, not an
				 * outlet for this search direction. */
				continue;
			} else {
			const auto portal_level = static_cast<int16_t>(level);
			if (!filter.Allows({tile, DiagDirToDiagTrackdir(travel), portal_level, portal_level}, previous_signal, train)) continue;
			auto last_signal = previous_signal;
			const auto exit_penalty = portal_signal(tile, level, travel, last_signal);
			if (!exit_penalty) continue;
			const auto *rail = GetExtraplanarRailPieceExact(level, tile);
			/* Adjacent mouths link only when both have physical rail at the
			 * portal level. Bare portal objects cannot form a railway. */
			const auto *entry = depth == 0 && from == nullptr ? FindExtraplanarRailPieceConst(level, entrance) : nullptr;
			const auto portal_track = DiagDirToDiagTrack(travel);
			const bool direct = entry != nullptr && rail != nullptr &&
					can_use_rail(*entry) && can_use_rail(*rail) &&
					HasBit(entry->bits, portal_track) && HasBit(rail->bits, portal_track) &&
					entry->uphill == DiagDirection::Invalid && rail->uphill == DiagDirection::Invalid;
			/* An exit immediately backed by an entrance is a portal-to-portal
			 * link, not a surface outlet. Continue on the extraplanar rail beyond
			 * the entrance; otherwise the search would stop at a bare portal. */
			const TileIndex link_tile = AddTileIndexDiffCWrap(tile, TileIndexDiffCByDiagDir(travel));
			const TileIndex prev_tile = AddTileIndexDiffCWrap(tile, TileIndexDiffCByDiagDir(ReverseDiagDir(travel)));
			const TileIndex after_tile = IsValidTile(link_tile) ? AddTileIndexDiffCWrap(link_tile, TileIndexDiffCByDiagDir(travel)) : INVALID_TILE;
			const auto *prev_rail = IsValidTile(prev_tile) ? GetExtraplanarRailPieceExact(level, prev_tile) : nullptr;
			const auto *after_rail = IsValidTile(after_tile) ? GetExtraplanarRailPieceExact(level, after_tile) : nullptr;
			const auto link_portal = GetExtraplanarPortalInfo(link_tile);
			const bool link_ok = route == nullptr || tile != destination;
			if (link_ok && link_portal.has_value() && link_portal->level == level &&
					link_portal->inward_dir == travel &&
					CanSearchUndergroundRailLabel(link_portal->rail_label, required_types) &&
					(train != nullptr ? IsInfraTileUsageAllowed(VehicleType::Train, train->owner, link_tile) : link_portal->owner == owner) &&
					prev_rail != nullptr && after_rail != nullptr &&
					can_use_rail(*prev_rail) && can_use_rail(*after_rail) &&
					prev_rail->uphill == DiagDirection::Invalid && after_rail->uphill == DiagDirection::Invalid &&
					HasBit(prev_rail->bits, DiagDirToDiagTrack(travel)) &&
					HasBit(after_rail->bits, DiagDirToDiagTrack(travel)) &&
					filter.Allows({link_tile, DiagDirToDiagTrackdir(travel), portal_level, portal_level}, last_signal, train)) {
				const auto link_type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(after_rail->label));
				const Trackdir link_td = DiagDirToDiagTrackdir(travel);
				const Position link_position{link_tile, static_cast<int>(level), travel, last_signal, link_td, link_type};
				/* The entrance is a real directed step, including any one-way
				 * prohibition, path penalty and previous-signal reference. */
				auto link_signal = last_signal;
				const auto link_penalty = portal_signal(link_tile, level, travel, link_signal);
				if (!link_penalty) continue;
				const Position successor{after_tile, static_cast<int>(level), travel, link_signal, link_td, link_type};
				if (link_portal->rail_label != label || prev_rail->label != link_portal->rail_label ||
						after_rail->label != link_portal->rail_label ||
						prev_rail->owner != after_rail->owner) result.has_junction = true;
				/* The exit portal's signal program still applies when the rail
				 * continues directly into an adjacent entrance. */
				const uint64_t link_cost = node.cost + *exit_penalty + *link_penalty + 2 * YAPF_TILE_LENGTH;
				const auto [best_link, fresh_link] = best_cost.try_emplace(successor, link_cost);
				const bool better_link = fresh_link || link_cost < best_link->second;
				if (better_link) {
					best_link->second = link_cost;
					if (route != nullptr) {
						predecessors.insert_or_assign(link_position,
								std::make_pair(node.position, ExtraplanarRouteStep{tile, link_td, portal_level, portal_level}));
						predecessors.insert_or_assign(successor,
								std::make_pair(link_position, ExtraplanarRouteStep{link_tile, link_td, portal_level, portal_level}));
					}
					frontier.push({link_cost, sequence++, successor, depth + 2, node.clearance_distance + 2 * TILE_SIZE});
				}
				/* Nearest-safe YAPF can stop at a signal inside this edge.
				 * Advertising an interior mouth as a second, shorter edge
				 * loses the planned continuation on the next PBS request. */
				if (surface_exits_only) continue;
			}
			if ((depth > 0 || from != nullptr || direct) && result.exits.try_emplace(tile, depth + 1).second) {
				/* A mixed route cannot be flattened into one native rail type. */
				if (exit_portal->rail_label != label || (direct && (entry->label != label || rail->label != label))) result.has_junction = true;
				result.exit_penalty.emplace(tile, node.cost + *exit_penalty - uint64_t(depth) * YAPF_TILE_LENGTH);
				if (exit_signals != nullptr && last_signal.tile != INVALID_TILE) {
					exit_signals->emplace(tile, ExtraplanarPathSignal{last_signal.tile, last_signal.direction, last_signal.level});
				}
				if (route != nullptr && tile == destination) {
					Position pos = node.position;
					while (pos != first) {
						const auto &previous = predecessors.at(pos);
						route->push_back(previous.second);
						pos = previous.first;
					}
					std::reverse(route->begin(), route->end());
				}
			}
			continue;
			}
		}
		const auto *piece_ptr = FindExtraplanarRailPieceConst(level, tile);
		if (piece_ptr == nullptr) continue;
		const auto &rail = *piece_ptr;
		/* A mixed-type route needs per-piece reservations even on a straight line. */
		if (rail.owner == owner.base() ? rail.label != label : train != nullptr && IsInfrastructureSharingEnabled(VehicleType::Train)) result.has_junction = true;
		if (!can_use_rail(rail)) continue;
		const RailType rail_type = forbid_90_deg ? GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail.label)) : INVALID_RAILTYPE;
		TrackBits bits = static_cast<TrackBits>(rail.bits & DiagdirReachesTracks(travel));
		if (bits == TRACK_BIT_NONE) continue;
		if (forbid_90_deg && BuriedRail90DegTurnDisallowed(incoming_direction, incoming_type, rail, forbid_90_deg)) {
			/* The same mask as the surface follower applies when entering a tile. */
			bits &= TrackdirBitsToTrackBits(~TrackdirCrossesTrackdirs(incoming_direction));
			if (bits == TRACK_BIT_NONE) continue;
		}
		for (Track piece : SetTrackBitIterator(bits)) {
			const auto directed = TrackEnterdirToTrackdir(piece, travel);
			const auto physical = GetBuriedRailStep(rail, level, directed);
			if (!physical) continue;
			if (depth >= _settings_game.construction.max_tunnel_length || rail.signals != 0 || rail.HasFacility()) result.has_junction = true; // Signalled routes require per-piece reservations.
			const Trackdir signal_direction = follow_incoming ? ReverseTrackdir(directed) : directed;
			const bool prohibited = HasBit(rail.one_way, piece) && !HasBit(rail.signals, signal_direction);
			if (stop_before_signal && depth > 0 && HasExactlyOneBit(bits) && (HasBit(rail.signals, directed) ||
					(prohibited && _settings_game.pf.back_of_one_way_pbs_waiting_point))) {
				/* A truncated prefix has no signal tile for PlanBlock to
				 * validate. Never use it to bypass a slot or reserve-through
				 * rule, or if the protecting rail itself is occupied. */
				if (ExtraplanarProgramFacing(*physical) != nullptr ||
						(train != nullptr && !GetExtraplanarReservations().IsFreeFor(train->index, *physical))) continue;
				/* End on the approach side. Crossing the signal will still
				 * require a new non-conflicting reservation. */
				for (Position pos = node.position; pos != first;) {
					const auto &previous = predecessors.at(pos);
					route->push_back(previous.second);
					pos = previous.first;
				}
				std::reverse(route->begin(), route->end());
				return result;
			}
			const auto penalty = EvaluateUndergroundPathSignal(rail, signal_direction, train, previous_signal);
			if (!penalty) continue;
			const auto exit = TrackdirToExitdir(directed);
			const TileIndex next_tile = AddTileIndexDiffCWrap(tile, TileIndexDiffCByDiagDir(exit));
			const auto &current = *physical;
			const int next_level = current.exit_level;
			/* The back wall is closed even when the next tile carries matching rail.
			 * Check before exposing the step to incoming and outgoing searches. */
			const bool is_depot = rail.IsDepot();
			if (is_depot && (rail.depot_facing != ReverseDiagDir(exit) || level != next_level)) continue;
			if (visit != nullptr && !(*visit)(current)) return result;
			if (!filter.Allows(current, previous_signal, train)) continue;
			const uint32_t occupancy = priced_facility ? EvaluateBuriedOccupancyPenalty(train, rail, current) : 0;
			const auto cost = node.cost + YAPF_TILE_LENGTH + *penalty + occupancy;
			/* Price workshops during the same directed search as outlets. Only
			 * compatible, signal-permitted rail reaches this point. */
			if (workshop != nullptr && train != nullptr && cost < workshop->best_length && is_depot) {
				if (IsInfraUsageAllowed(VehicleType::Train, train->owner, Owner{rail.owner})) {
					if (const auto *d = Depot::GetIfValid(DepotID{rail.depot})) {
						workshop->tile = tile;
						workshop->best_length = static_cast<uint>(cost);
						workshop->buried_depot = d->index;
					}
				}
			}
			const auto save_facility_route = [&]() {
				best_facility_cost = cost;
				route->clear();
				route->push_back(current);
				for (Position pos = node.position; pos != first;) {
					const auto &previous = predecessors.at(pos);
					route->push_back(previous.second);
					pos = previous.first;
				}
				if (from == nullptr) route->push_back({entrance, DiagDirToDiagTrackdir(dir), int16_t(GetTileZ(entrance)), int16_t(GetTileZ(entrance))});
				std::reverse(route->begin(), route->end());
			};
			/* Only a destination may consume this terminal step. Never enqueue
			 * its successor, including for a station or portal beyond the depot. */
			if (is_depot) {
				const bool matches = depot_target != DepotID::Invalid() ? rail.depot == depot_target.base() :
						(seek_workshop && station == StationID::Invalid());
				if (!matches || cost >= best_facility_cost ||
						(seek_workshop && depot_target == DepotID::Invalid() && from != nullptr && tile == from->tile && level == from->entry_level)) continue;
				const auto *d = Depot::GetIfValid(DepotID{rail.depot});
				if (d != nullptr && train != nullptr && IsInfraUsageAllowed(VehicleType::Train, train->owner, Owner{rail.owner})) save_facility_route();
				continue;
			}
			if (goal != nullptr && current.tile == goal->tile && current.direction == goal->direction &&
					current.entry_level == goal->entry_level && current.exit_level == goal->exit_level) {
				if (goal_cost != nullptr) *goal_cost = cost;
				route->push_back(current);
				for (Position pos = node.position; pos != first;) {
					const auto &previous = predecessors.at(pos);
					route->push_back(previous.second);
					pos = previous.first;
				}
				std::reverse(route->begin(), route->end());
				return result;
			}
			/* Detect facing and trailing junctions. A one-exit native tunnel must
			 * never consume a branch merely because it was approached backwards. */
			if (!HasExactlyOneBit(bits) || !HasExactlyOneBit(rail.bits & DiagdirReachesTracks(ReverseDiagDir(exit)))) result.has_junction = true;
			const auto next_signal = train != nullptr && !follow_incoming && HasBit(rail.signals, signal_direction) ?
					TraceRestrictPreviousSignal{tile, signal_direction, rail.level} : previous_signal;
			Position successor{next_tile, next_level, exit, next_signal,
					forbid_90_deg ? directed : INVALID_TRACKDIR,
					forbid_90_deg ? rail_type : INVALID_RAILTYPE};
			const uint distance = node.clearance_distance + (IsDiagonalTrackdir(directed) ? TILE_SIZE : TILE_SIZE / 2);
			const auto [best, fresh] = best_cost.try_emplace(successor, cost);
			const bool better = fresh || cost < best->second;
			if (better) {
				best->second = cost;
				if (route != nullptr) predecessors.insert_or_assign(successor, std::make_pair(node.position,
						UndergroundRouteStep{tile, directed, static_cast<int16_t>(level), static_cast<int16_t>(next_level)}));
			}
			if (clearance != 0) {
				if (distance >= clearance) {
					route->push_back({tile, directed, static_cast<int16_t>(level), static_cast<int16_t>(next_level)});
					for (Position pos = node.position; pos != first;) {
						const auto &previous = predecessors.at(pos);
						route->push_back(previous.second);
						pos = previous.first;
					}
					std::reverse(route->begin(), route->end());
					return result;
				}
			}
			if (station != StationID::Invalid() && rail.facility == station.base() && cost < best_facility_cost) {
				/* A diagonal station can also carry an ordinary track on the same
				 * tile. Stop only on its platform and at the end this train can reach. */
				const auto platform = GetBuriedPlatformPosition(current, rail.facility);
				if (platform.has_value()) {
					const auto following = NextBuriedPlatformPosition(next_level, *platform, rail.facility);
					const auto *next_rail = following.has_value() ? FindExtraplanarRailPieceConst(next_level, following->tile) : nullptr;
					if (next_rail == nullptr || !can_use_rail(*next_rail)) {
						save_facility_route();
						continue;
					}
				}
			}
			if (better) frontier.push({cost, sequence++, successor, depth + 1, distance});
		}
	}
	return result;
}

UndergroundConnections VisitBuriedRailAhead(const UndergroundRouteStep &from, const std::function<bool(const UndergroundRouteStep &)> &visit)
{
	return SearchUnderground(from.tile, INVALID_TILE, nullptr, nullptr, StationID::Invalid(), &from, false, 0, false, &visit);
}

std::vector<UndergroundRouteStep> PlanBuriedRailToStep(const Train *train, const UndergroundRouteStep &from, const UndergroundRouteStep &goal, size_t &budget,
		const std::function<bool(const UndergroundRouteStep &)> &allow_step, uint64_t *cost)
{
	std::vector<UndergroundRouteStep> route;
	const std::function<bool(const UndergroundRouteStep &)> spend = [&budget](const auto &) {
		if (budget == 0) return false;
		--budget;
		return true;
	};
	SearchUnderground(from.tile, INVALID_TILE, &route, train, StationID::Invalid(), &from, false, 0, false,
			&spend, &goal, {}, nullptr, allow_step ? &allow_step : nullptr, cost);
	return route;
}

UndergroundConnections FindUndergroundConnections(TileIndex entrance, TileIndex destination, std::vector<UndergroundRouteStep> *route, const Train *train)
{
	return SearchUnderground(entrance, destination, route, train, StationID::Invalid());
}

UndergroundConnections FindUndergroundConnectionsWithSignals(TileIndex entrance, TileIndex destination,
		std::vector<UndergroundRouteStep> *route, const Train *train, UndergroundPathSignal previous,
		std::map<TileIndex, UndergroundPathSignal> *exit_signals, FindDepotData *workshop)
{
	const auto [tile, direction, level] = previous;
	return SearchUnderground(entrance, destination, route, train, StationID::Invalid(), nullptr, false, 0, false,
			nullptr, nullptr, {tile, direction, level}, exit_signals, nullptr, nullptr, workshop, false, DepotID::Invalid(),
			destination == INVALID_TILE);
}

/** Walk backwards from a mouth to find a structurally connected incoming route. */
bool HasIncomingUndergroundConnection(TileIndex mouth)
{
	return !SearchUnderground(mouth, INVALID_TILE, nullptr, nullptr, StationID::Invalid(), nullptr, false, 0, true).exits.empty();
}

static UndergroundRouteStep ReverseBuriedStep(UndergroundRouteStep step)
{
	step.direction = ReverseTrackdir(step.direction);
	std::swap(step.entry_level, step.exit_level);
	return step;
}

FindDepotData FindClosestDepotFromBuried(const Train *train, int max_distance)
{
	FindDepotData best;
	const int limit = max_distance > 0 ? max_distance : INT_MAX;
	const auto consider = [&](const FindDepotData &surface, uint64_t buried_cost, bool reverse) {
		if (surface.best_length == UINT_MAX) return;
		const uint64_t total = buried_cost + surface.best_length;
		if (total <= static_cast<uint64_t>(limit) && total < best.best_length) {
			best = surface;
			best.best_length = static_cast<uint>(total);
			best.reverse = reverse;
		}
	};

	for (bool reverse : {false, true}) {
		const Train *part = reverse ? train->GetMovingBack() : train->GetMovingFront();
		const auto position = GetTrainBuriedPosition(part);
		if (!position.has_value()) {
			/* A train entering the tunnel can still have its rear on the surface. */
			if (reverse && !IsTrainOnBuriedRail(part) && IsValidTile(part->tile)) {
				const auto td = part->GetVehicleTrackdir();
				if (IsValidTrackdir(td) && HasTrackdir(GetTileTrackdirBits(part->tile, TransportType::Rail, 0), ReverseTrackdir(td))) {
					consider(YapfTrainFindDepotFrom(train, part->tile, ReverseTrackdir(td), max_distance), 0, true);
				}
			}
			continue;
		}

		const auto from = reverse ? ReverseBuriedStep(*position) : *position;
		const auto find_from_exit = [&](TileIndex exit, uint64_t buried_cost, UndergroundPathSignal signal) {
			/* A zero YAPF budget means unlimited, not that no surface step is left. */
			if (buried_cost >= static_cast<uint64_t>(limit) || buried_cost >= best.best_length) return;
			const int remaining = max_distance > 0 ? limit - static_cast<int>(buried_cost) : 0;
			consider(YapfTrainFindDepotFromBuriedExit(train, exit, remaining, signal), buried_cost, reverse);
		};

		if (IsExtraplanarPortalExit(from)) {
			ExtraplanarPathSignal signal{INVALID_TILE, INVALID_TRACKDIR, INT16_MIN};
			if (const auto *rail = GetExtraplanarRailPieceExact(from.entry_level, from.tile); rail != nullptr && HasBit(rail->signals, from.direction)) {
				signal = {from.tile, from.direction, from.entry_level};
			}
			find_from_exit(from.tile, 0, signal);
			continue;
		}

		std::map<TileIndex, UndergroundPathSignal> signals;
		FindDepotData workshop;
		const auto network = SearchUnderground(from.tile, INVALID_TILE, nullptr, train, StationID::Invalid(), &from, false, 0, false,
				nullptr, nullptr, {}, &signals, nullptr, nullptr, &workshop);
		consider(workshop, 0, reverse);
		for (const auto &[exit, distance] : network.exits) {
			const auto previous = signals.find(exit);
			find_from_exit(exit, uint64_t(distance) * YAPF_TILE_LENGTH + network.exit_penalty.at(exit),
					previous != signals.end() ? previous->second : UndergroundPathSignal{INVALID_TILE, INVALID_TRACKDIR, INT16_MIN});
		}
	}
	return best;
}

struct BuriedRouteTarget {
	StationID station = StationID::Invalid();
	DepotID depot = DepotID::Invalid();

	bool Valid() const { return this->station != StationID::Invalid() || this->depot != DepotID::Invalid(); }
};

static BuriedRouteTarget GetBuriedRouteTarget(const Order &order)
{
	if (const auto *d = GetOrderedBuriedRailDepot(order)) return {StationID::Invalid(), d->index};
	return {order.GetDestination().ToStationID(), DepotID::Invalid()};
}

static BuriedRouteTarget GetBuriedRouteTarget(const Train *train)
{
	if (IsCoupleTargetBuried(train)) {
		const Train *target = Train::GetIfValid(train->Primary()->couple_target);
		return {GetTrainCouplingStation(target->Primary()), DepotID::Invalid()};
	}
	return GetBuriedRouteTarget(train->current_order);
}

static TileIndex PlanUndergroundExitFrom(const Train *train, TileIndex entrance, std::vector<UndergroundRouteStep> &route,
		const UndergroundRouteStep *from, int64_t *total_cost = nullptr, BuriedStepFilter filter = {},
		bool force_route = false, bool surface_orders = false, StationID station_override = StationID::Invalid(), bool safe_only = false,
		TraceRestrictPreviousSignal previous = {});

/** Follow the current schedule without changing the active order, slots or counters.
 * Stop at operations whose outcome cannot be predicted from the route. */
const Order *NextBuriedViaOrder(const Train *train, const Order &via, VehicleOrderID &index, uint &remaining)
{
	const auto count = train->GetNumOrders();
	if (remaining <= 1 || index >= count || !via.IsType(OT_GOTO_WAYPOINT) || via.GetWaypointFlags().Test(OrderWaypointFlag::Reverse) ||
			via.ShouldStopAtStation(train, via.GetDestination().ToStationID(), true)) return nullptr;
	const auto *listed = train->GetOrder(index);
	if (listed == nullptr || !listed->IsType(OT_GOTO_WAYPOINT) || listed->GetDestination() != via.GetDestination()) return nullptr;

	while (remaining != 0) {
		--remaining;
		if (++index >= count) index = 0;
		if (index == train->cur_real_order_index) return nullptr;
		const Order *order = train->GetOrder(index);
		if (order == nullptr) return nullptr;
		switch (order->GetType()) {
			case OT_GOTO_COUPLE:
				return ClaimedSurfaceCoupleStation(train, *order) != StationID::Invalid() ? order : nullptr;
			case OT_GOTO_WAYPOINT:
			case OT_GOTO_STATION:
				return order->GetDestination() == via.GetDestination() ? nullptr : order;
			case OT_GOTO_DEPOT:
				if (order->GetDepotOrderType().Test(OrderDepotTypeFlag::Service) && !train->NeedsServicing()) break;
				return GetOrderedBuriedRailDepot(*order) == nullptr ? nullptr : order;
			case OT_CONDITIONAL: {
				const auto jump = ProcessConditionalOrder(order, train, PCO_DRY_RUN);
				if (jump != INVALID_VEH_ORDER_ID) index = jump == 0 ? count - 1 : jump - 1;
				break;
			}
			case OT_IMPLICIT:
			case OT_DUMMY:
			case OT_LABEL:
				break;
			default:
				return nullptr;
		}
	}
	return nullptr;
}

/** A via order is not a block boundary. Plan its onward path, but leave actual
 * ownership, signal checks and braking distance to the normal PBS transaction. */
static void FindBuriedFacilityRoute(const Train *train, TileIndex entrance, const BuriedRouteTarget &target, const UndergroundRouteStep *from,
		std::vector<UndergroundRouteStep> &route, BuriedStepFilter filter = {}, bool look_ahead = true)
{
	SearchUnderground(entrance, INVALID_TILE, &route, train, target.station, from, false, 0, false, nullptr, nullptr, {}, nullptr, filter,
			nullptr, nullptr, false, target.depot);
	if (route.empty() || !train->current_order.IsType(OT_GOTO_WAYPOINT)) return;

	const Order *order = &train->current_order;
	VehicleOrderID index = train->cur_real_order_index;
	uint remaining = train->GetNumOrders();
	TraceRestrictPreviousSignal previous{};
	size_t checked = 0;
	while (order->IsType(OT_GOTO_WAYPOINT)) {
		if (order->GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) {
			/* Reserve room to clear the marker, never the return path. */
			std::vector<UndergroundRouteStep> runout;
			SearchUnderground(entrance, INVALID_TILE, &runout, train, StationID::Invalid(), &route.back(), false, train->gcache.cached_total_length,
					false, nullptr, nullptr, previous, nullptr, filter);
			route.insert(route.end(), runout.begin(), runout.end());
			return;
		}
		if (!look_ahead) return;
		order = NextBuriedViaOrder(train, *order, index, remaining);
		if (order == nullptr) return;

		/* Keep the previous facing signal across the via point, including on
		 * the approach to a surface outlet. Do not execute signal actions here. */
		for (; checked < route.size(); ++checked) {
			const auto &step = route[checked];
			const auto *rail = FindExtraplanarRailPiece(step);
			if (rail != nullptr && HasBit(rail->signals, step.direction)) previous = {step.tile, step.direction, rail->level};
		}
		const auto next = order->IsType(OT_GOTO_COUPLE) ?
				BuriedRouteTarget{ClaimedSurfaceCoupleStation(train, *order), DepotID::Invalid()} : GetBuriedRouteTarget(*order);
		const auto *st = next.station == StationID::Invalid() ? nullptr : BaseStation::GetIfValid(next.station);
		std::vector<UndergroundRouteStep> suffix;
		if (st != nullptr && st->buried_level == INT16_MIN) {
			const auto exit = PlanUndergroundExitFrom(train, entrance, suffix, &route.back(), nullptr, filter, false, true, next.station, false, previous);
			if (exit == INVALID_TILE) return;
			const auto portal = GetExtraplanarPortalInfo(exit);
			if (!portal) return;
			route.insert(route.end(), suffix.begin(), suffix.end());
			route.push_back({exit, DiagDirToDiagTrackdir(portal->outward_dir), portal->level, portal->level});
			return;
		}
		if (st == nullptr && next.depot == DepotID::Invalid()) return;
		SearchUnderground(entrance, INVALID_TILE, &suffix, train, next.station, &route.back(), false, 0, false, nullptr, nullptr,
				previous, nullptr, filter, nullptr, nullptr, false, next.depot);
		if (suffix.empty()) return;
		route.insert(route.end(), suffix.begin(), suffix.end());
	}
}

/** A previously booked through route can lead past the wrong branch after
 * the next order becomes known during a station stop. */
bool WaitForBuriedWaypointRoute(const Train *train)
{
	if (train->cur_speed != 0 || train->reverse_distance != 0 || !train->current_order.IsType(OT_GOTO_WAYPOINT)) return false;
	const auto *front = train->GetMovingFront();
	const TileIndex here = TileVirtXY(front->x_pos, front->y_pos);
	const auto *rail = GetExtraplanarRailPieceExact(front->z_pos / int(TILE_HEIGHT), here);
	if (rail == nullptr || rail->facility == UINT16_MAX || rail->facility != train->last_station_visited.base()) return false;
	const auto target = GetBuriedRouteTarget(train);
	const auto *wp = Waypoint::GetIfValid(target.station);
	if (wp == nullptr || wp->buried_level == INT16_MIN) return false;

	const auto &path = GetExtraplanarReservations().Claims().at(train->index);
	const auto end = path.route.begin() + path.end;
	const auto head = std::find_if(path.route.begin() + path.first, end, [here, front](const auto &pc) { return pc.MatchesPosition(here, front->z_pos); });
	if (head == end || std::any_of(head, path.route.end(), [target](const auto &pc) {
		const auto *tr = FindExtraplanarRailPieceConst(pc.entry_level, pc.tile);
		return tr != nullptr && tr->facility == target.station.base();
	})) return false;
	/* Throttle only trains still waiting. A successful PBS retry clears Stuck
	 * before the movement check in the same tick. Applying the 16-tick gate
	 * again can then hold the train forever when the two periods never align. */
	if (train->flags.Test(VehicleRailFlag::Stuck) && (train->tick_counter & 15) != 0) {
		const auto interval = _settings_game.pf.path_backoff_interval;
		if (interval == 0 || train->wait_counter == 0 || train->wait_counter % interval != 0) return true;
	}
	const auto pivot = std::next(head) == end ? head : std::next(head);
	std::vector<UndergroundRouteStep> route;
	FindBuriedFacilityRoute(train, front->tile, target, &*pivot, route);
	/* If the target waypoint is not reachable from the current buried route
	 * without surfacing, do not hold the train at the waypoint platform: let
	 * it continue to the portal and replan on the surface. */
	if (route.empty()) return false;
	return !GetExtraplanarReservations().RedirectAhead(train->index, pivot - path.route.begin(), route);
}

static bool HasBuriedStationDestination(const Train *train)
{
	const Order &order = train->current_order;
	if (order.IsBaseStationOrder() || GetOrderedBuriedRailDepot(order) != nullptr ||
			(order.IsType(OT_WAIT_COUPLE) && order.HasWaitCoupleStation())) return true;
	return IsCoupleTargetBuried(train);
}

static bool SameBuriedRouteStep(const UndergroundRouteStep &a, const UndergroundRouteStep &b);

static void FindUnassignedWorkshopRoute(const Train *train, TileIndex entrance, const UndergroundRouteStep *from,
		std::vector<UndergroundRouteStep> &route)
{
	SearchUnderground(entrance, INVALID_TILE, &route, train, StationID::Invalid(), from, false, 0, false,
			nullptr, nullptr, {}, nullptr, nullptr, nullptr, nullptr, true);
}

std::vector<UndergroundRouteStep> UndergroundStationApproach(const Train *train, TileIndex from, Trackdir td)
{
	std::vector<UndergroundRouteStep> route;
	const bool unordered = train->current_order.IsType(OT_NOTHING) && train->GetNumOrders() == 0;
	if ((!unordered && !HasBuriedStationDestination(train)) || !HasAnyExtraplanarPortals()) return route;
	const auto entrance = GetUndergroundApproach(from, td);
	if (entrance == INVALID_TILE || !CanUseUndergroundEntrance(train, entrance)) return route;
	if (unordered) {
		FindUnassignedWorkshopRoute(train, entrance, nullptr, route);
		return route;
	}
	if (train->current_order.IsType(OT_GOTO_COUPLE) && IsCoupleTargetBuried(train)) {
		const Train *target = Train::GetIfValid(train->Primary()->couple_target);
		if (target == nullptr) return route;
		const Train *waiting = target->Primary();
		const auto portal = GetBuriedRailPortal(entrance);
		if (!portal.has_value()) return route;

		std::multimap<TileIndex, UndergroundRouteStep> footprint;
		for (const Train *part = waiting->First(); part != nullptr; part = part->Next()) {
			if (const auto step = GetTrainBuriedPosition(part); step.has_value()) footprint.emplace(step->tile, *step);
		}

		std::set<const Train *> visited;
		std::optional<std::vector<UndergroundRouteStep>> best;
		std::tuple<uint64_t, uint32_t, Trackdir, bool> best_key{};
		const Train *const first = waiting->First();
		const Train *const last = waiting->Last();
		for (const Train *end : {first, last}) {
			if (!visited.insert(end).second) continue;
			const auto piece = GetTrainBuriedPosition(end);
			if (!piece.has_value()) continue;
			for (bool reverse : {false, true}) {
				const auto goal = reverse ? ReverseBuriedStep(*piece) : *piece;
				const std::function<bool(const UndergroundRouteStep &)> allow_step = [&](const auto &step) {
					if (SameBuriedRouteStep(step, goal)) return true;
					const auto [begin, overlap_end] = footprint.equal_range(step.tile);
					return std::none_of(begin, overlap_end, [&](const auto &part) { return step.ConflictsWith(part.second); });
				};
				size_t budget = std::max(1u, _settings_game.pf.yapf.max_search_nodes);
				uint64_t cost = 0;
				auto suffix = PlanBuriedRailToStep(train, *portal, goal, budget, allow_step, &cost);
				if (suffix.empty()) continue;
				const auto key = std::make_tuple(cost, end->index.base(), goal.direction, reverse);
				if (!best.has_value() || key < best_key) {
					best_key = key;
					best = std::move(suffix);
				}
			}
		}
		if (!best.has_value()) return route;
		route = {*portal};
		route.insert(route.end(), best->begin(), best->end());
		return route;
	}
	const auto target = GetBuriedRouteTarget(train);
	if (target.depot == DepotID::Invalid()) {
		const auto *station = BaseStation::GetIfValid(target.station);
		if (station == nullptr || station->buried_level == INT16_MIN) return route;
	}
	FindBuriedFacilityRoute(train, entrance, target, nullptr, route);
	return route;
}

/** Compare paths from the two physical ends of a stopped consist. The portal
 * stored in Vehicle::tile is not the location of either driving cab. */
bool ShouldReverseForBuriedStation(const Train *train)
{
	if (!HasBuriedStationDestination(train) || train->cur_speed != 0 || train->flags.Test(VehicleRailFlag::JustDecoupled)) return false;
	const auto owned = GetExtraplanarReservations().Claims().find(train->index);
	if (owned == GetExtraplanarReservations().Claims().end()) return false;
	const auto *front = train->GetMovingFront();
	const auto head = GetTrainBuriedPosition(front);
	const auto tail = GetTrainBuriedPosition(train->GetMovingBack());
	if (!head.has_value() || !tail.has_value()) return false;
	const auto target = GetBuriedRouteTarget(train);
	if (target.station != StationID::Invalid() && target.station == train->last_station_visited) return false;
	const auto *st = target.station != StationID::Invalid() ? BaseStation::GetIfValid(target.station) : nullptr;
	if (target.station != StationID::Invalid() && st == nullptr) return false;
	std::vector<UndergroundRouteStep> forward, reverse;
	auto reversed = *tail;
	reversed.direction = ReverseTrackdir(reversed.direction);
	std::swap(reversed.entry_level, reversed.exit_level);
	if (target.depot != DepotID::Invalid() || (st != nullptr && st->buried_level != INT16_MIN)) {
		FindBuriedFacilityRoute(train, front->tile, target, &*head, forward, nullptr, false);
		FindBuriedFacilityRoute(train, front->tile, target, &reversed, reverse, nullptr, false);
		if (!forward.empty() || !reverse.empty()) return !reverse.empty() && (forward.empty() || reverse.size() < forward.size());
	}
	/* A surface destination may only be reachable through a portal behind
	 * the train. Compare complete routes beyond each portal as well. */
	int64_t forward_cost = INT64_MAX, reverse_cost = INT64_MAX;
	PlanUndergroundExitFrom(train, front->tile, forward, &*head, &forward_cost);
	PlanUndergroundExitFrom(train, front->tile, reverse, &reversed, &reverse_cost);
	if (forward_cost == INT64_MAX && reverse_cost == INT64_MAX && train->current_order.IsBaseStationOrder()) {
		return ShouldReverseAtBuriedDeadEnd(train);
	}
	return reverse_cost < forward_cost;
}

static bool SameBuriedRouteStep(const UndergroundRouteStep &a, const UndergroundRouteStep &b)
{
	return a.tile == b.tile && a.direction == b.direction && a.entry_level == b.entry_level && a.exit_level == b.exit_level;
}

struct BuriedCoupleRoute {
	const Train *contact;
	UndergroundRouteStep goal;
	std::vector<UndergroundRouteStep> suffix;
	uint64_t cost;
	bool reverse;
	bool surface_target = false;
};

/** Compare both physical ends of the approaching train, not a station ID or an exit. */
static std::optional<BuriedCoupleRoute> PlanBuriedCoupleRoute(const Train *train)
{
	const auto *front = train->GetMovingFront();
	const auto *back = train->GetMovingBack();
	const auto head = GetTrainBuriedPosition(front);
	const auto tail = GetTrainBuriedPosition(back);
	if (!head.has_value()) return std::nullopt;

	std::optional<BuriedCoupleRoute> best;
	std::tuple<uint64_t, bool, VehicleID, Trackdir, bool> best_key{};
	for (const Train *contact : GetBuriedCoupleContactEnds(train)) {
		const auto position = GetTrainBuriedPosition(contact);
		StationID surface_station = StationID::Invalid();
		if (!position.has_value()) {
			surface_station = GetTrainCouplingStation(contact->Primary());
			if (surface_station == StationID::Invalid()) continue;
		}
		const uint64_t preference = uint64_t(GetCoupleSpeedPreferencePenalty(train, contact)) * YAPF_TILE_LENGTH;
		if (position.has_value()) {
			const auto *rail = FindExtraplanarRailPieceConst(position->entry_level, position->tile);
			if (rail == nullptr || !GetBuriedPlatformPosition(*position, rail->facility).has_value()) continue;

			const auto *waiting = contact->Primary();
			const bool at_front = contact == waiting->GetMovingFront();
			const bool at_back = contact == waiting->GetMovingBack();
			std::multimap<TileIndex, UndergroundRouteStep> footprint;
			for (const Train *part = waiting->First(); part != nullptr; part = part->Next()) {
				if (const auto step = GetTrainBuriedPosition(part); step.has_value()) footprint.emplace(step->tile, *step);
			}
			for (bool face_waiting : {false, true}) {
				/* A rear contact follows the waiting train's direction; a front
				 * contact faces it. A single vehicle can be approached either way. */
				if (face_waiting ? !at_front : !at_back) continue;
				const auto goal = face_waiting ? ReverseBuriedStep(*position) : *position;
				const std::function<bool(const UndergroundRouteStep &)> allow_step = [&](const auto &step) {
					if (SameBuriedRouteStep(step, goal)) return true;
					const auto [begin, end] = footprint.equal_range(step.tile);
					return std::none_of(begin, end, [&](const auto &part) { return step.ConflictsWith(part.second); });
				};
				for (bool reverse : {false, true}) {
					if (reverse && !tail.has_value()) continue;
					const auto start = reverse ? ReverseBuriedStep(*tail) : *head;
					if (IsBuriedPortalExit(start)) continue;
					uint64_t cost = 0;
					std::vector<UndergroundRouteStep> suffix;
					if (SameBuriedRouteStep(start, goal)) {
						/* Both ends can be on this piece after a split. Check which
						 * side of the other vehicle this end actually occupies. */
						const auto *origin = reverse ? back : front;
						const auto heading = TileIndexDiffCByDiagDir(TrackdirToExitdir(goal.direction));
						if ((contact->x_pos - origin->x_pos) * heading.x + (contact->y_pos - origin->y_pos) * heading.y < 0) continue;
					} else {
						size_t budget = std::max(1u, _settings_game.pf.yapf.max_search_nodes);
						suffix = PlanBuriedRailToStep(train, start, goal, budget, allow_step, &cost);
						if (suffix.empty()) continue;
					}
					const auto key = std::make_tuple(cost + preference, reverse, contact->index, goal.direction, false);
					if (!best.has_value() || key < best_key) {
						best_key = key;
						best = BuriedCoupleRoute{contact, goal, std::move(suffix), cost, reverse};
					}
				}
			}
			continue;
		}

		for (bool reverse : {false, true}) {
			if (reverse && !tail.has_value()) continue;
			const auto start = reverse ? ReverseBuriedStep(*tail) : *head;
			if (IsBuriedPortalExit(start)) continue;
			std::vector<UndergroundRouteStep> suffix;
			int64_t exit_cost = INT64_MAX;
			const TileIndex exit = PlanUndergroundExitFrom(train, start.tile, suffix, &start, &exit_cost, nullptr, true, false, surface_station);
			if (exit == INVALID_TILE || exit_cost == INT64_MAX) continue;
			if (suffix.empty() || suffix.back().tile != exit) {
				const auto exit_info = GetExtraplanarPortalInfo(exit);
				if (!exit_info.has_value()) continue;
				suffix.push_back({exit, DiagDirToDiagTrackdir(exit_info->outward_dir), exit_info->level, exit_info->level});
			}
			if (exit_cost < 0) continue;
			const uint64_t cost = static_cast<uint64_t>(exit_cost) + preference;
			const auto key = std::make_tuple(cost, reverse, contact->index, suffix.back().direction, true);
			if (!best.has_value() || key < best_key) {
				best_key = key;
				best = BuriedCoupleRoute{contact, suffix.back(), std::move(suffix), cost, reverse, true};
			}
		}
	}
	return best;
}

static bool IsBuriedBufferEnd(const ExtraplanarRouteStep &step)
{
	if (IsExtraplanarPortal(step) || step.entry_level != step.exit_level) return false;
	const auto *rail = FindExtraplanarRailPieceConst(step.exit_level, step.tile);
	if (rail == nullptr || rail->HasFacility()) return false;
	const auto offset = TileIndexDiffCByDiagDir(TrackdirToExitdir(step.direction));
	const auto next = AddTileIndexDiffCWrap(step.tile, offset);
	const auto next_portal = GetExtraplanarPortalInfo(next);
	if (!IsValidTile(next) || HasExtraplanarRailPiece(step.exit_level, next) ||
			(next_portal.has_value() && next_portal->level == step.exit_level)) return false;
	/* A single missing rail in an otherwise connected line is a break. */
	const auto beyond = AddTileIndexDiffCWrap(next, offset);
	return !IsValidTile(beyond) || !HasExtraplanarRailPiece(step.exit_level, beyond);
}

/** The last piece before a one-way signal is not a buffer or a crossing.
 * A turnout with a second choice is handled by the normal route search. */
static bool FacesBuriedSignalBack(const UndergroundRouteStep &step)
{
	const auto travel = TrackdirToExitdir(step.direction);
	const auto tile = AddTileIndexDiffCWrap(step.tile, TileIndexDiffCByDiagDir(travel));
	if (!IsValidTile(tile)) return false;
	if (IsBuriedPortalExit(step)) {
		/* The next signal is on the surface. Never read rail under it. */
		const auto tracks = GetTileTrackdirBits(tile, TransportType::Rail, 0) & DiagdirReachesTrackdirs(travel);
		return HasExactlyOneBit(tracks) && HasOnewaySignalBlockingTrackdir(tile, FindFirstTrackdir(static_cast<TrackdirBits>(tracks)));
	}
	const auto *rail = FindExtraplanarRailPieceConst(step.exit_level, tile);
	if (rail == nullptr || rail->one_way == 0) return false;
	const auto tracks = static_cast<TrackBits>(rail->bits & DiagdirReachesTracks(travel));
	if (!HasExactlyOneBit(tracks)) return false;
	const auto td = TrackEnterdirToTrackdir(FindFirstTrack(tracks), travel);
	return IsWrongWayForBuriedRail(*rail, td) && HasBit(rail->signals, ReverseTrackdir(td)) &&
			GetBuriedRailStep(*rail, step.exit_level, td).has_value();
}

static std::vector<UndergroundRouteStep> PlanBuriedBufferRun(const Train &train, const UndergroundRouteStep &start,
		TraceRestrictPreviousSignal previous = {}, uint64_t *penalty = nullptr);

/** Without temporary depot stops the line ends immediately before the
 * workshop, exactly like IsRailDepotImpassableForTrain on native rail. */
static bool FacesClosedBuriedDepot(const UndergroundRouteStep &step)
{
	if (!_settings_game.vehicle.train_no_depot_temporary_stop || IsBuriedPortalExit(step)) return false;
	const auto travel = TrackdirToExitdir(step.direction);
	const auto tile = AddTileIndexDiffCWrap(step.tile, TileIndexDiffCByDiagDir(travel));
	if (!IsValidTile(tile) || FindBuriedRailDepot(tile, step.exit_level) == nullptr) return false;
	const auto *rail = GetExtraplanarRailPieceExact(step.exit_level, tile);
	return rail != nullptr && rail->depot_facing == ReverseDiagDir(travel);
}

/** A real break in the direction of travel. A facing red light, a
 * failed search or a change of layer is not sufficient. */
static bool IsBuriedTurnback(const UndergroundRouteStep &step)
{
	return IsBuriedBufferEnd(step) || FacesBuriedSignalBack(step) || FacesClosedBuriedDepot(step);
}

/** A disconnected station still exists. A lost consist may turn around
 * towards a real outlet or use a workshop as a temporary stop. The
 * scheduled destination, order index and timetable remain untouched. */
static std::vector<UndergroundRouteStep> FindBuriedReturn(const Train *train, const UndergroundRouteStep &from)
{
	std::vector<UndergroundRouteStep> route;
	const auto exit = PlanUndergroundExitFrom(train, from.tile, route, &from, nullptr, nullptr, false, false, StationID::Invalid(), true);
	if (exit != INVALID_TILE) {
		const auto info = GetExtraplanarPortalInfo(exit);
		if (!info) return {};
		route.push_back({exit, DiagDirToDiagTrackdir(info->outward_dir), info->level, info->level});
	} else if (FindBuriedRailDepot(from.tile, from.entry_level) == nullptr) {
		/* Never dispatch from one workshop to an unrelated workshop in
		 * place of the assigned destination. It may be a refuge on return. */
		FindUnassignedWorkshopRoute(train, from.tile, &from, route);
		if (_settings_game.vehicle.train_no_depot_temporary_stop && !route.empty()) route.pop_back();
		if (route.empty() && !IsBuriedPortalExit(from)) route = PlanBuriedBufferRun(*train, from);
	}
	return route;
}

/** A real buffer or the approach to an impassable track may require reversing
 * even when neither cab has a complete path to the current station. */
bool ShouldReverseAtBuriedDeadEnd(const Train *train)
{
	if (train->cur_speed != 0 || train->reverse_distance != 0) return false;
	if (train->current_order.IsType(OT_GOTO_COUPLE)) {
		const auto plan = PlanBuriedCoupleRoute(train);
		return plan.has_value() && plan->reverse;
	}

	const auto head = GetTrainBuriedPosition(train->GetMovingFront());
	const auto tail = GetTrainBuriedPosition(train->GetMovingBack());
	if (!head.has_value() || !tail.has_value()) return false;
	std::vector<UndergroundRouteStep> route;
	if (train->current_order.IsBaseStationOrder() || (train->current_order.IsType(OT_NOTHING) && train->GetNumOrders() == 0)) {
		if (!IsBuriedTurnback(*head)) return false;
		const auto back = ReverseBuriedStep(*tail);
		/* With the signal on the first interior piece the rear cab can
		 * already be on the outward-facing portal after turning around. */
		return IsBuriedPortalExit(back) || !FindBuriedReturn(train, back).empty();
	}
	if (PlanUndergroundExitFrom(train, head->tile, route, &*head) != INVALID_TILE) return false;
	const auto reversed = ReverseBuriedStep(*tail);
	return PlanUndergroundExitFrom(train, reversed.tile, route, &reversed) != INVALID_TILE;
}

static bool ExtendBuriedCoupleJourney(Train *train)
{
	if (train->cur_speed != 0 || train->reverse_distance != 0) return false;
	const auto plan = PlanBuriedCoupleRoute(train);
	if (!plan.has_value()) return false;
	const auto head = GetTrainBuriedPosition(train->GetMovingFront());
	if (!head.has_value()) return false;
	const auto pivot = [&]() -> std::optional<size_t> {
		const auto &claim = GetExtraplanarReservations().Claims().at(train->index);
		for (size_t i = claim.end; i != claim.first;) {
			--i;
			if (SameBuriedRouteStep(claim.route[i], *head)) return i;
		}
		return std::nullopt;
	}();
	if (!pivot.has_value()) return false;
	if (plan->reverse) {
		/* Drop an obsolete forward continuation so the stopped nose becomes
		 * the reversal boundary. Do not release a surface outlet here. */
		if (!IsBuriedPortal(*head)) GetExtraplanarReservations().TrimTo(train->index, *pivot);
		return false;
	}

	const auto cost = static_cast<uint32_t>(std::min<uint64_t>(plan->cost, UINT32_MAX));
	if (!ClaimBuriedCoupleTarget(train, plan->contact, cost)) return false;
	if (plan->surface_target) {
		/* The contact happens on the surface, but the claimed target still has
		 * to be reserved before the underground reservation is redirected. */
		GetExtraplanarReservations().CancelCoupleContact(train->index);
		if (GetExtraplanarReservations().RedirectAhead(train->index, *pivot, plan->suffix)) return true;
		GetExtraplanarReservations().CancelCoupleContact(train->index);
		return false;
	}
	if (plan->suffix.empty()) return GetExtraplanarReservations().TrimTo(train->index, *pivot);
	if (!GetExtraplanarReservations().AuthorizeCoupleContact(train->index, plan->contact->Primary()->index, plan->goal)) return false;
	if (GetExtraplanarReservations().RedirectAhead(train->index, *pivot, plan->suffix)) return true;
	GetExtraplanarReservations().CancelCoupleContact(train->index);
	return false;
}

/** Plan to the ordered facility, or to an outlet with a valid onward route. */
static std::vector<UndergroundRouteStep> FindBuriedContinuation(const Train *train, const UndergroundRouteStep &from,
		BuriedStepFilter filter = {})
{
	std::vector<UndergroundRouteStep> route;
	const auto entrance = train->GetMovingFront()->tile;
	if (HasBuriedStationDestination(train)) {
		const auto target = GetBuriedRouteTarget(train);
		if (target.depot != DepotID::Invalid()) {
			FindBuriedFacilityRoute(train, entrance, target, &from, route, filter);
		} else {
			const auto *st = BaseStation::GetIfValid(target.station);
			if (st != nullptr && st->buried_level != INT16_MIN) FindBuriedFacilityRoute(train, entrance, target, &from, route, filter);
		}
	}
	if (!route.empty()) return route;
	/* Prefer an exit route that does not run through another train's
	 * reservation when the layout offers a free alternative (for example a
	 * passing loop around an occupied platform). Fall back to the ordinary
	 * search when every exit is blocked, so a following train can still
	 * approach its boundary and wait. */
	const std::function<bool(const UndergroundRouteStep &)> free_or_allowed = [train, &filter](const UndergroundRouteStep &step) {
		return GetExtraplanarReservations().IsFreeFor(train->index, step) &&
				(filter.allow_step == nullptr || (*filter.allow_step)(step));
	};
	TileIndex exit = PlanUndergroundExitFrom(train, entrance, route, &from, nullptr, &free_or_allowed);
	if (exit == INVALID_TILE) exit = PlanUndergroundExitFrom(train, entrance, route, &from, nullptr, filter);
	if (exit != INVALID_TILE) {
		if (const auto exit_info = GetExtraplanarPortalInfo(exit); exit_info.has_value()) {
			route.push_back({exit, DiagDirToDiagTrackdir(exit_info->outward_dir), exit_info->level, exit_info->level});
		}
	}
	return route;
}

static bool HasOpposingBuriedReservation(const Train *train, std::span<const UndergroundRouteStep> route)
{
	return std::ranges::any_of(route, [train](const auto &step) {
		return GetExtraplanarReservations().HasOpposingReservation(train->index, step);
	});
}

static std::vector<UndergroundRouteStep> FindBuriedDetour(const Train *train, const UndergroundRouteStep &from, TraceRestrictPreviousSignal retry_signal = {})
{
	const std::function<bool(const UndergroundRouteStep &)> allow_step = [train](const auto &step) {
		return !GetExtraplanarReservations().HasOpposingReservation(train->index, step);
	};
	return FindBuriedContinuation(train, from, {&allow_step, retry_signal});
}

/** Continue from the platform towards the next ordered underground facility. */
bool ExtendUndergroundStationJourney(Train *train)
{
	if (train->reverse_distance > 1) {
		const auto from = GetExtraplanarReservations().Claims().at(train->index).route.back();
		std::vector<UndergroundRouteStep> runout;
		SearchUnderground(from.tile, INVALID_TILE, &runout, train, StationID::Invalid(), &from, false, train->reverse_distance - 1);
		/* A short siding may have a few more usable pieces before its buffer. */
		if (runout.empty()) SearchUnderground(from.tile, INVALID_TILE, &runout, train, StationID::Invalid(), &from, false, 1);
		const bool appended = !runout.empty() && GetExtraplanarReservations().Append(train->index, runout);
		if (appended || train->tick_counter % 128 == 0) {
			const Train *primary = train->Primary();
			Debug(buried, 2, "unit={} company={} veh={} buried-reverse: runout at ({},{}) level={} remaining={} pieces={} appended={}",
					primary->unitnumber, primary->owner, primary->index, TileX(from.tile), TileY(from.tile), from.exit_level,
					train->reverse_distance, runout.size(), appended);
		}
		return appended;
	}
	if (train->current_order.IsType(OT_GOTO_COUPLE)) return ExtendBuriedCoupleJourney(train);
	if (train->current_order.IsType(OT_NOTHING) && train->GetNumOrders() == 0) {
		const auto from = GetExtraplanarReservations().Claims().at(train->index).route.back();
		const auto home = FindBuriedReturn(train, from);
		return !home.empty() && GetExtraplanarReservations().Append(train->index, home);
	}
	const bool depot = train->current_order.IsType(OT_GOTO_DEPOT) && GetOrderedBuriedRailDepot(train->current_order) == nullptr;
	if (!depot && !HasBuriedStationDestination(train)) return false;
	const auto target = depot ? BuriedRouteTarget{} : GetBuriedRouteTarget(train);
	const auto *st = target.station != StationID::Invalid() ? BaseStation::GetIfValid(target.station) : nullptr;
	if (!depot && target.station != StationID::Invalid() && st == nullptr) return false;

	const auto from = GetExtraplanarReservations().Claims().at(train->index).route.back();
	const auto entrance = train->GetMovingFront()->tile;
	auto next = FindBuriedContinuation(train, from);
	bool refuge = false;
	if (next.empty() && train->current_order.IsBaseStationOrder() && !IsBuriedPortalExit(from)) {
		/* A look-ahead search is not allowed to publish a lost warning.
		 * After turning at a real obstruction, judge the route again from
		 * the physical consist instead of waiting for such a warning. */
		const auto tail = GetTrainBuriedPosition(train->GetMovingBack());
		if (IsBuriedPortal(from) || train->vehicle_flags.Test(VehicleFlag::PathfinderLost) ||
				(train->cur_speed == 0 && tail && IsBuriedTurnback(ReverseBuriedStep(*tail)))) {
			next = FindBuriedReturn(train, from);
			refuge = !next.empty();
		}
	}
	if (next.empty()) SearchUnderground(entrance, INVALID_TILE, &next, train, StationID::Invalid(), &from, true);
	if (HasOpposingBuriedReservation(train, next)) {
		auto detour = FindBuriedDetour(train, from);
		if (!detour.empty() && GetExtraplanarReservations().Append(train->index, detour)) {
			const auto *primary = train->Primary();
			Debug(buried, 2, "unit={} company={} veh={} buried-rail: detour planned reason=opposing-reservation from={} level={} pieces={}",
					primary->unitnumber, primary->owner, primary->index, from.tile, from.exit_level, detour.size());
			return true;
		}
	}
	const bool appended = !next.empty() && GetExtraplanarReservations().Append(train->index, next);
	if (appended && refuge && !train->vehicle_flags.Test(VehicleFlag::PathfinderLost)) train->HandlePathfindingResult(false);
	if (train->cur_speed == 0 && (appended || train->tick_counter % 128 == 0)) {
		const Train *primary = train->Primary();
		Debug(buried, 2, "unit={} company={} veh={} buried-rail: continuation order={} destination={} from=({},{}) level={} td={} pieces={} appended={}",
				primary->unitnumber, primary->owner, primary->index, static_cast<int>(train->current_order.GetType()), train->current_order.GetDestination(),
				TileX(from.tile), TileY(from.tile), from.exit_level, static_cast<int>(from.direction), next.size(), appended);
	}
	return appended;
}

/** Ticks between retries of a dropped suffix that cannot be planned yet, the
 * same cadence as a surface train retrying its reservation. */
static constexpr uint BURIED_SUFFIX_REPLAN_TICKS = 16;

/** Plan a continuation from the booked boundary after its unbooked suffix
 * was dropped, so the train does not wait at the boundary forever.
 * @param immediate Try at once instead of at the retry interval. */
bool ReplanBuriedSuffix(Train *train, bool immediate)
{
	if (train == nullptr) return false;
	const auto found = GetExtraplanarReservations().Claims().find(train->index);
	if (found == GetExtraplanarReservations().Claims().end()) return false;
	const auto &claim = found->second;
	/* Stations, waypoints, depots, reversing runouts, coupling and unassigned
	 * workshop trips all have their continuation planner. A consist in a
	 * transient order such as loading has no onward destination yet; it keeps
	 * its flag and is replanned once the order advances. */
	if (claim.end == 0 || claim.end != claim.route.size()) return false;
	const bool pending = claim.suffix_discarded;
	if (pending && !immediate && train->tick_counter % BURIED_SUFFIX_REPLAN_TICKS != 0) return false;
	if (ExtendUndergroundStationJourney(train)) return true;
	/* Nothing more to do for a consist that is about to reverse, or for an order without any planner. */
	if (!pending || train->reverse_distance > 0 || !train->current_order.IsBaseStationOrder()) return false;
	/* A station or waypoint on the surface: leave through the outlet with the best onward route. */
	const auto &current = GetExtraplanarReservations().Claims().at(train->index);
	const auto from = current.route.back();
	std::vector<UndergroundRouteStep> route;
	const auto exit = PlanUndergroundExitFrom(train, train->GetMovingFront()->tile, route, &from, nullptr, nullptr, false, true);
	if (exit == INVALID_TILE) return false;
	if (route.empty() || route.back().tile != exit) {
		const auto exit_info = GetExtraplanarPortalInfo(exit);
		if (!exit_info.has_value()) return false;
		route.push_back({exit, DiagDirToDiagTrackdir(exit_info->outward_dir), exit_info->level, exit_info->level});
	}
	return GetExtraplanarReservations().Append(train->index, route);
}

TileIndex GetReservedUndergroundExit(TileIndex from, Trackdir direction, const Train *owner, uint &length)
{
	if (GetExtraplanarReservations().Claims().empty()) return INVALID_TILE;
	const auto mouth = GetUndergroundApproach(from, direction);
	if (mouth == INVALID_TILE) return INVALID_TILE;
	for (const auto &[id, claim] : GetExtraplanarReservations().Claims()) {
		if (owner != nullptr && owner->Primary()->index != id) continue;
		if (claim.joined_exit == INVALID_TILE) continue;
		const auto &route = claim.route;
		const auto end = route.begin() + claim.end;
		auto entry = route.begin() + claim.first;
		while (entry != end) {
			entry = std::find_if(entry, end, [](const auto &step) {
				return IsBuriedPortal(step) && !IsBuriedPortalExit(step);
			});
			if (entry == end) break;
			const auto exit = FindExtraplanarSurfaceExit(route, std::next(entry), end);
			if (exit == end) break;
			if (claim.HasJoinedExit(exit->tile) && entry->tile == mouth && TrackdirToExitdir(entry->direction) == TrackdirToExitdir(direction)) {
				length = static_cast<uint>(exit - entry + 1);
				return exit->tile;
			}
			if (owner == nullptr && claim.HasJoinedExit(exit->tile) && exit->tile == mouth && ReverseTrackdir(exit->direction) == direction) {
				length = static_cast<uint>(exit - entry + 1);
				return entry->tile;
			}
			entry = std::next(exit);
		}
	}
	return INVALID_TILE;
}

static const Depot *FindShelteredBuriedRailDepot(const Train &part, const BuriedTrack **result_rail = nullptr)
{
	if (!part.flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) || part.track != TRACK_BIT_DEPOT ||
			!part.vehstatus.Test(VehState::Hidden) || part.z_pos % int(TILE_HEIGHT) != 0) return nullptr;
	const int level = part.z_pos / int(TILE_HEIGHT);
	if (level <= INT16_MIN || level > INT16_MAX || TileVirtXY(part.x_pos, part.y_pos) != part.tile ||
			(part.x_pos & TILE_UNIT_MASK) != TILE_SIZE / 2 || (part.y_pos & TILE_UNIT_MASK) != TILE_SIZE / 2) return nullptr;
	const auto level16 = static_cast<int16_t>(level);
	const auto *rail_ptr = GetExtraplanarRailPieceExact(level16, part.tile);
	if (rail_ptr == nullptr) return nullptr;
	const auto &rail = *rail_ptr;
	if (!rail.IsDepot() || rail.depot_facing >= DiagDirection::End || rail.portal_mouth || rail.uphill != DiagDirection::Invalid ||
			rail.bits != TrackToTrackBits(DiagDirToDiagTrack(rail.depot_facing))) return nullptr;
	const auto *depot = Depot::GetIfValid(DepotID{rail.depot});
	if (depot == nullptr || !depot->IsBuried() || depot->xy != part.tile || depot->buried_level != level16) return nullptr;
	if (result_rail != nullptr) *result_rail = &rail;
	return depot;
}

/** Check the saved topology of a sheltered buried rail vehicle, ignoring infrastructure usage policy. */
bool IsShelteredBuriedRailDepotStateValid(const Train &part)
{
	return FindShelteredBuriedRailDepot(part) != nullptr;
}

const Depot *GetShelteredBuriedRailDepot(const Train &part)
{
	const BuriedTrack *rail = nullptr;
	const auto *depot = FindShelteredBuriedRailDepot(part, &rail);
	if (depot == nullptr || !IsInfraUsageAllowed(VehicleType::Train, part.owner, Owner{rail->owner})) return nullptr;
	return depot;
}

DiagDirection Train::GetDepotFacing() const
{
	if (this->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
		const auto *depot = GetShelteredBuriedRailDepot(*this);
		if (depot == nullptr) return DiagDirection::Invalid;
		const auto *rail = GetExtraplanarRailPieceExact(depot->buried_level, this->tile);
		return rail != nullptr ? rail->depot_facing : DiagDirection::Invalid;
	}
	return GetRailDepotDirection(this->tile);
}

RailType Train::GetUndergroundRunningRailType() const
{
	if (this->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
		const auto *depot = GetShelteredBuriedRailDepot(*this);
		if (depot == nullptr) return INVALID_RAILTYPE;
		const auto *rail = GetExtraplanarRailPieceExact(depot->buried_level, this->tile);
		return rail != nullptr ? GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail->label)) : INVALID_RAILTYPE;
	}
	if (IsTrainOnExtraplanarRail(this)) {
		const TileIndex here = TileVirtXY(this->x_pos, this->y_pos);
		const auto *segment = FindExtraplanarRailPieceConst(GetExtraplanarDisplayLevel(this->z_pos), here);
		if (segment != nullptr) return GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(segment->label));
		/* A mouth is no buried track, so it is asked by its place. The tile of a part below the ground is where it set out from:
		 * another mouth, or a depot, and there an electric engine that leaves the hill would find no wires and stop for good. */
		for (TileIndex tile : {here, this->tile}) {
			const auto portal_type = GetExtraplanarPortalRailType(tile);
			if (portal_type != INVALID_RAILTYPE) return portal_type;
		}
	}
	return GetRailTypeByTrackBit(this->tile, this->track);
}

void AddUndergroundPortalSteps(std::vector<ExtraplanarRouteStep> &route, TileIndex entrance, TileIndex exit)
{
	const auto in_info = GetExtraplanarPortalInfo(entrance);
	const auto out_info = GetExtraplanarPortalInfo(exit);
	assert(in_info.has_value() && out_info.has_value());
	route.insert(route.begin(), {entrance, DiagDirToDiagTrackdir(in_info->inward_dir), in_info->level, in_info->level});
	route.push_back({exit, DiagDirToDiagTrackdir(out_info->outward_dir), out_info->level, out_info->level});
}

bool UndergroundRouteVisits(TileIndex entrance, TileIndex exit, uint16_t id, const Train *train)
{
	std::vector<ExtraplanarRouteStep> route;
	FindUndergroundConnections(entrance, exit, &route, train);
	return std::ranges::any_of(route, [id](const ExtraplanarRouteStep &step) {
		const auto *rail = GetExtraplanarRailPieceExact(step.entry_level, step.tile);
		return rail != nullptr && rail->facility == id;
	});
}

bool BuriedRailRouteVisitsDepot(TileIndex entrance, TileIndex exit, DepotID depot, const Train *train)
{
	std::vector<ExtraplanarRouteStep> route;
	FindUndergroundConnections(entrance, exit, &route, train);
	return std::ranges::any_of(route, [depot](const ExtraplanarRouteStep &step) {
		const auto *rail = GetExtraplanarRailPieceExact(step.entry_level, step.tile);
		return rail != nullptr && rail->depot == depot.base();
	});
}

/** A via point before a turnout must not commit the consist to a branch
 * which misses its next underground stop. Keep all alternatives when the
 * next order requires leaving and re-entering the underground network. */
std::vector<TileIndex> PreferredUndergroundExits(const Train *train, TileIndex entrance, const UndergroundConnections &network)
{
	std::vector<TileIndex> preferred;
	if (!train->current_order.IsBaseStationOrder() || train->GetNumOrders() < 2 || network.exits.size() < 2) return preferred;
	const auto first = train->current_order.GetDestination().ToStationID();
	const auto *st = BaseStation::GetIfValid(first);
	if (st == nullptr || st->buried_level == INT16_MIN) return preferred;
	const Order *next = train->GetOrder((train->cur_real_order_index + 1) % train->GetNumOrders());
	if (next == nullptr || !next->IsBaseStationOrder()) return preferred;
	const auto second = next->GetDestination().ToStationID();
	const auto *onward = BaseStation::GetIfValid(second);
	if (onward == nullptr || onward->buried_level == INT16_MIN || first == second) return preferred;
	for (const auto &[exit, distance] : network.exits) {
		std::vector<UndergroundRouteStep> route;
		FindUndergroundConnections(entrance, exit, &route, train);
		bool passed = false;
		for (const auto &step : route) {
			const auto *rail = GetExtraplanarRailPieceExact(step.entry_level, step.tile);
			if (rail == nullptr) continue;
			if (rail->facility == first.base()) passed = true;
			if (passed && rail->facility == second.base()) { preferred.push_back(exit); break; }
		}
	}
	return preferred;
}

/** Compare the actual onward station routes from the reachable portals. This is a read-only search. */
static TileIndex PlanUndergroundExitFrom(const Train *train, TileIndex entrance, std::vector<UndergroundRouteStep> &route,
		const UndergroundRouteStep *from, int64_t *total_cost, BuriedStepFilter filter,
		bool force_route, bool surface_orders, StationID station_override, bool safe_only,
		TraceRestrictPreviousSignal previous)
{
	route.clear();
	const auto portal = from == nullptr ? GetExtraplanarPortalInfo(entrance) :
			IsExtraplanarPortal(*from) ? GetExtraplanarPortalInfo(from->tile) : std::nullopt;
	const bool depot = train->current_order.IsType(OT_GOTO_DEPOT) && GetOrderedBuriedRailDepot(train->current_order) == nullptr;
	const bool unordered = train->current_order.IsType(OT_NOTHING) && train->GetNumOrders() == 0 &&
			from != nullptr && GetBuriedRailDepot(from->tile, from->entry_level) != nullptr;
	const bool override_valid = station_override != StationID::Invalid();
	/* A station or waypoint on the surface has no underground facility to aim at;
	 * it only needs the outlet with the best onward route when asked for one. */
	if (!safe_only && !unordered && !depot && !override_valid && !HasBuriedStationDestination(train) &&
			!(surface_orders && train->current_order.IsBaseStationOrder())) return INVALID_TILE;
	uint32_t label;
	if (portal.has_value()) {
		if (!IsInfraTileUsageAllowed(VehicleType::Train, train->owner, portal->tile)) return INVALID_TILE;
		label = portal->rail_label;
	} else {
		if (from == nullptr) return INVALID_TILE;
		const auto *rail = FindExtraplanarRailPiece(*from);
		if (rail == nullptr || !IsInfraUsageAllowed(VehicleType::Train, train->owner, Owner{rail->owner})) return INVALID_TILE;
		label = rail->label;
	}
	const RailType rt = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(label));
	const RailTypes compatible = train->GetIndirectCompatibleRailTypes();
	if (rt == INVALID_RAILTYPE || !compatible.Test(rt)) return INVALID_TILE;
	const auto network = SearchUnderground(entrance, INVALID_TILE, nullptr, train, StationID::Invalid(), from, false, 0,
			false, nullptr, nullptr, previous, nullptr, filter);
	TileIndex best = INVALID_TILE;
	int64_t best_cost = INT64_MAX;
	const auto preferred = from == nullptr && !override_valid ? PreferredUndergroundExits(train, entrance, network) : std::vector<TileIndex>{};
	const auto target = depot ? BuriedRouteTarget{} : override_valid ? BuriedRouteTarget{station_override, DepotID::Invalid()} : GetBuriedRouteTarget(train);
	for (const auto &[exit, distance] : network.exits) {
		if (!preferred.empty() && std::ranges::find(preferred, exit) == preferred.end()) continue;
		const auto outward = GetExtraplanarPortalOutwardDir(exit);
		if (outward == DiagDirection::Invalid) continue;
		const auto next = AddTileIndexDiffCWrap(exit, TileIndexDiffCByDiagDir(outward));
		if (!IsValidTile(next) || !IsInfraTileUsageAllowed(VehicleType::Train, train->owner, next)) continue;
		const auto tracks = GetTileTrackdirBits(next, TransportType::Rail, 0) & DiagdirReachesTrackdirs(outward);
		if (!tracks) continue;
		const auto surface_type = GetTileRailTypeByEntryDir(next, outward);
		if (surface_type == INVALID_RAILTYPE || !compatible.Test(surface_type)) continue;
		/* With no usable destination, rank physical outlets only. Native
		 * PBS must still book the surface continuation before crossing. */
		if (unordered || safe_only) {
			bool usable = false;
			for (const auto td : SetTrackdirBitIterator(static_cast<TrackdirBits>(tracks))) {
				if (!HasOnewaySignalBlockingTrackdir(next, td)) usable = true;
			}
			if (!usable) continue;
			const int64_t cost = int64_t(distance) * YAPF_TILE_LENGTH + static_cast<int64_t>(network.exit_penalty.at(exit));
			if (cost < best_cost || (cost == best_cost && exit < best)) {
				best_cost = cost;
				best = exit;
			}
			continue;
		}
		const auto *st = target.station != StationID::Invalid() ? BaseStation::GetIfValid(target.station) : nullptr;
		if (!override_valid && from == nullptr && st != nullptr && st->buried_level != INT16_MIN &&
				UndergroundRouteVisits(entrance, exit, target.station.base(), train)) {
			const int64_t cost = int64_t(distance) * YAPF_TILE_LENGTH + static_cast<int64_t>(network.exit_penalty.at(exit));
			if (cost < best_cost) { best = exit; best_cost = cost; }
			continue;
		}
		for (auto direction : SetTrackdirBitIterator(static_cast<TrackdirBits>(tracks))) {
			const auto onward = override_valid ?
					YapfTrainPlanRoute(train, next, direction, std::max(1u, _settings_game.pf.yapf.max_search_nodes), {}, INVALID_TILE,
							INVALID_TRACKDIR, 16384, std::nullopt, {}, station_override) :
					YapfTrainPlanRoute(train, next, direction, std::max(1u, _settings_game.pf.yapf.max_search_nodes));
			/* A legal turnaround beyond the outlet can reach the order without
			 * having a single forward path to export. Only its native cost is
			 * needed to choose this outlet. PBS still books the actual tracks. */
			if ((!onward.complete && onward.reason != YapfRailRouteReason::UnsupportedReverse) || onward.destination_cost < 0) continue;
			const int64_t cost = int64_t(distance) * YAPF_TILE_LENGTH + static_cast<int64_t>(network.exit_penalty.at(exit)) + onward.destination_cost;
			if (cost < best_cost) {
				best_cost = cost;
				best = exit;
			}
		}
	}
	if (total_cost != nullptr) *total_cost = best_cost;
	if (best != INVALID_TILE && (total_cost == nullptr || force_route)) {
		SearchUnderground(entrance, best, &route, train, StationID::Invalid(), from, false, 0, false,
				nullptr, nullptr, previous, nullptr, filter);
	}
	return best;
}

/** Choose an actual buffer or a permitted signal back. Neither a layer
 * change nor a failed path search is itself an end of line. Keep the
 * return path unreserved: it must pass normal PBS again after reversing. */
static std::vector<UndergroundRouteStep> PlanBuriedBufferRun(const Train &train, const UndergroundRouteStep &start,
		TraceRestrictPreviousSignal previous, uint64_t *penalty)
{
	const bool portal = IsBuriedPortal(start);
	const auto *from = portal ? nullptr : &start;
	std::optional<UndergroundRouteStep> buffer, signal;
	const std::function<bool(const UndergroundRouteStep &)> plain = [](const auto &step) {
		const auto *rail = FindExtraplanarRailPiece(step);
		return rail != nullptr && !rail->HasFacility() && !IsWrongWayForBuriedRail(*rail, step.direction);
	};
	const std::function<bool(const UndergroundRouteStep &)> visit = [&](const auto &step) {
		if (!plain(step)) return true;
		if (IsBuriedBufferEnd(step)) {
			buffer = step;
			return false;
		}
		if (!signal && _settings_game.pf.back_of_one_way_pbs_waiting_point && FacesBuriedSignalBack(step)) signal = step;
		return true;
	};
	SearchUnderground(start.tile, INVALID_TILE, nullptr, &train, StationID::Invalid(), from, false, 0, false,
			&visit, nullptr, previous, nullptr, &plain);
	const auto &goal = buffer ? buffer : signal;
	std::vector<UndergroundRouteStep> run;
	if (!goal) {
		/* Even when the back of a later signal is forbidden, a real
		 * forward signal before it can still protect a waiting train. */
		SearchUnderground(start.tile, INVALID_TILE, &run, &train, StationID::Invalid(), from, true, 0, false,
				nullptr, nullptr, previous, nullptr, &plain);
		uint length = 0;
		for (const auto &step : run) length += ExtraplanarTrackLength(step);
		if (length < train.gcache.cached_total_length + TILE_SIZE) return {};
		return run;
	}
	uint64_t cost = 0;
	SearchUnderground(start.tile, INVALID_TILE, &run, &train, StationID::Invalid(), from, false, 0, false,
			nullptr, &*goal, previous, nullptr, &plain, &cost);
	uint length = portal ? ExtraplanarTrackLength(start) : 0;
	for (const auto &step : run) length += ExtraplanarTrackLength(step);
	if (run.empty() || length < train.gcache.cached_total_length + TILE_SIZE) return {};
	const auto back = ReverseBuriedStep(*goal);
	const bool workshop = FindBuriedRailDepot(start.tile, start.entry_level) != nullptr;
	bool returns = !portal && !workshop;
	if (portal) {
		const auto home = SearchUnderground(start.tile, INVALID_TILE, nullptr, &train, StationID::Invalid(), &back);
		returns = home.exits.contains(start.tile);
	}
	if (workshop) {
		std::vector<UndergroundRouteStep> home;
		FindUnassignedWorkshopRoute(&train, back.tile, &back, home);
		returns = !home.empty() && home.back().tile == start.tile && home.back().entry_level == start.entry_level;
	}
	/* The back of a correctly facing one-way signal can make the return
	 * path impossible even on ordinary rail. Do not mistake that for a
	 * prohibition in the forward direction. Re-evaluate after reversal. */
	if (!returns && !std::ranges::any_of(run, [](const auto &step) {
		return IsWrongWayBuriedSignal(ReverseBuriedStep(step));
	})) return {};
	if (penalty != nullptr) {
		*penalty = cost - uint64_t(run.size()) * YAPF_TILE_LENGTH;
		if (!buffer) *penalty += _settings_game.pf.yapf.rail_lastred_exit_penalty;
	}
	return run;
}

std::vector<ExtraplanarRouteStep> PlanExtraplanarWaitingApproach(const Train &train, TileIndex entrance, ExtraplanarPathSignal previous, uint64_t &penalty)
{
	const auto start = GetBuriedRailPortal(entrance);
	if (!start || !CanUseUndergroundEntrance(&train, entrance)) return {};
	const auto &[tile, direction, level] = previous;
	if (_settings_game.pf.back_of_one_way_pbs_waiting_point && FacesBuriedSignalBack(*start) &&
			train.gcache.cached_total_length <= ExtraplanarTrackLength(*start)) {
		penalty = _settings_game.pf.yapf.rail_lastred_exit_penalty;
		return {*start};
	}
	auto route = PlanBuriedBufferRun(train, *start, {tile, direction, level}, &penalty);
	if (!route.empty()) {
		route.insert(route.begin(), *start);
	} else if (train.current_order.IsBaseStationOrder() || (train.current_order.IsType(OT_NOTHING) && train.GetNumOrders() == 0)) {
		/* As on native rail a usable workshop door can be a temporary
		 * refuge. Require an actual directed approach on the same level. */
		SearchUnderground(entrance, INVALID_TILE, &route, &train, StationID::Invalid(), nullptr, false, 0, false,
				nullptr, nullptr, {tile, direction, level}, nullptr, nullptr, nullptr, nullptr, true);
		if (_settings_game.vehicle.train_no_depot_temporary_stop && !route.empty()) {
			route.pop_back();
			uint length = 0;
			for (const auto &step : route) length += ExtraplanarTrackLength(step);
			if (route.size() < 2 || length < train.gcache.cached_total_length + TILE_SIZE) return {};
		}
	}
	return route;
}

/** Preview departure from the physical underground workshop, without reserving
 * track or dispatching the train. A surface continuation ends at its actual
 * mouth so the caller can book native PBS before authorising departure. */
std::vector<UndergroundRouteStep> PlanBuriedRailDepotDeparture(const Train &train, TileIndex tile, int16_t level, uint64_t *cost)
{
	if (cost != nullptr) *cost = UINT64_MAX;
	const Depot *depot = FindBuriedRailDepot(tile, level);
	if (depot == nullptr) return {};

	const auto *rail_ptr = GetExtraplanarRailPieceExact(level, tile);
	if (rail_ptr == nullptr) return {};
	const auto &rail = *rail_ptr;
	const auto opening = rail.depot_facing;
	if (opening >= DiagDirection::End || rail.uphill != DiagDirection::Invalid || rail.portal_mouth ||
			rail.depot != depot->index.base() || !IsInfraUsageAllowed(VehicleType::Train, train.owner, Owner{rail.owner})) return {};

	if (rail.bits != TrackToTrackBits(DiagDirToDiagTrack(opening))) return {};
	const RailType type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail.label));
	if (type == INVALID_RAILTYPE || !train.GetIndirectCompatibleRailTypes().Test(type)) return {};

	const UndergroundRouteStep start{tile, DiagDirToDiagTrackdir(opening), level, level};
	if (IsBuriedPortal(start) || !EvaluateUndergroundPathSignal(rail, start.direction, &train, {})) return {};
	std::vector<UndergroundRouteStep> route;
	uint64_t estimated_cost = 0;
	const bool couple_target = train.current_order.IsType(OT_GOTO_COUPLE) &&
			(IsCoupleTargetBuried(&train) || train.current_order.HasCoupleCheckPoint());
	if (train.current_order.IsType(OT_NOTHING) && train.GetNumOrders() == 0) {
		FindUnassignedWorkshopRoute(&train, tile, &start, route);
		estimated_cost = uint64_t(route.size()) * YAPF_TILE_LENGTH;
	} else if (train.current_order.IsBaseStationOrder() || GetOrderedBuriedRailDepot(train.current_order) != nullptr ||
			couple_target) {
		const auto target = GetBuriedRouteTarget(&train);
		if (target.depot != DepotID::Invalid()) {
			FindBuriedFacilityRoute(&train, tile, target, &start, route, nullptr, cost == nullptr);
			estimated_cost = uint64_t(route.size()) * YAPF_TILE_LENGTH;
		} else {
			const auto *station = BaseStation::GetIfValid(target.station);
			if (station != nullptr && station->buried_level != INT16_MIN) {
				FindBuriedFacilityRoute(&train, tile, target, &start, route, nullptr, cost == nullptr);
				estimated_cost = uint64_t(route.size()) * YAPF_TILE_LENGTH;
			}
		}
	}
	if (route.empty()) {
		/* An outlet behind the back of another depot is not a through path. */
		const std::function<bool(const UndergroundRouteStep &)> outside_depots = [](const UndergroundRouteStep &step) {
			return FindBuriedRailDepot(step.tile, step.entry_level) == nullptr;
		};
		int64_t exit_cost = INT64_MAX;
		const TileIndex mouth = PlanUndergroundExitFrom(&train, tile, route, &start, &exit_cost,
				train.current_order.IsType(OT_NOTHING) ? &outside_depots : nullptr, true);
		if (mouth == INVALID_TILE) {
			if (train.current_order.IsBaseStationOrder() && cost == nullptr && BaseStation::IsValidID(train.current_order.GetDestination().ToStationID())) {
				/* Never price a fallback as a route to the actual order. */
				route = FindBuriedReturn(&train, start);
			} else if (!train.current_order.IsType(OT_NOTHING) || train.GetNumOrders() != 0) {
				return {};
			}
			if (route.empty()) route = PlanBuriedBufferRun(train, start);
			if (route.empty()) return {};
			estimated_cost = uint64_t(route.size()) * YAPF_TILE_LENGTH;
		} else {
			const auto mouth_info = GetExtraplanarPortalInfo(mouth);
			if (!mouth_info.has_value()) return {};
			route.push_back({mouth, DiagDirToDiagTrackdir(mouth_info->outward_dir), mouth_info->level, mouth_info->level});
			estimated_cost = exit_cost >= 0 ? uint64_t(exit_cost) : uint64_t(route.size()) * YAPF_TILE_LENGTH;
		}
	}
	route.insert(route.begin(), start);
	if (std::adjacent_find(route.begin(), route.end(), [](const auto &a, const auto &b) { return !b.Continues(a); }) != route.end()) return {};
	if (cost != nullptr) *cost = estimated_cost + YAPF_TILE_LENGTH;
	return route;
}

/** Retry a denied signal or a held opposing route without replacing a booked piece. */
bool ReplanBlockedUndergroundSignal(const Train *train)
{
	const auto &claim = GetExtraplanarReservations().Claims().at(train->index);
	if (claim.end >= claim.route.size()) return false;
	const auto pending = std::span(claim.route).subspan(claim.end);
	/* Track that has gone does not come back by waiting for it. */
	if (std::ranges::any_of(pending, IsExtraplanarRailMissing)) {
		GetExtraplanarReservations().DropPlan(train->index);
		return false;
	}
	const bool can_detour = train->cur_speed == 0 && (HasBuriedStationDestination(train) || train->current_order.IsType(OT_GOTO_DEPOT));
	const bool opposing = can_detour && HasOpposingBuriedReservation(train, pending);
	const bool wrong_way = can_detour && std::ranges::any_of(pending, IsWrongWayBuriedSignal);
	/* A platform held by another train is not an opposing route, so it never
	 * triggered a replan before. The station search now prices occupied
	 * platforms, so running it again can pick a free one. */
	const auto target = GetBuriedRouteTarget(train);
	const bool occupied = can_detour && (target.depot != DepotID::Invalid() || BaseStation::GetIfValid(target.station) != nullptr) &&
			std::ranges::any_of(pending, [train](const auto &step) {
				return !GetExtraplanarReservations().IsFreeFor(train->index, step) &&
						!GetExtraplanarReservations().IsCoupleContactGoal(train->index, step);
			});
	if (!opposing && !wrong_way && !occupied) {
		const auto &blocked = claim.route[claim.end];
		const auto *rail = FindExtraplanarRailPiece(blocked);
		if (rail == nullptr || !HasBit(rail->signals, blocked.direction)) return false;
		const auto *program = GetBuriedSignalProgram(*rail, TrackdirToTrack(blocked.direction));
		if (program == nullptr) return false;
		TraceRestrictProgramInput input(blocked.tile, blocked.direction, &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
		input.buried_signal_owner = static_cast<Owner>(rail->owner);
		input.buried_signal_level = rail->level;
		TraceRestrictProgramResult result;
		program->Execute(train, input, result);
		/* A wait or a same-direction reservation still uses the normal PBS retry. */
		if (!(result.flags & TRPRF_DENY)) return false;
	}

	const auto from = claim.route[claim.end - 1];
	const auto &signal = pending.front();
	BuriedStepFilter filter;
	if (occupied && ExtraplanarSignalStyle(signal).has_value()) {
		filter.retry_signal = {signal.tile, signal.direction, std::min(signal.entry_level, signal.exit_level)};
	}
	const auto route = opposing ? FindBuriedDetour(train, from, filter.retry_signal) : FindBuriedContinuation(train, from, filter);
	if (route.empty() || !GetExtraplanarReservations().TryReplaceUnreservedSuffixAndExtend(train->index, route)) return false;
	const auto *primary = train->Primary();
	const char *reason = wrong_way ? "wrong-way-signal" : opposing ? "opposing-reservation" : occupied ? "occupied-platform" : "signal-denied";
	Debug(buried, 2, "unit={} company={} veh={} buried-rail: detour reserved reason={} from={} level={} pieces={}",
			primary->unitnumber, primary->owner, primary->index, reason, from.tile, from.exit_level, route.size());
	return true;
}

TileIndex PlanUndergroundExit(const Train *train, TileIndex entrance, std::vector<UndergroundRouteStep> &route)
{
	return PlanUndergroundExitFrom(train, entrance, route, nullptr);
}

bool BuriedEntranceHasSurfaceExitRoute(const Train *train, TileIndex entrance)
{
	if (train == nullptr) return true;
	const auto portal = GetExtraplanarPortalInfo(entrance);
	if (!portal.has_value()) return true;
	if (!IsInfraTileUsageAllowed(VehicleType::Train, train->owner, entrance)) return true;
	const RailType rt = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(portal->rail_label));
	const RailTypes compatible = train->GetIndirectCompatibleRailTypes();
	if (rt == INVALID_RAILTYPE || !compatible.Test(rt)) return true;
	const auto network = SearchUnderground(entrance, INVALID_TILE, nullptr, train, StationID::Invalid());
	/* An empty or signal-restricted network is not proof of a missing route. */
	if (network.exits.empty()) return true;
	bool unknown = false;
	for (const auto &[exit, distance] : network.exits) {
		(void)distance;
		const auto outward = GetExtraplanarPortalOutwardDir(exit);
		if (outward == DiagDirection::Invalid) continue;
		const auto next = AddTileIndexDiffCWrap(exit, TileIndexDiffCByDiagDir(outward));
		if (!IsValidTile(next) || !IsInfraTileUsageAllowed(VehicleType::Train, train->owner, next)) {
			unknown = true;
			continue;
		}
		const auto tracks = GetTileTrackdirBits(next, TransportType::Rail, 0) & DiagdirReachesTrackdirs(outward);
		if (!tracks) continue;
		const auto surface_type = GetTileRailTypeByEntryDir(next, outward);
		if (surface_type == INVALID_RAILTYPE || !compatible.Test(surface_type)) {
			unknown = true;
			continue;
		}
		for (Trackdir next_td : SetTrackdirBitIterator(tracks)) {
			const auto onward = YapfTrainPlanRouteForReachability(train, next, next_td, std::max(1u, _settings_game.pf.yapf.max_search_nodes));
			if (onward.destination_cost >= 0 && (onward.complete || onward.reason == YapfRailRouteReason::UnsupportedReverse)) return true;
			if (onward.reason != YapfRailRouteReason::NoPath) unknown = true;
		}
	}
	return unknown;
}

