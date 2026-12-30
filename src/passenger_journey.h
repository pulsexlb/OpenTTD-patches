/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file passenger_journey.h Forecast passenger train calls in simulation time. */
#ifndef PASSENGER_JOURNEY_H
#define PASSENGER_JOURNEY_H

#include "cargopacket.h"
#include "passenger_forecast.h"
#include "vehicle_type.h"
#include "order_type.h"
#include "station_type.h"
#include "cargo_type.h"
#include "3rdparty/robin_hood/robin_hood.h"
#include <vector>
#include <optional>
#include <map>
#include <memory>

/** Compare close, timed alternatives within the existing transfer and
 * arrival budgets. Waiting is already included in the arrival forecast. */
struct PassengerRouteCost {
	int64_t arrival;
	uint64_t distance;
	int64_t connection_risk;

	int64_t Score(int64_t minute, uint64_t reference) const;
};

struct PassengerJourney {
	VehicleID train = VehicleID::Invalid();
	StationID alight = StationID::Invalid();
	bool boarding_now = false;
	int64_t arrival = 0;
	int64_t alternative_arrival = -1;
	VehicleOrderID board_order = INVALID_VEH_ORDER_ID;
	uint8_t visit = 0;
	int32_t quoted_fare = -1;
	std::vector<uint32_t> quoted_shares;

	StationID bus_via = StationID::Invalid();
	OrderListID schedule = OrderListID::Invalid(); ///< Plan at the booked departure.
	uint32_t quoted_distance = 0;
	bool quoted_pending = false;
};

/** Available passenger places on each successive order-to-order section of a train. */
class PassengerSeatInventory {
		struct TrainSeats {
			std::vector<uint32_t> remaining;
			robin_hood::unordered_flat_map<uint64_t, uint> retained;
			OrderListID schedule = OrderListID::Invalid();
			VehicleOrderID cur_order = INVALID_VEH_ORDER_ID;
			bool loading = false;
			bool approaching = false;
			bool has_shortfall = false;
		};
		std::map<VehicleID, TrainSeats> trains;
		std::map<VehicleID, uint> capacities;
		uint64_t revision = 0; ///< Bumped whenever seats are taken or released.
		bool suppress_invalidation = false;
		TrainSeats &Get(VehicleID train);
	public:
		uint64_t Revision() const { return this->revision; }
		static PassengerSeatInventory &ForTick();
		static void ClearTick();
		static void InvalidateVehicle(VehicleID train);
		void SetSuppressInvalidation(bool suppress) { this->suppress_invalidation = suppress; }
		uint Capacity(const Vehicle &train);
		uint Room(VehicleID train, VehicleOrderID call, uint8_t visit, StationID alight);
		uint FirstFullSection(VehicleID train, uint start);
		uint SectionRoom(VehicleID train, uint start, uint end);
		uint FirstKnownFullSection(VehicleID train, uint start) const;
		void Use(VehicleID train, VehicleOrderID call, uint8_t visit, StationID alight, uint count, const CargoPacket *packet = nullptr);
		uint Retained(const CargoPacket &packet);
		/** Drop held seats the packet no longer covers after it lost cargo. */
		static void ReleaseRetained(CargoPacket &packet);
	bool Cancel(const CargoPacket &packet, bool station_sale);
	void ShortenReservation(CargoPacket &packet, StationID stop);
	CargoPacket *ExtendReservation(CargoPacket &packet, StationID stop, uint start, uint end);
};

struct PassengerRouteHint;

struct PassengerQueryLeg {
	VehicleID vehicle;
	StationID from, to;
	std::string number;
	int64_t departure, arrival;
	uint seats;
	bool bus;
	std::string last_number; ///< Number leaving the final intermediate stop.
	bool estimated_seats = false; ///< Seats mapped from a later timetable cycle, not captured directly.
	std::vector<StationID> via{}; ///< Stops passed between boarding and alighting, consecutive repeats removed.
};

struct PassengerQueryFareSegment {
	size_t carrier = 0;
	uint distance = 0;
	uint64_t travel_time = 0;
};

struct PassengerQueryRoute {
	std::vector<PassengerQueryLeg> legs;
	int32_t fare = -1;
	/** Carrier index, polyline distance, and travel time for each leg, priced on the game thread. */
	std::vector<PassengerQueryFareSegment> fare_segments{};
};

class PassengerServices {
	using Call = PassengerForecastCall;
	struct Service {
		VehicleID train;
		std::vector<Call> calls;
		bool priced = false;
	};
	static std::string PublicNumber(const Vehicle &vehicle, const Call &call);
	static Service ForecastService(const Vehicle *vehicle, CargoType cargo, bool isolated = false, uint max_circuits = 3);
	PassengerSeatInventory *inventory;
	struct BoardingCall {
		size_t service, call;
		mutable size_t next_visit = SIZE_MAX;
		size_t NextVisit(const std::vector<Call> &calls) const;
	};
	struct RouteDistances {
		uint64_t version = UINT64_MAX;
		robin_hood::unordered_flat_map<OrderListID, std::vector<uint64_t>> plans;
		uint64_t Between(const Call &board, const Call &end);
		void Clear() { this->version = UINT64_MAX; this->plans.clear(); }
	};
	static RouteDistances _route_distances;
	static RouteDistances _gui_route_distances;
	/** Isolated (GUI) callers get a private cache and never touch the simulation's. */
	static RouteDistances &GetRouteDistances(bool isolated = true) { return isolated ? _gui_route_distances : _route_distances; }
	struct Timetable {
		std::vector<Service> services;
		robin_hood::unordered_flat_map<uint32_t, size_t> service_by_vehicle;
		size_t stations = 0; ///< Stations the plan index covers.
		std::vector<bool> served; ///< A passenger plan calls at this station.
		std::vector<std::vector<BoardingCall>> boardings;
		std::vector<bool> expanded;
		std::vector<bool> indexed_stations;
		/** Departures were appended to this station since its list was last pruned. */
		std::vector<bool> station_stale;
		/** Monotone reach mask for this tick. Once a plan can serve a waiting
		 * destination it stays usable, so cached station lists never need to be
		 * discarded when another origin asks for a different mask. */
		std::vector<bool> reach_useful;
		/** Bumped when the mask widens; cached station lists key on it. */
		uint64_t mask_version = 0;
		/** Mask version each station list was built under. */
		std::vector<uint64_t> station_mask;
		bool isolated = false;
		explicit Timetable(bool isolated = false);
		const std::vector<BoardingCall> &At(StationID station);
	};
	static std::shared_ptr<Timetable> _tick_timetable;
	static uint64_t _tick_timetable_tick;
	std::shared_ptr<Timetable> timetable;
	struct RideSection {
		VehicleID train;
		uint start, end;
		size_t previous;
		const Call *board;
		const Call *end_call;
		bool priced; ///< Any leg of this itinerary has a custom tariff.
		uint64_t total_distance = UINT64_MAX; ///< Calculated only for competing routes with similar arrival times.
	};
	int32_t Quote(const RideSection &last, StationID origin, StationID destination, std::vector<uint32_t> *shares = nullptr, uint32_t *distance = nullptr, bool *pending = nullptr) const;
	int32_t ComputeQuote(const RideSection &last, StationID origin, StationID destination, std::vector<uint32_t> *shares, uint32_t *distance, bool *pending) const;
	/** A fare depends only on the itinerary and its endpoints, never on how many
	 * seats this sale has already sold, so it is resolved once per route. */
	struct FareQuote {
		int32_t fare = -1;
		uint32_t distance = UINT32_MAX;
		bool has_shares = false;
		bool pending = false;
		std::vector<uint32_t> shares;
	};
	mutable std::map<std::tuple<StationID, StationID, size_t>, FareQuote> fare_quotes;
	mutable std::vector<RideSection> ride_sections;
	uint64_t RouteLength(size_t route) const;
	struct Connection {
		VehicleID train = VehicleID::Invalid();
		StationID alight = StationID::Invalid();
		int64_t arrival = -1;
		const Call *board = nullptr;
		uint rides = 0;
		uint stops = 0;
		size_t route = 0;
		int64_t alternative_arrival = -1;
		int32_t quoted_fare = -1;
		size_t fastest_route = 0; ///< The arrival used to set this destination's time budget must also be feasible.
	};
	struct Destination {
		Connection selected;
		std::vector<Connection> nearby;
		int64_t close_limit = -1;
		std::pair<VehicleID, StationID> fastest_leg;
		int64_t fastest_arrival = -1, other_arrival = -1;
	};
	/** A station sale shares the longer itineraries across all waiting destinations. */
	struct ConnectionSet {
		robin_hood::unordered_flat_map<uint16_t, Destination> destinations;
		/** Resolved answers per (destination, held); an empty optional records "no journey". */
		robin_hood::unordered_flat_map<uint32_t, std::optional<Connection>> resolved;
	};
	mutable std::map<std::pair<StationID, bool>, ConnectionSet> connections;
	/** Single-ride connections enumerated by the full search for one origin.
	 * An interchange probe only asks whether a first leg exists, which the
	 * full search has already answered for every station it reached. */
	using OneRide = robin_hood::unordered_flat_map<StationID, Connection>;
	mutable std::map<StationID, OneRide> one_ride;
	/** Seat revision each connection cache was validated against. */
	mutable std::map<std::pair<StationID, bool>, uint64_t> connection_revision;
	/** First section known to have no room left, per train. A full section only
	 * vetoes the itinerary that hit it, so the rebuilt search skips just this
	 * stretch instead of rediscovering it. */
	mutable robin_hood::unordered_flat_map<VehicleID, uint> banned_sections;
	mutable std::map<std::pair<StationID, StationID>, Connection> prepaid_alternatives;
	mutable std::map<std::pair<StationID, StationID>, std::vector<Connection>> fare_offers;
	enum class Demand : uint8_t { None, Prepaid, NeedsQuote };
	mutable std::map<StationID, std::vector<Demand>> waiting_destinations;
	struct Query {
		int64_t earliest;
		std::vector<size_t> routes;
	};
	const Connection *FindConnection(StationID from, StationID to, bool interchange_only, bool held = false, Query *query = nullptr) const;
	bool isolated = false;
public:
	explicit PassengerServices(PassengerSeatInventory *inventory = nullptr, bool isolated = false);
	PassengerServices(PassengerSeatInventory &inventory, const PassengerServices &forecast) : inventory(&inventory), timetable(forecast.timetable), isolated(forecast.isolated) {}
	static void ClearTickTimetable(bool clear_misses = true); ///< Drop the per-tick forecast snapshot after an order/timetable edit.
	/** Drop the cached plans and route lengths that read one order list's measured timings. */
	static void InvalidateOrderListTimings(OrderListID schedule);
	static bool IsRouteDistanceCached(OrderListID schedule, bool isolated = false);
	static void PrimeRouteDistancesForTest(OrderListID schedule, bool isolated = false);
	/** Drop every cached route and forecast after the order/destination topology changed. */
	static void InvalidateStructure();
	static std::optional<int64_t> DepartureDelay(const Vehicle *train, StationID station, VehicleOrderID order, uint8_t visit);
	bool SelectedRouteIsFull(StationID from, StationID to, bool interchange, PassengerSeatInventory &seats, bool held = false) const;
	void ClearConnections() const { this->connections.clear(); this->prepaid_alternatives.clear(); this->fare_offers.clear(); this->fare_quotes.clear(); this->ride_sections.clear(); this->one_ride.clear(); this->connection_revision.clear(); }

	bool Serves(StationID station) const { return station.base() < this->timetable->stations && this->timetable->served[station.base()]; }
	bool HasItinerary(StationID from, StationID to) const { return this->Serves(to) && this->FindConnection(from, to, false, true) != nullptr; }
	PassengerJourney Choose(StationID from, StationID to, std::string *service_number = nullptr, bool interchange_only = false, PassengerRouteHint *hint = nullptr, bool held = false) const;
	class ReplayCache {
		std::map<std::pair<VehicleID, VehicleOrderID>, bool> shared_departures;
		std::map<VehicleID, Service> services;
		bool isolated = true;
		bool CanSellSharedDeparture(const Vehicle &vehicle, const Call &board);
		const Service &GetService(const Vehicle &v, bool refresh = false);
	public:
		explicit ReplayCache(bool isolated = true) : isolated(isolated) {}
		const std::vector<Call> &Calls(const Vehicle &v, bool refresh) { return this->GetService(v, refresh).calls; }
		std::string_view BookedNumber(const PassengerTicket &ticket, StationID station);
		PassengerJourney Choose(const PassengerRouteHint &hint, StationID from, PassengerSeatInventory &seats, std::string &number, bool station_sale, bool held = false);
	};
};

/** A private, lazy snapshot for one station loading pass, shared by all its coaches. */
struct PassengerBoarding {
	StationID station;
	PassengerSeatInventory &inventory;
	PassengerServices::ReplayCache replays;
	std::optional<PassengerServices> services;
	std::optional<PassengerServices> limited;
	std::map<StationID, PassengerTicket> tickets;
	std::map<StationID, PassengerTicket> interchange_tickets;
	std::map<StationID, PassengerTicket> prepaid_tickets;
	/** For each passenger origin, the first rail leg on an unrestricted flow path to each destination. */
	std::map<StationID, robin_hood::unordered_flat_map<StationID, StationID>> interchange_by_origin;
	std::vector<StationID> onward_hops;
	/** Forecast indices only, scoped to this station's single sale pass.
	 * Never store seat availability, prices or a group's final choice here. */
	using FeederKey = std::tuple<VehicleID, VehicleOrderID, uint8_t, StationID, StationID, bool>;
	std::map<FeederKey, std::vector<size_t>> feeder_stops;
	struct LaterStop { StationID station; uint offset; bool deliver; };
	std::map<std::tuple<VehicleID, VehicleOrderID, StationID>, std::vector<LaterStop>> later_stops;
	struct OnwardSearch {
		std::vector<uint16_t> distance;
		std::vector<uint16_t> queue;
		size_t cursor = 0;
	};
	std::map<StationID, OnwardSearch> onward_distances;
	uint OnwardDistance(StationID from, StationID to, uint max_hops);
	LaterStop BetterInterchange(const PassengerTicket &ticket, StationID destination, uint &start);
	StationID EarlierInterchange(const PassengerTicket &ticket, StationID origin, StationID destination, uint count);
	PassengerTicket extended_ticket;
	const PassengerTicket &FallbackTicket(StationID stop, StationID destination);
	robin_hood::unordered_flat_map<uint64_t, bool> valid_rides;
	/** Only set while loading consecutive coaches with the same next stops.
	 * The vehicle loading loop owns and invalidates this position. */
	std::optional<StationCargoList::Iterator> *load_cursor = nullptr;
	/** One boarding pass may inspect the same packet for several coaches. Skip
	 * the repeat while the ticket and the seat inventory are unchanged. */
	robin_hood::unordered_flat_map<uint64_t, uint64_t> checked_noop;
	bool IsTicketValid(const PassengerTicket &ticket, StationID destination);
	void InvalidateSeatChoices(bool reopened = false);
	const PassengerTicket &TicketFor(StationID stop, bool interchange, bool held = false);
	const PassengerTicket &NextLeg(const CargoPacket &packet);
	StationID FindInterchange(StationID origin, StationID destination);
	StationID FindOnwardHop(StationID destination);
	bool station_sale = false;
	/** Background sales may stop after a fixed number of groups to bound the
	 * per-tick cost. A sale requested by arrivals is never sliced: every group it
	 * covers has to be priced before the next service calls. */
	bool sliced = false;
	explicit PassengerBoarding(StationID station, bool station_sale = false) : station(station), inventory(PassengerSeatInventory::ForTick()), replays(false), station_sale(station_sale) {}
	CargoPacket *CheckTicket(CargoPacket &packet, bool review_only = false);
	/** A recent sale of this platform found nothing to sell towards the destination. */
	bool RecentSaleMiss(StationID stop, bool held = false) const;
};

void SellWaitingPassengerTickets(Station &station, bool background = true);
/** Sells every platform whose waiting list changed, before vehicles load. */
void SellRequestedPassengerTickets();
Station *NextPassengerSale();
void RefreshEditedDepartureTickets(OrderListID schedule, VehicleOrderID call, const Order &order);
void FollowPassengerSchedule(VehicleID previous, const Train *successor);
bool IsPassengerTerminal(const Station &station);
uint PassengerFareDistance(const Station &from, const Station &to);
uint PassengerFareAgingPeriod(const Vehicle *v);
struct PassengerBookedLeg {
	uint32_t distance = 0;
	uint64_t travel_time = 0; ///< Sum of travel_time (excluding wait_time); 0 if not all steps measured.
	bool timetabled = false;  ///< Every movement step along this leg has an explicit timetabled travel_time > 0.
	bool measured = false;    ///< Every movement step along this leg has travel_time > 0.
};

std::optional<PassengerBookedLeg> PassengerBookedLegInfo(const Vehicle &v, VehicleOrderID call, StationID from, StationID to);
std::optional<uint32_t> PassengerBookedDistance(const Vehicle &v, VehicleOrderID call, StationID from, StationID to);
std::optional<Money> EstimatePassengerLegFare(const Vehicle &train, VehicleOrderID call, const Station &from, const Station &to);
bool IsPassengerBoardingAt(const Vehicle &vehicle, StationID station);
bool PassengerLoadingOpen(const Vehicle &vehicle);
void RequestOnwardPassengerSale(Station &station);
void ReleaseMissedPassengerTickets(const Vehicle &train, StationID station);
void CancelSkippedPassengerCalls(const Vehicle &train, VehicleOrderID next, bool skip_current = false);
bool CanBoardPassengerBus(const Vehicle &vehicle, const PassengerTicket &plan, CargoType cargo, bool final_stop);
bool CanContinuePassengerLeg(const Vehicle &vehicle, StationID alight, CargoType cargo);
#endif
