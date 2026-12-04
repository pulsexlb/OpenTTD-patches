/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file passenger_query.h Client-only passenger query data and handles. */
#ifndef PASSENGER_QUERY_H
#define PASSENGER_QUERY_H

#include "date_type.h"
#include "order_base.h"
#include "passenger_journey.h"

struct PassengerQuerySnapshot {
	enum class Action : uint8_t { Skip, Move, Branch, Execute, Stop };

	struct Step {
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
		bool travel_known = false, wait_timetabled = false, external = false;
		bool board = false, alight = false, must_leave = false, deliver = false, full_load = false;
		uint8_t number_mode = 0;
		std::string number;
	};

	struct Plan {
		OrderListID id;
		std::vector<Step> orders;
		std::vector<DispatchSchedule> dispatch;
		std::vector<uint64_t> mileage;
		PassengerTariff tariff;
	};

	struct ExecutedPlan {
		std::vector<Step> orders;
		std::vector<DispatchSchedule> dispatch;
		CompanyID owner;
		bool is_public, dispatch_enabled;
	};

	struct Carrier {
		VehicleID id;
		size_t plan, company_tariff;
		CompanyID owner;
		uint current, timetable_start_order = UINT_MAX;
		uint8_t decouple_part = 0;
		int64_t elapsed, late, timetable_start = 0;
		int64_t external_arrival = -1, external_departure = -1;
		bool bus, dispatch, returns_home, stays_at_station, allow_current_boarding;
		bool loading_here, waiting_here;
		std::vector<uint32_t> seats; ///< Remaining places per order section, captured on the game thread.
		PassengerTariff tariff;
		uint fare_aging_period = CARGO_AGING_TICKS;
		bool uses_fare_template = false, suppress_number = false;
		std::string fixed_number, dispatch_number;
	};

	struct Terminal {
		uint x, y, external_distance;
		CompanyID exclusive = CompanyID::Invalid();
		bool external;
	};

	StateTicks clock;
	StationID from, to;
	uint ticks_per_minute = 1;
	int64_t earliest = 0;
	int32_t reference_fare = -1;
	bool price_routes = false, limited = false, selling = false;
	size_t order_steps = 0, seat_sections = 0, link_edges = 0;
	std::map<StationID, std::vector<StationID>> links; ///< Unrestricted links in the existing passenger LinkGraph.
	std::map<StationID, Terminal> terminals;
	std::vector<PassengerTariff> tariffs;
	std::vector<Plan> plans;
	std::map<OrderListID, ExecutedPlan> executed_plans;
	std::vector<Carrier> carriers;
};

struct PassengerQueryGroup {
	std::vector<StationID> stations;
	std::vector<std::vector<VehicleID>> candidates; ///< Independent vehicle choices for each leg, not confirmed combinations.
	std::vector<PassengerQueryRoute> routes; ///< Complete, time-checked itineraries for this station sequence.
	std::vector<PassengerQueryLeg> timed_prefix{}; ///< Timed legs, optionally ending with a departure whose arrival is unknown.
};

struct PassengerQueryResult {
	StateTicks clock;
	uint ticks_per_minute = 1;
	bool selling = false, limited = false, failed = false;
	std::vector<PassengerQueryRoute> routes;
	std::vector<PassengerQueryGroup> groups{};
	bool work_limit = false, offer_limit = false;
	bool topology_complete = false, topology_reachable = false, topology_only = false;
	std::vector<StationID> link_path{}; ///< Station-by-station fallback when no service can be named.
};

struct PassengerQueryJob;

/** Game-thread only. No game objects or game-owned pointers escape the snapshot. */
PassengerQuerySnapshot CapturePassengerQuery(StationID from, StationID to, uint after_minutes);
std::shared_ptr<PassengerQueryJob> StartPassengerQuery(PassengerQuerySnapshot snapshot);
void CancelPassengerQuery(std::shared_ptr<PassengerQueryJob> &job);
std::optional<PassengerQueryResult> TakePassengerQueryResult(const std::shared_ptr<PassengerQueryJob> &job);
void StopPassengerQueries();

#endif /* PASSENGER_QUERY_H */
