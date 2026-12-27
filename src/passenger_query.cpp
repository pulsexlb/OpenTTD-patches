/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file passenger_query.cpp Background forecasts over private, immutable client snapshots. */
#include "stdafx.h"
#include "passenger_query.h"
#include "passenger_query_topology.h"
#include "order_func.h"
#include "station_base.h"
#include "thread.h"
#include "timetable.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <queue>
#include <set>
#include "safeguards.h"

namespace {

using Snapshot = PassengerQuerySnapshot;

/* The forecast itself lives in passenger_forecast.cpp and is shared with ticket sales. */
using Call = PassengerForecastCall;
using Forecast = PassengerForecast;

Forecast ForecastCarrier(const Snapshot &snapshot, const Snapshot::Carrier &carrier, uint work, const std::atomic<bool> &cancelled)
{
	return ForecastPassengerCalls(snapshot.Context(), carrier, work, cancelled);
}

struct Boarding {
	size_t carrier, call;
};

struct Leg {
	Boarding start;
	size_t end;
	int64_t shift, departure, arrival;
};

struct Label {
	StationID station;
	int64_t arrival;
	uint rides;
	size_t previous;
	Leg leg;
};

constexpr uint QueryWorkLimit = 8'000'000;
constexpr uint ForecastWorkLimit = 6'000'000;
constexpr uint QueryOfferLimit = 256;
constexpr uint QueryPendingOfferLimit = 256;

bool HasCompleteTiming(const auto &legs)
{
	return std::ranges::all_of(legs, [](const auto &leg) { return leg.departure >= 0 && leg.arrival >= leg.departure; });
}


/**
 * Remaining seats over a ride section. A shifted departure belongs to a later
 * timetable cycle; when the captured window still covers it, quote the real
 * sections, otherwise fold the section numbers back into one order cycle and
 * mark the answer as an estimate. Anything without a stable period stays unknown.
 */
uint GetRoom(const Snapshot::Carrier &carrier, uint start, uint end, int64_t shift, int64_t period, uint count, bool &estimated)
{
	estimated = false;
	if (start >= carrier.seats.size() || end > carrier.seats.size() || start >= end) return UINT_MAX;
	if (shift == 0) return *std::min_element(carrier.seats.begin() + start, carrier.seats.begin() + end);
	if (period <= 0 || count == 0 || shift < 0 || shift % period != 0) return UINT_MAX;

	const uint64_t cycles = static_cast<uint64_t>(shift / period);
	if (cycles > UINT_MAX / count) return UINT_MAX;
	const uint64_t target_start = uint64_t(start) + cycles * count;
	const uint64_t target_end = uint64_t(end) + cycles * count;
	if (target_end <= carrier.seats.size()) {
		return *std::min_element(carrier.seats.begin() + target_start, carrier.seats.begin() + target_end);
	}

	const uint mapped_start = static_cast<uint>(target_start % count);
	const uint mapped_end = static_cast<uint>(target_end % count);
	estimated = true;
	uint room = UINT_MAX;
	auto take = [&](uint s, uint e) {
		if (s >= e || e > carrier.seats.size()) return;
		room = std::min(room, *std::min_element(carrier.seats.begin() + s, carrier.seats.begin() + e));
	};
	if (mapped_end > mapped_start) {
		take(mapped_start, mapped_end);
	} else {
		take(mapped_start, count);
		take(0, mapped_end);
	}
	return room;
}

uint FareDistance(const Snapshot::Terminal &a, const Snapshot::Terminal &b)
{
	return PassengerFareDistanceXY(a.x, a.y, b.x, b.y, a.external_distance, b.external_distance);
}

std::vector<PassengerQueryFareSegment> CaptureRouteFare(const Snapshot &snapshot, const std::vector<Forecast> &forecasts, const std::vector<Leg> &legs)
{
	std::vector<PassengerQueryFareSegment> segments;
	segments.reserve(legs.size());
	for (const Leg &leg : legs) {
		const auto &carrier = snapshot.carriers[leg.start.carrier];
		const auto &plan = snapshot.plans[carrier.plan];
		const auto &calls = forecasts[leg.start.carrier].calls;
		const Call &from = calls[leg.start.call], &to = calls[leg.end];
		if (snapshot.price_routes && from.jumps != to.jumps) return {};
		uint length = 1;
		if (snapshot.price_routes && !plan.mileage.empty()) {
			length = ClampTo<uint>((to.order < from.order ? plan.mileage.back() : 0) + plan.mileage[to.order] - plan.mileage[from.order]);
		} else {
			const auto from_it = snapshot.terminals.find(from.station);
			const auto to_it = snapshot.terminals.find(to.station);
			if (from_it == snapshot.terminals.end() || to_it == snapshot.terminals.end()) return {};
			length = std::max(1U, FareDistance(from_it->second, to_it->second));
		}
		const bool measured = to.unmeasured_travel_steps == from.unmeasured_travel_steps && to.travel_time_cum > from.travel_time_cum;
		const uint64_t travel_time = measured ? static_cast<uint64_t>(to.travel_time_cum - from.travel_time_cum) :
				uint64_t(length) * snapshot.reference_ticks;
		segments.push_back({leg.start.carrier, length, travel_time});
	}
	return segments;
}

/** The fare function reads the live economy and can run a NewGRF callback. */
int32_t QuoteRoute(const Snapshot &snapshot, const std::vector<PassengerQueryFareSegment> &segments)
{
	if (snapshot.reference_fare < 0 || segments.empty()) return -1;
	uint64_t total = 0;
	for (const auto &seg : segments) {
		const auto &carrier = snapshot.carriers[seg.carrier];
		const auto &plan = snapshot.plans[carrier.plan];
		const auto &company = snapshot.tariffs[carrier.company_tariff];
		const uint64_t cents = carrier.tariff.Price(seg.distance, seg.travel_time, carrier.fare_aging_period, company, &plan.tariff);
		total += (cents + 50) / 100;
	}
	return ClampTo<int32_t>(total);
}

const char *BoardingRejection(const Forecast &forecast, size_t call_index, size_t order_count, const PassengerQueryTopology *topology, size_t carrier)
{
	const Call &call = forecast.calls[call_index];
	if (!call.board) return "no-boarding";
	if (call_index + 1 == forecast.calls.size()) return "last-forecast-call";
	if (forecast.period > 0 && call.section >= 2 * order_count) return "repeat-template";
	if (topology != nullptr && !topology->Allows(carrier, call.order)) return "topology-mask";
	return nullptr;
}

struct Departure {
	bool timed;
	int64_t shift, wait;
};

std::optional<Departure> MatchDeparture(const Forecast &forecast, const Call &board, uint count, int64_t earliest, bool first)
{
	Departure result{board.timed && earliest >= 0, 0, 0};
	if (result.timed && board.departure < earliest) {
		if (forecast.period == 0 || board.section < count) return std::nullopt;
		result.shift = ((earliest - board.departure + forecast.period - 1) / forecast.period) * forecast.period;
	}
	if (!result.timed && (first ? earliest > 0 : board.section < count && board.headway == 0)) return std::nullopt;
	if (result.timed && board.headway > 0 && !board.here) {
		result.wait = std::max<int64_t>(0, earliest + board.headway / 2 - board.departure - result.shift);
	}
	return result;
}

PassengerQueryLeg MakeQueryLeg(const Snapshot &snapshot, const std::vector<Forecast> &forecasts, const Leg &leg, bool complete)
{
	const auto &unit = snapshot.carriers[leg.start.carrier];
	const auto &calls = forecasts[leg.start.carrier].calls;
	const auto &a = calls[leg.start.call], &b = calls[leg.end];
	bool estimated = false;
	const uint seats = complete && a.jumps == b.jumps ?
			GetRoom(unit, a.section, b.section, leg.shift, forecasts[leg.start.carrier].period,
					static_cast<uint>(snapshot.plans[unit.plan].orders.size()), estimated) : UINT_MAX;
	PassengerQueryLeg result{unit.id, a.station, b.station, a.number, leg.departure, leg.arrival, seats, unit.bus, calls[leg.end - 1].number, estimated};
	StationID last = a.station;
	for (size_t i = leg.start.call + 1; i < leg.end; i++) {
		if (!snapshot.terminals.contains(calls[i].station) || calls[i].station == last) continue;
		result.via.push_back(calls[i].station);
		last = calls[i].station;
	}
	return result;
}

PassengerQueryRoute MakeRoute(const Snapshot &snapshot, const std::vector<Forecast> &forecasts, const std::vector<Leg> &legs)
{
	PassengerQueryRoute route;
	route.fare_segments = CaptureRouteFare(snapshot, forecasts, legs);
	for (const Leg &leg : legs) route.legs.push_back(MakeQueryLeg(snapshot, forecasts, leg, true));
	return route;
}

struct TimingIndex {
	std::map<std::pair<size_t, uint>, std::vector<Boarding>> departures;
	std::map<std::pair<size_t, uint>, std::vector<size_t>> arrivals;
	std::vector<std::vector<size_t>> forced_exits;
};

struct DepartureOnly {
	Boarding start;
	size_t previous;
	uint alight_order;
	int64_t departure;
};

struct PathTiming {
	std::vector<Leg> legs;
	std::optional<DepartureOnly> departure_only;
	size_t stage = 0;
	const char *blocked = nullptr;
};

/** Check one station sequence, retaining the earliest effective connection per incoming carrier. */
PathTiming TimeCandidatePath(const Snapshot &snapshot, const std::vector<Forecast> &forecasts,
		const TimingIndex &index, const PassengerQueryCandidatePath &path, uint64_t &checks, const std::atomic<bool> &cancelled)
{
	struct State { Leg leg; int64_t ready; size_t previous; };
	PathTiming result;
	std::vector<State> history;
	std::vector<size_t> incoming;
	const int64_t margin = int64_t(10) * snapshot.ticks_per_minute;
	for (size_t stage = 0; stage < path.legs.size(); ++stage) {
		const bool last = stage + 1 == path.legs.size();
		result.stage = stage;
		bool can_transfer = false, has_boarding = false;
		std::optional<DepartureOnly> departure_only;
		std::vector<State> onward;
		auto rank = [](const State &state) { return std::tie(state.ready, state.leg.start.carrier, state.leg.start.call, state.leg.end); };
		for (const auto &ride : path.legs[stage]) {
			if (cancelled.load(std::memory_order_relaxed)) return {};
			++checks;
			int64_t ready = snapshot.earliest;
			size_t previous = SIZE_MAX;
			if (stage != 0) {
				/* Incoming labels are ordered by readiness and have distinct carriers. */
				const auto it = std::ranges::find_if(incoming, [&](size_t label) { return history[label].leg.start.carrier != ride.carrier; });
				if (it == incoming.end()) continue;
				previous = *it;
				ready = history[previous].ready;
			}
			can_transfer = true;
			const auto &forecast = forecasts[ride.carrier];
			const auto departures = index.departures.find({ride.carrier, ride.board_order});
			if (departures == index.departures.end() || departures->second.empty()) continue;
			has_boarding = true;
			const auto &arrivals = index.arrivals.at({ride.carrier, ride.alight_order});
			const auto &exits = index.forced_exits[ride.carrier];
			const uint count = static_cast<uint>(snapshot.plans[snapshot.carriers[ride.carrier].plan].orders.size());
			for (const Boarding start : departures->second) {
				if ((++checks & 255) == 0 && cancelled.load(std::memory_order_relaxed)) return {};
				const Call &board = forecast.calls[start.call];
				if (board.station != path.stations[stage]) continue;
				const auto timing = MatchDeparture(forecast, board, count, ready, stage == 0);
				if (!timing || !timing->timed) continue;
				const int64_t shift = timing->shift + timing->wait;
				const int64_t departure = board.departure + shift;
				/* A raw order occurs at most once inside the ride's one-circuit span. */
				const auto end = std::ranges::upper_bound(arrivals, start.call);
				const auto forced_exit = std::ranges::upper_bound(exits, start.call);
				/* The known departure is still worth showing when its arrival is not. */
				const Call *call = nullptr;
				if (end != arrivals.end()) {
					const Call &stop = forecast.calls[*end];
					if (stop.section - board.section < count && stop.station == path.stations[stage + 1] && (!last || stop.deliver) &&
							stop.ride_epoch == board.ride_epoch && (forced_exit == exits.end() || *forced_exit >= *end) && stop.arrival + shift >= departure) call = &stop;
				}
				if (call == nullptr) {
					if (!departure_only || departure < departure_only->departure) departure_only = DepartureOnly{start, previous, ride.alight_order, departure};
					continue;
				}
				const Leg leg{start, static_cast<size_t>(call - forecast.calls.data()), timing->shift, departure, call->arrival + shift};
				const State candidate{leg, leg.arrival + (last ? 0 : margin + board.headway / 4), previous};
				const auto same = std::ranges::find_if(onward, [&](const State &state) { return state.leg.start.carrier == ride.carrier; });
				if (same != onward.end()) {
					if (rank(candidate) < rank(*same)) *same = candidate;
				} else if (onward.size() < 2) {
					onward.push_back(candidate);
				} else if (rank(candidate) < rank(onward.back())) {
					onward.back() = candidate;
				}
				if (onward.size() == 2 && rank(onward.back()) < rank(onward.front())) std::swap(onward.front(), onward.back());
			}
		}
		if (onward.empty()) {
			result.blocked = !can_transfer ? "no-compatible-transfer" : !has_boarding ? "no-boarding-forecast" :
					!departure_only ? "no-timed-departure" : "no-timed-arrival";
			result.departure_only = departure_only;
			break; // Keep the timed chain leading up to this connection.
		}
		incoming.clear();
		for (const State &state : onward) {
			incoming.push_back(history.size());
			history.push_back(state);
		}
	}
	const size_t before = result.departure_only ? result.departure_only->previous : incoming.empty() ? SIZE_MAX : incoming.front();
	for (size_t i = before; i != SIZE_MAX; i = history[i].previous) result.legs.push_back(history[i].leg);
	std::ranges::reverse(result.legs);
	return result;
}

PassengerQueryResult FindRoutes(const Snapshot &snapshot, const std::vector<Forecast> &forecasts, const PassengerQueryTopology &topology,
		bool use_topology, int64_t departure_end, int64_t horizon, const std::atomic<bool> &cancelled)
{
	PassengerQueryResult result{snapshot.clock, snapshot.ticks_per_minute, snapshot.selling, snapshot.limited, false, {}};
	using Slot = std::tuple<StationID, size_t, uint, int, int64_t>;
	std::map<Slot, Boarding> exclusive;
	std::map<StationID, std::vector<Boarding>> stops;
	std::set<size_t> uncertain_plans;
	std::set<StationID> uncertain_stops;
	bool from_seen = false, to_seen = false;
	for (size_t v = 0; v < forecasts.size(); ++v) {
		if (cancelled.load(std::memory_order_relaxed)) return result;
		const auto &forecast = forecasts[v];
		const auto &carrier = snapshot.carriers[v];
		const auto &orders = snapshot.plans[carrier.plan].orders;
		const size_t count = orders.size();
		if (forecast.limited && uncertain_plans.insert(carrier.plan).second) {
			for (const auto &step : orders) {
				if (step.station != StationID::Invalid() && (step.board || step.alight)) uncertain_stops.insert(step.station);
			}
		}
		for (size_t i = 0; i < forecast.calls.size(); ++i) {
			const Call &call = forecast.calls[i];
			to_seen |= call.station == snapshot.to && call.alight && call.deliver;
			if (BoardingRejection(forecast, i, count, use_topology ? &topology : nullptr, v) != nullptr) continue;
			from_seen |= call.station == snapshot.from;
			const Boarding boarding{v, i};
			if (call.slot < 0) {
				stops[call.station].push_back(boarding);
				continue;
			}
			auto [it, added] = exclusive.try_emplace(Slot{call.station, carrier.plan, call.order, call.dispatch, call.slot}, boarding);
			if (added) continue;
			const auto &other = forecasts[it->second.carrier].calls[it->second.call];
			if (std::tie(call.slot_ready, v, call.section) < std::tie(other.slot_ready, it->second.carrier, other.section)) it->second = boarding;
		}
	}
	for (const auto &[key, boarding] : exclusive) stops[std::get<0>(key)].push_back(boarding);

	using RouteKey = std::vector<std::tuple<VehicleID, uint, int64_t, StationID>>;
	std::set<RouteKey> seen;
	uint timed_offers = 0, pending_offers = 0;
	/* Preserve one later direct departure per carrier and boarding number for
	 * the collapsed section. Long journeys are bounded only at first boarding. */
	std::map<std::pair<size_t, std::string>, size_t> later_direct;
	auto remember = [&](const std::vector<Leg> &legs) {
		const bool complete = HasCompleteTiming(legs);
		if (!complete && pending_offers >= QueryPendingOfferLimit) {
			result.limited = true;
			return;
		}
		const auto &first = legs.front();
		if (first.departure >= horizon) return;
		if (first.departure >= departure_end) {
			if (legs.size() != 1 || !complete) return;
			const auto &call = forecasts[first.start.carrier].calls[first.start.call];
			const auto [it, added] = later_direct.try_emplace(std::pair{first.start.carrier, call.number}, result.routes.size());
			if (added) {
				if (later_direct.size() > QueryOfferLimit) { later_direct.erase(it); result.limited = true; return; }
				result.routes.push_back(MakeRoute(snapshot, forecasts, legs));
			} else if (first.departure < result.routes[it->second].legs.front().departure) {
				result.routes[it->second] = MakeRoute(snapshot, forecasts, legs);
			}
			return;
		}
		RouteKey key;
		for (const Leg &part : legs) {
			const auto &segment = forecasts[part.start.carrier].calls;
			key.emplace_back(snapshot.carriers[part.start.carrier].id, segment[part.start.call].section, part.departure, segment[part.end].station);
		}
		if (!seen.insert(std::move(key)).second) return;
		result.routes.push_back(MakeRoute(snapshot, forecasts, legs));
		if (complete) ++timed_offers; else ++pending_offers;
	};
	uint work = QueryWorkLimit;
	if (from_seen && !topology.paths.empty()) {
		TimingIndex index;
		index.forced_exits.resize(forecasts.size());
		std::vector<bool> used(forecasts.size());
		for (const auto &path : topology.paths) {
			for (const auto &leg : path.legs) {
				for (const auto &ride : leg) {
					used[ride.carrier] = true;
					index.departures.try_emplace({ride.carrier, ride.board_order});
					index.arrivals.try_emplace({ride.carrier, ride.alight_order});
				}
			}
		}
		for (const auto &entry : stops) {
			for (const Boarding start : entry.second) {
				const auto &call = forecasts[start.carrier].calls[start.call];
				const auto slot = index.departures.find({start.carrier, call.order});
				if (slot != index.departures.end()) slot->second.push_back(start);
			}
		}
		for (size_t v = 0; v < forecasts.size(); ++v) {
			if (cancelled.load(std::memory_order_relaxed)) return result;
			if (!used[v]) continue;
			const auto &calls = forecasts[v].calls;
			for (size_t i = 0; i < calls.size(); ++i) {
				const Call &call = calls[i];
				if (call.timed && call.alight) {
					const auto slot = index.arrivals.find({v, call.order});
					if (slot != index.arrivals.end()) slot->second.push_back(i);
				}
				if (call.must_leave) index.forced_exits[v].push_back(i);
			}
		}

		/* Each named path checks a finite list of forecast visits, independent
		 * of the budget for exploring other paths across the network. */
		uint64_t checks = 0;
		for (size_t i = 0; i < topology.paths.size(); ++i) {
			if (cancelled.load(std::memory_order_relaxed)) return result;
			const auto &path = topology.paths[i];
			const auto timing = TimeCandidatePath(snapshot, forecasts, index, path, checks, cancelled);
			if (timing.blocked == nullptr && !timing.legs.empty()) {
				remember(timing.legs);
			} else if (timing.blocked != nullptr) {
				if (!timing.legs.empty() || timing.departure_only) {
					PassengerQueryGroup group{path.stations, std::vector<std::vector<VehicleID>>(path.legs.size()), {}};
					for (const Leg &leg : timing.legs) group.timed_prefix.push_back(MakeQueryLeg(snapshot, forecasts, leg, false));
					if (const auto &sample = timing.departure_only; sample) {
						const auto &unit = snapshot.carriers[sample->start.carrier];
						const auto &board = forecasts[sample->start.carrier].calls[sample->start.call];
						group.timed_prefix.push_back({unit.id, board.station, path.stations[timing.stage + 1], board.number, sample->departure, -1, UINT_MAX, unit.bus, {}});
					}
					result.groups.push_back(std::move(group));
				}
			}
		}
	}

	/* A missing destination prediction precludes a complete itinerary, not a timed prefix. */
	if (!from_seen || !to_seen) {
		result.limited |= (!from_seen && uncertain_stops.contains(snapshot.from)) || (!to_seen && uncertain_stops.contains(snapshot.to));
		return result;
	}
	std::vector<Label> labels{{snapshot.from, snapshot.earliest, 0, 0, {}}};
	auto rank = [&](size_t index) {
		const auto &label = labels[index];
		const uint remaining = use_topology ? topology.Remaining(label.station) : 0;
		return std::tuple{uint64_t(label.rides) + remaining, label.arrival < 0 ? INT64_MAX : label.arrival, label.rides, index};
	};
	auto later = [&](size_t a, size_t b) { return rank(a) > rank(b); };
	std::priority_queue<size_t, std::vector<size_t>, decltype(later)> ready(later);
	ready.push(0);
	/* Keep distinct incoming carriers and ride counts, so an earlier but
	 * less direct route does not erase alternatives or prohibit changing trains. */
	std::map<std::pair<StationID, uint>, std::array<size_t, 2>> best;
	const int64_t margin = int64_t(10) * snapshot.ticks_per_minute;
	bool outside_forecast = false;
	while (!ready.empty() && work != 0 && !cancelled.load(std::memory_order_relaxed)) {
		const size_t root = ready.top();
		ready.pop();
		const Label incoming = labels[root];
		if (root != 0) {
			const auto &current = best.at({incoming.station, incoming.rides});
			if (current[0] != root && current[1] != root) continue;
			const auto term = snapshot.terminals.find(incoming.station);
			if (term == snapshot.terminals.end() || term->second.external) continue;
		}
		outside_forecast |= uncertain_stops.contains(incoming.station);
		const auto candidates = stops.find(incoming.station);
		if (candidates == stops.end()) continue;
		const uint32_t headway = root == 0 ? 0 : forecasts[incoming.leg.start.carrier].calls[incoming.leg.start.call].headway;
		const int64_t earliest = incoming.arrival < 0 ? -1 : incoming.arrival + (root == 0 ? 0 : margin + headway / 4);
		for (const Boarding boarding : candidates->second) {
			if (work == 0) break;
			if ((work & 1023) == 0 && cancelled.load(std::memory_order_relaxed)) return result;
			--work;
			if (root != 0 && incoming.leg.start.carrier == boarding.carrier) continue;
			const auto &carrier = snapshot.carriers[boarding.carrier];
			const auto &forecast = forecasts[boarding.carrier];
			outside_forecast |= forecast.limited;
			const auto &board = forecast.calls[boarding.call];
			const uint count = static_cast<uint>(snapshot.plans[carrier.plan].orders.size());
			const auto timing = MatchDeparture(forecast, board, count, earliest, root == 0);
			if (!timing) continue;
			const auto [timed, shift, wait] = *timing;
			if (root == 0 && timed && board.departure + shift + wait >= horizon) continue;
			const bool later_boarding = root == 0 && timed && board.departure + shift + wait >= departure_end;
			for (size_t i = boarding.call + 1; i < forecast.calls.size() && work != 0; ++i) {
				--work;
				const Call &call = forecast.calls[i];
				if (call.ride_epoch != board.ride_epoch || call.station == incoming.station || call.station == snapshot.from || call.section - board.section >= count) break;
				if (call.alight) {
					const int64_t arrival = timed && call.timed ? call.arrival + shift + wait : -1;
					const Leg leg{boarding, i, shift, timed ? board.departure + shift + wait : -1, arrival};
					bool repeat_station = false;
					for (size_t p = root; p != 0; p = labels[p].previous) {
						if (labels[p].station == call.station) { repeat_station = true; break; }
					}
					if (!repeat_station && call.station == snapshot.to && call.deliver) {
						std::vector<Leg> legs{leg};
						for (size_t p = root; p != 0; p = labels[p].previous) legs.push_back(labels[p].leg);
						std::ranges::reverse(legs);
						remember(legs);
						if (timed_offers >= QueryOfferLimit) {
							result.limited = result.offer_limit = true;
							return result;
						}
					} else if (!later_boarding && !repeat_station && call.station != snapshot.to &&
							(!use_topology || topology.Remaining(call.station) != PassengerQueryTopology::Unreachable)) {
						auto &pair = best[{call.station, incoming.rides + 1}];
						const bool first = pair[0] == 0 || labels[pair[0]].leg.start.carrier == boarding.carrier;
						auto &entry = pair[first ? 0 : 1];
						if (entry == 0 || (arrival >= 0 && (labels[entry].arrival < 0 || arrival < labels[entry].arrival))) {
							labels.push_back({call.station, arrival, incoming.rides + 1, root, leg});
							entry = labels.size() - 1;
							ready.push(entry);
							if (pair[1] != 0 && rank(pair[1]) < rank(pair[0])) std::swap(pair[0], pair[1]);
						}
					}
				}
				if (call.must_leave) break;
			}
		}
	}
	result.work_limit = work == 0;
	result.limited |= result.work_limit || (result.routes.empty() && outside_forecast);
	return result;
}

std::vector<StationID> FindPassengerLinkPath(const Snapshot &snapshot, const std::atomic<bool> &cancelled)
{
	if (snapshot.links.empty()) return {};

	std::map<StationID, StationID> previous{{snapshot.from, StationID::Invalid()}};
	std::vector<StationID> queue{snapshot.from};
	for (size_t i = 0; i < queue.size(); ++i) {
		if (cancelled.load(std::memory_order_relaxed)) return {};
		const StationID at = queue[i];
		if (at == snapshot.to) {
			std::vector<StationID> path;
			for (StationID stop = at; stop != StationID::Invalid(); stop = previous.at(stop)) path.push_back(stop);
			std::ranges::reverse(path);
			return path;
		}
		const auto links = snapshot.links.find(at);
		if (links == snapshot.links.end()) continue;
		for (StationID next : links->second) {
			if (previous.try_emplace(next, at).second) queue.push_back(next);
		}
	}
	return {};
}

} // namespace

struct PassengerQueryJob {
	const PassengerQuerySnapshot snapshot;
	const int64_t departure_end, horizon;
	PassengerQueryTopology topology;
	std::vector<StationID> link_path;
	std::vector<size_t> candidates;
	bool use_topology = false;
	std::vector<Forecast> forecasts;
	std::atomic<bool> cancelled{false}, done{false};
	std::atomic<size_t> remaining{0};
	PassengerQueryResult result;

	PassengerQueryJob(PassengerQuerySnapshot snapshot, int64_t end, int64_t horizon) : snapshot(std::move(snapshot)), departure_end(end), horizon(horizon), forecasts(this->snapshot.carriers.size()),
			result{this->snapshot.clock, this->snapshot.ticks_per_minute, this->snapshot.selling, this->snapshot.limited, false, {}} {}
};

namespace {

class PassengerQueryWorkers {
	struct Work { std::shared_ptr<PassengerQueryJob> job; size_t first, end; };
	std::mutex lock;
	std::condition_variable wake;
	std::deque<Work> queue;
	std::vector<std::thread> threads;
	std::weak_ptr<PassengerQueryJob> current;
	bool stopping = false;

	static void Finish(PassengerQueryJob &job, PassengerQueryResult result)
	{
		result.topology_complete = job.topology.complete;
		result.topology_reachable = !job.topology.paths.empty() || job.topology.route.has_value();
		result.limited |= job.topology.paths_limited;

		std::map<std::vector<StationID>, size_t> groups;
		for (size_t i = 0; i < result.groups.size(); ++i) groups.try_emplace(result.groups[i].stations, i);
		auto group_for = [&](const std::vector<StationID> &stations) -> PassengerQueryGroup & {
			const auto [it, fresh] = groups.try_emplace(stations, result.groups.size());
			if (fresh) result.groups.push_back({stations, std::vector<std::vector<VehicleID>>(stations.size() - 1), {}});
			return result.groups[it->second];
		};
		for (const auto &path : job.topology.paths) {
			if (job.cancelled.load(std::memory_order_relaxed)) return;
			auto &group = group_for(path.stations);
			for (size_t i = 0; i < path.legs.size(); ++i) {
				for (const auto &ride : path.legs[i]) group.candidates[i].push_back(job.snapshot.carriers[ride.carrier].id);
			}
		}
		if (result.groups.empty() && job.topology.route) result.routes.push_back(std::move(*job.topology.route));
		bool confirmed = false;
		for (auto &route : result.routes) {
			if (route.legs.empty()) continue;
			std::vector<StationID> stations{route.legs.front().from};
			for (const auto &leg : route.legs) stations.push_back(leg.to);
			auto &group = group_for(stations);
			for (size_t i = 0; i < route.legs.size(); ++i) group.candidates[i].push_back(route.legs[i].vehicle);
			if (HasCompleteTiming(route.legs)) {
				group.routes.push_back(std::move(route));
				confirmed = true;
			}
		}
		result.routes.clear();
		for (auto &group : result.groups) {
			for (auto &leg : group.candidates) {
				std::ranges::sort(leg);
				leg.erase(std::unique(leg.begin(), leg.end()), leg.end());
			}
		}
		if (result.groups.empty()) result.link_path = std::move(job.link_path);
		result.topology_only = !confirmed && (!result.groups.empty() || !result.link_path.empty());
		if (!confirmed && !result.topology_complete) result.limited = true;
		job.result = std::move(result);
		job.done.store(true, std::memory_order_release);
	}

	void Prepare(const std::shared_ptr<PassengerQueryJob> &job)
	{
		job->link_path = FindPassengerLinkPath(job->snapshot, job->cancelled);
		if (job->cancelled.load(std::memory_order_relaxed)) return;
		job->topology = BuildPassengerQueryTopology(job->snapshot, job->cancelled);
		if (job->cancelled.load(std::memory_order_relaxed)) return;
		job->use_topology = job->topology.complete && !job->topology.paths.empty();
		if (job->use_topology) {
			job->candidates = job->topology.carriers;
		} else if (!job->topology.complete || job->topology.Remaining(job->snapshot.from) != PassengerQueryTopology::Unreachable) {
			/* Do not prune by an incomplete graph or a lower bound that yielded no usable path. */
			for (size_t i = 0; i < job->forecasts.size(); ++i) job->candidates.push_back(i);
		}
		if (job->candidates.empty()) {
			Finish(*job, std::move(job->result));
			return;
		}
		std::lock_guard guard(this->lock);
		if (this->stopping || job->cancelled.load(std::memory_order_relaxed)) return;
		const size_t size = job->candidates.size();
		const size_t batch = (size + this->threads.size() - 1) / this->threads.size();
		job->remaining.store((size + batch - 1) / batch, std::memory_order_relaxed);
		for (size_t first = 0; first < size; first += batch) this->queue.push_back({job, first, std::min(size, first + batch)});
		this->wake.notify_all();
	}

	void Run()
	{
		for (;;) {
			Work task;
			{
				std::unique_lock guard(this->lock);
				this->wake.wait(guard, [&] { return this->stopping || !this->queue.empty(); });
				if (this->stopping) return;
				task = std::move(this->queue.front());
				this->queue.pop_front();
			}
			auto &job = *task.job;
			if (job.cancelled.load(std::memory_order_relaxed)) continue;
			if (task.first == task.end) {
				this->Prepare(task.job);
				continue;
			}
			const uint budget = std::min<uint>(32768, std::max<uint>(16, ForecastWorkLimit / job.candidates.size()));
			for (size_t i = task.first; i < task.end && !job.cancelled.load(std::memory_order_relaxed); ++i) {
				const size_t carrier = job.candidates[i];
				job.forecasts[carrier] = ForecastCarrier(job.snapshot, job.snapshot.carriers[carrier], budget, job.cancelled);
			}
			/* The last worker acquires the previous batches before reading them. */
			if (job.remaining.fetch_sub(1, std::memory_order_acq_rel) == 1 && !job.cancelled.load(std::memory_order_relaxed)) {
				Finish(job, FindRoutes(job.snapshot, job.forecasts, job.topology, job.use_topology, job.departure_end, job.horizon, job.cancelled));
			}
		}
	}

public:
	~PassengerQueryWorkers() { this->Stop(); }

	void Submit(const std::shared_ptr<PassengerQueryJob> &job)
	{
		std::lock_guard guard(this->lock);
		if (auto previous = this->current.lock()) previous->cancelled.store(true, std::memory_order_relaxed);
		this->current = job;
		if (this->threads.empty() && !this->stopping) {
			const uint count = std::clamp<uint>(std::thread::hardware_concurrency() / 2, 1, 4);
			for (uint i = 0; i < count; ++i) {
				std::thread worker;
				if (!StartNewThread(&worker, "ottd:passenger-query", [](PassengerQueryWorkers *pool) { pool->Run(); }, this)) break;
				this->threads.push_back(std::move(worker));
			}
		}
		if (this->threads.empty() || this->stopping) {
			job->result.failed = true;
			job->result.limited = job->snapshot.limited;
			job->done.store(true, std::memory_order_release);
			return;
		}
		std::erase_if(this->queue, [](const Work &work) { return work.job->cancelled.load(std::memory_order_relaxed); });
		/* An empty range runs the topology pass before the forecast batches. */
		this->queue.push_back({job, 0, 0});
		this->wake.notify_one();
	}

	void Stop()
	{
		{
			std::lock_guard guard(this->lock);
			this->stopping = true;
			if (auto job = this->current.lock()) job->cancelled.store(true, std::memory_order_relaxed);
			for (const Work &work : this->queue) work.job->cancelled.store(true, std::memory_order_relaxed);
			this->queue.clear();
		}
		this->wake.notify_all();
		for (auto &worker : this->threads) worker.join();
		this->threads.clear();
	}
};

PassengerQueryWorkers _passenger_query_workers;

} // namespace

std::shared_ptr<PassengerQueryJob> StartPassengerQuery(PassengerQuerySnapshot snapshot, int64_t departure_end, int64_t horizon)
{
	auto job = std::make_shared<PassengerQueryJob>(std::move(snapshot), departure_end, horizon);
	_passenger_query_workers.Submit(job);
	return job;
}

void CancelPassengerQuery(std::shared_ptr<PassengerQueryJob> &job)
{
	if (job != nullptr) job->cancelled.store(true, std::memory_order_relaxed);
	job.reset();
}

std::optional<PassengerQueryResult> TakePassengerQueryResult(const std::shared_ptr<PassengerQueryJob> &job)
{
	if (job == nullptr || !job->done.load(std::memory_order_acquire) || job->cancelled.load(std::memory_order_relaxed)) return std::nullopt;
	auto result = std::move(job->result);
	for (auto &group : result.groups) {
		for (auto &route : group.routes) {
			route.fare = QuoteRoute(job->snapshot, route.fare_segments);
			route.fare_segments.clear();
		}
	}
	return result;
}

void StopPassengerQueries()
{
	_passenger_query_workers.Stop();
}
