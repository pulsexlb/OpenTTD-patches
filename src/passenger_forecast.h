/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file passenger_forecast.h One passenger call forecast shared by ticket sales and the journey query. */
#ifndef PASSENGER_FORECAST_H
#define PASSENGER_FORECAST_H

#include "order_base.h"
#include "passenger_fare.h"
#include "station_type.h"
#include "date_type.h"
#include "vehicle_type.h"
#include <atomic>
#include <map>
#include <optional>
#include <string>
#include <vector>

/**
 * One order as seen by a passenger forecast. Split, couple and conditional
 * orders stay in the plan: the forecast follows the order structure, never the
 * live consist, so the same plan always forecasts the same itinerary.
 */
struct PassengerForecastStep {
	enum class Action : uint8_t { Skip, Move, Branch, Execute, Stop };

	Action action = Action::Stop;
	OrderType type = OT_NOTHING;
	StationID station = StationID::Invalid();
	OrderListID execute_plan = OrderListID::Invalid(); ///< Target of an execute-schedule order.
	int64_t travel = 0, wait = 0;
	int dispatch = -1;
	uint branch = UINT_MAX; ///< Raw jump target for conditional orders.
	uint8_t branch_parts = 0; ///< Which split parts take a DecouplePart branch (0 is joined).
	bool unconditional = false;
	uint32_t headway = 0;
	bool travel_known = false, travel_timetabled = false, wait_timetabled = false, external = false;
	bool board = false, alight = false, must_leave = false, deliver = false, full_load = false;
	uint8_t number_mode = 0;
	std::string number;
};

struct PassengerForecastPlan {
	OrderListID id = OrderListID::Invalid();
	std::vector<PassengerForecastStep> orders;
	std::vector<DispatchSchedule> dispatch;
	std::vector<uint64_t> mileage;
	PassengerTariff tariff;
};

struct PassengerForecastExecutedPlan {
	std::vector<PassengerForecastStep> orders;
	std::vector<DispatchSchedule> dispatch;
	CompanyID owner = CompanyID::Invalid();
	bool is_public = false, dispatch_enabled = false;
};

struct PassengerForecastCall {
	StationID station;
	uint section, order, jumps, ride_epoch;
	int64_t arrival, departure;
	int64_t slot = -1, slot_ready = 0;
	int dispatch = -1;
	uint32_t headway;
	bool timed, board, alight, must_leave, deliver, here;
	int64_t travel_time_cum = 0; ///< Cumulative scheduled/measured travel ticks (excluding station wait).
	uint32_t untimed_travel_steps = 0; ///< Steps along the forecast without explicit timetabled travel time.
	uint32_t unmeasured_travel_steps = 0; ///< Steps along the forecast with zero travel time recorded.
	std::string number;
	/* Set by the ticket office when adopting the forecast as its timetable. */
	OrderListID schedule = OrderListID::Invalid();
	uint8_t visit = 0; ///< Intervening departures at this order before boarding.
};

struct PassengerForecast {
	std::vector<PassengerForecastCall> calls;
	int64_t period = 0;
	uint end_offset = 0;
	const char *end_reason = nullptr;
	bool limited = false;
};

/** Vehicle state the forecast needs. Pricing and seat fields are query-only. */
struct PassengerForecastCarrier {
	VehicleID id = VehicleID::Invalid();
	size_t plan = 0;
	size_t company_tariff = 0;
	CompanyID owner = CompanyID::Invalid();
	uint current = 0, timetable_start_order = UINT_MAX;
	uint8_t decouple_part = 0;
	int64_t elapsed = 0, late = 0;
	int64_t timetable_start = 0;
	int64_t external_arrival = -1, external_departure = -1;
	bool bus = false, dispatch = false, returns_home = false, stays_at_station = false;
	bool allow_current_boarding = false, loading_here = false, waiting_here = false;
	std::vector<uint32_t> seats; ///< Remaining places per order section, captured on the game thread.
	PassengerTariff tariff;
	/** How fast this carrier's cargo ages; the fare decays over that period. */
	uint fare_aging_period = CARGO_AGING_TICKS;
	bool uses_fare_template = false, suppress_number = false;
	std::string fixed_number, dispatch_number;
};

/** Everything the forecast reads that is not vehicle state. */
struct PassengerForecastContext {
	StateTicks clock;
	bool limited = false;
	const std::vector<PassengerForecastPlan> *plans = nullptr;
	const std::map<OrderListID, PassengerForecastExecutedPlan> *executed_plans = nullptr;
};

/** The single fare-distance formula used by ticket sales and the query. */
uint PassengerFareDistanceXY(uint x1, uint y1, uint x2, uint y2, uint external1 = 0, uint external2 = 0);

bool IsPassengerThroughDepot(const Order &order, bool depot_stops_train);
PassengerForecastStep CapturePassengerForecastStep(const Order &order, CargoType cargo, uint ticks_per_minute, bool depot_stops_train);

PassengerForecast ForecastPassengerCalls(const PassengerForecastContext &ctx, const PassengerForecastCarrier &carrier, uint work,
		const std::atomic<bool> &cancelled);

/** Forecast a live vehicle from its own orders. Shares the kernel with the query. */
std::optional<PassengerForecast> ForecastPassengerVehicle(const Vehicle &vehicle, CargoType cargo, bool isolated = false, uint max_circuits = 3);

/** Call after editing orders/timetables so the per-tick plan cache cannot sell stale numbers. */
void InvalidatePassengerForecastPlans();

/** Drop only the cached plans (and executed-schedule copies) that reference this order list's timings. */
void InvalidatePassengerForecastPlan(OrderListID schedule);

/** Whether the cached plan holds a root entry for this order list. */
bool IsPassengerForecastPlanCached(OrderListID schedule, bool isolated = false);
/** Whether the cached plan holds an executed-schedule copy for this order list. */
bool IsPassengerForecastExecutedPlanCached(OrderListID schedule, bool isolated = false);

/** Bumped whenever an order plan changes. Structural caches key their contents
 * on it so they can outlive a single tick. */
uint64_t PassengerStructureVersion();
void BumpPassengerStructureVersion();

#endif /* PASSENGER_FORECAST_H */
