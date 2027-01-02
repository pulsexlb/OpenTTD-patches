/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file orderlist_groups.cpp Tests for schedule group ownership and hierarchy. */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "../aircraft.h"
#include "../company_base.h"
#include "../cargotype.h"
#include "../passenger_forecast.h"
#include "../passenger_journey.h"
#include "../settings_type.h"
#include "../company_func.h"
#include "../network/network_type.h"
#include "../order_backup.h"
#include "../order_base.h"
#include "../order_cmd.h"
#include "../order_func.h"
#include "../core/pool_func.hpp"
#include "../core/backup_type.hpp"
#include "../train.h"
#include "../engine_base.h"
#include "../roadveh.h"
#include "../roadveh_transport.h"
#include "../core/random_func.hpp"
#include "../schedule_group_gui.h"
#include "../depot_base.h"
#include "../linkgraph/linkgraph.h"
#include "../linkgraph/linkgraphschedule.h"
#include "../linkgraph/refresh.h"
#include "../map_func.h"
#include "../rail_map.h"
#include "../scope.h"
#include "../station_base.h"
#include "../timetable.h"
#include "../tracerestrict.h"
#include "../waypoint_base.h"

class ScheduleGroupFixture {
protected:
	AutoRestoreBackup<CompanyID> company_backup{_current_company, AutoRestoreBackupNoNewValueTag{}};
	CompanyID owner;
	ScheduleGroupFixture()
	{
		REQUIRE(Company::GetNumItems() == 0);
		REQUIRE(OrderList::GetNumItems() == 0);
		REQUIRE(Company::CanAllocateItem());
		owner = Company::Create()->index;
		_current_company = owner;
	}
	~ScheduleGroupFixture()
	{
		/* Tests recycle vehicle and order IDs without advancing the game clock. */
		PassengerServices::ClearTickTimetable();
		_vehicle_pool.CleanPool();
		_orderlist_pool.CleanPool();
		_company_pool.CleanPool();
		ClearOrderDestinationRefcountMap();
	}
	Train *AttachTrain(OrderList *list)
	{
		Train *v = Train::Create();
		v->SetEngine();
		v->SetFrontEngine();
		v->owner = owner;
		v->orders = list;
		list->AssignVehicle(v);
		return v;
	}
	OrderList *Create(const std::string &name, OrderListID parent = OrderListID::Invalid(), bool group = true)
	{
		CommandCost result = CmdCreateOrderList(DoCommandFlag::Execute, name, parent, group);
		REQUIRE(result.Succeeded());
		return OrderList::Get(*result.GetResultData<OrderListID>());
	}
};

TEST_CASE("Passenger tickets - an external trip is a destination even when encoded as a depot order")
{
	Order trip;
	trip.MakeGoToDepot(DepotID{17}, OrderDepotTypeFlag::PartOfOrders);
	trip.SetDepotExtraFlags(OrderDepotExtraFlag::ExternalTrip);
	REQUIRE(trip.IsExternalTripOrder());
	CHECK_FALSE(IsPassengerThroughDepot(trip, false));
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger tickets - stay aboard a split coach executing a schedule", "[passenger-executed-leg]")
{
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	const auto none = OrderListID::Invalid();
	OrderList *home = Create("Split coach", none, false);
	OrderList *plan = Create("Wait and rejoin", none, false);
	OrderList *nested = Create("Onward", none, false);
	const StationID destination{3};
	Order here, wait, execute, jump, stop, alight, repeat;
	here.MakeGoToStation(StationID{1});
	wait.MakeWaitCouple();
	execute.MakeExecuteSchedule();
	execute.SetDestination(plan->index);
	jump.MakeExecuteSchedule();
	jump.SetDestination(nested->index);
	stop.MakeGoToStation(StationID{2});
	alight.MakeGoToStation(destination);
	repeat.MakeConditional(1);
	repeat.SetConditionVariable(OrderConditionVariable::Unconditionally);
	/* The load-and-execute option wraps the new list in a station, a call and a repeat. */
	home->GetOrderVector() = {here, execute, repeat};
	plan->GetOrderVector() = {wait, alight};
	bool through = false;
	bool executing = false;
	VehicleOrderID current = 0;
	SECTION("Wait for coupling and then take the passenger to their stop") { through = true; }
	SECTION("A different destination") { plan->GetOrderVector() = {wait, stop}; }
	SECTION("Compulsory transfer before the stop") {
		stop.SetUnloadType(OrderUnloadType::Transfer);
		plan->GetOrderVector() = {wait, stop, alight};
	}
	SECTION("Compulsory unload before the stop") {
		stop.SetUnloadType(OrderUnloadType::Unload);
		plan->GetOrderVector() = {wait, stop, alight};
	}
	SECTION("No alighting at destination") { plan->GetOrderVector()[1].SetUnloadType(OrderUnloadType::NoUnload); }
	SECTION("Do not predict a conditional branch") { plan->GetOrderVector() = {wait, repeat, alight}; }
	SECTION("No such plan") { home->GetOrderVector()[1].SetDestination(none); }
	SECTION("Empty plan") { plan->GetOrderVector().clear(); }
	SECTION("Public and private plans") {
		_current_company = Company::Create()->index;
		auto *other = Create("Another company", none, false);
		_current_company = owner;
		other->GetOrderVector() = {wait, alight};
		other->RecalculateDerivedCounters();
		home->GetOrderVector()[1].SetDestination(other->index);
		SECTION("Private") {}
		SECTION("Public") { other->SetPublic(true); through = true; }
	}
	SECTION("Return to the primary list after executing the plan") {
		home->GetOrderVector() = {here, execute, alight};
		plan->GetOrderVector() = {wait, stop};
		through = true;
	}
	SECTION("A nested execute replaces the rest of its caller") {
		plan->GetOrderVector() = {wait, jump, alight};
		nested->GetOrderVector() = {stop};
		SECTION("Never resume the discarded plan") {}
		SECTION("Alight on the nested plan") { nested->GetOrderVector().push_back(alight); through = true; }
		SECTION("Nested cycle") { nested->GetOrderVector().push_back(execute); }
	}
	SECTION("Already in the executed list") {
		home->GetOrderVector() = {stop, execute, alight};
		plan->GetOrderVector() = {here, wait};
		executing = true;
		through = true;
	}
	SECTION("Ignore an unavailable call and continue the primary list") {
		execute.SetDestination(none);
		home->GetOrderVector() = {here, execute, alight};
		through = true;
	}
	SECTION("The executed list does not wrap back to a previous stop") {
		home->GetOrderVector() = {stop, execute, repeat};
		plan->GetOrderVector() = {alight, here};
		current = 1;
		executing = true;
	}
	SECTION("A skipped station is not an alighting opportunity") {
		plan->GetOrderVector()[1].SetNonStopType(ONSF_NO_STOP_AT_DESTINATION_STATION);
	}
	for (auto *list : {home, plan, nested}) list->RecalculateDerivedCounters();
	Train *train = AttachTrain(executing ? plan : home);
	if (executing) {
		train->primary_order = home->index;
		train->primary_order_index = 2;
	}
	train->cur_real_order_index = current;
	CHECK(CanContinuePassengerLeg(*train, destination, pax) == through);
	CHECK(train->orders == (executing ? plan : home));
	CHECK(train->cur_real_order_index == current);
	CHECK(train->execute_schedule_stack.empty());
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger tickets - a through depot must agree with the forecast")
{
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AutoRestoreBackup stop_setting(_settings_game.vehicle.train_no_depot_temporary_stop, false);
	OrderList *plan = Create("Depot between stations", OrderListID::Invalid(), false);
	const StationID from{1}, to{2};
	Order board, depot, alight;
	board.MakeGoToStation(from);
	depot.MakeGoToDepot(DepotID{17}, OrderDepotTypeFlag::PartOfOrders);
	alight.MakeGoToStation(to);
	bool through = false;
	SECTION("Ordinary visit") { through = true; }
	SECTION("Forced stop") { _settings_game.vehicle.train_no_depot_temporary_stop = true; }
	SECTION("Refit") { depot.SetRefit(pax); }
	SECTION("Service condition") { depot.SetDepotOrderType(OrderDepotTypeFlag::Service); }
	SECTION("Halt") { depot.SetDepotActionType(ODATFB_HALT); }
	SECTION("Sell") { depot.SetDepotActionType(ODATFB_SELL); }
	SECTION("Unbunch") { depot.SetDepotActionType(ODATFB_UNBUNCH); }
	plan->GetOrderVector().push_back(board);
	plan->GetOrderVector().push_back(depot);
	plan->GetOrderVector().push_back(alight);
	plan->RecalculateDerivedCounters();
	Train *train = AttachTrain(plan);
	train->cargo_type = pax;
	train->cargo_cap = 40;
	train->cur_real_order_index = 0;
	train->vehstatus.Reset(VehState::Stopped);
	PassengerTicket ticket;
	ticket.train = train->index;
	ticket.schedule = plan->index;
	ticket.call = 0;
	ticket.visit = 1;
	ticket.alight = to;
	PassengerBoarding boarding(from);
	const auto step = CapturePassengerForecastStep(depot, pax, 1, _settings_game.vehicle.train_no_depot_temporary_stop);
	CHECK((step.action == PassengerForecastStep::Action::Move) == through);
	CHECK(boarding.IsTicketValid(ticket, to) == through);
	CHECK(boarding.IsTicketValid(ticket, to) == through); // Next coach, cached ride.
	CHECK(CanContinuePassengerLeg(*train, to, pax) == through);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger sales - rank competing rides on the booked departure")
{
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AutoRestoreBackup tickets(_settings_game.linkgraph.passenger_ticketing, true);
	AutoRestoreBackup distribution(_settings_game.linkgraph.distribution_per_cargo[pax], DistributionType::Symmetric);
	AutoRestoreBackup fares(_settings_game.linkgraph.passenger_through_fares, false);
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		PassengerServices::ClearTickTimetable();
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		_cargopacket_pool.CleanPool();
		/* Pool cleanup skips packet destructors. Drop the derived waiting
		 * ticket index just as the game does before reusing packet IDs. */
		ClearCargoPacketDeferredPayments();
		DeallocateMap();
	});
	Station *from = Station::Create(TileXY(10, 10));
	from->facilities.Set(StationFacility::Train);
	from->owner = owner;
	const StationID near_stop = Station::Create(TileXY(45, 10))->index;
	const StationID far_stop = Station::Create(TileXY(11, 10))->index;
	auto *plan = Create("Return via intermediate stop", OrderListID::Invalid(), false);
	for (StationID station : {from->index, near_stop, far_stop}) {
		Order order;
		order.MakeGoToStation(station);
		plan->GetOrderVector().push_back(order);
	}
	plan->RecalculateDerivedCounters();
	auto *train = AttachTrain(plan);
	train->cargo_type = pax;
	train->cargo_cap = 4;
	train->cur_real_order_index = 0;
	train->vehstatus.Reset(VehState::Stopped);

	PassengerBoarding sale(from->index, true);
	auto &queue = from->goods[pax].CreateData().cargo;
	auto wait = [&](StationID stop, uint16_t count, uint16_t age) {
		auto *packet = CargoPacket::Create(count, age, from->index, from->xy, Money{0});
		packet->passenger_destination = stop;
		queue.Append(packet, near_stop);
		auto &offer = sale.tickets[stop];
		offer.train = train->index;
		offer.schedule = plan->index;
		offer.call = 0;
		offer.capacity = 4;
		offer.alight = stop;
		offer.reviewed = true;
		return packet;
	};
	uint16_t age = 0;
	bool sold = false, missed = false, next_visit = false;
	SECTION("Same flow hop and a longer booked ride despite a shorter straight line") {}
	SECTION("Aged connecting passengers") { age = 8; }
	SECTION("Already turned away from a full departure") { missed = true; }
	SECTION("Previously issued ticket") { sold = true; }
	SECTION("Separate visit has its own inventory") { next_visit = true; }
	auto *local = wait(near_stop, 3, age);
	auto *through = wait(far_stop, 3, 0);
	if (sold) local->SetPassengerTicket(sale.tickets.at(near_stop));
	if (missed) local->ticket.rebooking = PassengerRebooking::Full;
	if (next_visit) sale.tickets.at(far_stop).visit = 1;

	queue.SellPassengerSeats(sale);
	const bool local_first = age != 0 || missed || sold;
	REQUIRE(local->ticket.train == train->index);
	REQUIRE(through->ticket.train == train->index);
	CHECK(local->Count() == (local_first || next_visit ? 3 : 1));
	CHECK(through->Count() == (local_first && !next_visit ? 1 : 3));
	CHECK(local->ticket.alight == near_stop);
	CHECK(through->ticket.alight == far_stop);
	CHECK(sale.inventory.Room(train->index, 0, 0, near_stop) == (next_visit ? 1 : 0));
	CHECK(sale.inventory.Room(train->index, 1, 0, far_stop) == (next_visit ? 4 : local->Count()));
	CHECK(queue.AvailableCount() == 6);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger sales - station rating loss preserves issued seats")
{
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		_cargopacket_pool.CleanPool();
		DeallocateMap();
		ClearCargoPacketDeferredPayments();
	});
	Station *station = Station::Create(TileXY(10, 10));
	Station *from = Station::Create(TileXY(12, 10));
	struct TestQueue : StationCargoList {
		void OverstateCount() { ++this->count; }
	} queue{};
	PassengerTicket ticket;
	ticket.train = Train::Create()->index;
	ticket.alight = from->index;
	auto *booked = CargoPacket::Create(uint16_t{7}, uint16_t{0}, station->index, station->xy, Money{0});
	booked->SetPassengerTicket(ticket);
	booked->through_fare = 1042;
	StationCargoAmountMap remaining;
	queue.Append(booked, from->index);
	SECTION("An overstated count cannot keep a booked-only queue in the removal loop") {
		queue.OverstateCount();
		CHECK(queue.Truncate(1, &remaining) == 0);
		queue.InvalidateCache();
	}
	SECTION("A mixed queue loses at most its unbooked passengers") {
		queue.Append(CargoPacket::Create(uint16_t{3}, uint16_t{0}, from->index, from->xy, Money{0}), station->index);
		REQUIRE(queue.Truncate(UINT_MAX, &remaining) == 3);
		CHECK(remaining[from->index] == 0);
	}
	SECTION("Partial rating loss draws once and skips sold seats") {
		SavedRandomSeeds saved;
		SaveRandomSeeds(&saved);
		auto restore = scope_guard([&] { RestoreRandomSeeds(saved); });
		for (int i = 0; i < 4; ++i) {
			queue.Append(CargoPacket::Create(uint16_t{3}, uint16_t{0}, from->index, from->xy, Money{0}), station->index);
		}
		_random.SetSeed(12345);
		Random();
		const auto expected = Random();
		_random.SetSeed(12345);
		CHECK(queue.Truncate(5, &remaining) == 5);
		CHECK(Random() == expected);
		CHECK(remaining[from->index] == 7);
		CHECK(remaining[station->index] == 7);
		CHECK(queue.AvailableCount() == 14);
		CHECK(booked->Count() == 7);
		CHECK(booked->ticket == ticket);
		CHECK(booked->through_fare == 1042);
		return;
	}
	SECTION("A full queue of sold seats cannot be partially reduced") {
		REQUIRE(queue.Truncate(1, &remaining) == 0);
	}
	SECTION("Through passengers between trains survive rating loss and unticketed departures") {
		ticket = PassengerTicket{};
		booked->SetPassengerTicket(ticket);
		REQUIRE(booked->HasThroughFare());
		queue.Append(CargoPacket::Create(uint16_t{3}, uint16_t{0}, from->index, from->xy, Money{0}), station->index);
		CHECK(queue.Abandon(UINT_MAX, true) == 3);
		REQUIRE(queue.Truncate(1, &remaining) == 0);
	}
	SECTION("Rating loss does not remove a through passenger awaiting a connection") {
		ticket = PassengerTicket{};
		booked->SetPassengerTicket(ticket);
		REQUIRE(queue.Truncate(UINT_MAX, &remaining) == 0);
	}
	SECTION("Removing the station still clears the entire queue") {
		CHECK(queue.Truncate() == 7);
		CHECK(queue.AvailableCount() == 0);
		return;
	}
	REQUIRE(queue.AvailableCount() == 7);
	CHECK(remaining[station->index] == 7);
	CHECK(booked->ticket == ticket);
	CHECK(booked->Count() == 7);
	CHECK(booked->through_fare == 1042);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger loading - source rerouting stays within staged transfers")
{
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		_cargopacket_pool.CleanPool();
		DeallocateMap();
	});
	Station *stop = Station::Create(TileXY(10, 10));
	Station *origin = Station::Create(TileXY(12, 10));
	Station *other = Station::Create(TileXY(14, 10));
	VehicleCargoList &cargo = Train::Create()->cargo;
	auto append = [&](Station *from, uint16_t count, StationID dest) {
		auto *packet = CargoPacket::Create(count, uint16_t{0}, from->index, from->xy, Money{0});
		packet->passenger_destination = dest;
		cargo.Append(packet);
		return packet;
	};
	auto *first = append(other, 3, stop->index);
	bool match = false;
	SECTION("The only matching source stays aboard") {}
	SECTION("A matching source also has a transfer") { match = true; }
	auto *second = append(match ? origin : Station::Create(TileXY(16, 10)), 1, stop->index);
	auto &goods = stop->goods[pax];
	REQUIRE(cargo.Stage(true, stop->index, {}, OrderUnloadType::UnloadIfPossible, &goods, pax, nullptr, stop->xy));
	using Action = VehicleCargoList::MoveToAction;
	const uint moved = cargo.Reassign<Action::Deliver, Action::Transfer>(4);
	REQUIRE(moved == 4);
	auto *through = append(origin, 2, other->index);
	cargo.RerouteFromSource(UINT_MAX, &cargo, origin->index, stop->index, other->index, &goods);
	REQUIRE(cargo.Packets()->size() == 3);
	CHECK(cargo.Packets()->front() == (match ? second : first));
	CHECK((*cargo.Packets())[1] == (match ? first : second));
	CHECK(cargo.Packets()->back() == through);
	CHECK(cargo.UnloadCount() == 4);
	CHECK(cargo.RemainingCount() == 2);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger loading - consecutive coaches share a queue without taking another service's passengers")
{
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AutoRestoreBackup tickets(_settings_game.linkgraph.passenger_ticketing, true);
	AutoRestoreBackup distribution(_settings_game.linkgraph.distribution_per_cargo[pax], DistributionType::Symmetric);
	AutoRestoreBackup fares(_settings_game.linkgraph.passenger_through_fares, false);
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		PassengerServices::ClearTickTimetable();
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		_cargopacket_pool.CleanPool();
		DeallocateMap();
	});
	Station *station = Station::Create(TileXY(10, 10));
	station->facilities.Set(StationFacility::Train);
	station->owner = owner;
	const StationID via = Station::Create(TileXY(12, 10))->index;
	const StationID to = Station::Create(TileXY(15, 10))->index;
	Train *front = Train::Create();
	front->SetEngine();
	front->SetFrontEngine();
	Train *rear = Train::Create();
	rear->SetWagon();
	front->SetNext(rear);
	front->owner = rear->owner = owner;
	front->cargo_type = rear->cargo_type = pax;
	front->cargo_cap = 2;
	rear->cargo_cap = 8;

	auto &queue = station->goods[pax].CreateData().cargo;
	auto wait = [&](StationID hop, uint16_t count, PassengerTicket ticket) {
		auto *packet = CargoPacket::Create(count, uint16_t{0}, station->index, station->xy, Money{0});
		packet->passenger_destination = to;
		packet->SetPassengerTicket(std::move(ticket));
		queue.Append(packet, hop);
		return packet;
	};
	PassengerTicket booked, pending;
	booked.train = Train::Create()->index;
	pending.rebooking = PassengerRebooking::Connection;
	auto *wrong_hop = wait(via, 1, {});
	auto *reserved = wait(to, 3, booked);
	auto *transfer = wait(to, 4, pending);
	wait(to, 5, {});

	const std::array<StationID, 1> next{to};
	PassengerBoarding boarding(station->index);
	std::optional<StationCargoList::Iterator> cursor;
	boarding.load_cursor = &cursor;
	REQUIRE(queue.Load(front->cargo_cap, &front->cargo, next, station->xy, front, &boarding) == 2);
	CHECK(queue.AvailableCount() == 11);
	REQUIRE(queue.Load(rear->cargo_cap, &rear->cargo, next, station->xy, rear, &boarding) == 3);
	CHECK(front->cargo.StoredCount() == 2);
	CHECK(rear->cargo.StoredCount() == 3);
	CHECK(queue.AvailableCount() == 8);
	CHECK(queue.ReservedCount() == 0);
	CHECK(wrong_hop->Count() == 1);
	CHECK(reserved->ticket.train == booked.train);
	CHECK(transfer->ticket.rebooking == pending.rebooking);
}

TEST_CASE("Passenger tickets - compare timed journeys inside a transfer tier")
{
	auto rank = [](int64_t time, uint64_t length, int64_t risk = 0) {
		return PassengerRouteCost{time, length, risk}.Score(1, 100);
	};
	CHECK(rank(60, 101) < rank(62, 100));
	CHECK(rank(60, 200) > rank(62, 100));
	CHECK(rank(60, 100, 5) > rank(63, 100));
	CHECK(rank(60, 5000) == 70);
	CHECK(rank(60, 90) == 60);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger tickets - graph fallback avoids a proven return on the same departure")
{
	SetupCargoForClimate(LandscapeType::Temperate);
	const bool station_sale = GENERATE(false, true);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		PassengerServices::ClearTickTimetable();
		InvalidatePassengerForecastPlans();
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		LinkGraphSchedule::Clear();
		_link_graph_pool.CleanPool();
		DeallocateMap();
	});
	LinkGraph *graph = LinkGraph::Create(pax);
	auto make_station = [&](uint x) {
		Station *st = Station::Create(TileXY(x, 10));
		st->owner = owner;
		st->facilities.Set(StationFacility::BusStop);
		st->goods[pax].link_graph = graph->index;
		st->goods[pax].node = graph->AddNode(st);
		return st;
	};
	Station *from = make_station(10), *nearby = make_station(20), *far = make_station(40), *dest = make_station(21);
	auto connect = [&](Station *a, Station *b) {
		graph->UpdateEdge(a->goods[pax].node, b->goods[pax].node, 100, 0, 80, {EdgeUpdateMode::Increase, EdgeUpdateMode::Unrestricted});
	};
	connect(from, far);
	connect(far, nearby);
	connect(nearby, dest);

	auto make_plan = [&](const char *name, std::initializer_list<Station *> stops) {
		auto *plan = Create(name, OrderListID::Invalid(), false);
		for (auto *stop : stops) {
			Order order;
			order.MakeGoToStation(stop->index);
			plan->GetOrderVector().push_back(order);
		}
		plan->RecalculateDerivedCounters();
		return plan;
	};
	auto *plan = make_plan("Main", {from, nearby, far});
	auto *train = AttachTrain(plan);
	train->cargo_type = pax;
	train->cargo_cap = 20;
	train->vehstatus.Reset(VehState::Stopped);
	train->cur_real_order_index = 0;

	/* A local service can be visible to the live replay before it appears
	 * in the station's cached itinerary search. */
	PassengerServices feeder_only(nullptr, true);
	auto *local = make_plan("Local", {nearby, dest});
	auto *bus = RoadVehicle::Create();
	bus->SetFrontEngine();
	bus->owner = owner;
	bus->orders = local;
	local->AssignVehicle(bus);
	bus->cargo_type = pax;
	bus->cargo_cap = 2;
	bus->vehstatus.Reset(VehState::Stopped);
	bus->cur_real_order_index = 0;
	auto &hint = nearby->passenger_routes[dest->index];
	hint.destination = dest->index;
	hint.legs = 1;
	hint.vehicle[0] = bus->index;
	hint.schedule[0] = local->index;
	hint.board[0] = 0;
	hint.leave[0] = 1;

	PassengerTicket ticket;
	ticket.train = train->index;
	ticket.schedule = plan->index;
	ticket.call = 0;
	ticket.alight = far->index;
	ticket.untimed = true;
	StationID expected = far->index;
	uint count = 2;
	SECTION("Recurring rail service with room") {
		auto *rail = AttachTrain(local);
		rail->cargo_type = pax;
		rail->cargo_cap = 5;
		rail->vehstatus.Reset(VehState::Stopped);
		rail->cur_real_order_index = 0;
		hint.vehicle[0] = rail->index;
		expected = nearby->index;
	}
	SECTION("Recurring bus with room") { expected = nearby->index; }
	SECTION("Next train circuit") { ticket.visit = 1; expected = nearby->index; }
	SECTION("Known time") { ticket.untimed = false; }
	AutoRestoreBackup clock(_settings_game.game_time.ticks_per_minute, AutoRestoreBackupNoNewValueTag{});
	SECTION("Timed graph feeder") {
		_settings_game.game_time.ticks_per_minute = 1;
		ticket.untimed = false;
		auto timetable = [](OrderList *list, uint travel, uint wait) {
			for (Order &order : list->GetOrderVector()) {
				order.SetTravelTime(travel);
				order.SetTravelTimetabled(true);
				order.SetWaitTime(wait);
				order.SetWaitTimetabled(true);
			}
			list->RecalculateDerivedCounters();
		};
		timetable(plan, 20, 10);
		timetable(local, 80, 80);
		SECTION("Board the clocked local after the transfer margin") { expected = nearby->index; }
		SECTION("A recurring local outlasts the selling window") {
			timetable(plan, 1000, 10);
			expected = nearby->index;
		}
		SECTION("No forecast for a local after the feeder arrives") {
			timetable(plan, 1000, 10);
			local->GetOrderVector()[1].SetTravelTime(0);
			local->GetOrderVector()[1].SetTravelTimetabled(false);
		}
		SECTION("Do not rely on a full repeat") {
			timetable(plan, 1000, 10);
			PassengerSeatInventory::ForTick().Use(bus->index, 0, 1, dest->index, 2);
		}
		SECTION("Keep the original interchange if it has an alternative") { connect(far, dest); }
		SECTION("Keep the party together") { count = 3; }
		CHECK(!ticket.untimed);
	}
	SECTION("Prohibited alighting") { plan->GetOrderVector()[1].SetUnloadType(OrderUnloadType::NoUnload); }
	SECTION("No local service") { bus->vehstatus.Set(VehState::Stopped); }
	SECTION("Cannot board") { local->GetOrderVector()[0].SetLoadType(OrderLoadType::NoLoad); }
	SECTION("Insufficient room") { count = 3; }
	SECTION("Full on the next occurrence") {
		PassengerSeatInventory::ForTick().Use(bus->index, 0, 1, dest->index, 2);
	}
	SECTION("Same train cannot provide its own onward connection") {
		hint.vehicle[0] = train->index;
		hint.schedule[0] = plan->index;
		hint.board[0] = 1;
		hint.leave[0] = 2;
	}
	SECTION("Stale service") { hint.schedule[0] = plan->index; }
	SECTION("Wrong direction") { hint.board[0] = 1; hint.leave[0] = 0; }
	SECTION("Other shortest path") {
		auto *other = make_station(30);
		connect(far, other);
		connect(other, dest);
	}
	SECTION("Direct from original interchange") { connect(far, dest); }
	SECTION("Potential timed alternative") { far->passenger_routes[dest->index] = hint; }
	SECTION("Recheck a retained feeder without selling another seat") {
		if (!station_sale) return;
		auto clear_packets = scope_guard([] {
			_cargopacket_pool.CleanPool();
			ClearCargoPacketDeferredPayments();
		});
		auto *source = make_station(7);
		auto *packet = CargoPacket::Create(uint16_t{2}, uint16_t{0}, source->index, source->xy, Money{0});
		packet->passenger_destination = dest->index;
		packet->through_fare = 1234;
		ticket.capacity = 20;
		ticket.reviewed = true;
		expected = nearby->index;
		bool complete = false;
		SECTION("Shorten a proven return") {}
		SECTION("Keep a complete itinerary") { complete = true; expected = far->index; }
		SECTION("Do not change a quoted journey") { ticket.quoted_fare = 1234; expected = far->index; }
		SECTION("No connecting seats") { bus->cargo_cap = 1; expected = far->index; }
		packet->SetPassengerTicket(ticket);
		PassengerBoarding sale(from->index, true);
		REQUIRE(sale.IsTicketValid(ticket, dest->index));
		if (complete) {
			sale.services.emplace();
		} else {
			sale.services.emplace(std::move(feeder_only));
		}
		REQUIRE(sale.services->HasItinerary(from->index, dest->index) == complete);
		REQUIRE(sale.EarlierInterchange(ticket, source->index, dest->index, 2) == (bus->cargo_cap < 2 ? far->index : nearby->index));
		REQUIRE(sale.CheckTicket(*packet, true) == nullptr);
		CHECK(packet->ticket.alight == expected);
		CHECK(packet->ticket.train == ticket.train);
		CHECK(packet->ticket.visit == ticket.visit);
		CHECK(packet->through_fare == 1234);
		CHECK(packet->Count() == 2);
		CHECK(sale.inventory.Room(train->index, 0, 0, nearby->index) == 18);
		CHECK(sale.inventory.Room(train->index, 1, 0, far->index) == (expected == nearby->index ? 20 : 18));
		CHECK(sale.inventory.Retained(*packet) == 2);
		const auto revision = sale.inventory.Revision();
		REQUIRE(sale.CheckTicket(*packet, true) == nullptr);
		CHECK(sale.inventory.Revision() == revision);
		PassengerSeatInventory rebuilt;
		CHECK(rebuilt.Room(train->index, 0, 0, nearby->index) == sale.inventory.Room(train->index, 0, 0, nearby->index));
		CHECK(rebuilt.Room(train->index, 1, 0, far->index) == sale.inventory.Room(train->index, 1, 0, far->index));
		return;
	}
	PassengerBoarding boarding(from->index, station_sale);
	CHECK(boarding.EarlierInterchange(ticket, StationID::Invalid(), dest->index, count) == expected);
	CHECK(boarding.EarlierInterchange(ticket, nearby->index, dest->index, count) == far->index);
	if (expected == nearby->index) {
		CHECK(boarding.EarlierInterchange(ticket, StationID::Invalid(), dest->index, 30) == far->index);
		CHECK(boarding.EarlierInterchange(ticket, StationID::Invalid(), dest->index, count) == nearby->index);
		if (station_sale) CHECK(boarding.feeder_stops.size() == 1);
	}
	CHECK(ticket.alight == far->index);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger loading - planned bus transfers use the actual bus route")
{
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AutoRestoreBackup tickets(_settings_game.linkgraph.passenger_ticketing, true);
	AutoRestoreBackup distribution(_settings_game.linkgraph.distribution_per_cargo[pax], DistributionType::Symmetric);
	AutoRestoreBackup fares(_settings_game.linkgraph.passenger_through_fares, false);
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		PassengerServices::ClearTickTimetable();
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		_cargopacket_pool.CleanPool();
		DeallocateMap();
	});
	Station *station = Station::Create(TileXY(10, 10));
	station->facilities.Set(StationFacility::BusStop);
	station->owner = owner;
	const StationID via = Station::Create(TileXY(12, 10))->index;
	const StationID to = Station::Create(TileXY(15, 10))->index;
	const StationID destination = Station::Create(TileXY(20, 10))->index;
	OrderList *plan = Create("Connecting bus", OrderListID::Invalid(), false);
	for (StationID stop : {station->index, via, to}) {
		Order order;
		order.MakeGoToStation(stop);
		plan->GetOrderVector().push_back(order);
	}
	plan->RecalculateDerivedCounters();
	RoadVehicle *bus = RoadVehicle::Create();
	bus->SetFrontEngine();
	bus->owner = owner;
	bus->orders = plan;
	plan->AssignVehicle(bus);
	bus->cargo_type = pax;
	bus->cargo_cap = 3;
	bus->cur_real_order_index = 0;
	bus->current_order.MakeLoading(true);
	bus->last_station_visited = station->index;

	PassengerTicket ticket;
	ticket.reviewed = true;
	ticket.rebooking = PassengerRebooking::Bus;
	ticket.bus_via = via;
	ticket.alight = to;
	bool eligible = false;
	SECTION("Transfer despite a different distribution hop") { eligible = true; }
	SECTION("Opposite direction") { ticket.bus_via = to; }
	SECTION("Unserved transfer stop") { ticket.alight = destination; }
	SECTION("No alighting") { plan->GetOrderVector()[2].SetUnloadType(OrderUnloadType::NoUnload); }
	SECTION("No boarding") { plan->GetOrderVector()[0].SetLoadType(OrderLoadType::NoLoad); }
	SECTION("No confirmed bus plan") { ticket.rebooking = PassengerRebooking::Connection; }

	auto &queue = station->goods[pax].CreateData().cargo;
	auto *packet = CargoPacket::Create(uint16_t{5}, uint16_t{0}, station->index, station->xy, Money{0});
	packet->passenger_destination = destination;
	packet->SetPassengerTicket(ticket);
	queue.Append(packet, destination);
	const std::array<StationID, 1> next{via};
	PassengerBoarding boarding(station->index);
	if (ticket.rebooking == PassengerRebooking::Bus) CHECK(CanBoardPassengerBus(*bus, ticket, pax, ticket.alight == destination) == eligible);
	const uint expected = eligible ? 3 : 0;
	CHECK(queue.Load(bus->cargo_cap, &bus->cargo, next, station->xy, bus, &boarding) == expected);
	CHECK(bus->cargo.StoredCount() == expected);
	CHECK(queue.AvailableCount() == 5 - expected);
	CHECK(queue.ReservedCount() == 0);
	if (bus->cargo.StoredCount() != 0) {
		const CargoPacket *aboard = bus->cargo.Packets()->front();
		CHECK(aboard->passenger_destination == destination);
		CHECK(aboard->passenger_alight == to);
	}
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger tickets - shared plans distinguish repeated stops with capacity only in the rear")
{
	const bool timed = GENERATE(false, true);
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AutoRestoreBackup fares(_settings_game.linkgraph.passenger_through_fares, false);
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		PassengerServices::ClearTickTimetable();
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		_cargopacket_pool.CleanPool();
		DeallocateMap();
	});
	Station *from = Station::Create(TileXY(10, 10));
	Station *first = Station::Create(TileXY(15, 10));
	Station *second = Station::Create(TileXY(20, 10));
	OrderList *plan = Create("Repeated platform", OrderListID::Invalid(), false);
	for (Station *st : {from, first, from, second}) {
		st->owner = owner;
		st->facilities.Set(StationFacility::Train);
		Order order;
		order.MakeGoToStation(st->index);
		if (timed) {
			order.SetTravelTime(20);
			order.SetTravelTimetabled(true);
		}
		plan->GetOrderVector().push_back(order);
	}
	plan->RecalculateDerivedCounters();
	for (uint i = 0; i < 3; ++i) {
		Train *engine = AttachTrain(plan);
		engine->vehstatus.Reset(VehState::Stopped);
		engine->cur_real_order_index = 0;
		engine->cargo_cap = 0;
		Train *coach = Train::Create();
		coach->SetWagon();
		coach->owner = owner;
		coach->cargo_type = pax;
		coach->cargo_cap = 20;
		engine->SetNext(coach);
	}
	auto *packet = CargoPacket::Create(uint16_t{1}, uint16_t{0}, from->index, from->xy, Money{0});
	packet->passenger_destination = second->index;
	from->goods[pax].CreateData().cargo.Append(packet, second->index);
	PassengerServices::ClearTickTimetable();
	PassengerServices services;
	const auto outbound = services.Choose(from->index, first->index);
	const auto returning = services.Choose(from->index, second->index);
	REQUIRE(outbound.train != VehicleID::Invalid());
	REQUIRE(returning.train != VehicleID::Invalid());
	CHECK(outbound.board_order == 0);
	CHECK(returning.board_order == 2);
	CHECK(returning.schedule == plan->index);
	const auto leg = services.Choose(from->index, second->index, nullptr, true);
	CHECK(leg.train != VehicleID::Invalid());
	CHECK(leg.board_order == 2);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Schedule groups - hierarchy and command preflight")
{
	OrderList *root = Create("Root");
	OrderList *child = Create("Child", root->index);
	OrderList *schedule = Create("Schedule", child->index, false);
	CHECK(AreScheduleGroupsValid());
	CHECK_FALSE(root->IsVisibleToCompany(owner)); // Folders must never appear as executable schedules.
	CHECK(schedule->IsVisibleToCompany(owner));
	CHECK(CmdMoveOrderListToGroup({}, root->index, child->index).Failed());
	CHECK(CmdMoveOrderListToGroup({}, root->index, root->index).Failed());
	CHECK(CmdMoveOrderListToGroup({}, schedule->index, root->index).Succeeded());
	CHECK(schedule->GetScheduleGroup() == child->index); // Preflight must not mutate state.
	CHECK(CmdMoveOrderListToGroup(DoCommandFlag::Execute, schedule->index, root->index).Succeeded());
	CHECK(schedule->GetScheduleGroup() == root->index);
	CHECK(CmdSetOrderListPublic(DoCommandFlag::Execute, root->index, true).Failed());
	CHECK(CmdCreateOrderList({}, "Bad parent", schedule->index, true).Failed());
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Schedule groups - destination cache rebuilds after public schedule changes")
{
	OrderList *schedule = Create("Shared public schedule", OrderListID::Invalid(), false);
	schedule->SetPublic(true);
	Order station_order;
	station_order.MakeGoToStation(StationID{123});
	schedule->GetOrderVector().push_back(station_order);
	schedule->RecalculateDerivedCounters();
	auto attach = [&](CompanyID company) {
		REQUIRE(Train::CanAllocateItem());
		Train *v = Train::Create();
		v->SetEngine();
		v->SetFrontEngine();
		v->owner = company;
		v->orders = schedule;
		schedule->AssignVehicle(v);
		return v;
	};
	Train *a = attach(owner);
	attach(owner);
	REQUIRE(Company::CanAllocateItem());
	CompanyID foreign = Company::Create()->index;
	Train *b = attach(foreign);
	std::map<CompanyID, uint32_t> counts;
	IterateOrderRefcountMapForDestinationID(StationID{123}, [&](CompanyID company, OrderType, VehicleType, uint32_t count) { counts[company] += count; return true; });
	CHECK(_order_destination_refcount_map_valid);
	CHECK(counts[owner] == 1); // Count the shared schedule once per company/type.
	CHECK(counts[foreign] == 1);
	b->RemoveFromShared();
	b->orders = nullptr;
	counts.clear();
	IterateOrderRefcountMapForDestinationID(StationID{123}, [&](CompanyID company, OrderType, VehicleType, uint32_t count) { counts[company] += count; return true; });
	CHECK(counts[owner] == 1);
	CHECK(counts[foreign] == 0);
	schedule->DeleteOrderAt(0);
	CHECK_FALSE(_order_destination_refcount_map_valid);
	bool found = false;
	IterateOrderRefcountMapForDestinationID(StationID{123}, [&](CompanyID, OrderType, VehicleType, uint32_t) { found = true; return false; });
	CHECK_FALSE(found);
	CHECK(a->orders == schedule);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Decouple marker and coupling wait do not block timetable completion")
{
	OrderList *schedule = Create("Timetabled split", OrderListID::Invalid(), false);
	Order station;
	station.MakeGoToStation(StationID{123});
	station.SetTravelTime(50);
	station.SetWaitTime(10);
	station.SetTravelTimetabled(true);
	station.SetWaitTimetabled(true);
	schedule->GetOrderVector().push_back(station);
	Order decouple;
	decouple.MakeDecouple();
	schedule->GetOrderVector().push_back(decouple);
	Order wait;
	wait.MakeWaitCouple();
	schedule->GetOrderVector().push_back(wait);
	schedule->RecalculateDerivedCounters();
	CHECK(schedule->IsCompleteTimetable());
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Schedule groups - deletion preserves schedules and subgroups")
{
	OrderList *root = Create("Root");
	OrderList *child = Create("Child", root->index);
	OrderList *grandchild = Create("Grandchild", child->index);
	OrderList *schedule = Create("Schedule", child->index, false);
	OrderListID deleted = child->index;
	REQUIRE(CmdDeleteOrderList(DoCommandFlag::Execute, deleted).Succeeded());
	CHECK_FALSE(OrderList::IsValidID(deleted));
	CHECK(grandchild->GetScheduleGroup() == root->index);
	CHECK(schedule->GetScheduleGroup() == root->index);
	CHECK(AreScheduleGroupsValid());
	REQUIRE(CmdMoveOrderListToGroup(DoCommandFlag::Execute, schedule->index, OrderListID::Invalid()).Succeeded());
	CHECK(schedule->GetScheduleGroup() == OrderListID::Invalid());
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Schedule groups - ownership and malformed loaded hierarchies")
{
	OrderList *root = Create("Root");
	OrderList *child = Create("Child", root->index);
	REQUIRE(Company::CanAllocateItem());
	_current_company = Company::Create()->index;
	OrderList *foreign = Create("Foreign");
	CHECK(CmdCreateOrderList({}, "Cross-company", root->index, true).Failed());
	CHECK(CmdRenameOrderList(DoCommandFlag::Execute, root->index, "Stolen").Failed());
	CHECK(CmdMoveOrderListToGroup(DoCommandFlag::Execute, foreign->index, root->index).Failed());
	CHECK(CmdDeleteOrderList(DoCommandFlag::Execute, root->index).Failed());
	root->SetScheduleGroup(child->index);
	CHECK_FALSE(AreScheduleGroupsValid());
	root->SetScheduleGroup(OrderListID::Invalid());
	child->SetScheduleGroup(foreign->index);
	CHECK_FALSE(AreScheduleGroupsValid());
	child->SetScheduleGroup(OrderListID(63999));
	CHECK_FALSE(AreScheduleGroupsValid());
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Schedule groups - public schedules keep foreign ancestors")
{
	OrderList *root = Create("Root");
	OrderList *child = Create("Child", root->index);
	OrderList *public_schedule = Create("Public", child->index, false);
	OrderList *private_schedule = Create("Private", child->index, false);
	OrderList *private_group = Create("Private group");
	public_schedule->SetPublic(true);
	CompanyID other = Company::Create()->index;
	const auto tree = GetVisibleScheduleTree(other);
	REQUIRE(tree.size() == 3);
	CHECK(tree[0].order_list == root);
	CHECK(tree[0].depth == 0);
	CHECK(tree[1].order_list == child);
	CHECK(tree[1].depth == 1);
	CHECK(tree[2].order_list == public_schedule);
	CHECK(tree[2].depth == 2);
	const auto own = GetVisibleScheduleEntries(owner);
	CHECK(own.contains(private_schedule->index));
	CHECK(own.contains(private_group->index));
	CHECK_FALSE(root->IsVisibleToCompany(other));
	CHECK_FALSE(private_schedule->IsVisibleToCompany(other));
	CHECK(CmdMoveOrderListToGroup({}, public_schedule->index, root->index).Succeeded());
	std::set<OrderListID> collapsed{root->index};
	CHECK(GetVisibleScheduleTree(other, nullptr, &collapsed).size() == 1);
	std::set<OrderListID> matches{root->index, child->index, public_schedule->index};
	CHECK(GetVisibleScheduleTree(other, &matches).size() == 3);
	public_schedule->SetPublic(false);
	CHECK(GetVisibleScheduleTree(other).empty());
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Schedule orders - inserting a vehicle's orders copies them into the list", "[schedule-picker]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		DeallocateMap();
	});
	const StationID a = Station::Create(TileXY(10, 10))->index;
	const StationID b = Station::Create(TileXY(15, 10))->index;
	const StationID c = Station::Create(TileXY(20, 10))->index;

	OrderList *schedule = Create("Import target", OrderListID::Invalid(), false);
	Order existing;
	existing.MakeGoToStation(a);
	schedule->GetOrderVector().push_back(existing);
	schedule->RecalculateDerivedCounters();

	Order stop_b, stop_c, jump;
	stop_b.MakeGoToStation(b);
	stop_c.MakeGoToStation(c);
	jump.MakeConditional(1);
	Train *src = Train::Create();
	src->SetEngine();
	src->SetFrontEngine();
	src->owner = owner;
	OrderList *home = OrderList::Create(std::vector<Order>{stop_b, stop_c, jump}, src);
	src->orders = home;
	src->primary_order = home->index;

	CHECK(CmdInsertOrdersFromVehicle({}, OrderTargetType::OrderList, schedule->index.base(), src->index, 0).Succeeded());
	CHECK(schedule->GetNumOrders() == 1);

	SECTION("inserting before the existing order") {
		REQUIRE(CmdInsertOrdersFromVehicle(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), src->index, 0).Succeeded());
		REQUIRE(schedule->GetNumOrders() == 4);
		CHECK(schedule->GetOrderAt(0)->GetDestination().ToStationID() == b);
		CHECK(schedule->GetOrderAt(1)->GetDestination().ToStationID() == c);
		CHECK(schedule->GetOrderAt(2)->IsType(OT_CONDITIONAL));
		CHECK(schedule->GetOrderAt(2)->GetConditionSkipToOrder() == 1);
		CHECK(schedule->GetOrderAt(3)->GetDestination().ToStationID() == a);
	}

	SECTION("appending after the existing order") {
		REQUIRE(CmdInsertOrdersFromVehicle(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), src->index, 1).Succeeded());
		REQUIRE(schedule->GetNumOrders() == 4);
		CHECK(schedule->GetOrderAt(0)->GetDestination().ToStationID() == a);
		CHECK(schedule->GetOrderAt(1)->GetDestination().ToStationID() == b);
		CHECK(schedule->GetOrderAt(2)->GetDestination().ToStationID() == c);
		CHECK(schedule->GetOrderAt(3)->IsType(OT_CONDITIONAL));
		CHECK(schedule->GetOrderAt(3)->GetConditionSkipToOrder() == 2);
	}
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Schedule orders - a player-created schedule cannot be shared with a vehicle")
{
	OrderList *schedule = Create("Unshareable", OrderListID::Invalid(), false);
	Train *src = AttachTrain(schedule);
	Train *dst = Train::Create();
	dst->SetEngine();
	dst->SetFrontEngine();
	dst->owner = owner;

	CHECK(CmdCloneOrder(DoCommandFlag::Execute, CO_SHARE_PRIMARY, dst->index, src->index).Failed());
	CHECK(dst->orders == nullptr);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Schedule orders - deleting past the last order clears the schedule", "[schedule-picker]")
{
	OrderList *schedule = Create("Clearable", OrderListID::Invalid(), false);
	Order first, second;
	first.MakeGoToStation(StationID{123});
	second.MakeGoToStation(StationID{124});
	schedule->GetOrderVector() = {first, second};
	schedule->RecalculateDerivedCounters();

	CHECK(CmdDeleteOrder({}, OrderTargetType::OrderList, schedule->index.base(), 2).Succeeded());
	CHECK(schedule->GetNumOrders() == 2);
	REQUIRE(CmdDeleteOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 2).Succeeded());
	CHECK(schedule->GetNumOrders() == 0);
	CHECK(OrderList::IsValidID(schedule->index));
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Schedule picker - identical company sections respect public folders, collapse and filters", "[schedule-picker]")
{
	OrderList *shared_root = Create("B");
	OrderList *sub = Create("Local", shared_root->index);
	OrderList *visible = Create("Visible", sub->index, false);
	visible->SetPublic(true);
	OrderList *hidden = Create("Not shared", shared_root->index, false);
	const CompanyID viewer = Company::Create()->index;
	_current_company = viewer;
	OrderList *root = Create("Z");
	OrderList *own = Create("Personal", root->index, false);
	OrderList *flat = Create("No folder", OrderListID::Invalid(), false);

	using Mode = SchedulePickerMode;
	auto local = GetSchedulePickerRows(viewer, Mode::Own);
	auto others = GetSchedulePickerRows(viewer, Mode::OtherCompanies);
	REQUIRE(local.size() == 4);
	REQUIRE(others.size() == 4);
	CHECK(local[0].IsHeading());
	CHECK(local[1].id == root->index);
	CHECK(local[2].id == own->index);
	CHECK(local[2].depth == 1);
	CHECK(local[3].id == flat->index);
	CHECK(local[3].depth == 0);
	CHECK(std::ranges::all_of(local, [&](const auto &row) { return row.company == viewer; }));
	CHECK(std::ranges::all_of(others, [&](const auto &row) { return row.company == owner; }));
	CHECK(others[0].IsHeading());
	CHECK(others[1].id == shared_root->index);
	CHECK(others[2].id == sub->index);
	CHECK(others[3].id == visible->index);
	CHECK(others[3].depth == 2);
	CHECK(std::ranges::none_of(others, [&](const auto &row) { return row.id == hidden->index; }));

	const auto collapsed = GetVisibleScheduleGroups(viewer);
	auto folded = GetSchedulePickerRows(viewer, Mode::Own, nullptr, &collapsed);
	REQUIRE(folded.size() == 3);
	CHECK(folded[1].id == root->index);
	CHECK(folded[2].id == flat->index);
	auto folded_others = GetSchedulePickerRows(viewer, Mode::OtherCompanies, nullptr, &collapsed);
	REQUIRE(folded_others.size() == 2);
	CHECK(folded_others[0].IsHeading());
	CHECK(folded_others[1].id == shared_root->index);
	std::set<OrderListID> matches{shared_root->index, sub->index, visible->index};
	CHECK(GetSchedulePickerRows(viewer, Mode::Own, &matches).empty());
	auto filtered = GetSchedulePickerRows(viewer, Mode::OtherCompanies, &matches);
	REQUIRE(filtered.size() == 4);
	CHECK(filtered.front().IsHeading());
	CHECK(filtered.front().company == owner);
	CHECK(filtered.back().id == visible->index);

	_current_company = Company::Create()->index;
	OrderList *third = Create("Other public", OrderListID::Invalid(), false);
	third->SetPublic(true);
	others = GetSchedulePickerRows(viewer, Mode::OtherCompanies);
	REQUIRE(others.size() == 6);
	CHECK(others[4].IsHeading());
	CHECK(others[4].company == _current_company);
	CHECK(others[5].id == third->index);
	visible->SetPublic(false);
	CHECK(GetSchedulePickerRows(viewer, Mode::OtherCompanies, &matches).empty());
	third->SetPublic(false);
	CHECK(GetSchedulePickerRows(viewer, Mode::OtherCompanies).empty());
	CHECK(GetSchedulePickerRows(viewer, Mode::Own).size() == local.size());
}

TEST_CASE("Schedule picker - keep the modifiers used to open the part menu until the schedule is chosen", "[schedule-picker]")
{
	using Mode = SchedulePickerMode;
	CHECK(GetSchedulePickerMode(false, false) == Mode::Own);
	CHECK(GetSchedulePickerMode(true, false) == Mode::OtherCompanies);
	CHECK(GetSchedulePickerMode(false, true) == Mode::Recent);
	CHECK(GetSchedulePickerMode(true, true) == Mode::OtherCompanies);
	CHECK(GetSchedulePickerMode(false, false, Mode::OtherCompanies) == Mode::OtherCompanies);
	CHECK(GetSchedulePickerMode(false, false, Mode::Recent) == Mode::Recent);
	CHECK(GetSchedulePickerMode(false, true, Mode::OtherCompanies) == Mode::Recent);
	CHECK(GetSchedulePickerMode(true, false, Mode::Recent) == Mode::OtherCompanies);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Schedule picker - local slots and recent schedules have independent histories", "[schedule-picker]")
{
	using Mode = SchedulePickerMode;
	AutoRestoreBackup local(_local_company, owner);
	TraceRestrictClearRecentSlotsAndCounters();
	OrderList *folder = Create("Folder");
	const OrderListID invalid = OrderListID::Invalid();
	const CompanyID other = Company::Create()->index;
	_current_company = other;
	OrderList *shared = Create("Shared", invalid, false);
	shared->SetPublic(true);
	_current_company = owner;
	RecordRecentSchedule(invalid);
	RecordRecentSchedule(shared->index);
	RecordRecentSchedule(folder->index);
	REQUIRE(GetSchedulePickerRows(owner, Mode::Recent).empty());

	std::vector<OrderListID> ids;
	for (int i = 0; i < 10; ++i) {
		OrderList *ol = Create("Plan " + std::to_string(i), folder->index, false);
		ids.push_back(ol->index);
		RecordRecentSchedule(ol->index);
	}
	RecordRecentSchedule(ids[5]);
	RecordRecentSchedule(ids[5]);
	RecordRecentSchedule(shared->index);
	auto recent = GetSchedulePickerRows(owner, Mode::Recent);
	REQUIRE(recent.size() == 9);
	CHECK(recent[0].IsHeading());
	CHECK(recent[0].company == owner);
	const std::array<size_t, 8> order = {5, 9, 8, 7, 6, 4, 3, 2};
	for (size_t i = 0; i < order.size(); ++i) {
		CHECK(recent[i + 1].id == ids[order[i]]);
		CHECK(recent[i + 1].depth == 0);
	}
	CHECK(GetSchedulePickerRows(other, Mode::Recent).empty());
	const std::set<OrderListID> matches{folder->index, ids[0], ids[5], ids[9], shared->index};
	auto filtered = GetSchedulePickerRows(owner, Mode::Recent, &matches);
	REQUIRE(filtered.size() == 3);
	CHECK(filtered[1].id == ids[5]);
	CHECK(filtered[2].id == ids[9]);

	REQUIRE(CmdDeleteOrderList(DoCommandFlag::Execute, ids[5]).Succeeded());
	CHECK(GetRecentSchedules().size() == 7);
	auto replacement = Create("Replacement", invalid, false);
	REQUIRE(replacement->index == ids[5]);
	CHECK(std::ranges::none_of(GetRecentSchedules(), [&](auto id) { return id == replacement->index; }));
	TraceRestrictClearRecentSlotsAndCounters();
	CHECK(GetSchedulePickerRows(owner, Mode::Recent).empty());
	CHECK_FALSE(GetSchedulePickerRows(owner, Mode::Own).empty());
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Schedule picker - browsing cannot change a live slot, execute order or either half of a split", "[schedule-picker]")
{
	using Mode = SchedulePickerMode;
	AutoRestoreBackup local(_local_company, owner);
	auto cleanup = scope_guard([] {
		TraceRestrictClearRecentSlotsAndCounters();
		_tracerestrictslot_pool.CleanPool();
	});
	const OrderListID none = OrderListID::Invalid();
	OrderList *home = Create("Own", none, false);
	OrderList *editor = Create("Editor", none, false);
	Order station, split, execute;
	station.MakeGoToStation(StationID{123});
	station.SetDecouple(ODF_DECOUPLE);
	split.MakeDecouple();
	execute.MakeExecuteSchedule();
	editor->GetOrderVector() = {station, split, execute};
	editor->RecalculateDerivedCounters();
	Train *train = AttachTrain(home);
	TraceRestrictSlot *slot = TraceRestrictSlot::Create(owner, VehicleType::Train);
	REQUIRE(slot->Occupy(train));
	TraceRestrictRecordRecentSlot(slot->index);

	_current_company = Company::Create()->index;
	OrderList *other = Create("Shared", none, false);
	OrderList *hidden = Create("Private", none, false);
	other->SetPublic(true);
	_current_company = owner;
	auto set = [&](VehicleOrderID pos, ModifyOrderFlags flag, OrderListID id) {
		return CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, editor->index.base(), pos, flag, id.base(), INVALID_CARGO, {});
	};
	REQUIRE(set(2, MOF_EXECUTE_SCHEDULE, home->index).Succeeded());
	REQUIRE(set(1, MOF_DECOUPLE_FIRST_SCHEDULE, home->index).Succeeded());
	REQUIRE(set(1, MOF_DECOUPLE_SECOND_LOAD_SCHEDULE, other->index).Succeeded());
	RecordRecentSchedule(home->index);
	RecordRecentSchedule(other->index);
	CHECK_FALSE(set(1, MOF_DECOUPLE_FIRST_LOAD_SCHEDULE, hidden->index).Succeeded());
	CHECK_FALSE(set(2, MOF_EXECUTE_SCHEDULE, hidden->index).Succeeded());

	for (Mode mode : {Mode::Own, Mode::OtherCompanies, Mode::Recent}) {
		CHECK_FALSE(GetSchedulePickerRows(owner, mode).empty());
		CHECK(editor->GetOrderAt(2)->GetDestination().ToOrderListID() == home->index);
		CHECK(editor->GetOrderAt(1)->GetDecoupleFirstOrdersType() == ODOF_EXECUTE_SCHEDULE);
		CHECK(editor->GetOrderAt(1)->GetDecoupleFirstScheduleID() == home->index);
		CHECK(editor->GetOrderAt(1)->GetDecoupleSecondOrdersType() == ODOF_LOAD_AND_SCHEDULE);
		CHECK(editor->GetOrderAt(1)->GetDecoupleSecondScheduleID() == other->index);
		CHECK(slot->IsOccupant(train->index));
		CHECK(slot->occupants.size() == 1);
	}
	REQUIRE(set(1, MOF_DECOUPLE_FIRST_LOAD_SCHEDULE, other->index).Succeeded());
	REQUIRE(set(1, MOF_DECOUPLE_SECOND_SCHEDULE, home->index).Succeeded());
	REQUIRE(set(2, MOF_EXECUTE_SCHEDULE, other->index).Succeeded());
	CHECK(editor->GetOrderAt(1)->GetDecoupleFirstOrdersType() == ODOF_LOAD_AND_SCHEDULE);
	CHECK(editor->GetOrderAt(1)->GetDecoupleFirstScheduleID() == other->index);
	CHECK(editor->GetOrderAt(1)->GetDecoupleSecondOrdersType() == ODOF_EXECUTE_SCHEDULE);
	CHECK(editor->GetOrderAt(1)->GetDecoupleSecondScheduleID() == home->index);
	CHECK(editor->GetOrderAt(2)->GetDestination().ToOrderListID() == other->index);
	REQUIRE(set(2, MOF_EXECUTE_SCHEDULE, none).Succeeded());
	CHECK(editor->GetOrderAt(2)->GetDestination().ToOrderListID() == none);
	TraceRestrictClearRecentSlotsAndCounters();
	CHECK(slot->IsOccupant(train->index));
	slot->Vacate(train);
	CHECK(slot->occupants.empty());
	REQUIRE(slot->Occupy(train));
	slot->Vacate(train);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Couple - speed filter commands validate and update shared current orders")
{
	OrderList *schedule = Create("Speed filtered coupling", OrderListID::Invalid(), false);
	Order couple;
	couple.MakeGoToCouple();
	schedule->GetOrderVector().push_back(couple);
	schedule->RecalculateDerivedCounters();
	std::array<Train *, 2> trains;
	for (Train *&train : trains) {
		REQUIRE(Train::CanAllocateItem());
		train = Train::Create();
		train->SetEngine();
		train->SetFrontEngine();
		train->owner = owner;
		train->orders = schedule;
		schedule->AssignVehicle(train);
		train->current_order = couple;
	}
	for (ModifyOrderFlags flag : {MOF_COUPLE_REJECT_SLOWER, MOF_COUPLE_REJECT_FASTER}) {
		CHECK(CmdModifyOrder({}, OrderTargetType::OrderList, schedule->index.base(), 0, flag, 1, INVALID_CARGO, {}).Succeeded());
		CHECK_FALSE(schedule->GetOrderAt(0)->GetCoupleRejectSlower());
		CHECK_FALSE(schedule->GetOrderAt(0)->GetCoupleRejectFaster());
		CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 0, flag, 2, INVALID_CARGO, {}).Failed());
	}
	CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 0, MOF_COUPLE_REJECT_SLOWER, 1, INVALID_CARGO, {}).Succeeded());
	for (Train *train : trains) {
		CHECK(train->current_order.GetCoupleRejectSlower());
		CHECK_FALSE(train->current_order.GetCoupleRejectFaster());
	}
	CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::Vehicle, trains[0]->index.base(), 0, MOF_COUPLE_REJECT_FASTER, 1, INVALID_CARGO, {}).Succeeded());
	CHECK(schedule->GetOrderAt(0)->GetCoupleRejectSlower());
	CHECK(schedule->GetOrderAt(0)->GetCoupleRejectFaster());
	for (Train *train : trains) {
		CHECK(train->current_order.GetCoupleRejectSlower());
		CHECK(train->current_order.GetCoupleRejectFaster());
	}
	CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 0, MOF_COUPLE_REJECT_SLOWER, 0, INVALID_CARGO, {}).Succeeded());
	for (Train *train : trains) {
		CHECK_FALSE(train->current_order.GetCoupleRejectSlower());
		CHECK(train->current_order.GetCoupleRejectFaster());
	}
	for (ModifyOrderFlags flag : {MOF_COUPLE_SPEED_COMPARATOR1, MOF_COUPLE_SPEED_COMPARATOR2}) {
		CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 0, flag, 7, INVALID_CARGO, {}).Failed());
	}
	CHECK(CmdModifyOrder({}, OrderTargetType::OrderList, schedule->index.base(), 0, MOF_COUPLE_SPEED_VALUE1, 80, static_cast<CargoType>(1), {}).Succeeded());
	CHECK(schedule->GetOrderAt(0)->GetCoupleSpeedValue(0) == 0);
	for (auto [flag, value] : {std::pair{MOF_COUPLE_SPEED_COMPARATOR1, 6}, std::pair{MOF_COUPLE_SPEED_VALUE1, 80}, std::pair{MOF_COUPLE_SPEED_COMPARATOR2, 4}, std::pair{MOF_COUPLE_SPEED_VALUE2, 120}}) {
		CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 0, flag, value, (flag == MOF_COUPLE_SPEED_VALUE1 || flag == MOF_COUPLE_SPEED_VALUE2) ? static_cast<CargoType>(1) : INVALID_CARGO, {}).Succeeded());
	}
	for (Train *train : trains) {
		CHECK(train->current_order.GetCoupleSpeedComparator(0) == 6);
		CHECK(train->current_order.GetCoupleSpeedValue(0) == 80);
		CHECK(train->current_order.GetCoupleSpeedComparator(1) == 4);
		CHECK(train->current_order.GetCoupleSpeedValue(1) == 120);
		CHECK(train->current_order.GetCoupleSpeedUnit(0) == 1);
		CHECK(train->current_order.GetCoupleSpeedUnit(1) == 1);
	}
	CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::Vehicle, trains[0]->index.base(), 0, MOF_COUPLE_SPEED_VALUE2, 65535, static_cast<CargoType>(1), {}).Succeeded());
	for (Train *train : trains) CHECK(train->current_order.GetCoupleSpeedValue(1) == 65535);
	CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 0, MOF_COUPLE_SPEED_VALUE1, 75, static_cast<CargoType>(6), {}).Failed());
	CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 0, MOF_COUPLE_SPEED_VALUE1, 75, static_cast<CargoType>(0), {}).Succeeded());
	for (Train *train : trains) {
		CHECK(train->current_order.GetCoupleSpeedValue(0) == 75);
		CHECK(train->current_order.GetCoupleSpeedUnit(0) == 0);
	}
	CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 0, MOF_WAIT_COUPLE_POWER_MODE, 1, INVALID_CARGO, {}).Failed());
	schedule->GetOrderAt(0)->MakeWaitCouple();
	for (Train *train : trains) train->current_order = *schedule->GetOrderAt(0);
	CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 0, MOF_WAIT_COUPLE_POWER_MODE, 4, INVALID_CARGO, {}).Failed());
	REQUIRE(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 0, MOF_WAIT_COUPLE_POWER_MODE, 2, INVALID_CARGO, {}).Succeeded());
	REQUIRE(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::Vehicle, trains[0]->index.base(), 0, MOF_WAIT_COUPLE_POWER_VALUE, 4200, INVALID_CARGO, {}).Succeeded());
	for (Train *train : trains) {
		CHECK(train->current_order.GetWaitCouplePowerMode() == WaitCouplePowerMode::Less);
		CHECK(train->current_order.GetWaitCouplePowerValue() == 4200);
	}
	CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::OrderList, schedule->index.base(), 0, MOF_COUPLE_REJECT_FASTER, 1, INVALID_CARGO, {}).Failed());
}


TEST_CASE_METHOD(ScheduleGroupFixture, "Decouple - moving shared trains survive order vector reallocation")
{
	const bool edit_list = GENERATE(false, true);
	OrderList *schedule = Create("Moving split", OrderListID::Invalid(), false);
	Order station;
	station.MakeGoToStation(StationID{123});
	schedule->GetOrderVector() = std::vector<Order>{station};
	schedule->RecalculateDerivedCounters();
	std::array<Train *, 2> trains;
	for (Train *&train : trains) {
		train = Train::Create();
		train->SetEngine();
		train->SetFrontEngine();
		train->owner = owner;
		train->orders = schedule;
		schedule->AssignVehicle(train);
		train->current_order = station;
		train->cur_real_order_index = train->cur_implicit_order_index = 0;
		train->cur_speed = 80;
	}
	const auto target = edit_list ? OrderTargetType::OrderList : OrderTargetType::Vehicle;
	const uint32_t id = edit_list ? schedule->index.base() : trains[0]->index.base();
	const Order *old_address = schedule->GetOrderAt(0);
	REQUIRE(schedule->GetOrderVector().capacity() == 1);
	CHECK(CmdModifyOrder({}, target, id, 0, MOF_DECOUPLE, 1, static_cast<CargoType>(0), {}).Succeeded());
	CHECK(schedule->GetNumOrders() == 1);
	CHECK(schedule->GetOrderAt(0)->GetDecouple() == ODF_NOTHING);
	REQUIRE(CmdModifyOrder(DoCommandFlag::Execute, target, id, 0, MOF_DECOUPLE, 1, static_cast<CargoType>(0), {}).Succeeded());
	REQUIRE(schedule->GetNumOrders() == 2);
	CHECK(schedule->GetOrderAt(0) != old_address);
	CHECK(schedule->GetOrderAt(0)->GetDecouple() == ODF_DECOUPLE);
	CHECK(schedule->GetOrderAt(1)->IsType(OT_DECOUPLE));
	for (Train *train : trains) {
		CHECK(train->current_order.IsType(OT_GOTO_STATION));
		CHECK(train->current_order.GetDecouple() == ODF_DECOUPLE);
		CHECK(train->cur_real_order_index == 0);
		CHECK(train->cur_implicit_order_index == 0);
		CHECK(train->cur_speed == 80);
	}
	REQUIRE(CmdModifyOrder(DoCommandFlag::Execute, target, id, 0, MOF_DECOUPLE, 0, static_cast<CargoType>(0), {}).Succeeded());
	CHECK(schedule->GetNumOrders() == 1);
	for (Train *train : trains) CHECK(train->current_order.GetDecouple() == ODF_NOTHING);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Decouple - insertion failure leaves station and active order unchanged")
{
	const bool edit_list = GENERATE(false, true);
	OrderList *schedule = Create("Full split", OrderListID::Invalid(), false);
	Order station;
	station.MakeGoToStation(StationID{123});
	schedule->GetOrderVector().assign(MAX_VEH_ORDER_ID, station);
	schedule->RecalculateDerivedCounters();
	Train *train = Train::Create();
	train->SetEngine();
	train->SetFrontEngine();
	train->owner = owner;
	train->orders = schedule;
	schedule->AssignVehicle(train);
	train->current_order = station;
	const auto target = edit_list ? OrderTargetType::OrderList : OrderTargetType::Vehicle;
	const uint32_t id = edit_list ? schedule->index.base() : train->index.base();
	for (DoCommandFlags flags : {DoCommandFlags{}, DoCommandFlags{DoCommandFlag::Execute}}) {
		CHECK(CmdModifyOrder(flags, target, id, 0, MOF_DECOUPLE, 1, static_cast<CargoType>(0), {}).Failed());
		CHECK(schedule->GetNumOrders() == MAX_VEH_ORDER_ID);
		CHECK(schedule->GetOrderAt(0)->GetDecouple() == ODF_NOTHING);
		CHECK(train->current_order.GetDecouple() == ODF_NOTHING);
	}
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Decouple - disabling a missing marker preserves other orders and sharing")
{
	const bool has_successor = GENERATE(false, true);
	OrderList *schedule = Create("Legacy split", OrderListID::Invalid(), false);
	Order station;
	station.MakeGoToStation(StationID{123});
	station.SetDecouple(ODF_DECOUPLE);
	schedule->GetOrderVector().push_back(station);
	if (has_successor) schedule->GetOrderVector().push_back(station);
	schedule->RecalculateDerivedCounters();
	Train *train = Train::Create();
	train->SetEngine();
	train->SetFrontEngine();
	train->owner = owner;
	train->orders = schedule;
	schedule->AssignVehicle(train);
	train->current_order = station;
	CHECK(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::Vehicle, train->index.base(), 0, MOF_DECOUPLE, 2, static_cast<CargoType>(0), {}).Failed());
	REQUIRE(CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::Vehicle, train->index.base(), 0, MOF_DECOUPLE, 0, static_cast<CargoType>(0), {}).Succeeded());
	CHECK(train->orders == schedule);
	CHECK(schedule->GetNumOrders() == (has_successor ? 2 : 1));
	CHECK(schedule->GetOrderAt(0)->GetDecouple() == ODF_NOTHING);
	if (has_successor) CHECK(schedule->GetOrderAt(1)->GetDecouple() == ODF_DECOUPLE);
}


TEST_CASE_METHOD(ScheduleGroupFixture, "Couple - speed bound sources switch atomically and synchronise active orders")
{
	const bool edit_list = GENERATE(false, true);
	OrderList *schedule = Create("Speed bounds", OrderListID::Invalid(), false);
	Order couple;
	couple.MakeGoToCouple();
	couple.SetCoupleSpeedValue(0, 80);
	couple.SetCoupleSpeedValue(1, 120);
	couple.SetCoupleSpeedUnit(0, 0);
	schedule->GetOrderVector().push_back(couple);
	schedule->RecalculateDerivedCounters();
	std::array<Train *, 2> trains;
	for (Train *&train : trains) {
		train = Train::Create();
		train->SetEngine();
		train->SetFrontEngine();
		train->owner = owner;
		train->orders = schedule;
		schedule->AssignVehicle(train);
		train->current_order = couple;
	}
	const auto target = edit_list ? OrderTargetType::OrderList : OrderTargetType::Vehicle;
	const uint32_t id = edit_list ? schedule->index.base() : trains[0]->index.base();
	for (uint row = 0; row < 2; row++) {
		const ModifyOrderFlags mof = row == 0 ? MOF_COUPLE_SPEED_MIN_MODE : MOF_COUPLE_SPEED_MAX_MODE;
		for (CoupleSpeedBoundMode mode : {CoupleSpeedBoundMode::OwnMax, CoupleSpeedBoundMode::Manual, CoupleSpeedBoundMode::Disabled}) {
			const auto before = schedule->GetOrderAt(0)->GetCoupleSpeedBoundMode(row);
			CHECK(CmdModifyOrder({}, target, id, 0, mof, to_underlying(mode), INVALID_CARGO, {}).Succeeded());
			CHECK(schedule->GetOrderAt(0)->GetCoupleSpeedBoundMode(row) == before);
			REQUIRE(CmdModifyOrder(DoCommandFlag::Execute, target, id, 0, mof, to_underlying(mode), INVALID_CARGO, {}).Succeeded());
			for (const Order *order : {schedule->GetOrderAt(0), &trains[0]->current_order, &trains[1]->current_order}) {
				CHECK(order->GetCoupleSpeedBoundMode(row) == mode);
				CHECK(order->GetCoupleSpeedComparator(row) == (mode == CoupleSpeedBoundMode::Manual ? to_underlying(row == 0 ? OrderConditionComparator::MoreThanOrEqual : OrderConditionComparator::LessThanOrEqual) + 1 : 0));
				CHECK((row == 0 ? order->GetCoupleRejectFaster() : order->GetCoupleRejectSlower()) == (mode == CoupleSpeedBoundMode::OwnMax));
				CHECK(order->GetCoupleSpeedBoundMode(1 - row) == CoupleSpeedBoundMode::Disabled);
				CHECK(order->GetCoupleSpeedValue(0) == 80);
				CHECK(order->GetCoupleSpeedValue(1) == 120);
				CHECK(order->GetCoupleSpeedUnit(0) == 0);
			}
		}
		CHECK(CmdModifyOrder(DoCommandFlag::Execute, target, id, 0, mof, 3, INVALID_CARGO, {}).Failed());
	}
	Order legacy;
	legacy.MakeGoToCouple();
	legacy.SetCoupleSpeedComparator(0, 2); // Existing not-equal criteria remain unchanged until edited.
	CHECK(legacy.GetCoupleSpeedBoundMode(0) == CoupleSpeedBoundMode::Manual);
	CHECK(legacy.GetCoupleSpeedComparator(0) == 2);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Independent timetable condition edits use their order list")
{
	OrderList *list = Create("Independent conditions", OrderListID::Invalid(), false);
	Order condition;
	condition.MakeConditional(1);
	Order station;
	station.MakeGoToStation(StationID{123});
	list->GetOrderVector() = {condition, station, station};
	list->RecalculateDerivedCounters();
	auto modify = [&](DoCommandFlags flags, ModifyOrderFlags change, uint16_t value) {
		return CmdModifyOrder(flags, OrderTargetType::OrderList, list->index.base(), 0, change, value, INVALID_CARGO, {});
	};
	CHECK(modify({}, MOF_COND_DESTINATION, 2).Succeeded());
	CHECK(list->GetOrderAt(0)->GetConditionSkipToOrder() == 1);
	CHECK(modify({}, MOF_COND_DESTINATION, 0).Failed());
	CHECK(modify(DoCommandFlag::Execute, MOF_COND_DESTINATION, 3).Failed());
	REQUIRE(modify(DoCommandFlag::Execute, MOF_COND_DESTINATION, 2).Succeeded());
	CHECK(list->GetOrderAt(0)->GetConditionSkipToOrder() == 2);

	auto cleanup = scope_guard([] { _tracerestrictslot_pool.CleanPool(); });
	TraceRestrictSlot *slot = TraceRestrictSlot::Create(owner, VehicleType::Train);
	REQUIRE(modify(DoCommandFlag::Execute, MOF_COND_VARIABLE, to_underlying(OrderConditionVariable::SlotOccupancy)).Succeeded());
	REQUIRE(modify(DoCommandFlag::Execute, MOF_COND_VALUE, slot->index.base()).Succeeded());
	REQUIRE(modify(DoCommandFlag::Execute, MOF_COND_VARIABLE, to_underlying(OrderConditionVariable::VehicleInSlot)).Succeeded());
	CHECK(list->GetOrderAt(0)->GetXData() == slot->index);
	REQUIRE(modify(DoCommandFlag::Execute, MOF_COND_VALUE, slot->index.base()).Succeeded());
	CHECK(list->GetOrderAt(0)->GetXData() == slot->index);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Station removal fixes dormant lists, jumps and suspended resume positions")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { _vehicle_pool.CleanPool(); _station_pool.CleanPool(); DeallocateMap(); });
	const StationID removed{123};
	Order station;
	station.MakeGoToStation(removed);
	station.SetWaitTime(10);
	station.SetWaitTimetabled(true);
	station.SetTravelTime(20);
	station.SetTravelTimetabled(true);
	Order survivor;
	survivor.MakeGoToStation(StationID{124});
	Order implicit;
	implicit.MakeImplicit(removed);
	Order condition;
	condition.MakeConditional(2);
	condition.SetConditionVariable(OrderConditionVariable::CargoWaitingAmount);
	condition.SetConditionStationID(removed);
	condition.SetConditionViaStationID(removed);
	Order jump_to_deleted;
	jump_to_deleted.MakeConditional(1);
	jump_to_deleted.SetConditionVariable(OrderConditionVariable::Unconditionally);

	OrderList *active = Create("Detour", OrderListID::Invalid(), false);
	active->GetOrderVector() = {survivor};
	active->RecalculateDerivedCounters();
	OrderList *home = OrderList::Create();
	home->GetOrderVector() = {condition, implicit, survivor, station, jump_to_deleted};
	home->RecalculateDerivedCounters();
	OrderList *unattached = Create("Unattached detour", OrderListID::Invalid(), false);
	unattached->GetOrderVector() = {condition, implicit, survivor, station, jump_to_deleted};
	unattached->RecalculateDerivedCounters();

	Train *v = AttachTrain(active);
	v->primary_order = home->index;
	v->primary_order_index = 2;
	v->execute_schedule_stack.push_back(home->index.base() | (uint32_t{3} << 16));
	v->execute_schedule_stack.push_back(unattached->index.base() | (uint32_t{1} << 16));
	v->current_order = condition;
	Train *other = AttachTrain(active);
	other->current_order = station;
	REQUIRE(v->IsExecutingSchedule());
	REQUIRE(home->GetFirstSharedVehicle() == nullptr);

	RemoveOrderFromAllVehicles(OT_GOTO_STATION, removed);
	REQUIRE(Station::CreateAtIndex(removed, TileXY(10, 10))->index == removed);
	for (const OrderList *list : {home, unattached}) {
		REQUIRE(list->GetNumOrders() == 4);
		CHECK(list->GetOrderAt(0)->GetConditionSkipToOrder() == 1);
		CHECK(list->GetOrderAt(0)->GetConditionStationID() == StationID::Invalid());
		CHECK(list->GetOrderAt(0)->HasConditionViaStation());
		CHECK(list->GetOrderAt(0)->GetConditionViaStationID() == StationID::Invalid());
		CHECK(list->GetOrderAt(1)->GetDestination() == survivor.GetDestination());
		CHECK(list->GetOrderAt(2)->IsType(OT_DUMMY));
		CHECK(list->GetOrderAt(2)->GetWaitTime() == 0);
		CHECK(list->GetOrderAt(2)->GetTimetabledTravel() == 20);
		CHECK(list->GetTotalDuration() == 20);
		CHECK(list->GetOrderAt(3)->GetConditionSkipToOrder() == 1);
	}
	CHECK(v->current_order.GetConditionStationID() == StationID::Invalid());
	CHECK(v->current_order.GetConditionViaStationID() == StationID::Invalid());
	/* Even when the tested station is valid, an invalid via must not match
	 * the empty/unrouted cargo bucket (the default comparison is equal to 0). */
	Order via_only = v->current_order;
	via_only.SetConditionStationID(removed);
	CHECK(ProcessConditionalOrder(&via_only, v, PCO_DEFERRED) == INVALID_VEH_ORDER_ID);
	v->cargo_type = static_cast<CargoType>(0);
	v->cargo_cap = 10;
	via_only.SetConditionVariable(OrderConditionVariable::CargoWaitingAmountPercentage);
	CHECK(ProcessConditionalOrder(&via_only, v, PCO_DEFERRED) == INVALID_VEH_ORDER_ID);
	CHECK(other->current_order.IsType(OT_DUMMY));
	CHECK(v->primary_order_index == 1);
	REQUIRE(v->execute_schedule_stack.size() == 2);
	CHECK((v->execute_schedule_stack[0] >> 16) == 2);
	CHECK((v->execute_schedule_stack[1] >> 16) == 1);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "PBS order lookahead leaves an executed schedule and its shared chain intact")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { _vehicle_pool.CleanPool(); _station_pool.CleanPool(); DeallocateMap(); });
	const StationID unavailable{123};
	if (GENERATE(false, true)) Station::CreateAtIndex(unavailable, TileXY(10, 10)); // Station, but no rail facilities.
	Order reached;
	reached.MakeGoToStation(StationID{124});
	Order missing;
	missing.MakeGoToStation(unavailable);
	OrderList *detour = Create("Shared detour", OrderListID::Invalid(), false);
	detour->GetOrderVector() = {reached, missing};
	detour->RecalculateDerivedCounters();
	OrderList *home = OrderList::Create();
	home->GetOrderVector() = {reached};
	home->RecalculateDerivedCounters();
	Train *v = AttachTrain(detour);
	Train *peer = AttachTrain(detour);
	v->primary_order = home->index;
	v->primary_order_index = 0;
	v->execute_schedule_stack.push_back(home->index.base());
	v->cur_implicit_order_index = v->cur_real_order_index = v->cur_timetable_order_index = 0;
	v->current_order = reached;
	v->current_order.MakeLoading(true);
	v->last_station_visited = reached.GetDestination().ToStationID();
	v->dest_tile = TileXY(12, 12);
	REQUIRE(v->IsExecutingSchedule());

	CHECK(v->StopFoundAtVehiclePosition());
	REQUIRE(v->orders == detour);
	CHECK(detour->GetFirstSharedVehicle() == v);
	CHECK(v->NextShared() == peer);
	CHECK(peer->PreviousShared() == v);
	CHECK(home->GetNumVehicles() == 0);
	CHECK(v->primary_order == home->index);
	CHECK(v->primary_order_index == 0);
	CHECK(v->execute_schedule_stack.size() == 1);
	CHECK_FALSE(detour->GetFirstOrder()->IsTravelTimetabled());
	CHECK(v->current_order.IsType(OT_LOADING));
	CHECK(v->dest_tile == TileXY(12, 12));
	CHECK(v->last_station_visited == reached.GetDestination().ToStationID());
	CHECK(v->cur_implicit_order_index == 0);
	CHECK(v->cur_real_order_index == 0);
	CHECK(v->cur_timetable_order_index == 0);

	Order execute;
	execute.MakeExecuteSchedule();
	execute.SetDestination(home->index);
	CHECK_FALSE(UpdateOrderDest(v, &execute, 0, true));
	CHECK(v->orders == detour);
	CHECK(v->current_order.IsType(OT_LOADING));
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Skipping a waiting detour never applies the old selection to the home list")
{
	const auto home_count = GENERATE(1u, 3u);
	Order stop;
	stop.MakeGoToStation(StationID{123});
	OrderList *home = OrderList::Create();
	home->GetOrderVector().resize(home_count, stop);
	home->RecalculateDerivedCounters();
	OrderList *detour = Create("Waiting detour", OrderListID::Invalid(), false);
	detour->GetOrderVector() = {stop, stop, stop, stop};
	detour->RecalculateDerivedCounters();
	Train *v = AttachTrain(detour);
	const VehicleOrderID resume = home_count == 1 ? 0 : 1;
	v->primary_order = home->index;
	v->primary_order_index = resume;
	v->cur_implicit_order_index = v->cur_real_order_index = v->cur_timetable_order_index = 3;
	v->current_order = stop;
	v->current_order.MakeWaiting();
	REQUIRE(v->IsExecutingSchedule());

	/* Index 2 belongs to the detour, even if the home list also has one. */
	CHECK(CmdSkipToOrder({}, v->index, 2).Succeeded());
	CHECK(v->orders == detour);
	REQUIRE(CmdSkipToOrder(DoCommandFlag::Execute, v->index, 2).Succeeded());
	CHECK(v->orders == home);
	CHECK_FALSE(v->IsExecutingSchedule());
	CHECK(v->cur_implicit_order_index == resume);
	CHECK(v->cur_real_order_index == resume);
	CHECK(v->cur_timetable_order_index == resume);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Station removal clears optional coupling and flight destinations in order copies")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { _order_backup_pool.CleanPool(); _vehicle_pool.CleanPool(); _station_pool.CleanPool(); DeallocateMap(); });
	const StationID removed{123};
	const StationID market{124};
	Order wait;
	wait.MakeWaitCouple();
	wait.SetWaitCoupleStation(removed);
	wait.SetWaitCoupleTraction(2);
	Order flight;
	flight.MakeExternalFlight(market);
	flight.SetExternalReturnAirport(removed);
	Order surface_trip;
	surface_trip.MakeGoToDepot(DepotID{17}, OrderDepotTypeFlag::PartOfOrders);
	surface_trip.SetDepotExtraFlags(OrderDepotExtraFlag::ExternalTrip);
	surface_trip.SetExternalReturnDepot(DepotID{removed.base()});
	OrderList *list = Create("Optional order destinations", OrderListID::Invalid(), false);
	list->GetOrderVector() = {wait, flight, surface_trip};
	list->RecalculateDerivedCounters();
	Train *v = AttachTrain(list);
	v->tile = TileXY(11, 11);
	v->current_order = wait;
	v->dest_tile = TileXY(10, 10);
	OrderBackup::Backup(v, ClientID::Server);
	REQUIRE(OrderBackup::GetNumItems() == 1);
	Aircraft *a = Aircraft::Create();
	a->subtype = AIR_AIRCRAFT;
	a->current_order = flight;
	a->current_order.MakeWaiting();
	a->external_return_airport = removed;
	a->external_return_airport_tile = v->dest_tile;

	RemoveOrderFromAllVehicles(OT_GOTO_STATION, removed);
	Station::CreateAtIndex(removed, TileXY(10, 10)); // Reuse the ID, even at the same tile.
	CHECK(v->current_order.IsType(OT_WAIT_COUPLE));
	CHECK_FALSE(v->current_order.HasWaitCoupleStation());
	CHECK(v->dest_tile == INVALID_TILE);
	CHECK(v->current_order.GetWaitCoupleTraction() == 2);
	CHECK(a->current_order.IsType(OT_WAITING));
	CHECK(a->current_order.HasExternalFlightPolicy());
	CHECK(a->current_order.GetExternalReturnAirport() == StationID::Invalid());
	CHECK(a->external_return_airport == StationID::Invalid());
	CHECK(a->external_return_airport_tile == INVALID_TILE);
	CHECK(list->GetOrderAt(1)->IsExternalFlightOrder());
	CHECK(list->GetOrderAt(1)->GetDestination() == market);
	CHECK(list->GetOrderAt(1)->GetExternalReturnAirport() == StationID::Invalid());
	CHECK_FALSE(list->GetOrderAt(0)->HasWaitCoupleStation());
	CHECK(list->GetOrderAt(0)->GetWaitCoupleTraction() == 2);
	CHECK(list->GetOrderAt(2)->GetExternalReturnDepot() == DepotID{removed.base()});
	REQUIRE(OrderBackup::GetNumItems() == 1);
	for (const Order *order : (*OrderBackup::Iterate().begin())->Orders()) {
		if (order->IsType(OT_WAIT_COUPLE)) CHECK_FALSE(order->HasWaitCoupleStation());
		if (order->IsExternalFlightOrder()) CHECK(order->GetExternalReturnAirport() == StationID::Invalid());
	}
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Waypoint removal clears stored and live couple checkpoints")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { _order_backup_pool.CleanPool(); _vehicle_pool.CleanPool(); _station_pool.CleanPool(); DeallocateMap(); });
	const StationID removed{123};
	const StationID kept_station{124};
	Order couple;
	couple.MakeGoToCouple();
	couple.SetCoupleCheckPoint(removed);
	couple.SetCoupleStation(kept_station);
	Order wait;
	wait.MakeWaitCouple();
	wait.SetWaitCoupleStation(kept_station);
	OrderList *list = Create("Checkpoint orders", OrderListID::Invalid(), false);
	list->GetOrderVector() = {couple, wait};
	list->RecalculateDerivedCounters();
	Train *v = AttachTrain(list);
	v->tile = TileXY(11, 11);
	v->current_order = couple;
	OrderBackup::Backup(v, ClientID::Server);
	REQUIRE(OrderBackup::GetNumItems() == 1);

	RemoveOrderFromAllVehicles(OT_GOTO_WAYPOINT, removed);
	CHECK(v->current_order.IsType(OT_GOTO_COUPLE));
	CHECK_FALSE(v->current_order.HasCoupleCheckPoint());
	CHECK(v->current_order.GetCoupleStation() == kept_station);
	CHECK(list->GetOrderAt(0)->IsType(OT_GOTO_COUPLE));
	CHECK_FALSE(list->GetOrderAt(0)->HasCoupleCheckPoint());
	CHECK(list->GetOrderAt(0)->GetCoupleStation() == kept_station);
	CHECK(list->GetOrderAt(1)->GetWaitCoupleStation() == kept_station);
	REQUIRE(OrderBackup::GetNumItems() == 1);
	for (const Order *order : (*OrderBackup::Iterate().begin())->Orders()) {
		if (order->IsType(OT_GOTO_COUPLE)) {
			CHECK_FALSE(order->HasCoupleCheckPoint());
			CHECK(order->GetCoupleStation() == kept_station);
		} else if (order->IsType(OT_WAIT_COUPLE)) {
			CHECK(order->GetWaitCoupleStation() == kept_station);
		}
	}
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Afterload repairs only dormant order station references")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { _vehicle_pool.CleanPool(); _station_pool.CleanPool(); DeallocateMap(); });
	Station *station = Station::Create(TileXY(10, 10));
	station->facilities.Set(StationFacility::Train);
	Station *airport = Station::Create(TileXY(20, 20));
	airport->facilities.Set(StationFacility::Airport);
	const Waypoint *waypoint = Waypoint::Create(TileXY(30, 30));
	const StationID vacant{123};

	Order bad_stop;
	bad_stop.MakeGoToStation(waypoint->index);
	bad_stop.SetWaitTime(10);
	bad_stop.SetWaitTimetabled(true);
	bad_stop.SetTravelTime(20);
	bad_stop.SetTravelTimetabled(true);
	Order implicit;
	implicit.MakeImplicit(vacant);
	Order stop;
	stop.MakeGoToStation(station->index);
	Order waypoint_order;
	waypoint_order.MakeGoToWaypoint(waypoint->index);
	Order bad_waypoint;
	bad_waypoint.MakeGoToWaypoint(station->index);
	Order amount;
	amount.MakeConditional(4);
	amount.SetConditionVariable(OrderConditionVariable::CargoWaitingAmount);
	amount.SetConditionStationID(station->index);
	amount.SetConditionViaStationID(vacant);
	Order percentage = amount;
	percentage.SetConditionVariable(OrderConditionVariable::CargoWaitingAmountPercentage);
	percentage.SetConditionStationID(waypoint->index);
	percentage.SetConditionViaStationID(waypoint->index);
	Order flight;
	flight.MakeExternalFlight(vacant);
	flight.SetExternalReturnAirport(station->index); // Valid station, but not an airport.
	Order wait;
	wait.MakeWaitCouple();
	wait.SetWaitCoupleStation(airport->index); // Valid station, but not a rail station.
	Order label;
	label.MakeLabel(OLST_DEPARTURES_VIA);
	label.SetDestination(vacant);
	Order valid_amount = amount;
	valid_amount.SetConditionViaStationID(airport->index);
	Order valid_flight = flight;
	valid_flight.SetExternalReturnAirport(airport->index);
	Order valid_wait = wait;
	valid_wait.SetWaitCoupleStation(station->index);
	OrderList *home = OrderList::Create();
	home->GetOrderVector() = {bad_stop, implicit, amount, percentage, stop, waypoint_order, bad_waypoint, flight, wait, label, valid_amount, valid_flight, valid_wait};
	home->RecalculateDerivedCounters();
	OrderList *active = Create("Active orders untouched", OrderListID::Invalid(), false);
	active->GetOrderVector() = {bad_stop, amount};
	active->RecalculateDerivedCounters();
	Train *v = AttachTrain(active);
	v->primary_order = home->index;
	v->primary_order_index = 4;
	v->current_order = bad_stop;
	GoodsEntry &goods = station->goods[static_cast<CargoType>(0)];
	goods.CreateData().flows.AddFlow(station->index, vacant, 100);

	for (int pass = 0; pass < 2; ++pass) {
		RepairDormantOrderStationReferences();
		REQUIRE(home->GetNumOrders() == 12);
		CHECK(home->GetOrderAt(0)->IsType(OT_DUMMY));
		CHECK(home->GetOrderAt(0)->GetWaitTime() == 0);
		CHECK(home->GetOrderAt(0)->GetTimetabledTravel() == 20);
		CHECK(home->GetTotalDuration() == 20);
		CHECK(home->GetOrderAt(1)->GetConditionSkipToOrder() == 3);
		CHECK(home->GetOrderAt(1)->GetConditionStationID() == station->index);
		CHECK(home->GetOrderAt(1)->HasConditionViaStation());
		CHECK(home->GetOrderAt(1)->GetConditionViaStationID() == StationID::Invalid());
		CHECK(home->GetOrderAt(2)->GetConditionStationID() == StationID::Invalid());
		CHECK(home->GetOrderAt(2)->HasConditionViaStation());
		CHECK(home->GetOrderAt(2)->GetConditionViaStationID() == StationID::Invalid());
		CHECK(home->GetOrderAt(3)->IsType(OT_GOTO_STATION));
		CHECK(home->GetOrderAt(3)->GetDestination() == station->index);
		CHECK(home->GetOrderAt(4)->IsType(OT_GOTO_WAYPOINT));
		CHECK(home->GetOrderAt(5)->IsType(OT_DUMMY));
		CHECK(home->GetOrderAt(6)->IsExternalFlightOrder());
		CHECK(home->GetOrderAt(6)->GetDestination() == vacant);
		CHECK(home->GetOrderAt(6)->GetExternalReturnAirport() == StationID::Invalid());
		CHECK(home->GetOrderAt(7)->IsType(OT_WAIT_COUPLE));
		CHECK_FALSE(home->GetOrderAt(7)->HasWaitCoupleStation());
		CHECK(home->GetOrderAt(8)->IsType(OT_DUMMY));
		CHECK(home->GetOrderAt(9)->GetConditionViaStationID() == airport->index);
		CHECK(home->GetOrderAt(10)->GetExternalReturnAirport() == airport->index);
		CHECK(home->GetOrderAt(11)->GetWaitCoupleStation() == station->index);
		CHECK(v->primary_order_index == 3);
		CHECK(v->orders == active);
		CHECK(active->GetOrderAt(0)->IsType(OT_GOTO_STATION));
		CHECK(active->GetOrderAt(1)->GetConditionViaStationID() == vacant);
		CHECK(v->current_order.IsType(OT_GOTO_STATION));
		CHECK(v->current_order.GetDestination() == waypoint->index);
		const auto &flows = goods.data->flows;
		const auto flow = flows.find(station->index);
		REQUIRE(flow != flows.end());
		CHECK(flow->GetShare(vacant) == 100);
	}
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Depot removal sweeps unmounted schedules in both single and batch mode")
{
	const bool batch = GENERATE(false, true);
	OrderList *list = Create("Dormant depot orders", OrderListID::Invalid(), false);
	const DepotID depot{123};
	Order fixed;
	fixed.MakeGoToDepot(depot, OrderDepotTypeFlag::PartOfOrders);
	Order nearest;
	nearest.MakeGoToDepot(DepotID::Invalid(), OrderDepotTypeFlag::PartOfOrders, ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS, ODATFB_NEAREST_DEPOT);
	list->GetOrderVector() = {fixed, nearest};
	list->RecalculateDerivedCounters();

	if (batch) StartRemoveOrderFromAllVehiclesBatch();
	RemoveOrderFromAllVehicles(OT_GOTO_DEPOT, depot);
	if (batch) {
		CHECK(list->GetFirstOrder()->IsType(OT_GOTO_DEPOT));
		StopRemoveOrderFromAllVehiclesBatch();
	}
	CHECK(list->GetFirstOrder()->IsType(OT_DUMMY));
	CHECK(list->GetLastOrder()->IsType(OT_GOTO_DEPOT));
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Depot cleanup preserves typed orders on station ID collisions")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { _vehicle_pool.CleanPool(); _station_pool.CleanPool(); _depot_pool.CleanPool(); DeallocateMap(); });
	const DepotID depot{123};
	Station *station = Station::CreateAtIndex(StationID{depot.base()}, TileXY(10, 10));
	Depot *ground = Depot::CreateAtIndex(depot, TileXY(20, 20));
	MakeRailDepot(ground->xy, owner, depot, DiagDirection::NE, RAILTYPE_RAIL);
	Order order;
	order.MakeGoToDepot(depot, OrderDepotTypeFlag::PartOfOrders);
	OrderList *untagged = Create("Untyped depot destination", OrderListID::Invalid(), false);
	OrderList *typed = Create("Train depot destination", OrderListID::Invalid(), false);
	for (OrderList *list : {untagged, typed}) {
		list->GetOrderVector() = {order};
		list->RecalculateDerivedCounters();
	}
	AttachTrain(typed);

	RemoveOrderFromAllVehicles(OT_GOTO_STATION, station->index);
	CHECK(typed->GetFirstOrder()->IsType(OT_GOTO_DEPOT));
	CHECK(untagged->GetFirstOrder()->IsType(OT_GOTO_DEPOT));

	/* A real hangar and ground depot sharing the number cannot be distinguished
	 * without a vehicle type. Drop only the genuinely ambiguous order. */
	station->airport.hangar = Depot::Create(TileXY(10, 10));
	RemoveOrderFromAllVehicles(OT_GOTO_DEPOT, station->index, true);
	CHECK(typed->GetFirstOrder()->IsType(OT_GOTO_DEPOT));
	CHECK(untagged->GetFirstOrder()->IsType(OT_DUMMY));
}

TEST_CASE_METHOD(ScheduleGroupFixture, "LinkGraph separates cargo by policies across list boundaries")
{
	enum class Transition { Execute, Decouple, Resume };
	const auto transition = GENERATE(Transition::Execute, Transition::Decouple, Transition::Resume);
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		LinkGraphSchedule::Clear();
		_link_graph_pool.CleanPool();
		DeallocateMap();
	});
	Station *a = Station::Create(TileXY(10, 10));
	Station *b = Station::Create(TileXY(15, 10));
	Station *c = Station::Create(TileXY(20, 10));
	Station *d = Station::Create(TileXY(25, 10));
	auto stop = [](const Station *st) {
		Order order;
		order.MakeGoToStation(st->index);
		return order;
	};
	const auto cargo0 = static_cast<CargoType>(0);
	const auto cargo1 = static_cast<CargoType>(1);
	Order filtered_stop = stop(b);
	filtered_stop.SetLoadType(OrderLoadType::CargoTypeLoad);
	filtered_stop.SetLoadType(OrderLoadType::NoLoad, cargo0);
	filtered_stop.SetUnloadType(OrderUnloadType::CargoTypeUnload);
	filtered_stop.SetUnloadType(OrderUnloadType::NoUnload, cargo0);

	OrderList *active = Create("Active cargo route", OrderListID::Invalid(), false);
	OrderList *target = Create("Other cargo route", OrderListID::Invalid(), false);
	if (transition == Transition::Resume) {
		active->GetOrderVector() = {stop(a)};
		target->GetOrderVector() = {stop(c), filtered_stop, stop(d)};
	} else {
		Order crossing;
		if (transition == Transition::Execute) {
			crossing.MakeExecuteSchedule();
			crossing.SetDestination(target->index);
		} else {
			crossing.MakeDecouple();
			crossing.SetDecoupleSecondScheduleID(target->index);
		}
		active->GetOrderVector() = {stop(a), crossing, stop(c)};
		target->GetOrderVector() = {filtered_stop, stop(d)};
	}
	active->RecalculateDerivedCounters();
	target->RecalculateDerivedCounters();

	Train *v = AttachTrain(active);
	v->cur_implicit_order_index = 0;
	if (transition == Transition::Resume) {
		v->primary_order = target->index;
		v->primary_order_index = 1;
	}
	v->vcache.cached_max_speed = 100;
	v->cargo_type = cargo0;
	v->cargo_cap = v->refit_cap = 20;
	Train *wagon = Train::Create();
	wagon->SetWagon();
	wagon->owner = owner;
	wagon->cargo_type = cargo1;
	wagon->cargo_cap = wagon->refit_cap = 30;
	v->SetNext(wagon);

	LinkRefresher::Run(v, true, false, CargoTypes{cargo0, cargo1});
	auto capacity = [](const Station *from, const Station *to, CargoType cargo) {
		const GoodsEntry &src = from->goods[cargo];
		const GoodsEntry &dst = to->goods[cargo];
		const LinkGraph *graph = LinkGraph::GetIfValid(src.link_graph);
		return graph != nullptr && src.link_graph == dst.link_graph ? graph->GetConstEdge(src.node, dst.node).Capacity() : 0u;
	};
	CHECK(capacity(a, b, cargo0) == 0);
	CHECK(capacity(a, d, cargo0) == 20);
	CHECK(capacity(a, b, cargo1) == 30);
	CHECK(capacity(b, d, cargo1) == 30);
	CHECK(capacity(a, d, cargo1) == 0);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger forecast - measured timetable edits invalidate that order list's plan")
{
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AutoRestoreBackup through_fares(_settings_game.linkgraph.passenger_through_fares, false);
	AutoRestoreBackup route_fares(_settings_game.linkgraph.passenger_route_fares, false);
	PassengerServices::ClearTickTimetable();
	auto cleanup = scope_guard([] { PassengerServices::ClearTickTimetable(); });

	OrderList *plan = Create("Measured leg", OrderListID::Invalid(), false);
	Order first, second;
	first.MakeGoToStation(StationID{123});
	second.MakeGoToStation(StationID{124});
	plan->GetOrderVector() = {first, second};
	plan->RecalculateDerivedCounters();

	Train *train = AttachTrain(plan);
	train->SetPrimary(train);
	train->engine_type = EngineID::Invalid();
	train->cargo_type = pax;
	train->cargo_cap = 20;
	train->cur_real_order_index = 0;
	train->cur_implicit_order_index = 0;
	train->cur_timetable_order_index = 0;
	train->current_order = *plan->GetOrderAt(0);
	train->vehicle_flags.Set(VehicleFlag::TimetableStarted);
	train->current_order_time = 60;

	const auto before = ForecastPassengerVehicle(*train, pax);
	REQUIRE(before.has_value());
	REQUIRE(IsPassengerForecastPlanCached(plan->index));

	UpdateVehicleTimetable(train, true);
	const TimetableTicks measured = plan->GetOrderAt(0)->GetTravelTime();
	REQUIRE(measured > 0);
	CHECK_FALSE(IsPassengerForecastPlanCached(plan->index));

	const auto after = ForecastPassengerVehicle(*train, pax);
	REQUIRE(after.has_value());
	CHECK(IsPassengerForecastPlanCached(plan->index));
	REQUIRE(!after->calls.empty());
	CHECK(after->calls[0].arrival == measured);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger forecast - invalidating a referenced schedule rebuilds its roots but keeps unrelated plans")
{
	const bool isolated = GENERATE(false, true);
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AutoRestoreBackup through_fares(_settings_game.linkgraph.passenger_through_fares, false);
	AutoRestoreBackup route_fares(_settings_game.linkgraph.passenger_route_fares, false);
	PassengerServices::ClearTickTimetable();
	auto cleanup = scope_guard([] { PassengerServices::ClearTickTimetable(); });

	OrderList *a = Create("Root A", OrderListID::Invalid(), false);
	OrderList *b = Create("Middle B", OrderListID::Invalid(), false);
	OrderList *c = Create("Target C", OrderListID::Invalid(), false);
	OrderList *z = Create("Unrelated Z", OrderListID::Invalid(), false);

	Order stop_a, stop_b, stop_c1, stop_c2, stop_z;
	stop_a.MakeGoToStation(StationID{123});
	stop_b.MakeGoToStation(StationID{124});
	stop_c1.MakeGoToStation(StationID{125});
	stop_c2.MakeGoToStation(StationID{126});
	stop_c2.SetTravelTime(100);
	stop_c2.SetTravelTimetabled(true);
	stop_z.MakeGoToStation(StationID{127});
	Order exec_b, exec_c;
	exec_b.MakeExecuteSchedule();
	exec_b.SetDestination(b->index);
	exec_c.MakeExecuteSchedule();
	exec_c.SetDestination(c->index);
	a->GetOrderVector() = {stop_a, exec_b, stop_b};
	b->GetOrderVector() = {exec_c};
	c->GetOrderVector() = {stop_c1, stop_c2};
	z->GetOrderVector() = {stop_z};
	for (OrderList *list : {a, b, c, z}) list->RecalculateDerivedCounters();

	Train *train_a = AttachTrain(a);
	Train *train_b = AttachTrain(b);
	Train *train_z = AttachTrain(z);
	for (Train *train : {train_a, train_b, train_z}) {
		train->SetPrimary(train);
		train->cargo_type = pax;
		train->cargo_cap = 20;
		train->cur_real_order_index = 0;
		train->cur_implicit_order_index = 0;
	}

	const auto baseline = ForecastPassengerVehicle(*train_a, pax, isolated);
	REQUIRE(baseline.has_value());
	REQUIRE(baseline->calls.size() >= 2);
	const int64_t old_arrival = baseline->calls[1].arrival;
	REQUIRE(ForecastPassengerVehicle(*train_b, pax, isolated).has_value());
	REQUIRE(ForecastPassengerVehicle(*train_z, pax, isolated).has_value());
	REQUIRE(IsPassengerForecastPlanCached(a->index, isolated));
	REQUIRE(IsPassengerForecastPlanCached(b->index, isolated));
	REQUIRE(IsPassengerForecastPlanCached(z->index, isolated));
	REQUIRE(IsPassengerForecastExecutedPlanCached(b->index, isolated));
	REQUIRE(IsPassengerForecastExecutedPlanCached(c->index, isolated));

	/* Edit C's measured timing and notify through the targeted invalidation. */
	Order *changed = c->GetOrderAt(1);
	changed->SetTravelTime(300);
	changed->SetTravelTimetabled(true);
	PassengerServices::InvalidateOrderListTimings(c->index);

	CHECK_FALSE(IsPassengerForecastPlanCached(a->index, isolated));
	CHECK_FALSE(IsPassengerForecastPlanCached(b->index, isolated));
	CHECK_FALSE(IsPassengerForecastExecutedPlanCached(b->index, isolated));
	CHECK_FALSE(IsPassengerForecastExecutedPlanCached(c->index, isolated));
	CHECK(IsPassengerForecastPlanCached(z->index, isolated));

	const auto rebuilt = ForecastPassengerVehicle(*train_a, pax, isolated);
	REQUIRE(rebuilt.has_value());
	REQUIRE(rebuilt->calls.size() >= 2);
	CHECK(rebuilt->calls[1].arrival == old_arrival + 200);
	CHECK(IsPassengerForecastPlanCached(a->index, isolated));
	CHECK(IsPassengerForecastExecutedPlanCached(b->index, isolated));
	CHECK(IsPassengerForecastExecutedPlanCached(c->index, isolated));
	CHECK(IsPassengerForecastPlanCached(z->index, isolated));
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger forecast - order list id reuse sees no stale plan or route distance")
{
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AutoRestoreBackup through_fares(_settings_game.linkgraph.passenger_through_fares, false);
	AutoRestoreBackup route_fares(_settings_game.linkgraph.passenger_route_fares, false);
	PassengerServices::ClearTickTimetable();
	auto cleanup = scope_guard([] { PassengerServices::ClearTickTimetable(); });

	Order first, second;
	first.MakeGoToStation(StationID{123});
	second.MakeGoToStation(StationID{124});
	second.SetTravelTime(50);
	second.SetTravelTimetabled(true);
	Train *train = Train::Create();
	train->SetEngine();
	train->SetFrontEngine();
	train->SetPrimary(train);
	train->owner = owner;
	train->cargo_type = pax;
	train->cargo_cap = 20;
	OrderList *old_list = OrderList::Create(std::vector<Order>{first, second}, train);
	train->orders = old_list;
	train->primary_order = old_list->index;
	const OrderListID reused_id = old_list->index;
	REQUIRE(ForecastPassengerVehicle(*train, pax).has_value());
	REQUIRE(IsPassengerForecastPlanCached(reused_id));
	PassengerServices::PrimeRouteDistancesForTest(reused_id, false);
	PassengerServices::PrimeRouteDistancesForTest(reused_id, true);
	REQUIRE(PassengerServices::IsRouteDistanceCached(reused_id, false));
	REQUIRE(PassengerServices::IsRouteDistanceCached(reused_id, true));

	/* Simulate a runtime free and reuse of the same OrderListID with new timings. */
	train->orders = nullptr;
	train->primary_order = OrderListID::Invalid();
	old_list->FreeChain(false);
	Order fresh_first, fresh_second;
	fresh_first.MakeGoToStation(StationID{125});
	fresh_second.MakeGoToStation(StationID{126});
	fresh_second.SetTravelTime(400);
	fresh_second.SetTravelTimetabled(true);
	OrderList *fresh = OrderList::CreateAtIndex(reused_id, std::vector<Order>{fresh_first, fresh_second}, train);
	REQUIRE(fresh->index == reused_id);
	train->orders = fresh;
	train->primary_order = fresh->index;

	PassengerServices::InvalidateOrderListTimings(reused_id);
	CHECK_FALSE(IsPassengerForecastPlanCached(reused_id));
	CHECK_FALSE(PassengerServices::IsRouteDistanceCached(reused_id, false));
	CHECK_FALSE(PassengerServices::IsRouteDistanceCached(reused_id, true));
	const auto rebuilt = ForecastPassengerVehicle(*train, pax);
	REQUIRE(rebuilt.has_value());
	REQUIRE(rebuilt->calls.size() >= 2);
	CHECK(rebuilt->calls[1].arrival == 400);
	CHECK(IsPassengerForecastPlanCached(reused_id));
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Passenger seat inventory refreshes capacity after a runtime consist change")
{
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax != INVALID_CARGO);
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		PassengerSeatInventory::ClearTick();
		_vehicle_pool.CleanPool();
		_engine_pool.CleanPool();
		DeallocateMap();
	});
	REQUIRE(Engine::CanAllocateItem());
	Engine *engine = Engine::Create(VehicleType::Train, 0);
	engine->VehInfo<RailVehicleInfo>().capacity = 40;
	engine->info.cargo_type = pax;
	Train *train = Train::Create();
	train->SetEngine();
	train->SetFrontEngine();
	train->SetPrimary(train);
	train->owner = owner;
	train->engine_type = engine->index;
	train->cargo_type = pax;
	train->cargo_cap = 7;
	train->tile = TileXY(10, 10);
	train->track = TRACK_BIT_X;
	train->gcache.cached_veh_length = VEHICLE_LENGTH;
	PassengerSeatInventory &seats = PassengerSeatInventory::ForTick();
	REQUIRE(seats.Capacity(*train) == 7);

	train->ConsistChanged(CCF_COUPLE);
	CHECK(train->cargo_cap == 40);
	CHECK(seats.Capacity(*train) == 40);
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Road vehicle transport next carrier stop follows schedule boundaries", "[roadveh][transport]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		DeallocateMap();
	});
	const StationID a = Station::Create(TileXY(10, 10))->index;
	const StationID b = Station::Create(TileXY(15, 10))->index;
	const StationID c = Station::Create(TileXY(20, 10))->index;

	Order stop_a;
	stop_a.MakeGoToStation(a);
	Order stop_b;
	stop_b.MakeGoToStation(b);
	Order stop_c;
	stop_c.MakeGoToStation(c);

	auto make_train = [&](std::vector<Order> orders) {
		Train *v = Train::Create();
		v->SetEngine();
		v->SetFrontEngine();
		v->owner = owner;
		OrderList *home = OrderList::Create(std::move(orders), v);
		v->orders = home;
		v->primary_order = home->index;
		return v;
	};
	auto make_plan = [&](std::vector<Order> orders) {
		OrderList *plan = this->Create("Next stop plan", OrderListID::Invalid(), false);
		plan->GetOrderVector() = std::move(orders);
		plan->RecalculateDerivedCounters();
		return plan;
	};

	SECTION("last order wraps to the first") {
		Train *carrier = make_train({stop_a, stop_b});
		carrier->cur_implicit_order_index = carrier->cur_real_order_index = 1;
		carrier->last_station_visited = b;
		CHECK(RVTransportGetNextCarrierStop(carrier) == a);
	}

	SECTION("next order enters an executed schedule") {
		OrderList *plan = make_plan({stop_b});
		Order execute;
		execute.MakeExecuteSchedule();
		execute.SetDestination(plan->index);
		Train *carrier = make_train({stop_a, execute, stop_c});
		carrier->cur_implicit_order_index = carrier->cur_real_order_index = 0;
		carrier->last_station_visited = a;
		CHECK(RVTransportGetNextCarrierStop(carrier) == b);
	}

	SECTION("end of an executed schedule returns to the primary resume order") {
		OrderList *plan = make_plan({stop_b});
		Order execute;
		execute.MakeExecuteSchedule();
		execute.SetDestination(plan->index);
		Train *carrier = make_train({stop_a, execute, stop_c});
		const OrderListID home = carrier->orders->index;
		carrier->orders = plan;
		carrier->primary_order = home;
		carrier->primary_order_index = 2;
		carrier->cur_implicit_order_index = carrier->cur_real_order_index = 0;
		carrier->last_station_visited = b;
		CHECK(RVTransportGetNextCarrierStop(carrier) == c);
	}

	SECTION("a finished executed schedule with no stop resumes the primary next stop") {
		Order no_stop;
		no_stop.MakeDummy();
		OrderList *plan = make_plan({no_stop});
		Order execute;
		execute.MakeExecuteSchedule();
		execute.SetDestination(plan->index);
		Train *carrier = make_train({stop_a, execute, stop_c});
		carrier->cur_implicit_order_index = carrier->cur_real_order_index = 0;
		carrier->last_station_visited = a;
		CHECK(RVTransportGetNextCarrierStop(carrier) == c);
	}
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Road vehicle transport declared destination follows executed schedules", "[roadveh][transport]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		DeallocateMap();
	});
	const StationID a = Station::Create(TileXY(10, 10))->index;
	const StationID b = Station::Create(TileXY(15, 10))->index;
	const StationID c = Station::Create(TileXY(20, 10))->index;

	auto make_vehicle = [&](std::vector<Order> orders) {
		Train *v = Train::Create();
		v->SetEngine();
		v->SetFrontEngine();
		v->owner = owner;
		OrderList *home = OrderList::Create(std::move(orders), v);
		v->orders = home;
		v->primary_order = home->index;
		return v;
	};
	auto make_plan = [&](std::vector<Order> orders) {
		OrderList *plan = this->Create("Declared destination plan", OrderListID::Invalid(), false);
		plan->GetOrderVector() = std::move(orders);
		plan->RecalculateDerivedCounters();
		return plan;
	};

	SECTION("waiting vehicle enters the schedule and finds its unload order") {
		Order wait;
		wait.MakeGoToStation(a);
		wait.GetRVTransportFlagsRef() = ORVTF_OWN_WAIT;
		Order unload;
		unload.MakeGoToStation(b);
		unload.GetRVTransportFlagsRef() = ORVTF_OWN_UNLOAD;
		OrderList *plan = make_plan({unload});
		Order execute;
		execute.MakeExecuteSchedule();
		execute.SetDestination(plan->index);
		Train *rv = make_vehicle({wait, execute});
		rv->current_order = wait;
		rv->current_order.MakeLoading(true);
		rv->cur_implicit_order_index = rv->cur_real_order_index = 0;
		CHECK(RVTransportGetDeclaredDestination(rv) == b);
	}

	SECTION("end of an executed schedule returns to the primary unload order") {
		Order plain;
		plain.MakeGoToStation(b);
		OrderList *plan = make_plan({plain});
		Order execute;
		execute.MakeExecuteSchedule();
		execute.SetDestination(plan->index);
		Order unload;
		unload.MakeGoToStation(c);
		unload.GetRVTransportFlagsRef() = ORVTF_OWN_UNLOAD;
		Train *rv = make_vehicle({execute, unload});
		const OrderListID home = rv->orders->index;
		rv->orders = plan;
		rv->primary_order = home;
		rv->primary_order_index = 1;
		rv->cur_implicit_order_index = rv->cur_real_order_index = 0;
		rv->current_order.MakeDummy();
		CHECK(RVTransportGetDeclaredDestination(rv) == c);
	}

	SECTION("waiting vehicle executes a plan and resumes its primary unload order") {
		Order wait;
		wait.MakeGoToStation(a);
		wait.GetRVTransportFlagsRef() = ORVTF_OWN_WAIT;
		Order plain;
		plain.MakeGoToStation(b);
		OrderList *plan = make_plan({plain});
		Order execute;
		execute.MakeExecuteSchedule();
		execute.SetDestination(plan->index);
		Order unload;
		unload.MakeGoToStation(c);
		unload.GetRVTransportFlagsRef() = ORVTF_OWN_UNLOAD;
		Train *rv = make_vehicle({wait, execute, unload});
		rv->current_order = wait;
		rv->current_order.MakeLoading(true);
		rv->cur_implicit_order_index = rv->cur_real_order_index = 0;
		CHECK(RVTransportGetDeclaredDestination(rv) == c);
	}
}

TEST_CASE_METHOD(ScheduleGroupFixture, "Road vehicle transport settings edit while loading rechecks", "[roadveh][transport]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_station_pool.CleanPool();
		DeallocateMap();
	});
	const StationID a = Station::Create(TileXY(10, 10))->index;

	Order order;
	order.MakeGoToStation(a);
	order.GetRVTransportFlagsRef() = ORVTF_LOAD | ORVTF_MATCH_DEST;
	Train *carrier = Train::Create();
	carrier->SetEngine();
	carrier->SetFrontEngine();
	carrier->owner = owner;
	OrderList *home = OrderList::Create(std::vector<Order>{order}, carrier);
	carrier->orders = home;
	carrier->primary_order = home->index;
	carrier->cur_implicit_order_index = carrier->cur_real_order_index = 0;
	carrier->current_order = *home->GetOrderAt(0);
	carrier->current_order.MakeLoading(true);
	carrier->load_unload_ticks = 5;
	carrier->vehicle_flags.Set(VehicleFlag::LoadingFinished);

	const CommandCost result = CmdModifyOrder(DoCommandFlag::Execute, OrderTargetType::Vehicle, carrier->index.base(),
			0, MOF_RV_TRANSPORT, ORVTF_LOAD, INVALID_CARGO, std::string{});
	REQUIRE(result.Succeeded());
	CHECK(home->GetOrderAt(0)->GetRVTransportFlags() == ORVTF_LOAD);
	CHECK(carrier->current_order.GetRVTransportFlags() == ORVTF_LOAD);
	CHECK_FALSE(carrier->vehicle_flags.Test(VehicleFlag::LoadingFinished));
	CHECK(carrier->load_unload_ticks == 1);
}
