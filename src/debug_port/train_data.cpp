/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file train_data.cpp Copy existing train state without executing any game decisions. */
#include "../stdafx.h"
#include "train_data.h"
#include "../train.h"
#include "../underground_reservation.h"
#include "../buried_rail_depot.h"
#include "../depot_base.h"
#include "../waypoint_base.h"
#include "../settings_type.h"
#include "../date_func.h"

#include <unordered_map>

#include "../safeguards.h"

namespace DebugPort {

bool collecting = false;

namespace {
struct Observation {
	Limits limits{};
	std::optional<RoomCheck> check;
};
std::unordered_map<uint32_t, Observation> observations;

Piece Describe(const UndergroundRouteStep &step)
{
	return {step.tile.base(), step.entry_level, step.exit_level, static_cast<int>(step.direction)};
}

TrainData ReadTrain(const Train &train)
{
	TrainData out{};
	const auto *head = train.GetMovingFront();
	const auto *tail = train.GetMovingBack();
	out.id = train.index.base();
	out.company = train.owner.base() + 1; // User-facing company numbers start at one.
	out.unit = train.unitnumber;
	out.head = head->index.base();
	out.tail = tail->index.base();
	out.x = head->x_pos;
	out.y = head->y_pos;
	out.z = head->z_pos;
	out.direction = static_cast<int>(head->direction);
	out.track = head->track;
	out.speed = train.cur_speed;
	out.design = train.vcache.cached_max_speed;
	out.curve = train.tcache.cached_max_curve_speed;
	out.rail = train.gcache.cached_max_track_speed;
	out.order = static_cast<uint32_t>(train.current_order.GetType());
	out.destination = train.current_order.GetDestination().base();
	out.order_index = train.cur_real_order_index;
	out.loading = train.current_order.IsAnyLoadingType();
	out.stopped = train.vehstatus.Test(VehState::Stopped);
	out.stuck = train.flags.Test(VehicleRailFlag::Stuck);
	out.crashed = train.vehstatus.Test(VehState::Crashed);
	out.head_buried = IsTrainOnBuriedRail(head);
	out.tail_buried = IsTrainOnBuriedRail(tail);
	out.depot = head->track == TRACK_BIT_DEPOT;
	/* A sheltered part no longer occupies running track. Keep this separate
	 * from head_buried so normal arrivals cannot trigger a lost claim. */
	if (const auto *depot = GetShelteredBuriedRailDepot(*head)) out.head_depot_level = depot->buried_level;
	if (const auto *depot = GetShelteredBuriedRailDepot(*tail)) out.tail_depot_level = depot->buried_level;
	out.structure = (head->track & TRACK_BIT_WORMHOLE) != 0;
	out.restriction = train.speed_restriction;
	out.signal_restriction = train.signal_speed_restriction;
	out.adapting = _settings_game.vehicle.train_speed_adaptation && !train.flags.Test(VehicleRailFlag::SpeedAdaptationExempt);

	auto found = observations.find(out.id);
	if (found != observations.end()) {
		out.limits = found->second.limits;
		out.check = found->second.check;
	}
	if (const auto &ahead = train.lookahead) {
		const int pos = ahead->current_position;
		auto &pbs = out.pbs.emplace();
		pbs.end_tile = ahead->reservation_end_tile.base();
		pbs.remaining = ahead->reservation_end_position - pos;
		pbs.horizon = ahead->lookahead_end_position - pos;
		pbs.retry_in = ahead->next_extend_position - pos;
		pbs.depot_end = ahead->flags.Test(TrainReservationLookAheadFlag::DepotEnd);
		for (const auto &item : ahead->items) {
			if (item.type == TRLIT_SIGNAL && item.start >= pos) {
				pbs.signal_in = item.start - pos;
				break;
			}
		}
	}
	const auto &claims = _underground_reservations.Claims();
	if (auto it = claims.find(train.index); it != claims.end()) {
		const auto &path = it->second;
		auto &reserved = out.buried.emplace();
		reserved.first = path.first;
		reserved.end = path.end;
		reserved.route_size = path.route.size();
		reserved.joined_exit = path.joined_exit.base();
		if (path.first < path.end && path.end <= path.route.size()) {
			reserved.start = Describe(path.route[path.first]);
			reserved.last = Describe(path.route[path.end - 1]);
		}
		if (path.end < path.route.size()) reserved.next = Describe(path.route[path.end]);
	}
	return out;
}
} // namespace

void CancelTrainSample()
{
	collecting = false;
	observations.clear();
}

Limits &ObserveSpeed(uint32_t id, int speed, const char *initial)
{
	auto &limits = observations[id].limits;
	limits = {};
	limits.input_speed = speed;
	limits.tick = _state_ticks.base();
	limits.strict_source = limits.advisory_source = initial;
	return limits;
}

void ObserveRoom(uint32_t id, int remaining, int distance, int margin)
{
	observations[id].check = RoomCheck{_state_ticks.base(), remaining, distance, margin};
}

std::shared_ptr<const Fleet> CaptureTrains(Snapshot snapshot)
{
	static uint64_t number = 0;
	auto result = std::make_shared<Fleet>();
	result->snapshot = snapshot;
	result->number = ++number;
	if (std::string_view(snapshot.mode) == "game") {
		result->trains.reserve(observations.size());
		for (const Train *train : Train::Iterate()) {
			if (train->IsPrimaryVehicle() && train->Primary() == train) result->trains.push_back(ReadTrain(*train));
		}
	}
	observations.clear();
	return result;
}

} // namespace DebugPort
