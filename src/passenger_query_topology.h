/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file passenger_query_topology.h Time-independent structural topology of a passenger query snapshot. */
#ifndef PASSENGER_QUERY_TOPOLOGY_H
#define PASSENGER_QUERY_TOPOLOGY_H

#include "passenger_query.h"

#include <atomic>
#include <climits>
#include <map>
#include <optional>
#include <vector>

/** One structurally possible ride of a candidate path segment. */
struct PassengerQueryCandidateRide {
	size_t carrier; ///< Index into the snapshot carriers.
	uint board_order, alight_order; ///< Raw plan order indices of the boarding and alighting calls.
};

/** A distinct station sequence with all structurally compatible rides per segment. */
struct PassengerQueryCandidatePath {
	std::vector<StationID> stations; ///< Starts at the origin and ends at the destination.
	std::vector<std::vector<PassengerQueryCandidateRide>> legs; ///< One entry per segment between consecutive stations.
};

/**
 * Time-independent, stop-occurrence level view of a captured passenger query
 * snapshot. All distances count rides instead of ticks, so they form an
 * admissible lower bound for the timed forecast search.
 */
struct PassengerQueryTopology {
	static constexpr uint Unreachable = UINT_MAX; ///< Distance reported for stations without any connecting ride.

	bool complete = true; ///< False when any projection was truncated, structurally ambiguous or the snapshot itself was limited.
	size_t stop_count = 0; ///< Total number of stop occurrences projected across all carriers.
	std::map<StationID, uint> remaining; ///< Admissible minimum ride count from each station to the destination.
	std::vector<std::vector<uint8_t>> boardings; ///< Per carrier, a bitmap over raw plan order indices with a usable boarding.
	std::vector<size_t> carriers; ///< Ascending carrier indices with at least one usable boarding.
	std::optional<PassengerQueryRoute> route; ///< Timeless fallback path; unconfirmed, without departure times, seats or fares.
	std::vector<PassengerQueryCandidatePath> paths; ///< Distinct station sequences with their structural ride options, witness path first.
	bool paths_limited = false; ///< Candidate extraction hit an explicit work bound and may be missing useful groups.

	uint Remaining(StationID id) const;
	bool Allows(size_t carrier, uint order) const;
};

PassengerQueryTopology BuildPassengerQueryTopology(const PassengerQuerySnapshot &snapshot, const std::atomic<bool> &cancelled);

#endif /* PASSENGER_QUERY_TOPOLOGY_H */
