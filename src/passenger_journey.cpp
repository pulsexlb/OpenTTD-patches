/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file passenger_journey.cpp Rail journey forecasts for passengers with a known destination. */
#include "stdafx.h"
#include "passenger_journey.h"
#include "cargopacket_fare.h"
#include "train.h"
#include "underground_rail.h"
#include "rail_platform_geometry.h"
#include "roadveh.h"
#include "station_base.h"
#include "linkgraph/linkgraph.h"
#include "town.h"
#include "company_base.h"
#include "external_city.h"
#include "depot_base.h"
#include "economy_func.h"
#include "cargotype.h"
#include "timetable.h"
#include "date_func.h"
#include "settings_type.h"
#include "window_func.h"
#include "order_func.h"
#include "core/backup_type.hpp"
#include "passenger_forecast.h"
#include "passenger_query.h"
#include <cstdio>
#include <map>
#include <set>
#include "safeguards.h"

static constexpr uint PASSENGER_BOARDING_CIRCUITS = 2;

static bool PassengerDepotStopsVehicle(const Vehicle &v)
{
	return v.type == VehicleType::Aircraft || v.type == VehicleType::Ship ||
			(v.type == VehicleType::Train && _settings_game.vehicle.train_no_depot_temporary_stop);
}

#if defined(__SIZEOF_INT128__)
using FareWide = unsigned __int128;
#else
/**
 * Software stand-in for the 128 bit unsigned integer MSVC lacks. Only the
 * arithmetic the fare formulas need is provided.
 */
struct FareWideSoftware {
	uint64_t lo = 0; ///< Least significant 64 bits.
	uint64_t hi = 0; ///< Most significant 64 bits.

	constexpr FareWideSoftware(uint64_t value = 0) : lo(value) {} // NOLINT: implicit conversion is intended, so that literals can be used.
	constexpr FareWideSoftware(uint64_t lo, uint64_t hi) : lo(lo), hi(hi) {}

	constexpr explicit operator uint64_t() const { return this->lo; }

	constexpr FareWideSoftware operator+(const FareWideSoftware &other) const
	{
		const uint64_t lo = this->lo + other.lo;
		return FareWideSoftware{lo, this->hi + other.hi + (lo < this->lo)};
	}

	constexpr FareWideSoftware operator-(const FareWideSoftware &other) const
	{
		const uint64_t lo = this->lo - other.lo;
		return FareWideSoftware{lo, this->hi - other.hi - (lo > this->lo)};
	}

	constexpr FareWideSoftware operator*(const FareWideSoftware &other) const
	{
		const uint64_t al = uint32_t(this->lo), ah = this->lo >> 32;
		const uint64_t bl = uint32_t(other.lo), bh = other.lo >> 32;
		const uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
		const uint64_t mid = lh + (ll >> 32);
		const uint64_t upper = (mid & 0xFFFFFFFFU) + hl;
		const uint64_t lo = (upper << 32) | (ll & 0xFFFFFFFFU);
		const uint64_t hi = hh + (mid >> 32) + (upper >> 32) + this->hi * other.lo + this->lo * other.hi;
		return FareWideSoftware{lo, hi};
	}

	constexpr FareWideSoftware operator/(const FareWideSoftware &other) const
	{
		/* Long division, one bit at a time, so that it also works for divisors of more than 64 bits. */
		FareWideSoftware remainder{0, 0}, quotient{0, 0};
		for (int bit = 127; bit >= 0; bit--) {
			remainder = FareWideSoftware{remainder.lo << 1, (remainder.hi << 1) | (remainder.lo >> 63)};
			if (bit >= 64 ? (this->hi >> (bit - 64)) & 1 : (this->lo >> bit) & 1) remainder.lo |= 1;
			if (remainder < other) continue;
			remainder = remainder - other;
			if (bit >= 64) {
				quotient.hi |= uint64_t(1) << (bit - 64);
			} else {
				quotient.lo |= uint64_t(1) << bit;
			}
		}
		return quotient;
	}

	constexpr bool operator<(const FareWideSoftware &other) const
	{
		return this->hi < other.hi || (this->hi == other.hi && this->lo < other.lo);
	}

	constexpr bool operator>(const FareWideSoftware &other) const { return other < *this; }
};

using FareWide = FareWideSoftware;
#endif

uint PassengerFareDistance(const Station &from, const Station &to)
{
	uint external1 = 0, external2 = 0;
	if (from.IsExternalMarket()) {
		const auto *city = ExternalCity::GetIfValid(ExternalCityID{from.external_city});
		if (city != nullptr) external1 = city->distance_tiles;
	}
	if (to.IsExternalMarket()) {
		const auto *city = ExternalCity::GetIfValid(ExternalCityID{to.external_city});
		if (city != nullptr) external2 = city->distance_tiles;
	}
	return PassengerFareDistanceXY(TileX(from.xy), TileY(from.xy), TileX(to.xy), TileY(to.xy), external1, external2);
}

/** How many ticks a unit of cargo carried by this vehicle takes to age. */
uint PassengerFareAgingPeriod(const Vehicle *v)
{
	const Engine *e = v != nullptr ? Engine::GetIfValid(v->engine_type) : nullptr;
	const uint period = e != nullptr ? e->info.cargo_age_period : 0;
	return period != 0 ? period : CARGO_AGING_TICKS;
}

/**
 * Fare for one passenger over a distance, in hundredths of the base currency.
 *
 * The tariff is one per-tile rate, decayed with the carrying wagon's cargo
 * aging period: a vehicle that lets its cargo age faster loses more of the fare
 * over a long journey. Operators that want a premium service set a higher rate
 * on that schedule instead of relying on a speed multiplier.
 */
static uint64_t FareWideIsqrt(const FareWide &value)
{
	uint64_t lo = 0, hi = UINT64_MAX;
	while (lo < hi) {
		const uint64_t mid = lo + ((hi - lo) >> 1) + 1;
		if (FareWide(mid) * FareWide(mid) > value) hi = mid - 1;
		else lo = mid;
	}
	return lo;
}

uint PassengerFareReferenceTicks()
{
	return std::max<uint>(1, _settings_game.linkgraph.fare_reference_ticks);
}

uint64_t PassengerTariff::Price(uint distance, uint aging_period, const PassengerTariff &company, const PassengerTariff *schedule) const
{
	return this->Price(distance, uint64_t(distance) * PassengerFareReferenceTicks(), aging_period, company, schedule);
}

uint64_t PassengerTariff::Price(uint distance, uint64_t travel_time, uint aging_period, const PassengerTariff &company, const PassengerTariff *schedule) const
{
	const uint per_tile = this->Get(PerTile, company, schedule);
	if (per_tile == 0 || distance == 0) return 0;
	const uint64_t time = std::max<uint64_t>(1, travel_time);
	const uint64_t period = std::max(1U, aging_period);
	const uint64_t ref_ticks = PassengerFareReferenceTicks();

	const uint decay_dist = _settings_game.linkgraph.fare_decay_distance;
	const uint decay_rate = std::min<uint>(100, _settings_game.linkgraph.fare_decay_rate);
	const uint64_t eff_distance_x100 = (decay_dist > 0 && decay_rate > 0 && distance > decay_dist) ?
			uint64_t(decay_dist) * 100ULL + uint64_t(distance - decay_dist) * (100U - decay_rate) :
			uint64_t(distance) * 100ULL;

	FareWide num, den;
	if (_settings_game.linkgraph.fare_speed_mode == PassengerFareSpeedMode::Linear) {
		num = FareWide(per_tile) * _economy.inflation_payment * eff_distance_x100 * distance * ref_ticks * period;
		den = FareWide(65536ULL) * 100ULL * time * CARGO_AGING_TICKS;
	} else {
		/* Q16.16 fixed-point square root of (distance * ref_ticks / time) for deterministic multiplayer. */
		const FareWide ratio_q32 = (FareWide(distance) * ref_ticks * (1ULL << 32)) / time;
		const uint64_t speed_q16 = FareWideIsqrt(ratio_q32);
		num = FareWide(per_tile) * _economy.inflation_payment * eff_distance_x100 * speed_q16 * period;
		den = FareWide(65536ULL) * 100ULL * 65536ULL * CARGO_AGING_TICKS;
	}
	const FareWide cents = (num + den / 2) / den;
	constexpr FareWide MAX_CENTS = FareWide(INT32_MAX) * 100U;
	return static_cast<uint64_t>(std::min(cents, MAX_CENTS));
}

int32_t ApplyPassengerFareLatePenalty(int32_t locked_fare, int64_t late_ticks, uint aging_period)
{
	const uint factor = _settings_game.linkgraph.fare_late_factor;
	if (locked_fare <= 0 || late_ticks <= 0 || factor == 0) return locked_fare;
	const uint64_t period = std::max(1U, aging_period);
	const uint64_t rate = _settings_game.economy.cargo_aging_rate;
	const FareWide late_periods = (FareWide(late_ticks) * factor * rate) / (FareWide(period) * 100U);
	int periods1 = 0;
	int periods2 = 24;
	if (const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS); pax != INVALID_CARGO) {
		if (const CargoSpec *cs = CargoSpec::Get(pax); cs->IsValid()) {
			periods1 = cs->transit_periods[0];
			periods2 = cs->transit_periods[1];
		}
	}
	const FareWide over1 = late_periods > static_cast<uint64_t>(periods1) ? late_periods - static_cast<uint64_t>(periods1) : FareWide(0);
	const FareWide over2 = over1 > static_cast<uint64_t>(periods2) ? over1 - static_cast<uint64_t>(periods2) : FareWide(0);
	const FareWide deduction = (FareWide(locked_fare) * (over1 + over2)) / 255U;
	/* The capped deduction is at most 2^33, so the remainder fits in 64 bits. */
	constexpr uint64_t MAX_DEDUCTION = uint64_t(INT32_MAX) * 2U;
	const uint64_t deducted = static_cast<uint64_t>(std::min(deduction, FareWide(MAX_DEDUCTION)));
	const int64_t net = int64_t(locked_fare) - int64_t(deducted);
	return static_cast<int32_t>(std::clamp<int64_t>(net, INT32_MIN, INT32_MAX));
}

static int32_t ReferenceFare(uint distance, const PassengerTariff &company = {}, uint aging_period = CARGO_AGING_TICKS)
{
	return ClampTo<int32_t>((PassengerTariff{}.Price(distance, aging_period, company) + 50) / 100);
}

/** Price each leg independently by polyline distance and scheduled (or estimated) travel time. */
struct ItineraryFare {
	uint64_t total = 0;
	bool pending = false;
	std::vector<std::pair<uint32_t, uint32_t>> weights;

	void AddLeg(const Vehicle &v, OrderListID schedule, StationID stop, uint length, uint64_t travel_time, bool timetabled, bool breakdown)
	{
		const OrderList *order_list = OrderList::GetIfValid(schedule);
		const Company *company = Company::GetIfValid(v.owner);
		if (company == nullptr) return;
		const auto *plan = order_list != nullptr ? &order_list->passenger_tariff : nullptr;
		const uint aging = PassengerFareAgingPeriod(&v);
		const uint64_t cents = company->QuotePassengerFare(length, travel_time, aging, v.passenger_tariff, plan);
		const uint32_t share = ClampTo<uint32_t>((cents + 50) / 100);
		this->total += share;
		if (!timetabled) this->pending = true;
		if (breakdown) this->weights.emplace_back(stop.base() | (timetabled ? 0U : FARE_LEG_PENDING), share);
	}

	int32_t Finish(std::vector<uint32_t> *shares, bool *is_pending = nullptr) const
	{
		if (is_pending != nullptr) *is_pending = this->pending;
		const auto clamped = ClampTo<int32_t>(this->total);
		if (shares != nullptr) {
			shares->reserve(shares->size() + this->weights.size() * 2);
			for (auto [key, share] : this->weights) {
				shares->insert(shares->end(), {key, share});
			}
		}
		return clamped;
	}
};

int32_t PassengerServices::Quote(const RideSection &last, StationID origin, StationID destination, std::vector<uint32_t> *shares, uint32_t *distance, bool *pending) const
{
	/* The same itinerary is quoted again for every waiting group that ends on
	 * it, and again when the ticket is written. The answer cannot change while
	 * the connection cache lives, so walk the legs only once. */
	const size_t route = static_cast<size_t>(&last - this->ride_sections.data()) + 1;
	auto key = std::make_tuple(origin, destination, route);
	auto found = this->fare_quotes.find(key);
	if (found == this->fare_quotes.end()) {
		FareQuote quote;
		quote.fare = this->ComputeQuote(last, origin, destination, shares != nullptr ? &quote.shares : nullptr, &quote.distance, &quote.pending);
		quote.has_shares = shares != nullptr;
		found = this->fare_quotes.emplace(key, std::move(quote)).first;
	} else if (shares != nullptr && !found->second.has_shares) {
		/* An offer pass recorded the fare without the per-stop shares. */
		FareQuote &quote = found->second;
		quote.fare = this->ComputeQuote(last, origin, destination, &quote.shares, &quote.distance, &quote.pending);
		quote.has_shares = true;
	}
	const FareQuote &quote = found->second;
	if (distance != nullptr && quote.distance != UINT32_MAX) *distance = quote.distance;
	if (pending != nullptr) *pending = quote.pending;
	if (shares != nullptr) *shares = quote.shares;
	return quote.fare;
}

int32_t PassengerServices::ComputeQuote(const RideSection &last, StationID, StationID, std::vector<uint32_t> *shares, uint32_t *distance, bool *pending) const
{
	auto previous = [&](const RideSection *r) { return r->previous ? &this->ride_sections[r->previous - 1] : nullptr; };
	uint64_t total_dist = 0;
	ItineraryFare fare{};
	for (auto leg = &last; leg != nullptr; leg = previous(leg)) {
		const uint64_t length_u64 = PassengerServices::GetRouteDistances(this->isolated).Between(*leg->board, *leg->end_call);
		if (length_u64 > UINT32_MAX - total_dist) return -1;
		total_dist += length_u64;
		const uint length = static_cast<uint>(length_u64);
		const bool timetabled = leg->end_call->untimed_travel_steps == leg->board->untimed_travel_steps &&
				leg->end_call->travel_time_cum > leg->board->travel_time_cum;
		const bool measured = leg->end_call->unmeasured_travel_steps == leg->board->unmeasured_travel_steps &&
				leg->end_call->travel_time_cum > leg->board->travel_time_cum;
		const uint64_t travel_time = measured ? static_cast<uint64_t>(leg->end_call->travel_time_cum - leg->board->travel_time_cum) :
				uint64_t(length) * PassengerFareReferenceTicks();
		fare.AddLeg(*Vehicle::Get(leg->train), leg->board->schedule, leg->end_call->station, length, travel_time, timetabled, shares != nullptr);
	}
	if (distance != nullptr) *distance = static_cast<uint32_t>(total_dist);
	if (shares != nullptr) std::ranges::reverse(fare.weights);
	return fare.Finish(shares, pending);
}

/** Resolve the passenger terminal of an order. Depot and station IDs use different pools. */
StationID PassengerStop(const Order &order)
{
	if (order.IsType(OT_GOTO_STATION) && !order.IsExternalFlightOrder()) {
		if (order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) return StationID::Invalid();
		return order.GetDestination().ToStationID();
	}
	return GetExternalOrderStation(&order);
}

bool IsPassengerAdministrativeOrder(const Order &order)
{
	return order.IsSlotCounterOrder() || order.IsType(OT_DUMMY) || order.IsType(OT_LABEL);
}

bool IsPassengerTerminal(const Station &station)
{
	/* Rail, bus, air and water stops all sell reserved seats now. A station may
	 * combine several facilities, so any one of them qualifies. */
	return station.external_city != UINT16_MAX || station.facilities.Any({StationFacility::Train, StationFacility::BusStop,
			StationFacility::Airport, StationFacility::Dock});
}

/** Prefix distance is built in the existing forecast pass. Pricing a ride never walks the track network. */
struct RouteMileage {
	TileIndex previous = INVALID_TILE;
	uint64_t tiles = 0;

	void Arrive(const Order &order)
	{
		if (order.IsExternalTripOrder()) {
			const auto *city = ExternalCity::GetIfValid(GetExternalOrderCity(order));
			if (order.IsExternalFlightOrder()) {
				if (city && previous != INVALID_TILE) {
					const TileIndex radar = GetExternalFlightBoundary(city->index, previous);
					if (radar != INVALID_TILE) tiles += DistanceManhattan(previous, radar) + city->distance_tiles;
					previous = radar;
				}
				return;
			}
			const auto *depot = Depot::GetIfValid(order.GetDestination().ToDepotID());
			if (city && depot && previous != INVALID_TILE) tiles += DistanceManhattan(previous, depot->xy) + city->distance_tiles;
			const auto *back = Depot::GetIfValid(order.GetExternalReturnDepot());
			previous = back ? back->xy : depot ? depot->xy : INVALID_TILE;
		} else if (order.IsType(OT_GOTO_STATION) || order.IsType(OT_GOTO_WAYPOINT)) {
			if (const auto *at = BaseStation::GetIfValid(order.GetDestination().ToStationID())) {
				if (previous != INVALID_TILE) tiles += DistanceManhattan(previous, at->xy);
				previous = at->xy;
			}
		}
	}

	void Depart(const Order &order)
	{
		if (order.IsExternalTripOrder()) {
			if (const auto *city = ExternalCity::GetIfValid(GetExternalOrderCity(order))) tiles += city->distance_tiles;
		}
	}
};

/** Lazily build the mileage at each order once per shared plan and sale.
 * The final entry completes the trip back to order zero for rides spanning the cycle. */
PassengerServices::RouteDistances PassengerServices::_route_distances;
PassengerServices::RouteDistances PassengerServices::_gui_route_distances;

uint64_t PassengerServices::RouteDistances::Between(const Call &board, const Call &end)
{
	const uint64_t current_version = PassengerStructureVersion();
	if (this->version != current_version) {
		this->version = current_version;
		this->plans.clear();
	}
	auto [it, fresh] = this->plans.try_emplace(board.schedule);
	auto &prefix = it->second;
	if (fresh) {
		const OrderList *order_list = OrderList::GetIfValid(board.schedule);
		if (order_list == nullptr) return 0;
		const auto &orders = order_list->GetOrderVector();
		prefix.reserve(orders.size() + 1);
		RouteMileage route;
		/* Start at the last location, even when non-geographical orders straddle the boundary. */
		for (auto rev = orders.rbegin(); rev != orders.rend() && route.previous == INVALID_TILE; ++rev) {
			route.Arrive(*rev);
			route.Depart(*rev);
		}
		route.tiles = 0;
		for (const Order &order : orders) {
			route.Arrive(order);
			prefix.push_back(route.tiles);
			route.Depart(order);
		}
		prefix.push_back(route.tiles);
	}
	if (end.order >= prefix.size() || board.order >= prefix.size()) return 0;
	const uint64_t wrap = end.order < board.order ? prefix.back() : 0;
	return wrap + prefix[end.order] - prefix[board.order];
}

std::optional<PassengerBookedLeg> PassengerBookedLegInfo(const Vehicle &v, VehicleOrderID call, StationID from, StationID to)
{
	if (call >= v.GetNumOrders() || PassengerStop(*v.GetOrder(call)) != from) return {};
	RouteMileage route;
	if (v.GetOrder(call)->IsExternalFlightOrder()) {
		/* A returning flight uses the gateway at which it left the map. */
		if (!v.IsInExternalTrip() || v.external_entry_tile == INVALID_TILE) return {};
		route.previous = v.external_entry_tile;
	}
	uint64_t travel_time = 0;
	bool timetabled = true;
	bool measured = true;
	for (uint i = 0; i < v.GetNumOrders(); ++i) {
		const auto &order = *v.GetOrder((call + i) % v.GetNumOrders());
		if (order.IsType(OT_CONDITIONAL)) break;
		if (i != 0 || !order.IsExternalFlightOrder()) route.Arrive(order);
		if (i != 0 && (order.IsType(OT_GOTO_STATION) || order.IsType(OT_GOTO_WAYPOINT) || order.IsExternalTripOrder() || order.IsType(OT_GOTO_DEPOT))) {
			const uint step_travel = order.GetTravelTime();
			if (!order.IsTravelTimetabled() || step_travel == 0) timetabled = false;
			if (step_travel == 0) measured = false;
			else travel_time += step_travel;
		}
		if (i && PassengerStop(order) == to) {
			PassengerBookedLeg info;
			info.distance = ClampTo<uint32_t>(route.tiles);
			info.measured = measured && travel_time > 0;
			info.timetabled = timetabled && travel_time > 0;
			info.travel_time = info.measured ? travel_time : 0;
			return info;
		}
		if (i && PassengerStop(order) == from) break;
		route.Depart(order);
	}
	return {};
}

std::optional<uint32_t> PassengerBookedDistance(const Vehicle &v, VehicleOrderID call, StationID from, StationID to)
{
	if (const auto info = PassengerBookedLegInfo(v, call, from, to)) return info->distance;
	return {};
}

/** Vehicles the ticket system sells seats on. Trains, aircraft and ships run one
 * primary unit; buses qualify by their subtype. Trucks carry no passengers, so
 * their order plans never produce a bookable departure. */
static bool IsPassengerCarrier(const Vehicle &v)
{
	if (!v.IsPrimaryVehicle() || v.orders == nullptr) return false;
	switch (v.type) {
		case VehicleType::Train:
		case VehicleType::Aircraft:
		case VehicleType::Ship:
			return true;
		case VehicleType::Road:
			return RoadVehicle::From(&v)->IsBus();
		default:
			return false;
	}
}

/** Quote one booked rail leg. External markets use the booked gateway, since their map label is only an anchor. */
std::optional<Money> EstimatePassengerLegFare(const Vehicle &train, VehicleOrderID call, const Station &from, const Station &to)
{
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	const uint orders = train.GetNumOrders();
	if (cargo == INVALID_CARGO || call >= orders || PassengerStop(*train.GetOrder(call)) != from.index) return std::nullopt;
	uint external_distance = 0;
	auto endpoint = [&](const Station &station, const Order &order, bool returning) -> TileIndex {
		if (!station.IsExternalMarket()) return station.xy;
		const ExternalCity *city = ExternalCity::GetIfValid(GetExternalOrderCity(order));
		if (city == nullptr || city->market_station != station.index) return INVALID_TILE;
		DepotID portal = order.GetDestination().ToDepotID();
		if (returning && order.GetExternalReturnDepot() != DepotID::Invalid()) portal = order.GetExternalReturnDepot();
		const Depot *depot = Depot::GetIfValid(portal);
		if (depot == nullptr || GetExternalCityForEntrance(depot->xy) != city->index) return INVALID_TILE;
		external_distance += city->distance_tiles;
		return depot->xy;
	};
	const TileIndex start = endpoint(from, *train.GetOrder(call), true);
	TileIndex end = to.xy;
	if (to.IsExternalMarket()) {
		end = INVALID_TILE;
		for (uint i = 1; i <= orders; ++i) {
			const Order *order = train.GetOrder((call + i) % orders);
			if (PassengerStop(*order) != to.index || order->GetCargoUnloadType(cargo) == OrderUnloadType::NoUnload) continue;
			end = endpoint(to, *order, false);
			break;
		}
	}
	if (_settings_game.linkgraph.passenger_through_fares) {
		const auto leg = PassengerBookedLegInfo(train, call, from.index, to.index);
		if (!leg) return {};
		const uint64_t travel_time = leg->measured ? leg->travel_time : uint64_t(leg->distance) * PassengerFareReferenceTicks();
		const uint64_t cents = Company::Get(train.owner)->QuotePassengerFare(leg->distance, travel_time, PassengerFareAgingPeriod(&train), train.passenger_tariff, &train.orders->passenger_tariff);
		return Money(ClampTo<int32_t>((cents + 50) / 100));
	}
	if (start == INVALID_TILE || end == INVALID_TILE) return std::nullopt;
	const uint distance = DistanceManhattan(start, end) + external_distance;
	/* Fixed reference pace (16 simulation ticks per tile), independent of timetable, number and traction. */
	const uint periods = distance * 16 / std::max(1U, PassengerFareAgingPeriod(&train));
	return GetTransportedGoodsIncome(1, distance, ClampTo<uint16_t>(periods), cargo);
}

bool IsPassengerBoardingAt(const Vehicle &v, StationID station)
{
	if (v.IsInExternalTrip()) {
		const ExternalCity *city = ExternalCity::GetIfValid(v.external_trip_city);
		return city && city->market_station == station && v.GetExternalTripPhase() == ExternalTripPhase::Stopped;
	}
	return v.current_order.IsAnyLoadingType() && v.last_station_visited == station;
}

/** The loading loop can finish one empty round while the timetable still
 * requires the train to stand. Sell this call only if another native loading
 * round can actually take place before its scheduled departure. */
bool PassengerLoadingOpen(const Vehicle &v)
{
	if (v.IsInExternalTrip()) return v.GetExternalTripPhase() == ExternalTripPhase::Stopped;
	if (v.type == VehicleType::Aircraft || v.type == VehicleType::Ship) {
		/* No platform tile to inspect, so the order state carries the answer: the
		 * stop is sellable while the vehicle is still loading there and another
		 * native loading round fits before the timetabled departure. */
		if (v.vehicle_flags.Test(VehicleFlag::StopLoading)) return false;
		if (!v.vehicle_flags.Test(VehicleFlag::LoadingFinished)) return true;
		return v.current_order.IsType(OT_LOADING) &&
				v.current_order.GetLeaveType() != OLT_LEAVE_EARLY &&
				int64_t(v.current_order_time) + v.load_unload_ticks < int64_t(v.current_order.GetTimetabledWait()) - v.lateness_counter;
	}
	if (v.type != VehicleType::Train) return !v.vehicle_flags.Test(VehicleFlag::LoadingFinished);
	if (v.vehicle_flags.Test(VehicleFlag::StopLoading)) return false;
	if (!v.vehicle_flags.Test(VehicleFlag::LoadingFinished)) return true;
	const TileIndex tile = Train::From(&v)->GetStationLoadingVehicle()->tile;
	const Train *loading = Train::From(&v)->GetStationLoadingVehicle();
	const Station *deck = loading->track == TRACK_BIT_WORMHOLE ? GetBridgePlatform(TileVirtXY(loading->x_pos, loading->y_pos)) : nullptr;
	const auto buried = GetTrainBuriedPosition(loading);
	const bool on_buried_platform = buried.has_value() && GetBuriedPlatformPosition(*buried, v.last_station_visited.base()).has_value();
	const bool at_platform = (IsTileType(tile, TileType::Station) && GetStationIndex(tile) == v.last_station_visited) ||
			(deck != nullptr && deck->index == v.last_station_visited && deck->train_station.Contains(TileVirtXY(loading->x_pos, loading->y_pos))) ||
			on_buried_platform;
	return at_platform && v.current_order.IsType(OT_LOADING) &&
			v.current_order.GetLeaveType() != OLT_LEAVE_EARLY &&
			int64_t(v.current_order_time) + v.load_unload_ticks < int64_t(v.current_order.GetTimetabledWait()) - v.lateness_counter;
}

/** Absolute section zero starts at the train's current real order; a seat is freed
 * before departure at the first legal alighting stop. Unknown walk-up rides are
 * conservatively counted through the next compulsory unload or one full circuit. */
static std::pair<uint, uint> SeatSections(const Vehicle &train, uint start, StationID alight, bool aboard, uint first_call = 0)
{
	const uint n = train.GetNumOrders();
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	const uint limit = start + n;
	for (uint i = std::max(first_call, start + (aboard ? 0 : 1)); i < limit; ++i) {
		const auto index = (train.cur_real_order_index + i) % n;
		const Order *order = train.GetOrder(index);
		/* Split and couple orders are transparent: seats follow the plan. */
		const auto stop = PassengerStop(*order);
		if (stop == StationID::Invalid()) continue;
		const auto unload = order->GetCargoUnloadType(cargo);
		if (unload == OrderUnloadType::Transfer || unload == OrderUnloadType::Unload ||
				(unload != OrderUnloadType::NoUnload && stop == alight)) return {start, i};
	}
	return {start, limit};
}

/** One vehicle and one pass. Cache only the end of an order interval, never the
 * number of seats used by a packet. Orders cannot change within the pass. */
class SeatSectionCache {
	const Vehicle &train;
	robin_hood::unordered_flat_map<uint64_t, uint> ends;

public:
	explicit SeatSectionCache(const Vehicle &train) : train(train) {}

	std::pair<uint, uint> operator()(uint start, StationID stop, bool aboard)
	{
		const uint64_t key = (uint64_t{start} << 17) | (uint64_t{stop.base()} << 1) | aboard;
		auto [cached, added] = this->ends.try_emplace(key);
		if (added) cached->second = SeatSections(this->train, start, stop, aboard).second;
		return {start, cached->second};
	}
};

static uint BoardSection(const Vehicle &train, VehicleOrderID call, uint8_t visit)
{
	const uint n = train.GetNumOrders();
	return (call + n - train.cur_real_order_index) % n + visit * n;
}

uint PassengerSeatInventory::Capacity(const Vehicle &train)
{
	auto [it, fresh] = this->capacities.try_emplace(train.index);
	if (fresh) {
		const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
		for (const Vehicle *unit = train.First(); unit != nullptr; unit = unit->Next()) {
			if (unit->cargo_type == cargo) it->second += unit->cargo_cap;
		}
	}
	return it->second;
}

static uint AllocateSeats(std::vector<uint32_t> &remaining, std::pair<uint, uint> range, uint requested)
{
	const auto [start, end] = range;
	if (end <= start || end > remaining.size()) return 0;
	const auto first = remaining.begin() + start, last = remaining.begin() + end;
	const uint room = *std::min_element(first, last);
	const uint take = std::min(room, requested);
	if (take > 0) for (auto it = first; it != last; ++it) *it -= take;
	return room;
}

static PassengerSeatInventory _tick_seat_inventory;
static bool _tick_seat_inventory_active = false;

PassengerSeatInventory &PassengerSeatInventory::ForTick()
{
	_tick_seat_inventory_active = true;
	return _tick_seat_inventory;
}

void PassengerSeatInventory::ClearTick()
{
	_tick_seat_inventory.trains.clear();
	_tick_seat_inventory.capacities.clear();
	_tick_seat_inventory.revision = 0;
	_tick_seat_inventory.suppress_invalidation = false;
	_tick_seat_inventory_active = false;
}

void PassengerSeatInventory::InvalidateVehicle(VehicleID train)
{
	if (!_tick_seat_inventory_active || _tick_seat_inventory.suppress_invalidation) return;
	if (_tick_seat_inventory.trains.erase(train) > 0) ++_tick_seat_inventory.revision;
	_tick_seat_inventory.capacities.erase(train);
}

PassengerSeatInventory::TrainSeats &PassengerSeatInventory::Get(VehicleID id)
{
	const Vehicle &train = *Vehicle::Get(id);
	const OrderListID schedule = train.orders != nullptr ? train.orders->index : OrderListID::Invalid();
	const bool loading = train.current_order.IsAnyLoadingType();
	const bool approaching = !loading && train.GetExternalTripPhase() != ExternalTripPhase::Stopped;
	auto [it, fresh] = this->trains.try_emplace(id);
	auto &seats = it->second;
	if (!fresh && seats.schedule == schedule && seats.cur_order == train.cur_real_order_index &&
			seats.loading == loading && seats.approaching == approaching) {
		return seats;
	}
	seats.remaining.clear();
	seats.retained.clear();
	seats.has_shortfall = false;
	seats.schedule = schedule;
	seats.cur_order = train.cur_real_order_index;
	seats.loading = loading;
	seats.approaching = approaching;
	const uint orders = train.GetNumOrders();
	if (orders == 0 || train.cur_real_order_index >= orders) return seats;
	uint free_at_start = this->Capacity(train);
	seats.remaining.resize(3 * orders);
	/* All passengers boarding and leaving at the same calls occupy the same
	 * sections. Timetable edits cannot occur during this inventory pass. */
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	SeatSectionCache sections{train};
	for (const Vehicle *unit = train.First(); unit != nullptr; unit = unit->Next()) {
		if (unit->cargo_type != cargo) continue;
		uint unloading = train.current_order.IsAnyLoadingType() ? unit->cargo.UnloadCount() : 0;
		for (const CargoPacket *packet : *unit->cargo.Packets()) {
			const uint leaving = std::min<uint>(unloading, packet->Count());
			unloading -= leaving;
			if (leaving == packet->Count()) continue;
			const auto stop = packet->passenger_alight != StationID::Invalid() ? packet->passenger_alight : packet->passenger_destination;
			const uint end = sections(0, stop, approaching).second;
			if (end == 0) continue;
			const uint used = std::min<uint>(free_at_start, packet->Count() - leaving);
			free_at_start -= used;
			seats.remaining[end] += used;
		}
	}
	/* Every passenger already aboard occupies a prefix starting at section zero.
	 * Release each seat once at its alighting call, including intermediate calls. */
	for (uint32_t &section : seats.remaining) {
		free_at_start += section;
		section = free_at_start;
	}
	auto sold = CargoPacket::TicketsForTrain(id);
	if (sold.empty()) return seats;
	seats.retained.reserve(sold.size());
	struct Booking { const CargoPacket *packet; std::pair<uint, uint> range; };
	std::vector<Booking> bookings;
	bookings.reserve(sold.size());
	std::vector<int64_t> changes(seats.remaining.size() + 1);
	for (const CargoPacket *packet : sold) {
		const auto &ticket = packet->ticket;
		if (ticket.call >= orders || ticket.visit > 1 || !train.orders || ticket.schedule != train.orders->index) continue;
		const auto range = sections(BoardSection(train, ticket.call, ticket.visit), ticket.alight, false);
		bookings.push_back({packet, range});
		changes[range.first] += packet->Count();
		changes[range.second] -= packet->Count();
	}
	int64_t occupied = 0;
	for (size_t i = 0; i < seats.remaining.size(); ++i) {
		occupied += changes[i];
		changes[i] = occupied;
		if (occupied > seats.remaining[i]) seats.has_shortfall = true;
	}
	if (!seats.has_shortfall) {
		for (size_t i = 0; i < seats.remaining.size(); ++i) seats.remaining[i] -= changes[i];
		for (const auto &booking : bookings) seats.retained.emplace(booking.packet->retain_serial, booking.packet->Count());
		return seats;
	}
	std::sort(bookings.begin(), bookings.end(), [](const Booking &a, const Booking &b) {
		if (a.packet->GetPeriodsInTransit() != b.packet->GetPeriodsInTransit()) return a.packet->GetPeriodsInTransit() > b.packet->GetPeriodsInTransit();
		return a.packet->index < b.packet->index;
	});
	for (const auto &[packet, range] : bookings) {
		const uint room = AllocateSeats(seats.remaining, range, packet->Count());
		seats.retained.emplace(packet->retain_serial, std::min<uint>(packet->Count(), room));
	}
	return seats;
}

/** During a station sale passengers stay on the platform, so removing a fully
 * accounted booking normally releases just its own sections. Rebuild if this
 * could promote a lower-priority booking, change the next issue number, or
 * if the train is actively loading and its onboard stock may have changed. */
bool PassengerSeatInventory::Cancel(const CargoPacket &packet, bool station_sale)
{
	const auto &ticket = packet.ticket;
	auto it = this->trains.find(ticket.train);
	if (it == this->trains.end()) return false;
	const Vehicle *train = Vehicle::GetIfValid(ticket.train);
	auto &seats = it->second;
	if (train == nullptr || train->orders == nullptr || seats.schedule != train->orders->index ||
			seats.cur_order != train->cur_real_order_index || seats.loading != train->current_order.IsAnyLoadingType()) {
		this->trains.erase(it);
		++this->revision;
		return false;
	}
	auto booked = seats.retained.find(packet.retain_serial);
	/* Choices only depend on whether a section has any room. Removing a
	 * stale booking from a section that already had seats cannot reopen a route. */
	bool reopened = false;
	if (booked != seats.retained.end() && booked->second > 0) {
		const auto [start, end] = SeatSections(*train, BoardSection(*train, ticket.call, ticket.visit), ticket.alight, false);
		if (end <= seats.remaining.size()) {
			reopened = std::find(seats.remaining.begin() + start, seats.remaining.begin() + end, 0U) != seats.remaining.begin() + end;
		}
	}
	if (station_sale && booked != seats.retained.end() &&
			(booked->second == 0 || !seats.has_shortfall)) {
		if (booked->second > 0) {
			const auto [start, end] = SeatSections(*train, BoardSection(*train, ticket.call, ticket.visit), ticket.alight, false);
			if (end <= seats.remaining.size()) {
				for (uint i = start; i < end; ++i) seats.remaining[i] += booked->second;
			}
		}
		seats.retained.erase(booked);
	} else {
		this->trains.erase(it);
	}
	++this->revision;
	return reopened;
}

uint PassengerSeatInventory::Retained(const CargoPacket &packet)
{
	auto &retained = this->Get(packet.ticket.train).retained;
	auto it = retained.find(packet.retain_serial);
	if (it == retained.end()) return 0;
	/* Bookkeeping can outlive a reduction of the packet. Never report more seats
	 * than the packet still holds: the caller would split off a negative amount. */
	return std::min<uint>(it->second, packet.Count());
}

/** The packet lost cargo, so it can no longer cover the seats held for it. Give
 * the surplus back to the sections of its booked leg, mirroring Cancel(). */
void PassengerSeatInventory::ReleaseRetained(CargoPacket &packet)
{
	if (!_tick_seat_inventory_active) return;
	const VehicleID train_id = packet.ticket.train;
	if (train_id == VehicleID::Invalid()) return;
	auto it = _tick_seat_inventory.trains.find(train_id);
	if (it == _tick_seat_inventory.trains.end()) return;
	auto &seats = it->second;
	auto booked = seats.retained.find(packet.retain_serial);
	if (booked == seats.retained.end()) return;
	const uint keep = std::min<uint>(booked->second, packet.Count());
	if (keep == booked->second) return;
	const uint released = booked->second - keep;
	booked->second = keep;
	/* When the booking was short, the sections were not charged for it either;
	 * adding the seats back would overfill them. */
	const Vehicle *train = Vehicle::GetIfValid(train_id);
	if (!seats.has_shortfall && train != nullptr && train->orders != nullptr &&
			seats.schedule == train->orders->index && packet.ticket.call < train->GetNumOrders() && packet.ticket.visit <= 1) {
		const auto [start, end] = SeatSections(*train, BoardSection(*train, packet.ticket.call, packet.ticket.visit), packet.ticket.alight, false);
		if (end <= seats.remaining.size()) {
			for (uint i = start; i < end; ++i) seats.remaining[i] += released;
		}
	}
	++_tick_seat_inventory.revision;
}

/** A retained feeder keeps its seat until the earlier stop. Only a shortfall
 * can promote other bookings and require a fresh priority allocation. */
void PassengerSeatInventory::ShortenReservation(CargoPacket &packet, StationID stop)
{
	auto &ticket = packet.ticket;
	auto &seats = this->Get(ticket.train);
	const Vehicle &train = *Vehicle::Get(ticket.train);
	const auto held = seats.retained.find(packet.retain_serial);
	if (!seats.has_shortfall && held != seats.retained.end() && held->second == packet.Count() &&
			ticket.call < train.GetNumOrders() && ticket.visit <= 1) {
		const uint start = BoardSection(train, ticket.call, ticket.visit);
		const uint first = SeatSections(train, start, stop, false).second;
		const uint end = SeatSections(train, start, ticket.alight, false).second;
		if (first > start && first < end && end <= seats.remaining.size()) {
			for (uint i = first; i < end; ++i) seats.remaining[i] += packet.Count();
			ticket.alight = stop;
			++this->revision;
			return;
		}
	}
	ticket.alight = stop;
	this->trains.erase(ticket.train);
	++this->revision;
}

/** Keep the original reservation on the shared prefix, taking seats only on
 * the extra sections. A group that cannot all continue keeps its shorter tickets. */
CargoPacket *PassengerSeatInventory::ExtendReservation(CargoPacket &packet, StationID stop, uint start, uint end)
{
	auto &seats = this->Get(packet.ticket.train);
	const uint room = AllocateSeats(seats.remaining, {start, end}, 0);
	if (room == 0) return nullptr;
	CargoPacket *rest = nullptr;
	if (packet.Count() > room) {
		this->SetSuppressInvalidation(true);
		rest = packet.Split(packet.Count() - room);
		this->SetSuppressInvalidation(false);
		if (rest == nullptr) return nullptr;
		seats.retained[rest->retain_serial] = rest->Count();
		seats.retained[packet.retain_serial] = packet.Count();
	}
	AllocateSeats(seats.remaining, {start, end}, packet.Count());
	packet.ticket.alight = stop;
	++this->revision;
	return rest;
}

uint PassengerSeatInventory::Room(VehicleID id, VehicleOrderID call, uint8_t visit, StationID alight)
{
	const Vehicle &train = *Vehicle::Get(id);
	if (call >= train.GetNumOrders() || train.cur_real_order_index >= train.GetNumOrders()) return 0;
	return AllocateSeats(this->Get(id).remaining, SeatSections(train, BoardSection(train, call, visit), alight, false), 0);
}

static uint FindFirstFullSection(const std::vector<uint32_t> &remaining, uint start)
{
	if (start >= remaining.size()) return start;
	return std::find(remaining.begin() + start, remaining.end(), 0U) - remaining.begin();
}

uint PassengerSeatInventory::SectionRoom(VehicleID id, uint start, uint end)
{
	return AllocateSeats(this->Get(id).remaining, {start, end}, 0);
}

uint PassengerSeatInventory::FirstFullSection(VehicleID train, uint start)
{
	return FindFirstFullSection(this->Get(train).remaining, start);
}

uint PassengerSeatInventory::FirstKnownFullSection(VehicleID train, uint start) const
{
	const auto it = this->trains.find(train);
	return it == this->trains.end() ? UINT_MAX : FindFirstFullSection(it->second.remaining, start);
}

void PassengerSeatInventory::Use(VehicleID id, VehicleOrderID call, uint8_t visit, StationID alight, uint count, const CargoPacket *packet)
{
	const Vehicle &train = *Vehicle::Get(id);
	TrainSeats &seats = this->Get(id);
	AllocateSeats(seats.remaining, SeatSections(train, BoardSection(train, call, visit), alight, false), count);
	if (packet != nullptr) seats.retained[packet->retain_serial] = count;
	++this->revision;
}

/** Route discovery only needs one usable seat, not the total capacity.
 * Always check the live chain, as a split or a refit can change it between ticks. */
static bool HasPassengerCapacity(const Vehicle &vehicle, CargoType cargo)
{
	for (const Vehicle *part = vehicle.First(); part != nullptr; part = part->Next()) {
		if (part->cargo_type == cargo && part->cargo_cap != 0) return true;
	}
	return false;
}

/** A vehicle with no passenger capacity or no boarding space is not a usable
 * service for pruning, although it may still be forecast on its own. A single
 * walk over the consist answers both questions. */
static bool IsUsablePassengerService(const Vehicle &vehicle, CargoType cargo)
{
	for (const Vehicle *part = vehicle.First(); part != nullptr; part = part->Next()) {
		if (part->cargo_type != cargo || part->cargo_cap == 0) continue;
		if (part->cargo.RemainingCount() < part->cargo_cap || part->cargo.UnloadCount() > 0) return true;
	}
	return false;
}

/** One forecast for every consumer: the shared kernel walks the order plan,
 * never the live consist, so split and conditional orders resolve the same way
 * for ticket sales and for the journey query. */
PassengerServices::Service PassengerServices::ForecastService(const Vehicle *vehicle, CargoType cargo, bool isolated, uint max_circuits)
{
	Service service{vehicle->index, {}};
	if (!vehicle->IsPrimaryVehicle() || vehicle->vehstatus.Any({VehState::Stopped, VehState::Crashed}) ||
			vehicle->cur_real_order_index >= vehicle->GetNumOrders()) {
		return service;
	}
	if (!HasPassengerCapacity(*vehicle, cargo)) return service;

	auto forecast = ForecastPassengerVehicle(*vehicle, cargo, isolated, max_circuits);
	if (!forecast) return service;

	const uint count = std::max<uint>(1, vehicle->GetNumOrders());
	const uint boarding_circuits = std::min<uint>(PASSENGER_BOARDING_CIRCUITS, max_circuits > 1 ? max_circuits - 1 : 1);
	/* The forecast already owns the calls in stop order. Keep that storage
	 * (including the service numbers) and apply only the sale-specific rules.
	 * As before, a deleted station also invalidates the rest of this forecast. */
	service.calls = std::move(forecast->calls);
	for (auto it = service.calls.begin(); it != service.calls.end(); ++it) {
		const Station *station = Station::GetIfValid(it->station);
		if (station == nullptr) {
			service.calls.erase(it, service.calls.end());
			break;
		}
		if (it->board && (it->section >= boarding_circuits * count ||
				(!station->IsExternalMarket() && station->owner == OWNER_NONE && station->town->exclusive_counter != 0 &&
				station->town->exclusivity != vehicle->owner))) {
			it->board = false;
		}
		it->visit = static_cast<uint8_t>(std::min<uint>(it->section / count, PASSENGER_BOARDING_CIRCUITS));
		it->schedule = vehicle->orders->index;
	}
	return service;
}

/** Capture occupancy without touching the simulation's lazy ticket index. */
static std::vector<uint32_t> CapturePassengerQuerySeats(const Vehicle &vehicle, CargoType cargo, uint32_t capacity,
		std::span<const CargoPacket *const> tickets)
{
	const uint count = vehicle.GetNumOrders();
	const uint sections = 3 * count;
	std::vector<int64_t> changes(sections + 1);
	auto occupy = [&](std::pair<uint, uint> range, uint amount) {
		changes[range.first] += amount;
		changes[std::min(range.second, sections)] -= amount;
	};
	const bool loading = vehicle.current_order.IsAnyLoadingType();
	SeatSectionCache intervals{vehicle};
	for (const Vehicle *unit = vehicle.First(); unit != nullptr; unit = unit->Next()) {
		if (unit->cargo_type != cargo) continue;
		uint leaving = loading ? unit->cargo.UnloadCount() : 0;
		for (const CargoPacket *packet : *unit->cargo.Packets()) {
			const uint skip = std::min<uint>(leaving, packet->Count());
			leaving -= skip;
			if (skip == packet->Count()) continue;
			const StationID stop = packet->passenger_alight != StationID::Invalid() ? packet->passenger_alight : packet->passenger_destination;
			occupy(intervals(0, stop, !loading), packet->Count() - skip);
		}
	}
	for (const CargoPacket *packet : tickets) {
		const PassengerTicket &ticket = packet->ticket;
		if (ticket.schedule != vehicle.orders->index || ticket.call >= count || ticket.visit >= PASSENGER_BOARDING_CIRCUITS) continue;
		occupy(intervals(BoardSection(vehicle, ticket.call, ticket.visit), ticket.alight, false), packet->Count());
	}
	std::vector<uint32_t> remaining(sections);
	int64_t occupied = 0;
	for (uint i = 0; i < sections; ++i) {
		occupied += changes[i];
		remaining[i] = static_cast<uint32_t>(std::clamp<int64_t>(int64_t(capacity) - occupied, 0, capacity));
	}
	return remaining;
}

static bool IsUsablePassengerLink(LinkGraph::ConstEdge edge)
{
	return edge.Capacity() != 0 && edge.LastUnrestrictedUpdate() != EconTime::INVALID_DATE;
}

/** Copy station IDs and usable edges only; the worker never touches the live graph. */
static void CapturePassengerLinks(PassengerQuerySnapshot &snapshot, CargoType cargo)
{
	const auto &from = Station::Get(snapshot.from)->goods[cargo];
	const auto &to = Station::Get(snapshot.to)->goods[cargo];
	const LinkGraph *graph = LinkGraph::GetIfValid(from.link_graph);
	if (graph == nullptr || from.link_graph != to.link_graph || from.node >= graph->Size() || to.node >= graph->Size()) return;

	for (NodeID at = 0; at < graph->Size(); ++at) {
		const StationID station = (*graph)[at].Station();
		const Station *st = Station::GetIfValid(station);
		if (st == nullptr || (station != snapshot.from && st->IsExternalMarket())) continue;
		graph->IterateEdgesFromNode(at, [&](NodeID, NodeID next, LinkGraph::ConstEdge edge) {
			if (!IsUsablePassengerLink(edge)) return;
			snapshot.links[station].push_back((*graph)[next].Station());
		});
	}
}

PassengerQuerySnapshot CapturePassengerQuery(StationID from, StationID to, uint after_minutes)
{
	using Action = PassengerQuerySnapshot::Action;
	PassengerQuerySnapshot snapshot;
	snapshot.clock = _state_ticks;
	snapshot.from = from;
	snapshot.to = to;
	snapshot.ticks_per_minute = std::max<uint>(1, _settings_game.game_time.ticks_per_minute);
	snapshot.reference_ticks = PassengerFareReferenceTicks();
	snapshot.earliest = int64_t(after_minutes) * snapshot.ticks_per_minute;
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	if (cargo == INVALID_CARGO || !Station::IsValidID(from) || !Station::IsValidID(to) || from == to) return snapshot;
	CapturePassengerLinks(snapshot, cargo);
	snapshot.selling = _settings_game.linkgraph.passenger_ticketing && _settings_game.linkgraph.GetDistributionType(cargo) != DistributionType::Manual;
	snapshot.price_routes = _settings_game.linkgraph.passenger_through_fares;
	if (_settings_game.linkgraph.passenger_through_fares) snapshot.reference_fare = ReferenceFare(PassengerFareDistance(*Station::Get(from), *Station::Get(to)));
	for (const Station *station : Station::Iterate()) {
		if (!IsPassengerTerminal(*station)) continue;
		const auto *city = ExternalCity::GetIfValid(ExternalCityID{station->external_city});
		const bool exclusive = city == nullptr && station->owner == OWNER_NONE && station->town->exclusive_counter != 0;
		snapshot.terminals.emplace(station->index, PassengerQuerySnapshot::Terminal{TileX(station->xy), TileY(station->xy),
				city == nullptr ? 0U : city->distance_tiles, exclusive ? station->town->exclusivity : CompanyID::Invalid(), station->IsExternalMarket()});
	}
	robin_hood::unordered_flat_map<VehicleID, std::vector<const CargoPacket *>> waiting_tickets;
	bool seats_known = true;
	if (snapshot.selling) {
		uint inspected = 0;
		for (const CargoPacket *packet : CargoPacket::Iterate()) {
			if (++inspected > 500'000) {
				seats_known = false;
				waiting_tickets.clear();
				break;
			}
			if (packet->ticket.train != VehicleID::Invalid()) waiting_tickets[packet->ticket.train].push_back(packet);
		}
	}
	std::map<CompanyID, size_t> companies;
	std::map<OrderListID, size_t> plans;
	/* Shared plans are copied once. Seat sections are optional and must not
	 * prevent the remaining carriers from contributing to the route search. */
	constexpr size_t OrderStepLimit = 3'000'000;
	constexpr size_t SeatSectionLimit = 750'000;
	for (const Vehicle *v : Vehicle::Iterate()) {
		if (!IsPassengerCarrier(*v) || v->cur_real_order_index >= v->GetNumOrders() ||
				v->vehstatus.Any({VehState::Stopped, VehState::Crashed}) || !Company::IsValidID(v->owner)) continue;
		uint32_t capacity = 0;
		bool boarding_space = false;
		for (const Vehicle *unit = v->First(); unit != nullptr; unit = unit->Next()) {
			if (unit->cargo_type != cargo || unit->cargo_cap == 0) continue;
			capacity += unit->cargo_cap;
			boarding_space |= unit->cargo.RemainingCount() < unit->cargo_cap || unit->cargo.UnloadCount() > 0;
		}
		if (capacity == 0) continue;
		const uint count = v->GetNumOrders();
		if (snapshot.order_steps + count > OrderStepLimit) { snapshot.limited = true; break; }
		snapshot.order_steps += count;
		const auto [plan_it, new_plan] = plans.try_emplace(v->orders->index, snapshot.plans.size());
		if (new_plan) {
			PassengerQuerySnapshot::Plan plan{};
			plan.id = v->orders->index;
			plan.orders.reserve(count);
			plan.tariff = v->orders->passenger_tariff;
			plan.dispatch = v->orders->GetScheduledDispatchScheduleSet();
			/* A hangar or dock visit is a real dwell, so it always produces a
			 * stop. A rail depot only does when the game setting says so, and a
			 * bus never does. */
			const bool depot_stops_train = PassengerDepotStopsVehicle(*v);
			for (const Order *order : v->Orders()) plan.orders.push_back(CapturePassengerForecastStep(*order, cargo, snapshot.ticks_per_minute, depot_stops_train));
			/* A branch that cannot resolve anywhere is not a decision point. */
			for (uint i = 0; i < plan.orders.size(); ++i) {
				auto &step = plan.orders[i];
				if (step.action == Action::Branch && (step.branch >= plan.orders.size() || step.branch == i)) step.action = Action::Stop;
			}
			if (snapshot.price_routes) {
				RouteMileage mileage;
				const auto &orders = v->orders->GetOrderVector();
				plan.mileage.reserve(count + 1);
				for (auto rev = orders.rbegin(); rev != orders.rend() && mileage.previous == INVALID_TILE; ++rev) {
					mileage.Arrive(*rev);
					mileage.Depart(*rev);
				}
				mileage.tiles = 0;
				for (const Order &order : orders) {
					mileage.Arrive(order);
					plan.mileage.push_back(mileage.tiles);
					mileage.Depart(order);
				}
				plan.mileage.push_back(mileage.tiles);
			}
			snapshot.plans.push_back(std::move(plan));
		}
		const Company *company = Company::Get(v->owner);
		const auto [company_it, new_company] = companies.try_emplace(v->owner, snapshot.tariffs.size());
		if (new_company) snapshot.tariffs.push_back(company->passenger_tariff);
		PassengerQuerySnapshot::Carrier carrier{};
		carrier.id = v->index;
		carrier.plan = plan_it->second;
		carrier.company_tariff = company_it->second;
		carrier.owner = v->owner;
		carrier.current = v->cur_real_order_index;
		carrier.elapsed = v->current_order_time;
		carrier.late = v->lateness_counter;
		carrier.bus = v->type == VehicleType::Road && RoadVehicle::From(v)->IsBus();
		/* Only rail vehicles carry a split state. Aircraft and ships have no
		 * decouple part, so reading one through Train::From would be wrong. */
		if (v->type == VehicleType::Train) carrier.decouple_part = Train::From(v)->decouple_part;
		carrier.dispatch = v->type != VehicleType::Road && v->vehicle_flags.Test(VehicleFlag::ScheduledDispatch);
		carrier.stays_at_station = v->type != VehicleType::Road && company->settings.remain_if_next_order_same_station;
		carrier.allow_current_boarding = boarding_space && PassengerLoadingOpen(*v);
		carrier.waiting_here = v->current_order.IsType(OT_WAITING);
		const auto &plan = snapshot.plans[carrier.plan];
		const StationID here = plan.orders[carrier.current].station;
		carrier.loading_here = here != StationID::Invalid() && IsPassengerBoardingAt(*v, here);
		const OrderList *home = v->IsExecutingSchedule() ? v->GetPrimaryOrderList() : nullptr;
		carrier.returns_home = home != nullptr && home != v->orders && home->GetNumOrders() != 0;
		/* Clocked services carry a timetable start. A bus is sold on arrival and
		 * never anchors its forecast to one. */
		if (v->type != VehicleType::Road && v->timetable_start != 0 && !v->IsExecutingSchedule()) {
			carrier.timetable_start = (v->timetable_start - snapshot.clock).base();
			uint idx = 0;
			for (const Order *order : v->Orders()) {
				if (!order->HasNoTimetableTimes() && !order->IsType(OT_IMPLICIT)) { carrier.timetable_start_order = idx; break; }
				++idx;
			}
		}
		if (v->IsInExternalTrip()) {
			if (v->GetExternalTripPhase() == ExternalTripPhase::Outbound) carrier.external_arrival = std::max<int64_t>(0, (v->external_arrival_tick - snapshot.clock).base());
			carrier.external_departure = std::max<int64_t>(0, (v->external_departure_tick - snapshot.clock).base());
		}
		carrier.fixed_number = v->fixed_service_number;
		carrier.dispatch_number = v->GetActiveDispatchServiceNumber();
		carrier.suppress_number = v->service_number_suppressed;
		carrier.tariff = v->passenger_tariff;
		carrier.fare_aging_period = PassengerFareAgingPeriod(v);
		if (const auto *table = company->FareTemplateByID(carrier.tariff.template_id)) {
			carrier.uses_fare_template = true;
			table->ApplyRates(carrier.tariff);
		}
		if (seats_known && snapshot.seat_sections + 3 * count <= SeatSectionLimit) {
			const auto it = waiting_tickets.find(v->index);
			std::span<const CargoPacket *const> tickets;
			if (it != waiting_tickets.end()) tickets = it->second;
			carrier.seats = CapturePassengerQuerySeats(*v, cargo, capacity, tickets);
			snapshot.seat_sections += carrier.seats.size();
		}
		snapshot.carriers.push_back(std::move(carrier));
	}

	/* Referenced schedules can have no vehicle of their own. Copy them once,
	 * including nested references, before handing the snapshot to workers. */
	std::vector<OrderListID> pending;
	std::set<OrderListID> visited;
	auto collect_targets = [&](const auto &orders) {
		for (const auto &step : orders) {
			if (step.action == Action::Execute && visited.insert(step.execute_plan).second) pending.push_back(step.execute_plan);
		}
	};
	for (const auto &plan : snapshot.plans) collect_targets(plan.orders);
	for (size_t i = 0; i < pending.size(); ++i) {
		const auto *list = OrderList::GetIfValid(pending[i]);
		if (list == nullptr || !list->IsPlayerCreated() || list->IsScheduleGroup() || list->GetNumOrders() == 0) continue;
		if (snapshot.order_steps + list->GetNumOrders() > OrderStepLimit) { snapshot.limited = true; break; }
		snapshot.order_steps += list->GetNumOrders();
		PassengerQuerySnapshot::ExecutedPlan plan{{}, list->GetScheduledDispatchScheduleSet(), list->GetCompany(), list->IsPublic(), list->IsDispatchEnabled()};
		for (const Order *order : list->Orders()) {
			plan.orders.push_back(CapturePassengerForecastStep(*order, cargo, snapshot.ticks_per_minute, _settings_game.vehicle.train_no_depot_temporary_stop));
		}
		collect_targets(plan.orders);
		snapshot.executed_plans.emplace(list->index, std::move(plan));
	}
	return snapshot;
}

/** Expected departure for this ticket only; never borrow a time from another visit. */
std::optional<int64_t> PassengerServices::DepartureDelay(const Vehicle *train, StationID station, VehicleOrderID order, uint8_t visit)
{
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	if (train == nullptr || cargo == INVALID_CARGO || order >= train->GetNumOrders()) return std::nullopt;
	const Order *boarding = train->GetOrder(order);
	if (PassengerStop(*boarding) != station || IsFullLoadOrderLoadType(boarding->GetCargoLoadType(cargo))) return std::nullopt;
	for (const Call &call : ForecastService(train, cargo).calls) {
		if (call.station == station && call.order == order && call.visit == visit && call.board && call.timed) return call.departure;
	}
	return std::nullopt;
}

/** Stop structure of every order plan for the current tick. Parsing an order is
 * the expensive part of both the station index and the reach relaxation, so it
 * happens once per tick and both consumers read the same result. */
struct PassengerPlanStops {
	uint64_t tick = UINT64_MAX;
	uint64_t version = UINT64_MAX; ///< Order-plan generation this index was built from.
	size_t order_pools = 0;
	size_t station_count = 0;
	std::vector<StationID> stop_data; ///< Unique stops per plan, in order of first appearance.
	std::vector<uint32_t> stop_begin; ///< Offset of each plan's first stop, plus a final sentinel.
	std::vector<bool> serves_stations; ///< Plan runs trains or buses, so stations index it.
	std::vector<OrderListID> passenger_plans; ///< Plans with passenger capacity, in pool order.
	std::vector<bool> passenger_stops; ///< Stops on at least one passenger-capable plan.
	/** Flat (from, to) adjacency over passenger-capable plans, including the loop. */
	std::vector<std::pair<uint16_t, uint16_t>> edges;
	/** Inverse index: plans calling at each station, flattened per station. */
	std::vector<uint32_t> line_begin;
	std::vector<OrderListID> line_data;
};
static PassengerPlanStops _plan_stops;
static PassengerPlanStops _gui_plan_stops;

/** Only order plans and the fleet shape feed this index, so the isolated (GUI) copy
 * survives ticks and is rebuilt on plan edits, on fleet changes and at a slow safety
 * refresh. The simulated index must never be carried across ticks: coupling and
 * detaching change both the active plans and passenger capacity without changing the
 * pool size or the structure version, and a joining client rebuilds this index from
 * the current fleet. */
static constexpr uint64_t PASSENGER_PLAN_REFRESH_TICKS = 64;

static const PassengerPlanStops &PlanStops(bool isolated = false)
{
	PassengerPlanStops &cache = isolated ? _gui_plan_stops : _plan_stops;
	const uint64_t tick = _state_ticks.base();
	const uint64_t version = PassengerStructureVersion();
	const size_t order_pools = OrderList::GetPoolSize();
	const bool reusable = cache.tick != UINT64_MAX && cache.version == version && cache.order_pools == order_pools;
	const bool same_bucket = (tick / PASSENGER_PLAN_REFRESH_TICKS) == (cache.tick / PASSENGER_PLAN_REFRESH_TICKS);
	if (reusable && (isolated ? same_bucket : cache.tick == tick)) {
		return cache;
	}
	cache.tick = tick;
	cache.version = version;
	cache.order_pools = order_pools;

	const size_t plans = order_pools;
	cache.stop_data.clear();
	cache.stop_begin.assign(plans + 1, 0);
	cache.serves_stations.assign(plans, false);
	cache.passenger_plans.clear();
	cache.station_count = Station::GetPoolSize();
	const size_t stations = cache.station_count;
	cache.passenger_stops.assign(stations, false);
	cache.line_begin.assign(stations + 1, 0);
	std::vector<OrderListID> last(stations, OrderListID::Invalid());
	cache.edges.clear();
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	for (size_t plan = 0; plan < plans; ++plan) {
		cache.stop_begin[plan] = static_cast<uint32_t>(cache.stop_data.size());
		const OrderListID id = OrderListID(static_cast<uint16_t>(plan));
		const OrderList *list = OrderList::GetIfValid(id);
		if (list == nullptr) continue;
		const Vehicle *front = list->GetFirstSharedVehicle();
		if (front == nullptr) continue;
		bool serves = false;
		bool reachable = false;
		for (const Vehicle *v = front; v != nullptr && !(serves && reachable); v = v->NextShared()) {
			if (v->type == VehicleType::Train || v->type == VehicleType::Road ||
					v->type == VehicleType::Aircraft || v->type == VehicleType::Ship) serves = true;
			if (cargo != INVALID_CARGO && HasPassengerCapacity(*v, cargo)) reachable = true;
		}
		if (serves) cache.serves_stations[plan] = true;
		if (reachable) cache.passenger_plans.push_back(id);
		StationID first = StationID::Invalid(), prev = StationID::Invalid();
		for (const Order *order : list->Orders()) {
			const StationID stop = PassengerStop(*order);
			if (!Station::IsValidID(stop)) continue;
			/* Repeated stops affect the ride graph, but each plan only needs one
			 * entry per station in both lookup directions. */
			if (reachable && prev != StationID::Invalid()) cache.edges.emplace_back(prev.base(), stop.base());
			if (first == StationID::Invalid()) first = stop;
			prev = stop;
			const size_t at = stop.base();
			if (last[at] == id) continue;
			last[at] = id;
			cache.stop_data.push_back(stop);
			if (reachable) cache.passenger_stops[at] = true;
			if (cache.serves_stations[plan]) ++cache.line_begin[at + 1];
		}
		if (reachable && first != prev) cache.edges.emplace_back(prev.base(), first.base());
	}
	cache.stop_begin[plans] = static_cast<uint32_t>(cache.stop_data.size());

	/* Fill the inverse index in pool order, keeping the order of departures stable. */
	for (size_t at = 0; at < stations; ++at) cache.line_begin[at + 1] += cache.line_begin[at];
	cache.line_data.resize(cache.line_begin.back());
	auto next = cache.line_begin;
	for (size_t plan = 0; plan < plans; ++plan) {
		if (!cache.serves_stations[plan]) continue;
		const OrderListID id = OrderListID(static_cast<uint16_t>(plan));
		for (uint32_t i = cache.stop_begin[plan]; i < cache.stop_begin[plan + 1]; ++i) {
			cache.line_data[next[cache.stop_data[i].base()]++] = id;
		}
	}
	return cache;
}

std::shared_ptr<PassengerServices::Timetable> PassengerServices::_tick_timetable;
uint64_t PassengerServices::_tick_timetable_tick = UINT64_MAX;

/** Forecast calls are relative to _state_ticks, so one expansion is valid for
 * the whole tick. Sales and boarding share it instead of rebuilding per sale. */
PassengerServices::PassengerServices(PassengerSeatInventory *inventory, bool isolated) : inventory(inventory), isolated(isolated)
{
	if (isolated) {
		this->timetable = std::make_shared<Timetable>(true);
		return;
	}
	const uint64_t now = _state_ticks.base();
	if (_tick_timetable_tick != now || _tick_timetable == nullptr) {
		_tick_timetable = std::make_shared<Timetable>(false);
		_tick_timetable_tick = now;
	}
	this->timetable = _tick_timetable;
}

PassengerServices::Timetable::Timetable(bool isolated) : stations(PlanStops(isolated).station_count), served(stations), boardings(stations), expanded(OrderList::GetPoolSize()), indexed_stations(stations), station_stale(stations), reach_useful(OrderList::GetPoolSize()), station_mask(stations), isolated(isolated)
{
	/* The station index lives in the shared plan index; only the per-station
	 * presence flag is tick-local. */
	const PassengerPlanStops &index = PlanStops(isolated);
	for (size_t at = 0; at < this->stations; ++at) this->served[at] = index.line_begin[at] != index.line_begin[at + 1];
}

const std::vector<PassengerServices::BoardingCall> &PassengerServices::Timetable::At(StationID station)
{
	const size_t si = station.base();
	/* Built after this timetable was captured; it has no indexed departures yet. */
	if (si >= this->stations) {
		static const std::vector<BoardingCall> empty;
		return empty;
	}
	/* Rebuilding a station list costs a departure prune over every option. Only
	 * do it when a plan appended departures here, or when the reach mask widened
	 * since this list was built. */
	if (this->indexed_stations[si] && !this->station_stale[si] && this->station_mask[si] == this->mask_version) return this->boardings[si];
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	/* The plan index may have been rebuilt since this timetable was captured, so
	 * bound against its current shape rather than the snapshot. */
	const PassengerPlanStops &index = PlanStops(this->isolated);
	if (si + 1 >= index.line_begin.size()) {
		static const std::vector<BoardingCall> empty;
		return empty;
	}
	for (uint32_t k = index.line_begin[si]; k < index.line_begin[si + 1] && k < index.line_data.size(); ++k) {
		const OrderListID id = index.line_data[k];
		if (!OrderList::IsValidID(id)) continue;
		/* A plan with no stop of any waiting destination cannot sell a seat. */
		if (id.base() >= this->expanded.size()) {
			const size_t new_size = std::max<size_t>(OrderList::GetPoolSize(), id.base() + 1);
			this->expanded.resize(new_size, false);
			this->reach_useful.resize(new_size, true);
		}
		if (id.base() < this->reach_useful.size() && !this->reach_useful[id.base()]) continue;
		if (this->expanded[id.base()]) continue;
		/* The list was indexed when this timetable was built. A plan removed since
		 * then leaves its id to be reused, so confirm the owner before expanding. */
		const OrderList *list = OrderList::Get(id);
		const Vehicle *front = list->GetFirstSharedVehicle();
		if (front == nullptr || front->orders == nullptr || front->orders->index != id) continue;
				this->expanded[id.base()] = true;
				auto expand_vehicle = [&](const Vehicle *v, uint max_circuits) {
					Service service = ForecastService(v, cargo, this->isolated, max_circuits);
					service.priced = _settings_game.linkgraph.passenger_through_fares;
					if (service.calls.size() < 2) return;
					const size_t index = this->services.size();
					for (size_t i = 0; i + 1 < service.calls.size(); ++i) {
						const Call &call = service.calls[i];
						if (call.board) {
							/* A station built during this tick is not in the indexed arrays yet. */
							const size_t bs = call.station.base();
							if (bs >= this->boardings.size()) continue;
							this->boardings[bs].push_back({index, i});
							this->station_stale[bs] = true;
						}
					}
					this->service_by_vehicle[v->index.base()] = index;
					this->services.push_back(std::move(service));
				};
				if (list->GetNumVehicles() > 2) {
					auto is_simple_cyclic = [&]() -> bool {
						if (list->IsDispatchEnabled() || list->GetTimetableDurationIncomplete() == 0) return false;
						for (const Order *o : list->Orders()) {
							if (o->IsType(OT_CONDITIONAL) || o->IsType(OT_DECOUPLE) || o->IsType(OT_WAIT_COUPLE) ||
									o->IsType(OT_GOTO_COUPLE) || o->IsType(OT_EXECUTE_SCHEDULE) || o->IsExternalTripOrder()) return false;
							if (o->IsType(OT_GOTO_STATION) && IsFullLoadOrderLoadType(o->GetCargoLoadType(cargo))) return false;
						}
						return true;
					};
					if (is_simple_cyclic()) {
						/* Simple cyclic timetable (metro, commuter rail, ships, aircraft):
						 * all normal looping vehicles share the exact same stop sequence, so
						 * each stop only needs the two nearest upstream vehicles. This avoids
						 * forecasting surplus vehicles and avoids O(vehicles * stops) boarding
						 * list bloat and pruning. */
						struct CyclicVeh {
							const Vehicle *v;
							VehicleOrderID order;
							bool loading;
							uint32_t order_time;
							int32_t lateness;
							VehicleID id;
						};
						std::vector<CyclicVeh> cyclic;
						std::vector<const Vehicle *> special;
						for (const Vehicle *v = front; v; v = v->NextShared()) {
							if (!v->IsPrimaryVehicle() || v->vehstatus.Any({VehState::Stopped, VehState::Crashed}) ||
									(v->type == VehicleType::Road && !RoadVehicle::From(v)->IsBus())) continue;
							const OrderList *home = v->IsExecutingSchedule() ? v->GetPrimaryOrderList() : nullptr;
							const bool returns_home = home != nullptr && home != v->orders && home->GetNumOrders() != 0;
							if (returns_home || v->IsInExternalTrip() || v->timetable_start != 0 ||
									!v->fixed_service_number.empty() || v->service_number_suppressed ||
									!IsUsablePassengerService(*v, cargo)) {
								special.push_back(v);
								continue;
							}
							cyclic.push_back({v, v->cur_real_order_index, v->current_order.IsAnyLoadingType(),
									v->current_order_time, v->lateness_counter, v->index});
						}
						for (const Vehicle *v : special) expand_vehicle(v, 3);
						if (cyclic.size() <= 2) {
							for (const CyclicVeh &c : cyclic) expand_vehicle(c.v, 3);
						} else {
							/* Sort in forward cyclic progression: earlier order first; within the
							 * same order, vehicles further behind come first so walking backward
							 * from a target stop encounters the leading vehicles first. */
							std::sort(cyclic.begin(), cyclic.end(), [](const CyclicVeh &a, const CyclicVeh &b) {
								if (a.order != b.order) return a.order < b.order;
								if (a.loading != b.loading) return a.loading < b.loading;
								if (a.order_time != b.order_time) return a.order_time < b.order_time;
								if (a.lateness != b.lateness) return a.lateness > b.lateness;
								return a.id > b.id;
							});
							const size_t n = cyclic.size();
							const VehicleOrderID num_orders = list->GetNumOrders();
							std::vector<std::array<size_t, 2>> wanted(num_orders, {n, n});
							std::vector<bool> selected(n);
							size_t ahead = 0;
							for (VehicleOrderID k = 0; k < num_orders; ++k) {
								const Order *o = list->GetOrderAt(k);
								if (o == nullptr || !o->IsType(OT_GOTO_STATION) || o->GetCargoLoadType(cargo) == OrderLoadType::NoLoad) continue;
								/* Both sequences are sorted, so the upper bound only moves forward. */
								while (ahead < n && cyclic[ahead].order <= k) ++ahead;
								const size_t first = ahead == 0 ? n - 1 : ahead - 1;
								const size_t second = first == 0 ? n - 1 : first - 1;
								wanted[k] = {first, second};
								selected[first] = selected[second] = true;
							}
							for (size_t vi = 0; vi < n; ++vi) {
								if (!selected[vi]) continue;
								const Vehicle *v = cyclic[vi].v;
								Service service = ForecastService(v, cargo, this->isolated, 2);
								service.priced = _settings_game.linkgraph.passenger_through_fares;
								if (service.calls.size() < 2) continue;
								const size_t index = this->services.size();
								for (size_t i = 0; i + 1 < service.calls.size(); ++i) {
									const Call &call = service.calls[i];
									if (!call.board || call.visit != 0) continue;
									if (call.order >= num_orders || (wanted[call.order][0] != vi && wanted[call.order][1] != vi)) continue;
									const size_t bs = call.station.base();
									if (bs >= this->boardings.size()) continue;
									this->boardings[bs].push_back({index, i});
									this->station_stale[bs] = true;
								}
								this->service_by_vehicle[v->index.base()] = index;
								this->services.push_back(std::move(service));
							}
						}
						continue;
					}
					/* For shared plans with multiple vehicles, forecasting dozens of vehicles
					 * queued on the same order segment produces redundant calls that are
					 * immediately discarded by the two-per-service-number station cap. */
					size_t distinct_dispatch_routes = 1;
					if (list->IsDispatchEnabled()) {
						std::set<uint32_t> route_ids;
						for (const DispatchSchedule &ds : list->GetScheduledDispatchScheduleSet()) {
							for (const DispatchSlot &slot : ds.GetScheduledDispatch()) route_ids.insert(slot.route_id);
						}
						distinct_dispatch_routes = std::max<size_t>(1, route_ids.size());
					}
					const size_t keep_per_order = std::max<size_t>(2, distinct_dispatch_routes * 2);
					struct SharedCandidate {
						const Vehicle *v;
						bool usable;
						bool loading;
						bool has_timetable_start;
						int64_t timetable_start;
						uint32_t order_time;
						int32_t lateness;
						VehicleID id;
					};
					std::map<std::tuple<VehicleOrderID, bool, uint8_t, std::string_view, std::string, bool>, std::vector<SharedCandidate>> by_order;
					std::vector<const Vehicle *> external_vehicles;
					size_t active_looping = 0;
					for (const Vehicle *v = front; v; v = v->NextShared()) {
						if (!v->IsPrimaryVehicle() || v->vehstatus.Any({VehState::Stopped, VehState::Crashed}) ||
								(v->type == VehicleType::Road && !RoadVehicle::From(v)->IsBus())) continue;
						if (v->IsInExternalTrip()) {
							external_vehicles.push_back(v);
							continue;
						}
						const OrderList *home = v->IsExecutingSchedule() ? v->GetPrimaryOrderList() : nullptr;
						const bool returns_home = home != nullptr && home != v->orders && home->GetNumOrders() != 0;
						const bool usable = IsUsablePassengerService(*v, cargo);
						if (!returns_home && usable) ++active_looping;
						const uint8_t decouple_part = v->type == VehicleType::Train ? Train::From(v)->decouple_part : 0;
						std::string dispatch_num = v->GetActiveDispatchServiceNumber();
						by_order[{v->cur_real_order_index, returns_home, decouple_part, std::string_view(v->fixed_service_number), std::move(dispatch_num), v->service_number_suppressed}].push_back(
								{v, usable, v->current_order.IsAnyLoadingType(), v->timetable_start != 0, v->timetable_start.base(), v->current_order_time, v->lateness_counter, v->index});
					}
					/* When enough looping vehicles share this plan, each vehicle only needs
					 * two circuits (visit 0 boarding + full alighting) because later visits
					 * are superseded by the other shared vehicles. */
					const uint shared_circuits = active_looping >= keep_per_order + 1 ? 2 : 3;
					for (const Vehicle *v : external_vehicles) expand_vehicle(v, 3);
					for (auto &[key, candidates] : by_order) {
						if (candidates.size() > keep_per_order) {
							std::partial_sort(candidates.begin(), candidates.begin() + keep_per_order, candidates.end(),
									[](const SharedCandidate &a, const SharedCandidate &b) {
										if (a.usable != b.usable) return a.usable > b.usable;
										if (a.loading != b.loading) return a.loading > b.loading;
										if (a.has_timetable_start != b.has_timetable_start) return a.has_timetable_start < b.has_timetable_start;
										if (a.has_timetable_start && a.timetable_start != b.timetable_start) return a.timetable_start < b.timetable_start;
										if (a.order_time != b.order_time) return a.order_time > b.order_time;
										if (a.lateness != b.lateness) return a.lateness < b.lateness;
										return a.id < b.id;
									});
							candidates.resize(keep_per_order);
						}
						const uint circuits = std::get<1>(key) ? 3 : shared_circuits;
						for (const SharedCandidate &c : candidates) expand_vehicle(c.v, circuits);
					}
				} else {
					for (const Vehicle *v = front; v; v = v->NextShared()) {
						if (!v->IsPrimaryVehicle() || (v->type == VehicleType::Road && !RoadVehicle::From(v)->IsBus())) continue;
						expand_vehicle(v, 3);
					}
				}
	}
	this->indexed_stations[si] = true;
	this->station_mask[si] = this->mask_version;
	auto &options = this->boardings[si];
	if (!this->station_stale[si]) return options;
	this->station_stale[si] = false;
	/* Two departures can never exceed the two-per-service-number cap. */
	if (options.size() <= 2) return options;
		using Key = std::tuple<OrderListID, VehicleOrderID, std::string_view>;
		std::map<Key, std::vector<std::pair<int64_t, size_t>>> departures;
		using UnscheduledKey = std::tuple<OrderListID, VehicleOrderID, std::string_view, bool, bool>;
		using UnscheduledRank = std::tuple<bool, uint8_t, int64_t, VehicleID, size_t>;
		std::map<UnscheduledKey, std::pair<UnscheduledRank, UnscheduledRank>> unscheduled;
		std::vector<bool> keep(options.size(), true);
		std::map<std::tuple<OrderListID, VehicleOrderID, int, int64_t>, size_t> exclusive;
		bool dropped = false;
		for (size_t i = 0; i < options.size(); ++i) {
			const auto &option = options[i];
			const Service &service = this->services[option.service];
			const auto &call = service.calls[option.call];
			const Vehicle *v = Vehicle::Get(service.train);
			/* The forecast is a snapshot of this tick. A vehicle removed since then
			 * can even have its id reused by a unit that carries no orders, so the
			 * entry has to be revalidated before anything dereferences it. */
			if (v == nullptr || v->orders == nullptr) {
				keep[i] = false;
				dropped = true;
				continue;
			}
			/* Buses and untimed shared vehicles are also capped to at most two calls
			 * per (plan, order, number, timed) so high-frequency fleets do not bloat
			 * station boarding lists. */
			if (!call.timed || v->type == VehicleType::Road ||
					(v->orders->GetTimetableDurationIncomplete() == 0 && !v->vehicle_flags.Test(VehicleFlag::ScheduledDispatch))) {
				const std::string_view number = v->type == VehicleType::Road ? std::string_view{} : std::string_view(call.number);
				const OrderList *home = v->IsExecutingSchedule() ? v->GetPrimaryOrderList() : nullptr;
				const bool returns_home = home != nullptr && home != v->orders && home->GetNumOrders() != 0;
				/* Unlike exclusive dispatch slots, these ranks cannot be
				 * disqualified by another group. Keep just the best two. */
				UnscheduledRank rank{!call.here, call.visit, call.departure, service.train, i};
				const UnscheduledRank empty{true, UINT8_MAX, INT64_MAX, VehicleID::Invalid(), SIZE_MAX};
				auto [entry, inserted] = unscheduled.try_emplace({call.schedule, call.order, number, call.timed, returns_home}, rank, empty);
				if (!inserted) {
					auto &[first, second] = entry->second;
					if (rank < first) std::swap(rank, first);
					if (rank < second) std::swap(rank, second);
					if (std::get<4>(rank) != SIZE_MAX) {
						keep[std::get<4>(rank)] = false;
						dropped = true;
					}
				}
				continue;
			}
			if (call.slot >= 0 && v->orders->GetNumVehicles() > 1) {
				auto [it, inserted] = exclusive.try_emplace({call.schedule, call.order, call.dispatch, call.slot}, i);
				if (!inserted) {
					const BoardingCall &other = options[it->second];
					const Service &other_service = this->services[other.service];
					const Call &other_call = other_service.calls[other.call];
					if (std::tie(call.slot_ready, service.train, call.section) <
							std::tie(other_call.slot_ready, other_service.train, other_call.section)) {
						keep[it->second] = false;
						it->second = i;
					} else {
						keep[i] = false;
					}
				}
			}
			/* The key references the service's own number, which outlives this pass. */
			departures[{call.schedule, call.order, std::string_view(call.number)}].emplace_back(call.departure, i);
		}
		for (auto &[key, calls] : departures) {
			std::erase_if(calls, [&](const auto &entry) { return !keep[entry.second]; });
			if (calls.size() <= 2) continue;
			std::partial_sort(calls.begin(), calls.begin() + 2, calls.end());
			for (auto it = calls.begin() + 2; it != calls.end(); ++it) keep[it->second] = false;
			dropped = true;
		}
	if (!dropped) return options;
	size_t result = 0;
	for (size_t i = 0; i < options.size(); ++i) {
		if (keep[i]) options[result++] = options[i];
	}
	options.resize(result);
	return options;
}

size_t PassengerServices::BoardingCall::NextVisit(const std::vector<Call> &calls) const
{
	if (this->next_visit == SIZE_MAX) {
		const auto order = calls[this->call].order;
		const auto again = std::find_if(calls.begin() + this->call + 1, calls.end(), [order](const Call &c) { return c.order == order && c.board; });
		this->next_visit = again - calls.begin();
	}
	return this->next_visit;
}

int64_t PassengerRouteCost::Score(int64_t minute, uint64_t reference) const
{
	/* At most ten minutes of mileage penalty. Scale by the same OD distance
	 * for every contender, and bound the multiplication for long journeys. */
	const uint64_t direct = std::max<uint64_t>(1, reference);
	const uint64_t excess = std::min(this->distance - std::min(this->distance, direct), direct);
	return this->arrival + this->connection_risk + static_cast<int64_t>(excess * (10 * minute) / direct);
}

uint64_t PassengerServices::RouteLength(size_t route) const
{
	uint64_t total = 0;
	for (size_t i = route; i != 0;) {
		const auto &leg = this->ride_sections[i - 1];
		if (leg.total_distance != UINT64_MAX) {
			total += leg.total_distance;
			break;
		}
		total += PassengerServices::GetRouteDistances(this->isolated).Between(*leg.board, *leg.end_call);
		i = leg.previous;
	}
	this->ride_sections[route - 1].total_distance = total;
	return total;
}

static constexpr uint MAX_PASSENGER_RIDES = 4;

/** Ticks between the background sales of one platform. Also how long a sale may
 * trust an earlier answer of "nothing to sell". */
static constexpr uint PASSENGER_SALE_INTERVAL = 256;

struct PassengerReachSlot {
	uint64_t tick = UINT64_MAX;
	StationID from = StationID::Invalid();
	uint64_t used = 0;
	uint waiting_count = 0;
	size_t packet_groups = 0;
	bool exact = false;
	std::vector<uint16_t> remaining;
};

/** One sale asks about the same platform repeatedly, and boarding passes at other
 * stations would otherwise repeat the whole relaxation. Keep a handful of origins
 * per tick instead of a single global slot. */
static constexpr size_t PASSENGER_REACH_SLOTS = 8;
static std::array<PassengerReachSlot, PASSENGER_REACH_SLOTS> _reach_slots;
static uint64_t _reach_clock = 0;

void PassengerServices::ClearTickTimetable(bool clear_misses)
{
	InvalidatePassengerForecastPlans();
	if (clear_misses) {
		for (Station *st : Station::Iterate()) st->passenger_misses.clear();
	}
	_tick_timetable.reset();
	_tick_timetable_tick = UINT64_MAX;
	_route_distances.Clear();
	PassengerSeatInventory::ClearTick();
	auto reset_plan_stops = [](PassengerPlanStops &cache) {
		cache.tick = UINT64_MAX;
		cache.order_pools = 0;
		cache.station_count = 0;
		cache.stop_begin.clear();
		cache.stop_data.clear();
		cache.serves_stations.clear();
		cache.passenger_plans.clear();
		cache.passenger_stops.clear();
		cache.edges.clear();
		cache.line_begin.clear();
		cache.line_data.clear();
	};
	reset_plan_stops(_plan_stops);
	reset_plan_stops(_gui_plan_stops);
	for (auto &slot : _reach_slots) {
		slot.tick = UINT64_MAX;
		slot.from = StationID::Invalid();
		slot.used = 0;
		slot.waiting_count = 0;
		slot.packet_groups = 0;
		slot.exact = false;
		slot.remaining.clear();
	}
	_reach_clock = 0;
}

void PassengerServices::InvalidateOrderListTimings(OrderListID schedule)
{
	if (schedule == OrderListID::Invalid()) return;
	InvalidatePassengerForecastPlan(schedule);
	_route_distances.plans.erase(schedule);
	_gui_route_distances.plans.erase(schedule);
}

bool PassengerServices::IsRouteDistanceCached(OrderListID schedule, bool isolated)
{
	const RouteDistances &distances = GetRouteDistances(isolated);
	return distances.plans.find(schedule) != distances.plans.end();
}

void PassengerServices::PrimeRouteDistancesForTest(OrderListID schedule, bool isolated)
{
	Call board, end;
	board.schedule = end.schedule = schedule;
	board.order = 0;
	end.order = 1;
	GetRouteDistances(isolated).Between(board, end);
}

/** The order/destination topology changed: drop every route hint and forecast. */
void PassengerServices::InvalidateStructure()
{
	for (Station *st : Station::Iterate()) {
		st->passenger_routes.clear();
		st->passenger_misses.clear();
	}
	ClearTickTimetable();
}

struct PassengerReachResult {
	bool grown = false; ///< The plan mask gained an entry, so station lists must rebuild.
	const std::vector<uint16_t> *remaining = nullptr; ///< Null when the ride budget cannot bound the search.
};

static PassengerReachResult PreparePassengerReach(std::vector<bool> &reach_useful, StationID from, PassengerReachSlot *isolated_slot = nullptr)
{
	const uint64_t now = _state_ticks.base();
	const PassengerPlanStops &index = PlanStops(isolated_slot != nullptr);
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	const Station *station = Station::GetIfValid(from);
	const uint waiting_count = station != nullptr && cargo != INVALID_CARGO && station->goods[cargo].data != nullptr ?
			station->goods[cargo].ConstCargoList().TotalCount() : 0;
	const size_t packet_groups = station != nullptr && cargo != INVALID_CARGO && station->goods[cargo].data != nullptr ?
			station->goods[cargo].ConstCargoList().Packets()->size() : 0;

	PassengerReachSlot *slot = isolated_slot;
	if (slot == nullptr) {
		for (auto &candidate : _reach_slots) {
			if (candidate.tick != now || candidate.from != from) continue;
			if (candidate.waiting_count != waiting_count || candidate.packet_groups != packet_groups) {
				slot = &candidate;
				break;
			}
			candidate.used = ++_reach_clock;
			return {false, candidate.exact ? &candidate.remaining : nullptr};
		}
		if (slot == nullptr) {
			for (auto &candidate : _reach_slots) {
				if (candidate.tick != now) { slot = &candidate; break; }
			}
		}
		if (slot == nullptr) {
			slot = &*std::min_element(_reach_slots.begin(), _reach_slots.end(),
					[](const PassengerReachSlot &a, const PassengerReachSlot &b) { return a.used < b.used; });
		}
	}
	slot->tick = now;
	slot->from = from;
	slot->used = isolated_slot == nullptr ? ++_reach_clock : 0;
	slot->waiting_count = waiting_count;
	slot->packet_groups = packet_groups;
	slot->exact = false;

	const size_t stations = Station::GetPoolSize();
	slot->remaining.assign(stations, UINT16_MAX);
	bool buyer_is_a_stop = false;
	if (station != nullptr && cargo != INVALID_CARGO && station->goods[cargo].data != nullptr) {
		for (const auto &[via, packets] : *station->goods[cargo].ConstCargoList().Packets()) {
			for (const CargoPacket *packet : packets) {
				if (!Station::IsValidID(packet->passenger_destination)) continue;
				const size_t at = packet->passenger_destination.base();
				slot->remaining[at] = 0;
				if (at < index.passenger_stops.size() && index.passenger_stops[at]) buyer_is_a_stop = true;
			}
		}
	}

	/* Order plans loop, so a few relaxation rounds give the minimum ride count. */
	/* External markets and destinations that are not a stop of any plan cannot
	 * seed the relaxation. Keep every plan then: pruning would be a false
	 * negative, and the mask can never narrow again this tick. */
	if (!buyer_is_a_stop) {
		if (std::ranges::all_of(reach_useful, [](bool v) { return v; })) return {false, nullptr};
		std::fill(reach_useful.begin(), reach_useful.end(), true);
		return {true, nullptr};
	}
	slot->exact = true;
	for (uint round = 1; round < MAX_PASSENGER_RIDES; ++round) {
		for (const auto &[edge_from, edge_to] : index.edges) {
			if (edge_from >= slot->remaining.size() || edge_to >= slot->remaining.size()) continue;
			const uint16_t via = slot->remaining[edge_to];
			if (via != UINT16_MAX && via + 1 < slot->remaining[edge_from]) slot->remaining[edge_from] = via + 1;
		}
	}
	/* A plan is usable once any of its stops can still reach a waiting
	 * destination within the ride budget. The mask accumulates for the tick, so
	 * a later origin only ever adds plans and never invalidates station lists. */
	bool grown = false;
	for (const OrderListID id : index.passenger_plans) {
		const size_t plan = id.base();
		if (plan < reach_useful.size() && reach_useful[plan]) continue;
		for (uint32_t i = index.stop_begin[plan]; i < index.stop_begin[plan + 1]; ++i) {
			const size_t s = index.stop_data[i].base();
			if (s < slot->remaining.size() && slot->remaining[s] < MAX_PASSENGER_RIDES) {
				if (plan < reach_useful.size()) reach_useful[plan] = true;
				grown = true;
				break;
			}
		}
	}
	return {grown, &slot->remaining};
}

const PassengerServices::Connection *PassengerServices::FindConnection(StationID from, StationID to, bool interchange_only, bool held, Query *query) const
{
	/* Intermediate stops still participate in every connection. Only compare
	 * complete itineraries at destinations requested in this station sale. */
	const std::vector<Demand> *buyers = nullptr;
	if (!interchange_only && _settings_game.linkgraph.passenger_through_fares) {
		auto [it, fresh] = this->waiting_destinations.try_emplace(from);
		auto &wanted = it->second;
		if (fresh) {
			wanted.resize(this->timetable->stations);
			const auto cargo = GetCargoTypeByLabel(CT_PASSENGERS);
			for (const auto &[via, packets] : *Station::Get(from)->goods[cargo].ConstCargoList().Packets()) {
				for (const CargoPacket *packet : packets) {
					const auto id = packet->passenger_destination.base();
					if (id < wanted.size()) wanted[id] = std::max(wanted[id], packet->through_fare < 0 ? Demand::NeedsQuote : Demand::Prepaid);
				}
			}
		}
		const Demand request = held ? Demand::Prepaid : Demand::NeedsQuote;
		if (wanted[to.base()] < request) {
			wanted[to.base()] = request;
			if (!fresh) this->ClearConnections();
		}
		buyers = &wanted;
	}
	PassengerReachSlot isolated_reach_slot;
	const std::vector<uint16_t> *reach = nullptr;
	if (!interchange_only) {
		const PassengerReachResult prepared = PreparePassengerReach(this->timetable->reach_useful, from, this->isolated ? &isolated_reach_slot : nullptr);
		if (prepared.grown) ++this->timetable->mask_version;
		reach = prepared.remaining;
	}
	/* A probe only asks whether one ride from this origin reaches `to`, which is
	 * exactly the first round the full search for the same origin enumerates.
	 * Answer it from that list instead of expanding the station a second time. */
	if (interchange_only) {
		auto full = this->one_ride.find(from);
		if (full != this->one_ride.end() && to.base() < this->timetable->stations) {
			const auto leg = full->second.find(to);
			return leg == full->second.end() ? nullptr : &leg->second;
		}
	}
	auto [cache, inserted] = this->connections.try_emplace(std::pair{from, interchange_only});
	auto &destinations = cache->second.destinations;
	/* A destination already answered by this cache costs one flat lookup, not a
	 * walk through the per-station tree and the fare bookkeeping. */
	const uint32_t resolved_key = (uint32_t{to.base()} << 1) | (held ? 1u : 0u);
	if (!inserted) {
		auto hit = cache->second.resolved.find(resolved_key);
		if (hit != cache->second.resolved.end()) return hit->second.has_value() ? &hit->second.value() : nullptr;
	}
	auto first_leg = [](const Connection &c) { return std::pair{c.train, c.alight}; };
	auto time_rank = [](const Connection &c) { return std::tuple{c.arrival, c.board->departure, c.train, c.alight}; };
	auto unknown_rank = [](const Connection &c) { return std::tuple{c.stops, c.board->visit, c.board->departure, c.train, c.alight}; };
	if (inserted) {
		/* Allow time to leave the arriving train and reach the connecting platform.
		 * Both forecasts are offsets from the same simulation tick. */
		const int64_t ticks_per_minute = std::max<uint16_t>(1, _settings_game.game_time.ticks_per_minute);
		const int64_t minimum_connection = 10 * ticks_per_minute;
			/* Keep the fastest two distinct first legs per ride count. The runner-up
			 * is used by the station tooltip. A shorter forecast with more changes
			 * must reach the final comparison even when a direct train exists. */
			struct Options {
				std::array<Connection, 2> timed{};
				Connection untimed{};
				std::vector<Connection> offers;
				std::vector<Connection> nearby_transfers;
				std::unique_ptr<std::array<Connection, 2>> ordinary;
			};
			struct Label {
				VehicleID last = VehicleID::Invalid();
				int64_t time = -1;
				VehicleID first = VehicleID::Invalid();
				const Call *board = nullptr;
				StationID alight = StationID::Invalid();
				uint stops = 0, rides = 0;
				size_t route = 0;
				uint32_t bus_margin = 0;
				bool priced = false;
			};
			using Arrivals = std::array<Label, 2>;
			struct SearchScratch {
				std::vector<std::vector<std::pair<uint, Options>>> options;
				std::vector<Arrivals> arrivals;
				std::vector<uint8_t> queued;
				std::vector<std::pair<StationID, Arrivals>> frontier;
				std::vector<StationID> next;
				std::vector<size_t> touched_options;
				std::vector<size_t> touched_arrivals;
			};
			static SearchScratch shared_scratch;
			SearchScratch local_scratch;
			SearchScratch &scratch = this->isolated ? local_scratch : shared_scratch;
			const size_t count = this->timetable->stations;
			/* A ticket identifies the boarding call and the alighting station.
			 * It cannot keep a passenger aboard through an earlier delivery there.
			 * Do not quote a later visit as a cheaper ride on the same departure. */
			std::vector<size_t> delivered(count, 0);
			size_t departure_id = 0;
			if (scratch.options.size() < count) scratch.options.resize(count);
			if (!interchange_only) {
				if (scratch.arrivals.size() < count) scratch.arrivals.resize(count);
				if (scratch.queued.size() < count) scratch.queued.resize(count, 0);
			}
			scratch.touched_options.clear();
			scratch.touched_arrivals.clear();
			scratch.frontier.clear();
			scratch.next.clear();
			auto &options = scratch.options;
			auto &arrivals = scratch.arrivals;
			auto &queued = scratch.queued;
			auto &frontier = scratch.frontier;
			auto &next = scratch.next;
			auto &touched_options = scratch.touched_options;
			auto &touched_arrivals = scratch.touched_arrivals;
			/* Only store stops actually reached by a first ride. The table is
			 * complete before interchange probes take pointers into it. */
			OneRide *one = interchange_only ? nullptr : &this->one_ride[from];
			/* Timed transfers that differ by only a few minutes can compete on mileage. */
			auto close_arrival = [&](int64_t earliest) { return earliest + std::max(3 * ticks_per_minute, earliest / 20); };
			auto record = [&](StationID station, const Connection &c, const RideSection &ride, bool priced) {
				/* Most candidates arrive in ride-count order. An earlier feeder retained at
				 * an interchange can also be revisited during a later round. */
				auto &rounds = options[station.base()];
				if (rounds.empty()) touched_options.push_back(station.base());
				if (rounds.empty() || rounds.back().first < c.rides) rounds.emplace_back(c.rides, Options{});
			auto tier = std::prev(rounds.end());
			if (tier->first != c.rides) {
				tier = std::lower_bound(rounds.begin(), tier, c.rides, [](const auto &entry, uint n) { return entry.first < n; });
				if (tier->first != c.rides) tier = rounds.emplace(tier, c.rides, Options{});
			}
			auto &by_ride = tier->second;
			bool keep_price = false;
			if (buyers && (*buyers)[station.base()] == Demand::NeedsQuote) {
				const auto &fastest = by_ride.timed[0];
				const auto &shortest = by_ride.untimed;
				keep_price = c.arrival >= 0 ?
						!fastest.board || c.arrival <= fastest.arrival + std::max(minimum_connection, fastest.arrival / 5) :
						!shortest.board || std::tie(c.stops, c.board->visit) <= std::tie(shortest.stops, shortest.board->visit);
				if (keep_price && priced) {
					by_ride.offers.push_back(c);
				} else if (keep_price) {
					const bool timed = c.arrival >= 0;
					if (!by_ride.ordinary) by_ride.ordinary = std::make_unique<std::array<Connection, 2>>();
					auto &ordinary = (*by_ride.ordinary)[timed];
					keep_price = !ordinary.board || (timed ? time_rank(c) < time_rank(ordinary) : unknown_rank(c) < unknown_rank(ordinary));
					if (keep_price) ordinary = c;
				}
			}
			/* Runs on the same plan can share their entire measured path. There is
			 * no distance comparison to do for another occurrence of that path. */
			auto same_path = [&](const Connection &other) {
				const RideSection &leg = this->ride_sections[other.route - 1];
				return leg.previous == ride.previous && leg.board->schedule == ride.board->schedule &&
						leg.board->order == ride.board->order && leg.end_call->order == ride.end_call->order;
			};
			if (c.arrival < 0) {
				auto &other = by_ride.untimed;
				const bool earlier = !other.board || (c.rides > 1 && c.board->visit != other.board->visit ?
						c.board->visit < other.board->visit : unknown_rank(c) < unknown_rank(other));
				if (other.board && c.rides > 1 && c.board->visit == other.board->visit && !same_path(other)) {
					by_ride.nearby_transfers.push_back(earlier ? other : c);
					if (!earlier) return true;
				}
				if (!earlier) return keep_price;
				other = c;
				return true;
			}
			auto &pair = by_ride.timed;
			bool keep_distance = false;
			if (c.rides > 1 && pair[0].board) {
				const bool earlier = time_rank(c) < time_rank(pair[0]);
				const Connection &later = earlier ? pair[0] : c;
				if (later.arrival <= close_arrival(earlier ? c.arrival : pair[0].arrival) && !same_path(pair[0])) {
					by_ride.nearby_transfers.push_back(later);
					keep_distance = !earlier;
				}
			}
			auto &slot = !pair[0].board || first_leg(c) == first_leg(pair[0]) ? pair[0] : pair[1];
			if (slot.board && time_rank(c) >= time_rank(slot)) return keep_price || keep_distance;
			slot = c;
			if (pair[1].board && time_rank(pair[1]) < time_rank(pair[0])) std::swap(pair[0], pair[1]);
			return true;
		};
			auto improves = [](int64_t time, int64_t old) { return time >= 0 && (old < 0 || time < old); };
			/* A search for the first interchange stops after one vehicle. It has
			 * no next round to seed, even at a station with thousands of buyers. */
			frontier.emplace_back(from, Arrivals{});
			/* A journey cannot spend more rides than the budget the reach mask was
			 * built for. Without an exact mask the frontier is left unbounded. */
		const uint max_rides = reach != nullptr ? MAX_PASSENGER_RIDES : UINT_MAX;
		for (uint rides = 1; !frontier.empty(); ++rides) {
			if (rides > max_rides) break;
		for (const auto &[station, labels] : frontier) {
			const Station *frontier_st = Station::GetIfValid(station);
			if (frontier_st == nullptr || (rides > 1 && frontier_st->external_city != UINT16_MAX)) continue; // The city terminal has no transfer platform.
				std::optional<bool> second_feeder_shorter;
				for (const auto &boarding : this->timetable->At(station)) {
					const size_t i = boarding.call;
					const Service &service = this->timetable->services[boarding.service];
					const Call &board = service.calls[i];
					/* Same-tick vehicle removal can free an id for reuse by a unit
					 * without orders; never build a journey on that entry. */
					const Vehicle *train = Vehicle::Get(service.train);
					if (train == nullptr || train->orders == nullptr) continue;
					if (query && rides == 1 && query->earliest > 0 && (!board.timed || board.departure < query->earliest)) {
						continue;
					}
					const Label *feeder = labels[0].last == service.train ? &labels[1] : &labels[0];
					/* Two feeders can catch the very same departure. An earlier arrival at
					 * the interchange alone need not justify the longer ride. */
					if (feeder == &labels[0] && labels[1].board && labels[1].last != service.train && board.timed && !board.headway) {
						auto can_connect = [&](const Label &l) {
							return l.time >= 0 && l.time + minimum_connection + l.bus_margin <= board.departure;
						};
						if (can_connect(labels[1])) {
							if (!can_connect(*feeder) || labels[1].rides < feeder->rides) {
								feeder = &labels[1];
							} else if (labels[1].rides == feeder->rides) {
								if (!second_feeder_shorter.has_value()) second_feeder_shorter = this->RouteLength(labels[1].route) < this->RouteLength(feeder->route);
								if (*second_feeder_shorter) feeder = &labels[1];
							}
						}
					}
					const Label &incoming = *feeder;
					if (rides > 1 && incoming.board == nullptr) continue;
					const auto &calls = service.calls;
					const bool timed = board.timed && (rides == 1 || incoming.time >= 0);
					const int64_t ready = rides == 1 ? 0 : incoming.time + minimum_connection + incoming.bus_margin;
					if (rides > 1 && timed && board.departure < ready) {
						continue;
					}
					const int64_t bus_wait = !board.here && board.headway > 0 ?
							std::max<int64_t>(0, ready + board.headway / 2 - board.departure) : 0;
					size_t repeat = i;
					size_t next_query_arrival = i + 1;
					++departure_id;
					const uint known = this->inventory ? this->inventory->FirstKnownFullSection(service.train, board.section) : UINT_MAX;
					uint available_until = known;
					if (!this->banned_sections.empty()) {
						const auto ban = this->banned_sections.find(service.train);
						if (ban != this->banned_sections.end() && ban->second < available_until) available_until = ban->second;
					}
					uint repeat_available_until = UINT_MAX;
					for (size_t j = i + 1; j < calls.size(); ++j) {
						const Call &stop = calls[j];
						if (stop.station == station || stop.station == from) break;
						if (stop.alight) {
							const int64_t time = timed && stop.timed ? stop.arrival + bus_wait : -1;
							if (rides > 1 && time < 0) {
								if (repeat == i) {
									repeat = boarding.NextVisit(calls);
									if (this->inventory && repeat < calls.size()) repeat_available_until = this->inventory->FirstKnownFullSection(service.train, calls[repeat].section);
								}
								if (repeat + j - i >= calls.size() || calls[repeat + j - i].order != stop.order ||
										calls[repeat + j - i].section > repeat_available_until) {
									break;
								}
							} else if (stop.section > available_until) {
								/* Alighting at the first full section's origin still fits. A later untimed
								 * transfer can use the next occurrence, so keep examining those stops. */
								if (stop.must_leave) break;
								continue;
							}
							/* A repeated stop may still improve a transfer. Skip construction only
							 * if neither the destination nor the next round can use this call. */
							const size_t to_station = stop.station.base();
							const bool offer = interchange_only || (stop.deliver && (!query || stop.station == to) &&
									(!buyers || (*buyers)[to_station] != Demand::None) && (query || delivered[to_station] != departure_id));
							Label *improved = nullptr;
							if (!interchange_only) {
								auto &pair = arrivals[to_station];
								auto &slot = pair[0].last == service.train || pair[0].board == nullptr ? pair[0] : pair[1];
								if (slot.board == nullptr || improves(time, slot.time)) improved = &slot;
							}
							if (!offer && improved == nullptr) {
								if (stop.must_leave) break;
								continue;
							}
							const auto offset = rides > 1 && time < 0 ? repeat - i : 0;
							bool retain_section = false;
							const Label label{service.train, time, rides == 1 ? service.train : incoming.first,
									rides == 1 ? &board : incoming.board, rides == 1 ? stop.station : incoming.alight,
									static_cast<uint>(j - i) + incoming.stops, 1 + incoming.rides, this->ride_sections.size() + 1, board.headway / 4, incoming.priced || service.priced};
							const RideSection ride{service.train, calls[i + offset].section, calls[j + offset].section, incoming.route, &board, &stop, label.priced};
							if (offer) {
								Connection c{label.first, label.alight, time, label.board, label.rides, label.stops, label.route};
								delivered[to_station] = departure_id;
								retain_section = record(stop.station, c, ride, label.priced && !interchange_only);
								if (query && stop.station == to && j >= next_query_arrival) {
									query->routes.push_back(label.route);
									retain_section = true;
									/* A train can execute several stop orders without leaving the platform.
									 * Advertise the first permitted arrival for this boarding only. */
									const Vehicle *v = train;
									if (v->type == VehicleType::Train && stop.order < v->GetNumOrders() &&
											v->GetOrder(stop.order) != nullptr && v->GetOrder(stop.order)->IsType(OT_GOTO_STATION) &&
											Company::Get(v->owner)->settings.remain_if_next_order_same_station) {
										next_query_arrival = j + 1;
										while (next_query_arrival < calls.size()) {
											const auto &next = calls[next_query_arrival];
											const auto &prev = calls[next_query_arrival - 1];
											if (next.station != to || next.section != prev.section + 1 ||
													next.order >= v->GetNumOrders() || v->GetOrder(next.order) == nullptr ||
													!v->GetOrder(next.order)->IsType(OT_GOTO_STATION)) break;
											++next_query_arrival;
										}
									}
								}
							}
							if (improved != nullptr) {
								auto &pair = arrivals[to_station];
								const bool was_empty = pair[0].board == nullptr && pair[1].board == nullptr;
								if (was_empty) touched_arrivals.push_back(to_station);
								retain_section = true;
								*improved = label;
								if (pair[1].board != nullptr && improves(pair[1].time, pair[0].time)) std::swap(pair[0], pair[1]);
								if (!queued[to_station]) {
									const uint16_t left = (reach != nullptr && to_station < reach->size()) ? (*reach)[to_station] : UINT16_MAX;
									if (max_rides == UINT_MAX || left <= max_rides - rides) {
										queued[to_station] = 1;
										next.push_back(stop.station);
									}
								}
							}
							if (retain_section) this->ride_sections.push_back(ride);
							if (one != nullptr && rides == 1 && retain_section && stop.station.base() < count) {
								one->try_emplace(stop.station, Connection{label.first, label.alight, time, label.board, label.rides, label.stops, label.route});
							}
						}
						if (stop.must_leave) break;
					}
				}
			}
			if (interchange_only) break;
			frontier.clear();
				for (StationID station : next) {
					frontier.emplace_back(station, arrivals[station.base()]);
					queued[station.base()] = 0;
				}
				next.clear();
			}
			for (size_t idx : touched_arrivals) arrivals[idx] = Arrivals{};
			destinations.reserve(touched_options.size());
			for (size_t i : touched_options) {
				auto &by_rides = options[i];
				const StationID station{static_cast<uint16_t>(i)};
			int64_t fastest = INT64_MAX;
			const Connection *quickest = nullptr;
			for (const auto &[rides, choices] : by_rides) {
				if (choices.timed[0].board && choices.timed[0].arrival < fastest) {
					fastest = choices.timed[0].arrival;
					quickest = &choices.timed[0];
				}
			}
			/* Wait + ride time is measured from now in simulation ticks. Use the
			 * game's clock, never a client's personal display preference. */
			auto arrival_limit = [&](uint rides) {
				if (fastest == INT64_MAX) return fastest;
				return fastest + (rides == 1 ? std::max(15 * ticks_per_minute, fastest / 4) : std::max(8 * ticks_per_minute, fastest / 10));
			};
			const Connection *best = nullptr, *unknown = nullptr;
			for (const auto &[rides, choices] : by_rides) {
				if (choices.untimed.board && !unknown) unknown = &choices.untimed;
				if (!choices.timed[0].board || choices.timed[0].arrival > arrival_limit(rides)) continue;
				best = &choices.timed[0];
				break; // First feasible ride count within the one end-to-end budget.
			}
			if (unknown && (!best || unknown->rides < best->rides)) best = unknown;
			if (!best) continue;
			const int64_t earliest_in_tier = best->arrival;
			const int64_t close_limit = std::min(arrival_limit(best->rides), close_arrival(earliest_in_tier));
				auto &destination = destinations[station.base()];
			destination.close_limit = close_limit;
			if (best->rides > 1) {
				for (auto &[rides, choices] : options[i]) {
					if (rides != best->rides) continue;
					destination.nearby = std::move(choices.nearby_transfers);
					std::erase_if(destination.nearby, [&](const Connection &c) {
						return earliest_in_tier < 0 ? c.arrival >= 0 || c.board->visit != best->board->visit :
								c.arrival < 0 || c.arrival > close_limit;
					});
					break;
				}
			}
			/* Preserve exactly the native transfer tier. Price the remaining alternatives
			 * only when a waiting passenger actually requests this destination. */
			for (auto &[rides, choices] : options[i]) {
				if (rides != best->rides || choices.offers.empty()) continue;
				const auto start = earliest_in_tier;
				auto within_budget = [&](const Connection &c) {
					return c.arrival <= std::min(arrival_limit(rides), start + std::max(minimum_connection, start / 5));
				};
				auto eligible_offer = [&](const Connection &c) {
					if (start >= 0) return c.arrival >= 0 && within_budget(c);
					return c.arrival < 0 && c.board->visit == best->board->visit &&
							(rides > 1 || c.stops == best->stops);
				};
				std::erase_if(choices.offers, [&](const Connection &c) { return !eligible_offer(c); });
				if (!choices.offers.empty()) {
					if (choices.ordinary) {
						const auto &ordinary = (*choices.ordinary)[start >= 0];
						if (ordinary.board && eligible_offer(ordinary)) choices.offers.push_back(ordinary);
					}
					this->fare_offers[{from, station}] = std::move(choices.offers);
				}
			}
			auto &selected = destination.selected = *best;
			if (!quickest) continue;
			/* A full faster route can overturn the preferred transfer count. If a
			 * direct train already won, removing that competitor only widens its lead. */
			if (best->rides > 1) selected.fastest_route = quickest->route;
			destination.fastest_leg = first_leg(*quickest);
			destination.fastest_arrival = fastest;
			for (const auto &[rides, choices] : by_rides) {
				for (const Connection &other : choices.timed) {
					if (other.board && first_leg(other) != destination.fastest_leg && (destination.other_arrival < 0 ||
							other.arrival < destination.other_arrival)) destination.other_arrival = other.arrival;
				}
			}
				selected.alternative_arrival = first_leg(selected) == destination.fastest_leg ? destination.other_arrival : fastest;
			}
			for (size_t i : touched_options) options[i].clear();
		}
		auto result = destinations.find(to.base());
	if (result == destinations.end()) {
		cache->second.resolved[resolved_key] = std::nullopt;
		return nullptr;
	}
	auto &destination = result->second;
	auto &selected = destination.selected;
	if (interchange_only) return &selected;
	/* The frontier reaches many stations nobody in this batch is travelling to.
	 * Resolve and cache mileage only when this particular destination is used. */
	if (!destination.nearby.empty()) {
		const size_t benchmark = selected.fastest_route;
		const int64_t minute = std::max<uint16_t>(1, _settings_game.game_time.ticks_per_minute);
		const uint reference = PassengerFareDistance(*Station::Get(from), *Station::Get(to));
		auto rank = [&](const Connection &c) {
			const uint64_t length = this->RouteLength(c.route);
			/* A clockless service has no reliable arrival to score. */
			int64_t risk = 0;
			if (c.arrival >= 0) {
				for (size_t i = c.route; i != 0;) {
					const auto &leg = this->ride_sections[i - 1];
					if (!leg.previous) break;
					const auto &prev = this->ride_sections[leg.previous - 1];
					const int64_t gap = leg.board->departure - prev.end_call->arrival;
					/* A tight connection costs at most five extra minutes.
					 * The hard minimum is checked when building the path. */
					risk += std::clamp<int64_t>(15 * minute - gap, 0, 5 * minute);
					i = leg.previous;
				}
			}
			const int64_t score = c.arrival < 0 ? 0 : PassengerRouteCost{c.arrival, length, risk}.Score(minute, reference);
			return std::pair{score, length};
		};
		auto best = rank(selected);
		for (const Connection &c : destination.nearby) {
			const auto other = rank(c);
			if (other < best || (other == best && (c.arrival < 0 ?
					unknown_rank(c) < unknown_rank(selected) : time_rank(c) < time_rank(selected)))) {
				selected = c;
				best = other;
			}
		}
		selected.fastest_route = benchmark;
		selected.alternative_arrival = first_leg(selected) == destination.fastest_leg ? destination.other_arrival : destination.fastest_arrival;
		destination.nearby.clear();
	}
	const auto key = std::pair{from, to};
	auto pending = this->fare_offers.find(key);
	if (!held && pending != this->fare_offers.end()) {
		const int64_t start = selected.arrival;
		const int64_t minute = std::max<uint16_t>(1, _settings_game.game_time.ticks_per_minute);
		const uint direct_distance = PassengerFareDistance(*Station::Get(from), *Station::Get(to));
		const int32_t reference = ReferenceFare(direct_distance);
		auto score = [&](const Connection &c) {
			const int64_t price = c.quoted_fare < 0 ? reference : c.quoted_fare;
			return (start < 0) ? price : c.arrival + price * std::max(10 * minute, start / 4) / std::max(1, reference);
		};
		const Connection native = selected;
		selected.quoted_fare = this->Quote(this->ride_sections[native.route - 1], from, to);
		for (auto &c : pending->second) {
			if (native.rides > 1 && c.arrival <= destination.close_limit && this->RouteLength(c.route) > this->RouteLength(native.route)) continue;
			c.quoted_fare = this->Quote(this->ride_sections[c.route - 1], from, to);
			if (score(c) < score(selected)) selected = c;
		}
		if (selected.route != native.route) {
			this->prepaid_alternatives[key] = native;
			selected.alternative_arrival = native.arrival;
			selected.fastest_route = native.fastest_route;
		}
		this->fare_offers.erase(pending);
	}
	const Connection *answer = &selected;
	if (held) {
		auto original = this->prepaid_alternatives.find(key);
		if (original != this->prepaid_alternatives.end()) answer = &original->second;
	}
	cache->second.resolved[resolved_key] = answer != nullptr ? std::optional<Connection>(*answer) : std::nullopt;
	return answer;
}

/** A sale can exhaust a section shared by many itineraries. Recheck just the
 * selected rides before repeating a station-wide search for an alternative. */
bool PassengerServices::SelectedRouteIsFull(StationID from, StationID to, bool interchange, PassengerSeatInventory &seats, bool held) const
{
	if (from == to || !this->Serves(from) || !this->Serves(to)) return false;
	const auto *choice = this->FindConnection(from, to, interchange, held);
	if (!choice) return false;
	auto full = [&](size_t route) {
		while (route != 0) {
			const RideSection &leg = this->ride_sections[route - 1];
			const uint limit = seats.FirstFullSection(leg.train, leg.start);
			if (leg.end > limit) {
				/* Record the obstruction so the rebuilt search skips just this
				 * stretch instead of rediscovering the same full section. */
				auto [it, fresh] = this->banned_sections.try_emplace(leg.train, limit);
				if (!fresh && limit < it->second) it->second = limit;
				return true;
			}
			route = leg.previous;
		}
		return false;
	};
	return full(choice->route) || (choice->fastest_route != choice->route && full(choice->fastest_route));
}

std::string PassengerServices::PublicNumber(const Vehicle &, const Call &call)
{
	/* The shared forecast resolves fixed numbers, dispatch route IDs and number
	 * change orders once per call. No live order pointer is kept in the cache. */
	return call.number;
}

PassengerJourney PassengerServices::Choose(StationID from, StationID to, std::string *service_number, bool interchange_only, PassengerRouteHint *hint, bool held) const
{
	if (service_number != nullptr) service_number->clear();
	if (from == to || !this->Serves(from) || !this->Serves(to)) return {};
	/* Forecast optimistically for unexamined trains. Each rejected itinerary reveals
	 * a full section for the next search. Only the returned route needs a complete
	 * seat check, which avoids rebuilding seat inventories for the entire network. */
	/* The search already refuses sections with no room left, so the extra
	 * endpoint check is only needed when a sale moved seats since this cache
	 * was validated. Rechecking every call rebuilt the whole network search. */
	const uint64_t seats_revision = this->inventory ? this->inventory->Revision() : 0;
	const auto cache_key = std::pair{from, interchange_only};
	auto validated = this->connection_revision.find(cache_key);
	if (this->inventory && (validated == this->connection_revision.end() || validated->second != seats_revision)) {
		/* A vetting pass belongs to one seat state: a sale moved seats, so any
		 * section previously ruled out has to be judged again. */
		this->banned_sections.clear();
		for (uint guard = 0; guard < 64; ++guard) {
			if (!this->SelectedRouteIsFull(from, to, interchange_only, *this->inventory, held)) break;
			this->ClearConnections();
		}
		this->connection_revision[cache_key] = seats_revision;
	}
	const Connection *connection = this->FindConnection(from, to, interchange_only, held);
	if (!connection) return {};
	PassengerJourney best{connection->train, connection->alight, connection->board->here, connection->arrival,
			connection->alternative_arrival, static_cast<VehicleOrderID>(connection->board->order), connection->board->visit, connection->quoted_fare, {}};
	const RideSection &last = this->ride_sections[connection->route - 1];
	if (!held && !interchange_only && last.priced) best.quoted_fare = this->Quote(last, from, to, &best.quoted_shares, &best.quoted_distance, &best.quoted_pending);
	if (hint && best.arrival >= 0 && connection->rides >= 1 && connection->rides <= 4) {
		hint->destination = to;
		hint->tick = _scaled_tick_counter;
		hint->legs = connection->rides;
		size_t route = connection->route;
		for (uint i = hint->legs; i-- > 0;) {
			const RideSection &leg = this->ride_sections[route - 1];
			const Vehicle *v = Vehicle::Get(leg.train);
			/* Use only the current circuit; the same order can be tomorrow's train. */
			if (v == nullptr || v->orders == nullptr || leg.start >= v->GetNumOrders() || leg.board->visit != 0) { hint->legs = 0; break; }
			hint->vehicle[i] = v->index;
			hint->schedule[i] = v->orders->index;
			hint->cursor[i] = v->cur_real_order_index;
			hint->board[i] = leg.board->order;
			hint->leave[i] = (v->cur_real_order_index + leg.end) % v->GetNumOrders();
			route = leg.previous;
		}
	}
	const Call *boarding_call = connection->board;
	const Vehicle *best_vehicle = Vehicle::Get(best.train);
	if (best_vehicle != nullptr && best_vehicle->type == VehicleType::Road) {
		/* The plan identifies direction and alighting stop. The downstream rail
		 * number is informational until the group actually reaches the station. */
		const RideSection *next = nullptr;
		for (size_t index = connection->route; index != 0;) {
			const auto &ride = this->ride_sections[index - 1];
			if (ride.previous == 0) {
				best.bus_via = (ride.board + 1)->station;
				const Vehicle *downstream = next != nullptr ? Vehicle::Get(next->train) : nullptr;
				if (service_number && downstream != nullptr && downstream->type == VehicleType::Train) {
					*service_number = PublicNumber(*downstream, *next->board);
				}
				break;
			}
			next = &ride;
			index = ride.previous;
		}
	} else if (service_number && best_vehicle != nullptr) {
		*service_number = PublicNumber(*best_vehicle, *boarding_call);
	}
	if (boarding_call) {
		best.visit = boarding_call->visit;
		best.schedule = boarding_call->schedule;
	}
	return best;
}

const PassengerServices::Service &PassengerServices::ReplayCache::GetService(const Vehicle &v, bool refresh)
{
	if (!this->isolated && !refresh && _tick_timetable != nullptr && _tick_timetable_tick == static_cast<uint64_t>(_state_ticks.base())) {
		if (auto hit = _tick_timetable->service_by_vehicle.find(v.index.base()); hit != _tick_timetable->service_by_vehicle.end()) {
			return _tick_timetable->services[hit->second];
		}
	}
	auto [it, fresh] = this->services.try_emplace(v.index);
	if (fresh || refresh) it->second = ForecastService(&v, GetCargoTypeByLabel(CT_PASSENGERS), this->isolated);
	return it->second;
}

/** Correct an inherited fixed number only when the booked departure can still be identified.
 * A dispatch-slot ticket keeps its sold number until the usual validity check. */
std::string_view PassengerServices::ReplayCache::BookedNumber(const PassengerTicket &ticket, StationID station)
{
	const Vehicle *v = Vehicle::GetIfValid(ticket.train);
	if (v == nullptr || v->orders == nullptr || v->orders->index != ticket.schedule || ticket.call >= v->GetNumOrders()) return ticket.number;
	const Order *order = v->GetOrder(ticket.call);
	if (order->GetServiceNumberMode() != 0 || PassengerStop(*order) != station) return ticket.number;
	const auto &calls = this->GetService(*v).calls;
	const uint section = BoardSection(*v, ticket.call, ticket.visit);
	auto it = std::ranges::lower_bound(calls, section, {}, &Call::section);
	if (it == calls.end() || it->section != section || it->station != station || !it->board) return ticket.number;
	if (!it->number.empty()) return it->number;
	return ticket.number;
}

/** Shared orders can forecast the same exclusive future slot for several trains.
 * Recheck the rolling sale window when reusing a previously suggested journey. */
bool PassengerServices::ReplayCache::CanSellSharedDeparture(const Vehicle &vehicle, const Call &board)
{
	/* Aircraft and ships reserve seats like trains; a bus ticket still only
	 * carries a direction, but all of them are identified by vehicle id. */
	if (vehicle.type != VehicleType::Train && vehicle.type != VehicleType::Aircraft && vehicle.type != VehicleType::Ship) return true;
	if (vehicle.orders->GetNumVehicles() <= 1 ||
			(vehicle.orders->GetTimetableDurationIncomplete() == 0 && !vehicle.vehicle_flags.Test(VehicleFlag::ScheduledDispatch))) return true;
	auto [it, inserted] = this->shared_departures.try_emplace({vehicle.index, board.order}, true);
	if (!inserted) return it->second;
	const auto number = PublicNumber(vehicle, board);
	uint earlier = 0;
	bool precedes_vehicle = true;
	for (const Vehicle *v = vehicle.FirstShared(); v; v = v->NextShared()) {
		if (v == &vehicle) precedes_vehicle = false;
		const Service &service = this->GetService(*v);
		const auto &calls = service.calls;
		for (uint visit = 0; visit < 2; ++visit) {
			const uint section = BoardSection(*v, board.order, visit);
			auto c = std::ranges::lower_bound(calls, section, {}, &Call::section);
			if (c == calls.end() || c + 1 == calls.end() || c->section != section || !c->board || !c->timed) continue;
			if (board.slot >= 0 && c->dispatch == board.dispatch &&
					c->slot == board.slot &&
					std::tie(c->slot_ready, v->index, c->section) < std::tie(board.slot_ready, vehicle.index, board.section)) return it->second = false;
			if ((c->departure < board.departure || (precedes_vehicle && c->departure == board.departure)) && PublicNumber(*v, *c) == number && ++earlier >= 2) return it->second = false;
		}
	}
	return true;
}

/** Replay only the proposed calls. Recompute times, direction, transfer margin,
 * public number and availability from live vehicles before selling any seats. */
PassengerJourney PassengerServices::ReplayCache::Choose(const PassengerRouteHint &hint, StationID from, PassengerSeatInventory &seats, std::string &number, bool station_sale, bool held)
{
	PassengerJourney first;
	int64_t ready = 0;
	const StationID origin = from;
	ItineraryFare fare{};
	const bool priced = !held && _settings_game.linkgraph.passenger_through_fares;
	for (uint leg = 0; leg < hint.legs; ++leg) {
		const Vehicle *v = Vehicle::GetIfValid(hint.vehicle[leg]);
		if (!v || !v->orders || v->orders->index != hint.schedule[leg] || v->cur_real_order_index != hint.cursor[leg] ||
				!IsPassengerCarrier(*v)) return {};
		/* Several destinations can reuse the same live timetable during one sale.
		 * Rebuild during boarding, where the space on the vehicle can change. */
		const Service &service = this->GetService(*v, !station_sale);
		auto board = std::ranges::find(service.calls, hint.board[leg], &Call::order);
		if (board == service.calls.end() || !board->timed || !board->board || board->station != from ||
				board->visit != 0 || board->departure < ready || !this->CanSellSharedDeparture(*v, *board)) return {};
		auto end = board + 1;
		for (; end != service.calls.end(); ++end) {
			if (end->station == from || end->station == origin) return {};
			if (end->order == hint.leave[leg]) break;
			if (end->must_leave) return {};
		}
		if (end == service.calls.end() || !end->timed || !end->alight ||
				(leg + 1 == hint.legs && (!end->deliver || end->station != hint.destination)) ||
				end->section > seats.FirstFullSection(v->index, board->section)) return {};
		if (leg == 0) {
			first.train = v->index;
			first.schedule = board->schedule;
			first.alight = end->station;
			first.board_order = board->order;
			first.boarding_now = board->here;
			if (v->type == VehicleType::Road) first.bus_via = (board + 1)->station;
		}
		/* A bus ticket is identified by its direction, so the public number only
		 * comes from clocked services: rail, air and water. */
		if (v->type != VehicleType::Road && (leg == 0 || first.bus_via != StationID::Invalid())) number = PublicNumber(*v, *board);
		const int64_t wait = board->here ? 0 : std::max<int64_t>(0, ready + board->headway / 2 - board->departure);
		first.arrival = end->arrival + wait;
		if (priced) {
				const auto length = PassengerServices::GetRouteDistances(this->isolated).Between(*board, *end);
			if (length > UINT32_MAX - first.quoted_distance) return {};
			const bool timetabled = end->untimed_travel_steps == board->untimed_travel_steps && end->travel_time_cum > board->travel_time_cum;
			const bool measured = end->unmeasured_travel_steps == board->unmeasured_travel_steps && end->travel_time_cum > board->travel_time_cum;
			const uint64_t travel_time = measured ? static_cast<uint64_t>(end->travel_time_cum - board->travel_time_cum) :
					length * PassengerFareReferenceTicks();
			fare.AddLeg(*v, board->schedule, end->station, static_cast<uint>(length), travel_time, timetabled, true);
			first.quoted_distance += static_cast<uint>(length);
		}
		ready = first.arrival + 10 * std::max<uint16_t>(1, _settings_game.game_time.ticks_per_minute) + board->headway / 4;
		from = end->station;
	}
	if (priced) first.quoted_fare = fare.Finish(&first.quoted_shares, &first.quoted_pending);
	return first;
}

/** Validate the exact boarding call and the remaining ride before allowing a ticket to be used. */
bool PassengerBoarding::IsTicketValid(const PassengerTicket &ticket, StationID destination)
{
	const StationID station = this->station;
	const Vehicle *train = Vehicle::GetIfValid(ticket.train);
	if (train == nullptr || !IsPassengerCarrier(*train) || train->vehstatus.Any({VehState::Stopped, VehState::Crashed}) ||
			train->orders == nullptr || train->orders->index != ticket.schedule) return false;

	/* A ticket reserves a call and a seat interval. Updating measured travel or dwell
	 * time elsewhere on the shared list does not cancel that reservation. */

	const Order *board = train->GetOrder(ticket.call);
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	if (this->inventory.Capacity(*train) == 0 || board == nullptr || PassengerStop(*board) != station || board->GetCargoLoadType(cargo) == OrderLoadType::NoLoad) return false;
	const bool current_call = ticket.visit == 0 && train->cur_real_order_index == ticket.call;
	if (current_call && IsPassengerBoardingAt(*train, station)) {
		if (!PassengerLoadingOpen(*train) || train->GetActiveServiceNumber() != ticket.number) return false;
	} else if (board->GetServiceNumberMode() == 1) {
		if (board->GetServiceNumber() != ticket.number) return false;
	} else if (current_call && train->current_order.IsType(OT_GOTO_STATION) && train->current_order.GetDestination() == station &&
			board->GetServiceNumberMode() == 0 && !(train->vehicle_flags.Test(VehicleFlag::ScheduledDispatch) && board->IsScheduledDispatchOrder(true))) {
		/* An inherited number is already known on this approach, including for tickets loaded from older saves. */
		if (train->GetActiveServiceNumber() != ticket.number) return false;
	}

	/* Packets sharing this call and alighting stop use the same order suffix
	 * throughout one sale. Check the current number and train above for each ticket. */
	const uint64_t key = (uint64_t{ticket.train.base()} << 33) | (uint64_t{ticket.call} << 17) |
			(uint64_t{ticket.alight.base()} << 1) | (ticket.alight == destination);
	auto [entry, fresh] = this->valid_rides.try_emplace(key, false);
	if (!fresh) return entry->second;
	/* Seats follow the order plan across split and couple orders. */
	const uint limit = train->GetNumOrders();
	for (uint i = 1; i < limit; ++i) {
		const VehicleOrderID index = (ticket.call + i) % train->GetNumOrders();
		const Order *o = train->GetOrder(index);
		if (IsPassengerAdministrativeOrder(*o) || o->IsType(OT_DECOUPLE) || o->IsType(OT_WAIT_COUPLE) || o->IsType(OT_GOTO_COUPLE) || o->IsType(OT_IMPLICIT)) continue;
		/* A ticket issued across a through depot is still valid on the next coach's review. */
		if (IsPassengerThroughDepot(*o, PassengerDepotStopsVehicle(*train))) continue;
		if (!o->IsType(OT_GOTO_STATION) && !o->IsType(OT_GOTO_WAYPOINT) && !o->IsExternalTripOrder()) return false;
		const StationID stop = PassengerStop(*o);
		if (stop == StationID::Invalid()) { if (o->IsExternalTripOrder()) return false; continue; }
		if (stop == station) return false;
		const auto unload = o->GetCargoUnloadType(cargo);
		if (stop == ticket.alight && unload != OrderUnloadType::NoUnload) return entry->second = stop != destination || unload != OrderUnloadType::Transfer;
		if (unload == OrderUnloadType::Transfer || unload == OrderUnloadType::Unload) return false;
	}
	return false;
}

void PassengerBoarding::InvalidateSeatChoices(bool reopened)
{
	this->tickets.clear();
	this->prepaid_tickets.clear();
	this->interchange_tickets.clear();
	/* Selling the last seat on one section cannot create a new connection.
	 * Recheck a cached interchange when it is requested. A cancellation can
	 * open a previously unreachable path, so it also invalidates negative results. */
	if (reopened) {
		this->interchange_by_origin.clear();
		this->onward_hops.clear();
	}
}

/** The answer an earlier sale of this platform gave for the same destination. It stands
 * while the timetable is unchanged and the refresh interval has not passed. An answer
 * from this very tick is not reused: a sale can still free seats later in its own run. */
static const PassengerSaleMiss *FindPassengerSaleMiss(StationID from, StationID stop, bool interchange, bool held)
{
	const auto &misses = Station::Get(from)->passenger_misses;
	const auto found = misses.find({stop, static_cast<uint8_t>((interchange ? 1 : 0) | (held ? 2 : 0))});
	if (found == misses.end()) return nullptr;
	const PassengerSaleMiss &miss = found->second;
	if (miss.tick >= _scaled_tick_counter ||
			_scaled_tick_counter - miss.tick >= PASSENGER_SALE_INTERVAL) {
		return nullptr;
	}
	return &miss;
}

const PassengerTicket &PassengerBoarding::TicketFor(StationID stop, bool interchange, bool held)
{
	auto &cache = interchange ? this->interchange_tickets : held ? this->prepaid_tickets : this->tickets;
	auto [it, inserted] = cache.try_emplace(stop);
	if (inserted && IsPassengerTerminal(*Station::Get(stop)) && (!interchange || Station::Get(stop)->external_city == UINT16_MAX)) {
		auto &ticket = it->second;
		/* Waiting-list groups return to every sale of their platform. Search again
		 * only once the services changed or the background interval has passed. */
		if (this->station_sale) {
			if (const PassengerSaleMiss *miss = FindPassengerSaleMiss(this->station, stop, interchange, held)) {
				ticket = miss->ticket;
				return it->second;
			}
		}
		auto &routes = Station::Get(this->station)->passenger_routes;
		PassengerJourney choice;
		if (!interchange) {
			auto found = routes.find(stop);
			if (found != routes.end() && _scaled_tick_counter - found->second.tick < 512) {
				choice = this->replays.Choose(found->second, this->station, this->inventory, ticket.number, this->station_sale, held);
			}
		}
		if (choice.train == VehicleID::Invalid()) {
			if (!this->services) this->services.emplace();
			PassengerServices *planner = &*this->services;
			if (planner->SelectedRouteIsFull(this->station, stop, interchange, this->inventory, held)) {
				if (!this->limited) this->limited.emplace(this->inventory, *this->services);
				planner = &*this->limited;
			}
			PassengerRouteHint hint{};
			choice = planner->Choose(this->station, stop, &ticket.number, interchange, interchange ? nullptr : &hint, held);
			if (!interchange) {
				if (!held || routes.find(stop) == routes.end()) {
					routes.erase(stop);
					if (hint.legs != 0 && routes.size() >= 256) std::erase_if(routes, [](const auto &r) { return _scaled_tick_counter - r.second.tick >= 512; });
					if (hint.legs != 0 && routes.size() < 256) routes.emplace(stop, hint);
				}
			}
			if (planner != &*this->services && choice.train == VehicleID::Invalid()) ticket.rebooking = PassengerRebooking::Full;
		}
		ticket.quoted_fare = choice.quoted_fare;
		ticket.quoted_distance = choice.quoted_distance;
		ticket.quoted_pending = choice.quoted_pending;
		ticket.quoted_shares = std::move(choice.quoted_shares);
		if (choice.bus_via != StationID::Invalid()) {
			ticket.bus_via = choice.bus_via;
			ticket.alight = choice.alight;
			ticket.rebooking = PassengerRebooking::Bus;
			ticket.reviewed = true;
		} else if (const Vehicle *train = Vehicle::GetIfValid(choice.train); train != nullptr) {
			ticket.train = train->index;
			ticket.schedule = choice.schedule;
			ticket.call = choice.board_order;
			ticket.visit = choice.visit;
			ticket.capacity = this->inventory.Capacity(*train);
			ticket.alight = choice.alight;
			ticket.timetable_duration = train->orders->GetTimetableDurationIncomplete();
			ticket.untimed = choice.arrival < 0;
		}
			if (this->station_sale) {
				const auto key = std::pair{stop, static_cast<uint8_t>((interchange ? 1 : 0) | (held ? 2 : 0))};
				auto &misses = Station::Get(this->station)->passenger_misses;
				if (ticket.train == VehicleID::Invalid() && ticket.bus_via == StationID::Invalid()) {
					PassengerSaleMiss miss;
					miss.tick = _scaled_tick_counter;
					miss.ticket = ticket;
					misses[key] = std::move(miss);
				} else {
					misses.erase(key);
				}
			}
	}
	return it->second;
}

/** Lets a sale leave out the groups an earlier sale already found nothing for, so a
 * sliced pass spends its budget on groups nobody has priced yet. */
bool PassengerBoarding::RecentSaleMiss(StationID stop, bool held) const
{
	return FindPassengerSaleMiss(this->station, stop, false, held) != nullptr;
}

/** Follow the same origin-specific links used at unloading. On a shortest path, ride as far
 * as possible on the first train. A missing onward link never becomes a ticket to nowhere. */
StationID PassengerBoarding::FindInterchange(StationID origin, StationID destination)
{
	if (!this->services) this->services.emplace();
	if (!this->services->Serves(this->station)) return StationID::Invalid();
	auto [it, inserted] = this->interchange_by_origin.try_emplace(origin);
	auto &alight = it->second;
	if (!inserted) {
		auto found = alight.find(destination);
		if (found == alight.end() || found->second == StationID::Invalid()) return StationID::Invalid();
		const auto &ride = this->TicketFor(found->second, true);
		if (ride.train != VehicleID::Invalid() || ride.rebooking == PassengerRebooking::Bus) return found->second;
		alight.clear();
	}
	{
		const auto cargo = GetCargoTypeByLabel(CT_PASSENGERS);
		std::vector<StationID> queue{this->station};
		alight.emplace(this->station, StationID::Invalid());
		for (size_t i = 0; i < queue.size(); ++i) {
			const auto at = queue[i];
			const auto &flows = Station::Get(at)->goods[cargo].ConstFlows();
			auto flow = flows.find(origin);
			if (flow == flows.end()) continue;
			StationID through = alight.at(at);
			bool checked_train = at == this->station;
			for (const auto &share : *flow) {
				if (share.first > flow->GetUnrestricted()) break;
				const StationID next = share.second;
				if (!Station::IsValidID(next)) continue;
				if (alight.contains(next)) continue;
				if (!checked_train) {
					const auto &ride = this->TicketFor(at, true);
					if (ride.train != VehicleID::Invalid() || ride.rebooking == PassengerRebooking::Bus) through = at;
					checked_train = true;
				}
				alight.emplace(next, through);
				queue.push_back(next);
			}
		}
	}
	auto result = alight.find(destination);
	return result == alight.end() ? StationID::Invalid() : result->second;
}

/** A transferred passenger can outlive the flow calculated for their original
 * station. Use a current unrestricted passenger link towards their destination
 * only if a real service can take them to that interchange. Among shortest
 * paths, prefer one with a bookable first leg. Share the search across this sale. */
StationID PassengerBoarding::FindOnwardHop(StationID destination)
{
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	const GoodsEntry &from = Station::Get(this->station)->goods[cargo];
	const GoodsEntry &to = Station::Get(destination)->goods[cargo];
	const LinkGraph *graph = LinkGraph::GetIfValid(from.link_graph);
	if (graph == nullptr || from.link_graph != to.link_graph || from.node >= graph->Size() || to.node >= graph->Size()) return StationID::Invalid();
	if (!this->onward_hops.empty()) {
		const auto next = this->onward_hops[to.node];
		if (next == StationID::Invalid()) return next;
		const auto &ride = this->TicketFor(next, true);
		if (ride.train != VehicleID::Invalid() || ride.rebooking == PassengerRebooking::Bus) return next;
	}
	{
		this->onward_hops.assign(graph->Size(), StationID::Invalid());
		std::vector<uint> distance(graph->Size(), UINT_MAX);
		std::vector<NodeID> queue{from.node};
		bool can_depart = false;
		distance[from.node] = 0;
		for (size_t i = 0; i < queue.size(); ++i) {
			if (i != 0 && !can_depart) break;
			const NodeID at = queue[i];
			if (i != 0 && Station::Get((*graph)[at].Station())->IsExternalMarket()) continue;
			graph->IterateEdgesFromNode(at, [&](NodeID, NodeID next, LinkGraph::ConstEdge edge) {
				if (edge.Capacity() == 0 || edge.LastUnrestrictedUpdate() == EconTime::INVALID_DATE || distance[next] < distance[at] + 1) return;
				if (distance[next] == UINT_MAX) {
					distance[next] = distance[at] + 1;
					queue.push_back(next);
				}
				if (this->onward_hops[next] != StationID::Invalid()) return;
				if (at == from.node) {
					const StationID stop = (*graph)[next].Station();
					const auto &ride = this->TicketFor(stop, true);
					if (ride.train != VehicleID::Invalid() || ride.rebooking == PassengerRebooking::Bus) {
						this->onward_hops[next] = stop;
						can_depart = true;
					}
				} else {
					this->onward_hops[next] = this->onward_hops[at];
				}
			});
		}
	}
	return this->onward_hops[to.node];
}

/** Directed passenger links from an interchange, shared by all destinations
 * in this sale. The graph is evidence of onward service, not a seat reservation. */
uint PassengerBoarding::OnwardDistance(StationID from, StationID to, uint max_hops)
{
	const auto cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	const auto &a = Station::Get(from)->goods[cargo];
	const auto &b = Station::Get(to)->goods[cargo];
	const auto *graph = LinkGraph::GetIfValid(a.link_graph);
	if (!graph || a.link_graph != b.link_graph || a.node >= graph->Size() || b.node >= graph->Size()) return UINT_MAX;
	auto [it, fresh] = this->onward_distances.try_emplace(from);
	auto &[dist, queue, cursor] = it->second;
	if (fresh) {
		dist.assign(graph->Size(), UINT16_MAX);
		dist[a.node] = 0;
		queue.push_back(a.node);
	}
	/* Once the nearer platform needs N links, exploring more than N links
	 * from the old interchange cannot change the comparison. Later buyers
	 * resume the same breadth-first search only if they need to go farther. */
	while (dist[b.node] == UINT16_MAX && cursor < queue.size() && dist[queue[cursor]] < max_hops) {
		const NodeID at = queue[cursor++];
		if (Station::Get((*graph)[at].Station())->IsExternalMarket()) continue;
		graph->IterateEdgesFromNode(at, [&](NodeID, NodeID next, LinkGraph::ConstEdge edge) {
			if (dist[next] != UINT16_MAX || edge.Capacity() == 0 || edge.LastUnrestrictedUpdate() == EconTime::INVALID_DATE) return;
			dist[next] = dist[at] + 1;
			queue.push_back(next);
		});
	}
	return dist[b.node] == UINT16_MAX || dist[b.node] > max_hops ? UINT_MAX : dist[b.node];
}

PassengerBoarding::LaterStop PassengerBoarding::BetterInterchange(const PassengerTicket &ticket, StationID destination, uint &start)
{
	LaterStop best{ticket.alight, 0, false};
	const Vehicle *train = Vehicle::GetIfValid(ticket.train);
	if (!train || !IsPassengerCarrier(*train) || ticket.call >= train->GetNumOrders() || destination == ticket.alight) return best;
	auto [it, fresh] = this->later_stops.try_emplace(std::tuple{ticket.train, ticket.call, ticket.alight});
	auto &stops = it->second;
	if (fresh) {
		const uint orders = train->GetNumOrders();
		const auto cargo = GetCargoTypeByLabel(CT_PASSENGERS);
		std::set<StationID> visited{this->station};
		const uint limit = orders;
		for (uint offset = 1; offset < limit; ++offset) {
			const auto call = (ticket.call + offset) % orders;
			if (call == 0 && train->IsExecutingSchedule() && train->GetPrimaryOrderList() != train->orders) break;
			const Order &order = *train->GetOrder(call);
			/* Split and couple orders are transparent: seats follow the plan. */
			if (IsPassengerThroughDepot(order, PassengerDepotStopsVehicle(*train)) || IsPassengerAdministrativeOrder(order) ||
					order.IsType(OT_GOTO_WAYPOINT) || order.IsType(OT_DECOUPLE) ||
					order.IsType(OT_WAIT_COUPLE) || order.IsType(OT_GOTO_COUPLE) || order.IsType(OT_IMPLICIT)) continue;
			if (!order.IsType(OT_GOTO_STATION) && !order.IsExternalTripOrder()) break;
			const auto stop = PassengerStop(order);
			if (!Station::IsValidID(stop)) { if (order.IsExternalTripOrder()) break; continue; }
			if (!visited.insert(stop).second) break; // Do not sell a trip around the return loop.
			const auto unload = order.GetCargoUnloadType(cargo);
			if (unload != OrderUnloadType::NoUnload && (stop == ticket.alight || !stops.empty())) {
				stops.push_back({stop, offset, unload != OrderUnloadType::Transfer});
			}
			if (unload == OrderUnloadType::Transfer || unload == OrderUnloadType::Unload || order.IsExternalTripOrder()) break;
		}
	}
	if (stops.size() < 2) return best;
	const uint board = BoardSection(*train, ticket.call, ticket.visit);
	start = board + stops.front().offset;
	const uint limit = this->inventory.FirstFullSection(ticket.train, start);
	const auto &dest = *Station::Get(destination);
	uint distance = PassengerFareDistance(*Station::Get(ticket.alight), dest);
	uint hops = UINT_MAX;
	for (auto later = std::next(stops.begin()); later != stops.end() && board + later->offset <= limit; ++later) {
		if (later->station == destination) {
			if (later->deliver) best = *later;
			break;
		}
		const Station &candidate = *Station::Get(later->station);
		const uint remaining = PassengerFareDistance(candidate, dest);
		if (remaining >= distance || candidate.IsExternalMarket()) continue;
		const uint onward = this->OnwardDistance(later->station, destination, hops);
		if (onward >= hops) continue;
		if (best.station == ticket.alight && this->OnwardDistance(ticket.alight, destination, onward) <= onward) continue;
		best = *later;
		hops = onward;
		distance = remaining;
	}
	if (best.station != ticket.alight) best.offset += board;
	return best;
}

const PassengerTicket &PassengerBoarding::FallbackTicket(StationID stop, StationID destination)
{
	const auto &short_leg = this->TicketFor(stop, true);
	uint start;
	const auto best = this->BetterInterchange(short_leg, destination, start);
	if (best.station == short_leg.alight) return short_leg;
	this->extended_ticket = short_leg;
	this->extended_ticket.alight = best.station;
	return this->extended_ticket;
}

/** Only shorten a graph fallback when its unique shortest continuation would
 * take the passenger straight back to a stop on this very departure. */
static bool RequiresReturn(PassengerBoarding &sale, StationID from, StationID via, StationID destination)
{
	if (sale.OnwardDistance(from, via, 1) != 1) return false;
	const uint hops = sale.OnwardDistance(from, destination, UINT_MAX);
	if (hops == UINT_MAX || hops < 2 || sale.OnwardDistance(via, destination, hops - 1) != hops - 1) return false;

	const auto &goods = Station::Get(from)->goods[GetCargoTypeByLabel(CT_PASSENGERS)];
	const LinkGraph &graph = *LinkGraph::Get(goods.link_graph);
	bool alternative = false;
	graph.IterateEdgesFromNode(goods.node, [&](NodeID, NodeID next, LinkGraph::ConstEdge edge) {
		if (alternative || edge.Capacity() == 0 || edge.LastUnrestrictedUpdate() == EconTime::INVALID_DATE) return;
		const StationID other = graph[next].Station();
		if (other != via && sale.OnwardDistance(other, destination, hops - 1) < hops) alternative = true;
	});
	return !alternative;
}

/** A hint identifies orders, not available seats or a guaranteed connection.
 * Check the next occurrence for an untimed feeder. For a timed feeder, carry
 * forward the transfer margins used by FindConnection. No onward seat is sold. */
static std::optional<int64_t> LocalConnectionArrival(PassengerBoarding &sale, const PassengerForecastCall &stop, StationID destination, const PassengerTicket &incoming, uint count)
{
	StationID from = stop.station;
	const int64_t margin = 10 * std::max<uint16_t>(1, _settings_game.game_time.ticks_per_minute);
	if (!incoming.untimed && (!stop.timed || stop.arrival < 0)) return std::nullopt;
	int64_t ready = stop.arrival + margin;
	const auto &routes = Station::Get(from)->passenger_routes;
	auto it = routes.find(destination);
	if (it == routes.end()) return std::nullopt;
	const PassengerRouteHint &hint = it->second;
	if (hint.destination != destination || hint.legs == 0 || hint.legs > std::size(hint.vehicle)) return std::nullopt;
	std::set<StationID> seen{sale.station, incoming.alight, from};
	for (uint i = 0; i < hint.legs; ++i) {
		/* A boarding-time refresh would also invalidate the incoming calls
		 * while the caller is inspecting them. Never transfer to that same vehicle. */
		if (hint.vehicle[i] == incoming.train) return std::nullopt;
		const Vehicle *service = Vehicle::GetIfValid(hint.vehicle[i]);
		if (!service || (service->type != VehicleType::Road && service->type != VehicleType::Train) ||
				!IsPassengerCarrier(*service) || service->orders->index != hint.schedule[i]) return std::nullopt;
		const auto &calls = sale.replays.Calls(*service, !sale.station_sale);
		auto board = std::ranges::find(calls, hint.board[i], &PassengerForecastCall::order);
		if (board == calls.end() || board->station != from || !board->board) return std::nullopt;
		if (incoming.untimed || !board->timed || board->departure < ready) {
			board = std::find_if(std::next(board), calls.end(), [&](const auto &call) {
				return call.order == hint.board[i] && call.station == from;
			});
			if (board == calls.end() || !board->board) return std::nullopt;
		}
		auto end = std::next(board);
		for (; end != calls.end(); ++end) {
			if (!seen.insert(end->station).second || board->ride_epoch != end->ride_epoch) return std::nullopt;
			if (end->order == hint.leave[i]) break;
			if (end->must_leave) return std::nullopt;
		}
		if (end == calls.end() || !end->alight || (i + 1 == hint.legs && !end->deliver) ||
				sale.inventory.SectionRoom(service->index, board->section, end->section) < count) return std::nullopt;
		if (!incoming.untimed) {
			if (!board->timed || !end->timed || end->arrival < board->departure) return std::nullopt;
			int64_t delay = 0;
			if (board->departure < ready) {
				/* A long feeder may outlast the local selling window. Project
				 * only a full cycle verified by the forecast kernel. The repeat's
				 * room above is an estimate, never a future reservation. */
				if (board->visit != 1) return std::nullopt;
				const auto forecast = ForecastPassengerVehicle(*service, GetCargoTypeByLabel(CT_PASSENGERS));
				if (!forecast || forecast->period <= 0) return std::nullopt;
				delay = (1 + (ready - board->departure - 1) / forecast->period) * forecast->period;
			}
			const int64_t wait = std::max<int64_t>(0, ready + board->headway / 2 - (board->departure + delay));
			ready = end->arrival + delay + wait + margin + board->headway / 4;
		}
		from = end->station;
	}
	if (from != destination) return std::nullopt;
	return incoming.untimed ? -1 : ready - margin;
}

StationID PassengerBoarding::EarlierInterchange(const PassengerTicket &ticket, StationID origin, StationID destination, uint count)
{
	const Vehicle *train = Vehicle::GetIfValid(ticket.train);
	if (!train || train->type != VehicleType::Train || !train->orders || train->cur_real_order_index >= train->GetNumOrders() ||
			train->orders->index != ticket.schedule || ticket.call >= train->GetNumOrders() ||
			!Station::IsValidID(ticket.alight) || ticket.alight == destination) return ticket.alight;

	const auto &calls = this->replays.Calls(*train, !this->station_sale);
	/* The same departure may serve thousands of groups. Resolve the legal
	 * prefix and the return proof once. During boarding, forecasts can change
	 * between coaches so use a private scratch list instead. */
	std::vector<size_t> scratch;
	auto *stops = &scratch;
	bool build = true;
	if (this->station_sale) {
		auto [it, inserted] = this->feeder_stops.try_emplace(FeederKey{ticket.train, ticket.call, ticket.visit, ticket.alight, destination, ticket.untimed});
		stops = &it->second;
		build = inserted;
	}
	if (build) {
		auto board = std::ranges::find(calls, BoardSection(*train, ticket.call, ticket.visit), &PassengerForecastCall::section);
		if (board == calls.end() || !board->board || board->order != ticket.call || board->station != this->station) return ticket.alight;
		std::set<StationID> visited{this->station};
		auto last = std::next(board);
		for (; last != calls.end(); ++last) {
			if (!visited.insert(last->station).second || last->ride_epoch != board->ride_epoch ||
					last->jumps != board->jumps || last->section >= board->section + train->GetNumOrders()) return ticket.alight;
			if (last->station == ticket.alight) break;
			if (last->alight && last->deliver && last->station == destination) {
				stops->push_back(last - calls.begin());
				return destination;
			}
			if (last->must_leave || Station::Get(last->station)->IsExternalMarket()) return ticket.alight;
		}
		if (last == calls.end() || !last->alight || (!ticket.untimed && (!board->timed || !last->timed))) return ticket.alight;

		const Station &far = *Station::Get(ticket.alight);
		if (far.passenger_routes.contains(destination)) return ticket.alight;
		const Station &dest = *Station::Get(destination);
		const uint distance = PassengerFareDistance(far, dest);
		for (auto stop = std::next(board); stop != last; ++stop) {
			if (!stop->alight || !Station::Get(stop->station)->passenger_routes.contains(destination)) continue;
			if (PassengerFareDistance(*Station::Get(stop->station), dest) >= distance) continue;
			if (RequiresReturn(*this, ticket.alight, stop->station, destination)) stops->push_back(stop - calls.begin());
		}
	}

	/* Hints are not reservations. Recheck every leg and group size against
	 * live inventory, even on a hit. Do not invent times for untimed routes. */
	StationID best = ticket.alight;
	std::optional<std::tuple<int64_t, uint, uint>> best_rank;
	for (size_t index : *stops) {
		const auto &stop = calls[index];
		if (stop.station == destination) return destination;
		if (stop.station == origin) continue;
		const auto arrival = LocalConnectionArrival(*this, stop, destination, ticket, count);
		if (!arrival) continue;
		const auto &station = *Station::Get(stop.station);
		const auto rank = std::tuple{*arrival, uint(station.passenger_routes.at(destination).legs), PassengerFareDistance(station, *Station::Get(destination))};
		if (!best_rank || rank < *best_rank) {
			best_rank = rank;
			best = stop.station;
		}
	}
	return best;
}

const PassengerTicket &PassengerBoarding::NextLeg(const CargoPacket &packet)
{
	const StationID dest = packet.passenger_destination;
	const auto &leg = this->TicketFor(dest, false, packet.through_fare >= 0);
	if (leg.train == VehicleID::Invalid() && leg.rebooking != PassengerRebooking::Full && leg.rebooking != PassengerRebooking::Bus) {
		StationID change = this->FindInterchange(packet.GetFirstStation(), dest);
		if (change == StationID::Invalid() || change == dest) {
			if (packet.GetFirstStation() == this->station || (packet.ticket.rebooking == PassengerRebooking::None && packet.through_fare < 0)) return leg;
			change = this->FindOnwardHop(dest);
			if (change == StationID::Invalid() || change == dest || change == packet.GetFirstStation()) return leg;
		}
		const auto &fallback = this->FallbackTicket(change, dest);
		if (fallback.alight != change || packet.through_fare < 0) return fallback;
		const auto earlier = this->EarlierInterchange(fallback, packet.GetFirstStation(), dest, packet.Count());
		if (earlier == change) return fallback;
		this->extended_ticket = fallback;
		this->extended_ticket.alight = earlier;
		return this->extended_ticket;
	}
	return leg;
}

/** Return the unsold part of a split group to the caller, which owns its station queue. */
CargoPacket *PassengerBoarding::CheckTicket(CargoPacket &packet, bool review_only)
{
	const StationID dest = packet.passenger_destination;
	if (!Station::IsValidID(dest) || dest == this->station) return nullptr;
	if (packet.ticket.train != VehicleID::Invalid()) {
		const Vehicle *train = Vehicle::GetIfValid(packet.ticket.train);
		if (this->station_sale) {
			const auto number = this->replays.BookedNumber(packet.ticket, this->station);
			if (number != packet.ticket.number) packet.ticket.number = number;
		}
		const bool valid_call = this->IsTicketValid(packet.ticket, dest);
		if (valid_call) {
			const uint capacity = this->inventory.Capacity(*train);
			/* Two bookings may now overlap even if the number of seats did not
			 * change. Reconcile them in issue order at the station sale. */
			if (!this->station_sale && packet.ticket.capacity == capacity) return nullptr;
			const uint retained = this->inventory.Retained(packet);
			if (retained == packet.Count()) {
				packet.ticket.capacity = capacity;
				/* Reviewed feeder tickets can predate a usable connection. Keep the
				 * booked departure and fare. Only release the redundant suffix when
				 * the passenger would otherwise have to return to an earlier stop. */
				if (this->station_sale && packet.HasThroughFare() && packet.ticket.quoted_fare < 0 &&
						packet.ticket.alight != dest && packet.GetFirstStation() != this->station) {
					const StationID earlier = this->EarlierInterchange(packet.ticket, packet.GetFirstStation(), dest, packet.Count());
					if (earlier != packet.ticket.alight) {
						if (!this->services) this->services.emplace();
						if (!this->services->HasItinerary(this->station, dest)) {
							this->inventory.ShortenReservation(packet, earlier);
							packet.ticket.reviewed = true;
							if (this->limited) this->limited->ClearConnections();
							this->InvalidateSeatChoices(true);
							return nullptr;
						}
					}
				}
				/* Old saves have unreviewed rail tickets. Keep a confirmed connecting
				 * itinerary and its fare. Only extend an incomplete transfer booking. */
				if (this->station_sale && !packet.ticket.reviewed) {
					packet.ticket.reviewed = true;
					if (packet.ticket.alight != dest && packet.ticket.quoted_fare < 0) {
						uint start;
						const auto best = this->BetterInterchange(packet.ticket, dest, start);
						if (best.station != packet.ticket.alight) {
							if (!this->services) this->services.emplace();
							if (!this->services->HasItinerary(this->station, dest)) {
								auto *rest = this->inventory.ExtendReservation(packet, best.station, start, best.offset);
								this->InvalidateSeatChoices();
								return rest;
							}
						}
					}
				}
				return nullptr;
			}
			/* The retained count is bookkeeping and can outlive a reduction of the
			 * packet; splitting off a negative amount would wrap the count. */
			if (retained > 0 && retained < packet.Count()) {
				CargoPacket *rest = packet.Split(packet.Count() - retained);
				if (rest != nullptr) {
					rest->SetPassengerTicket({});
					rest->ticket.rebooking = PassengerRebooking::ServiceChanged;
					packet.ticket.capacity = capacity;
					return rest;
				}
			}
		}
		const bool closed = train != nullptr && packet.ticket.visit == 0 && train->cur_real_order_index == packet.ticket.call &&
				train->last_station_visited == this->station && train->current_order.IsAnyLoadingType() &&
				!PassengerLoadingOpen(*train);
		/* Excess tickets were allocated zero places by Retained(). Dropping one
		 * must not replay the train's complete waiting list for every late buyer. */
		if (!valid_call && this->inventory.Cancel(packet, this->station_sale)) {
			if (this->limited) this->limited->ClearConnections();
			this->InvalidateSeatChoices(true);
		}
		PassengerTicket pending;
		pending.number = packet.ticket.number;
		pending.rebooking = closed ? PassengerRebooking::Departed : PassengerRebooking::ServiceChanged;
		this->inventory.SetSuppressInvalidation(true);
		packet.SetPassengerTicket(std::move(pending));
		this->inventory.SetSuppressInvalidation(false);
	}
	if (review_only) return nullptr;
	const PassengerTicket *replacement = &this->NextLeg(packet);
	if (replacement->rebooking == PassengerRebooking::Bus) {
		packet.SetPassengerTicket(*replacement);
		return nullptr;
	}
	if (replacement->train == VehicleID::Invalid()) {
		if (packet.ticket.rebooking == PassengerRebooking::Bus) {
			PassengerTicket pending;
			if (packet.GetFirstStation() != this->station) pending.rebooking = PassengerRebooking::Connection;
			packet.SetPassengerTicket(std::move(pending));
		}
		packet.ticket.reviewed = true;
		if (replacement->rebooking == PassengerRebooking::Full && packet.ticket.rebooking == PassengerRebooking::None) packet.ticket.rebooking = PassengerRebooking::Full;
		if (replacement->rebooking != PassengerRebooking::Full && packet.ticket.rebooking == PassengerRebooking::Full) packet.ticket.rebooking = PassengerRebooking::None;
		return nullptr;
	}
	const auto &t = *replacement;
	const uint room = this->inventory.Room(t.train, t.call, t.visit, t.alight);
	if (room == 0) return nullptr;
	CargoPacket *rest = nullptr;
	if (packet.Count() > room) {
		rest = packet.Split(packet.Count() - room);
		if (rest == nullptr) {
			packet.ticket.rebooking = PassengerRebooking::Full;
			return nullptr;
		}
		rest->ticket.rebooking = PassengerRebooking::Full;
	}
	this->inventory.Use(t.train, t.call, t.visit, t.alight, packet.Count(), &packet);
	this->inventory.SetSuppressInvalidation(true);
	packet.SetPassengerTicket(t);
	this->inventory.SetSuppressInvalidation(false);
	packet.ticket.reviewed = true;
	packet.LockThroughFare(*Station::Get(this->station));
	if (room == packet.Count()) this->InvalidateSeatChoices();
	return rest;
}

/** Sell to a platform as soon as its waiting list changes: a group arrives, or
 * released tickets need rebooking. The sale runs before vehicles load, never from
 * inside a cargo move, so a departing service always sees a fully priced platform. */
void RequestOnwardPassengerSale(Station &station)
{
	if (!_settings_game.linkgraph.passenger_ticketing) return;
	station.passenger_sale_requested = true;
}

void SellRequestedPassengerTickets()
{
	std::vector<StationID> requests;
	for (Station *st : Station::Iterate()) {
		if (st->passenger_sale_requested) {
			st->passenger_sale_requested = false;
			requests.push_back(st->index);
		}
	}
	if (requests.empty()) return;
	for (const StationID index : requests) {
		Station *st = Station::GetIfValid(index);
		if (st != nullptr) SellWaitingPassengerTickets(*st, false);
	}
}

/** Serve the oldest due platform first. This is a simulation work budget, never
 * a wall-clock cutoff. Saving each platform's due time also preserves its turn
 * across a reload or a client joining a busy game. */
Station *NextPassengerSale()
{
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	if (!_settings_game.linkgraph.passenger_ticketing || cargo == INVALID_CARGO ||
			_settings_game.linkgraph.GetDistributionType(cargo) == DistributionType::Manual) return nullptr;
	/* A network larger than the background refresh interval can keep the
	 * scheduler continuously backlogged. Spread background sales over more ticks
	 * on large maps. Requested sales still run before any vehicle loads. */
	constexpr uint refresh_interval = PASSENGER_SALE_INTERVAL;
	const uint stations = Station::GetNumItems();
	const uint interval = stations > 4 * refresh_interval ? 4 : stations > refresh_interval ? 2 : 1;
	if (_tick_counter % interval != 0) return nullptr;
	const uint64_t now = _scaled_tick_counter;
	Station *oldest = nullptr;
	for (Station *st : Station::Iterate()) {
		/* A station needs a stop where a passenger vehicle can actually call.
		 * An external market anchor has no facility of its own and is never
		 * scheduled on its own, so it stays out of the rotation. */
		if (!st->facilities.Any({StationFacility::Train, StationFacility::BusStop, StationFacility::Airport, StationFacility::Dock}) ||
				st->goods[cargo].ConstCargoList().AvailableCount() == 0) continue;
		if (st->next_passenger_sale == 0) st->next_passenger_sale = now + ((0U - now - st->index.base()) & (refresh_interval - 1));
		if (st->next_passenger_sale <= now && (!oldest || st->next_passenger_sale < oldest->next_passenger_sale)) oldest = st;
	}
	if (oldest) oldest->next_passenger_sale = now + refresh_interval;
	return oldest;
}

void SellWaitingPassengerTickets(Station &station, bool background)
{
	if (!_settings_game.linkgraph.passenger_ticketing) return;
	if (!background) {
		/* The request priced the whole platform, so the background refresh starts a new interval. */
		station.next_passenger_sale = _scaled_tick_counter + PASSENGER_SALE_INTERVAL;
	}
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	if (cargo == INVALID_CARGO || station.goods[cargo].data == nullptr ||
			_settings_game.linkgraph.GetDistributionType(cargo) == DistributionType::Manual) return;
	if (!IsPassengerTerminal(station)) return;
	PassengerBoarding sale(station.index, true);
	sale.sliced = background;
	/* A sliced pass that ran out of budget keeps this station due soon so the
	 * rest of its waiting list is priced within a few ticks, without letting a
	 * large platform monopolise the one sale the scheduler grants per tick. */
	if (station.goods[cargo].data->cargo.SellPassengerSeats(sale)) station.next_passenger_sale = _scaled_tick_counter + 8;
}

/** An edited departure number applies to tickets for this visit, including tickets sold before the edit. */
void RefreshEditedDepartureTickets(OrderListID schedule, VehicleOrderID call, const Order &order)
{
	InvalidatePassengerForecastPlans();
	PassengerServices::ClearTickTimetable();
	if (!_settings_game.linkgraph.passenger_ticketing) return;
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	Station *station = Station::GetIfValid(PassengerStop(order));
	if (station == nullptr || cargo == INVALID_CARGO || _settings_game.linkgraph.GetDistributionType(cargo) == DistributionType::Manual) return;
	bool resell = false;
	for (const auto &[via, packets] : *station->goods[cargo].ConstCargoList().Packets()) {
		for (CargoPacket *packet : packets) {
			auto &ticket = packet->ticket;
			if (ticket.train == VehicleID::Invalid() || ticket.schedule != schedule || ticket.call != call) continue;
			if (order.GetServiceNumberMode() == 1) {
				ticket.number = order.GetServiceNumber();
			} else {
				packet->SetPassengerTicket({});
				resell = true;
			}
		}
	}
	if (resell) {
		PassengerBoarding sale(station->index, true);
		station->goods[cargo].data->cargo.SellPassengerSeats(sale);
	}
	SetWindowDirty(WindowClass::StationView, station->index);
}

static void CancelPassengerCall(const Vehicle &train, StationID stop, VehicleOrderID call, PassengerRebooking reason)
{
	const Station *station = Station::GetIfValid(stop);
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	if (station == nullptr || cargo == INVALID_CARGO || station->goods[cargo].data == nullptr) return;
	bool changed = false;
	bool released = false;
	uint notified = 0;
	for (const auto &[via, packets] : *station->goods[cargo].ConstCargoList().Packets()) {
		for (CargoPacket *packet : packets) {
			if (packet->ticket.train != train.index || packet->ticket.call != call) continue;
			if (packet->ticket.visit > 0) {
				--packet->ticket.visit;
			} else {
				/* Notify just the boarding stops on this freed section, once per call. */
				if (train.orders && packet->ticket.schedule == train.orders->index && call < train.GetNumOrders() && train.cur_real_order_index < train.GetNumOrders()) {
					const uint start = BoardSection(train, call, 0);
					const uint length = SeatSections(train, start, packet->ticket.alight, false).second - start;
					for (; notified < length; ++notified) {
						const Order *order = train.GetOrder((call + notified) % train.GetNumOrders());
						Station *affected = Station::GetIfValid(PassengerStop(*order));
						if (affected && order->GetCargoLoadType(cargo) != OrderLoadType::NoLoad) RequestOnwardPassengerSale(*affected);
					}
				}
				PassengerTicket pending;
				pending.number = packet->ticket.number;
				pending.rebooking = reason;
				packet->SetPassengerTicket(std::move(pending));
				released = true;
			}
			changed = true;
		}
	}
	if (changed) SetWindowDirty(WindowClass::StationView, stop);
	/* The groups that missed this departure are unsold again. Price them before
	 * the next service calls, as for any other arrival at the platform. */
	if (released) RequestOnwardPassengerSale(*Station::Get(stop));
}

/** A ticket follows the order plan, not the consist that happened to carry its
 * coaches. When the successor runs a different plan the ticket must be rebooked. */
static void RetargetPassengerTickets(VehicleID previous, const Train *successor)
{
	if (!_settings_game.linkgraph.passenger_ticketing) return;
	for (const CargoPacket *p : CargoPacket::TicketsForTrain(previous)) {
		PassengerTicket ticket = p->ticket;
		if (successor != nullptr && successor->orders != nullptr && successor->orders->index == ticket.schedule) {
			ticket.train = successor->index;
			ticket.capacity = 0; // Recheck seats before boarding the new working.
			ticket.timetable_duration = successor->orders->GetTimetableDurationIncomplete();
		} else {
			ticket.train = VehicleID::Invalid();
			ticket.rebooking = PassengerRebooking::ServiceChanged;
		}
		CargoPacket::Get(p->index)->SetPassengerTicket(std::move(ticket));
	}
}

void FollowPassengerSchedule(VehicleID previous, const Train *successor)
{
	RetargetPassengerTickets(previous, successor);
}

void FollowPassengerScheduleAfterRejoin(VehicleID previous, const Train *successor)
{
	RetargetPassengerTickets(previous, successor);
}

void FollowPassengerScheduleAfterSplit(const Train &moving, const Train &waiting, VehicleOrderID)
{
	FollowPassengerSchedule(moving.index, &waiting);
}

void ReleaseMissedPassengerTickets(const Vehicle &train, StationID station)
{
	if (!_settings_game.linkgraph.passenger_ticketing) return;
	CancelPassengerCall(train, station, train.cur_real_order_index, PassengerRebooking::Departed);
}

void CancelSkippedPassengerCalls(const Vehicle &train, VehicleOrderID next, bool skip_current)
{
	if ((train.type != VehicleType::Train && train.type != VehicleType::Aircraft && train.type != VehicleType::Ship) ||
			!_settings_game.linkgraph.passenger_ticketing || train.cur_real_order_index >= train.GetNumOrders()) return;
	const VehicleOrderID start = skip_current ? (train.cur_real_order_index + 1) % train.GetNumOrders() : train.cur_real_order_index;
	for (VehicleOrderID i = start; i != next; i = (i + 1) % train.GetNumOrders()) {
		const Order *order = train.GetOrder(i);
		if (order != nullptr && PassengerStop(*order) != StationID::Invalid()) CancelPassengerCall(train, PassengerStop(*order), i, PassengerRebooking::ServiceChanged);
	}
}

bool CanBoardPassengerBus(const Vehicle &vehicle, const PassengerTicket &plan, CargoType cargo, bool final_stop)
{
	if (vehicle.type != VehicleType::Road || !RoadVehicle::From(&vehicle)->IsBus() ||
			vehicle.cur_real_order_index >= vehicle.GetNumOrders()) return false;
	const Order *board = vehicle.GetOrder(vehicle.cur_real_order_index);
	const StationID origin = PassengerStop(*board);
	if (origin == StationID::Invalid() || !IsPassengerBoardingAt(vehicle, origin) ||
			board->GetCargoLoadType(cargo) == OrderLoadType::NoLoad) return false;
	bool first = true;
	for (uint i = 1; i < vehicle.GetNumOrders(); ++i) {
		const Order *order = vehicle.GetOrder((vehicle.cur_real_order_index + i) % vehicle.GetNumOrders());
		if (IsPassengerAdministrativeOrder(*order) || order->IsType(OT_GOTO_WAYPOINT) || IsPassengerThroughDepot(*order, false)) continue;
		if (!order->IsType(OT_GOTO_STATION) && !order->IsExternalTripOrder()) break;
		const auto stop = PassengerStop(*order);
		if (stop == StationID::Invalid()) { if (order->IsExternalTripOrder()) break; continue; }
		if (stop == origin || (first && stop != plan.bus_via)) break;
		const auto unload = order->GetCargoUnloadType(cargo);
		if (stop == plan.alight) return unload != OrderUnloadType::NoUnload && (!final_stop || unload != OrderUnloadType::Transfer);
		if (unload == OrderUnloadType::Transfer || unload == OrderUnloadType::Unload) break;
		first = false;
	}
	return false;
}

bool CanContinuePassengerLeg(const Vehicle &v, StationID alight, CargoType cargo)
{
	if (v.cur_real_order_index >= v.GetNumOrders()) return false;
	/* A detached coach can be loading on a temporary list whose next order
	 * executes the plan containing the passenger's stop. Follow the orders
	 * without changing the vehicle or predicting a conditional branch. */
	const OrderList *list = v.orders;
	const OrderList *home = v.GetPrimaryOrderList();
	if (home->GetNumOrders() == 0) home = list;
	uint index = v.cur_real_order_index + 1;
	uint resume = v.primary_order_index;
	uint remaining = home->GetNumOrders() - (list == home ? 1 : 0);
	uint jumps = 0;
	bool returning = list != home;
	for (;;) {
		/* Even a nested plan returns directly to the primary list. Walk at
		 * most one lap of that list, and do not wrap an executed plan. */
		if (list != home && index == list->GetNumOrders()) {
			list = home;
			index = resume;
			returning = false;
			jumps = 0;
		}
		if (list == home) {
			if (remaining == 0) break;
			--remaining;
			if (index >= home->GetNumOrders()) index = 0;
		}
		const Order *order = list->GetOrderAt(static_cast<VehicleOrderID>(index++));
		if (order != nullptr && order->IsExecuteScheduleOrder()) {
			const OrderList *target = OrderList::GetIfValid(order->GetDestination().ToOrderListID());
			if (target == nullptr || target == list || target == home || target->GetNumOrders() == 0 ||
					!target->IsPlayerCreated() || !target->IsVisibleToCompany(v.owner)) continue;
			if (returning && (v.execute_schedule_stack.size() >= 64 || std::ranges::any_of(v.execute_schedule_stack,
					[&](uint32_t frame) { return OrderListID{uint16_t(frame)} == target->index; }))) continue;
			if (++jumps > 64) return false; // Cyclic chain of executed schedules.
			if (list == home) resume = index;
			list = target;
			index = 0;
			continue;
		}
		/* Split and couple orders are transparent: seats follow the plan. */
		if (order && (IsPassengerThroughDepot(*order, PassengerDepotStopsVehicle(v)) || IsPassengerAdministrativeOrder(*order) ||
				order->IsType(OT_DECOUPLE) || order->IsType(OT_WAIT_COUPLE) ||
				order->IsType(OT_GOTO_COUPLE) || order->IsType(OT_IMPLICIT))) continue;
		if (!order || (!order->IsType(OT_GOTO_STATION) && !order->IsType(OT_GOTO_WAYPOINT) && !order->IsExternalTripOrder())) break;
		const auto stop = PassengerStop(*order);
		if (stop == StationID::Invalid()) { if (order->IsExternalTripOrder()) break; continue; }
		auto unload = order->GetCargoUnloadType(cargo);
		if (stop == alight && unload != OrderUnloadType::NoUnload) return true;
		if (unload == OrderUnloadType::Transfer || unload == OrderUnloadType::Unload) break;
	}
	return false;
}
