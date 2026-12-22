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
#include "passenger_forecast.h"
#include "passenger_journey.h"

struct PassengerQuerySnapshot {
	/* One plan/order/carrier representation for every passenger forecast. */
	using Action = PassengerForecastStep::Action;
	using Step = PassengerForecastStep;
	using Plan = PassengerForecastPlan;
	using ExecutedPlan = PassengerForecastExecutedPlan;
	using Carrier = PassengerForecastCarrier;

	PassengerForecastContext Context() const { return {this->clock, this->limited, &this->plans, &this->executed_plans}; }

	struct Terminal {
		uint x, y, external_distance;
		CompanyID exclusive = CompanyID::Invalid();
		bool external;
	};

	StateTicks clock;
	StationID from, to;
	uint ticks_per_minute = 1;
	uint reference_ticks = PassengerTariff::REFERENCE_TICKS_PER_TILE;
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
std::shared_ptr<PassengerQueryJob> StartPassengerQuery(PassengerQuerySnapshot snapshot, int64_t departure_end = INT64_MAX, int64_t horizon = INT64_MAX);
void CancelPassengerQuery(std::shared_ptr<PassengerQueryJob> &job);
std::optional<PassengerQueryResult> TakePassengerQueryResult(const std::shared_ptr<PassengerQueryJob> &job);
void StopPassengerQueries();

#endif /* PASSENGER_QUERY_H */
