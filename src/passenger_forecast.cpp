/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file passenger_forecast.cpp Structure-first passenger call forecast. */
#include "stdafx.h"
#include "passenger_forecast.h"
#include "order_func.h"
#include "timetable.h"
#include "date_func.h"
#include "settings_type.h"
#include "vehicle_base.h"
#include "train.h"
#include "roadveh.h"
#include "company_base.h"
#include "external_city.h"
#include "station_base.h"
#include "cargotype.h"
#include "passenger_journey.h"

#include <set>
#include "safeguards.h"

/* Shared with passenger_journey.cpp: stop resolution and administrative orders. */
StationID PassengerStop(const Order &order);
bool IsPassengerAdministrativeOrder(const Order &order);

namespace {

using Action = PassengerForecastStep::Action;

/** Order plans are immutable until orders/timetables/settings change.
 * Building the step list used to dominate every single forecast. */
struct PlanCache {
	uint64_t version = UINT64_MAX;
	CargoType cargo = INVALID_CARGO;
	uint ticks_per_minute = 0;
	bool depot_stops_train = false;
	std::vector<PassengerForecastPlan> plans;
	std::map<OrderListID, PassengerForecastExecutedPlan> executed;
	std::map<OrderListID, size_t> indices;
	std::set<OrderListID> visited;
	/** Reverse Execute references: every cached root plan or executed copy that reads its timings. */
	std::map<OrderListID, std::set<OrderListID>> referrers;
};
PlanCache _plan_cache;
PlanCache _gui_plan_cache;
std::atomic<uint64_t> _structure_version{1};

/** Drop every cached root plan and executed-plan copy that depends on one order list. */
void InvalidatePlanCacheForList(PlanCache &cache, OrderListID id)
{
	if (id == OrderListID::Invalid()) return;
	const auto referred = cache.referrers.find(id);
	if (cache.indices.find(id) == cache.indices.end() && !cache.executed.contains(id) && referred == cache.referrers.end()) return;

	/* Editing a list also changes every executed schedule whose forecast includes it,
	 * and every root plan that reaches any affected schedule through Execute steps. */
	std::set<OrderListID> affected{id};
	std::vector<OrderListID> pending{id};
	for (size_t i = 0; i < pending.size(); ++i) {
		const auto it = cache.referrers.find(pending[i]);
		if (it == cache.referrers.end()) continue;
		for (OrderListID referrer : it->second) {
			if (affected.insert(referrer).second) pending.push_back(referrer);
		}
	}

	auto drop_referrer = [&](OrderListID source, const std::vector<PassengerForecastStep> &steps) {
		for (const PassengerForecastStep &step : steps) {
			if (step.action != Action::Execute) continue;
			const auto it = cache.referrers.find(step.execute_plan);
			if (it == cache.referrers.end()) continue;
			it->second.erase(source);
			if (it->second.empty()) cache.referrers.erase(it);
		}
	};

	for (OrderListID key : affected) {
		const auto it = cache.executed.find(key);
		if (it != cache.executed.end()) {
			drop_referrer(key, it->second.orders);
			cache.executed.erase(it);
		}
		cache.visited.erase(key);
	}

	bool removed = false;
	auto &plans = cache.plans;
	for (auto it = plans.begin(); it != plans.end();) {
		if (affected.contains(it->id)) {
			drop_referrer(it->id, it->orders);
			it = plans.erase(it);
			removed = true;
		} else {
			++it;
		}
	}
	for (OrderListID key : affected) cache.referrers.erase(key);
	if (removed) {
		/* Removing entries from the vector shifts every following plan index. */
		cache.indices.clear();
		for (size_t i = 0; i < plans.size(); ++i) cache.indices.emplace(plans[i].id, i);
	}
}

} // namespace

uint64_t PassengerStructureVersion()
{
	return _structure_version.load(std::memory_order_relaxed);
}

void BumpPassengerStructureVersion()
{
	_structure_version.fetch_add(1, std::memory_order_relaxed);
}

void InvalidatePassengerForecastPlans()
{
	_plan_cache.version = UINT64_MAX;
	_plan_cache.plans.clear();
	_plan_cache.executed.clear();
	_plan_cache.indices.clear();
	_plan_cache.visited.clear();
	_plan_cache.referrers.clear();
	_gui_plan_cache.version = UINT64_MAX;
	_gui_plan_cache.plans.clear();
	_gui_plan_cache.executed.clear();
	_gui_plan_cache.indices.clear();
	_gui_plan_cache.visited.clear();
	_gui_plan_cache.referrers.clear();
	BumpPassengerStructureVersion();
}

/** Drop only the cached plans that read this order list's timings. */
void InvalidatePassengerForecastPlan(OrderListID schedule)
{
	if (schedule == OrderListID::Invalid()) return;
	InvalidatePlanCacheForList(_plan_cache, schedule);
	InvalidatePlanCacheForList(_gui_plan_cache, schedule);
}

bool IsPassengerForecastPlanCached(OrderListID schedule, bool isolated)
{
	const PlanCache &cache = isolated ? _gui_plan_cache : _plan_cache;
	const auto it = cache.indices.find(schedule);
	return it != cache.indices.end() && it->second < cache.plans.size() && cache.plans[it->second].id == schedule;
}

bool IsPassengerForecastExecutedPlanCached(OrderListID schedule, bool isolated)
{
	const PlanCache &cache = isolated ? _gui_plan_cache : _plan_cache;
	return cache.executed.contains(schedule);
}

namespace {

bool SameCall(const PassengerForecastCall &a, const PassengerForecastCall &b, int64_t period)
{
	return a.order == b.order && a.station == b.station && a.timed && b.timed && a.board == b.board &&
			a.alight == b.alight && a.deliver == b.deliver && a.must_leave == b.must_leave && a.number == b.number &&
			b.arrival - a.arrival == period && b.departure - a.departure == period;
}

const PassengerForecastExecutedPlan *FindExecutedPlan(const PassengerForecastContext &ctx, const PassengerForecastCarrier &carrier, OrderListID id)
{
	if (ctx.executed_plans == nullptr) return nullptr;
	const auto it = ctx.executed_plans->find(id);
	if (it == ctx.executed_plans->end() || (!it->second.is_public && it->second.owner != carrier.owner)) return nullptr;
	return &it->second;
}

std::optional<bool> FollowForecastBranch(const PassengerForecastStep &step, uint8_t decouple_part, uint order, size_t count)
{
	if (step.branch >= count || step.branch == order) return std::nullopt;
	if (step.unconditional) return true;
	if (step.branch_parts != 0 && decouple_part <= 2) return HasBit(step.branch_parts, decouple_part);
	return std::nullopt;
}

struct ExecutedTiming {
	int64_t eta, late;
	std::string number;
	uint8_t decouple_part;
	bool timed;
	int64_t travel_time_cum = 0;
	uint32_t untimed_travel_steps = 0;
	uint32_t unmeasured_travel_steps = 0;
	bool forced_exit = false, used_dispatch = false;
};

/** Time a detour without publishing its stops under the parent plan's order IDs. */
const char *TimeExecutedPlan(const PassengerForecastContext &ctx, const PassengerForecastCarrier &carrier, OrderListID id,
		const PassengerForecastExecutedPlan *plan, ExecutedTiming &time, uint &remaining, const std::atomic<bool> &cancelled)
{
	const OrderListID home = (*ctx.plans)[carrier.plan].id;
	std::set<std::tuple<OrderListID, uint, uint8_t>> visited;
	uint order = 0;
	bool arrived_by_jump = false;
	while (order < plan->orders.size()) {
		if (cancelled.load(std::memory_order_relaxed)) return "cancelled";
		if (remaining == 0) return "executed-plan-budget";
		--remaining;
		if (!visited.emplace(id, order, time.decouple_part).second) return "executed-plan-cycle";
		const auto &step = plan->orders[order];
		switch (step.action) {
			case Action::Execute:
				/* Nested execution replaces the current detour. The first wrap
				 * returns straight to the original home, not to this order. */
				if (step.execute_plan != home && step.execute_plan != id) {
					if (const auto *next = FindExecutedPlan(ctx, carrier, step.execute_plan); next != nullptr) {
						id = step.execute_plan;
						plan = next;
						order = 0;
						arrived_by_jump = false;
						continue;
					}
					if (ctx.limited && step.execute_plan != OrderListID::Invalid() && !ctx.executed_plans->contains(step.execute_plan)) return "executed-plan-not-captured";
				}
				break;
				case Action::Branch: {
					const auto take = FollowForecastBranch(step, time.decouple_part, order, plan->orders.size());
					if (!take) return "executed-plan-unconfirmed-branch";
					if (*take) {
						if (step.wait == 0 && !step.wait_timetabled) time.timed = false;
						if (!step.wait_timetabled || step.wait <= 0) ++time.untimed_travel_steps;
						if (step.wait <= 0) ++time.unmeasured_travel_steps;
						else time.travel_time_cum += step.wait;
						time.eta += step.wait;
						order = step.branch;
						arrived_by_jump = true;
						continue;
					}
					break;
				}
				case Action::Skip:
					if (step.type == OT_DECOUPLE) time.decouple_part = 1;
					if (step.type == OT_GOTO_COUPLE || step.type == OT_WAIT_COUPLE) time.decouple_part = 0;
					break;
				case Action::Stop:
					return "executed-plan-blocked-order";
				case Action::Move: {
					/* Entry into the first order is zero in the timetable; there
					 * is no last-to-first travel in an executed list. */
					if (order != 0 && !arrived_by_jump) {
						if (!step.travel_known) time.timed = false;
						if (!step.travel_timetabled) ++time.untimed_travel_steps;
						if (step.travel <= 0) ++time.unmeasured_travel_steps;
						else time.travel_time_cum += step.travel;
						time.eta += step.travel;
					}
				if (step.number_mode != 0) time.number = step.number_mode == 1 ? step.number : carrier.dispatch_number;
				int64_t wait = step.wait;
				if (step.wait_timetabled) {
					const int64_t recovered = std::min(time.late, wait);
					time.late -= recovered;
					wait -= recovered;
				}
				time.eta += std::max<int64_t>(0, wait);
				if (!carrier.bus && plan->dispatch_enabled && step.dispatch >= 0) {
					time.used_dispatch = true;
					if (static_cast<size_t>(step.dispatch) >= plan->dispatch.size()) return "executed-plan-invalid-dispatch";
					const auto &schedule = plan->dispatch[step.dispatch];
					if (!time.timed || schedule.GetScheduledDispatchDuration() == 0) return "executed-plan-untimed-dispatch";
					const auto [when, selected] = GetScheduledDispatchTime(schedule, ctx.clock + StateTicksDelta{time.eta});
					if (selected < 0) return "executed-plan-no-dispatch-slot";
					time.eta = std::max(time.eta, (when - ctx.clock).base());
					const auto &entry = schedule.GetScheduledDispatch()[selected];
					if (entry.route_id != 0 && step.number_mode != 1) time.number = schedule.GetSupplementaryName(DispatchSchedule::SupplementaryNameType::RouteID, entry.route_id);
					time.late = 0;
				}
				time.forced_exit |= step.must_leave;
				if (step.full_load) time.timed = false;
				break;
			}
		}
		++order;
		arrived_by_jump = false;
	}
	return nullptr;
}

} // namespace

uint PassengerFareDistanceXY(uint x1, uint y1, uint x2, uint y2, uint external1, uint external2)
{
	return static_cast<uint>(std::abs(int64_t(x1) - int64_t(x2)) + std::abs(int64_t(y1) - int64_t(y2))) + external1 + external2;
}

/** A depot visit that does not interrupt a passenger ride. */
bool IsPassengerThroughDepot(const Order &order, bool depot_stops_train)
{
	return order.IsType(OT_GOTO_DEPOT) && !order.IsExternalTripOrder() && !depot_stops_train && !order.IsRefit() &&
			!order.GetDepotOrderType().Test(OrderDepotTypeFlag::Service) &&
			(order.GetDepotActionType() & (ODATFB_HALT | ODATFB_SELL | ODATFB_UNBUNCH)) == 0;
}

PassengerForecastStep CapturePassengerForecastStep(const Order &order, CargoType cargo, uint ticks_per_minute, bool depot_stops_train)
{
	PassengerForecastStep step;
	step.type = order.GetType();
	if (order.IsExecuteScheduleOrder()) {
		step.action = Action::Execute;
		step.execute_plan = order.GetDestination().ToOrderListID();
		return step;
	}
	if (IsPassengerAdministrativeOrder(order) || order.IsType(OT_IMPLICIT) || order.IsType(OT_DECOUPLE) || order.IsType(OT_WAIT_COUPLE) || order.IsType(OT_GOTO_COUPLE)) {
		/* Query the current working without predicting new consists or plans. */
		step.action = Action::Skip;
		return step;
	}
	step.travel = order.GetTravelTime();
	step.travel_known = step.travel != 0 || order.IsTravelTimetabled();
	step.travel_timetabled = order.IsTravelTimetabled() && step.travel > 0;
	step.external = order.IsExternalTripOrder();
	if (order.IsType(OT_CONDITIONAL)) {
		/* A deterministic branch is followed; other conditions stay candidates.
		 * The wait fields hold the branch travel time. */
		step.action = Action::Branch;
		step.branch = order.GetConditionSkipToOrder();
		step.unconditional = order.GetConditionVariable() == OrderConditionVariable::Unconditionally;
		if (order.GetConditionVariable() == OrderConditionVariable::DecouplePart) {
			for (uint part = 0; part <= 2; ++part) {
				if (OrderConditionCompare(order.GetConditionComparator(), part, order.GetConditionValue())) SetBit(step.branch_parts, part);
			}
		}
		step.wait = order.GetWaitTime();
		step.wait_timetabled = order.IsWaitTimetabled();
		return step;
	}
	if (step.external || order.IsType(OT_GOTO_STATION) || order.IsType(OT_GOTO_WAYPOINT)) {
		step.action = Action::Move;
		step.station = PassengerStop(order);
	} else if (IsPassengerThroughDepot(order, depot_stops_train)) {
		/* An ordinary depot unloads nothing; missing times only make the arrival uncertain. */
		step.action = Action::Move;
	} else {
		return step;
	}
	step.wait = order.GetWaitTime();
	step.wait_timetabled = order.IsWaitTimetabled();
	if (step.external && !step.wait_timetabled) {
		if (const auto *city = ExternalCity::GetIfValid(GetExternalOrderCity(order))) step.wait = int64_t(city->stop_minutes) * ticks_per_minute;
	}
	if (order.IsScheduledDispatchOrder(true)) step.dispatch = order.GetDispatchScheduleIndex();
	if (!step.wait_timetabled && step.dispatch < 0) step.headway = order.GetBusHeadway();
	if (order.IsServiceNumberChangePoint()) {
		step.number_mode = order.GetServiceNumberMode();
		step.number = order.GetServiceNumber();
	}
	if (step.station != StationID::Invalid()) {
		const auto unload = order.GetCargoUnloadType(cargo);
		const auto load = order.GetCargoLoadType(cargo);
		step.board = load != OrderLoadType::NoLoad;
		step.alight = unload != OrderUnloadType::NoUnload;
		step.must_leave = unload == OrderUnloadType::Transfer || unload == OrderUnloadType::Unload;
		step.deliver = unload != OrderUnloadType::Transfer;
		step.full_load = IsFullLoadOrderLoadType(load);
	}
	return step;
}

PassengerForecast ForecastPassengerCalls(const PassengerForecastContext &ctx, const PassengerForecastCarrier &carrier, uint work,
		const std::atomic<bool> &cancelled)
{
	PassengerForecast result;
	if (ctx.plans == nullptr || carrier.plan >= ctx.plans->size()) return result;
	const auto &plan = (*ctx.plans)[carrier.plan];
	const uint count = static_cast<uint>(plan.orders.size());
	if (count == 0 || carrier.current >= count) return result;
	const uint horizon = carrier.dispatch ? work : 3 * count;
	/* Sales only consume the first two circuits; the third only supplies arrival
	 * times for transfers. Reserve the upper bound so the walk never reallocates
	 * a vector of call records on the way. */
	result.calls.reserve(std::min({horizon, work, 3 * count + 8}));
	int64_t eta = 0, late = carrier.late;
	int64_t travel_time_cum = 0;
	uint32_t untimed_travel_steps = 0, unmeasured_travel_steps = 0;
	int64_t slot = -1, slot_ready = 0;
	int dispatch = -1;
	uint start_order = carrier.timetable_start_order, jumps = 0, ride_epoch = 0, executed_steps = 0;
	uint8_t decouple_part = carrier.decouple_part;
	bool timed = true, jump_arrival = false, detour_dispatch = false;
	std::string number = carrier.suppress_number ? std::string{} : carrier.fixed_number.empty() ? carrier.dispatch_number : carrier.fixed_number;
	bool finished = false;
	result.end_reason = "horizon";
	uint offset = 0;
	for (; offset < horizon; ++offset) {
		if ((offset & 63) == 0 && cancelled.load(std::memory_order_relaxed)) return {};
		if (offset >= work || executed_steps >= work - offset) { result.limited = true; result.end_reason = "order-budget"; break; }
		if (!timed && offset >= 2 * count) { finished = true; result.end_reason = "untimed-circuits"; break; }
		const uint index = (carrier.current + offset) % count;
		if (carrier.returns_home && carrier.current + offset >= count) { result.limited = true; result.end_reason = "returns-to-primary-plan"; break; }
		const auto &step = plan.orders[index];
		if (step.action == Action::Branch) {
			const auto take = FollowForecastBranch(step, decouple_part, index, count);
			if (!take) {
				result.limited = true;
				result.end_reason = "unconfirmed-branch";
				break;
			}
			if (!*take) {
				jump_arrival = false;
				continue;
			}
			/* As in LinkRefresher, a taken jump uses the conditional's wait
			 * field for travel rather than the destination order's travel. */
			if (step.wait == 0 && !step.wait_timetabled) timed = false;
			if (!step.wait_timetabled || step.wait <= 0) ++untimed_travel_steps;
			if (step.wait <= 0) ++unmeasured_travel_steps;
			else travel_time_cum += step.wait;
			eta += std::max<int64_t>(0, step.wait - (offset == 0 ? carrier.elapsed : 0));
			offset += (step.branch + count - index) % count - 1;
			jump_arrival = true;
			++jumps;
			continue;
		}
		const bool arrived_by_jump = jump_arrival;
		jump_arrival = false;
		if (step.action == Action::Skip) {
			/* Keep forecasting this logical carrier, not the newly separated
			 * vehicle. The original is part 1 after a split and joined (0)
			 * again after coupling. A split at the current loading stop has
			 * already taken effect in the captured state. */
			if (step.type == OT_DECOUPLE && !(carrier.loading_here && offset == 1)) decouple_part = 1;
			if (step.type == OT_GOTO_COUPLE || step.type == OT_WAIT_COUPLE) decouple_part = 0;
			continue;
		}
		if (step.action == Action::Execute) {
			if (step.execute_plan == plan.id) continue;
			const auto *target = FindExecutedPlan(ctx, carrier, step.execute_plan);
			if (target == nullptr) {
				if (ctx.limited && step.execute_plan != OrderListID::Invalid() && ctx.executed_plans != nullptr && !ctx.executed_plans->contains(step.execute_plan)) {
					result.limited = true;
					result.end_reason = "executed-plan-not-captured";
					break;
				}
				continue; // Inaccessible orders are transparent in the live order walk.
			}
			if (carrier.returns_home) { result.limited = true; result.end_reason = "executed-plan-active-detour"; break; }
			ExecutedTiming time{eta, late, std::move(number), decouple_part, timed, travel_time_cum, untimed_travel_steps, unmeasured_travel_steps};
			const uint available = work - offset - executed_steps;
			uint remaining = available;
			if (const char *reason = TimeExecutedPlan(ctx, carrier, step.execute_plan, target, time, remaining, cancelled); reason != nullptr) {
				result.limited = true;
				result.end_reason = reason;
				break;
			}
			executed_steps += available - remaining;
			eta = time.eta;
			late = time.late;
			travel_time_cum = time.travel_time_cum;
			untimed_travel_steps = time.untimed_travel_steps;
			unmeasured_travel_steps = time.unmeasured_travel_steps;
			number = std::move(time.number);
			decouple_part = time.decouple_part;
			timed = time.timed;
			detour_dispatch |= time.used_dispatch;
			if (time.forced_exit) ++ride_epoch;
			++jumps; // Do not quote same-plan mileage or seat inventory across this detour.
			slot = -1;
			dispatch = -1;
			continue;
		}
		if (step.action == Action::Stop) { result.limited = true; result.end_reason = "blocked-order"; break; }
		const bool here = offset == 0 && (step.station == StationID::Invalid() ? carrier.waiting_here : carrier.loading_here);
		const bool approaching_city = offset == 0 && step.external && carrier.external_arrival >= 0;
		if (approaching_city) {
			eta += carrier.external_arrival;
			if (!step.travel_timetabled) ++untimed_travel_steps;
			if (step.travel <= 0) ++unmeasured_travel_steps;
			else travel_time_cum += step.travel;
		} else if (!here && !arrived_by_jump) {
			const bool same_platform = carrier.stays_at_station && step.station != StationID::Invalid() && !step.external &&
					!result.calls.empty() && result.calls.back().section + 1 == offset && result.calls.back().station == step.station;
			if (!step.travel_known && !same_platform) timed = false;
			if (!same_platform) {
				if (!step.travel_timetabled) ++untimed_travel_steps;
				if (step.travel <= 0) ++unmeasured_travel_steps;
				else travel_time_cum += step.travel;
			}
			const int64_t elapsed = offset == 0 ? carrier.elapsed : 0;
			if (step.travel > 0 && elapsed > 2 * step.travel) { result.limited = true; result.end_reason = "overdue-approach"; break; }
			eta += std::max<int64_t>(0, step.travel - elapsed);
		}
		const int64_t arrival = eta;
		if (index == start_order && !here) {
			late = eta - carrier.timetable_start;
			start_order = UINT_MAX;
		}
		if (!here && step.number_mode != 0) number = step.number_mode == 1 ? step.number : carrier.dispatch_number;
		int64_t wait = step.wait;
		if (step.wait_timetabled) {
			const int64_t recovered = std::min(late, wait);
			late -= recovered;
			wait -= recovered;
		}
		if (step.external && (here || approaching_city) && carrier.external_departure >= 0) {
			eta = std::max(eta, carrier.external_departure);
		} else {
			eta += std::max<int64_t>(0, wait - (here ? carrier.elapsed : 0));
		}
		if (!here && carrier.dispatch && step.dispatch >= 0) {
			if (static_cast<size_t>(step.dispatch) >= plan.dispatch.size()) { result.limited = true; result.end_reason = "invalid-dispatch"; break; }
			const auto &schedule = plan.dispatch[step.dispatch];
			if (!timed || schedule.GetScheduledDispatchDuration() == 0) {
				result.limited = true;
				result.end_reason = timed ? "empty-dispatch" : "untimed-dispatch";
				break;
			}
			/* GetScheduledDispatchTime only reads the supplied schedule and tick. */
			const auto [when, selected] = GetScheduledDispatchTime(schedule, ctx.clock + StateTicksDelta{eta});
			if (selected < 0) { result.limited = true; result.end_reason = "no-dispatch-slot"; break; }
			const auto &entry = schedule.GetScheduledDispatch()[selected];
			dispatch = step.dispatch;
			slot = schedule.GetScheduledDispatchReuseSlots() || HasBit(entry.flags, DispatchSlot::SDSF_REUSE_SLOT) ? -1 : when.base();
			slot_ready = eta;
			eta = std::max(eta, (when - ctx.clock).base());
			if (entry.route_id != 0 && step.number_mode != 1) number = schedule.GetSupplementaryName(DispatchSchedule::SupplementaryNameType::RouteID, entry.route_id);
			late = 0;
		}
		if (step.station == StationID::Invalid()) continue;
		const bool board = step.board && (!here || carrier.allow_current_boarding);
		result.calls.emplace_back(step.station, offset, index, jumps, ride_epoch, arrival, eta, slot, slot_ready, dispatch, step.headway,
				timed, board, step.alight, step.must_leave, step.deliver, here, travel_time_cum, untimed_travel_steps, unmeasured_travel_steps, number);
		if (step.full_load) timed = false;
	}
	result.end_offset = offset;
	/* A repeat is safe only when the complete second and third circuits agree.
	 * Dispatch slots are walked above rather than extrapolated as a train period. */
	if (!carrier.dispatch && !detour_dispatch && timed && !result.limited && !carrier.returns_home) {
		const auto second = std::ranges::lower_bound(result.calls, count, {}, &PassengerForecastCall::section);
		const auto third = std::ranges::lower_bound(result.calls, 2 * count, {}, &PassengerForecastCall::section);
		if (third != second && third != result.calls.end() && result.calls.end() - third == third - second) {
			const int64_t period = third->arrival - second->arrival;
			if (period > 0 && std::equal(second, third, third, [period](const auto &a, const auto &b) { return SameCall(a, b, period); })) result.period = period;
		}
	}
	if (carrier.dispatch || (timed && result.period == 0 && !finished)) result.limited = true;
	return result;
}

std::optional<PassengerForecast> ForecastPassengerVehicle(const Vehicle &vehicle, CargoType cargo, bool isolated, uint max_circuits)
{
	if (vehicle.orders == nullptr || vehicle.cur_real_order_index >= vehicle.GetNumOrders()) return std::nullopt;

	const uint ticks_per_minute = std::max<uint>(1, _settings_game.game_time.ticks_per_minute);
	const bool depot_stops_train = vehicle.type == VehicleType::Train && _settings_game.vehicle.train_no_depot_temporary_stop;

	PlanCache &cache = isolated ? _gui_plan_cache : _plan_cache;
	const uint64_t version = PassengerStructureVersion();
	if (cache.version != version || cache.cargo != cargo ||
			cache.ticks_per_minute != ticks_per_minute || cache.depot_stops_train != depot_stops_train) {
		cache.version = version;
		cache.cargo = cargo;
		cache.ticks_per_minute = ticks_per_minute;
		cache.depot_stops_train = depot_stops_train;
		cache.plans.clear();
		cache.executed.clear();
		cache.indices.clear();
		cache.visited.clear();
		cache.referrers.clear();
	}
	size_t plan_index;
	if (const auto found = cache.indices.find(vehicle.orders->index); found != cache.indices.end()) {
		plan_index = found->second;
	} else {
		PassengerForecastPlan plan;
		plan.id = vehicle.orders->index;
		plan.tariff = vehicle.orders->passenger_tariff;
		plan.dispatch = vehicle.orders->GetScheduledDispatchScheduleSet();
		plan.orders.reserve(vehicle.GetNumOrders());
		for (const Order *order : vehicle.Orders()) {
			plan.orders.push_back(CapturePassengerForecastStep(*order, cargo, ticks_per_minute, depot_stops_train));
		}
		for (const PassengerForecastStep &step : plan.orders) {
			if (step.action == Action::Execute) cache.referrers[step.execute_plan].insert(plan.id);
		}

		/* Copy referenced schedules once, including nested references. */
		std::vector<OrderListID> pending;
		auto collect = [&](const std::vector<PassengerForecastStep> &steps) {
			for (const auto &step : steps) {
				if (step.action == Action::Execute && step.execute_plan != plan.id && cache.visited.insert(step.execute_plan).second) pending.push_back(step.execute_plan);
			}
		};
		collect(plan.orders);
		for (size_t i = 0; i < pending.size(); ++i) {
			const OrderList *list = OrderList::GetIfValid(pending[i]);
			if (list == nullptr || !list->IsPlayerCreated() || list->IsScheduleGroup() || list->GetNumOrders() == 0) continue;
			PassengerForecastExecutedPlan copy{{}, list->GetScheduledDispatchScheduleSet(), list->GetCompany(), list->IsPublic(), list->IsDispatchEnabled()};
			copy.orders.reserve(list->GetNumOrders());
			for (const Order *order : list->Orders()) {
				copy.orders.push_back(CapturePassengerForecastStep(*order, cargo, ticks_per_minute, depot_stops_train));
			}
			for (const PassengerForecastStep &step : copy.orders) {
				if (step.action == Action::Execute) cache.referrers[step.execute_plan].insert(list->index);
			}
			collect(copy.orders);
			cache.executed.emplace(list->index, std::move(copy));
		}
		plan_index = cache.plans.size();
		cache.indices.emplace(plan.id, plan_index);
		cache.plans.push_back(std::move(plan));
	}

	PassengerForecastCarrier carrier;
	carrier.id = vehicle.index;
	carrier.plan = plan_index;
	carrier.owner = vehicle.owner;
	carrier.current = vehicle.cur_real_order_index;
	carrier.elapsed = vehicle.current_order_time;
	carrier.late = vehicle.lateness_counter;
	carrier.bus = vehicle.type == VehicleType::Road && RoadVehicle::From(&vehicle)->IsBus();
	if (vehicle.type == VehicleType::Train) carrier.decouple_part = Train::From(&vehicle)->decouple_part;
	carrier.dispatch = vehicle.type != VehicleType::Road && vehicle.vehicle_flags.Test(VehicleFlag::ScheduledDispatch);
	carrier.stays_at_station = vehicle.type != VehicleType::Road && Company::Get(vehicle.owner)->settings.remain_if_next_order_same_station;
	carrier.waiting_here = vehicle.current_order.IsType(OT_WAITING);
	carrier.loading_here = vehicle.current_order.IsAnyLoadingType() && !vehicle.IsInExternalTrip();
	/* Only the current loading call consults the first passenger coach.
	 * Future calls are independent of the seats occupied right now. */
	if (carrier.loading_here && PassengerLoadingOpen(vehicle)) {
		carrier.allow_current_boarding = true;
		for (const Vehicle *unit = vehicle.First(); unit != nullptr; unit = unit->Next()) {
			if (unit->cargo_type != cargo || unit->cargo_cap == 0) continue;
			carrier.allow_current_boarding = unit->cargo.RemainingCount() < unit->cargo_cap || unit->cargo.UnloadCount() > 0;
			break;
		}
	}
	const OrderList *home = vehicle.IsExecutingSchedule() ? vehicle.GetPrimaryOrderList() : nullptr;
	carrier.returns_home = home != nullptr && home != vehicle.orders && home->GetNumOrders() != 0;
	if (vehicle.type != VehicleType::Road && vehicle.timetable_start != 0 && !vehicle.IsExecutingSchedule()) {
		carrier.timetable_start = (vehicle.timetable_start - _state_ticks).base();
		uint index = 0;
		for (const Order *order : vehicle.Orders()) {
			if (!order->HasNoTimetableTimes() && !order->IsType(OT_IMPLICIT)) break;
			++index;
		}
		carrier.timetable_start_order = index;
	}
	if (vehicle.IsInExternalTrip()) {
		if (vehicle.GetExternalTripPhase() == ExternalTripPhase::Outbound) carrier.external_arrival = std::max<int64_t>(0, (vehicle.external_arrival_tick - _state_ticks).base());
		carrier.external_departure = std::max<int64_t>(0, (vehicle.external_departure_tick - _state_ticks).base());
	}
	carrier.fixed_number = vehicle.fixed_service_number;
	carrier.dispatch_number = vehicle.GetActiveDispatchServiceNumber();
	carrier.suppress_number = vehicle.service_number_suppressed;

	PassengerForecastContext ctx{_state_ticks, false, &cache.plans, &cache.executed};
	static const std::atomic<bool> not_cancelled{false};
	/* Ticket sales only need the same two-to-three circuits as before. A huge
	 * work budget would make dispatch carriers forecast tens of thousands of steps. */
	const uint circuits = std::clamp<uint>(max_circuits, 1, 3);
	const uint work = vehicle.GetNumOrders() * circuits + 32;
	return ForecastPassengerCalls(ctx, carrier, work, not_cancelled);
}
