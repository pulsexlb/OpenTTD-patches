/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 */

/** @file train_decouple.cpp Regression tests for read-only coupling checks and decoupling cuts. */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "../train.h"
#include "../newgrf_engine.h"
#include "../engine_func.h"
#include "../buried_rail_depot.h"
#include "../debug_port/train_data.h"
#include "../vehiclelist.h"
#include "../vehicle_cmd.h"
#include "../tbtr_template_vehicle_func.h"
#include "../tbtr_template_vehicle_cmd.h"
#include "../waypoint_cmd.h"
#include "../clear_map.h"
#include "../debug.h"
#include "../direction_func.h"
#include "../cargotype.h"
#include "../tracerestrict_overtaking.h"
#include "../tracerestrict_cmd.h"
#include "../date_func.h"
#include "../train_cmd.h"
#include "../station_cmd.h"
#include "../blueprint_cmd.h"
#include "../command_func.h"
#include "../network/network.h"
#include "../tile_cmd.h"
#include "../order_func.h"
#include "../order_backup.h"
#include "../order_cmd.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../group.h"
#include "../vehicle_func.h"
#include "../roadveh.h"
#include "../economy_func.h"
#include "../core/pool_func.hpp"
#include "../station_base.h"
#include "../waypoint_base.h"
#include "../pathfinder/yapf/yapf.h"
#include "../pathfinder/pathfinder_type.h"
#include "../pbs.h"
#include "../pathfinder/follow_track.hpp"
#include "../aircraft.h"
#include "../engine_base.h"
#include "../newgrf.h"
#include "../newgrf_station.h"
#include "../newgrf_newsignals.h"
#include "../newgrf_spritegroup.h"
#include "../bridge_map.h"
#include "../town.h"
#include "../settings_type.h"
#include "../core/random_func.hpp"
#include "../core/backup_type.hpp"
#include "../map_func.h"
#include "../landscape.h"
#include "../station_map.h"
#include "../rail_platform_geometry.h"
#include "../roadstop_base.h"
#include "../underground_rail.h"
#include "../underground_reservation.h"
#include "../underground_road.h"
#include "../rail_map.h"
#include "../rail_cmd.h"
#include "../signal_func.h"
#include "../bridge_map.h"
#include "../tunnelbridge_cmd.h"
#include "../terraform_cmd.h"
#include "../town.h"
#include "../depot_base.h"
#include "../object_base.h"
#include "../object_map.h"
#include "../external_city.h"
#include "../external_city_cmd.h"
#include "../industrytype.h"
#include "../economy_func.h"
#include "../roadveh_transport.h"
#include "../scope.h"
#include "../gfx_type.h"
#include "../sl/saveload.h"
#include "../sl/saveload_internal.h"
#include "../sl/saveload_func.h"
#include "../sl/saveload_filter.h"

extern void AdjustVehicleStateTicksBase(StateTicksDelta delta);
#include "../sl/saveload_func.h"
#include "../strings_func.h"
#include "../table/strings.h"
#include "../script/api/script_rail.hpp"

extern std::string _savegame_format;
extern void RebuildVehicleTickCaches();
extern VehicleRailFlags GetMissingTrainConsistFlags(const Train *part);
extern bool ValidateVehicleTileHash(const Vehicle *v);
extern void UpdateVehicleTileHash(Vehicle *v, bool remove);
extern bool TrainController(Train *v, Vehicle *nomove, bool reverse);
extern const Order *_choose_train_track_saved_current_order;

/** Capture a real savegame to verify the network snapshot's binary representation. */
struct CoupleSnapshotCapture : SaveFilter {
	std::vector<uint8_t> bytes;
	CoupleSnapshotCapture() : SaveFilter(nullptr) {}
	void Write(const uint8_t *data, size_t size) override { bytes.insert(bytes.end(), data, data + size); }
};

TEST_CASE("Aircraft - state transitions refresh callback caches even when stopped")
{
	REQUIRE(Engine::GetNumItems() == 0);
	REQUIRE(Vehicle::GetNumItems() == 0);
	REQUIRE(Engine::CanAllocateItem());
	Engine *engine = Engine::Create(VehicleType::Aircraft, 0);
	GRFFile grf;
	grf.grf_version = 8;
	engine->grf_prop.grffile = &grf;
	engine->cb36_properties_used = 0;
	SetBit(engine->cb36_properties_used, PROP_AIRCRAFT_SPEED);
	CallbackResultSpriteGroup ground(100);
	CallbackResultSpriteGroup flight(200);
	engine->grf_prop.SetSpriteGroup(CargoGRFFileProps::SG_DEFAULT, &ground);
	REQUIRE(Aircraft::CanAllocateItem(2));
	Aircraft *aircraft = Aircraft::Create();
	Aircraft *shadow = Aircraft::Create();
	aircraft->subtype = AIR_AIRCRAFT;
	shadow->subtype = AIR_SHADOW;
	aircraft->engine_type = shadow->engine_type = engine->index;
	aircraft->SetNext(shadow);
	aircraft->vehstatus.Set(VehState::Stopped);
	aircraft->cur_speed = 0;
	aircraft->state = AS_HANGAR;
	UpdateAircraftCache(aircraft);
	CHECK(aircraft->vcache.cached_max_speed == 1280);
	CHECK(aircraft->last_cached_state == AS_HANGAR);
	engine->grf_prop.SetSpriteGroup(CargoGRFFileProps::SG_DEFAULT, &flight);
	aircraft->state = AS_FLYING;
	CHECK(aircraft->Tick());
	CHECK(aircraft->vcache.cached_max_speed == 2560);
	CHECK(aircraft->last_cached_state == AS_FLYING);
	_vehicle_pool.CleanPool();
	_engine_pool.CleanPool();
}

class TrainDecoupleFixture {
protected:
	Engine *engine;

	TrainDecoupleFixture()
	{
		REQUIRE(_vehicle_pool.items == 0);
		REQUIRE(_engine_pool.items == 0);
		REQUIRE(Engine::CanAllocateItem());
		engine = Engine::Create(VehicleType::Train, 0);
	}

	~TrainDecoupleFixture()
	{
		_vehicle_pool.CleanPool();
		/* Pool cleanup skips normal removal. No tile or viewport entry
		 * may refer to an ID reused by the next train fixture. */
		ResetVehicleHash();
		_engine_pool.CleanPool();
	}

	Train *MakeTrain()
	{
		REQUIRE(Train::CanAllocateItem());
		Train *v = Train::Create();
		v->SetEngine();
		v->track = TRACK_BIT_X; // Default rail used by the single-track fixtures.
		v->engine_type = engine->index;
		v->gcache.cached_veh_length = VEHICLE_LENGTH;
		return v;
	}
};

class TrainStatisticsFixture : public TrainDecoupleFixture {
protected:
	AutoRestoreBackup<CompanyID> company_backup{_current_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<uint8_t> length_limit{_settings_game.vehicle.max_train_length, uint8_t{8}};
	Company *company;
	TileIndex depot;

	TrainStatisticsFixture()
	{
		REQUIRE(Company::GetNumItems() == 0);
		REQUIRE(Group::GetNumItems() == 0);
		ResetVehicleHash();
		AllocateMap(64, 64);
		company = Company::Create();
		_current_company = company->index;
		depot = TileXY(10, 10);
		MakeRailDepot(depot, _current_company, DepotID{0}, DiagDirection::SW, RAILTYPE_RAIL);
	}

	~TrainStatisticsFixture()
	{
		_vehicle_pool.CleanPool();
		ResetVehicleHash();
		_group_pool.CleanPool();
		_company_pool.CleanPool();
		DeallocateMap();
	}

	Train *MakeDepotTrain()
	{
		Train *v = MakeTrain();
		v->owner = _current_company;
		v->tile = depot;
		v->track = TRACK_BIT_DEPOT;
		v->direction = Direction::SW;
		v->vehstatus = {VehState::Stopped, VehState::Hidden};
		v->SetFrontEngine();
		v->SetPrimary(v);
		return v;
	}
};

TEST_CASE_METHOD(TrainStatisticsFixture, "Train cache - a reversed articulated unit starts at the leading member")
{
	Train *head = MakeDepotTrain(), *part = MakeDepotTrain(), *base = MakeDepotTrain();
	head->SetNext(part);
	part->SetNext(base);
	part->ClearEngine();
	part->SetArticulatedPart();
	part->SetUnitMain(base);
	base->SetUnitMain(base);
	BindTrainPrimary(head, head);

	for (bool backwards : {false, true}) {
		head->vehicle_flags.Set(VehicleFlag::DrivingBackwards, backwards);
		head->ConsistChanged(CCF_TRACK);
		CHECK((head->tcache.cached_tflags & TCF_MOVING_UNIT_START) != 0);
		CHECK(((part->tcache.cached_tflags & TCF_MOVING_UNIT_START) != 0) == !backwards);
		CHECK(((base->tcache.cached_tflags & TCF_MOVING_UNIT_START) != 0) == backwards);
	}
}

TEST_CASE_METHOD(TrainStatisticsFixture, "Train cache - a rear-first dual head supplies the engine for enclosed wagons")
{
	REQUIRE(Engine::CanAllocateItem());
	Engine *other = Engine::Create(VehicleType::Train, 1);
	Train *head = MakeDepotTrain(), *rear = MakeDepotTrain(), *wagon = MakeDepotTrain(), *front = MakeDepotTrain();
	head->SetNext(rear);
	rear->SetNext(wagon);
	wagon->SetNext(front);
	wagon->ClearEngine();
	wagon->SetWagon();
	rear->ClearEngine();
	rear->SetMultiheaded();
	front->SetMultiheaded();
	rear->engine_type = front->engine_type = other->index;
	rear->other_multiheaded_part = front;
	front->other_multiheaded_part = rear;
	rear->SetUnitMain(front);
	front->SetUnitMain(front);
	BindTrainPrimary(head, head);

	head->ConsistChanged(CCF_TRACK);
	CHECK(head->gcache.first_engine == EngineID::Invalid());
	for (const Train *v : {rear, wagon, front}) {
		CHECK(v->gcache.first_engine == other->index);
		CHECK((v->tcache.cached_tflags & TCF_MOVING_UNIT_START) != 0);
	}
}

TEST_CASE_METHOD(TrainStatisticsFixture, "Order destination counts follow the primary behind the physical head", "[primary-order-count]")
{
	REQUIRE(OrderList::GetNumItems() == 0);
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_orderlist_pool.CleanPool();
		ClearOrderDestinationRefcountMap();
	});
	Train *head = MakeDepotTrain();
	Train *primary = MakeDepotTrain();
	head->ClearEngine();
	head->SetWagon();
	head->ClearFrontEngine();
	head->SetNext(primary);
	BindTrainPrimary(head, primary);
	REQUIRE(primary->First() == head);
	REQUIRE(head->Primary() == primary);
	Order stop;
	stop.MakeGoToStation(StationID{2410});
	primary->orders = OrderList::Create(Order(stop), primary);
	Train *other = MakeDepotTrain();
	other->orders = OrderList::Create(Order(stop), other);
	Train *shared = MakeDepotTrain();
	shared->orders = other->orders;
	shared->orders->AssignVehicle(shared);
	const auto count = [] {
		uint32_t total = 0;
		IterateOrderRefcountMapForDestinationID(StationID{2410}, [&](CompanyID, OrderType, VehicleType, uint32_t n) {
			total += n;
			return true;
		});
		return total;
	};
	IntialiseOrderDestinationRefcountMap();
	CHECK(count() == 2);
	primary->orders->FreeChain(false);
	primary->orders = nullptr;
	CHECK(count() == 1);
	IntialiseOrderDestinationRefcountMap();
	CHECK(count() == 1);
}

TEST_CASE_METHOD(TrainStatisticsFixture, "CheckCaches - validate train flags on the controller across the whole chain")
{
	Train *head = MakeDepotTrain();
	Train *primary = MakeDepotTrain();
	head->ClearEngine();
	head->SetWagon();
	head->SetNext(primary);
	BindTrainPrimary(head, primary);
	REQUIRE(head->First() == head);
	REQUIRE(head->Primary() == primary);
	primary->breakdown_ctr = 1;
	primary->flags.Set({VehicleRailFlag::ConsistSpeedReduction, VehicleRailFlag::ConsistBreakdown});
	const auto speed = VehicleRailFlag::ConsistSpeedReduction;
	const auto breakdown = VehicleRailFlag::ConsistBreakdown;

	SECTION("the front wagon needs no duplicate flags") {
		CHECK(GetMissingTrainConsistFlags(head) == VehicleRailFlags{});
		CHECK(GetMissingTrainConsistFlags(primary) == VehicleRailFlags{});
	}
	SECTION("stale head flags cannot mask missing controller flags") {
		head->flags.Set({speed, breakdown});
		primary->flags.Reset({speed, breakdown});
		CHECK(GetMissingTrainConsistFlags(head) == VehicleRailFlags{speed});
		CHECK(GetMissingTrainConsistFlags(primary) == VehicleRailFlags{speed, breakdown});
	}
	SECTION("external depot track has no depot limit but still requires breakdown checks") {
		REQUIRE(Depot::GetNumItems() == 0);
		auto cleanup = scope_guard([] { _depot_pool.CleanPool(); });
		Depot *external = Depot::Create(TileXY(11, 10));
		MakeRailDepot(external->xy, _current_company, external->index, DiagDirection::SW, RAILTYPE_RAIL);
		external->is_external_connection = true;
		primary->tile = head->tile = external->xy;
		primary->flags.Reset({speed, breakdown});
		CHECK(GetMissingTrainConsistFlags(head) == VehicleRailFlags{});
		CHECK(GetMissingTrainConsistFlags(primary) == VehicleRailFlags{breakdown});
		/* An external connection at the same XY must not exempt underground stock. */
		head->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
		CHECK(GetMissingTrainConsistFlags(head) == VehicleRailFlags{speed});
		head->flags.Reset(VehicleRailFlag::ShelteredInBuriedDepot);
		external->is_external_connection = false;
		CHECK(GetMissingTrainConsistFlags(head) == VehicleRailFlags{speed});
	}
	SECTION("only a visible bridge part needs the speed flag") {
		head->track = primary->track = TRACK_BIT_WORMHOLE;
		head->vehstatus.Reset(VehState::Hidden);
		primary->flags.Reset(speed);
		CHECK(GetMissingTrainConsistFlags(head) == VehicleRailFlags{speed});
		CHECK(GetMissingTrainConsistFlags(primary) == VehicleRailFlags{});
	}
}

TEST_CASE_METHOD(TrainStatisticsFixture, "Train statistics - deleting a middle primary does not register the wreck's anchor")
{
	Train *head = MakeDepotTrain();
	Train *part = MakeDepotTrain();
	Train *primary = MakeDepotTrain();
	head->ClearEngine();
	head->SetWagon();
	part->ClearEngine();
	part->SetArticulatedPart();
	part->SetUnitMain(primary);
	head->SetNext(part);
	part->SetNext(primary);
	BindTrainPrimary(head, primary);
	Group *group = Group::Create(_current_company, VehicleType::Train);
	for (Train *v : {head, part, primary}) v->group_id = group->index;
	GroupStatistics::UpdateAfterLoad();
	REQUIRE(company->group_all[VehicleType::Train].num_vehicle == 1);
	REQUIRE(group->statistics.num_vehicle == 1);
	REQUIRE(company->group_all[VehicleType::Train].GetNumEngines(engine->index) == 2);

	part->SetNext(nullptr);
	Train::ClearReferencesToRemovedPart(head, primary);
	CHECK(primary->Primary() == primary);
	CHECK(primary->IsPrimaryVehicle());
	for (Train *v : {head, part}) {
		CHECK(v->Primary() == head);
		CHECK_FALSE(v->IsPrimaryVehicle());
	}
	CHECK(head->IsWagon());
	CHECK(head->IsEngineCountable());
	CHECK(part->IsArticulatedPart());
	CHECK_FALSE(part->IsEngineCountable());
	CHECK_FALSE(part->HasUnitMain());

	delete primary;
	CHECK(company->group_all[VehicleType::Train].num_vehicle == 0);
	CHECK(group->statistics.num_vehicle == 0);
	delete head;
	CHECK(company->group_all[VehicleType::Train].num_vehicle == 0);
	CHECK(group->statistics.num_vehicle == 0);
	CHECK(company->group_all[VehicleType::Train].GetNumEngines(engine->index) == 0);
}

TEST_CASE_METHOD(TrainStatisticsFixture, "Train statistics - deleting a non-primary keeps the surviving identity")
{
	Train *head = MakeDepotTrain();
	Train *tail = MakeDepotTrain();
	head->SetNext(tail);
	BindTrainPrimary(head, head);
	GroupStatistics::UpdateAfterLoad();
	head->SetNext(nullptr);
	Train::ClearReferencesToRemovedPart(head, tail);
	CHECK(head->Primary() == head);
	CHECK(head->IsPrimaryVehicle());
	delete tail;
	CHECK(company->group_all[VehicleType::Train].num_vehicle == 1);
	delete head;
	CHECK(company->group_all[VehicleType::Train].num_vehicle == 0);
}

TEST_CASE_METHOD(TrainStatisticsFixture, "Train statistics - carried trains retain counts and profits across a rebuild")
{
	Train *head = MakeDepotTrain();
	Train *primary = MakeDepotTrain();
	Train *part = MakeDepotTrain();
	head->ClearEngine();
	head->SetWagon();
	part->ClearEngine();
	part->SetArticulatedPart();
	part->SetUnitMain(primary);
	head->SetNext(primary);
	primary->SetNext(part);
	BindTrainPrimary(head, primary);
	Group *group = Group::Create(_current_company, VehicleType::Train);
	for (Train *v : {head, primary, part}) v->group_id = group->index;
	primary->profit_last_year = 100 * 256;
	primary->economy_age = VEHICLE_PROFIT_MIN_AGE + 1;
	Train *virtual_train = MakeDepotTrain();
	virtual_train->SetVirtual();

	auto check_statistics = [&]() {
		const GroupStatistics &all = company->group_all[VehicleType::Train];
		CHECK(all.num_vehicle == 1);
		CHECK(all.GetNumEngines(engine->index) == 2);
		CHECK(all.profit_last_year == 100);
		CHECK(all.num_vehicle_min_age == 1);
		CHECK(all.profit_last_year_min_age == 100);
		CHECK(group->statistics.num_vehicle == 1);
		CHECK(group->statistics.GetNumEngines(engine->index) == 2);
	};
	GroupStatistics::UpdateAfterLoad();
	check_statistics();
	for (Train *v : {head, primary, part}) v->rv_transport_flags |= Vehicle::RV_TRANSPORT_CARRIED;
	CHECK(primary->IsVirtualOrCarried());
	CHECK(primary->IsCompanyStatisticsCountable());
	CHECK(primary->IsEngineCountable());
	CHECK_FALSE(part->IsEngineCountable());
	CHECK_FALSE(virtual_train->IsCompanyStatisticsCountable());
	GroupStatistics::UpdateAfterLoad();
	check_statistics();
	GroupStatistics::UpdateProfits();
	check_statistics();
	SECTION("unloaded train keeps its owning count") {
		for (Train *v : {head, primary, part}) v->rv_transport_flags &= ~Vehicle::RV_TRANSPORT_CARRIED;
		check_statistics();
		GroupStatistics::UpdateAfterLoad();
		check_statistics();
	}
	SECTION("still-carried train is removed from owning statistics on destruction") {}
	primary->SetNext(nullptr);
	Train::ClearReferencesToRemovedPart(head, part);
	delete part;
	head->SetNext(nullptr);
	Train::ClearReferencesToRemovedPart(head, primary);
	delete primary;
	delete head;
	CHECK(company->group_all[VehicleType::Train].num_vehicle == 0);
	CHECK(company->group_all[VehicleType::Train].GetNumEngines(engine->index) == 0);
	CHECK(group->statistics.num_vehicle == 0);
	CHECK(group->statistics.profit_last_year == 0);

	REQUIRE(RoadVehicle::CanAllocateItem());
	RoadVehicle *road = RoadVehicle::Create();
	CHECK(road->IsCompanyStatisticsCountable());
	road->rv_transport_flags |= Vehicle::RV_TRANSPORT_CARRIED;
	CHECK_FALSE(road->IsCompanyStatisticsCountable());
	CHECK_FALSE(road->IsEngineCountable());
}

TEST_CASE_METHOD(TrainStatisticsFixture, "Depot moves reject a different layer at identical coordinates", "[buried-depot-identity]")
{
	Train *source = MakeDepotTrain();
	Train *destination = MakeDepotTrain();
	GroupStatistics::UpdateAfterLoad();
	REQUIRE(source->tile == destination->tile);
	REQUIRE(source->z_pos == destination->z_pos);
	REQUIRE(CmdMoveRailVehicle({}, source->index, destination->index, MoveRailVehicleFlags::MoveChain).Succeeded());
	source->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
	CHECK(CmdMoveRailVehicle({}, source->index, destination->index, MoveRailVehicleFlags::MoveChain).Failed());
	CHECK(source->Next() == nullptr);
	CHECK(destination->Next() == nullptr);
}

TEST_CASE_METHOD(TrainStatisticsFixture, "Depot moves - preflight restores both chains and every tail cache")
{
	Train *source = MakeDepotTrain();
	Train *destination = MakeDepotTrain();
	Train *tail = MakeDepotTrain();
	destination->SetNext(tail);
	BindTrainPrimary(destination, destination);
	GroupStatistics::UpdateAfterLoad();
	bool rejected = false;
	SECTION("successful preflight") {}
	SECTION("length rejection after attachment checks") {
		_settings_game.vehicle.max_train_length = 1;
		rejected = true;
	}
	const uint8_t source_subtype = source->subtype;
	const uint8_t destination_subtype = destination->subtype;
	const uint8_t tail_subtype = tail->subtype;
	GameRandomSeedChecker random_checker;
	for (int i = 0; i < 3; ++i) {
		CommandCost result = CmdMoveRailVehicle({}, source->index, destination->index, MoveRailVehicleFlags::MoveChain);
		CHECK(result.Failed() == rejected);
		if (rejected) CHECK(result.GetErrorMessage() == STR_ERROR_TRAIN_TOO_LONG);
		CHECK(source->Previous() == nullptr);
		CHECK(source->Next() == nullptr);
		CHECK(source->First() == source);
		CHECK(source->Last() == source);
		CHECK(source->Primary() == source);
		CHECK(source->subtype == source_subtype);
		CHECK(destination->Previous() == nullptr);
		CHECK(destination->Next() == tail);
		CHECK(tail->Previous() == destination);
		CHECK(tail->Next() == nullptr);
		for (Train *v : {destination, tail}) {
			CHECK(v->First() == destination);
			CHECK(v->Last() == tail);
			CHECK(v->Primary() == destination);
		}
		CHECK(destination->subtype == destination_subtype);
		CHECK(tail->subtype == tail_subtype);
		CHECK(company->group_all[VehicleType::Train].num_vehicle == 2);
		CHECK(company->group_default[VehicleType::Train].num_vehicle == 2);
		CHECK(random_checker.Check());
	}
}

TEST_CASE_METHOD(TrainDecoupleFixture, "External connections - opt-in portals and saved game-time deadlines")
{
	AllocateMap(64, 64);
	auto map_cleanup = scope_guard([] { DeallocateMap(); });
	MakeRailDepot(TileXY(2,20), OWNER_NONE, DepotID{0}, DiagDirection::SW, RAILTYPE_RAIL);
	MakeRailDepot(TileXY(32,32), OWNER_NONE, DepotID{1}, DiagDirection::SW, RAILTYPE_RAIL);
	CHECK(Vehicle::IsExternalPortal(TileXY(2,20)));
	CHECK_FALSE(Vehicle::IsExternalPortal(TileXY(32,32)));
	CHECK_FALSE(Vehicle::IsExternalPortal(INVALID_TILE));
	Train *v = MakeTrain();
	v->SetFrontEngine();v->tile=TileXY(2,20);v->track=TRACK_BIT_DEPOT;v->vehstatus.Set(VehState::Hidden);
	v->current_order.MakeGoToDepot(DepotID{0}, {OrderDepotTypeFlag::PartOfOrders});
	v->current_order.SetDepotExtraFlags({OrderDepotExtraFlag::ExternalTrip});
	v->current_order.SetWaitTime(64);v->current_order.SetWaitTimetabled(true);
	v->vcache.cached_max_speed = 112;
	AutoRestoreBackup external_distance(_settings_game.vehicle.external_trip_distance, uint16_t(128));
	const auto duration = StateTicksDelta{int64_t(2 * Vehicle::ExternalTravelTicks(128, 112) + 64)};
	const VehicleID identity=v->index;
	AutoRestoreBackup enabled(_settings_game.vehicle.external_connections, false);
	CHECK_FALSE(v->BeginExternalTrip());
	CHECK_FALSE(v->IsInExternalTrip());
	_settings_game.vehicle.external_connections=true;
	GameRandomSeedChecker random_checker;
	/* Neither an unresolved destination nor a different entrance may start a
	 * trip. The positive fixture must model a resolved native depot order. */
	v->dest_tile = INVALID_TILE;
	CHECK_FALSE(v->BeginExternalTrip());
	CHECK_FALSE(v->IsInExternalTrip());
	v->dest_tile = TileXY(32,32);
	CHECK_FALSE(v->BeginExternalTrip());
	CHECK_FALSE(v->IsInExternalTrip());
	v->dest_tile = v->tile;
	REQUIRE(v->BeginExternalTrip());
	CHECK(v->external_return_tick==_state_ticks+duration);
	CHECK(v->external_arrival_tick == _state_ticks + StateTicksDelta{int64_t(Vehicle::ExternalTravelTicks(128,112))});
	CHECK(v->external_departure_tick == v->external_arrival_tick + StateTicksDelta{64});
	CHECK(v->GetExternalTripPhase() == ExternalTripPhase::Outbound);
	CHECK(v->GetExternalDisplaySpeed() == 112);
	CHECK(v->current_order.IsType(OT_GOTO_DEPOT)); // Outbound is travel; waiting starts at the external city.
	CHECK(v->index==identity);
	_settings_game.vehicle.external_connections=false;
	CHECK(v->TickExternalTrip());
	CHECK(v->IsInExternalTrip());
	CHECK(v->external_return_tick==_state_ticks+duration);
	CHECK(CmdReverseTrainDirection({},v->index,false).Failed());
	CHECK(CmdMoveRailVehicle({},v->index,VehicleID::Invalid(),MoveRailVehicleFlags::None).Failed());
	AdjustVehicleStateTicksBase(StateTicksDelta{1000});
	CHECK(v->external_return_tick == _state_ticks + duration + StateTicksDelta{1000});
	AdjustVehicleStateTicksBase(StateTicksDelta{-1000});
	CHECK(v->external_return_tick == _state_ticks + duration);
	CHECK(random_checker.Check());
}

TEST_CASE("External connections - only outward boundary rail offers a connection")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	const bool freeform = GENERATE(false, true);
	AutoRestoreBackup edges(_settings_game.construction.freeform_edges, freeform);
	const uint low = freeform ? 1 : 0;
	const auto [x, y, outward] = GENERATE_COPY(
		std::make_tuple(low, 20U, DiagDirection::NE),
		std::make_tuple(62U, 20U, DiagDirection::SW),
		std::make_tuple(20U, low, DiagDirection::NW),
		std::make_tuple(20U, 62U, DiagDirection::SE));
	const TileIndex tile = TileXY(x, y);
	const auto delta = TileIndexDiffCByDiagDir(outward);
	const TileIndex inside = TileAddWrap(tile, -delta.x, -delta.y);
	const TrackBits track = DiagDirToDiagTrackBits(outward);
	MakeRailNormal(tile, OWNER_NONE, track, RAILTYPE_RAIL);
	MakeRailNormal(inside, OWNER_NONE, track, RAILTYPE_RAIL);
	CHECK(GetExternalRailConnectionDirection(tile) == ReverseDiagDir(outward));
	CHECK(GetExternalRailConnectionDirection(inside) == DiagDirection::Invalid);
	MakeRailNormal(tile, OWNER_NONE, track == TRACK_BIT_X ? TRACK_BIT_Y : TRACK_BIT_X, RAILTYPE_RAIL);
	CHECK(GetExternalRailConnectionDirection(tile) == DiagDirection::Invalid);
	MakeRailNormal(tile, OWNER_NONE, TRACK_BIT_X | TRACK_BIT_Y, RAILTYPE_RAIL);
	CHECK(GetExternalRailConnectionDirection(tile) == DiagDirection::Invalid);
	CHECK(GetExternalRailConnectionDirection(INVALID_TILE) == DiagDirection::Invalid);
}

TEST_CASE("External cities - independent cities, boundary regions, ownership and capacity")
{
 REQUIRE(Company::GetNumItems() == 0);
 REQUIRE(Depot::GetNumItems() == 0);
 REQUIRE(ExternalCity::GetNumItems() == 0);
 AllocateMap(64, 64);
 AutoRestoreBackup company(_current_company, AutoRestoreBackupNoNewValueTag{});
 auto cleanup = scope_guard([] {
  _external_boundary_pool.CleanPool(); _external_city_pool.CleanPool(); _depot_pool.CleanPool(); _company_pool.CleanPool(); DeallocateMap();
 });
 const CompanyID first = Company::Create()->index, second = Company::Create()->index;
 _current_company = first;
 GameRandomSeedChecker random;
 const DepotID none = DepotID::Invalid();
 AutoRestoreBackup permission(_settings_game.vehicle.external_boundary_editing, false);
 AutoRestoreBackup mode(_game_mode, GameMode::Normal);
 CHECK(CmdManageExternalCity({},none,ExternalCityID::Invalid(),ExternalCityOperation::Create,4,"Neighbour").Failed());
 CHECK(CmdManageExternalCity(DoCommandFlag::Execute,none,ExternalCityID::Invalid(),ExternalCityOperation::Create,4,"Neighbour").Failed());
 CHECK(ExternalCity::GetNumItems() == 0);
 CHECK(random.Check());
 {
  AutoRestoreBackup editor(_game_mode, GameMode::Editor);
  CHECK(CmdManageExternalCity({},none,ExternalCityID::Invalid(),ExternalCityOperation::Create,4,"Neighbour").Succeeded());
 }
 _settings_game.vehicle.external_boundary_editing = true;
 CHECK(CmdManageExternalCity({},none,ExternalCityID::Invalid(),ExternalCityOperation::Create,4,"Neighbour").Succeeded());
 CHECK(ExternalCity::GetNumItems() == 0);
 CHECK(random.Check());
 REQUIRE(CmdManageExternalCity(DoCommandFlag::Execute,none,ExternalCityID::Invalid(),ExternalCityOperation::Create,4,"Neighbour").Succeeded());
 const ExternalCityID neighbour{0};
 CHECK_FALSE(CmdManageExternalCity({},none,ExternalCityID::Invalid(),ExternalCityOperation::Create,4,"Neighbour").Succeeded());
 CHECK_FALSE(CmdManageExternalCity({},none,ExternalCityID::Invalid(),ExternalCityOperation::Create,4,"  ").Succeeded());
 CHECK_FALSE(CmdManageExternalCity({},none,neighbour,ExternalCityOperation::SetTime,0,{}).Succeeded());
 CHECK_FALSE(CmdManageExternalCity({},none,neighbour,ExternalCityOperation::SetTime,1441,{}).Succeeded());
 auto region = [&](DoCommandFlags flags, ExternalBoundaryID id, ExternalCityID city, DiagDirection edge, uint16_t start, uint16_t end) {
  return CmdManageExternalCityRegion(flags, none, city, ExternalCityOperation::SetBoundary, 0, {}, id, edge, start, end);
 };
 _settings_game.vehicle.external_boundary_editing = false;
 CHECK(CmdManageExternalCity(DoCommandFlag::Execute,none,ExternalCityID::Invalid(),ExternalCityOperation::Create,4,"Second city").Failed());
 CHECK(ExternalCity::GetNumItems() == 1);
 CHECK(region({}, ExternalBoundaryID::Invalid(), neighbour, DiagDirection::NE, 1, 20).Failed());
 CHECK(region(DoCommandFlag::Execute, ExternalBoundaryID::Invalid(), neighbour, DiagDirection::NE, 1, 20).Failed());
 CHECK(ExternalBoundary::GetNumItems() == 0);
 _settings_game.vehicle.external_boundary_editing = true;
 REQUIRE(region({}, ExternalBoundaryID::Invalid(), neighbour, DiagDirection::NE, 1, 20).Succeeded());
 CHECK(ExternalBoundary::GetNumItems() == 0);
 CHECK(GetExternalCityAtBoundary(DiagDirection::NE, 10) == ExternalCityID::Invalid());
 CHECK(random.Check());
 REQUIRE(region(DoCommandFlag::Execute, ExternalBoundaryID::Invalid(), neighbour, DiagDirection::NE, 1, 20).Succeeded());
 CHECK(GetExternalCityAtBoundary(DiagDirection::NE, 1) == neighbour);
 CHECK(GetExternalCityAtBoundary(DiagDirection::NE, 20) == neighbour);
 CHECK(GetExternalFlightGateway(*ExternalBoundary::Get(ExternalBoundaryID{0})) == TileXY(1, 10));
 CHECK(GetExternalFlightBoundary(neighbour, TileXY(20, 2)) == TileXY(1, 10));
 CHECK(GetExternalFlightBoundary(neighbour, TileXY(20, 18)) == TileXY(1, 10));
 _settings_game.vehicle.external_boundary_editing = false;
 CHECK(region(DoCommandFlag::Execute, ExternalBoundaryID{0}, neighbour, DiagDirection::NE, 1, 19).Failed());
 CHECK(CmdManageExternalCityRegion(DoCommandFlag::Execute,none,neighbour,ExternalCityOperation::RemoveBoundary,0,{},ExternalBoundaryID{0},DiagDirection::NE,0,0).Failed());
 CHECK(GetExternalCityAtBoundary(DiagDirection::NE, 20) == neighbour);
 _settings_game.vehicle.external_boundary_editing = true;

 CHECK(GetExternalCityAtBoundary(DiagDirection::NE, 21) == ExternalCityID::Invalid());
 CHECK_FALSE(region({}, ExternalBoundaryID::Invalid(), neighbour, DiagDirection::NE, 20, 25).Succeeded());
 CHECK_FALSE(region({}, ExternalBoundaryID::Invalid(), neighbour, DiagDirection::NE, 25, 20).Succeeded());
 CHECK_FALSE(region({}, ExternalBoundaryID::Invalid(), neighbour, DiagDirection::Invalid, 0, 20).Succeeded());
 CHECK_FALSE(region({}, ExternalBoundaryID::Invalid(), neighbour, DiagDirection::SE, 0, 64).Succeeded());
 REQUIRE(region(DoCommandFlag::Execute, ExternalBoundaryID::Invalid(), neighbour, DiagDirection::NE, 21, 30).Succeeded());
 CHECK(GetExternalCityAtBoundary(DiagDirection::NE, 21) == neighbour);
 CHECK(ValidateExternalBoundaries());
 for (auto edge : {DiagDirection::SE, DiagDirection::SW, DiagDirection::NW}) {
  REQUIRE(region(DoCommandFlag::Execute, ExternalBoundaryID::Invalid(), neighbour, edge, 0, 63).Succeeded());
  CHECK(GetExternalCityAtBoundary(edge, 63) == neighbour);
 }
 // Entrances inherit a region regardless of their owner or construction date.
 Depot *a = Depot::Create(TileXY(0,10)), *b = Depot::Create(TileXY(0,15));
 MakeRailDepot(a->xy, first, a->index, DiagDirection::SW, RAILTYPE_RAIL);
 MakeRailDepot(b->xy, second, b->index, DiagDirection::SW, RAILTYPE_RAIL);
 a->is_external_connection = b->is_external_connection = true;
 CHECK(a->external_city == ExternalCityID::Invalid());
 CHECK(GetExternalCityForEntrance(a->xy) == neighbour);
 CHECK(GetExternalCityForEntrance(b->xy) == neighbour);
 _current_company = second;
 CHECK_FALSE(CmdManageExternalCity({},none,neighbour,ExternalCityOperation::Rename,0,"Not mine").Succeeded());
 CHECK_FALSE(CmdManageExternalCity({},none,neighbour,ExternalCityOperation::SetTime,8,{}).Succeeded());
 CHECK_FALSE(region({}, ExternalBoundaryID{0}, neighbour, DiagDirection::NE, 1, 19).Succeeded());
 REQUIRE(CmdManageExternalCity(DoCommandFlag::Execute,none,ExternalCityID::Invalid(),ExternalCityOperation::Create,7,"Port").Succeeded());
 const ExternalCityID port{1};
 // Shared cities can be used on another free region; city editing stays protected.
 REQUIRE(region(DoCommandFlag::Execute, ExternalBoundaryID::Invalid(), neighbour, DiagDirection::NE, 31, 40).Succeeded());
 ChangeExternalCityOwner(first, second);
 CHECK(ExternalCity::Get(neighbour)->owner == second);
 CHECK(ExternalBoundary::Get(ExternalBoundaryID{0})->owner == second);
 REQUIRE(region(DoCommandFlag::Execute, ExternalBoundaryID{0}, port, DiagDirection::NE, 1, 20).Succeeded());
 CHECK(GetExternalCityForEntrance(a->xy) == port); // cache invalidated immediately
 REQUIRE(CmdManageExternalCityRegion(DoCommandFlag::Execute,none,port,ExternalCityOperation::RemoveBoundary,0,{},ExternalBoundaryID{0},DiagDirection::NE,0,0).Succeeded());
 CHECK(GetExternalCityForEntrance(a->xy) == ExternalCityID::Invalid());
 ChangeExternalCityOwner(second, OWNER_NONE);
 CHECK(CmdManageExternalCity(DoCommandFlag::Execute,none,port,ExternalCityOperation::SetTime,9,{}).Succeeded());
 CHECK(ExternalCity::Get(port)->owner == second);
 for (uint i = 2; i < 64; ++i) REQUIRE(CmdManageExternalCity(DoCommandFlag::Execute,none,ExternalCityID::Invalid(),ExternalCityOperation::Create,10,"City " + std::to_string(i)).Succeeded());
 CHECK(ExternalCity::GetNumItems() == 64);
 CHECK_FALSE(CmdManageExternalCity({},none,ExternalCityID::Invalid(),ExternalCityOperation::Create,10,"Overflow").Succeeded());
 CHECK(random.Check());
 // Clearing a map must not leave cached region IDs pointing into the next map.
 _external_boundary_pool.CleanPool();
 CHECK(GetExternalCityAtBoundary(DiagDirection::NE, 31) == ExternalCityID::Invalid());
}

TEST_CASE("External cities - scenario editor manages unowned cities and boundaries without a company")
{
 REQUIRE(Company::GetNumItems() == 0);
 REQUIRE(ExternalCity::GetNumItems() == 0);
 REQUIRE(ExternalBoundary::GetNumItems() == 0);
 AllocateMap(64, 64);
 AutoRestoreBackup mode(_game_mode, GameMode::Editor);
 AutoRestoreBackup current(_current_company, OWNER_NONE);
 AutoRestoreBackup local(_local_company, OWNER_NONE);
 AutoRestoreBackup editing(_settings_game.vehicle.external_boundary_editing, false);
 auto cleanup = scope_guard([] {
  _external_boundary_pool.CleanPool(); _external_city_pool.CleanPool(); _depot_pool.CleanPool(); DeallocateMap();
 });
 const DepotID none = DepotID::Invalid();
 REQUIRE(CmdManageExternalCity(DoCommandFlag::Execute, none, ExternalCityID::Invalid(), ExternalCityOperation::Create, 8, "Scenario City").Succeeded());
 const ExternalCityID city{0};
 CHECK(ExternalCity::Get(city)->owner == OWNER_NONE);
 REQUIRE(CmdManageExternalCity(DoCommandFlag::Execute, none, city, ExternalCityOperation::Rename, 0, "Scenario City Renamed").Succeeded());
 CHECK(ExternalCity::Get(city)->name == "Scenario City Renamed");
 CHECK(ExternalCity::Get(city)->owner == OWNER_NONE);
 REQUIRE(CmdManageExternalCity(DoCommandFlag::Execute, none, city, ExternalCityOperation::SetTime, 15, {}).Succeeded());
 CHECK(ExternalCity::Get(city)->trip_minutes == 15);
 CHECK(ExternalCity::Get(city)->owner == OWNER_NONE);
 REQUIRE(CmdManageExternalCityRegion(DoCommandFlag::Execute, none, city, ExternalCityOperation::SetBoundary, 0, {}, ExternalBoundaryID::Invalid(), DiagDirection::NE, 1, 20).Succeeded());
 REQUIRE(ExternalBoundary::GetNumItems() == 1);
 CHECK(ExternalBoundary::Get(ExternalBoundaryID{0})->owner == OWNER_NONE);
 CHECK(GetExternalCityAtBoundary(DiagDirection::NE, 10) == city);
}

TEST_CASE("External return entrance - order copies and waiting preserve the chosen return")
{
 Order order;order.MakeGoToDepot(DepotID{1},{OrderDepotTypeFlag::PartOfOrders});
 order.SetDepotExtraFlags(OrderDepotExtraFlags{}.Set(OrderDepotExtraFlag::ExternalTrip));
 CHECK(order.GetExternalReturnDepot()==DepotID::Invalid());
 for(const DepotID id:{DepotID{0},DepotID{17},DepotID{65534},DepotID::Invalid()}){
  order.SetExternalReturnDepot(id);
  Order copy=order;
  order.SetExternalReturnDepot(DepotID::Invalid());
  CHECK(copy.GetExternalReturnDepot()==id);
  copy.MakeWaiting();CHECK(copy.GetExternalReturnDepot()==id);
 }
}

TEST_CASE("External flights - default return and legacy slot sentinel mean departure airport")
{
 Order order;
 order.MakeExternalFlight(StationID{3});
 CHECK(order.GetExternalReturnAirport() == StationID::Invalid());
 order.SetXDataLow(UINT16_MAX); // Old flight orders inherited the couple-slot default.
 CHECK(order.GetExternalReturnAirport() == StationID::Invalid());
 for (uint16_t id : {uint16_t{0}, uint16_t{1}, uint16_t{63999}}) {
  order.SetExternalReturnDepot(DepotID{id});
  Order copy = order;
  CHECK(copy.GetExternalReturnAirport() == StationID{id});
 }
 order.MakeExternalFlight(StationID{4});
 CHECK(order.GetExternalReturnAirport() == StationID::Invalid());
 CHECK(order.IsExternalFlightOrder());
 CHECK(order.GetDestination().ToStationID() == StationID{4});
}

TEST_CASE("External cities - legacy entrance links migrate into boundary partitions")
{
 AllocateMap(64, 64);
 auto cleanup = scope_guard([] { _external_boundary_pool.CleanPool(); _external_city_pool.CleanPool(); _depot_pool.CleanPool(); DeallocateMap(); });
 auto *a = ExternalCity::Create(), *b = ExternalCity::Create();
 for (uint y : {10U, 30U, 40U}) {
  Depot *d = Depot::Create(TileXY(62,y)); MakeRailDepot(d->xy, OWNER_NONE, d->index, DiagDirection::NE, RAILTYPE_RAIL);
  d->is_external_connection = true; d->external_city = y == 10 ? a->index : b->index;
 }
 MigrateExternalCityBoundaries();
 CHECK(ExternalBoundary::GetNumItems() == 2);
 CHECK(GetExternalCityAtBoundary(DiagDirection::SW, 20) == a->index);
 CHECK(GetExternalCityAtBoundary(DiagDirection::SW, 21) == b->index);
 CHECK(GetExternalCityAtBoundary(DiagDirection::SW, 63) == b->index);
 CHECK(ValidateExternalBoundaries());
 for (const Depot *d : Depot::Iterate()) CHECK(d->external_city == ExternalCityID::Invalid());
}

TEST_CASE("External cities - cargo planning is deterministic, read-only and respects active cargo definitions")
{
 REQUIRE(ExternalCity::GetNumItems() == 0);
 std::vector<IndustrySpec> industries;
 std::vector<CargoSpec> cargoes;
 for (IndustryType type = 0; type < NUM_INDUSTRYTYPES; ++type) industries.push_back(*GetIndustrySpec(type));
 for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) cargoes.push_back(*CargoSpec::Get(cargo));
 auto cleanup = scope_guard([&] {
  _external_city_pool.CleanPool();
  for (IndustryType type = 0; type < NUM_INDUSTRYTYPES; ++type) *const_cast<IndustrySpec *>(GetIndustrySpec(type)) = industries[type];
  for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) *CargoSpec::Get(cargo) = cargoes[cargo];
 });
 for (IndustryType type = 0; type < NUM_INDUSTRYTYPES; ++type) *const_cast<IndustrySpec *>(GetIndustrySpec(type)) = IndustrySpec{};
 for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) *CargoSpec::Get(cargo) = CargoSpec{};
 const CargoType passengers{100}, mail{101}, goods{102}, coal{103}, steel{104}, invalid{105};
 for (CargoType cargo : {passengers, mail, goods, coal, steel}) {
  auto *spec = CargoSpec::Get(cargo); spec->bitnum = 1; spec->town_acceptance_effect = TownAcceptanceEffect::None; spec->town_production_effect = TownProductionEffect::None;
 }
 CargoSpec::Get(passengers)->town_production_effect = TownProductionEffect::Passengers;
 CargoSpec::Get(passengers)->town_acceptance_effect = TownAcceptanceEffect::Passengers;
 CargoSpec::Get(mail)->town_production_effect = TownProductionEffect::Mail;
 CargoSpec::Get(mail)->town_acceptance_effect = TownAcceptanceEffect::Mail;
 CargoSpec::Get(goods)->town_acceptance_effect = TownAcceptanceEffect::Goods;
 auto setup = [&](IndustryType type, CargoType out, CargoType in) {
  auto *spec = const_cast<IndustrySpec *>(GetIndustrySpec(type)); spec->enabled = true;
  spec->produced_cargo.fill(INVALID_CARGO); spec->accepts_cargo.fill(INVALID_CARGO);
  spec->produced_cargo[0] = out; spec->accepts_cargo[0] = in;
 };
 setup(0, coal, INVALID_CARGO); setup(1, steel, coal); setup(2, goods, steel);
 setup(3, invalid, INVALID_CARGO); // A cargo slot invalidated by a changed cargo set must not leak into the UI.
 auto *city = ExternalCity::Create(); city->economy_seed = 12345;
 GameRandomSeedChecker random;
 const auto profile = GetExternalCityEconomy(city->index);
 REQUIRE(profile.industries.size() == 3);
 CHECK(profile.produced == CargoTypes({passengers, mail, goods, coal, steel}));
 CHECK(profile.accepted == CargoTypes({passengers, mail, goods, coal, steel}));
 CHECK(profile.town_produced == CargoTypes({passengers, mail}));
 CHECK(profile.town_accepted == CargoTypes({passengers, mail, goods}));
 CHECK(GetExternalCityEconomy(ExternalCityID::Invalid()).industries.empty());
 for (uint i = 0; i < 20; ++i) CHECK(GetExternalCityEconomy(city->index) == profile);
 city->name = "Renamed"; city->trip_minutes = 99; city->owner = OWNER_NONE;
 CHECK(GetExternalCityEconomy(city->index) == profile);
 CHECK(random.Check());
 const auto *last_spec = GetIndustrySpec(profile.industries.back());
 const_cast<IndustrySpec *>(last_spec)->enabled = false;
 const auto reduced = GetExternalCityEconomy(city->index);
 CHECK(reduced.industries.size() == 2);
 CHECK(std::ranges::find(reduced.industries, profile.industries.back()) == reduced.industries.end());
 const_cast<IndustrySpec *>(last_spec)->enabled = true;
 setup(3, coal, goods);
 std::vector<std::vector<IndustryType>> variants;
 for (uint seed = 1; seed < 40; ++seed) {
  city->economy_seed = seed; auto selected = GetExternalCityEconomy(city->index).industries;
  CHECK(selected.size() == 3); std::sort(selected.begin(), selected.end());
  if (std::ranges::find(variants, selected) == variants.end()) variants.push_back(selected);
 }
 CHECK(variants.size() > 1);
 city->economy_seed = 0; const auto legacy = GetExternalCityEconomy(city->index);
 CHECK(legacy.industries.size() == 3);
 CHECK(GetExternalCityEconomy(city->index) == legacy);
 CHECK(city->economy_seed == 0); // Loading old cities never needs a GUI-side state mutation.
 CHECK(random.Check());
 for (IndustryType type = 0; type < NUM_INDUSTRYTYPES; ++type) const_cast<IndustrySpec *>(GetIndustrySpec(type))->enabled = false;
 const auto town_only = GetExternalCityEconomy(city->index);
 CHECK(town_only.industries.empty()); CHECK(town_only.produced == profile.town_produced); CHECK(town_only.accepted == profile.town_accepted);
}

TEST_CASE("External markets - supply replenishes without creating receipt quotas")
{
 REQUIRE(ExternalCity::GetNumItems() == 0);
 std::vector<IndustrySpec> industries;
 std::vector<CargoSpec> cargoes;
 for (IndustryType type = 0; type < NUM_INDUSTRYTYPES; ++type) industries.push_back(*GetIndustrySpec(type));
 for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) cargoes.push_back(*CargoSpec::Get(cargo));
 auto cleanup = scope_guard([&] {
  _external_city_pool.CleanPool();
  for (IndustryType type = 0; type < NUM_INDUSTRYTYPES; ++type) *const_cast<IndustrySpec *>(GetIndustrySpec(type)) = industries[type];
  for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) *CargoSpec::Get(cargo) = cargoes[cargo];
 });
 for (IndustryType type = 0; type < NUM_INDUSTRYTYPES; ++type) *const_cast<IndustrySpec *>(GetIndustrySpec(type)) = IndustrySpec{};
 for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) *CargoSpec::Get(cargo) = CargoSpec{};
 const CargoType passengers{100}, mail{101};
 for (const auto cargo : {passengers, mail}) {
  auto *spec = CargoSpec::Get(cargo);
  spec->bitnum = 1;
  spec->town_production_effect = cargo == passengers ? TownProductionEffect::Passengers : TownProductionEffect::Mail;
  spec->town_acceptance_effect = cargo == passengers ? TownAcceptanceEffect::Passengers : TownAcceptanceEffect::Mail;
 }
 auto *a = ExternalCity::Create(), *b = ExternalCity::Create();
 const CargoType export_cargo{102};
 CargoSpec::Get(export_cargo)->bitnum = 1;
 b->trade_cargo_roles[export_cargo] = 1;
 b->exchange_market = true; b->trade_credit = 37;
 GameRandomSeedChecker random;
 InitializeExternalCityMarket(a); InitializeExternalCityMarket(b);
 for (auto cargo : {passengers, mail}) {
  REQUIRE(a->stock[cargo] == 512); REQUIRE(b->stock[cargo] == 512); CHECK(a->demand[cargo] == 0);
  a->stock[cargo] = b->stock[cargo] = 0;
 }
 InitializeExternalCityMarket(a); RefillExternalCityMarkets();
 CHECK(a->stock[passengers] == 0); CHECK(b->stock[mail] == 0);
 REQUIRE(b->stock[export_cargo] == 512); b->stock[export_cargo] = 0;
 uint total = 0;
 for (uint days : {28U, 29U, 30U, 31U}) {
  for (uint day = 1; day <= days; ++day) {
   for (uint tick = 0; tick < DAY_TICKS; ++tick) TickExternalCityMarketSupply(day, tick, days);
   for (auto cargo : {passengers, mail}) {
    CHECK(a->stock[cargo] == total + day * 256 / days);
    CHECK(b->stock[cargo] == a->stock[cargo]);
   }
  }
  total += 256;
  CHECK(b->stock[export_cargo] == total); CHECK(a->stock[export_cargo] == 0);
  RefillExternalCityMarkets();
  CHECK(b->stock[export_cargo] == total);
  CHECK(a->stock[mail] == total); CHECK(b->stock[passengers] == total); CHECK(b->trade_credit == 37);
 }
	a->stock[mail] = 4096; TickExternalCityMarketSupply(30, DAY_TICKS - 1, 30); CHECK(a->stock[mail] == 4096);
	*CargoSpec::Get(passengers) = CargoSpec{};
	RefillExternalCityMarkets(); CHECK(a->stock[passengers] == 0); CHECK(b->stock[passengers] == 0);
	CHECK(random.Check());
}

TEST_CASE("External trade cargoes - vehicle transport cargoes are never selected")
{
	REQUIRE(ExternalCity::GetNumItems() == 0);
	std::vector<CargoSpec> cargoes;
	for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) cargoes.push_back(*CargoSpec::Get(cargo));
	auto cleanup = scope_guard([&] {
		_external_city_pool.CleanPool();
		for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) *CargoSpec::Get(cargo) = cargoes[cargo];
	});
	for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) *CargoSpec::Get(cargo) = CargoSpec{};
	const CargoType passengers{100}, mail{101}, coal{102}, goods{103};
	for (const auto cargo : {passengers, mail}) {
		auto *spec = CargoSpec::Get(cargo);
		spec->bitnum = 1;
		spec->town_production_effect = cargo == passengers ? TownProductionEffect::Passengers : TownProductionEffect::Mail;
		spec->town_acceptance_effect = cargo == passengers ? TownAcceptanceEffect::Passengers : TownAcceptanceEffect::Mail;
	}
	for (const auto cargo : {coal, goods, RV_TRANSPORT_CARGO_SLOT, RAIL_TRANSPORT_CARGO_SLOT}) CargoSpec::Get(cargo)->bitnum = 1;
	GameRandomSeedChecker random;
	auto *city = ExternalCity::Create();
	city->economy_seed = 4242; city->exchange_market = true;
	/* A broken selection: the dedicated vehicle-transport cargoes hold trade roles. */
	city->trade_cargo_roles[RV_TRANSPORT_CARGO_SLOT] = 1;
	city->trade_cargo_roles[RAIL_TRANSPORT_CARGO_SLOT] = 2;
	const auto profile = GetExternalCityEconomy(city->index);
	CHECK(!profile.produced.Test(RV_TRANSPORT_CARGO_SLOT));
	CHECK(!profile.accepted.Test(RAIL_TRANSPORT_CARGO_SLOT));
	RegenerateExternalCityTradeCargoes(city);
	CHECK(city->trade_cargo_roles[RV_TRANSPORT_CARGO_SLOT] == 0);
	CHECK(city->trade_cargo_roles[RAIL_TRANSPORT_CARGO_SLOT] == 0);
	const auto fixed = GetExternalCityEconomy(city->index);
	CHECK((!fixed.produced.Test(RV_TRANSPORT_CARGO_SLOT) && !fixed.accepted.Test(RV_TRANSPORT_CARGO_SLOT)));
	CHECK((!fixed.produced.Test(RAIL_TRANSPORT_CARGO_SLOT) && !fixed.accepted.Test(RAIL_TRANSPORT_CARGO_SLOT)));
	CHECK((fixed.produced.Test(passengers) && fixed.accepted.Test(mail)));
	/* Deterministic repair: re-running from the same seed changes nothing. */
	const auto roles = city->trade_cargo_roles;
	RegenerateExternalCityTradeCargoes(city);
	CHECK(city->trade_cargo_roles == roles);
	for (uint seed = 1; seed < 40; ++seed) {
		city->economy_seed = seed;
		RegenerateExternalCityTradeCargoes(city);
		CHECK(city->trade_cargo_roles[RV_TRANSPORT_CARGO_SLOT] == 0);
		CHECK(city->trade_cargo_roles[RAIL_TRANSPORT_CARGO_SLOT] == 0);
		/* Only one supply and one demand remain among the two freight candidates. */
		uint roles_count = 0;
		for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) roles_count += city->trade_cargo_roles[cargo] != 0 ? 1 : 0;
		CHECK(roles_count == 2);
	}
	/* A city whose selection is already clean is left completely untouched. */
	auto *clean = ExternalCity::Create();
	clean->economy_seed = 7; clean->exchange_market = true;
	RegenerateExternalCityTradeCargoes(clean);
	REQUIRE(std::ranges::any_of(clean->trade_cargo_roles, [](uint8_t role) { return role != 0; }));
	clean->stock[passengers] = 999;
	const auto clean_roles = clean->trade_cargo_roles;
	RegenerateExternalCityTradeCargoes(clean);
	CHECK(clean->trade_cargo_roles == clean_roles);
	CHECK(clean->stock[passengers] == 999);
	CHECK(random.Check());
}

TEST_CASE("External industry - unlimited incoming stock, original recipes and output backpressure conserve cargo")
{
 REQUIRE(ExternalCity::GetNumItems() == 0);
 std::vector<IndustrySpec> industries;
 std::vector<CargoSpec> cargoes;
 for (IndustryType type = 0; type < NUM_INDUSTRYTYPES; ++type) industries.push_back(*GetIndustrySpec(type));
 for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) cargoes.push_back(*CargoSpec::Get(cargo));
 auto cleanup = scope_guard([&] {
  _external_city_pool.CleanPool();
  for (IndustryType type = 0; type < NUM_INDUSTRYTYPES; ++type) *const_cast<IndustrySpec *>(GetIndustrySpec(type)) = industries[type];
  for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) *CargoSpec::Get(cargo) = cargoes[cargo];
 });
 for (IndustryType type = 0; type < NUM_INDUSTRYTYPES; ++type) *const_cast<IndustrySpec *>(GetIndustrySpec(type)) = IndustrySpec{};
 for (uint cargo = 0; cargo < NUM_CARGO; ++cargo) *CargoSpec::Get(cargo) = CargoSpec{};
 const CargoType ore{100}, steel{101}, goods{102};
 for (CargoType cargo : {ore, steel, goods}) {
  auto *spec = CargoSpec::Get(cargo); spec->bitnum = 1;
  spec->town_acceptance_effect = TownAcceptanceEffect::None; spec->town_production_effect = TownProductionEffect::None;
 }
 auto setup = [&](IndustryType type, CargoType product, CargoType input, uint rate) {
  auto *spec = const_cast<IndustrySpec *>(GetIndustrySpec(type)); spec->enabled = true;
  spec->produced_cargo.fill(INVALID_CARGO); spec->accepts_cargo.fill(INVALID_CARGO);
  spec->produced_cargo[0] = product; spec->accepts_cargo[0] = input;
  spec->production_rate[0] = uint8_t(rate); spec->input_cargo_multiplier[0][0] = 256;
 };
 setup(0, ore, INVALID_CARGO, 15); setup(1, steel, ore, 0); setup(2, goods, steel, 0);
 auto *city = ExternalCity::Create(); city->economy_seed = 12345;
 InitializeExternalCityMarket(city);
 const size_t ore_input = ExternalIndustryCargoIndex(GetExternalIndustrySlot(city, 1), ore);
 const size_t steel_output = ExternalIndustryCargoIndex(GetExternalIndustrySlot(city, 1), steel);
 const size_t steel_input = ExternalIndustryCargoIndex(GetExternalIndustrySlot(city, 2), steel);
 const size_t goods_output = ExternalIndustryCargoIndex(GetExternalIndustrySlot(city, 2), goods);
 GameRandomSeedChecker random;
 auto cycle = [&] { city->industry_counter = 1; TickExternalCityIndustries(256); };
 SECTION("raw production does not create unfed processed goods") {
  CHECK(city->stock[ore] == 0); CHECK(city->stock[steel] == 0); CHECK(city->stock[goods] == 0);
  RefillExternalCityMarkets();
  CHECK(city->stock[ore] == 0);
  city->industry_counter = 2; TickExternalCityIndustries(256); CHECK(city->stock[ore] == 0);
  TickExternalCityIndustries(256);
  CHECK(city->stock[ore] == 15); CHECK(city->stock[steel] == 0); CHECK(city->stock[goods] == 0);
  StoreExternalCityInputs(city, ore, 100);
  CHECK(city->industry_inputs[ore_input] == 0); CHECK(city->stock[steel] == 100);
  CHECK(city->industry_inputs[ore_input] == 0); CHECK(city->stock[steel] == 100);
  CHECK(city->industry_month_consumed[ore_input] == 100); CHECK(city->industry_month_produced[steel_output] == 100);
  CHECK(city->stock[goods] == 0); // No invisible transfer from the shared export store to another factory.
  StoreExternalCityInputs(city, steel, 47); RefillExternalCityMarkets();
  CHECK(city->industry_inputs[steel_input] == 0); CHECK(city->stock[goods] == 47);
 }
 SECTION("full export store pauses conversion and partial space consumes only fitting inputs") {
  city->stock[steel] = 4096; StoreExternalCityInputs(city, ore, 17);
  RefillExternalCityMarkets();
  CHECK(city->industry_inputs[ore_input] == 17); CHECK(city->industry_month_produced[steel_output] == 0);
  city->stock[steel] = 4090; cycle();
  CHECK(city->stock[steel] == 4096); CHECK(city->industry_inputs[ore_input] == 11);
  CHECK(city->industry_month_consumed[ore_input] == 6); CHECK(city->industry_month_produced[steel_output] == 6);
 }
 SECTION("fractional conversion survives small separate deliveries") {
  const_cast<IndustrySpec *>(GetIndustrySpec(2))->input_cargo_multiplier[0][0] = 64;
  for (uint i = 1; i <= 8; ++i) {
   StoreExternalCityInputs(city, steel, 1); RefillExternalCityMarkets();
   CHECK(city->stock[goods] == i / 4); CHECK(city->industry_remainders[goods_output] == (i % 4) * 64);
  }
 }
 SECTION("full export store retains every incoming unit beyond old quotas") {
  city->stock[steel] = 4096; StoreExternalCityInputs(city, ore, 10000);
  CHECK(city->industry_inputs[ore_input] == 10000);
  city->stock[steel] = 4096; RefillExternalCityMarkets();
  CHECK(city->industry_inputs[ore_input] == 10000);
  StoreExternalCityInputs(city, ore, 6000);
  CHECK(city->industry_inputs[ore_input] == 16000);
  city->stock[steel] = 0; cycle();
  CHECK(city->industry_inputs[ore_input] == 16000 - 4096);
  CHECK(city->stock[steel] == 4096);
 }
 SECTION("pending raw materials remain exact beyond the old 32-bit counter") {
  city->stock[steel] = 4096; StoreExternalCityInputs(city, ore, UINT32_MAX);
  StoreExternalCityInputs(city, ore, 6000);
  CHECK(city->industry_inputs[ore_input] == uint64_t(UINT32_MAX) + 6000);
  city->stock[steel] = 0; cycle();
  CHECK(city->industry_inputs[ore_input] + city->stock[steel] == uint64_t(UINT32_MAX) + 6000);
 }
 SECTION("multiple eligible industries share rather than lose incoming materials") {
  setup(2, goods, ore, 0);
  const size_t second = ExternalIndustryCargoIndex(GetExternalIndustrySlot(city, 2), ore);
  city->stock[steel] = city->stock[goods] = 4096; StoreExternalCityInputs(city, ore, 10001);
  CHECK(city->industry_inputs[ore_input] + city->industry_inputs[second] == 10001);
  CHECK(city->industry_inputs[ore_input] >= 5000);
  CHECK(city->industry_inputs[second] >= 5000);
 }
 SECTION("old city initialization preserves existing finished stock and exhausted quota") {
  city->industries_initialized = false; city->stock[goods] = 91; city->demand[ore] = 0;
  InitializeExternalCityMarket(city); InitializeExternalCityMarket(city);
  CHECK(city->stock[goods] == 91); CHECK(city->demand[ore] == 0);
  CHECK(city->industry_inputs[ore_input] == 0);
 }
 SECTION("consumer industries consume inputs without inventing output") {
  const_cast<IndustrySpec *>(GetIndustrySpec(1))->produced_cargo.fill(INVALID_CARGO);
  StoreExternalCityInputs(city, ore, 100);
  CHECK(city->industry_inputs[ore_input] == 0); CHECK(city->industry_month_consumed[ore_input] == 100);
  CHECK(city->stock[steel] == 0);
 }
 CHECK(random.Check());
}

TEST_CASE("External industry - NewGRF fixed definitions use recipes without impersonating production callbacks")
{
 REQUIRE(ExternalCity::GetNumItems() == 0);
 constexpr IndustryType type = NEW_INDUSTRYOFFSET + 5;
 auto *spec = const_cast<IndustrySpec *>(GetIndustrySpec(type));
 const IndustrySpec previous = *spec;
 const CargoType input{100}, product{101};
 const CargoSpec old_input = *CargoSpec::Get(input), old_product = *CargoSpec::Get(product);
 GRFFile grf;
 auto cleanup = scope_guard([&] {
  _external_city_pool.CleanPool(); *spec = previous;
  *CargoSpec::Get(input) = old_input; *CargoSpec::Get(product) = old_product;
 });
 for (CargoType cargo : {input, product}) {
  *CargoSpec::Get(cargo) = CargoSpec{}; CargoSpec::Get(cargo)->bitnum = 1;
 }
 *spec = IndustrySpec{}; spec->enabled = true; spec->grf_prop.grffile = &grf;
 spec->produced_cargo.fill(INVALID_CARGO); spec->accepts_cargo.fill(INVALID_CARGO);
 spec->produced_cargo[0] = product; spec->accepts_cargo[0] = input;
 spec->input_cargo_multiplier[0][0] = 128; // Two input units per output.
 spec->callback_mask = {IndustryCallbackMask::WindowMoreText, IndustryCallbackMask::DecideColour};
 CHECK(ExternalIndustryUsesRecipe(type));
 auto *city = ExternalCity::Create(); city->industries_initialized = true;
 city->industry_types = {type, IT_INVALID, IT_INVALID}; InitializeExternalCityMarket(city);
 const size_t pending = ExternalIndustryCargoIndex(0, input);
 const size_t remainder = ExternalIndustryCargoIndex(0, product);
 SECTION("no free processed stock, fractional deliveries and output backpressure") {
  CHECK(city->stock[product] == 0); RefillExternalCityMarkets(); CHECK(city->stock[product] == 0);
  StoreExternalCityInputs(city, input, 3); RefillExternalCityMarkets();
  CHECK(city->stock[product] == 1); CHECK(city->industry_inputs[pending] == 0);
  CHECK(city->industry_remainders[remainder] == 128);
  city->stock[product] = 4096; StoreExternalCityInputs(city, input, 1); RefillExternalCityMarkets();
  CHECK(city->industry_inputs[pending] == 1); CHECK(city->industry_remainders[remainder] == 128);
  city->stock[product] = 4095; city->industry_counter = 1; TickExternalCityIndustries(256);
  CHECK(city->stock[product] == 4096); CHECK(city->industry_inputs[pending] == 0);
  CHECK(city->industry_remainders[remainder] == 0);
 }
 SECTION("active callback industries use factory processing") {
  for (auto callback : {IndustryCallbackMask::Probability, IndustryCallbackMask::ProductionCargoArrival,
    IndustryCallbackMask::Production256Ticks, IndustryCallbackMask::Location,
    IndustryCallbackMask::ProductionChange, IndustryCallbackMask::MonthlyProdChange,
    IndustryCallbackMask::RefuseCargo, IndustryCallbackMask::InputCargoTypes,
    IndustryCallbackMask::OutputCargoTypes, IndustryCallbackMask::ProdChangeBuild}) {
   spec->callback_mask.Set(callback); CHECK(ExternalIndustryUsesRecipe(type));
   spec->callback_mask.Reset(callback); CHECK(ExternalIndustryUsesRecipe(type));
  }
  spec->enabled = false; CHECK_FALSE(ExternalIndustryUsesRecipe(type));
  CHECK_FALSE(ExternalIndustryUsesRecipe(IT_INVALID));
 }
}

TEST_CASE("External rail travel uses the shared clock rate even when clients override the display")
{
	AutoRestoreBackup clock(_settings_game.game_time.time_in_minutes, true);
	AutoRestoreBackup rate(_settings_game.game_time.ticks_per_minute, uint16_t{74});
	AutoRestoreBackup display(_settings_time.ticks_per_minute, uint16_t{1});
	CHECK(Vehicle::ExternalTravelTicks(100, 100) == 2048);
	_settings_game.game_time.ticks_per_minute = 148;
	CHECK(Vehicle::ExternalTravelTicks(100, 100) == 4096);
	_settings_game.game_time.ticks_per_minute = 160;
	CHECK(Vehicle::ExternalTravelTicks(100, 100) == 4429);
	_settings_game.game_time.time_in_minutes = false;
	CHECK(Vehicle::ExternalTravelTicks(100, 100) == 2048);
}

TEST_CASE("External routes - native tile speed conversion and partial cargo sales preserve packet accounting")
{
 CHECK(Vehicle::ExternalTravelTicks(100,100)==2048);
 CHECK(Vehicle::ExternalTravelTicks(100,200)==1024);
 CHECK(Vehicle::ExternalTravelTicks(100,113)==1829);
 CHECK(Vehicle::ExternalTravelTicks(65535,1)>Vehicle::ExternalTravelTicks(65535,4));
 REQUIRE(CargoPacket::GetNumItems()==0);
 AllocateMap(64,64);
 const CargoType cargo{0};
 AutoRestoreBackup spec(*CargoSpec::Get(cargo),*CargoSpec::Get(cargo));
 CargoSpec::Get(cargo)->current_payment=1000;
 CargoSpec::Get(cargo)->transit_periods[0]=10;CargoSpec::Get(cargo)->transit_periods[1]=10;
 VehicleCargoList list;
 auto cleanup=scope_guard([&]{list.Truncate();_cargopacket_pool.CleanPool();DeallocateMap();});
 auto*packet=CargoPacket::Create(uint16_t(100),uint16_t(5),StationID::Invalid(),TileXY(10,10),Money(25));
 packet->external_distance=25;packet->external_source_city=7;packet->UpdateLoadingTile(TileXY(10,10));list.Append(packet);
 Money income=0;
 CHECK(list.DeliverToExternal(30,cargo,TileXY(20,10),9,10,income)==30);
 CHECK(list.StoredCount()==70);
 CHECK(income==GetTransportedGoodsIncome(30,45,5,cargo)-7);
 REQUIRE(list.Packets()->size()==1);
 CHECK(list.Packets()->front()->external_source_city==7);
 CHECK(list.Packets()->front()->external_distance==25);
 CHECK(list.Packets()->front()->GetFeederShare()==18);
 const auto earned=income;
 CHECK(list.DeliverToExternal(70,cargo,TileXY(20,10),7,10,income)==0);
 CHECK(list.StoredCount()==70);CHECK(income==earned);
 CHECK(list.DeliverToExternal(70,cargo,TileXY(20,10),9,10,income)==70);
 CHECK(list.StoredCount()==0);
 CHECK(list.DeliverToExternal(100,cargo,TileXY(20,10),9,10,income)==0);
 CHECK(income==earned+GetTransportedGoodsIncome(70,45,5,cargo)-18);
 CHECK(CargoPacket::GetNumItems()==0);
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Decouple - a pending partner is excluded only when its whole body is behind the departing front")
{
	const Direction moving = GENERATE(Direction::NE, Direction::SE, Direction::SW, Direction::NW);
	const bool backwards = GENERATE(false, true);
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	Train *front = MakeTrain(), *partner = MakeTrain();
	const TileIndex tile = TileXY(20, 20);
	const TileIndexDiffC delta = TileIndexDiffCByDir(moving);
	const Axis axis = DiagDirToAxis(DirToDiagDir(moving));
	const TrackBits track = axis == Axis::X ? TRACK_BIT_X : TRACK_BIT_Y;
	MakeRailStation(tile, OWNER_NONE, StationID{0}, axis, 0, RAILTYPE_RAIL);
	front->SetFrontEngine(); partner->SetFrontEngine();
	front->tile = partner->tile = tile; front->track = partner->track = track;
	front->direction = backwards ? ReverseDir(moving) : moving;
	front->vehicle_flags.Set(VehicleFlag::DrivingBackwards, backwards);
	partner->direction = ReverseDir(moving);
	front->flags.Set(VehicleRailFlag::JustDecoupled);
	partner->flags.Set(VehicleRailFlag::SameDirDecouplePending);
	front->gcache.cached_veh_length = partner->gcache.cached_veh_length = 2;
	front->x_pos = 20 * TILE_SIZE + (delta.x < 0 ? 4 : delta.x > 0 ? 12 : 8);
	front->y_pos = 20 * TILE_SIZE + (delta.y < 0 ? 4 : delta.y > 0 ? 12 : 8);
	front->z_pos = partner->z_pos = 0;
	partner->x_pos = front->x_pos - 11 * delta.x;
	partner->y_pos = front->y_pos - 11 * delta.y;
	bool behind = true;
	SECTION("the asymmetric split flags and a physically separated rear") {}
	SECTION("a foreign part ahead still blocks") {
		front->x_pos = 20 * TILE_SIZE + (delta.x < 0 ? 12 : delta.x > 0 ? 4 : 8);
		front->y_pos = 20 * TILE_SIZE + (delta.y < 0 ? 12 : delta.y > 0 ? 4 : 8);
		partner->x_pos = front->x_pos + 11 * delta.x;
		partner->y_pos = front->y_pos + 11 * delta.y;
		behind = false;
	}
	SECTION("an overlapping part remains protected") {
		partner->x_pos = front->x_pos - delta.x;
		partner->y_pos = front->y_pos - delta.y;
		behind = false;
	}
	SECTION("an odd length rounds the required separation upwards") {
		partner->gcache.cached_veh_length = 3;
		partner->x_pos = front->x_pos - 2 * delta.x;
		partner->y_pos = front->y_pos - 2 * delta.y;
		behind = false;
	}
	SECTION("another rail axis cannot use the exception") { partner->track = track == TRACK_BIT_X ? TRACK_BIT_Y : TRACK_BIT_X; behind = false; }
	SECTION("an offset parallel vehicle is not on the same rail line") { partner->x_pos += delta.y; partner->y_pos -= delta.x; behind = false; }
	SECTION("another height cannot use the exception") { partner->z_pos++; behind = false; }
	SECTION("a different tile cannot use the origin exception") { partner->tile = TileXY(21, 20); behind = false; }
	SECTION("an unrelated ordinary stopped train remains protected") { partner->flags.Reset(VehicleRailFlag::SameDirDecouplePending); behind = false; }
	SECTION("a departed train cannot keep using the exception") { front->flags.Reset(VehicleRailFlag::JustDecoupled); behind = false; }
	SECTION("the exception is unavailable on ordinary rail") { MakeRailNormal(tile, OWNER_NONE, track, RAILTYPE_RAIL); behind = false; }
	SECTION("a curve is left to the native blocker") { front->direction = backwards ? Direction::W : Direction::E; behind = false; }
	const auto before_front = front->flags, before_partner = partner->flags;
	const auto before_direction = front->direction;
	GameRandomSeedChecker random;
	CHECK(IsDecoupledPartBehindDeparture(front, partner) == behind);
	CHECK(front->flags == before_front); CHECK(partner->flags == before_partner);
	CHECK(front->direction == before_direction); CHECK(random.Check());
}

#include "coupling_trial_orientation.inc"

TEST_CASE_METHOD(TrainDecoupleFixture, "Train relocation - crossing a tile during spacing preserves rail and physical facing")
{
	AllocateMap(64, 64);
	ResetVehicleHash();
	auto cleanup = scope_guard([]() { _vehicle_pool.CleanPool(); ResetVehicleHash(); DeallocateMap(); });
	Train *train = MakeTrain();
	train->SetFrontEngine();
	train->owner = CompanyID{0};
	train->direction = GENERATE(Direction::NE, Direction::SE, Direction::SW, Direction::NW);
	train->track = (train->direction == Direction::NE || train->direction == Direction::SW) ? TRACK_BIT_X : TRACK_BIT_Y;
	train->vehicle_flags.Set(VehicleFlag::DrivingBackwards, GENERATE(false, true));
	train->flags.Set(VehicleRailFlag::Flipped);
	const bool forward_adjustment = GENERATE(false, true);
	const TileIndexDiffC motion = TileIndexDiffCByDir(train->GetMovingDirection());
	const int step_x = motion.x * (forward_adjustment ? 1 : -1);
	const int step_y = motion.y * (forward_adjustment ? 1 : -1);
	train->x_pos = step_x == 0 ? 10 * TILE_SIZE + 8 : 11 * TILE_SIZE - (step_x > 0 ? 1 : 0);
	train->y_pos = step_y == 0 ? 10 * TILE_SIZE + 8 : 11 * TILE_SIZE - (step_y > 0 ? 1 : 0);
	train->tile = TileVirtXY(train->x_pos, train->y_pos);
	const TileIndex destination = TileVirtXY(train->x_pos + step_x, train->y_pos + step_y);
	for (TileIndex tile : {train->tile, destination}) MakeRailNormal(tile, train->owner, TRACK_BIT_X | TRACK_BIT_Y, RAILTYPE_RAIL);
	train->UpdatePosition();
	const Direction facing = train->direction;
	const TrackBits track = train->track;
	const Trackdir td = train->GetVehicleTrackdir();
	const auto flags = train->flags;
	GameRandomSeedChecker random;
	TrainMoveToPosition(train, train->x_pos + step_x, train->y_pos + step_y);
	CHECK(train->tile == destination);
	CHECK(train->direction == facing);
	CHECK(train->track == track);
	CHECK(train->GetVehicleTrackdir() == td);
	CHECK(train->flags == flags);
	CHECK(ValidateVehicleTileHash(train));
	CHECK(random.Check());
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Train movement - short flipped sprites keep their facing and pixel anchor")
{
	Train *part = MakeTrain();
	part->gcache.cached_veh_length = 5;
	part->flags.Set(VehicleRailFlag::Flipped);
	const bool custom = GENERATE(false, true);
	engine->info.misc_flags.Set(EngineMiscFlag::RailFlips, custom);

	part->direction = Direction::SW;
	part->UpdateDeltaXY();
	CHECK(part->bounds.extent.x == 5);
	CHECK(part->bounds.origin.x == (custom ? -3 : -2));
	CHECK(part->bounds.offset.x == 1);

	part->direction = Direction::NW;
	part->UpdateDeltaXY();
	CHECK(part->bounds.extent.y == 5);
	CHECK(part->bounds.origin.y == (custom ? -2 : -3));
	CHECK(part->bounds.offset.y == -2);

	part->direction = Direction::W;
	part->UpdateDeltaXY();
	CHECK(part->bounds.extent.x == 3);
	CHECK(part->bounds.extent.y == 3);
	CHECK(part->bounds.offset.x == (custom ? 1 : 2));
	CHECK(part->bounds.offset.y == (custom ? -1 : -2));
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Train movement - a middle part only follows reachable rail and leaves reservations intact")
{
	AllocateMap(64, 64);
	ResetVehicleHash();
	auto cleanup = scope_guard([]() { _vehicle_pool.CleanPool(); ResetVehicleHash(); DeallocateMap(); });
	Train *head = MakeTrain(), *part = MakeTrain(), *tail = MakeTrain();
	head->SetFrontEngine();
	head->SetNext(part);
	part->SetNext(tail);
	const bool backwards = GENERATE(false, true);
	const bool connected = GENERATE(false, true);
	const TileIndex from = TileXY(10, 10), to = TileXY(11, 10);
	for (Train *u : {head, part, tail}) {
		u->owner = CompanyID{0};
		u->vehicle_flags.Set(VehicleFlag::DrivingBackwards, backwards);
		u->SetMovingDirection(Direction::SW);
		u->track = TRACK_BIT_X;
	}
	MakeRailNormal(from, head->owner, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(to, head->owner, connected ? TRACK_BIT_CROSS : TRACK_BIT_Y, RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrack(from, TRACK_X));
	Train *ahead = part->GetMovingPrev();
	ahead->tile = to;
	ahead->x_pos = 11 * TILE_SIZE + 7;
	ahead->y_pos = 10 * TILE_SIZE + 8;
	part->tile = from;
	part->x_pos = 11 * TILE_SIZE - 1;
	part->y_pos = ahead->y_pos;
	part->reverse_distance = 4;
	part->UpdatePosition();
	REQUIRE(TrainController(part, part->GetMovingNext(), false));
	CHECK(part->tile == (connected ? to : from));
	CHECK(part->x_pos == 11 * TILE_SIZE - (connected ? 0 : 1));
	CHECK(part->y_pos == ahead->y_pos);
	CHECK(part->track == TRACK_BIT_X);
	CHECK(part->GetMovingDirection() == Direction::SW);
	CHECK(part->reverse_distance == (connected ? 3 : 4));
	CHECK(HasReservedTracks(from, TRACK_BIT_X));
	CHECK(ValidateVehicleTileHash(part));
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Train movement - middle and trailing vehicles move within a rail tile in either direction")
{
	AllocateMap(64, 64);
	ResetVehicleHash();
	auto cleanup = scope_guard([]() { _vehicle_pool.CleanPool(); ResetVehicleHash(); DeallocateMap(); });
	Train *front = MakeTrain(), *part = MakeTrain(), *rear = MakeTrain();
	front->SetFrontEngine();
	front->SetNext(part);
	part->SetNext(rear);
	const bool backwards = GENERATE(false, true);
	const Trackdir td = GENERATE(TRACKDIR_X_NE, TRACKDIR_X_SW, TRACKDIR_Y_SE, TRACKDIR_Y_NW,
			TRACKDIR_UPPER_E, TRACKDIR_LOWER_W, TRACKDIR_LEFT_N, TRACKDIR_RIGHT_S);
	for (Train *u : {front, part, rear}) {
		u->vehicle_flags.Set(VehicleFlag::DrivingBackwards, backwards);
		u->direction = TrackdirToDirection(td);
		u->track = TrackToTrackBits(TrackdirToTrack(td));
	}
	if (GENERATE(false, true)) part = front->GetMovingBack();
	/* Start four pixels into the track, away from both ends even on a curve. */
	GetNewVehiclePosResult entry{};
	VehicleEnterTileCoordinates(entry, ReverseDiagDir(TrackdirToExitdir(ReverseTrackdir(td))), TrackdirToTrack(td));
	const TileIndexDiffC step = TileIndexDiffCByDir(part->direction);
	part->x_pos = 10 * TILE_SIZE + entry.x + 4 * step.x;
	part->y_pos = 10 * TILE_SIZE + entry.y + 4 * step.y;
	part->tile = TileVirtXY(part->x_pos, part->y_pos);
	MakeRailNormal(part->tile, OWNER_NONE, part->track, RAILTYPE_RAIL);
	part->reverse_distance = 4;
	/* During savegame spacing the vehicle may not have been indexed yet. */
	if (GENERATE(false, true)) part->UpdatePosition();

	const GetNewVehiclePosResult expected = GetNewVehiclePos(part);
	REQUIRE(expected.new_tile == expected.old_tile);
	REQUIRE(TrainController(part, part->GetMovingNext(), false));
	CHECK(part->x_pos == expected.x);
	CHECK(part->y_pos == expected.y);
	CHECK(part->tile == expected.new_tile);
	CHECK(part->reverse_distance == 3);
	CHECK(part->bounds.extent.x == (part->track == TRACK_BIT_X ? VEHICLE_LENGTH : 3));
	CHECK(part->bounds.extent.y == (part->track == TRACK_BIT_Y ? VEHICLE_LENGTH : 3));
	CHECK(ValidateVehicleTileHash(part));
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Transport - batch fill preserves per-part rounding, cargo filters and live transport changes")
{
	AutoRestoreBackup weight0(CargoSpec::Get(0)->weight, uint8_t{32});
	AutoRestoreBackup weight1(CargoSpec::Get(1)->weight, uint8_t{16});
	Train *head = MakeTrain(), *tail = MakeTrain(), *other = MakeTrain();
	head->SetNext(tail);
	head->cargo_type = CargoType{0}; head->cargo_cap = 10;
	tail->cargo_type = CargoType{1}; tail->cargo_cap = 20;
	head->cargo.Append(CargoPacket::Create(uint16_t{3},uint16_t{0},StationID::Invalid(),TileIndex{0},Money{0}));
	tail->cargo.Append(CargoPacket::Create(uint16_t{1},uint16_t{0},StationID::Invalid(),TileIndex{0},Money{0}));
	Train *a = MakeTrain(), *b = MakeTrain(), *c = MakeTrain(), *unrelated = MakeTrain();
	const uint16_t tonnes = GENERATE(0,1,3,17,200);
	for (Train *v : {a,b,c,unrelated}) v->rv_transport_flags = RVTF_TRANSPORTED;
	a->transported_host_part = b->transported_host_part = head->index;
	a->transported_weight = tonnes; b->transported_weight = 1;
	c->transported_host_part = tail->index; c->transported_weight = 3;
	unrelated->transported_host_part = other->index; unrelated->transported_weight = 1000;
	const uint32_t expected_head = std::min<uint32_t>(3 + (tonnes + 1) / 2, 10);
	GameRandomSeedChecker random_checker;
	CHECK(RVTransportGetConsistCargoAmount(nullptr) == 0);
	CHECK(RVTransportGetConsistCargoAmount(head) == expected_head + 4);
	CHECK(RVTransportGetConsistCargoAmount(tail) == expected_head + 4);
	CHECK(RVTransportGetConsistCargoAmount(tail,CargoType{0}) == expected_head);
	CHECK(RVTransportGetConsistCargoAmount(tail,CargoType{1}) == 4);
	CHECK(RVTransportGetConsistCargoAmount(head,CargoType{2}) == 0);
	CHECK(RVTransportGetConsistCargoAmount(head) == RVTransportGetPartCargoAmount(head) + RVTransportGetPartCargoAmount(tail));
	CHECK(CalcPercentVehicleFilled(head,nullptr) == CeilDiv((expected_head + 4) * 100, 30));
	CHECK(CalcPercentVehicleFilledOfCargo(tail,CargoType{0}) == expected_head * 10);
	a->rv_transport_flags = b->rv_transport_flags = 0;
	CHECK(RVTransportGetConsistCargoAmount(head) == 7);
	CHECK(CalcPercentVehicleFilledOfCargo(head,CargoType{0}) == 30);
	c->transported_host_part = other->index;
	CHECK(RVTransportGetConsistCargoAmount(head) == 4);
	CargoSpec::Get(0)->weight = 0;
	a->rv_transport_flags = RVTF_TRANSPORTED;
	CHECK(RVTransportGetConsistCargoAmount(head) == 4);
	head->cargo_type = INVALID_CARGO;
	CHECK(RVTransportGetConsistCargoAmount(head,INVALID_CARGO) == 3);
	CHECK(random_checker.Check());
	for (Train *v : {a,b,c,unrelated}) v->rv_transport_flags = 0;
}

TEST_CASE("Couple - early checkpoint survives order copy without changing coupling station")
{
	Order order;
	order.MakeGoToCouple();
	order.SetCoupleStation(StationID{27});
	order.SetCoupleCheckPoint(StationID{12});
	Order copy(order);
	CHECK(copy.HasCoupleCheckPoint());
	CHECK(copy.GetCoupleCheckPoint() == StationID{12});
	CHECK(copy.GetCoupleStation() == StationID{27});
	copy.SetCoupleCheckPoint(StationID::Invalid());
	CHECK_FALSE(copy.HasCoupleCheckPoint());
	CHECK(copy.GetCoupleStation() == StationID{27});
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - depot override releases checkpoint and exclusive partner")
{
	Train *moving = MakeTrain();
	Train *waiting = MakeTrain();
	moving->couple_target = waiting->index;
	waiting->couple_claimant = moving->index;
	waiting->couple_claim_cost = 42;
	moving->flags.Set({VehicleRailFlag::CoupleCheckReversePending, VehicleRailFlag::CoupleCheckReservationReleased});
	moving->reverse_distance = 16;
	CancelTrainCoupleCheckpoint(moving);
	CHECK(moving->couple_target == VehicleID::Invalid());
	CHECK(waiting->couple_claimant == VehicleID::Invalid());
	CHECK(waiting->couple_claim_cost == 0);
	CHECK(moving->reverse_distance == 0);
	CHECK_FALSE(moving->flags.Test(VehicleRailFlag::CoupleCheckReversePending));
	CHECK_FALSE(moving->flags.Test(VehicleRailFlag::CoupleCheckReservationReleased));
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - checkpoint cancellation preserves ordinary reversing and another claimant")
{
	Train *moving = MakeTrain();
	Train *waiting = MakeTrain();
	Train *other = MakeTrain();
	moving->couple_target = waiting->index;
	waiting->couple_claimant = other->index;
	waiting->couple_claim_cost = 42;
	moving->reverse_distance = 16;
	CancelTrainCoupleCheckpoint(moving);
	CHECK(moving->couple_target == VehicleID::Invalid());
	CHECK(waiting->couple_claimant == other->index);
	CHECK(waiting->couple_claim_cost == 42);
	CHECK(moving->reverse_distance == 16);
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - diagnostics do not clear a stale claim")
{
	Train *moving = MakeTrain();
	Train *waiting = MakeTrain();
	moving->current_order.MakeGoToCouple();
	moving->couple_target = waiting->index;
	waiting->couple_claimant = moving->index;
	waiting->couple_claim_cost = 42;
	/* The target is no longer waiting: querying it must report the invalid
	 * claim without modifying the network snapshot from GUI scope. */
	for (int i = 0; i < 2; ++i) {
		CHECK(GetCoupleClaimant(waiting) == nullptr);
		CHECK(moving->couple_target == waiting->index);
		CHECK(waiting->couple_claimant == moving->index);
		CHECK(waiting->couple_claim_cost == 42);
	}
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Train - speed inspection preserves claim and flags until a simulation update")
{
	AutoRestoreBackup acceleration(_settings_game.vehicle.train_acceleration_model, AccelerationModel::Original);
	AutoRestoreBackup<uint8_t> braking(_settings_game.vehicle.train_braking_model, TBM_ORIGINAL);
	Train *moving = MakeTrain();
	Train *waiting = MakeTrain();
	moving->direction = Direction::SW;
	moving->current_order.MakeGoToCouple();
	moving->couple_target = waiting->index;
	waiting->couple_claimant = moving->index;
	moving->flags.Set(VehicleRailFlag::ConsistSpeedReduction);
	moving->cur_speed = 100;
	const auto flags = moving->flags;
	for (int i = 0; i < 2; ++i) {
		moving->GetCurrentMaxSpeedInfo();
		CHECK(moving->couple_target == waiting->index);
		CHECK(moving->flags == flags);
		CHECK(moving->cur_speed == 100);
	}
	moving->GetCurrentMaxSpeedInfoAndUpdate();
	CHECK(moving->couple_target == VehicleID::Invalid());
	CHECK_FALSE(moving->flags.Test(VehicleRailFlag::ConsistSpeedReduction));
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - inspecting approach speed does not brake the train")
{
	AutoRestoreBackup acceleration(_settings_game.vehicle.train_acceleration_model, AccelerationModel::Original);
	AutoRestoreBackup<uint8_t> braking(_settings_game.vehicle.train_braking_model, GENERATE(TBM_ORIGINAL, TBM_REALISTIC));
	AllocateMap(64, 64);
	auto map_cleanup = scope_guard([]() { DeallocateMap(); });
	Train *moving = MakeTrain();
	Train *waiting = MakeTrain();
	moving->current_order.MakeGoToCouple();
	moving->current_order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	waiting->current_order.MakeWaitCouple();
	moving->couple_target = waiting->index;
	waiting->couple_claimant = moving->index;
	waiting->tile = TileXY(1, 1);
	MakeRailStation(waiting->tile, OWNER_NONE, StationID{0}, Axis::X, 0, RAILTYPE_RAIL);
	moving->x_pos = 0;
	waiting->x_pos = VEHICLE_LENGTH + 1;
	moving->gcache.cached_max_track_speed = 500;
	moving->cur_speed = 500;
	REQUIRE(GetCoupleClaimant(waiting) == moving);
	const auto status = moving->vehstatus;
	for (int i = 0; i < 2; ++i) {
		const auto limit = moving->GetCurrentMaxSpeedInfo();
		CHECK(limit.strict_max_speed < 500);
		CHECK(moving->cur_speed == 500);
		CHECK(moving->vehstatus == status);
	}
	moving->GetCurrentMaxSpeedInfoAndUpdate();
	CHECK(moving->cur_speed < 500);
	CHECK(moving->vehstatus.Test(VehState::TrainSlowing));
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Decouple - single unit has no cut")
{
	Train *v = MakeTrain();
	for (uint count : {0, 1, 2, 127}) CHECK(GetDecoupleVehicleForCount(v, count) == nullptr);
	CHECK(GetDecoupleCuts(v).empty());
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple reversal preserves facing of every articulated wagon member")
{
	Train *base = MakeTrain(), *middle = MakeTrain(), *end = MakeTrain(), *plain = MakeTrain();
	for (Train *part : {base, middle, end, plain}) {
		part->ClearEngine();
		part->SetWagon();
		part->spritenum = CUSTOM_VEHICLE_SPRITENUM;
	}
	middle->SetArticulatedPart();
	end->SetArticulatedPart();
	middle->SetUnitMain(base);
	end->SetUnitMain(base);
	SECTION("base has an explicit self reference") { base->SetUnitMain(base); }
	SECTION("base uses its implicit self reference") {}
	SECTION("parts precede the base after a coupling reversal") {
		end->SetNext(middle);
		middle->SetNext(base);
		base->SetNext(plain);
	}
	if (base->Next() == nullptr) {
		base->SetNext(middle);
		middle->SetNext(end);
		end->SetNext(plain);
	}
	for (const Train *part : {base, middle, end}) CHECK(part->PreserveFacingOnCoupleReverse());
	CHECK_FALSE(plain->PreserveFacingOnCoupleReverse());
	plain->SetEngine();
	CHECK(plain->PreserveFacingOnCoupleReverse());
	plain->ClearEngine();
	plain->SetMultiheaded();
	CHECK(plain->PreserveFacingOnCoupleReverse());
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Articulated cab artwork follows facing independently of part order")
{
	bool flipped = true;
	bool reversed = false;
	bool mixed = false;
	SECTION("flipped base-first pair after load") {}
	SECTION("flipped base-last pair after coupling") { reversed = true; }
	SECTION("unflipped base-first pair") { flipped = false; }
	SECTION("unflipped base-last pair") { reversed = true; flipped = false; }
	SECTION("a partly flipped unit breaks the mirrored run") { mixed = true; }

	Train *previous = nullptr;
	Train *centres[2];
	for (Train *&centre : centres) {
		Train *base = MakeTrain();
		centre = MakeTrain();
		Train *end = MakeTrain();
		base->SetUnitMain(base);
		for (Train *part : {centre, end}) {
			part->ClearEngine();
			part->SetArticulatedPart();
			part->SetUnitMain(base);
		}
		for (Train *part : {reversed ? end : base, centre, reversed ? base : end}) {
			part->flags.Set(VehicleRailFlag::Flipped, flipped);
			if (previous != nullptr) previous->SetNext(part);
			previous = part;
		}
	}
	if (mixed) previous->flags.Reset(VehicleRailFlag::Flipped);

	ResolverObject resolver(nullptr);
	for (uint i = 0; i < 2; ++i) {
		VehicleScopeResolver scope(resolver, centres[i]->engine_type, centres[i], false);
		GetVariableExtra extra;
		const uint32_t position = scope.GetVariable(0x41, 0, extra);
		CHECK(GB(position, 0, 8) == 1 + 3 * i);
		scope.resolving_sprite = true;
		const uint32_t sprite = scope.GetVariable(0x41, 0, extra);
		const uint index = flipped && !mixed ? 1 - i : i;
		CHECK(GB(sprite, 0, 8) == 1 + 3 * index);
		CHECK(GB(sprite, 8, 8) == 4 - 3 * index);
		CHECK(GB(sprite, 16, 8) == 6);
		scope.resolving_sprite = false;
		CHECK(scope.GetVariable(0x41, 0, extra) == position);
	}
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Train snapshot keeps ownership of adjacent articulated units facing opposite directions")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	AutoRestoreBackup format(_savegame_format, std::string{"none"});
	AutoRestoreBackup cursor(_cursor.sprites, std::vector<CursorSprite>{{0, 0, 0, 0}});
	AutoRestoreBackup feature(_sl_xv_feature_versions[XSLFI_TRAIN_UNIT_MAIN], uint16_t{4});
	Train *a = MakeTrain(), *a_part = MakeTrain(), *b_part = MakeTrain(), *b = MakeTrain();
	a->SetNext(a_part);
	a_part->SetNext(b_part);
	b_part->SetNext(b);
	a_part->SetArticulatedPart();
	b_part->SetArticulatedPart();
	a->SetUnitMain(a);
	a_part->SetUnitMain(a);
	b_part->SetUnitMain(b);
	b->SetUnitMain(b);
	auto snapshot = std::make_shared<CoupleSnapshotCapture>();
	REQUIRE(SaveWithFilter(snapshot, false, SMF_NET_SERVER) == SaveLoadResult::Ok);
	const std::string field = "consist_unit_main_id";
	REQUIRE(std::search(snapshot->bytes.begin(), snapshot->bytes.end(), field.begin(), field.end()) != snapshot->bytes.end());
	RebuildTrainUnitMains();
	CHECK(a_part->GetUnitMain() == a);
	CHECK(b_part->GetUnitMain() == b);
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Train snapshot restores exact partners of identical dual-headed engines")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	AutoRestoreBackup format(_savegame_format, std::string{"none"});
	AutoRestoreBackup cursor(_cursor.sprites, std::vector<CursorSprite>{{0, 0, 0, 0}});
	AutoRestoreBackup feature(_sl_xv_feature_versions[XSLFI_TRAIN_UNIT_MAIN], uint16_t{4});
	Train *a = MakeTrain(), *b = MakeTrain(), *a_rear = MakeTrain(), *b_rear = MakeTrain();
	a->SetNext(b);
	b->SetNext(b_rear);
	b_rear->SetNext(a_rear);
	for (Train *part : {a, b, a_rear, b_rear}) part->SetMultiheaded();
	a_rear->ClearEngine();
	b_rear->ClearEngine();
	a->other_multiheaded_part = a_rear;
	a_rear->other_multiheaded_part = a;
	b->other_multiheaded_part = b_rear;
	b_rear->other_multiheaded_part = b;
	/* BuildMultiheadedTrain establishes both explicit unit memberships. */
	a->SetUnitMain(a);
	a_rear->SetUnitMain(a);
	b->SetUnitMain(b);
	b_rear->SetUnitMain(b);
	auto snapshot = std::make_shared<CoupleSnapshotCapture>();
	REQUIRE(SaveWithFilter(snapshot, false, SMF_NET_SERVER) == SaveLoadResult::Ok);
	/* Runtime partner pointers are absent on load. */
	for (Train *part : {a, b, a_rear, b_rear}) part->other_multiheaded_part = nullptr;
	RebuildTrainUnitMains();
	CHECK(a->other_multiheaded_part == a_rear);
	CHECK(b->other_multiheaded_part == b_rear);
	CHECK(a_rear->GetUnitMain() == a);
	CHECK(b_rear->GetUnitMain() == b);
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Local v2 unit references migrate to upstream v4 without changing group ownership")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	AutoRestoreBackup format(_savegame_format, std::string{"none"});
	AutoRestoreBackup cursor(_cursor.sprites, std::vector<CursorSprite>{{0, 0, 0, 0}});
	AutoRestoreBackup feature(_sl_xv_feature_versions[XSLFI_TRAIN_UNIT_MAIN], uint16_t{2});
	Train *a = MakeTrain(), *a_part = MakeTrain(), *b_part = MakeTrain(), *b = MakeTrain();
	a->SetNext(a_part);
	a_part->SetNext(b_part);
	b_part->SetNext(b);
	a_part->SetArticulatedPart();
	b_part->SetArticulatedPart();
	/* Populate the load-only field through its registered save descriptor,
	 * exactly as the local v2 loader does, without exposing a runtime setter. */
	const auto fields = GetVehicleDescription(VehicleType::End);
	const auto legacy = std::find_if(fields.begin(), fields.end(), [](const NamedSaveLoad &field) {
		return std::string_view(field.name) == "train_unit_main";
	});
	REQUIRE(legacy != fields.end());
	const auto load_ref = [&](Train *part, VehicleID id) {
		*reinterpret_cast<VehicleID *>(reinterpret_cast<char *>(static_cast<Vehicle *>(part)) + legacy->save_load.offset) = id;
	};
	for (Train *part : {a, a_part}) load_ref(part, a->index);
	for (Train *part : {b, b_part}) load_ref(part, b->index);
	RebuildTrainUnitMains();
	CHECK(a->HasUnitMain());
	CHECK(b->HasUnitMain());
	CHECK(a_part->GetUnitMain() == a);
	CHECK(b_part->GetUnitMain() == b);
	_sl_xv_feature_versions[XSLFI_TRAIN_UNIT_MAIN] = 4;
	auto snapshot = std::make_shared<CoupleSnapshotCapture>();
	REQUIRE(SaveWithFilter(snapshot, false, SMF_NET_SERVER) == SaveLoadResult::Ok);
	RebuildTrainUnitMains();
	CHECK(a_part->GetUnitMain() == a);
	CHECK(b_part->GetUnitMain() == b);
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - network snapshot preserves wide IDs and invalid targets")
{
	AllocateMap(64, 64);
	AutoRestoreBackup format(_savegame_format, std::string{"none"});
	AutoRestoreBackup cursor(_cursor.sprites, std::vector<CursorSprite>{{0, 0, 0, 0}});
	Train *a = Train::CreateAtIndex(VehicleID{0x10001});
	Train *b = Train::CreateAtIndex(VehicleID{0x20002});
	a->engine_type = b->engine_type = engine->index;
	a->couple_target = b->index;
	a->split_partner = b->index;
	a->couple_claim_cost = 123;
	a->execute_schedule_stack = {0x00120034, 0x00560078};
	b->couple_claimant = a->index;
	b->couple_body_hold = true;
	b->wait_couple_acquired_slot = TraceRestrictSlotID{0x1234};
	auto snapshot = std::make_shared<CoupleSnapshotCapture>();
	const SaveLoadResult result = SaveWithFilter(snapshot, false, SMF_NET_SERVER);
	DeallocateMap();
	REQUIRE(result == SaveLoadResult::Ok);
	/* Older clients must reject snapshots whose coupling criteria they cannot enforce. */
	for (const std::string field : {"current_order.couple_speed_value1", "current_order.couple_speed_value2", "current_order.couple_speed_unit1", "current_order.couple_speed_unit2", "current_order.couple_speed_comparator1", "current_order.couple_speed_comparator2"}) {
		CHECK(std::search(snapshot->bytes.begin(), snapshot->bytes.end(), field.begin(), field.end()) != snapshot->bytes.end());
	}
	const std::string speed_feature = "couple_speed_filter";
	CHECK(std::search(snapshot->bytes.begin(), snapshot->bytes.end(), speed_feature.begin(), speed_feature.end()) != snapshot->bytes.end());
	const std::array<uint8_t, 8> frames{0, 0x12, 0, 0x34, 0, 0x56, 0, 0x78};
	CHECK(std::search(snapshot->bytes.begin(), snapshot->bytes.end(), frames.begin(), frames.end()) != snapshot->bytes.end());
	const std::array<uint8_t, 4> marker{'C', 'P', 'L', 'M'};
	/* SLXI also mentions CPLM by name; the actual state chunk is the last occurrence. */
	auto chunk = std::find_end(snapshot->bytes.begin(), snapshot->bytes.end(), marker.begin(), marker.end());
	REQUIRE(chunk != snapshot->bytes.end());
	REQUIRE(std::distance(chunk, snapshot->bytes.end()) >= 58);
	auto read32 = [&](size_t offset) {
		return (uint32_t(chunk[offset]) << 24) | (uint32_t(chunk[offset + 1]) << 16) | (uint32_t(chunk[offset + 2]) << 8) | chunk[offset + 3];
	};
	CHECK(read32(4) == 50); // Count and two v4 records, including wait slots and split partners.
	CHECK(read32(8) == 2);
	CHECK(read32(12) == 0x10001);
	CHECK(read32(16) == 0x20002);
	CHECK(read32(20) == VehicleID::Invalid().base());
	CHECK(read32(24) == 123);
	CHECK(chunk[28] == 0);
	CHECK(chunk[29] == 0xFF); CHECK(chunk[30] == 0xFF);
	CHECK(read32(31) == 0x20002);
	CHECK(read32(35) == 0x20002);
	CHECK(read32(39) == VehicleID::Invalid().base());
	CHECK(read32(43) == 0x10001);
	CHECK(chunk[51] == 1);
	CHECK(chunk[52] == 0x12); CHECK(chunk[53] == 0x34);
	CHECK(read32(54) == VehicleID::Invalid().base());
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple slot - network snapshot persists an unclaimed wait with a wide timestamp", "[couple-fair]")
{
	AllocateMap(64, 64);
	AutoRestoreBackup format(_savegame_format, std::string{"none"});
	AutoRestoreBackup cursor(_cursor.sprites, std::vector<CursorSprite>{{0, 0, 0, 0}});
	auto cleanup = scope_guard([]() { ClearCoupleSearchLastFail(); });
	Train *train = Train::CreateAtIndex(VehicleID{0x10001});
	train->engine_type = engine->index;
	SetCoupleSlotWait(train->index, {TraceRestrictSlotID{0x1234}, StationID{0x5678}, 0x100000002ULL});
	auto snapshot = std::make_shared<CoupleSnapshotCapture>();
	const SaveLoadResult result = SaveWithFilter(snapshot, false, SMF_NET_SERVER);
	DeallocateMap();
	REQUIRE(result == SaveLoadResult::Ok);
	const std::array<uint8_t, 4> marker{'C', 'P', 'L', 'M'};
	auto chunk = std::find_end(snapshot->bytes.begin(), snapshot->bytes.end(), marker.begin(), marker.end());
	REQUIRE(std::distance(chunk, snapshot->bytes.end()) >= 47);
	const std::array<uint8_t, 12> header{0, 0, 0, 39, 0, 0, 0, 1, 0, 1, 0, 1};
	const std::array<uint8_t, 12> entry{0x12, 0x34, 0x56, 0x78, 0, 0, 0, 1, 0, 0, 0, 2};
	CHECK(std::equal(header.begin(), header.end(), chunk + 4));
	CHECK(std::equal(entry.begin(), entry.end(), chunk + 35));
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Decouple - cuts preserve legacy dual-head order counts")
{
	Train *front = MakeTrain();
	Train *rear = MakeTrain();
	Train *a = MakeTrain();
	Train *b = MakeTrain();
	front->SetMultiheaded();
	rear->SetMultiheaded();
	rear->ClearEngine();
	front->other_multiheaded_part = rear;
	rear->other_multiheaded_part = front;
	front->SetNext(rear);
	rear->SetNext(a);
	a->SetNext(b);

	const auto cuts = GetDecoupleCuts(front);
	REQUIRE(cuts.size() == 2);
	CHECK(cuts[0].num_keep == 2);
	CHECK(cuts[0].vehicle == a);
	CHECK(cuts[1].num_keep == 3);
	CHECK(cuts[1].vehicle == b);
	CHECK(GetDecoupleVehicleForCount(front, 1) == nullptr);
	for (const DecoupleCut &cut : cuts) CHECK(GetDecoupleVehicleForCount(front, cut.num_keep) == cut.vehicle);
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Decouple - articulated parts stay together and primary may be behind cut")
{
	Train *head = MakeTrain();
	Train *part = MakeTrain();
	Train *engine = MakeTrain();
	head->ClearEngine();
	head->SetWagon();
	part->ClearEngine();
	part->SetArticulatedPart();
	head->SetNext(part);
	part->SetNext(engine);
	for (Train *v : {head, part, engine}) v->SetPrimary(engine);

	const auto cuts = GetDecoupleCuts(engine);
	REQUIRE(cuts.size() == 1);
	CHECK(cuts[0].num_keep == 1);
	CHECK(cuts[0].vehicle == engine);
	CHECK(GetDecoupleVehicleForCount(engine, 1) == engine);
	/* Upstream keeps the whole consist when the requested first part covers
	 * every unit; it must not silently split at the final internal boundary. */
	CHECK(GetDecoupleVehicleForCount(engine, 2) == nullptr);
	CHECK(GetDecoupleVehicleForCount(engine, 127) == nullptr);
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - callback trial restores both consists on success and rejection")
{
	AutoRestoreBackup length_limit(_settings_game.vehicle.max_train_length, uint8_t{8});
	GRFFile grf;
	grf.grf_version = 8;
	engine->grf_prop.grffile = &grf;
	engine->cb36_properties_used = 0;
	SetBit(engine->cb36_properties_used, PROP_TRAIN_USER_DATA);
	CallbackResultSpriteGroup result(0x400);
	DeterministicSpriteGroup group(SpriteGroupID::Invalid());
	group.size = DeterministicSpriteGroupSize::DWord;
	group.var_scope = VarSpriteGroupScope::Self;
	DeterministicSpriteGroupAdjust adjust{};
	adjust.variable = 0x40;
	adjust.and_mask = UINT32_MAX;
	group.adjusts.push_back(adjust);
	group.default_group = &result;
	engine->grf_prop.SetSpriteGroup(CargoGRFFileProps::SG_DEFAULT, &group);

	Train *a = MakeTrain();
	Train *b = MakeTrain();
	Train *c = MakeTrain();
	Train *d = MakeTrain();
	a->SetNext(b);
	c->SetNext(d);
	/* Exercise a primary that is not the physical chain head. */
	a->SetPrimary(b);
	b->SetPrimary(b);
	c->SetPrimary(c);
	d->SetPrimary(c);
	c->couple_claimant = b->index;
	b->couple_target = c->index;
	c->couple_claim_cost = 123;

	for (Train *v : {a, b, c, d}) {
		v->tcache.user_def_data = 0xA5;
		v->grf_cache.position_consist_length = 12345;
		v->grf_cache.cache_valid = 1;
	}
	const NewGRFCache before = a->grf_cache;
	const uint8_t flags_before = a->vcache.cached_veh_flags;
	GameRandomSeedChecker random_checker;
	bool allowed = true;
	SECTION("accepted") {}
	SECTION("attachment rejected") {
		result.result = 0x402;
		allowed = false;
	}

	for (int attempt = 0; attempt < 2; attempt++) {
		CHECK(IsCoupleArrangementValid(b, c) == allowed);
		CHECK(a->Next() == b);
		CHECK(b->Next() == nullptr);
		CHECK(c->Next() == d);
		CHECK(d->Next() == nullptr);
		CHECK(b->First() == a);
		CHECK(d->First() == c);
		CHECK(a->Last() == b);
		CHECK(c->Last() == d);
		CHECK(a->Primary() == b);
		CHECK(d->Primary() == c);
		for (Train *v : {a, b, c, d}) {
			CHECK(v->tcache.user_def_data == 0xA5);
			CHECK(v->grf_cache == before);
			CHECK(v->vcache.cached_veh_flags == flags_before);
		}
		CHECK(c->couple_claimant == b->index);
		CHECK(b->couple_target == c->index);
		CHECK(c->couple_claim_cost == 123);
		CHECK(random_checker.Check());
	}
}

TEST_CASE("Decouple - same-direction exit bits")
{
	Order order;
	order.MakeDecouple();

	CHECK(!order.GetDecoupleFirstSameDirExit());
	CHECK(!order.GetDecoupleSecondSameDirExit());

	order.SetDecoupleFirstSameDirExit(true);
	CHECK(order.GetDecoupleFirstSameDirExit());
	CHECK(!order.GetDecoupleSecondSameDirExit());

	order.SetDecoupleSecondSameDirExit(true);
	CHECK(order.GetDecoupleFirstSameDirExit());
	CHECK(order.GetDecoupleSecondSameDirExit());

	order.SetDecoupleFirstSameDirExit(false);
	CHECK(!order.GetDecoupleFirstSameDirExit());
	CHECK(order.GetDecoupleSecondSameDirExit());

	/* The bits must not collide with the schedule IDs sharing xdata. */
	order.SetDecoupleFirstScheduleID(OrderListID{1234});
	order.SetDecoupleSecondScheduleID(OrderListID{5678});
	CHECK(order.GetDecoupleFirstScheduleID() == OrderListID{1234});
	CHECK(order.GetDecoupleSecondScheduleID() == OrderListID{5678});
	CHECK(order.GetDecoupleSecondSameDirExit());
	order.SetDecoupleFirstSameDirExit(true);
	CHECK(order.GetDecoupleFirstScheduleID() == OrderListID{1234});
	CHECK(order.GetDecoupleSecondScheduleID() == OrderListID{5678});
}

TEST_CASE("Decouple - independent timing options preserve schedule IDs and exit flags")
{
	Order order;
	order.MakeDecouple();
	CHECK_FALSE(order.GetDecoupleKeepLateness(true));
	CHECK_FALSE(order.GetDecoupleKeepLateness(false));
	order.SetDecoupleFirstScheduleID(OrderListID{1234});
	order.SetDecoupleSecondScheduleID(OrderListID{5678});
	order.SetDecoupleFirstSameDirExit(true);
	order.SetDecoupleSecondSameDirExit(true);
	order.SetDecoupleKeepLateness(true, true);
	CHECK(order.GetDecoupleKeepLateness(true));
	CHECK_FALSE(order.GetDecoupleKeepLateness(false));
	order.SetDecoupleKeepLateness(false, true);
	order.SetDecoupleKeepLateness(true, false);
	Order copy(order);
	CHECK_FALSE(copy.GetDecoupleKeepLateness(true));
	CHECK(copy.GetDecoupleKeepLateness(false));
	CHECK(copy.GetDecoupleFirstSameDirExit());
	CHECK(copy.GetDecoupleSecondSameDirExit());
	CHECK(copy.GetDecoupleFirstScheduleID() == OrderListID{1234});
	CHECK(copy.GetDecoupleSecondScheduleID() == OrderListID{5678});
	copy.SetDecoupleFirstScheduleID(OrderListID{4321});
	CHECK(copy.GetDecoupleKeepLateness(false));
	CHECK_FALSE(order.GetDecoupleKeepLateness(true));
}

TEST_CASE("Decouple - procedural orders do not keep timetable incomplete")
{
	Order decouple;
	decouple.MakeDecouple();
	CHECK(decouple.HasNoTimetableTimes());
	CHECK(decouple.IsCompletelyTimetabled());
	Order wait;
	wait.MakeWaitCouple();
	CHECK(wait.HasNoTimetableTimes());
	CHECK(wait.IsCompletelyTimetabled());
}

TEST_CASE("Coupling wait - station target is explicit and old orders still wait in place")
{
	Order wait;
	wait.MakeWaitCouple();
	CHECK_FALSE(wait.HasWaitCoupleStation());
	CHECK(wait.GetWaitCoupleStation() == StationID::Invalid());
	wait.SetWaitCoupleStation(StationID{123});
	CHECK(wait.HasWaitCoupleStation());
	CHECK(wait.GetWaitCoupleStation() == StationID{123});
	CHECK(wait.ShouldStopAtStation(StationID::Invalid(), StationID{123}, false));
	CHECK_FALSE(wait.ShouldStopAtStation(StationID::Invalid(), StationID{124}, false));
	wait.SetWaitCoupleStation(StationID::Invalid());
	CHECK_FALSE(wait.HasWaitCoupleStation());
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Train - restore driving cab without overriding shunting policy")
{
	Backup<TrainFlipReversingAllowed> setting(_settings_game.difficulty.train_flip_reverse_allowed, TrainFlipReversingAllowed::All, FILE_LINE);
	Train *engine = MakeTrain();
	Train *wagon = MakeTrain();
	wagon->ClearEngine();
	engine->SetNext(wagon);
	engine->vehicle_flags.Set(VehicleFlag::DrivingBackwards);
	wagon->vehicle_flags.Set(VehicleFlag::DrivingBackwards);
	engine->tcache.cached_tflags |= TCF_NO_DRIVING_CAB;
	GameRandomSeedChecker random_checker;
	CHECK(engine->NeedsCabFlip());
	_settings_game.difficulty.train_flip_reverse_allowed = TrainFlipReversingAllowed::None;
	CHECK_FALSE(engine->NeedsCabFlip());
	_settings_game.difficulty.train_flip_reverse_allowed = TrainFlipReversingAllowed::EndOfLineOnly;
	CHECK_FALSE(engine->NeedsCabFlip());
	_settings_game.difficulty.train_flip_reverse_allowed = TrainFlipReversingAllowed::All;
	engine->current_order.MakeDummy();
	engine->current_order.MakeGoToCouple();
	CHECK_FALSE(engine->NeedsCabFlip());
	engine->current_order.MakeDummy();
	wagon->track = TRACK_BIT_WORMHOLE;
	CHECK_FALSE(engine->NeedsCabFlip());
	wagon->track = TRACK_BIT_X;
	CHECK(engine->NeedsCabFlip());
	CHECK(random_checker.Check());
	setting.Restore();
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - allow only an adjacent engine overhang")
{
	AllocateMap(64, 64);
	Train *front = MakeTrain();
	Train *rear = MakeTrain();
	front->SetNext(rear);
	front->tile = TileXY(10, 10);
	rear->tile = TileXY(11, 10);
	front->last_station_visited = StationID{7};
	MakeRailNormal(front->tile, OWNER_NONE, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailStation(rear->tile, OWNER_NONE, StationID{7}, Axis::X, 0, RAILTYPE_RAIL);
	CHECK_FALSE(TrainFitStation(front));
	CHECK(GetTrainCouplingStation(front) == StationID{7});
	Train *articulated = MakeTrain();
	articulated->ClearEngine();
	articulated->SetArticulatedPart();
	front->SetNext(nullptr);
	front->SetNext(articulated);
	articulated->SetNext(rear);
	articulated->tile = front->tile;
	CHECK(GetTrainCouplingStation(front) == StationID{7});
	articulated->SetWagon();
	articulated->ClearArticulatedPart();
	CHECK(GetTrainCouplingStation(front) == StationID::Invalid());
	articulated->ClearWagon();
	articulated->SetArticulatedPart();

	front->last_station_visited = StationID{8};
	CHECK(GetTrainCouplingStation(front) == StationID::Invalid());
	front->last_station_visited = StationID{7};
	front->tile = TileXY(9, 10);
	MakeRailNormal(front->tile, OWNER_NONE, TRACK_BIT_X, RAILTYPE_RAIL);
	CHECK(GetTrainCouplingStation(front) == StationID::Invalid());
	DeallocateMap();
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - an adjacent signallable lane can hold the overhanging engine", "[diagonal-station]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	Train *front = MakeTrain();
	Train *rear = MakeTrain();
	front->SetNext(rear);
	const RailPlatformPosition lead{TileXY(10, 10), TRACKDIR_LOWER_E};
	const RailPlatformPosition platform = lead.Next();
	front->tile = lead.tile;
	front->track = TrackToTrackBits(lead.GetTrack());
	rear->tile = platform.tile;
	rear->track = TrackToTrackBits(platform.GetTrack());
	front->last_station_visited = StationID{7};
	MakeRailStation(platform.tile, OWNER_NONE, StationID{7}, Axis::X, 0, RAILTYPE_RAIL);
	SetDiagonalRailStationTracks(platform.tile, rear->track, rear->track);
	MakeRailNormal(lead.tile, OWNER_NONE, TRACK_BIT_HORZ, RAILTYPE_RAIL);
	CHECK(GetTrainCouplingStation(front) == StationID{7});
	MakeRailStation(lead.tile, OWNER_NONE, StationID{8}, Axis::X, 0, RAILTYPE_RAIL);
	SetDiagonalRailStationTracks(lead.tile, TRACK_BIT_HORZ, TRACK_BIT_UPPER);
	CHECK(GetTrainCouplingStation(front) == StationID{7});
	rear->track ^= TRACK_BIT_HORZ;
	SetDiagonalRailStationTracks(platform.tile, TRACK_BIT_HORZ, rear->track);
	CHECK(GetTrainCouplingStation(front) == StationID::Invalid());
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Schedule - finishing any schedule returns to the primary list")
{
	Train *v = MakeTrain();
	auto make_list = []() {
		OrderList *list = OrderList::Create();
		list->SetCompany(CompanyID{0});
		list->InitializePlayerCreated();
		for (int i = 0; i < 3; ++i) { Order order; order.MakeDummy(); list->InsertOrderAt(std::move(order), i); }
		return list;
	};
	OrderList *root = make_list();
	OrderList *parent = make_list();
	OrderList *child = make_list();
	v->orders = child;
	child->AssignVehicle(v);
	v->primary_order = root->index;
	v->primary_order_index = 2;
	v->execute_schedule_stack.push_back(parent->index.base() | (1U << 16));
	SECTION("ordinary return") {}
	SECTION("stale frames from older nested semantics are ignored") {
		OrderList *completed = make_list();
		v->execute_schedule_stack.push_back(completed->index.base() | (3U << 16));
	}
	v->ReturnFromExecuteSchedule();
	CHECK(v->orders == root);
	CHECK(v->cur_real_order_index == 2);
	CHECK(v->primary_order == root->index);
	CHECK(v->primary_order_index == INVALID_VEH_ORDER_ID);
	CHECK_FALSE(v->IsExecutingSchedule());
	CHECK(v->execute_schedule_stack.empty());
	_vehicle_pool.CleanPool();
	_orderlist_pool.CleanPool();
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - a nested detour preserves its caller's claim")
{
	AllocateMap(64, 64);
	Train *moving = MakeTrain();
	Train *waiting = MakeTrain();
	OrderList *root = OrderList::Create();
	OrderList *parent = OrderList::Create();
	OrderList *child = OrderList::Create();
	for (OrderList *list : {root, parent, child}) list->SetCompany(CompanyID{0});
	Order checkpoint;
	checkpoint.MakeGoToStation(StationID{0});
	parent->GetOrderVector().push_back(std::move(checkpoint));
	Order couple;
	couple.MakeGoToCouple();
	couple.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	couple.SetCoupleCheckPoint(StationID{0});
	parent->GetOrderVector().push_back(std::move(couple));
	parent->RecalculateDerivedCounters();
	moving->orders = child;
	child->AssignVehicle(moving);
	moving->primary_order = root->index;
	moving->primary_order_index = 0;
	moving->execute_schedule_stack.push_back(parent->index.base() | (1U << 16));
	moving->couple_target = waiting->index;
	waiting->couple_claimant = moving->index;
	waiting->current_order.MakeWaitCouple();
	waiting->tile = TileXY(1, 1);
	MakeRailStation(waiting->tile, OWNER_NONE, StationID{0}, Axis::X, 0, RAILTYPE_RAIL);
	CHECK(GetCoupleClaimant(waiting) == moving);
	moving->execute_schedule_stack.clear();
	CHECK(GetCoupleClaimant(waiting) == nullptr);
	_vehicle_pool.CleanPool();
	_orderlist_pool.CleanPool();
	DeallocateMap();
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - station inspection preserves hashes and claims")
{
	AllocateMap(64, 64);
	Train *front = MakeTrain();
	Train *part = MakeTrain();
	Train *rear = MakeTrain();
	part->ClearEngine();
	part->SetArticulatedPart();
	front->SetNext(part);
	part->SetNext(rear);
	front->tile = part->tile = TileXY(10, 10);
	rear->tile = TileXY(11, 10);
	front->last_station_visited = StationID{7};
	MakeRailNormal(front->tile, OWNER_NONE, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailStation(rear->tile, OWNER_NONE, StationID{7}, Axis::X, 0, RAILTYPE_RAIL);
	for (Train *v : {front, part, rear}) v->UpdatePosition();
	front->couple_target = rear->index;
	rear->couple_claimant = front->index;
	const auto flags = front->flags;
	GameRandomSeedChecker random_checker;
	for (int attempt = 0; attempt < 2; ++attempt) {
		CHECK(GetTrainCouplingStation(part) == StationID{7});
		for (const Train *v : {front, part, rear}) CHECK(ValidateVehicleTileHash(v));
		CHECK(front->couple_target == rear->index);
		CHECK(rear->couple_claimant == front->index);
		CHECK(front->flags == flags);
		CHECK(random_checker.Check());
	}
	DeallocateMap();
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Vehicle tile hash - carried trains stay off the track until unloaded")
{
	AllocateMap(64, 64);
	Train *carrier = MakeTrain();
	Train *carried = MakeTrain();
	carrier->tile = carried->tile = TileXY(10, 10);
	carrier->UpdatePosition();
	carried->UpdatePosition();
	REQUIRE(ValidateVehicleTileHash(carrier));
	REQUIRE(ValidateVehicleTileHash(carried));

	/* Boarding deliberately removes each part from the physical track index. */
	carried->rv_transport_flags |= Vehicle::RV_TRANSPORT_CARRIED;
	CHECK_FALSE(ValidateVehicleTileHash(carried));
	UpdateVehicleTileHash(carried, true);
	CHECK(ValidateVehicleTileHash(carried));
	CHECK(ValidateVehicleTileHash(carrier));
	CHECK(GetFirstVehicleOnTile(carrier->tile, VehicleType::Train) == carrier);

	/* Sprite/position refreshes while on board must not create a phantom train. */
	carried->tile = TileXY(12, 12);
	carried->UpdatePosition();
	CHECK(carried->hash_tile_current == INVALID_TILE);
	CHECK(GetFirstVehicleOnTile(carried->tile, VehicleType::Train) == nullptr);
	CHECK(ValidateVehicleTileHash(carried));
	CHECK(ValidateVehicleTileHash(carrier));

	/* Putting it down restores its occupancy, even on the carrier's tile. */
	carried->tile = carrier->tile;
	carried->rv_transport_flags &= ~Vehicle::RV_TRANSPORT_CARRIED;
	CHECK_FALSE(ValidateVehicleTileHash(carried));
	carried->UpdatePosition();
	CHECK(carried->hash_tile_current == carried->tile);
	/* Tile hash lists are sorted by ascending VehicleID, so the earlier carrier stays first. */
	CHECK(GetFirstVehicleOnTile(carried->tile, VehicleType::Train) == carrier);
	CHECK(carrier->HashTileNext() == carried);
	CHECK(ValidateVehicleTileHash(carried));
	CHECK(ValidateVehicleTileHash(carrier));
	_vehicle_pool.CleanPool();
	DeallocateMap();
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Vehicle tile hash - ascending VehicleID order independent of insertion order")
{
	AllocateMap(64, 64);
	TileIndex tile = TileXY(10, 10);
	Train *a = MakeTrain();
	Train *b = MakeTrain();
	Train *c = MakeTrain();
	REQUIRE(a->index < b->index);
	REQUIRE(b->index < c->index);

	REQUIRE(GetFirstVehicleOnTile(tile, VehicleType::Train) == nullptr);
	/* Insert in reverse ID order. */
	for (Train *v : {c, b, a}) {
		v->tile = tile;
		UpdateVehicleTileHash(v, false);
	}
	CHECK(GetFirstVehicleOnTile(tile, VehicleType::Train) == a);
	CHECK(a->HashTileNext() == b);
	CHECK(b->HashTileNext() == c);
	CHECK(c->HashTileNext() == nullptr);
	for (Train *v : {a, b, c}) CHECK(ValidateVehicleTileHash(v));
	uint64_t digest = ComputeVehicleTileHashOrderDigest();

	/* Remove and reinsert in forward ID order: the resulting order and digest must match. */
	for (Train *v : {a, b, c}) UpdateVehicleTileHash(v, true);
	CHECK(GetFirstVehicleOnTile(tile, VehicleType::Train) == nullptr);
	for (Train *v : {a, b, c}) {
		v->tile = tile;
		UpdateVehicleTileHash(v, false);
	}
	CHECK(GetFirstVehicleOnTile(tile, VehicleType::Train) == a);
	CHECK(a->HashTileNext() == b);
	CHECK(b->HashTileNext() == c);
	CHECK(c->HashTileNext() == nullptr);
	for (Train *v : {a, b, c}) CHECK(ValidateVehicleTileHash(v));
	CHECK(ComputeVehicleTileHashOrderDigest() == digest);

	_vehicle_pool.CleanPool();
	DeallocateMap();
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Vehicle tile hash - loading repairs stale carried state on a following part")
{
	AllocateMap(64, 64);
	Train *front = MakeTrain();
	Train *part = MakeTrain();
	front->SetNext(part);
	front->tile = part->tile = TileXY(10, 10);
	front->UpdatePosition();
	/* A following part was skipped by the initial hash rebuild because its
	 * saved carried flag disagreed with the primary's ordinary state. */
	part->rv_transport_flags |= Vehicle::RV_TRANSPORT_CARRIED;
	part->vehstatus.Set(VehState::Hidden);
	REQUIRE(ValidateVehicleTileHash(part));
	RVTransportValidateAfterLoad();
	CHECK((part->rv_transport_flags & Vehicle::RV_TRANSPORT_CARRIED) == 0);
	CHECK_FALSE(part->vehstatus.Test(VehState::Hidden));
	CHECK(part->hash_tile_current == part->tile);
	CHECK(ValidateVehicleTileHash(part));
	CHECK(ValidateVehicleTileHash(front));
	_vehicle_pool.CleanPool();
	DeallocateMap();
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - maximum speed filters apply to selection and existing claims")
{
	AllocateMap(64, 64);
	auto map_cleanup = scope_guard([]() { DeallocateMap(); });
	Train *moving = MakeTrain();
	Train *waiting = MakeTrain();
	moving->current_order.MakeGoToCouple();
	moving->current_order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	waiting->current_order.MakeWaitCouple();
	moving->vcache.cached_max_speed = GENERATE(100, 120, 140);
	waiting->vcache.cached_max_speed = 120;
	/* A stationary target and a shunting approach must still compare capabilities. */
	moving->cur_speed = 32;
	waiting->cur_speed = 0;
	moving->current_order.SetCoupleRejectSlower(GENERATE(false, true));
	moving->current_order.SetCoupleRejectFaster(GENERATE(false, true));
	const bool slower = moving->current_order.GetCoupleRejectSlower() && moving->vcache.cached_max_speed < 120;
	const bool faster = moving->current_order.GetCoupleRejectFaster() && moving->vcache.cached_max_speed > 120;
	const auto expected = slower ? CoupleCandidateResult::Slower : (faster ? CoupleCandidateResult::Faster : CoupleCandidateResult::Platform);
	waiting->tile = TileXY(1, 1);
	MakeRailNormal(waiting->tile, OWNER_NONE, TRACK_BIT_X, RAILTYPE_RAIL);
	GameRandomSeedChecker random_checker;
	/* Both routing selection and physical contact use the same speed check. */
	CHECK(GetCoupleCandidateResult(moving, moving->current_order, waiting, waiting->tile, true) == expected);
	CHECK(GetCoupleCandidateResult(moving, moving->current_order, waiting, waiting->tile, false) == expected);
	MakeRailStation(waiting->tile, OWNER_NONE, StationID{0}, Axis::X, 0, RAILTYPE_RAIL);
	moving->couple_target = waiting->index;
	waiting->couple_claimant = moving->index;
	waiting->couple_claim_cost = 42;
	CHECK(GetCoupleClaimant(waiting) == ((slower || faster) ? nullptr : moving));
	/* Inspecting invalid claims must not mutate simulation state from GUI scope. */
	CHECK(moving->couple_target == waiting->index);
	CHECK(waiting->couple_claimant == moving->index);
	CHECK(waiting->couple_claim_cost == 42);
	CHECK(random_checker.Check());
}

TEST_CASE("Couple - speed filters survive copying independently of other order flags")
{
	Order order;
	order.MakeGoToCouple();
	CHECK_FALSE(order.GetCoupleRejectSlower());
	CHECK_FALSE(order.GetCoupleRejectFaster());
	order.SetCoupleUseWaitingSchedule(true);
	order.SetCoupleLoad(ODC_IS_EMPTY);
	order.SetCoupleRejectSlower(true);
	order.SetCoupleRejectFaster(true);
	Order copy(order);
	CHECK(copy.GetCoupleRejectSlower());
	CHECK(copy.GetCoupleRejectFaster());
	copy.SetCoupleRejectSlower(false);
	CHECK_FALSE(copy.GetCoupleRejectSlower());
	CHECK(copy.GetCoupleRejectFaster());
	CHECK(copy.GetCoupleUseWaitingSchedule());
	CHECK(copy.GetCoupleLoad() == ODC_IS_EMPTY);
	CHECK(order.GetCoupleRejectSlower());
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - speed filtering uses the order carrier of each consist")
{
	AllocateMap(64, 64);
	auto map_cleanup = scope_guard([]() { DeallocateMap(); });
	Train *moving_front = MakeTrain();
	Train *moving = MakeTrain();
	Train *waiting_front = MakeTrain();
	Train *waiting = MakeTrain();
	moving_front->SetNext(moving);
	waiting_front->SetNext(waiting);
	moving_front->SetPrimary(moving);
	moving->SetPrimary(moving);
	waiting_front->SetPrimary(waiting);
	waiting->SetPrimary(waiting);
	moving->current_order.MakeGoToCouple();
	moving->current_order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	moving->current_order.SetCoupleRejectSlower(true);
	waiting->current_order.MakeWaitCouple();
	moving->vcache.cached_max_speed = 100;
	waiting->vcache.cached_max_speed = 120;
	/* Deliberately distinct values expose accidentally inspecting a wagon's cache. */
	moving_front->vcache.cached_max_speed = 200;
	waiting_front->vcache.cached_max_speed = 50;
	CHECK(GetCoupleCandidateResult(moving_front, moving->current_order, waiting_front, TileXY(1, 1), false) == CoupleCandidateResult::Slower);
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - custom speed comparisons filter candidates and claims")
{
	AllocateMap(64, 64);
	auto map_cleanup = scope_guard([]() { DeallocateMap(); });
	Train *moving = MakeTrain();
	Train *waiting = MakeTrain();
	moving->current_order.MakeGoToCouple();
	moving->current_order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	const uint row = GENERATE(0, 1);
	const uint8_t comparator = GENERATE(1, 2, 3, 4, 5, 6);
	const uint16_t speed = GENERATE(79, 80, 81);
	moving->current_order.SetCoupleSpeedComparator(row, comparator);
	moving->current_order.SetCoupleSpeedValue(row, 80);
	waiting->current_order.MakeWaitCouple();
	waiting->vcache.cached_max_speed = speed;
	waiting->cur_speed = 0;
	const bool accepted = comparator == 1 ? speed == 80 : comparator == 2 ? speed != 80 : comparator == 3 ? speed < 80 : comparator == 4 ? speed <= 80 : comparator == 5 ? speed > 80 : speed >= 80;
	waiting->tile = TileXY(1, 1);
	MakeRailNormal(waiting->tile, OWNER_NONE, TRACK_BIT_X, RAILTYPE_RAIL);
	GameRandomSeedChecker random_checker;
	const auto expected = accepted ? CoupleCandidateResult::Platform : CoupleCandidateResult::SpeedRange;
	CHECK(GetCoupleCandidateResult(moving, moving->current_order, waiting, waiting->tile, true) == expected);
	CHECK(GetCoupleCandidateResult(moving, moving->current_order, waiting, waiting->tile, false) == expected);
	MakeRailStation(waiting->tile, OWNER_NONE, StationID{0}, Axis::X, 0, RAILTYPE_RAIL);
	moving->couple_target = waiting->index;
	waiting->couple_claimant = moving->index;
	CHECK(GetCoupleClaimant(waiting) == (accepted ? moving : nullptr));
	CHECK(moving->couple_target == waiting->index);
	CHECK(waiting->couple_claimant == moving->index);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - waiting traction and approaching speed limits both apply")
{
	AllocateMap(64, 64);
	auto map_cleanup = scope_guard([]() { DeallocateMap(); });
	Train *moving = MakeTrain();
	Train *waiting = MakeTrain();
	waiting->tile = TileXY(1, 1);
	MakeRailNormal(waiting->tile, OWNER_NONE, TRACK_BIT_X, RAILTYPE_RAIL);
	waiting->current_order.MakeWaitCouple();
	waiting->current_order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	CHECK(waiting->current_order.GetWaitCoupleTraction() == 0);
	const uint8_t traction = GENERATE(0, 1, 2, 3);
	const auto engine_class = GENERATE(EngineClass::Steam, EngineClass::Diesel, EngineClass::Electric);
	this->engine->VehInfo<RailVehicleInfo>().engclass = engine_class;
	waiting->current_order.SetWaitCoupleTraction(traction);
	const Order copied_wait = waiting->current_order;
	CHECK(copied_wait.GetWaitCoupleTraction() == traction);
	Order approach;
	approach.MakeGoToCouple();
	approach.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	approach.SetCoupleSpeedComparator(0, 6); // >= 80
	approach.SetCoupleSpeedValue(0, 80);
	waiting->vcache.cached_max_speed = GENERATE(79, 80);
	const bool matching = traction == 0 || traction == to_underlying(engine_class) + 1;
	const auto expected = !matching ? CoupleCandidateResult::Traction :
			waiting->vcache.cached_max_speed < 80 ? CoupleCandidateResult::SpeedRange : CoupleCandidateResult::Platform;
	CHECK(GetCoupleCandidateResult(moving, approach, waiting, waiting->tile, false) == expected);
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - both custom speed boundaries must match and disabled rows do not filter")
{
	AllocateMap(64, 64);
	auto map_cleanup = scope_guard([]() { DeallocateMap(); });
	Train *moving = MakeTrain();
	Train *waiting = MakeTrain();
	waiting->tile = TileXY(1, 1);
	MakeRailNormal(waiting->tile, OWNER_NONE, TRACK_BIT_X, RAILTYPE_RAIL);
	waiting->current_order.MakeWaitCouple();
	Order order;
	order.MakeGoToCouple();
	order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	CHECK(order.GetCoupleSpeedComparator(0) == 0);
	CHECK(order.GetCoupleSpeedComparator(1) == 0);
	order.SetCoupleSpeedComparator(0, 6); // >= 80
	order.SetCoupleSpeedValue(0, 80);
	order.SetCoupleSpeedComparator(1, 4); // <= 120
	order.SetCoupleSpeedValue(1, 120);
	waiting->vcache.cached_max_speed = GENERATE(0, 79, 80, 100, 120, 121, 65535);
	bool accepted = waiting->vcache.cached_max_speed >= 80 && waiting->vcache.cached_max_speed <= 120;
	CHECK(GetCoupleCandidateResult(moving, order, waiting, waiting->tile, false) == (accepted ? CoupleCandidateResult::Platform : CoupleCandidateResult::SpeedRange));
	Order copy(order);
	CHECK(copy.GetCoupleSpeedValue(0) == 80);
	CHECK(copy.GetCoupleSpeedValue(1) == 120);
	copy.SetCoupleSpeedComparator(0, 0);
	copy.SetCoupleSpeedComparator(1, 0);
	CHECK(GetCoupleCandidateResult(moving, copy, waiting, waiting->tile, false) == CoupleCandidateResult::Platform);
	CHECK(order.GetCoupleSpeedComparator(0) == 6);
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - persisted speed units ignore client locale and match displayed speeds")
{
	AllocateMap(64, 64);
	auto map_cleanup = scope_guard([]() { DeallocateMap(); });
	AutoRestoreBackup units(_settings_game.locale.units_velocity, static_cast<uint8_t>(GENERATE(0, 1, 2, 3, 4)));
	AutoRestoreBackup new_units(_settings_newgame.locale.units_velocity, _settings_game.locale.units_velocity);
	Train *moving = MakeTrain();
	Train *waiting = MakeTrain();
	waiting->tile = TileXY(1, 1);
	MakeRailNormal(waiting->tile, OWNER_NONE, TRACK_BIT_X, RAILTYPE_RAIL);
	waiting->current_order.MakeWaitCouple();
	waiting->vcache.cached_max_speed = 120;
	Order order;
	order.MakeGoToCouple();
	order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	order.SetCoupleSpeedComparator(0, 1);
	for (auto [unit, value] : {std::pair{0, 75}, std::pair{1, 120}, std::pair{2, 33}, std::pair{3, 4}, std::pair{4, 65}, std::pair{5, 2}}) {
		order.SetCoupleSpeedUnit(0, unit);
		order.SetCoupleSpeedValue(0, value);
		CHECK(ConvertKmhishSpeedToIntegerDisplaySpeed(120, static_cast<uint8_t>(unit)) == value);
		CHECK(GetCoupleCandidateResult(moving, order, waiting, waiting->tile, false) == CoupleCandidateResult::Platform);
		CHECK(ConvertVelocityUnitValue(value, unit, unit) == value);
		order.SetCoupleSpeedValue(0, value + 1);
		CHECK(GetCoupleCandidateResult(moving, order, waiting, waiting->tile, false) == CoupleCandidateResult::SpeedRange);
	}
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - checkpoint speed preference is soft and preserves existing claims")
{
	AutoRestoreBackup length_limit(_settings_game.vehicle.max_train_length, uint8_t{8});
	AllocateMap(64, 64);
	auto map_cleanup = scope_guard([] { DeallocateMap(); });
	Train *moving = MakeTrain();
	Train *slow = MakeTrain();
	Train *matching = MakeTrain();
	for (Train *train : {moving, slow, matching}) train->SetFrontEngine();
	moving->tile = TileXY(10, 10);
	moving->vcache.cached_max_speed = matching->vcache.cached_max_speed = 120;
	slow->vcache.cached_max_speed = 80;
	moving->current_order.MakeGoToCouple();
	moving->current_order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	for (Train *train : {slow, matching}) {
		train->current_order.MakeWaitCouple();
		train->tile = TileXY(11, 10);
		MakeRailStation(train->tile, OWNER_NONE, StationID{0}, Axis::X, 0, RAILTYPE_RAIL);
	}
	CHECK(GetCoupleSpeedPreferencePenalty(moving, matching) == 0);
	CHECK(GetCoupleSpeedPreferencePenalty(moving, slow) == 10);
	GameRandomSeedChecker random_checker;
	CHECK(FindBestCoupleCheckpointTarget(moving, moving->current_order) == matching);
	/* Prefer the matching train across a moderate detour which outweighed the old score. */
	matching->tile = TileXY(19, 10);
	MakeRailStation(matching->tile, OWNER_NONE, StationID{0}, Axis::X, 0, RAILTYPE_RAIL);
	CHECK(FindBestCoupleCheckpointTarget(moving, moving->current_order) == matching);
	/* A small extra distance previously outweighed speed fit. Only an enabled
	 * criterion widens that soft preference; it never makes a partner illegal. */
	matching->tile = TileXY(22, 10);
	MakeRailStation(matching->tile, OWNER_NONE, StationID{0}, Axis::X, 0, RAILTYPE_RAIL);
	CHECK(FindBestCoupleCheckpointTarget(moving, moving->current_order) == slow);
	Order speed_criteria(moving->current_order);
	speed_criteria.SetCoupleSpeedBoundMode(1, CoupleSpeedBoundMode::Manual);
	speed_criteria.SetCoupleSpeedValue(1, UINT16_MAX);
	CHECK(GetCoupleSpeedPreferencePenalty(moving, slow, &speed_criteria) == 13);
	CHECK(FindBestCoupleCheckpointTarget(moving, speed_criteria) == matching);
	CHECK(GetCoupleSpeedPreferencePenalty(moving, slow) == 10);
	CHECK(moving->current_order.GetCoupleSpeedBoundMode(1) == CoupleSpeedBoundMode::Disabled);
	matching->vcache.cached_max_speed = UINT16_MAX;
	CHECK(GetCoupleSpeedPreferencePenalty(moving, matching) <= 24); // Large gaps cannot impose an unbounded detour.
	CHECK(GetCoupleSpeedPreferencePenalty(moving, matching, &speed_criteria) <= 30);
	matching->vcache.cached_max_speed = 120;
	matching->current_order.MakeDummy();
	CHECK(FindBestCoupleCheckpointTarget(moving, moving->current_order) == slow);
	matching->current_order.MakeWaitCouple();
	matching->tile = TileXY(40, 10);
	MakeRailStation(matching->tile, OWNER_NONE, StationID{0}, Axis::X, 0, RAILTYPE_RAIL);
	CHECK(FindBestCoupleCheckpointTarget(moving, moving->current_order) == slow); // A large detour must not force a match.
	CHECK(FindBestCoupleCheckpointTarget(moving, speed_criteria) == slow);
	moving->couple_target = slow->index;
	slow->couple_claimant = moving->index;
	CHECK(GetCoupleClaimant(slow) == moving);
	CHECK(moving->couple_target == slow->index);
	CHECK(random_checker.Check());
}


class CouplePowerFixture : public TrainDecoupleFixture {
protected:
	AutoRestoreBackup<CompanyID> company_backup{_current_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<uint8_t> length_limit{_settings_game.vehicle.max_train_length, uint8_t{8}};
	AutoRestoreBackup<bool> turns_backup{_settings_game.pf.forbid_90_deg, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<RailTypes> rail_direct{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->compatible_railtypes, RailTypes{RAILTYPE_RAIL}};
	AutoRestoreBackup<RailTypes> rail_power{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->powered_railtypes, RailTypes{RAILTYPE_RAIL}};
	AutoRestoreBackup<RailTypes> rail_compatibility{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->indirect_compatible_railtypes, RailTypes{RAILTYPE_RAIL}};
	Train *low;
	Train *strong;
	Train *waiting;
	Station *station;
	CouplePowerFixture()
	{
		REQUIRE(Company::GetNumItems() == 0);
		REQUIRE(Station::GetNumItems() == 0);
		ResetVehicleHash();
		AllocateMap(64, 64);
		_current_company = Company::Create()->index;
		for (uint x = 5; x <= 30; x++) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		for (uint x = 5; x < 20; x++) {
			MakeRailNormal(TileXY(x, 8), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
			MakeRailNormal(TileXY(x, 12), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		}
		MakeRailNormal(TileXY(20, 8), _current_company, TRACK_BIT_RIGHT, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20, 9), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20, 10), _current_company, TRACK_BIT_X | TRACK_BIT_LEFT | TRACK_BIT_LOWER, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20, 11), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20, 12), _current_company, TRACK_BIT_UPPER, RAILTYPE_RAIL);
		station = Station::Create(TileXY(25, 10));
		station->owner = _current_company;
		station->facilities = {StationFacility::Train};
		station->train_station = TileArea(station->xy, 1, 1);
		station->rect.BeforeAddTile(station->xy, StationRect::ADD_FORCE);
		MakeRailStation(station->xy, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
		low = MakeTrain(); strong = MakeTrain(); waiting = MakeTrain();
		Place(low, 8, 8); Place(strong, 12, 12); Place(waiting, 25);
		for (Train *train : {low, strong, waiting}) {
			train->SetFrontEngine();
			train->owner = _current_company;
			train->track = TRACK_BIT_X;
			train->direction = Direction::SW;
			train->compatible_railtypes.Set(RAILTYPE_RAIL);
			train->railtypes.Set(RAILTYPE_RAIL);
			train->vcache.cached_max_speed = 120;
			train->gcache.cached_total_length = VEHICLE_LENGTH;
			train->current_order.MakeGoToCouple();
			train->current_order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
			train->current_order.SetCoupleSpeedBoundMode(1, CoupleSpeedBoundMode::Manual);
			train->current_order.SetCoupleSpeedValue(1, UINT16_MAX);
		}
		low->gcache.cached_power = 1000;
		strong->gcache.cached_power = 2000;
		waiting->gcache.cached_power = 0;
		waiting->current_order.MakeWaitCouple();
		waiting->last_station_visited = station->index;
	}
	~CouplePowerFixture()
	{
		_vehicle_pool.CleanPool();
		ResetVehicleHash();
		_orderlist_pool.CleanPool();
		_station_pool.CleanPool();
		_company_pool.CleanPool();
		ClearOrderDestinationRefcountMap();
		DeallocateMap();
	}
	void Place(Train *train, uint x, uint y = 10)
	{
		train->tile = TileXY(x, y);
		train->x_pos = x * TILE_SIZE + 8;
		train->y_pos = y * TILE_SIZE + 8;
		train->z_pos = 0;
		UpdateVehicleTileHash(train, false);
	}
};

TEST_CASE_METHOD(CouplePowerFixture, "Couple slot - first eligible wait wins, without stealing or booking a route", "[couple-fair]")
{
	AutoRestoreBackup ticks(_scaled_tick_counter, uint64_t{1000});
	auto cleanup = scope_guard([]() {
		ClearCoupleSearchLastFail();
		_tracerestrictslot_pool.CleanPool();
	});
	auto *slot = TraceRestrictSlot::Create(_current_company, VehicleType::Train);
	slot->max_occupancy = 1;
	for (auto *train : {low, strong}) {
		train->current_order.SetCoupleSpeedBoundMode(1, CoupleSpeedBoundMode::Disabled);
		train->current_order.SetCoupleSlot(slot->index);
	}
	REQUIRE(low->index < strong->index);
	SetCoupleSlotWait(strong->index, {slot->index, StationID::Invalid(), 100});
	SetCoupleSlotWait(low->index, {slot->index, StationID::Invalid(), 700});
	CHECK(FindBestCoupleCheckpointTarget(low, low->current_order) == nullptr);
	REQUIRE(slot->Occupy(waiting));
	Train *expected = strong;
	SECTION("higher ID arrived first, even when farther away") {
		Place(strong, 6, 12);
	}
	SECTION("equal time uses the nearer route") {
		SetCoupleSlotWait(low->index, {slot->index, StationID::Invalid(), 100});
	}
	SECTION("equal time and route use the lower ID") {
		Place(strong, 8, 12);
		SetCoupleSlotWait(low->index, {slot->index, StationID::Invalid(), 100});
		expected = low;
	}
	SECTION("cannot use a disconnected locomotive") {
		MakeRailNormal(TileXY(12, 15), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		Place(strong, 12, 15);
		expected = low;
	}
	SECTION("a stopped competitor is ineligible") {
		strong->vehstatus.Set(VehState::Stopped);
		expected = low;
	}
	SECTION("a cancelled wait cannot win by its old timestamp") {
		CancelTrainCoupleCheckpoint(strong);
		REQUIRE(GetCoupleSlotWait(strong->index) == nullptr);
		expected = low;
	}
	SECTION("an edited order can no longer take the old slot") {
		auto *other = TraceRestrictSlot::Create(_current_company, VehicleType::Train);
		strong->current_order.SetCoupleSlot(other->index);
		expected = low;
	}
	SECTION("a live claimant keeps its partner") {
		waiting->couple_claimant = low->index;
		low->couple_target = waiting->index;
		strong->couple_target = waiting->index;
		ClaimCoupleTarget(strong, waiting, 0);
		CHECK(GetCoupleClaimant(waiting) == low);
		CHECK(low->couple_target == waiting->index);
		return;
	}
	SECTION("a speed-filtered order retains explicit power priority") {
		for (Train *train : {low, strong}) {
			train->current_order.SetCoupleSpeedBoundMode(1, CoupleSpeedBoundMode::Manual);
			train->current_order.SetCoupleSpeedValue(1, UINT16_MAX);
		}
		SetCoupleSlotWait(low->index, {slot->index, StationID::Invalid(), 10});
	}
	GameRandomSeedChecker random_checker;
	low->couple_target = waiting->index;
	ClaimCoupleTarget(low, waiting, 0);
	CHECK(GetCoupleClaimant(waiting) == expected);
	CHECK(expected->couple_target == waiting->index);
	CHECK(GetCoupleSlotWait(expected->index) == nullptr);
	CHECK(slot->IsOccupant(waiting->index));
	CHECK(random_checker.Check());
	for (Train *train : {low, strong, waiting}) {
		CHECK(ValidateVehicleTileHash(train));
		if (IsPlainRailTile(train->tile)) CHECK(GetRailReservationTrackBits(train->tile) == TRACK_BIT_NONE);
	}
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple queue - neither order's restrictions can be outbid by age", "[couple-queue-rules]")
{
	AutoRestoreBackup ticks(_scaled_tick_counter, uint64_t{1000});
	auto cleanup = scope_guard([]() {
		ClearCoupleSearchLastFail();
		_tracerestrictslot_pool.CleanPool();
	});
	auto *slot = TraceRestrictSlot::Create(_current_company, VehicleType::Train);
	slot->max_occupancy = 1;
	REQUIRE(slot->Occupy(waiting));
	for (Train *train : {strong, low}) {
		train->current_order.SetCoupleSpeedBoundMode(1, CoupleSpeedBoundMode::Disabled);
		train->current_order.SetCoupleSlot(slot->index);
		SetCoupleSlotWait(train->index, {slot->index, StationID::Invalid(), train == strong ? 100u : 700u});
	}
	const auto &approach = strong->current_order;
	Order &hold = waiting->current_order;
	CoupleCandidateResult rejected = CoupleCandidateResult::Valid;
	SECTION("go to couple requires the specified station") {
		strong->current_order.SetCoupleStation(StationID{62});
		rejected = CoupleCandidateResult::Station;
	}
	SECTION("go to couple requires a specific service") {
		strong->current_order.SetCoupleServiceNumber("X42");
		rejected = CoupleCandidateResult::ServiceNumber;
	}
	SECTION("go to couple requires a full train") {
		strong->current_order.SetCoupleLoad(ODC_IS_FULL);
		rejected = CoupleCandidateResult::Load;
	}
	SECTION("go to couple requires the correct number of units") {
		strong->current_order.SetNumCouple(2);
		rejected = CoupleCandidateResult::UnitCount;
	}
	SECTION("the older and stronger bidder fails an enabled speed bound") {
		for (Train *train : {low, strong}) {
			train->current_order.SetCoupleSpeedBoundMode(1, CoupleSpeedBoundMode::Manual);
			train->current_order.SetCoupleSpeedValue(1, train == low ? UINT16_MAX : 1);
		}
		rejected = CoupleCandidateResult::SpeedRange;
	}
	SECTION("wait for couple accepts only its original split partner") {
		hold.SetRequiresSplitPartner(true);
		waiting->split_partner = low->index;
		low->split_partner = waiting->index;
		rejected = CoupleCandidateResult::WaitSplitPartner;
	}
	SECTION("wait for couple requires membership in the partner slot") {
		auto *partner = TraceRestrictSlot::Create(_current_company, VehicleType::Train);
		partner->max_occupancy = 1;
		REQUIRE(partner->Occupy(low));
		hold.SetWaitCouplePartnerSlot(partner->index);
		rejected = CoupleCandidateResult::WaitPartnerSlot;
	}
	SECTION("wait for couple limits power even without speed priority") {
		hold.SetWaitCouplePowerMode(WaitCouplePowerMode::Less);
		hold.SetWaitCouplePowerValue(1500);
		rejected = CoupleCandidateResult::WaitPartnerPower;
	}
	SECTION("no eligible bidder must leave the consist unclaimed") {
		hold.SetWaitCoupleCompanyMask(1U << (MAX_COMPANIES - 1));
		for (Train *train : {low, strong}) {
			CHECK(FindBestCoupleCheckpointTarget(train, train->current_order) == nullptr);
			CHECK(GetCoupleSlotWait(train->index) != nullptr);
		}
		CHECK(GetCoupleClaimant(waiting) == nullptr);
		CHECK(slot->IsOccupant(waiting->index));
		return;
	}
	REQUIRE(rejected != CoupleCandidateResult::Valid);
	REQUIRE(GetCoupleCandidateResult(strong, approach, waiting, waiting->tile, false) == rejected);
	CHECK(FindBestCoupleCheckpointTarget(strong, approach) == nullptr);
	REQUIRE(FindBestCoupleCheckpointTarget(low, low->current_order) == waiting);
	low->couple_target = waiting->index;
	ClaimCoupleTarget(low, waiting, 0);
	CHECK(GetCoupleClaimant(waiting) == low);
	CHECK(strong->couple_target == VehicleID::Invalid());
	REQUIRE(GetCoupleSlotWait(strong->index) != nullptr);
	CHECK(GetCoupleSlotWait(strong->index)->since == 100);
	CHECK(slot->IsOccupant(waiting->index));
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple slot - waiting starts at a ready checkpoint and survives empty retries", "[couple-fair]")
{
	AutoRestoreBackup ticks(_scaled_tick_counter, uint64_t{600});
	auto cleanup = scope_guard([]() {
		ClearCoupleSearchLastFail();
		_tracerestrictslot_pool.CleanPool();
	});
	auto *slot = TraceRestrictSlot::Create(_current_company, VehicleType::Train);
	Order point;
	point.MakeGoToStation(station->index);
	Order couple(strong->current_order);
	couple.SetCoupleSlot(slot->index);
	couple.SetCoupleCheckPoint(station->index);
	strong->orders = OrderList::Create(Order(point), strong);
	strong->orders->InsertOrderAt(std::move(couple), 1);
	strong->primary_order = strong->orders->index;
	strong->current_order = point;
	strong->cur_real_order_index = strong->cur_implicit_order_index = 0;
	strong->current_order_time = 535;
	strong->flags.Set(VehicleRailFlag::CoupleCheckReversePending);
	/* Without a proven hold at the occupied tile, do not claim seniority. */
	REQUIRE(TrainShouldWaitForCoupleAtCheckpoint(strong, nullptr, station->index));
	REQUIRE_FALSE(strong->flags.Test(VehicleRailFlag::CoupleCheckReservationReleased));
	CHECK(GetCoupleSlotWait(strong->index) == nullptr);
	REQUIRE(TryReserveRailTrack(strong->tile, TRACK_X));
	REQUIRE(TrainShouldWaitForCoupleAtCheckpoint(strong, nullptr, station->index));
	REQUIRE(strong->flags.Test(VehicleRailFlag::CoupleCheckReservationReleased));
	CHECK(HasReservedTracks(strong->tile, TRACK_BIT_X));
	REQUIRE(GetCoupleSlotWait(strong->index) != nullptr);
	CHECK(GetCoupleSlotWait(strong->index)->since == 600);
	_scaled_tick_counter += 2000;
	CHECK(TrainShouldWaitForCoupleAtCheckpoint(strong, nullptr, station->index));
	CHECK(GetCoupleSlotWait(strong->index)->since == 600);
	CHECK(slot->occupants.empty());
	CancelTrainCoupleCheckpoint(strong);
	CHECK_FALSE(HasCoupleSlotWaits());
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple power - ready stronger same-speed locomotive wins before claim")
{
	SECTION("stronger locomotive is nearer") {}
	SECTION("stronger locomotive is farther") { Place(strong, 6, 12); }
	GameRandomSeedChecker random_checker;
	Train *contact = nullptr;
	uint32_t cost = 0;
	REQUIRE(YapfTrainCoupleTrack(strong, true, &contact, &cost, nullptr, waiting) != INVALID_TRACK);
	REQUIRE(contact == waiting);
	low->couple_target = waiting->index;
	ClaimCoupleTarget(low, waiting, 0);
	CHECK(GetCoupleClaimant(waiting) == strong);
	CHECK(strong->couple_target == waiting->index);
	CHECK(strong->current_order.IsType(OT_GOTO_COUPLE));
	CHECK(strong->cur_speed == 0);
	if (IsValidTile(strong->tile)) CHECK(GetRailReservationTrackBits(strong->tile) == TRACK_BIT_NONE);
	CHECK(random_checker.Check());
	for (Train *train : {low, strong, waiting}) CHECK(ValidateVehicleTileHash(train));
}


TEST_CASE_METHOD(CouplePowerFixture, "Couple power - nonmatching speeds have only a bounded soft power preference")
{
	/* Catch2 generators must precede SECTION traversal to enumerate both callers
	 * independently; placing one after the sections can reuse an invalid tracker. */
	const bool strong_calls = GENERATE(false, true);
	waiting->vcache.cached_max_speed = 100;
	Train *expected = low;
	bool same_cost = false;
	SECTION("a much stronger but farther locomotive does not steal the target") {
		Place(strong, 6, 12);
		strong->gcache.cached_power = UINT32_MAX;
	}
	SECTION("slower wagons slightly prefer lower power at equal route cost") {
		same_cost = true;
		Place(strong, 8, 12);
	}
	SECTION("a farther lower-powered locomotive must not force a detour") {
		Place(low, 6, 8);
		Place(strong, 8, 12);
		expected = strong;
	}
	SECTION("faster wagons retain the existing soft higher-power preference") {
		waiting->vcache.cached_max_speed = 140;
		same_cost = true;
		Place(strong, 8, 12);
		expected = strong;
	}
	Train *end = nullptr;
	uint32_t low_cost = 0, strong_cost = 0;
	REQUIRE(YapfTrainCoupleTrack(low, true, &end, &low_cost, nullptr, waiting) != INVALID_TRACK);
	REQUIRE(YapfTrainCoupleTrack(strong, true, &end, &strong_cost, nullptr, waiting) != INVALID_TRACK);
	if (same_cost) REQUIRE(low_cost == strong_cost);
	else if (expected == low) REQUIRE(strong_cost >= low_cost + YAPF_TILE_LENGTH);
	else REQUIRE(low_cost >= strong_cost + YAPF_TILE_LENGTH);
	GameRandomSeedChecker random_checker;
	/* Start with the powerful caller as well: it must yield to the nearer
	 * same-gap alternative, rather than only keeping an existing nearer claim. */
	Train *caller = strong_calls ? strong : low;
	caller->couple_target = waiting->index;
	ClaimCoupleTarget(caller, waiting, caller == strong ? strong_cost : low_cost);
	CHECK(GetCoupleClaimant(waiting) == expected);
	CHECK(expected->couple_target == waiting->index);
	CHECK(random_checker.Check());
	for (Train *train : {low, strong, waiting}) {
		CHECK(ValidateVehicleTileHash(train));
		CHECK(GetRailReservationTrackBits(train->tile) == TRACK_BIT_NONE);
	}
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple - maximum speed checking never requires exact speed or preferred power")
{
	waiting->vcache.cached_max_speed = 160;
	low->vcache.cached_max_speed = 170;
	low->gcache.cached_power = 1;
	for (Train *t : {low, strong}) t->current_order.SetCoupleSpeedBoundMode(1, CoupleSpeedBoundMode::OwnMax);
	SECTION("matching locomotive is not ready") { strong->vehstatus.Set(VehState::Stopped); }
	SECTION("matching locomotive is unreachable") {
		Place(strong, 12, 15);
		MakeRailNormal(strong->tile, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	}
	SECTION("powerful competitor has a worse speed fit") {
		strong->vcache.cached_max_speed = 300;
		strong->gcache.cached_power = UINT32_MAX;
	}
	SECTION("large legal speed difference is still a valid fallback") {
		waiting->vcache.cached_max_speed = 60;
		strong->vehstatus.Set(VehState::Stopped);
	}
	REQUIRE(GetCoupleCandidateResult(low, low->current_order, waiting, waiting->tile, false) == CoupleCandidateResult::Valid);
	Train *end = nullptr;
	uint32_t cost = 0;
	REQUIRE(YapfTrainCoupleTrack(low, true, &end, &cost, nullptr, waiting) != INVALID_TRACK);
	REQUIRE(end == waiting);
	GameRandomSeedChecker random_checker;
	low->couple_target = waiting->index;
	ClaimCoupleTarget(low, waiting, cost);
	CHECK(GetCoupleClaimant(waiting) == low);
	CHECK(low->couple_target == waiting->index);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple power - unsuitable stronger locomotives never block normal claims")
{
	SECTION("query budget exhausted") {
		AutoRestoreBackup limit(_settings_game.pf.yapf.max_search_nodes, uint32_t{1});
		MakeRailNormal(TileXY(16, 12), _current_company, TRACK_BIT_X | TRACK_BIT_UPPER, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(16, 11), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
		low->couple_target = waiting->index;
		ClaimCoupleTarget(low, waiting, 0);
		CHECK(GetCoupleClaimant(waiting) == low);
	}
	SECTION("fleet query budget exhausted") {
		for (uint i = 0; i < 16; i++) {
			Train *other = MakeTrain();
			Place(other, 10+i, 15);
			MakeRailNormal(other->tile, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
			other->SetFrontEngine();
			other->owner = _current_company;
			other->track = TRACK_BIT_X;
			other->direction = Direction::SW;
			other->compatible_railtypes.Set(RAILTYPE_RAIL);
			other->railtypes.Set(RAILTYPE_RAIL);
			other->vcache.cached_max_speed = 120;
			other->gcache.cached_power = 5000;
			other->current_order = strong->current_order;
		}
		low->couple_target = waiting->index;
		ClaimCoupleTarget(low, waiting, 0);
		CHECK(GetCoupleClaimant(waiting) == low);
	}
	SECTION("disconnected track") {
		MakeRailNormal(TileXY(12, 15), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		Place(strong, 12, 15);
	}
	SECTION("virtual locomotive") { strong->SetVirtual(); UpdateVehicleTileHash(strong, false); }
	SECTION("carried locomotive") { strong->rv_transport_flags |= Vehicle::RV_TRANSPORT_CARRIED; UpdateVehicleTileHash(strong, false); }
	SECTION("invalid position") { UpdateVehicleTileHash(strong, true); strong->tile = INVALID_TILE; }
	SECTION("no rail types") { strong->railtypes = {}; }
	SECTION("manually stopped") { strong->vehstatus.Set(VehState::Stopped); }
	SECTION("crashed") { strong->vehstatus.Set(VehState::Crashed); }
	SECTION("breakdown") { strong->flags.Set(VehicleRailFlag::ConsistBreakdown); }
	SECTION("reversal incomplete") { strong->reverse_distance = 16; }
	SECTION("still moving") { strong->cur_speed = 10; }
	SECTION("no power") { strong->gcache.cached_power = 0; }
	SECTION("different maximum speed") { strong->vcache.cached_max_speed = 121; }
	SECTION("order filters reject this partner") { strong->current_order.SetCoupleRejectFaster(true); waiting->vcache.cached_max_speed = 80; }
	SECTION("still loading") { strong->current_order.MakeLoading(false); }
	GameRandomSeedChecker random_checker;
	low->couple_target = waiting->index;
	ClaimCoupleTarget(low, waiting, 0);
	CHECK(GetCoupleClaimant(waiting) == low);
	CHECK(strong->couple_target == VehicleID::Invalid());
	if (IsValidTile(strong->tile)) CHECK(GetRailReservationTrackBits(strong->tile) == TRACK_BIT_NONE);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple - waiting company restricts and revalidates existing claims")
{
	low->couple_target = waiting->index;
	waiting->couple_claimant = low->index;
	REQUIRE(GetCoupleClaimant(waiting) == low);
	const uint8_t company = low->owner.base() + 1;
	waiting->current_order.SetWaitCoupleCompany(company == 1 ? 2 : 1);
	CHECK(GetCoupleCandidateResult(low, low->current_order, waiting, waiting->tile, false) == CoupleCandidateResult::WaitingCompany);
	CHECK(GetCoupleClaimant(waiting) == nullptr);
	waiting->current_order.SetWaitCoupleCompany(company);
	CHECK(GetCoupleClaimant(waiting) == low);
	waiting->current_order.SetWaitCoupleCompany(0);
	CHECK(GetCoupleClaimant(waiting) == low);
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple power - protect valid claims in both directions")
{
	SECTION("do not steal a weaker locomotive's active claim") {
		low->couple_target = waiting->index;
		waiting->couple_claimant = low->index;
		REQUIRE(GetCoupleClaimant(waiting) == low);
		strong->couple_target = waiting->index;
		ClaimCoupleTarget(strong, waiting, 100);
		CHECK(GetCoupleClaimant(waiting) == low);
		CHECK(low->couple_target == waiting->index);
	}
	SECTION("do not reassign a stronger locomotive with another valid partner") {
		Train *other = MakeTrain();
		Place(other, 25, 12);
		MakeRailStation(other->tile, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
		other->SetFrontEngine();
		other->track = TRACK_BIT_X;
		other->owner = _current_company;
		other->current_order.MakeWaitCouple();
		other->last_station_visited = station->index;
		strong->couple_target = other->index;
		other->couple_claimant = strong->index;
		REQUIRE(GetCoupleClaimant(other) == strong);
		low->couple_target = waiting->index;
		ClaimCoupleTarget(low, waiting, 0);
		CHECK(GetCoupleClaimant(waiting) == low);
		CHECK(GetCoupleClaimant(other) == strong);
		CHECK(strong->couple_target == other->index);
	}
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple power - equal power uses route cost then stable vehicle ID")
{
	strong->gcache.cached_power = low->gcache.cached_power;
	SECTION("closer route wins") {
		low->couple_target = waiting->index;
		ClaimCoupleTarget(low, waiting, 0);
		CHECK(GetCoupleClaimant(waiting) == strong);
	}
	SECTION("equal route costs prefer lower ID regardless of first caller") {
		Place(strong, 8, 12);
		Train *contact = nullptr;
		uint32_t low_cost = 0, strong_cost = 0;
		REQUIRE(YapfTrainCoupleTrack(low, true, &contact, &low_cost, nullptr, waiting) != INVALID_TRACK);
		REQUIRE(YapfTrainCoupleTrack(strong, true, &contact, &strong_cost, nullptr, waiting) != INVALID_TRACK);
		REQUIRE(low_cost == strong_cost);
		REQUIRE(low->index < strong->index);
		strong->couple_target = waiting->index;
		ClaimCoupleTarget(strong, waiting, strong_cost);
		CHECK(GetCoupleClaimant(waiting) == low);
	}
}


TEST_CASE_METHOD(CouplePowerFixture, "Couple power - checkpoint contenders must be ready and keep their active order")
{
	const bool ready = GENERATE(false, true);
	Station *checkpoint = Station::Create(strong->tile);
	checkpoint->owner = _current_company;
	checkpoint->facilities = {StationFacility::Train};
	checkpoint->train_station = TileArea(checkpoint->xy, 1, 1);
	checkpoint->rect.BeforeAddTile(checkpoint->xy, StationRect::ADD_FORCE);
	MakeRailStation(checkpoint->xy, _current_company, checkpoint->index, Axis::X, 0, RAILTYPE_RAIL);
	Order point;
	point.MakeGoToStation(checkpoint->index);
	Order couple(strong->current_order);
	couple.SetCoupleCheckPoint(checkpoint->index);
	strong->orders = OrderList::Create(Order(point), strong);
	strong->orders->InsertOrderAt(std::move(couple), 1);
	strong->primary_order = strong->orders->index;
	strong->current_order = point;
	strong->cur_real_order_index = strong->cur_implicit_order_index = 0;
	strong->flags.Set(VehicleRailFlag::CoupleCheckReservationReleased, ready);
	const auto before_flags = strong->flags;
	GameRandomSeedChecker random_checker;
	CHECK(IsWaitingAtCoupleCheckpoint(strong) == ready);
	low->couple_target = waiting->index;
	ClaimCoupleTarget(low, waiting, 0);
	CHECK(GetCoupleClaimant(waiting) == (ready ? strong : low));
	CHECK(strong->current_order.IsType(OT_GOTO_STATION));
	CHECK(strong->current_order.GetDestination() == checkpoint->index);
	CHECK(strong->cur_real_order_index == 0);
	CHECK(strong->cur_implicit_order_index == 0);
	CHECK(strong->flags == before_flags);
	CHECK(strong->execute_schedule_stack.empty());
	CHECK(random_checker.Check());
	for (uint x = 5; x <= 30; x++) {
		CHECK(GetRailReservationTrackBits(TileXY(x, 10)) == TRACK_BIT_NONE);
		CHECK(GetRailReservationTrackBits(TileXY(x, 12)) == TRACK_BIT_NONE);
	}
}


TEST_CASE_METHOD(CouplePowerFixture, "Couple power - an arriving checkpoint caller still considers a ready stronger locomotive")
{
	Station *checkpoint = Station::Create(low->tile);
	checkpoint->owner = _current_company;
	checkpoint->facilities = {StationFacility::Train};
	checkpoint->train_station = TileArea(checkpoint->xy, 1, 1);
	checkpoint->rect.BeforeAddTile(checkpoint->xy, StationRect::ADD_FORCE);
	MakeRailStation(checkpoint->xy, _current_company, checkpoint->index, Axis::X, 0, RAILTYPE_RAIL);
	Order point;
	point.MakeGoToStation(checkpoint->index);
	Order couple(low->current_order);
	couple.SetCoupleCheckPoint(checkpoint->index);
	low->orders = OrderList::Create(Order(point), low);
	low->orders->InsertOrderAt(std::move(couple), 1);
	low->primary_order = low->orders->index;
	low->current_order = point;
	low->cur_speed = 50;
	low->couple_target = waiting->index;
	REQUIRE(!low->flags.Test(VehicleRailFlag::CoupleCheckReservationReleased));
	ClaimCoupleTarget(low, waiting, 0);
	CHECK(GetCoupleClaimant(waiting) == strong);
	CHECK(low->current_order.IsType(OT_GOTO_STATION));
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple power - a completed reverse checkpoint remains eligible after index advance")
{
	Order point;
	point.MakeGoToStation(station->index);
	Order couple(strong->current_order);
	couple.SetCoupleCheckPoint(station->index);
	strong->orders = OrderList::Create(Order(point), strong);
	strong->orders->InsertOrderAt(Order(point), 1);
	strong->orders->InsertOrderAt(std::move(couple), 2);
	strong->primary_order = strong->orders->index;
	strong->cur_real_order_index = strong->cur_implicit_order_index = 1;
	strong->current_order = point;
	strong->flags.Set({VehicleRailFlag::CoupleCheckReversePending, VehicleRailFlag::CoupleCheckReservationReleased});
	strong->reverse_distance = GENERATE(0, 16);
	CHECK(IsWaitingAtCoupleCheckpoint(strong) == (strong->reverse_distance == 0));
	low->couple_target = waiting->index;
	ClaimCoupleTarget(low, waiting, 0);
	CHECK(GetCoupleClaimant(waiting) == (strong->reverse_distance == 0 ? strong : low));
	CHECK_FALSE(IsWaitingAtCoupleCheckpoint(strong));
	CHECK(strong->cur_real_order_index == 1);
	CHECK(strong->cur_implicit_order_index == 1);
	CHECK(strong->current_order.IsType(OT_GOTO_STATION));
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple power - disabled speed checks keep ordinary claims")
{
	SECTION("caller disabled") { low->current_order.SetCoupleSpeedBoundMode(1, CoupleSpeedBoundMode::Disabled); }
	SECTION("competitor disabled") { strong->current_order.SetCoupleSpeedBoundMode(1, CoupleSpeedBoundMode::Disabled); }
	GameRandomSeedChecker random_checker;
	low->couple_target = waiting->index;
	ClaimCoupleTarget(low, waiting, 0);
	CHECK(GetCoupleClaimant(waiting) == low);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple power - speed fit always precedes higher power")
{
	waiting->vcache.cached_max_speed = 80;
	low->vcache.cached_max_speed = 80;
	Train *caller = strong;
	Train *expected = low;
	SECTION("fast powerful caller yields to matching locomotive") { }
	SECTION("matching caller keeps priority") { caller = low; }
	SECTION("closer speed beats more power") { low->vcache.cached_max_speed = 90; }
	SECTION("equal gap favours not overspeeding") {
		waiting->vcache.cached_max_speed = 100;
	}
	SECTION("matching locomotive manually stopped") { low->vehstatus.Set(VehState::Stopped); expected = strong; }
	SECTION("matching locomotive unreachable") {
		Place(low, 8, 15);
		MakeRailNormal(low->tile, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		expected = strong;
	}
	SECTION("matching locomotive rejects target") {
		low->current_order.SetCoupleSpeedValue(1, 1);
		expected = strong;
	}
	SECTION("existing fast claim remains exclusive") {
		strong->couple_target = waiting->index;
		waiting->couple_claimant = strong->index;
		caller = low;
		expected = strong;
	}
	GameRandomSeedChecker random_checker;
	caller->couple_target = waiting->index;
	ClaimCoupleTarget(caller, waiting, 0);
	CHECK(GetCoupleClaimant(waiting) == expected);
	CHECK(expected->couple_target == waiting->index);
	CHECK(random_checker.Check());
	for (Train *train : {low, strong, waiting}) {
		CHECK(ValidateVehicleTileHash(train));
		CHECK(GetRailReservationTrackBits(train->tile) == TRACK_BIT_NONE);
	}
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple power - either speed bound enables priority")
{
	const auto mode = GENERATE(CoupleSpeedBoundMode::OwnMax, CoupleSpeedBoundMode::Manual);
	const uint row = GENERATE(0u, 1u);
	for (Train *train : {low, strong}) {
		train->current_order.SetCoupleSpeedBoundMode(0, CoupleSpeedBoundMode::Disabled);
		train->current_order.SetCoupleSpeedBoundMode(1, CoupleSpeedBoundMode::Disabled);
		train->current_order.SetCoupleSpeedBoundMode(row, mode);
		train->current_order.SetCoupleSpeedValue(row, row == 0 ? 0 : UINT16_MAX);
	}
	low->couple_target = waiting->index;
	ClaimCoupleTarget(low, waiting, 0);
	CHECK(GetCoupleClaimant(waiting) == strong);
}

// Existing regressions deliberately exercise their saved 25% configuration.
static constexpr uint32_t TEST_YIELD_CONFIG = 25u << 16;
class AutomaticYieldFixture : public TrainDecoupleFixture {
protected:
	AutoRestoreBackup<bool> automatic_yield_setting{_settings_game.vehicle.automatic_yield, true};
	AutoRestoreBackup<int8_t> diagnostic_level{_debug_levels[size_t(DebugLevelID::yapf)], std::getenv("PXP_YIELD_TEST_DEBUG") ? int8_t{7} : _debug_levels[size_t(DebugLevelID::yapf)]};
	AutoRestoreBackup<CompanyID> company_backup{_current_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<uint8_t> length_limit{_settings_game.vehicle.max_train_length, uint8_t{8}};
	AutoRestoreBackup<RailTypes> rail_direct{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->compatible_railtypes, RailTypes{RAILTYPE_RAIL}};
	AutoRestoreBackup<RailTypes> rail_power{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->powered_railtypes, RailTypes{RAILTYPE_RAIL}};
	AutoRestoreBackup<RailTypes> rail_indirect{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->indirect_compatible_railtypes, RailTypes{RAILTYPE_RAIL}};
	Train *slow, *medium, *fast;
	TraceRestrictSlot *membership;
	AutomaticYieldFixture(uint map_width = 64)
	{
		REQUIRE(Company::GetNumItems() == 0);
		REQUIRE(TraceRestrictSlot::GetNumItems() == 0);
		REQUIRE(_tracerestrictprogram_mapping.empty());
		ResetVehicleHash();
		AllocateMap(map_width, 64);
		_current_company = Company::Create()->index;
		membership = TraceRestrictSlot::Create(_current_company);
		membership->name = "Test yielding area";
		membership->max_occupancy = 16;
		for (uint x = 1; x <= 40; ++x) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		/* Model the next native PBS block beyond the area Clear at 27.
		 * A released occupant must clear that block, not just the PXP marker. */
		SB(_m[TileXY(33,10)].m5,6,2,to_underlying(RailTileType::Signals));
		SetPresentSignals(TileXY(33,10),SignalAlongTrackdir(TRACKDIR_X_SW));
		SetSignalType(TileXY(33,10),TRACK_X,SignalType::Path);
		for (uint x = 8; x <= 20; ++x) MakeRailNormal(TileXY(x, 12), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(8, 10), _current_company, TRACK_BIT_X | TRACK_BIT_RIGHT, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(8, 11), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(8, 12), _current_company, TRACK_BIT_LEFT, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20, 12), _current_company, TRACK_BIT_UPPER, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20, 11), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20, 10), _current_company, TRACK_BIT_X | TRACK_BIT_LOWER, RAILTYPE_RAIL);
		slow = MakeActor(7, 10, 100);
		medium = MakeActor(5, 10, 160);
		fast = MakeActor(4, 10, 200);
		Marker(3, 10, AutoYieldRole::Approach);
		Marker(10, 10, AutoYieldRole::Main);
		Marker(10, 12, AutoYieldRole::Siding);
		Marker(18, 12, AutoYieldRole::Exit);
		Marker(27, 10, AutoYieldRole::Clear);
	}
	~AutomaticYieldFixture()
	{
		ClearTraceRestrictMapping();
		_tracerestrictprogram_pool.CleanPool();
		_tracerestrictslot_pool.CleanPool();
		_vehicle_pool.CleanPool();
		ResetVehicleHash();
		_station_pool.CleanPool();
		_company_pool.CleanPool();
		DeallocateMap();
		/* A test can stop ticking mid-journey while a buried reservation is still
		 * held; later tests assert a clean reservation state. */
		_underground_reservations = UndergroundReservations{};
	}
	Train *MakeActor(uint x, uint y, uint16_t speed)
	{
		Train *v = MakeTrain();
		v->SetFrontEngine(); v->owner = _current_company;
		v->track = TRACK_BIT_X; v->direction = Direction::SW;
		v->compatible_railtypes.Set(RAILTYPE_RAIL); v->railtypes.Set(RAILTYPE_RAIL);
		v->gcache.cached_total_length = VEHICLE_LENGTH; v->vcache.cached_max_speed = speed;
		Place(v, x, y);
		return v;
	}
	void Place(Train *v, uint x, uint y)
	{
		v->tile = TileXY(x,y); v->x_pos = x * TILE_SIZE + 8; v->y_pos = y * TILE_SIZE + 8; v->z_pos = 0;
		UpdateVehicleTileHash(v, false);
	}
	TraceRestrictProgram *Marker(uint x, uint y, AutoYieldRole role, uint16_t area = INVALID_TRACE_RESTRICT_SLOT_ID.base(), uint32_t config = TEST_YIELD_CONFIG)
	{
		TileIndex tile = TileXY(x,y);
		MakeRailNormal(tile, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		SB(_m[tile].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(tile, SignalAlongTrackdir(TRACKDIR_X_SW));
		SetSignalType(tile, TRACK_X, SignalType::Path);
		auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(tile, TRACK_X), true);
		/* Replacing a previously marked tile clears its flag but preserves the existing program mapping. */
		TraceRestrictSetIsSignalRestrictedBit(tile);
		TraceRestrictInstructionItem item{0}; item.SetType(role == AutoYieldRole::Clear ? TRIT_AUTO_YIELD_CLEAR : TRIT_AUTO_YIELD_AREA);
		item.SetValue(area == INVALID_TRACE_RESTRICT_SLOT_ID.base() ? membership->index.base() : area);
		if (role != AutoYieldRole::Clear) item.SetAuxField(to_underlying(role));
		program->items = {item.AsProgramItem()};
		if (role != AutoYieldRole::Clear) program->items.emplace_back(config);
		REQUIRE(program->Validate().Succeeded());
		InvalidateAutoYieldAreas();
		UpdateAutoYieldAreas();
		return program;
	}
	TraceRestrictSlot *Resource(uint32_t ref)
	{
		if (ref == AUTO_YIELD_DETECTION_REF) return membership;
		for (TraceRestrictSlot *slot : TraceRestrictSlot::Iterate()) if (slot->automatic_yield_area == membership->index.base() + 1 && slot->automatic_yield_signal == ref && !slot->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets)) return slot;
		return nullptr;
	}
	TraceRestrictProgramResult Execute(Train *v, uint x, uint y, TraceRestrictProgramInputSlotPermissions permissions = TRPISP_NONE)
	{
		TraceRestrictProgramInput input(TileXY(x,y), TRACKDIR_X_SW, nullptr, nullptr);
		input.permitted_slot_operations = permissions;
		TraceRestrictProgramResult out;
		const auto *program = GetExistingTraceRestrictProgram(input.tile, TRACK_X);
		REQUIRE(program != nullptr);
		program->Execute(v, input, out);
		return out;
	}
	void Register(Train *v) { Execute(v, 3, 10, TRPISP_PBS_RES_END_ACQUIRE); Execute(v, 3, 10, TRPISP_RELEASE_FRONT); }
	/** Selection tests need a genuinely distant moving express: the old four
	 * tile gap now correctly fails the independent turnover-risk check. */
	void DistantExpress(Train *v, uint x = 2, uint entry_row = 10)
	{
		_settings_game.pf.forbid_90_deg = true;
		for (uint i = 2; i < 60; i++) {
			MakeRailNormal(TileXY(i,22),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
			MakeRailNormal(TileXY(i,4),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		}
		for (uint y = 5; y < 22; y++) MakeRailNormal(TileXY(60,y),_current_company,y==entry_row?TRACK_BIT_X|TRACK_BIT_Y:TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(60,22),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(60,4),_current_company,TRACK_BIT_RIGHT,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(1,4),_current_company,TRACK_BIT_LOWER,RAILTYPE_RAIL);
		for (uint y = 5; y < entry_row; y++) MakeRailNormal(TileXY(1,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(1,entry_row),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
		Place(v,x+23,22);
	}
	void BackSignal(uint x, SignalType type)
	{
		TileIndex tile = TileXY(x, 12);
		MakeRailNormal(tile, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		SB(_m[tile].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(tile, SignalAlongTrackdir(TRACKDIR_X_NE));
		SetSignalType(tile, TRACK_X, type);
	}
	void UpperSiding(bool exit_only)
	{
		MakeRailNormal(TileXY(8,10), _current_company, TRACK_BIT_X | TRACK_BIT_RIGHT | TRACK_BIT_UPPER, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(8,9), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(8,8), _current_company, TRACK_BIT_LOWER, RAILTYPE_RAIL);
		for (uint x = 9; x < 20; x++) MakeRailNormal(TileXY(x,8), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20,8), _current_company, TRACK_BIT_RIGHT, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20,9), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20,10), _current_company, TRACK_BIT_X | TRACK_BIT_LOWER | TRACK_BIT_LEFT, RAILTYPE_RAIL);
		if (!exit_only) Marker(10,8,AutoYieldRole::Siding);
		Marker(18,8,AutoYieldRole::Exit);
	}
	void UseExitOnly()
	{
		auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(10,12), TRACK_X), false);
		program->items.clear();
		MakeRailNormal(TileXY(10,12), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		InvalidateAutoYieldAreas();
		UpdateAutoYieldAreas();
	}
};

#include "early_rail_route.inc"

TEST_CASE_METHOD(AutomaticYieldFixture, "PBS - a detached turnback beyond an empty destination platform", "[pbs-platform-stub]")
{
	const auto at = [](uint x) { return TileXY(x, 24); };
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	for (uint x = 11; x <= 29; ++x) MakeRailNormal(at(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	Station *station = Station::Create(at(15));
	station->owner = _current_company;
	station->facilities = {StationFacility::Train};
	station->train_station = TileArea(at(15), 6, 1);
	for (uint x = 15; x <= 20; ++x) {
		station->rect.BeforeAddTile(at(x), StationRect::ADD_FORCE);
		MakeRailStation(at(x), _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	}
	Waypoint *waypoint = Waypoint::Create(at(28));
	waypoint->owner = _current_company;
	MakeRailWaypoint(at(28), _current_company, waypoint->index, Axis::X, 0, RAILTYPE_RAIL);
	auto signal = [&](uint x, Trackdir td, SignalState state) {
		SB(_m[at(x)].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(at(x), SignalAlongTrackdir(td));
		SetSignalType(at(x), TRACK_X, SignalType::Path);
		SetSignalStateByTrackdir(at(x), td, state);
	};
	signal(21, TRACKDIR_X_SW, SignalState::Green);
	signal(27, TRACKDIR_X_NE, SignalState::Red);
	Place(slow, 11, 24);
	slow->current_order.MakeGoToStation(station->index);
	slow->dest_tile = station->xy;
	slow->cur_speed = 0;
	slow->flags.Set(VehicleRailFlag::Stuck);
	slow->gcache.cached_weight = 100;
	slow->tcache.cached_deceleration = slow->tcache.cached_uncapped_decel = 4;
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	REQUIRE(TryReserveRailTrack(at(11), TRACK_X));
	for (uint x = 21; x <= 29; ++x) REQUIRE(TryReserveRailTrack(at(x), TRACK_X));
	REQUIRE_FALSE(IsWaitingPositionFree(slow, at(20), TRACKDIR_X_SW, false));

	bool recover = false;
	SECTION("the platform can be booked without reserving its abandoned continuation") { recover = true; }
	SECTION("a tail still occupies the turnout side") { Place(medium, 24, 24); }
	SECTION("a live endpoint still names the buffer stop") {
		medium->lookahead = std::make_unique<TrainReservationLookAhead>();
		medium->lookahead->reservation_end_tile = at(29);
		medium->lookahead->reservation_end_trackdir = TRACKDIR_X_SW;
	}
	SECTION("an empty gap in the reservation is not a terminal") { UnreserveRailTrack(at(25), TRACK_X); }
	SECTION("the rails continue past the reservation") { MakeRailNormal(at(30), _current_company, TRACK_BIT_X, RAILTYPE_RAIL); }
	SECTION("an opposing signal also grants a route") { SetSignalStateByTrackdir(at(27), TRACKDIR_X_NE, SignalState::Green); }
	SECTION("an unrestricted signal is required") { SetRestrictedSignal(at(21), true); }
	SECTION("a first approach is not a stopped retry") { slow->flags.Reset(VehicleRailFlag::Stuck); }
	SECTION("a portal reservation transaction is in progress") {
		PortalExitReservationAttempt attempt(slow);
		PBSTileInfo end;
		bool found = false;
		YapfTrainChooseTrack(slow, at(12), DiagDirection::SW, TRACK_BIT_X, found, true, &end, nullptr);
		CHECK_FALSE(end.okay);
		for (uint x = 21; x <= 29; ++x) CHECK(HasReservedTracks(at(x), TRACK_BIT_X));
		return;
	}
	const bool gap = !HasReservedTracks(at(25), TRACK_BIT_X);
	PBSTileInfo end;
	bool found = false;
	YapfTrainChooseTrack(slow, at(12), DiagDirection::SW, TRACK_BIT_X, found, true, &end, nullptr);
	CHECK(end.okay == recover);
	if (recover) CHECK(end.tile == at(20));
	CHECK(HasReservedTracks(at(11), TRACK_BIT_X));
	for (uint x = 15; x <= 20; ++x) CHECK(HasReservedTracks(at(x), TRACK_BIT_X) == recover);
	for (uint x = 21; x <= 29; ++x) CHECK(HasReservedTracks(at(x), TRACK_BIT_X) == (!recover && !(gap && x == 25)));
	CHECK(GetSignalStateByTrackdir(at(21), TRACKDIR_X_SW) == (recover ? SignalState::Red : SignalState::Green));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "PBS - use the signal aspect after the front reserves its first block", "[pbs-live-aspect]")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_ORIGINAL});
	AutoRestoreBackup<uint8_t> backoff(_settings_game.pf.path_backoff_interval, 20);
	const TileIndex gate = TileXY(29, 10);
	const TileIndex middle = TileXY(31, 10);
	const TileIndex approach = TileXY(28, 10);
	Place(fast, 28, 10);
	fast->x_pos = 29 * TILE_SIZE - 1;
	fast->gcache.cached_weight = fast->tcache.cached_veh_weight = 100;
	fast->current_order.MakeDummy();
	fast->cur_speed = 15;
	REQUIRE(TryReserveRailTrack(approach, TRACK_X));
	SB(_m[gate].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(gate, SignalAlongTrackdir(TRACKDIR_X_SW));
	SetSignalType(gate, TRACK_X, SignalType::Path);
	SetSignalStateByTrackdir(gate, TRACKDIR_X_SW, SignalState::Red);
	REQUIRE(GetSignalStateByTrackdir(gate, TRACKDIR_X_SW) == SignalState::Red);

	SECTION("retry an approach before reaching the last pixel") {
		fast->x_pos -= 5;
		fast->tick_counter = 5; // Between the periodic look-ahead checks.
		fast->cur_speed = 128;
		fast->progress = fast->GetAdvanceDistance() - 1;
		fast->gcache.cached_max_track_speed = fast->vcache.cached_max_speed;
		fast->tcache.cached_max_curve_speed = UINT16_MAX;
		bool open = false;
		SECTION("free signal") { open = true; }
		SECTION("look-ahead disabled") { _settings_game.pf.path_backoff_interval = 255; }
		SECTION("only a tail-clearance marker") {
			Marker(29, 10, AutoYieldRole::Clear);
			SetSignalStateByTrackdir(gate, TRACKDIR_X_SW, SignalState::Red);
			open = true;
		}
		SECTION("a train still owns the far signal") {
			Place(medium, 33, 10);
			REQUIRE(TryReserveRailTrack(medium->tile, TRACK_X));
		}
		SECTION("a wait program is not a clearance marker") {
			auto *program = Marker(29, 10, AutoYieldRole::Clear);
			TraceRestrictInstructionItem wait{0};
			wait.SetType(TRIT_WAIT_AT_PBS);
			program->items.push_back(wait.AsProgramItem());
			REQUIRE(program->Validate().Succeeded());
			SetSignalStateByTrackdir(gate, TRACKDIR_X_SW, SignalState::Red);
		}
		REQUIRE(fast->Tick());
		REQUIRE(fast->tile == approach);
		CHECK(HasReservedTracks(gate, TRACK_BIT_X) == open);
		CHECK((GetSignalStateByTrackdir(gate, TRACKDIR_X_SW) == SignalState::Green) == open);
		if (open) {
			REQUIRE(HasReservedTracks(middle, TRACK_BIT_X));
			CHECK(GetTrainForReservation(middle, TRACK_X) == fast);
		}
		if (medium->tile == TileXY(33, 10)) CHECK(GetTrainForReservation(medium->tile, TRACK_X) == medium);
	}
	SECTION("a newly granted path is used on this move") {
		REQUIRE(TrainController(fast, nullptr, false));
		CHECK(fast->tile == gate);
		CHECK(fast->cur_speed == 15);
		CHECK(GetTrainForReservation(middle, TRACK_X) == fast);
		CHECK(GetReservedTrackbits(TileXY(33, 10)) == TRACK_BIT_NONE);
	}
	SECTION("a block signal cannot be opened by track selection") {
		SetSignalType(gate, TRACK_X, SignalType::Block);
		TrainController(fast, nullptr, false);
		CHECK(fast->tile == approach);
		CHECK(fast->cur_speed == 0);
		CHECK(GetSignalStateByTrackdir(gate, TRACKDIR_X_SW) == SignalState::Red);
	}
	SECTION("another train owns the next section") {
		Place(medium, 31, 10);
		REQUIRE(TryReserveRailTrack(middle, TRACK_X));
		REQUIRE(GetTrainForReservation(middle, TRACK_X) == medium);
		TrainController(fast, nullptr, false);
		CHECK(fast->tile == approach);
		CHECK(GetTrainForReservation(middle, TRACK_X) == medium);
		CHECK(GetSignalStateByTrackdir(gate, TRACKDIR_X_SW) == SignalState::Red);
	}
	SECTION("an explicit wait still blocks this signal") {
		auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(gate, TRACK_X), true);
		TraceRestrictSetIsSignalRestrictedBit(gate);
		TraceRestrictInstructionItem wait{0};
		wait.SetType(TRIT_WAIT_AT_PBS);
		program->items.push_back(wait.AsProgramItem());
		REQUIRE(program->Validate().Succeeded());
		TrainController(fast, nullptr, false);
		CHECK(fast->tile == approach);
		CHECK(fast->flags.Test(VehicleRailFlag::WaitingRestriction));
		CHECK(GetReservedTrackbits(middle) == TRACK_BIT_NONE);
	}
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - ordinary slot associates signals and only lane claims are hidden")
{
	REQUIRE(TraceRestrictSlot::GetNumItems() == 4);
	CHECK(Resource(AUTO_YIELD_DETECTION_REF) != nullptr);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X)) != nullptr);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->max_occupancy == 1);
	GameRandomSeedChecker random_checker;
	const auto seed_order = slow->current_order.GetType();
	Execute(slow, 3, 10);
	CHECK(Resource(AUTO_YIELD_DETECTION_REF)->occupants.empty());
	CHECK(slow->current_order.GetType() == seed_order);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - faster following members deny main line without penalties")
{
	Register(slow); Register(medium);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::Faster));
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding));
	const auto result = Execute(slow, 10, 10);
	CHECK((result.flags & TRPRF_DENY) != 0);
	CHECK(result.penalty == 0);
	CHECK((Execute(medium, 10, 10).flags & TRPRF_DENY) == 0);
	CHECK(GetRailReservationTrackBits(TileXY(10,12)) == TRACK_BIT_NONE);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - unavailable or unreachable sidings preserve ordinary passage")
{
	Register(slow); Register(medium);
	SECTION("siding occupied") { Place(fast, 14, 12); fast->vehstatus.Set(VehState::Stopped); }
	SECTION("train too long") { slow->gcache.cached_total_length = 20 * TILE_SIZE; }
	SECTION("branch already passed") { Place(slow, 12, 10); }
	SECTION("siding disconnected") { MakeRailNormal(TileXY(12,12), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL); }
	CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding));
	const auto result = Execute(slow, 10, 10);
	CHECK((result.flags & (TRPRF_DENY | TRPRF_WAIT_AT_PBS)) == 0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - priority ratio boundary and inactive candidates")
{
	Register(slow); Register(medium);
	bool expected = false;
	SECTION("exact 25 percent") { medium->vcache.cached_max_speed = 125; expected = true; }
	SECTION("below threshold") { medium->vcache.cached_max_speed = 124; }
	SECTION("instant speed does not matter") { medium->cur_speed = 0; expected = true; }
	SECTION("manually stopped") { medium->vehstatus.Set(VehState::Stopped); }
	SECTION("crashed") { medium->vehstatus.Set(VehState::Crashed); }
	SECTION("opposite direction") { medium->direction = Direction::NE; }
	SECTION("not registered") { Resource(AUTO_YIELD_DETECTION_REF)->Vacate(medium); }
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster) == expected);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - multiple faster members release after each tail clears")
{
	Register(slow); Register(medium); Register(fast);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK_FALSE(EvaluateAutoYield(fast,membership->index.base(),AutoYieldCondition::MustWait));
	Place(fast,30,10);
	Train *tail = MakeActor(27,10,200); tail->SetWagon(); fast->SetNext(tail);
	Execute(fast,27,10,TRPISP_RELEASE_FRONT);
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::MustWait));
	Execute(fast,27,10,TRPISP_RELEASE_BACK);
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	Place(medium,30,10); Execute(medium,27,10,TRPISP_RELEASE_BACK);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - admission stays open with transactional lane claims")
{
	Register(slow); Register(medium);
	TraceRestrictSlotTemporaryState temporary;
	temporary.PushToChangeStack();
	Execute(slow,10,12,TRPISP_ACQUIRE_TEMP_STATE);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->IsOccupant(slow->index));
	CHECK((Execute(fast,3,10,TRPISP_ACQUIRE).flags & TRPRF_WAIT_AT_PBS) == 0);
	CHECK_FALSE(Resource(AUTO_YIELD_DETECTION_REF)->IsOccupant(fast->index));
	temporary.PopFromChangeStackRevertTemporaryChanges(slow->index);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->occupants.empty());
	Execute(slow,10,12,TRPISP_ACQUIRE);
	CHECK((Execute(medium,10,12).flags & TRPRF_DENY) != 0);
	CHECK((Execute(medium,3,10).flags & TRPRF_WAIT_AT_PBS) == 0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - full siding can safely vacate for a slower arrival")
{
	Register(slow); Register(medium); Register(fast);
	Place(medium,14,12); Execute(medium,10,12,TRPISP_ACQUIRE);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(medium,18,12).flags & TRPRF_WAIT_AT_PBS) == 0);
	CHECK((Execute(slow,10,10).flags & TRPRF_WAIT_AT_PBS) != 0);
	Place(medium,30,10); Execute(medium,27,10,TRPISP_RELEASE_BACK);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield free lanes - future capacity demand cannot evict an occupied lane while normal parking is free")
{
	UpperSiding(false);
	Register(slow);Register(medium);Register(fast);
	Place(medium,14,12);Execute(medium,10,12,TRPISP_ACQUIRE);
	DistantExpress(fast);fast->cur_speed=200;
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	CHECK((Execute(medium,18,12).flags&TRPRF_WAIT_AT_PBS)!=0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - manual cancellation disables all conditions and frees the lane immediately")
{
	Register(slow); Register(medium);
	Execute(slow,10,12,TRPISP_ACQUIRE);
	auto *lane = Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X));
	REQUIRE(lane->IsOccupant(slow->index));
	GameRandomSeedChecker random_checker;
	SECTION("current registry") {}
	SECTION("configuration edit pending rebuild") { InvalidateAutoYieldAreas(); }
	REQUIRE(CmdRemoveVehicleTraceRestrictSlot(DoCommandFlag::Execute, membership->index, slow->index).Succeeded());
	CHECK_FALSE(membership->IsOccupant(slow->index));
	CHECK(lane->occupants.empty());
	UpdateAutoYieldAreas();
	for (uint8_t c = 0; c <= to_underlying(AutoYieldCondition::MayLeave); c++) {
		CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), static_cast<AutoYieldCondition>(c)));
		CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), static_cast<AutoYieldCondition>(c), true));
	}
	for (const auto &[x, y] : {std::pair{10,10}, {10,12}, {18,12}}) {
		CHECK((Execute(slow, x, y, TRPISP_ACQUIRE).flags & (TRPRF_DENY | TRPRF_WAIT_AT_PBS)) == 0);
	}
	CHECK(lane->occupants.empty());
	CHECK(membership->IsOccupant(medium->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(GetRailReservationTrackBits(TileXY(10,12)) == TRACK_BIT_NONE);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - slot zero and unconfigured role defaults are valid")
{
	REQUIRE(membership->index.base() == 0);
	for (uint8_t role = 0; role <= to_underlying(AutoYieldRole::Exit); role++) {
		TraceRestrictInstructionItem storage{};
		TraceRestrictInstructionItemRef item(storage);
		SetTraceRestrictTypeAndNormalise(item, TRIT_AUTO_YIELD_AREA, role);
		CHECK(item.GetValueAsSlot() == INVALID_TRACE_RESTRICT_SLOT_ID);
		CHECK(item.GetAuxField() == role);
		CHECK(GetTraceRestrictTypeProperties(item).value_type == TRVT_SLOT_INDEX);
	}
	Register(slow); Register(medium);
	CHECK(EvaluateAutoYield(slow, 0, AutoYieldCondition::Faster));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - reservation registration commits or rolls back and respects capacity")
{
	membership->max_occupancy = 1;
	TraceRestrictSlotTemporaryState temporary;
	temporary.PushToChangeStack();
	Execute(slow,3,10,TRPISP_ACQUIRE_TEMP_STATE);
	CHECK(membership->IsOccupant(slow->index));
	temporary.PopFromChangeStackRevertTemporaryChanges(slow->index);
	CHECK(membership->occupants.empty());
	temporary.PushToChangeStack();
	Execute(slow,3,10,TRPISP_ACQUIRE_TEMP_STATE);
	temporary.PopFromChangeStackApplyTemporaryChanges(slow);
	CHECK(membership->IsOccupant(slow->index));
	Execute(slow,3,10,TRPISP_ACQUIRE);
	Execute(slow,3,10,TRPISP_PBS_RES_END_ACQUIRE);
	CHECK(membership->occupants.size()==1);
	Register(slow);
	CHECK((Execute(medium,3,10,TRPISP_ACQUIRE).flags & TRPRF_WAIT_AT_PBS) != 0);
	CHECK_FALSE(membership->IsOccupant(medium->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - committing a transactional release clears its lane while rollback preserves it")
{
	Register(slow);
	Execute(slow,10,12,TRPISP_ACQUIRE);
	auto *lane = Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X));
	TraceRestrictSlotTemporaryState temporary;
	temporary.PushToChangeStack();
	membership->VacateUsingTemporaryState(slow->index, &temporary);
	temporary.PopFromChangeStackRevertTemporaryChanges(slow->index);
	CHECK(membership->IsOccupant(slow->index));
	CHECK(lane->IsOccupant(slow->index));
	temporary.PushToChangeStack();
	membership->VacateUsingTemporaryState(slow->index, &temporary);
	temporary.PopFromChangeStackApplyTemporaryChanges(slow);
	CHECK_FALSE(membership->IsOccupant(slow->index));
	CHECK_FALSE(lane->IsOccupant(slow->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - global switch disables conditions and claims while tail cleanup remains available")
{
	Register(slow); Register(medium);
	Execute(slow,10,12,TRPISP_ACQUIRE);
	_settings_game.vehicle.automatic_yield = false;
	AutoYieldSettingsChanged();
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->occupants.empty());
	CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::Faster));
	CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::Faster, true));
	CHECK((Execute(slow,10,10).flags & (TRPRF_DENY | TRPRF_WAIT_AT_PBS)) == 0);
	Register(fast);
	CHECK_FALSE(membership->IsOccupant(fast->index));
	Execute(slow,27,10,TRPISP_RELEASE_BACK);
	CHECK_FALSE(membership->IsOccupant(slow->index));
	_settings_game.vehicle.automatic_yield = true;
	AutoYieldSettingsChanged();
	CHECK(membership->IsOccupant(medium->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - deleting the user slot clears every reference before its ID is reused")
{
	Register(slow); Register(medium);
	const auto id = membership->index;
	TraceRestrictRemoveSlotID(id);
	delete membership;
	membership = nullptr;
	for (TraceRestrictProgram *program : TraceRestrictProgram::Iterate()) {
		CHECK(program->Validate().Succeeded());
		for (auto item : program->IterateInstructions()) CHECK(item.Instruction().GetValueAsSlot() == INVALID_TRACE_RESTRICT_SLOT_ID);
	}
	UpdateAutoYieldAreas();
	CHECK(TraceRestrictSlot::GetNumItems() == 0);
	CHECK_FALSE(EvaluateAutoYield(slow, id.base(), AutoYieldCondition::Faster));
	membership = TraceRestrictSlot::Create(_current_company);
	CHECK(membership->index == id);
	CHECK_FALSE(EvaluateAutoYield(slow, id.base(), AutoYieldCondition::MayLeave, true));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - version one conversion keeps source membership and lane claims")
{
	Register(slow); Register(medium);
	Execute(slow,10,12,TRPISP_ACQUIRE);
	TraceRestrictSlot *lane = Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X));
	const auto source_id = membership->index;
	TraceRestrictSlot *pending=Resource(AUTO_YIELD_PENDING_REF);
	REQUIRE(pending != nullptr); TraceRestrictRemoveSlotID(pending->index); delete pending;
	/* Version one had no saved wait-target resources. */
	std::vector<TraceRestrictSlot *> target_resources;
	for (auto *slot : TraceRestrictSlot::Iterate()) if (slot->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets)) target_resources.push_back(slot);
	for (auto *slot : target_resources) { TraceRestrictRemoveSlotID(slot->index); delete slot; }
	/* Simulate v1's numeric area, deliberately different from the slot ID. */
	for (TraceRestrictProgram *program : TraceRestrictProgram::Iterate()) {
		for (auto iter : program->IterateInstructionsMutable()) iter.InstructionRef().SetValue(42);
	}
	membership->automatic_yield_area = 42;
	lane->automatic_yield_area = 42;
	REQUIRE(MigrateAutoYieldAreasToSlots());
	UpdateAutoYieldAreas();
	CHECK(membership->index == source_id);
	CHECK(membership->automatic_yield_area == 0);
	CHECK(membership->IsOccupant(slow->index));
	CHECK(membership->IsOccupant(medium->index));
	CHECK(lane->IsOccupant(slow->index));
	CHECK(lane->automatic_yield_area == source_id.base() + 1);
	for (const TraceRestrictProgram *program : TraceRestrictProgram::Iterate()) {
		for (auto iter : program->IterateInstructions()) CHECK(iter.Instruction().GetValueAsSlot() == source_id);
	}
	CHECK(EvaluateAutoYield(slow, source_id.base(), AutoYieldCondition::MustWait));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - cancelled membership cannot trigger a negated program condition")
{
	Register(slow); Register(medium);
	REQUIRE(CmdRemoveVehicleTraceRestrictSlot(DoCommandFlag::Execute, membership->index, slow->index).Succeeded());
	TraceRestrictProgram *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(10,10), TRACK_X), false);
	TraceRestrictInstructionItem condition{};
	condition.SetType(TRIT_COND_AUTO_YIELD_FREE);
	condition.SetValue(membership->index);
	condition.SetCondOp(TRCO_ISNOT);
	TraceRestrictInstructionItem deny{};
	deny.SetType(TRIT_PF_DENY);
	TraceRestrictInstructionItem end{};
	end.SetType(TRIT_COND_ENDIF);
	program->items.insert(program->items.begin(), {condition.AsProgramItem(), deny.AsProgramItem(), end.AsProgramItem()});
	REQUIRE(program->Validate().Succeeded());
	CHECK((Execute(slow,10,10).flags & (TRPRF_DENY | TRPRF_WAIT_AT_PBS)) == 0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - snapshot and registry rebuild retain membership and opt out")
{
	Register(slow); Register(medium); Register(fast);
	Execute(slow,10,12,TRPISP_ACQUIRE);
	REQUIRE(CmdRemoveVehicleTraceRestrictSlot(DoCommandFlag::Execute, membership->index, fast->index).Succeeded());
	AutoRestoreBackup format(_savegame_format, std::string{"none"});
	AutoRestoreBackup cursor(_cursor.sprites, std::vector<CursorSprite>{{0, 0, 0, 0}});
	auto snapshot = std::make_shared<CoupleSnapshotCapture>();
	REQUIRE(SaveWithFilter(snapshot, false, SMF_NET_SERVER) == SaveLoadResult::Ok);
	for (const std::string &name : std::array<std::string, 5>{"pxp_automatic_yield", "vehicle.automatic_yield", "automatic_yield_area", "automatic_yield_signal", membership->name}) {
		CHECK(std::search(snapshot->bytes.begin(), snapshot->bytes.end(), name.begin(), name.end()) != snapshot->bytes.end());
	}
	const auto count = TraceRestrictSlot::GetNumItems();
	ResetAutoYieldAreas();
	UpdateAutoYieldAreas();
	CHECK(TraceRestrictSlot::GetNumItems() == count);
	CHECK(membership->IsOccupant(slow->index));
	CHECK(membership->IsOccupant(medium->index));
	CHECK_FALSE(membership->IsOccupant(fast->index));
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->IsOccupant(slow->index));
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::MustWait));
	CHECK_FALSE(EvaluateAutoYield(fast, membership->index.base(), AutoYieldCondition::MayLeave));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - tail cleanup survives participant overflow and incomplete configuration")
{
	Register(slow); Register(medium); Register(fast);
	Execute(slow,10,12,TRPISP_ACQUIRE);
	SECTION("participant overflow") {
		membership->max_occupancy = 32;
		for (uint i = 0; i < 14; i++) REQUIRE(membership->Occupy(MakeActor(2,10,100)));
		REQUIRE(membership->occupants.size() == 17);
	}
	SECTION("missing main marker") {
		auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(10,10), TRACK_X), false);
		program->items.clear();
		InvalidateAutoYieldAreas();
		UpdateAutoYieldAreas();
	}
	CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::MustWait));
	Execute(slow,27,10,TRPISP_RELEASE_FRONT);
	CHECK(membership->IsOccupant(slow->index));
	Execute(slow,27,10,TRPISP_RELEASE_BACK);
	CHECK_FALSE(membership->IsOccupant(slow->index));
	std::vector<TraceRestrictSlotID> held;
	TraceRestrictGetVehicleSlots(slow->index, held);
	CHECK(held.empty());
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - an exit alone identifies a siding and claims only after PBS reservation")
{
	UseExitOnly();
	Register(slow); Register(medium);
	const auto exit_ref = MakeTraceRestrictRefId(TileXY(18,12),TRACK_X);
	TraceRestrictSlot *lane = Resource(exit_ref);
	REQUIRE(lane != nullptr);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X)) == nullptr);
	CHECK(TraceRestrictSlot::GetNumItems() == 4);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding));
	CHECK((Execute(slow,10,10).flags & TRPRF_DENY) != 0);
	CHECK((Execute(slow,18,12,TRPISP_PBS_RES_END_ACQ_DRY).flags & TRPRF_PBS_RES_END_WAIT) == 0);
	CHECK(lane->occupants.empty());
	Execute(slow,18,12,TRPISP_PBS_RES_END_ACQUIRE);
	CHECK(lane->IsOccupant(slow->index));
	const auto competing = Execute(medium,18,12,TRPISP_PBS_RES_END_ACQ_DRY);
	CHECK((competing.flags & TRPRF_PBS_RES_END_WAIT) != 0);
	CHECK((competing.flags & TRPRF_DENY) != 0);
	CHECK_FALSE(lane->IsOccupant(medium->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(GetRailReservationTrackBits(TileXY(18,12)) == TRACK_BIT_NONE);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - exit only temporary claims roll back and manual cancellation still releases")
{
	UseExitOnly();
	Register(slow); Register(medium);
	auto *lane = Resource(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X));
	TraceRestrictSlotTemporaryState temporary;
	temporary.PushToChangeStack();
	Execute(slow,18,12,TRPISP_ACQUIRE_TEMP_STATE);
	CHECK(lane->IsOccupant(slow->index));
	temporary.PopFromChangeStackRevertTemporaryChanges(slow->index);
	CHECK(lane->occupants.empty());
	Execute(slow,18,12,TRPISP_PBS_RES_END_ACQUIRE);
	REQUIRE(lane->IsOccupant(slow->index));
	REQUIRE(CmdRemoveVehicleTraceRestrictSlot(DoCommandFlag::Execute, membership->index, slow->index).Succeeded());
	CHECK(lane->occupants.empty());
	CHECK((Execute(slow,18,12).flags & TRPRF_WAIT_AT_PBS) == 0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - exit only rejects a marked main boundary and unsuitable parking segments")
{
	UseExitOnly();
	Register(slow); Register(medium);
	SECTION("train longer than exclusive branch") { slow->gcache.cached_total_length = 20 * TILE_SIZE; }
	SECTION("exit on main line before merge") {
		GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X),false)->items.clear();
		Marker(16,10,AutoYieldRole::Exit);
	}
	SECTION("exit after a merge marked as main") {
		GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X),false)->items.clear();
		Marker(24,10,AutoYieldRole::Exit);
		Marker(20,10,AutoYieldRole::Main);
		SetTrackBits(TileXY(20,10), TRACK_BIT_X | TRACK_BIT_LOWER);
	}
	SECTION("unreachable branch") { MakeRailNormal(TileXY(12,12),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL); }
	SECTION("occupied branch") { Place(fast,14,12); fast->vehstatus.Set(VehState::Stopped); }
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK((Execute(slow,10,10).flags & (TRPRF_DENY | TRPRF_WAIT_AT_PBS)) == 0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - an additional feeder can merge before an exclusive siding parking segment")
{
	UseExitOnly();
	MakeRailNormal(TileXY(14, 12), _current_company, TRACK_BIT_X | TRACK_BIT_LOWER, RAILTYPE_RAIL);
	MakeRailNormal(TileXY(14, 13), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
	MakeRailNormal(TileXY(14, 14), _current_company, TRACK_BIT_UPPER, RAILTYPE_RAIL);
	for (uint x = 10; x < 14; x++) MakeRailNormal(TileXY(x, 14), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	bool available = true;
	SECTION("the last merge leaves enough independent parking length") { }
	SECTION("a declared exit after an unmarked merge remains a siding") {
		GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X),false)->items.clear();
		Marker(25,10,AutoYieldRole::Exit);
	}
	SECTION("a train must fit after the last merge") { slow->gcache.cached_total_length = 4 * TILE_SIZE; available = false; }
	SECTION("a compound junction is excluded from otherwise exclusive parking") { MakeRailNormal(TileXY(14, 12), _current_company, TRACK_BIT_X | TRACK_BIT_LOWER | TRACK_BIT_RIGHT, RAILTYPE_RAIL); }
	SECTION("a foreign reservation still blocks entry") { REQUIRE(TryReserveRailTrack(TileXY(17, 12), TRACK_X)); available = false; }
	SECTION("a train already past the branch cannot enter") { Place(slow, 16, 10); available = false; }
	Register(slow); Register(medium);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding) == available);
	CHECK(((Execute(slow, 10, 10).flags & TRPRF_DENY) != 0) == available);
	CHECK(GetReservedTrackbits(TileXY(18, 12)) == TRACK_BIT_NONE);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - one empty siding is not withheld for another approaching train")
{
	Register(slow); Register(medium); Register(fast);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::NeedsSiding));
	CHECK(EvaluateAutoYield(medium, membership->index.base(), AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow, 10, 10).flags & TRPRF_DENY) != 0);
	SECTION("slow train already passed the branch") {
		Place(slow, 12, 10);
		CHECK(EvaluateAutoYield(medium, membership->index.base(), AutoYieldCondition::NeedsSiding));
	}
	SECTION("slow train cannot fit") {
		slow->gcache.cached_total_length = 20 * TILE_SIZE;
		CHECK(EvaluateAutoYield(medium, membership->index.base(), AutoYieldCondition::NeedsSiding));
	}
	SECTION("slow train ahead is no longer registered") {
		membership->Vacate(slow);
		CHECK(EvaluateAutoYield(medium, membership->index.base(), AutoYieldCondition::NeedsSiding));
	}
	CHECK(random_checker.Check());
	CHECK(GetRailReservationTrackBits(TileXY(10,12)) == TRACK_BIT_NONE);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - parallel curves on one tile do not hide a siding")
{
	UseExitOnly();
	MakeRailNormal(TileXY(8,12), _current_company, TRACK_BIT_LEFT | TRACK_BIT_RIGHT, RAILTYPE_RAIL);
	Register(slow); Register(medium);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding));
	CHECK((Execute(slow,10,10).flags & TRPRF_DENY) != 0);
	CHECK(random_checker.Check());
	CHECK(GetRailReservationTrackBits(TileXY(18,12)) == TRACK_BIT_NONE);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - a free siding is not withheld for a slower train behind")
{
	Place(medium,7,10); Place(slow,5,10); Place(fast,4,10);
	Register(slow); Register(medium); Register(fast);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(medium, membership->index.base(), AutoYieldCondition::NeedsSiding));
	CHECK((Execute(medium,10,10).flags & TRPRF_DENY) != 0);
	Place(medium,12,10);
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::NeedsSiding));
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding));
	CHECK((Execute(slow,10,10).flags & TRPRF_DENY) != 0);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - only the approach marker supplies the speed and distance parameters")
{
	Marker(10,10,AutoYieldRole::Main, membership->index.base(), (1000u << 16) | 1u);
	Marker(18,12,AutoYieldRole::Exit, membership->index.base(), (1000u << 16) | 1u);
	Register(slow); Register(medium);
	CHECK(membership->IsOccupant(slow->index));
	CHECK(membership->IsOccupant(medium->index));
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	Marker(3,10,AutoYieldRole::Approach, membership->index.base(), (1000u << 16) | 100u);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - reservation registers before crossing and crossing confirms without reclaiming")
{
	const auto *approach = GetExistingTraceRestrictProgram(TileXY(3,10),TRACK_X);
	REQUIRE(approach != nullptr);
	CHECK((approach->actions_used_flags & TRPAUF_SLOT_RELEASE_FRONT) != 0);
	CHECK((GetExistingTraceRestrictProgram(TileXY(10,10),TRACK_X)->actions_used_flags & TRPAUF_SLOT_RELEASE_FRONT) == 0);
	GameRandomSeedChecker random_checker;
	Execute(slow,3,10); // A route query must never register a train.
	CHECK_FALSE(membership->IsOccupant(slow->index));
	Execute(slow,3,10,TRPISP_RELEASE_FRONT);
	CHECK_FALSE(membership->IsOccupant(slow->index));
	Execute(slow,3,10,TRPISP_PBS_RES_END_ACQUIRE);
	CHECK(membership->IsOccupant(slow->index));
	Execute(slow,3,10,TRPISP_RELEASE_FRONT);
	CHECK(membership->occupants.size() == 1);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->occupants.empty());
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - physical front crossing respects capacity direction and the switch")
{
	SECTION("ordinary capacity") {
		membership->max_occupancy = 1;
		Register(medium);
		Execute(slow,3,10,TRPISP_RELEASE_FRONT);
		CHECK_FALSE(membership->IsOccupant(slow->index));
		CHECK(membership->occupants.size() == 1);
	}
	SECTION("back of signal") {
		TraceRestrictProgramInput input(TileXY(3,10),TRACKDIR_X_NE,nullptr,nullptr);
		input.permitted_slot_operations = TRPISP_RELEASE_FRONT;
		TraceRestrictProgramResult out;
		GetExistingTraceRestrictProgram(input.tile,TRACK_X)->Execute(slow,input,out);
		CHECK_FALSE(membership->IsOccupant(slow->index));
	}
	SECTION("disabled") {
		_settings_game.vehicle.automatic_yield = false;
		Execute(slow,3,10,TRPISP_RELEASE_FRONT);
		CHECK_FALSE(membership->IsOccupant(slow->index));
	}
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield registration - physical front and tail modes do not acquire during reservation")
{
	const auto mode=GENERATE(AutoYieldRegistration::Front,AutoYieldRegistration::Tail);
	auto *program=Marker(3,10,AutoYieldRole::Approach,membership->index.base(),AUTO_YIELD_DEFAULT_CONFIG | (uint32_t(to_underlying(mode))<<26) | 120);
	CHECK(GetAutoYieldPercent(program->items[1].base())==5);
	CHECK((program->actions_used_flags & TRPAUF_SLOT_RELEASE_FRONT)!=0);
	CHECK(((program->actions_used_flags & TRPAUF_SLOT_RELEASE_BACK)!=0)==(mode==AutoYieldRegistration::Tail));
	Execute(slow,3,10,TRPISP_PBS_RES_END_ACQUIRE);
	CHECK_FALSE(membership->IsOccupant(slow->index));
	{
		TraceRestrictSlotTemporaryState temporary;temporary.PushToChangeStack();
		Execute(slow,3,10,TRPISP_ACQUIRE_TEMP_STATE);
		CHECK_FALSE(membership->IsOccupant(slow->index));
		temporary.PopFromChangeStackRevertTemporaryChanges(slow->index);
	}
	Execute(slow,3,10,TRPISP_RELEASE_FRONT);
	CHECK(membership->IsOccupant(slow->index)==(mode==AutoYieldRegistration::Front));
	Execute(slow,3,10,TRPISP_RELEASE_BACK);
	CHECK(membership->IsOccupant(slow->index));
	CHECK_FALSE(Resource(AUTO_YIELD_PENDING_REF)->IsOccupant(slow->index));
	Execute(slow,27,10,TRPISP_RELEASE_BACK);
	CHECK_FALSE(membership->IsOccupant(slow->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield registration - copied timing survives rebuild and role changes clear it")
{
	const uint32_t config=AUTO_YIELD_DEFAULT_CONFIG | (2u<<26) | 120;
	auto *program=Marker(3,10,AutoYieldRole::Approach,membership->index.base(),config);
	Marker(3,20,AutoYieldRole::Approach);
	REQUIRE(CmdProgramSignalTraceRestrictMgmt(DoCommandFlag::Execute,TileXY(3,20),TRACK_X,TRMDCT_PROG_COPY,TileXY(3,10),TRACK_X).Succeeded());
	const auto *copy=GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(3,20),TRACK_X),false);
	REQUIRE(copy!=nullptr);CHECK(copy->items[1].base()==config);
	ResetAutoYieldAreas();UpdateAutoYieldAreas();
	Execute(slow,3,20,TRPISP_RELEASE_FRONT);CHECK_FALSE(membership->IsOccupant(slow->index));
	Execute(slow,3,20,TRPISP_RELEASE_BACK);CHECK(membership->IsOccupant(slow->index));
	TraceRestrictInstructionItem main{};main.SetType(TRIT_AUTO_YIELD_AREA);main.SetAuxField(to_underlying(AutoYieldRole::Main));main.SetValue(membership->index);
	REQUIRE(CmdProgramSignalTraceRestrict(DoCommandFlag::Execute,TileXY(3,10),TRACK_X,TRDCT_MODIFY_ITEM,0,main.base(),"").Succeeded());
	CHECK((program->items[1].base()&AUTO_YIELD_REGISTRATION_MASK)==0);
	CHECK(GetAutoYieldPercent(program->items[1].base())==5);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield registration - reserved bits and registration roles are validated")
{
	auto *program=GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(3,10),TRACK_X),false);
	const uint32_t invalid=GENERATE(3u<<26,1u<<28,1001u<<16);
	program->items[1]=TraceRestrictProgramItem{AUTO_YIELD_DEFAULT_CONFIG|invalid};
	CHECK(program->Validate().Failed());
	program->items[1]=TraceRestrictProgramItem{AUTO_YIELD_DEFAULT_CONFIG|(1u<<26)};
	CHECK(program->Validate().Succeeded());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - detection registers a committed path without waiting for passage")
{
	Register(slow);
	Execute(slow,10,12,TRPISP_ACQUIRE);
	CHECK((Execute(fast,3,10,TRPISP_ACQUIRE).flags & TRPRF_WAIT_AT_PBS) == 0);
	CHECK_FALSE(membership->IsOccupant(fast->index));
	Execute(fast,3,10,TRPISP_PBS_RES_END_ACQUIRE);
	CHECK(membership->IsOccupant(fast->index));
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->IsOccupant(slow->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - legacy distance bits never limit speed detection")
{
	const uint32_t old_distance = GENERATE(0u,1u,100u,4096u,65535u);
	auto *legacy=Marker(3,10,AutoYieldRole::Approach,membership->index.base(),(25u << 16) | old_distance);
	MigrateLegacyAutoYieldSpeedCaps(*legacy);
	InvalidateAutoYieldAreas();UpdateAutoYieldAreas();
	CHECK(legacy->items[1].base()==TEST_YIELD_CONFIG);
	Register(slow);Register(medium);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster));
}

class AutomaticYieldWideFixture : public AutomaticYieldFixture {
protected:
	AutomaticYieldWideFixture() : AutomaticYieldFixture(2048) {}
};

TEST_CASE_METHOD(AutomaticYieldWideFixture, "Automatic yield free lanes - an unreachable first siding cannot spend admission on downstream track")
{
	const bool exit_only=GENERATE(false,true);
	if(exit_only)UseExitOnly();
	UpperSiding(exit_only);
	MakeRailNormal(TileXY(8,9),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	for(uint x=41;x<1600;x++)MakeRailNormal(TileXY(x,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Register(slow);Register(fast);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield free lanes - full-lane incoming ranking cannot veto a free normal siding")
{
	medium->vcache.cached_max_speed=140;
	Register(slow);Register(medium);Register(fast);
	GameRandomSeedChecker random_checker;
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldWideFixture, "Automatic yield free lanes - destination admission does not require exhausting unrelated downstream branches")
{
	const bool exit_only=GENERATE(false,true);
	if(exit_only)UseExitOnly();
	/* The siding and main have different first clearances but both serve the
	 * explicit depot. A long, irrelevant branch beyond the merge must not
	 * invalidate a positively reachable destination from the empty siding. */
	Marker(19,12,AutoYieldRole::Clear);
	MakeRailDepot(TileXY(40,10),_current_company,DepotID{0},DiagDirection::NE,RAILTYPE_RAIL);
	slow->current_order.MakeGoToDepot(DepotID{0},{});slow->dest_tile=TileXY(40,10);
	MakeRailNormal(TileXY(30,10),_current_company,TRACK_BIT_X|TRACK_BIT_RIGHT,RAILTYPE_RAIL);
	for(uint y=11;y<20;y++)MakeRailNormal(TileXY(30,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(30,20),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
	for(uint x=31;x<1600;x++)MakeRailNormal(TileXY(x,20),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Register(slow);
	bool reachable=true;
	SECTION("a legal destination continuation admits the empty siding"){}
	SECTION("a different mandatory depot cannot be bypassed"){
		slow->current_order.MakeGoToDepot(DepotID{1},{});reachable=false;
	}
	SECTION("an ordinary restriction still rejects the only destination continuation"){
		auto*p=Marker(31,10,AutoYieldRole::Approach,INVALID_TRACE_RESTRICT_SLOT_ID.base());
		TraceRestrictInstructionItem deny{};deny.SetType(TRIT_PF_DENY);p->items={deny.AsProgramItem()};
		REQUIRE(p->Validate().Succeeded());InvalidateAutoYieldAreas();UpdateAutoYieldAreas();reachable=false;
	}
	GameRandomSeedChecker random;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding)==reachable);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

TEST_CASE_METHOD(AutomaticYieldWideFixture, "Automatic yield free lanes - a distant station remains reachable beyond the local forecast horizon")
{
	/* Unit settings are otherwise zero-initialised; use the game's normal
	 * restriction lookahead when exercising the native pathfinder itself. */
	AutoRestoreBackup<uint32_t> lookahead(_settings_game.pf.yapf.rail_look_ahead_max_signals,10);
	const bool exit_only=GENERATE(false,true);
	if(exit_only)UseExitOnly();
	Marker(19,12,AutoYieldRole::Clear);
	for(uint x=41;x<=400;x++)MakeRailNormal(TileXY(x,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Station*target=Station::Create(TileXY(380,10));target->owner=_current_company;target->facilities={StationFacility::Train};
	target->train_station=TileArea(target->xy,1,1);target->rect.BeforeAddTile(target->xy,StationRect::ADD_FORCE);
	MakeRailStation(target->xy,_current_company,target->index,Axis::X,0,RAILTYPE_RAIL);
	slow->current_order.MakeGoToStation(target->index);slow->dest_tile=target->xy;
	Register(slow);
	bool reachable=true;
	SECTION("the native non-reserving probe confirms the far destination"){}
	SECTION("local path cache history cannot change a bounded proof"){
		uint cold=0,warm=0;
		const bool before=YapfTrainCanReachStationBounded(slow,TileXY(27,10),TRACKDIR_X_SW,target->index,32,cold);
		REQUIRE(YapfTrainCanReachStation(slow,TileXY(27,10),TRACKDIR_X_SW,target->index));
		CHECK(YapfTrainCanReachStationBounded(slow,TileXY(27,10),TRACKDIR_X_SW,target->index,32,warm)==before);
		CHECK(before);CHECK(cold==warm);CHECK(cold>0);CHECK(cold<=32);
	}
	SECTION("a zero native budget cannot become an unlimited search"){
		uint used=123;
		CHECK_FALSE(YapfTrainCanReachStationBounded(slow,TileXY(27,10),TRACKDIR_X_SW,target->index,0,used));
		CHECK(used==0);
	}
	SECTION("a disconnected destination is not permission to divert"){
		MakeClear(TileXY(200,10),ClearGround::Grass,0);reachable=false;
	}
	SECTION("ordinary restrictions beyond the tile horizon still forbid admission"){
		auto*p=Marker(300,10,AutoYieldRole::Approach,INVALID_TRACE_RESTRICT_SLOT_ID.base());
		TraceRestrictInstructionItem deny{};deny.SetType(TRIT_PF_DENY);p->items={deny.AsProgramItem()};
		REQUIRE(p->Validate().Succeeded());SetRestrictedSignal(TileXY(300,10),true);
		InvalidateAutoYieldAreas();UpdateAutoYieldAreas();reachable=false;
	}
	GameRandomSeedChecker random;
	const Order order=slow->current_order;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding)==reachable);
	CHECK(slow->current_order.GetDestination()==order.GetDestination());
	CHECK(slow->dest_tile==target->xy);
	for(uint x:{7u,10u,18u,24u,27u,200u,380u})CHECK(GetReservedTrackbits(TileXY(x,10))==TRACK_BIT_NONE);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

class AutomaticYieldNativeLayoutFixture : public AutomaticYieldFixture {
protected:
	~AutomaticYieldNativeLayoutFixture()
	{
		/* Native commands also schedule updates while removing restriction
		 * mappings. Drain them before the fixture's map changes size. */
		ClearTraceRestrictMapping();
		UpdateSignalsInBuffer();
	}
};

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "Automatic yield layout edits - native signal changes refresh marker direction without editing its program")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{0});
	AutoRestoreBackup styles(_enabled_new_signal_styles_mask, uint16_t{1});
	Register(slow); Register(fast);
	REQUIRE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::NeedsSiding));
	const auto *program = GetExistingTraceRestrictProgram(TileXY(3,10), TRACK_X);
	const auto items = program->items;
	REQUIRE(CmdBuildSingleSignal(DoCommandFlag::Execute, TileXY(3,10), TRACK_X, SignalType::Block, SignalVariant::Electric,
			0, 1, BuildSignalFlags::None, {}, 0, SignalOnTrack(TRACK_X)).Succeeded());
	AutoYieldGameTick();
	CHECK(GetExistingTraceRestrictProgram(TileXY(3,10), TRACK_X)->items == items);
	CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::NeedsSiding));
	REQUIRE(CmdBuildSingleSignal(DoCommandFlag::Execute, TileXY(3,10), TRACK_X, SignalType::Path, SignalVariant::Electric,
			0, 1, BuildSignalFlags::None, {}, 0, SignalAlongTrackdir(TRACKDIR_X_SW)).Succeeded());
	AutoYieldGameTick();
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::NeedsSiding));
}

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "Automatic yield layout edits - disconnecting a chosen inlet releases only a proven orphan claim")
{
	const bool exit_only = GENERATE(false, true);
	if (exit_only) UseExitOnly();
	Register(slow); Register(fast);
	const uint x = exit_only ? 18 : 10;
	Execute(slow, x, 12, TRPISP_PBS_RES_END_ACQUIRE);
	auto *old_lane = Resource(MakeTraceRestrictRefId(TileXY(x,12),TRACK_X));
	REQUIRE(old_lane->IsOccupant(slow->index));
	UpperSiding(exit_only);
	bool retain = false;
	SECTION("empty disconnected lane") {}
	SECTION("tail still occupies the disconnected lane") {
		Place(slow, 25,10);
		const uint tail_x = GENERATE(9, 14); // Include parking behind a legacy inlet marker.
		Train *tail = MakeActor(tail_x,12,100); tail->ClearFrontEngine(); slow->SetNext(tail);
		retain = true;
	}
	SECTION("an unresolved exit reservation remains protected") {
		SetTrackReservation(TileXY(18,12), TRACK_BIT_X); retain = true;
	}
	REQUIRE(CmdRemoveSingleRail(DoCommandFlag::Execute, TileXY(8,11), TRACK_Y).Succeeded());
	AutoRestoreBackup tick(_state_ticks, StateTicks{64});
	AutoYieldGameTick();
	CHECK(old_lane->IsOccupant(slow->index) == retain);
	CHECK(membership->IsOccupant(slow->index));
	CHECK(membership->IsOccupant(fast->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldWideFixture, "Automatic yield - unknown distant routes retain membership without inventing a conflict")
{
	GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(10,10),TRACK_X),false)->items.clear();
	for(uint x=41;x<=1801;x++) MakeRailNormal(TileXY(x,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Marker(1800,10,AutoYieldRole::Main);
	Place(slow,1790,10);Place(fast,2,10);
	MakeRailNormal(TileXY(900,50),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Place(medium,900,50);
	Register(slow);Register(fast);Register(medium);
	GameRandomSeedChecker random_checker;
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster));
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	AutoRestoreBackup tick_backup(_state_ticks, StateTicks{64});
	AutoYieldGameTick();
	CHECK(membership->IsOccupant(slow->index));
	CHECK(membership->IsOccupant(fast->index));
	CHECK(membership->IsOccupant(medium->index));
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldWideFixture, "Automatic yield - distant members cannot spend a nearby train's siding admission budget")
{
	const bool focus_first = GENERATE(false, true);
	for (uint x = 41; x <= 1800; x++) MakeRailNormal(TileXY(x,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	if (focus_first) Register(slow);
	for (uint x = 100; x <= 600; x += 100) Register(MakeActor(x,10,80));
	if (!focus_first) Register(slow);
	Register(fast);
	bool can_divert = true;
	SECTION("free siding") { }
	SECTION("reserved siding remains protected") {
		REQUIRE(TryReserveRailTrack(TileXY(14,12),TRACK_X));
		can_divert = false;
	}
	SECTION("train too long") { slow->gcache.cached_total_length = 1024; can_divert = false; }
	SECTION("manually stopped follower has no priority") { fast->vehstatus.Set(VehState::Stopped); can_divert = false; }
	GameRandomSeedChecker random_checker;
	CHECK(((Execute(slow,10,10).flags & TRPRF_DENY) != 0) == can_divert);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - two approaches merging before a common main share following priority")
{
	for (uint x = 1; x < 6; x++) MakeRailNormal(TileXY(x,8),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(6,8),_current_company,TRACK_BIT_RIGHT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(6,9),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(6,10),_current_company,TRACK_BIT_X | TRACK_BIT_LEFT,RAILTYPE_RAIL);
	Marker(3,8,AutoYieldRole::Approach);
	Place(medium,4,8);
	Register(slow);
	Execute(medium,3,8,TRPISP_PBS_RES_END_ACQUIRE);
	Execute(medium,3,8,TRPISP_RELEASE_FRONT);
	bool yield = true;
	SECTION("faster train approaches through the other branch") { }
	SECTION("equal speed empty trains need no diversion") { medium->vcache.cached_max_speed = 100; yield = false; }
	SECTION("stopped train on the other branch has no priority") { medium->vehstatus.Set(VehState::Stopped); yield = false; }
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding) == yield);
	CHECK(((Execute(slow,10,10).flags & TRPRF_DENY) != 0) == yield);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - clearing all source members releases hidden lane claims")
{
	Register(slow);Register(medium);
	Execute(slow,10,12,TRPISP_ACQUIRE);
	auto *lane=Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X));
	REQUIRE(lane->IsOccupant(slow->index));
	GameRandomSeedChecker random_checker;
	membership->Clear();
	CHECK(membership->occupants.empty());
	CHECK(lane->occupants.empty());
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - crossing occupancy never proves an empty siding")
{
	Register(slow);Register(medium);
	MakeRailNormal(TileXY(14,12),_current_company,TRACK_BIT_X | TRACK_BIT_Y,RAILTYPE_RAIL);
	SECTION("physical crossing occupant") {
		fast->track=TRACK_BIT_Y;Place(fast,14,12);
		fast->vehstatus.Set(VehState::Stopped);
	}
	SECTION("crossing reservation") {
		REQUIRE(TryReserveRailTrack(TileXY(14,12),TRACK_Y));
	}
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK((Execute(slow,10,10).flags & TRPRF_DENY) == 0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - station platforms are usable but occupied platform tiles remain protected")
{
	UseExitOnly();
	const uint platform_length = GENERATE(1u, 5u);
	Station *station = Station::Create(TileXY(11,12));
	station->owner = _current_company;
	station->facilities = {StationFacility::Train};
	station->train_station = TileArea(station->xy, platform_length, 1);
	station->rect.BeforeAddTile(station->xy, StationRect::ADD_FORCE);
	station->rect.BeforeAddTile(TileXY(10 + platform_length,12), StationRect::ADD_FORCE);
	for (uint x = 11; x < 11 + platform_length; x++) MakeRailStation(TileXY(x,12), _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	Register(slow); Register(medium);
	GameRandomSeedChecker random_checker;
	SECTION("empty platform") {
		CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding));
		CHECK((Execute(slow,10,10).flags & TRPRF_DENY) != 0);
		Execute(slow,18,12,TRPISP_PBS_RES_END_ACQUIRE);
		CHECK(Resource(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X))->IsOccupant(slow->index));
		CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::MustWait));
	}
	SECTION("another train on a skipped middle platform tile") {
		Place(fast,10 + (platform_length + 1) / 2,12);
		CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding));
		CHECK((Execute(slow,10,10).flags & TRPRF_DENY) == 0);
	}
	SECTION("unattributed reservation on a skipped middle platform tile") {
		SetRailStationReservation(TileXY(10 + (platform_length + 1) / 2,12),true);
		CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding));
		CHECK((Execute(slow,10,10).flags & TRPRF_DENY) == 0);
	}
	CHECK(random_checker.Check());
	_station_pool.CleanPool();
}

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "PBS - a curved bridge exit does not turn the span", "[bridge-exit-curve]")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	const TileIndex entrance = TileXY(10, 13), exit = TileXY(10, 15);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SE, RAILTYPE_RAIL, false);
	SetBridgeMiddle(TileXY(10, 14), Axis::Y);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NW, RAILTYPE_RAIL, false);
	TrackBits ramp = TRACK_BIT_LEFT;
	bool right_angle = false;
	SECTION("straight exit") { ramp = TRACK_BIT_Y; }
	SECTION("turn south") {}
	SECTION("turn east") { ramp = TRACK_BIT_UPPER; }
	SECTION("a real right angle beyond the ramp still limits speed") { right_angle = true; }
	SetCustomBridgeHeadTrackBits(exit, ramp);
	SetBridgeReservationTrackBits(entrance, TRACK_BIT_Y);
	SetBridgeReservationTrackBits(exit, ramp);
	TileIndex end = exit;
	if (right_angle) {
		end = TileXY(11, 15);
		MakeRailNormal(end, _current_company, TRACK_BIT_UPPER, RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(end, TRACK_UPPER));
	}

	Train *head = MakeActor(10, 12, 160);
	Train *tail = MakeActor(10, 11, 160);
	for (Train *part : {head, tail}) {
		MakeRailNormal(part->tile, _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
		part->direction = Direction::SE;
		part->track = TRACK_BIT_Y;
		part->tcache.cached_veh_weight = 50;
		REQUIRE(TryReserveRailTrack(part->tile, TRACK_Y));
	}
	head->SetNext(tail);
	BindTrainPrimary(head, head);
	head->gcache.cached_total_length = 2 * VEHICLE_LENGTH;
	head->gcache.cached_weight = 100;
	head->tcache.cached_deceleration = head->tcache.cached_uncapped_decel = 20;
	head->tcache.cached_tflags |= TCF_RL_BRAKING;
	FillTrainReservationLookAhead(head);
	REQUIRE(head->lookahead != nullptr);
	CHECK(head->lookahead->reservation_end_tile == end);
	int limits = 0;
	for (const auto &item : head->lookahead->items) {
		if (item.type != TRLIT_CURVE_SPEED) continue;
		CHECK(item.data_id == 61);
		++limits;
	}
	CHECK(limits == (right_angle ? 1 : 0));
	CHECK(GetReservedTrackbits(exit) == ramp);
}

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "PBS - simulated entrance distinguishes the next block from the ramp")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	const TileIndex entrance = TileXY(12,12), exit = TileXY(21,12);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	for (uint x = 13; x < 21; ++x) SetBridgeMiddle(TileXY(x,12), Axis::X);
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeSignalSimulationExit(exit);
	SetTunnelBridgeSignalSimulationSpacing(entrance, 4);
	SetTunnelBridgeSignalSimulationSpacing(exit, 4);
	SetTunnelBridgeEntranceSignalState(entrance, SignalState::Green);
	Place(slow, 11, 12);
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	REQUIRE(TryReserveRailTrack(slow->tile, TRACK_X));
	REQUIRE(TryReserveRailTrack(entrance, TRACK_X));
	Place(fast, 12, 12);
	fast->track = TRACK_BIT_WORMHOLE;
	fast->x_pos += 5 * TILE_SIZE;
	SECTION("first block cleared") { CHECK(FindForeignTrainOnReservation(slow) == nullptr); }
	SECTION("a cleared train and an allowed partner do not hide another blocking consist") {
		Place(medium, 12, 12);
		medium->track = TRACK_BIT_WORMHOLE;
		CHECK(FindForeignTrainOnReservation(slow) == medium);
		fast->x_pos -= 5 * TILE_SIZE;
		const auto *first = fast->index < medium->index ? fast : medium;
		CHECK(FindForeignTrainOnReservation(slow) == first);
		CHECK(FindForeignTrainOnReservation(slow, [&](const Train *part) { return part == first; }) ==
				(first == medium ? fast : medium));
	}
	SECTION("tail at signal") {
		fast->x_pos -= TILE_SIZE;
		CHECK(FindForeignTrainOnReservation(slow) == fast);
	}
	SECTION("entrance occupied") {
		fast->x_pos -= 5 * TILE_SIZE;
		CHECK(FindForeignTrainOnReservation(slow) == fast);
	}
	SECTION("red signal") {
		SetTunnelBridgeEntranceSignalState(entrance, SignalState::Red);
		CHECK(FindForeignTrainOnReservation(slow) == fast);
	}
	SECTION("opposing train") {
		fast->direction = Direction::NE;
		CHECK(FindForeignTrainOnReservation(slow) == fast);
	}
	SECTION("bidirectional entrance") {
		SetTunnelBridgeSignalSimulationExit(entrance);
		CHECK(FindForeignTrainOnReservation(slow) == fast);
	}
	CHECK(HasAcrossTunnelBridgeReservation(entrance));
}

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "PBS - a queued bridge centre is not a side of its replacement track", "[signal-structure-replacement]")
{
	const TileIndex tile = TileXY(10, 10);
	MakeRailBridgeRamp(tile, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	AddSideToSignalBuffer(tile, DiagDirection::Invalid, _current_company);

	/* Replace the ramp before the pending block update runs. */
	MakeRailNormal(tile, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	SB(_m[tile].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(tile, SignalAlongTrackdir(TRACKDIR_X_SW));
	SetSignalType(tile, TRACK_X, SignalType::Path);
	SetSignalStateByTrackdir(tile, TRACKDIR_X_SW, SignalState::Red);
	REQUIRE(TryReserveRailTrack(tile, TRACK_X));
	UpdateSignalsInBuffer();
	CHECK(HasReservedTracks(tile, TRACK_BIT_X));
	CHECK(GetSignalStateByTrackdir(tile, TRACKDIR_X_SW) == SignalState::Red);
}

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "PBS - reversing a stuck approach releases only its own unoccupied red entrance")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	const TileIndex entrance = TileXY(12,12), exit = TileXY(21,12);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	for (uint x = 13; x < 21; ++x) SetBridgeMiddle(TileXY(x,12), Axis::X);
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeSignalSimulationExit(exit);
	SetTunnelBridgeSignalSimulationSpacing(entrance, 4);
	SetTunnelBridgeSignalSimulationSpacing(exit, 4);
	SetTunnelBridgeEntranceSignalState(entrance, SignalState::Red);
	Place(slow, 11, 12);
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	REQUIRE(TryReserveRailTrack(slow->tile, TRACK_X));
	REQUIRE(TryReserveRailTrack(entrance, TRACK_X));
	Place(fast, 12, 12);
	fast->track = TRACK_BIT_WORMHOLE;
	fast->x_pos += 3 * TILE_SIZE;
	slow->cur_speed = 0;
	slow->flags.Set(VehicleRailFlag::Stuck);
	slow->lookahead = std::make_unique<TrainReservationLookAhead>();
	slow->lookahead->reservation_end_tile = entrance;
	slow->lookahead->reservation_end_trackdir = TRACKDIR_X_SW;
	REQUIRE(TryReserveRailTrack(exit, TRACK_X));
	bool release = false;
	SECTION("a train in the first block retains its exit and red aspect") {
		REQUIRE(GetTrainForReservation(entrance, TRACK_X) == slow);
		release = true;
	}
	SECTION("occupied ramp") { fast->x_pos -= 3 * TILE_SIZE; }
	SECTION("no approach record") { slow->lookahead.reset(); }
	SECTION("other direction") { slow->lookahead->reservation_end_trackdir = TRACKDIR_X_NE; }
	SECTION("two-way protection") { SetTunnelBridgeSignalSimulationExit(entrance); }
	REQUIRE(CmdReverseTrainDirection(DoCommandFlag::Execute, slow->index, false).Succeeded());
	CHECK(HasAcrossTunnelBridgeReservation(entrance) == !release);
	CHECK(HasAcrossTunnelBridgeReservation(exit));
	CHECK(GetTunnelBridgeEntranceSignalState(entrance) == SignalState::Red);
}

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "PBS - retry while the previous indication is still visible", "[pbs-visible-retry]")
{
	enum class Obstruction { Held, Cleared, ShortAspect };
	const auto scenario = GENERATE(Obstruction::Held, Obstruction::Cleared, Obstruction::ShortAspect);
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	AutoRestoreBackup expert(_settings_game.vehicle.realistic_braking_aspect_limited, uint8_t{TRBALM_ON});
	AutoRestoreBackup<uint8_t> backoff(_settings_game.pf.path_backoff_interval, 20);
	AutoRestoreBackup<uint8_t> aspects(_extra_aspects, 2);
	AutoRestoreBackup<uint8_t> distance(_default_signal_style_lookahead_extra_aspects, scenario == Obstruction::ShortAspect ? 0 : 2);
	AutoRestoreBackup<bool> headless(_network_dedicated, true);
	const auto at = [](uint x) { return TileXY(x, 24); };
	for (uint x = 10; x <= 50; ++x) MakeRailNormal(at(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	for (uint x : {13, 19, 30, 44}) {
		SB(_m[at(x)].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(at(x), SignalAlongTrackdir(TRACKDIR_X_SW));
		SetSignalType(at(x), TRACK_X, SignalType::Path);
		SetSignalStateByTrackdir(at(x), TRACKDIR_X_SW, SignalState::Red);
	}
	Place(fast, 10, 24);
	Place(medium, 30, 24);
	fast->current_order.Free();
	fast->gcache.cached_weight = fast->tcache.cached_veh_weight = 100;
	fast->gcache.cached_power = 1000;
	fast->tick_counter = 5;
	fast->gcache.cached_max_track_speed = 80;
	fast->tcache.cached_max_curve_speed = UINT16_MAX;
	fast->tcache.cached_deceleration = 4;
	fast->tcache.cached_uncapped_decel = 4;
	fast->tcache.cached_tflags |= TCF_RL_BRAKING;
	fast->acceleration = 8;
	fast->cur_speed = 80;
	REQUIRE(TryReserveRailTrack(medium->tile, TRACK_X));
	for (uint x = 10; x <= 18; ++x) REQUIRE(TryReserveRailTrack(at(x), TRACK_X));
	FillTrainReservationLookAhead(fast);
	REQUIRE(fast->lookahead);
	REQUIRE(fast->lookahead->reservation_end_tile == at(18));
	REQUIRE(fast->lookahead->next_extend_position > fast->lookahead->current_position);
	/* Enter sight of the first signal with the far stop still occupied. */
	for (uint n = 0; n < 26 && fast->x_pos < 12 * int(TILE_SIZE); ++n) REQUIRE(TrainController(fast, nullptr, false));
	REQUIRE(fast->x_pos >= 12 * int(TILE_SIZE));
	REQUIRE(GetTrainForReservation(at(30), TRACK_X) == medium);
	REQUIRE_FALSE(HasReservedTracks(at(19), TRACK_BIT_X));
	if (scenario != Obstruction::Held) {
		UnreserveRailTrack(medium->tile, TRACK_X);
		Place(medium, 32, 24);
		REQUIRE(TryReserveRailTrack(medium->tile, TRACK_X));
	}
	for (uint n = 0; n < 24 && fast->x_pos < 13 * int(TILE_SIZE) - 3; ++n) REQUIRE(TrainController(fast, nullptr, false));
	REQUIRE(fast->x_pos < 13 * int(TILE_SIZE));
	/* Releasing the block should advance a long aspect only. */
	CHECK(HasReservedTracks(at(19), TRACK_BIT_X) == (scenario == Obstruction::Cleared));
	CHECK(HasReservedTracks(at(29), TRACK_BIT_X) == (scenario == Obstruction::Cleared));
	CHECK(GetTrainForReservation(medium->tile, TRACK_X) == medium);
}

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "PBS - reserve through consecutive unsignalled crossings in one request", "[portal-chain]")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	AutoRestoreBackup<UndergroundReservations> reservations(_underground_reservations, UndergroundReservations{});
	AutoRestoreBackup<BuriedTrackMap> rails(_buried_tracks, BuriedTrackMap{});
	AutoRestoreBackup portals(_unfinished_portals, std::map<TileIndex, uint32_t>{});
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	auto at = [](uint x) { return TileXY(x, 24); };
	REQUIRE(Object::GetNumItems() == 0);
	auto clear_objects = scope_guard([] { _object_pool.CleanPool(); });
	auto crossing = [&](uint start, uint length = 4) {
		for (uint x : {start, start + length}) {
			const auto *object = Object::Create(OBJECT_OWNED_LAND, nullptr, TileArea(at(x), 1, 1), CalTime::Date{0}, 0);
			MakeObject(at(x), _current_company, object->index, WaterClass::Invalid, 0);
			_unfinished_portals.emplace(at(x), label);
		}
		for (uint x = start + 1; x <= start + length; ++x) {
			SetTileHeight(at(x), 1);
			SetTileHeight(TileXY(x, 25), 1);
		}
		for (uint x = start + 1; x < start + length; ++x) {
			_buried_tracks.emplace(std::pair{0, at(x)}, BuriedTrack{at(x), 0, label, TRACK_BIT_X, _current_company.base()});
		}
	};
	enum class Request { Station, EntrySignal, Free, Safe, FreeToEnd, SafeToEnd, AtEntry, ToEntry, NearSignal, InsideSignal, SignalBack, OrderedSignal, ContinueInside, ExitStart, ExitStop, ExitLink, SavedLink, Sighting, ShortBlocks, StoppedLink, BuriedStop, ViaOutlet, ViaCouple };
	const auto request = GENERATE(Request::Station, Request::EntrySignal, Request::Free, Request::Safe, Request::FreeToEnd, Request::SafeToEnd, Request::AtEntry, Request::ToEntry, Request::NearSignal, Request::InsideSignal, Request::SignalBack, Request::OrderedSignal, Request::ContinueInside,
			Request::ExitStart, Request::ExitStop, Request::ExitLink, Request::SavedLink, Request::Sighting, Request::ShortBlocks, Request::StoppedLink, Request::BuriedStop, Request::ViaOutlet, Request::ViaCouple);
	const uint origin = request == Request::AtEntry ? 13 : 11;
	Place(slow, origin, 24);
	slow->gcache.cached_weight = 100;
	slow->tcache.cached_deceleration = 4;
	slow->tcache.cached_uncapped_decel = 4;
	slow->cur_speed = 0;
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	for (uint x = 11; x <= 56; ++x) MakeRailNormal(at(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrack(at(origin), TRACK_X));
	if (request == Request::ToEntry) {
		REQUIRE(TryReserveRailTrack(at(12), TRACK_X));
		REQUIRE(TryReserveRailTrack(at(13), TRACK_X));
	}
	auto signal_at = [&](uint x) {
		SB(_m[at(x)].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(at(x), SignalAlongTrackdir(TRACKDIR_X_SW));
		SetSignalType(at(x), TRACK_X, SignalType::Path);
	};
	const auto order_station = [&]() {
		Station *target = Station::Create(at(35));
		target->owner = _current_company;
		target->facilities = {StationFacility::Train};
		target->train_station = TileArea(target->xy, 1, 1);
		target->rect.BeforeAddTile(target->xy, StationRect::ADD_FORCE);
		MakeRailStation(target->xy, _current_company, target->index, Axis::X, 0, RAILTYPE_RAIL);
		slow->current_order.MakeGoToStation(target->index);
		slow->dest_tile = target->xy;
	};
	if (request == Request::EntrySignal) {
		/* A signal immediately before a portal must stay red when the
		 * protected block is occupied, including after a failed lookahead. */
		const bool assigned = GENERATE(false, true);
		const bool paired = GENERATE(false, true);
		CAPTURE(assigned, paired);
		signal_at(12);
		SetSignalStateByTrackdir(at(12), TRACKDIR_X_SW, SignalState::Red);
		crossing(13);
		if (paired) crossing(18);
		signal_at(30);
		if (assigned) order_station();
		/* Hold the next block independently so long reservation must stop
		 * before the next signal once the first occupant clears. */
		REQUIRE(TryReserveRailTrack(at(31), TRACK_X));
		const auto busy = at(paired ? 20 : 16);
		REQUIRE(_underground_reservations.Restore(fast->index, {{busy, TRACKDIR_X_SW, 0, 0}}, 0));
		for (bool mark_stuck : {false, true}) {
			CHECK_FALSE(TryPathReserve(slow, mark_stuck));
			CHECK(GetSignalStateByTrackdir(at(12), TRACKDIR_X_SW) == SignalState::Red);
			CHECK_FALSE(HasReservedTracks(at(12), TRACK_BIT_X));
			CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
			REQUIRE(_underground_reservations.Claims().contains(fast->index));
			CHECK(_underground_reservations.Claims().at(fast->index).route.front().tile == busy);
		}
		REQUIRE(_underground_reservations.ReleaseThrough(fast->index, 1));
		REQUIRE(TryPathReserve(slow));
		CHECK(GetSignalStateByTrackdir(at(12), TRACKDIR_X_SW) == SignalState::Green);
		CHECK(HasReservedTracks(at(12), TRACK_BIT_X));
		CHECK(_underground_reservations.Claims().contains(slow->index));
		CHECK(HasReservedTracks(at(29), TRACK_BIT_X));
		CHECK_FALSE(HasReservedTracks(at(30), TRACK_BIT_X));
		return;
	}
	if (request == Request::ShortBlocks) {
		/* Passing the same signal on either layer should protect the braking
		 * distance beyond the first unseen head, up to actual authority. */
		const bool buried = GENERATE(false, true);
		const uint8_t decel = GENERATE(40, 100);
		const bool occupied = GENERATE(false, true);
		const bool limited = GENERATE(false, true);
		CAPTURE(buried, decel, occupied, limited);
		AutoRestoreBackup expert(_settings_game.vehicle.realistic_braking_aspect_limited, static_cast<uint8_t>(limited ? TRBALM_ON : TRBALM_OFF));
		AutoRestoreBackup<uint8_t> aspects(_extra_aspects, 2);
		AutoRestoreBackup<uint8_t> distance(_default_signal_style_lookahead_extra_aspects, 2);
		AutoRestoreBackup<uint8_t> backoff(_settings_game.pf.path_backoff_interval, 20);
		AutoRestoreBackup<bool> headless(_network_dedicated, true);
		signal_at(12);
		SetSignalStateByTrackdir(at(12), TRACKDIR_X_SW, SignalState::Green);
		if (buried) {
			crossing(14, 11);
			std::vector<UndergroundRouteStep> route;
			for (uint x = 14; x <= 25; ++x) route.push_back({at(x), TRACKDIR_X_SW, 0, 0});
			for (uint x = 15; x <= 24; ++x) _buried_tracks.at({0, at(x)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
			REQUIRE(_underground_reservations.Restore(slow->index, route, 0, 1));
			if (occupied) REQUIRE(_underground_reservations.Restore(fast->index, {{at(18), TRACKDIR_X_SW, 0, 0}}, 0));
		} else {
			for (uint x = 15; x <= 24; ++x) signal_at(x);
			REQUIRE(TryReserveRailTrack(at(14), TRACK_X));
			if (occupied) {
				Place(medium, 18, 24);
				REQUIRE(TryReserveRailTrack(at(18), TRACK_X));
			}
		}
		signal_at(26);
		for (uint x : {12U, 13U}) REQUIRE(TryReserveRailTrack(at(x), TRACK_X));
		slow->current_order.Free();
		slow->tick_counter = 5;
		slow->x_pos = 12 * TILE_SIZE - 1;
		slow->cur_speed = slow->vcache.cached_max_speed = slow->gcache.cached_max_track_speed = 80;
		slow->tcache.cached_deceleration = slow->tcache.cached_uncapped_decel = decel;
		FillTrainReservationLookAhead(slow);
		REQUIRE(slow->lookahead);
		REQUIRE(TrainController(slow, nullptr, false));
		REQUIRE(slow->tile == at(12));
		const uint end = limited ? 15 : occupied && decel == 40 ? 16 : decel == 40 ? 19 : 16;
		if (buried) {
			const auto &claims = _underground_reservations.Claims();
			REQUIRE(claims.contains(slow->index));
			CHECK(claims.at(slow->index).end == end - 13);
			if (occupied) CHECK(claims.at(fast->index).end == 1);
		} else {
			for (uint x = 15; x <= 24; ++x) {
				CAPTURE(x);
				CHECK(HasReservedTracks(at(x), TRACK_BIT_X) == (x <= end || (occupied && x == 18)));
			}
			if (occupied) CHECK(GetTrainForReservation(at(18), TRACK_X) == medium);
		}
		/* An intervening periodic retry cannot borrow another aspect before
		 * the next signal comes into sight. Neither track has moved a tile. */
		if (limited && !occupied && decel == 40) {
			slow->tick_counter = 16;
			REQUIRE(slow->Tick());
			REQUIRE(slow->tile == at(12));
			if (buried) {
				CHECK(_underground_reservations.Claims().at(slow->index).end == end - 13);
			} else {
				CHECK_FALSE(HasReservedTracks(at(end + 1), TRACK_BIT_X));
			}
		}
		CHECK_FALSE(HasReservedTracks(at(26), TRACK_BIT_X));
		return;
	}
	if (request == Request::Sighting) {
		/* The head on the first tile inside the entrance becomes visible
		 * before the train itself changes layers. The next real signal is
		 * immediately beyond the outlet. */
		enum class Protection { Clear, Occupied, ShortAspect, TwoHeads, Pass, Intervening, PassShort, Adjacent, AdjacentHeld, AspectLimited };
		const auto protection = GENERATE(Protection::Clear, Protection::Occupied, Protection::ShortAspect, Protection::TwoHeads,
				Protection::Pass, Protection::Intervening, Protection::PassShort,
				Protection::Adjacent, Protection::AdjacentHeld, Protection::AspectLimited);
		const bool adjacent = protection == Protection::Adjacent || protection == Protection::AdjacentHeld || protection == Protection::AspectLimited;
		const bool passing = adjacent || protection == Protection::Pass || protection == Protection::Intervening || protection == Protection::PassShort;
		CAPTURE(protection);
		AutoRestoreBackup expert(_settings_game.vehicle.realistic_braking_aspect_limited, static_cast<uint8_t>(adjacent && protection != Protection::AspectLimited ? TRBALM_OFF : TRBALM_ON));
		AutoRestoreBackup<uint8_t> aspects(_extra_aspects, 2);
		AutoRestoreBackup<uint8_t> distance(_default_signal_style_lookahead_extra_aspects, (protection == Protection::ShortAspect || protection == Protection::PassShort) ? 0 : 2);
		AutoRestoreBackup<uint8_t> backoff(_settings_game.pf.path_backoff_interval, 20);
		AutoRestoreBackup<bool> headless(_network_dedicated, true);
		crossing(14);
		if (passing) {
			/* Start one pixel before a real signal. */
			signal_at(12);
			SetSignalStateByTrackdir(at(12), TRACKDIR_X_SW, SignalState::Green);
			slow->x_pos = 12 * TILE_SIZE - 1;
		}
		if (adjacent || !passing || protection == Protection::Intervening) _buried_tracks.at({0, at(15)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		if (protection == Protection::TwoHeads) _buried_tracks.at({0, at(17)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		if (adjacent) _buried_tracks.at({0, at(16)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		signal_at(19);
		signal_at(36);
		for (uint x : {12U, 13U}) REQUIRE(TryReserveRailTrack(at(x), TRACK_X));
		std::vector<UndergroundRouteStep> route;
		for (uint x = 14; x <= 18; ++x) route.push_back({at(x), TRACKDIR_X_SW, 0, 0});
		REQUIRE(_underground_reservations.Restore(slow->index, route, 0, adjacent ? 1 : route.size()));
		if (adjacent) slow->vcache.cached_max_speed = 80;
		if (protection == Protection::AdjacentHeld) {
			REQUIRE(_underground_reservations.Restore(fast->index, {{at(17), TRACKDIR_X_SW, 0, 0}}, 0));
		}
		if (protection == Protection::Occupied) {
			Place(medium, 24, 24);
			REQUIRE(TryReserveRailTrack(medium->tile, TRACK_X));
		}
		slow->current_order.Free();
		slow->tick_counter = 5;
		slow->cur_speed = 80;
		FillTrainReservationLookAhead(slow);
		REQUIRE(slow->lookahead);
		REQUIRE(slow->lookahead->reservation_end_tile == at(13));
		if (passing) {
			REQUIRE_FALSE(HasReservedTracks(at(19), TRACK_BIT_X));
			REQUIRE(TrainController(slow, nullptr, false));
			REQUIRE(slow->tile == at(12));
			if (adjacent) {
				/* A one-tile interval cannot absorb the braking distance.
				 * Acquire it safely even if the following request fails. */
				const auto &claims = _underground_reservations.Claims();
				CHECK(claims.at(slow->index).end == (protection == Protection::Adjacent ? 5 : 2));
				if (protection == Protection::AdjacentHeld) CHECK(claims.at(fast->index).end == 1);
				CHECK_FALSE(HasReservedTracks(at(19), TRACK_BIT_X));
				return;
			}
			CHECK(HasReservedTracks(at(19), TRACK_BIT_X) == (protection == Protection::Pass));
			CHECK(HasReservedTracks(at(35), TRACK_BIT_X) == (protection == Protection::Pass));
			return;
		}
		for (uint n = 0; n < 40 && slow->x_pos < 13 * int(TILE_SIZE); ++n) REQUIRE(TrainController(slow, nullptr, false));
		REQUIRE(slow->tile == at(13));
		CHECK_FALSE(HasReservedTracks(at(19), TRACK_BIT_X));
		for (uint n = 0; n < 12; ++n) REQUIRE(TrainController(slow, nullptr, false));
		CHECK(slow->tile == at(13));
		CHECK(HasReservedTracks(at(19), TRACK_BIT_X) == (protection == Protection::Clear));
		CHECK(HasReservedTracks(at(35), TRACK_BIT_X) == (protection == Protection::Clear));
		if (protection == Protection::Occupied) CHECK(GetTrainForReservation(medium->tile, TRACK_X) == medium);
		return;
	}
	if (request == Request::StoppedLink) {
		/* The front stopped before a red signal while the tail was still
		 * underground. A retry no longer has a braking preview. */
		const bool gap = GENERATE(false, true);
		crossing(14);
		crossing(25);
		signal_at(22);
		signal_at(32);
		order_station();
		UnreserveRailTrack(at(origin), TRACK_X);
		Place(slow, 21, 24);
		std::vector<ExtraplanarRouteStep> route;
		for (uint x = 14; x <= 18; ++x) route.push_back({at(x), TRACKDIR_X_SW, 0, 0});
		REQUIRE(GetExtraplanarReservations().Restore(slow->index, route, 0));
		GetExtraplanarReservations().SetJoinedExit(slow->index, at(18));
		for (uint x = 19; x <= 21; ++x) {
			if (gap && x == 20) continue;
			REQUIRE(TryReserveRailTrack(at(x), TRACK_X));
		}
		REQUIRE_FALSE(slow->lookahead);
		REQUIRE(ExtraplanarReservationReachesSurfaceFront(slow, at(18)) == !gap);
		REQUIRE(TryReserveRailTrack(at(30), TRACK_X));
		auto book = [&]() {
			bool found = false;
			PBSTileInfo end;
			YapfTrainChooseTrack(slow, at(22), DiagDirection::SW, TRACK_BIT_X, found, true, &end, nullptr);
			return end.okay;
		};
		CHECK_FALSE(book());
		CHECK(HasReservedTracks(at(30), TRACK_BIT_X));
		CHECK(GetExtraplanarReservations().Claims().at(slow->index).end == 5);
		UnreserveRailTrack(at(30), TRACK_X);
		CHECK(book() == !gap);
		const auto &path = GetExtraplanarReservations().Claims().at(slow->index);
		CHECK(path.end == (gap ? 5U : 10U));
		CHECK(path.HasJoinedExit(at(18)));
		CHECK(HasReservedTracks(at(31), TRACK_BIT_X) == !gap);
		return;
	}
	if (request == Request::ViaOutlet || request == Request::ViaCouple) {
		/* A non-stop waypoint must not split an unsignalled crossing.
		 * Refusing the outlet must also roll back the approach and the marker. */
		signal_at(12);
		SetSignalStateByTrackdir(at(12), TRACKDIR_X_SW, SignalState::Red);
		crossing(14, 8);
		signal_at(26);
		const bool stop_inside = request == Request::ViaOutlet && GENERATE(false, true);
		if (stop_inside) {
			Station *target = Station::Create(at(20));
			target->owner = _current_company;
			target->facilities = {StationFacility::Train};
			target->train_station = TileArea(target->xy, 1, 1);
			target->rect.BeforeAddTile(target->xy, StationRect::ADD_FORCE);
			target->buried_level = 0;
			target->buried_levels.insert(0);
			_buried_tracks.at({0, target->xy}).facility = target->index.base();
			slow->current_order.MakeGoToStation(target->index);
		} else {
			order_station();
		}
		auto *marker = Waypoint::Create(at(18));
		marker->owner = _current_company;
		marker->facilities.Set(StationFacility::Train);
		marker->train_station = TileArea(marker->xy, 1, 1);
		marker->buried_level = 0;
		marker->buried_levels.insert(0);
		_buried_tracks.at({0, marker->xy}).facility = marker->index.base();
		Order via;
		via.MakeGoToWaypoint(marker->index);
		via.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
		REQUIRE(OrderList::GetNumItems() == 0);
		slow->orders = OrderList::Create(Order(via), slow);
		auto clear_orders = scope_guard([this] { DeleteVehicleOrders(slow); });
		slow->orders->InsertOrderAt(Order(slow->current_order), 1);
		slow->primary_order = slow->orders->index;
		slow->cur_real_order_index = 0;
		slow->current_order = via;
		slow->dest_tile = marker->xy;
		if (request == Request::ViaCouple) {
			/* The checkpoint lies behind us. Only the claimed train on the
			 * far platform can be used for the onward path, never the checkpoint. */
			const StationID target = GetStationIndex(at(35));
			Place(fast, 35, 24);
			fast->cur_speed = 0;
			fast->current_order.MakeWaitCouple();
			fast->last_station_visited = target;
			REQUIRE(TryReserveRailTrack(fast->tile, TRACK_X));
			auto *checkpoint = Waypoint::Create(at(10));
			Order release;
			release.MakeGoToWaypoint(checkpoint->index);
			slow->orders->InsertOrderAt(std::move(release), 0);
			slow->cur_real_order_index = 1;
			auto *couple = slow->GetOrder(2);
			couple->MakeGoToCouple();
			couple->SetCoupleSlot(TraceRestrictSlotID::Invalid());
			couple->SetCoupleCheckPoint(checkpoint->index);
			slow->couple_target = fast->index;
			CHECK(ClaimedSurfaceCoupleStation(slow, *couple) == StationID::Invalid());
			fast->couple_claimant = slow->index;
			REQUIRE(ClaimedSurfaceCoupleStation(slow, *couple) == target);

			std::vector<ExtraplanarRouteStep> prefix;
			for (uint x = 14; x <= 18; ++x) prefix.push_back({at(x), TRACKDIR_X_SW, 0, 0});
			REQUIRE(GetExtraplanarReservations().Restore(slow->index, prefix, 0));
			slow->flags.Set(VehicleRailFlag::Stuck);
		}

		const auto &claims = GetExtraplanarReservations().Claims();
		if (stop_inside) {
			/* Book the real stop after the via, retaining the whole approach. */
			REQUIRE(TryPathReserve(slow));
			REQUIRE(claims.contains(slow->index));
			const auto &path = claims.at(slow->index);
			REQUIRE(path.end == path.route.size());
			REQUIRE(path.end > path.first);
			CHECK(path.route.front().tile == at(14));
			CHECK(path.route.back().tile == at(20));
			for (uint x : {12, 13}) CHECK(HasReservedTracks(at(x), TRACK_BIT_X));
			CHECK_FALSE(HasReservedTracks(at(23), TRACK_BIT_X));
			CHECK(slow->current_order.GetDestination() == marker->index);
			CHECK(slow->cur_real_order_index == 0);
			return;
		}
		REQUIRE(TryReserveRailTrack(at(27), TRACK_X));
		REQUIRE(TryReserveRailTrack(at(24), TRACK_X));
		CHECK_FALSE(TryPathReserve(slow, false));
		CHECK_FALSE(claims.contains(slow->index));
		CHECK(GetSignalStateByTrackdir(at(12), TRACKDIR_X_SW) == SignalState::Red);
		for (uint x : {12, 13, 23, 25}) CHECK_FALSE(HasReservedTracks(at(x), TRACK_BIT_X));
		REQUIRE(HasReservedTracks(at(24), TRACK_BIT_X));
		UnreserveRailTrack(at(24), TRACK_X);
		REQUIRE(TryPathReserve(slow));
		REQUIRE(claims.contains(slow->index));
		const auto &path = claims.at(slow->index);
		CHECK(path.end == path.route.size());
		CHECK(path.HasJoinedExit(at(22)));
		for (uint x : {12, 13, 23, 24, 25, 27}) CHECK(HasReservedTracks(at(x), TRACK_BIT_X));
		CHECK_FALSE(HasReservedTracks(at(26), TRACK_BIT_X));
		CHECK(slow->current_order.GetDestination() == marker->index);
		CHECK(slow->cur_real_order_index == (request == Request::ViaCouple ? 1 : 0));
		if (request == Request::ViaCouple) {
			CHECK(GetCoupleClaimant(fast) == slow);
			CHECK(HasReservedTracks(at(35), TRACK_BIT_X));
		}
		return;
	}
	if (request == Request::BuriedStop) {
		/* The next facility is in a second tunnel. A waypoint is not a
		 * platform stop. Its first facing signal still protects admission. */
		crossing(14);
		crossing(25);
		_buried_tracks.at({0, at(17)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		const bool waypoint = GENERATE(false, true);
		if (waypoint) {
			auto *marker = Waypoint::Create(at(27));
			marker->owner = _current_company;
			marker->facilities.Set(StationFacility::Train);
			marker->train_station = TileArea(marker->xy, 1, 1);
			marker->buried_level = 0;
			marker->buried_levels.insert(0);
			_buried_tracks.at({0, at(26)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
			_buried_tracks.at({0, at(27)}).facility = marker->index.base();
			slow->current_order.MakeGoToWaypoint(marker->index);
			slow->dest_tile = marker->xy;
			REQUIRE(TryPathReserve(slow));
			const auto &path = GetExtraplanarReservations().Claims().at(slow->index);
			REQUIRE(path.end == 3);
			REQUIRE(GetExtraplanarReservations().ExtendAtSignal(slow->index));
			CHECK(path.HasJoinedExit(at(18)));
			REQUIRE(path.end < path.route.size());
			CHECK(path.route[path.end].tile == at(26));
			CHECK(path.route.back().tile == marker->xy);
			return;
		}
		Station *target = Station::Create(at(27));
		target->owner = _current_company;
		target->facilities = {StationFacility::Train};
		target->train_station = TileArea(target->xy, 1, 1);
		target->rect.BeforeAddTile(target->xy, StationRect::ADD_FORCE);
		target->buried_level = 0;
		target->buried_levels.insert(0);
		_buried_tracks.at({0, target->xy}).facility = target->index.base();
		slow->current_order.MakeGoToStation(target->index);
		slow->dest_tile = target->xy;
		REQUIRE(TryPathReserve(slow));
		REQUIRE(GetExtraplanarReservations().Claims().at(slow->index).end == 3);
		const bool platform = GENERATE(false, true);
		if (platform) {
			REQUIRE(GetExtraplanarReservations().Restore(fast->index, {{target->xy, TRACKDIR_X_SW, 0, 0}}, 0));
		} else {
			REQUIRE(TryReserveRailTrack(at(22), TRACK_X));
		}
		CHECK_FALSE(GetExtraplanarReservations().ExtendAtSignal(slow->index));
		const auto &path = GetExtraplanarReservations().Claims().at(slow->index);
		CHECK(path.end == 3);
		CHECK(path.route.size() == 5);
		CHECK_FALSE(path.HasJoinedExit(at(18)));
		for (uint x = 19; x < 25; ++x) CHECK(HasReservedTracks(at(x), TRACK_BIT_X) == (!platform && x == 22));
		if (platform) {
			REQUIRE(GetExtraplanarReservations().Claims().at(fast->index).end == 1);
			GetExtraplanarReservations().ReleaseThrough(fast->index, 1);
		} else {
			UnreserveRailTrack(at(22), TRACK_X);
		}
		REQUIRE(GetExtraplanarReservations().ExtendAtSignal(slow->index));
		CHECK(path.HasJoinedExit(at(18)));
		REQUIRE(path.end == path.route.size());
		CHECK(path.route.back().tile == target->xy);
		for (uint x = 19; x < 25; ++x) CHECK(HasReservedTracks(at(x), TRACK_BIT_X));
		return;
	}
	if (request == Request::ExitStart || request == Request::ExitLink) {
		/* A reservation search starting from a layered exit must make
		 * progress, even when a signal immediately follows the mouth. */
		const bool link = request == Request::ExitLink;
		const bool blocked = GENERATE(false, true);
		CAPTURE(link, blocked);
		crossing(14);
		crossing(25);
		signal_at(link ? 20 : 19);
		signal_at(36);
		for (uint x : {12U, 13U}) REQUIRE(TryReserveRailTrack(at(x), TRACK_X));
		std::vector<UndergroundRouteStep> route;
		for (uint x = 14; x <= 18; ++x) route.push_back({at(x), TRACKDIR_X_SW, 0, 0});
		REQUIRE(_underground_reservations.Restore(slow->index, route, 0));
		if (link) {
			REQUIRE(TryReserveRailTrack(at(19), TRACK_X));
			_underground_reservations.SetJoinedExit(slow->index, at(18));
		}
		if (blocked) REQUIRE(TryReserveRailTrack(at(32), TRACK_X));
		const TileIndex start = at(link ? 19 : 18);
		slow->lookahead = std::make_unique<TrainReservationLookAhead>();
		slow->lookahead->reservation_end_tile = start;
		slow->lookahead->reservation_end_trackdir = TRACKDIR_X_SW;
		slow->lookahead->flags.Set(TrainReservationLookAheadFlag::BuriedExitApproach);
		const bool booked = YapfTrainFindNearestSafeTile(slow, start, TRACKDIR_X_SW, false);
		CHECK(booked == !blocked);
		const auto &claim = _underground_reservations.Claims().at(slow->index);
		CHECK(claim.end == (blocked ? 5U : 10U));
		CHECK(claim.HasJoinedExit(at(29)) == !blocked);
		for (uint x = 19; x <= 36; ++x) {
			if (!IsPlainRailTile(at(x))) continue;
			CAPTURE(x);
			/* The surface rails above the crossing are independent. */
			const bool expected = blocked ? ((link && x == 19) || x == 32) : ((x < 25 || x > 29) && x < 36);
			CHECK(HasReservedTracks(at(x), TRACK_BIT_X) == expected);
		}
		return;
	}
	if (request == Request::SavedLink) {
		/* An older save may already contain both crossings but no rail
		 * between them. Reuse the train's own suffix without claiming it
		 * twice, and never appropriate an occupied connecting track. */
		const bool unassigned = GENERATE(false, true);
		enum class Barrier { None, Occupied, Signal, Detached };
		const auto barrier = GENERATE(Barrier::None, Barrier::Occupied, Barrier::Signal, Barrier::Detached);
		const bool blocked = barrier != Barrier::None;
		CAPTURE(unassigned, barrier);
		crossing(14);
		crossing(25);
		signal_at(30);
		if (!unassigned) order_station();
		std::vector<UndergroundRouteStep> route;
		for (uint start : {14U, 25U}) {
			for (uint x = start; x <= start + 4; ++x) route.push_back({at(x), TRACKDIR_X_SW, 0, 0});
		}
		REQUIRE(_underground_reservations.Restore(slow->index, route, 0));
		if (barrier == Barrier::Occupied) REQUIRE(TryReserveRailTrack(at(21), TRACK_X));
		if (barrier == Barrier::Signal) _buried_tracks.at({0, at(27)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		slow->lookahead = std::make_unique<TrainReservationLookAhead>();
		slow->lookahead->reservation_end_tile = at(18);
		slow->lookahead->reservation_end_trackdir = TRACKDIR_X_SW;
		if (barrier != Barrier::Detached) slow->lookahead->flags.Set(TrainReservationLookAheadFlag::BuriedExitApproach);
		if (unassigned) {
			CHECK(YapfTrainFindNearestSafeTile(slow, at(18), TRACKDIR_X_SW, false) == !blocked);
		} else {
			bool found = false;
			PBSTileInfo end;
			YapfTrainChooseTrack(slow, at(19), DiagDirection::SW, TRACK_BIT_X, found, true, &end, nullptr);
			CHECK(end.okay == !blocked);
		}
		const auto &claim = _underground_reservations.Claims().at(slow->index);
		CHECK(claim.end == 10);
		CHECK(claim.route.size() == 10);
		CHECK_FALSE(claim.HasJoinedExit(at(29)));
		for (uint x = 19; x < 25; ++x) CHECK(HasReservedTracks(at(x), TRACK_BIT_X) == (!blocked || (barrier == Barrier::Occupied && x == 21)));
		CHECK_FALSE(HasReservedTracks(at(30), TRACK_BIT_X));
		return;
	}
	if (request == Request::ExitStop) {
		/* The second exit is protected by a real signal. The first
		 * crossing, surface link and second crossing are one block. */
		crossing(14);
		crossing(25);
		_buried_tracks.at({0, at(17)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		signal_at(30);
		order_station();
		REQUIRE(TryPathReserve(slow));
		const auto &claim = _underground_reservations.Claims().at(slow->index);
		REQUIRE(claim.end == 3);
		const uint blocker = GENERATE(0U, 19U, 21U, 24U, 30U, 32U);
		CAPTURE(blocker);
		if (blocker != 0) REQUIRE(TryReserveRailTrack(at(blocker), TRACK_X));
		/* The signal tile itself is protected too. A reservation two
		 * tiles beyond it must not prevent reaching the signal. */
		if (blocker != 0 && blocker <= 30) {
			CHECK_FALSE(_underground_reservations.ExtendAtSignal(slow->index));
			CHECK(claim.end == 3);
			CHECK(claim.route.size() == 5);
			CHECK_FALSE(claim.HasJoinedExit(at(18)));
			for (uint x = 19; x < 25; ++x) CHECK(HasReservedTracks(at(x), TRACK_BIT_X) == (x == blocker));
			CHECK(HasReservedTracks(at(blocker), TRACK_BIT_X));
			UnreserveRailTrack(at(blocker), TRACK_X);
		}
		REQUIRE(_underground_reservations.ExtendAtSignal(slow->index));
		CHECK(claim.end == 10);
		CHECK(claim.HasJoinedExit(at(18)));
		CHECK_FALSE(claim.HasJoinedExit(at(29)));
		for (uint x = 19; x < 25; ++x) CHECK(HasReservedTracks(at(x), TRACK_BIT_X));
		CHECK_FALSE(HasReservedTracks(at(30), TRACK_BIT_X));
		CHECK(HasReservedTracks(at(32), TRACK_BIT_X) == (blocker == 32));
		return;
	}
	if (request == Request::OrderedSignal) {
		/* Go through ChooseTrainTrack's post-YAPF check. Checking just
		 * the pathfinder misses a rollback at the last surface tile. */
		const bool retry = GENERATE(false, true);
		const uint head = retry ? 17U : GENERATE(17U, 18U, 19U, 20U, 22U);
		CAPTURE(retry, head);
		crossing(14);
		if (head > 17) crossing(19);
		auto &rail = _buried_tracks.try_emplace(std::pair{0, at(head)}, BuriedTrack{at(head), 0, label, TRACK_BIT_X, _current_company.base()}).first->second;
		rail.signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		signal_at(30);
		order_station();
		if (retry) {
			/* A saved pre-fix train holds its first block without the
			 * surface approach. Another train can still bar the way. */
			std::vector<UndergroundRouteStep> route;
			for (uint x = 14; x <= 18; ++x) route.push_back({at(x), TRACKDIR_X_SW, 0, 0});
			enum class Protection { None, Connected, Occupied, Detector, Signal, Tail, Reversed };
			const auto protection = GENERATE(Protection::None, Protection::Connected, Protection::Occupied,
					Protection::Detector, Protection::Signal, Protection::Tail, Protection::Reversed);
			CAPTURE(protection);
			REQUIRE(_underground_reservations.Restore(slow->index, route, protection == Protection::Tail ? 1 : 0, 3));
			slow->flags.Set(VehicleRailFlag::Stuck);
			if (protection == Protection::Connected) REQUIRE(TryReserveRailTrack(at(13), TRACK_X));
			if (protection == Protection::Occupied) Place(medium, 13, 24);
			if (protection == Protection::Detector) _underground_reservations.MarkEntryAnnounced(slow->index, at(14));
			if (protection == Protection::Signal) _buried_tracks.at({0, at(16)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
			if (protection == Protection::Reversed) _buried_tracks.at({0, at(17)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_NE);
			REQUIRE(_underground_reservations.Restore(fast->index, {{at(17), TRACKDIR_X_SW, 0, 0}}, 0));
			const bool reserved = TryPathReserve(slow);
			const auto &claims = _underground_reservations.Claims();
			REQUIRE(claims.contains(fast->index));
			CHECK(claims.at(fast->index).route.front().tile == at(17));
			CHECK(claims.at(fast->index).end == 1);
			CHECK_FALSE(HasReservedTracks(at(19), TRACK_BIT_X));
			if (protection != Protection::None) {
				/* A train may rejoin its own approach up to the signal.
				 * Neither train may lose its existing protection. */
				REQUIRE(claims.contains(slow->index));
				const auto &held = claims.at(slow->index);
				if (protection == Protection::Connected) CHECK(HasReservedTracks(at(13), TRACK_BIT_X));
				if (protection == Protection::Detector) CHECK(held.announced_entries == std::vector{at(14)});
				CHECK(held.first == (protection == Protection::Tail ? 1 : 0));
				CHECK(held.end == 3);
				return;
			}
			CHECK_FALSE(reserved);
			CHECK_FALSE(HasReservedTracks(at(13), TRACK_BIT_X));
			CHECK_FALSE(claims.contains(slow->index));
			REQUIRE(_underground_reservations.ReleaseThrough(fast->index, 1));
		}
		CHECK_FALSE(IsSafeWaitingPosition(slow, at(13), TRACKDIR_X_SW, true));
		const bool booked = TryPathReserve(slow);
		CHECK(booked);
		CHECK(HasReservedTracks(at(12), TRACK_BIT_X));
		CHECK(HasReservedTracks(at(13), TRACK_BIT_X));
		REQUIRE(_underground_reservations.Claims().contains(slow->index));
		const auto &claim = _underground_reservations.Claims().at(slow->index);
		REQUIRE(claim.end == head - 14);
		CHECK(claim.route[claim.end].tile == at(head));
		CHECK_FALSE(HasReservedTracks(at(19), TRACK_BIT_X));
		FreeTrainTrackReservation(slow);
		CHECK(HasReservedTracks(at(origin), TRACK_BIT_X));
		CHECK_FALSE(HasReservedTracks(at(13), TRACK_BIT_X));
		CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
		return;
	}
	if (request == Request::ContinueInside) {
		/* The next block extends across an unmarked outlet and possibly
		 * another crossing. There is nowhere to wait between them. */
		const bool following = GENERATE(false, true);
		const uint signal = GENERATE(19U, 20U, 36U);
		const uint blocked = signal == 36 ? GENERATE(19U, 32U, 36U) : signal;
		/* A facing portal pair with no intervening ground track is one
		 * continuous block even when it follows a signal inside the first tunnel. */
		const bool abutting = following && signal == 36 && blocked != 19 && GENERATE(false, true);
		const uint head_tile = abutting ? GENERATE(17U, 18U, 19U, 20U) : 17;
		CAPTURE(following, signal, blocked, abutting, head_tile);
		crossing(14);
		if (following) crossing(abutting ? 19 : 25);
		auto &rail = _buried_tracks.try_emplace(std::pair{0, at(head_tile)}, BuriedTrack{at(head_tile), 0, label, TRACK_BIT_X, _current_company.base()}).first->second;
		if (abutting) {
			rail.one_way = TRACK_BIT_X;
			rail.signals = TrackdirToTrackdirBits(TRACKDIR_X_NE);
			CHECK_FALSE(FindUndergroundConnections(at(14), INVALID_TILE, nullptr, slow).exits.contains(at(23)));
		}
		rail.signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		signal_at(signal);
		REQUIRE(TryReserveRailTrack(at(blocked), TRACK_X));
		REQUIRE(slow->current_order.IsType(OT_NOTHING));
		REQUIRE(YapfTrainFindNearestSafeTile(slow, at(origin), TRACKDIR_X_SW, false));
		FillTrainReservationLookAhead(slow);
		const auto &claim = _underground_reservations.Claims().at(slow->index);
		REQUIRE(claim.route[claim.end - 1].tile == at(head_tile - 1));
		CHECK_FALSE(_underground_reservations.ExtendAtSignal(slow->index));
		CHECK(claim.route[claim.end - 1].tile == at(head_tile - 1));
		CHECK(claim.route.size() == (abutting ? 10U : 5U));
		CHECK_FALSE(claim.HasJoinedExit(at(18)));
		if (abutting) CHECK_FALSE(claim.HasJoinedExit(at(23)));
		for (uint x = 19; x <= 36; ++x) {
			if (IsPlainRailTile(at(x))) CHECK(HasReservedTracks(at(x), TRACK_BIT_X) == (x == blocked));
		}
		UnreserveRailTrack(at(blocked), TRACK_X);
		REQUIRE(_underground_reservations.ExtendAtSignal(slow->index));
		if (signal > 19) {
			/* A preceding train can clear after the last sighting event.
			 * Appending the interior signal must schedule its own sighting. */
			REQUIRE(slow->lookahead != nullptr);
			const auto &ahead = *slow->lookahead;
			const auto head = std::ranges::find(ahead.items, TRLIT_SIGNAL, &TrainReservationLookAheadItem::type);
			REQUIRE(head != ahead.items.end());
			REQUIRE(head->start > ahead.current_position + 24);
			CHECK(ahead.next_extend_position == head->start - 24);
		}
		CHECK(claim.HasJoinedExit(at(18)) == (!abutting && signal > 19));
		CHECK(claim.HasJoinedExit(at(abutting ? 23 : 29)) == (following && signal > 29));
		CHECK(claim.end == (following && signal > 29 ? 10U : 5U));
		CHECK(HasReservedTracks(at(abutting ? 24 : 19), TRACK_BIT_X) == (signal > 19));
		if (abutting) {
			uint length = 0;
			CHECK(GetReservedUndergroundExit(at(13), TRACKDIR_X_SW, slow, length) == at(23));
			CHECK(length == 10);
			CHECK(GetReservedUndergroundExit(at(24), TRACKDIR_X_NE, nullptr, length) == at(14));
			CHECK(length == 10);
			CHECK(GetTrainForReservation(at(24), TRACK_X) == slow);
		}
		if (signal > 19) CHECK(HasReservedTracks(at(signal - 1), TRACK_BIT_X));
		CHECK_FALSE(HasReservedTracks(at(signal), TRACK_BIT_X));
		return;
	}
	if (request == Request::SignalBack) {
		const bool enabled = GENERATE(false, true);
		const bool crossing_layers = GENERATE(false, true);
		const uint signal = GENERATE(15U, 16U, 17U, 19U, 20U);
		AutoRestoreBackup allow_back(_settings_game.pf.back_of_one_way_pbs_waiting_point, enabled);
		CAPTURE(enabled, crossing_layers, signal);
		if (crossing_layers) crossing(14);
		if (crossing_layers && signal < 18) {
			auto &rail = _buried_tracks.at({0, at(signal)});
			rail.signals = TrackdirToTrackdirBits(TRACKDIR_X_NE);
			rail.one_way = TRACK_BIT_X;
		} else {
			signal_at(signal);
			SetPresentSignals(at(signal), SignalAlongTrackdir(TRACKDIR_X_NE));
			SetSignalType(at(signal), TRACK_X, SignalType::PathOneWay);
		}
		REQUIRE(TryReserveRailTrack(at(23), TRACK_X));
		REQUIRE(slow->current_order.IsType(OT_NOTHING));
		const bool booked = YapfTrainFindNearestSafeTile(slow, at(origin), TRACKDIR_X_SW, false);
		CHECK(booked == enabled);
		CHECK(HasReservedTracks(at(23), TRACK_BIT_X));
		CHECK(HasReservedTracks(at(origin), TRACK_BIT_X));
		CHECK(HasReservedTracks(at(13), TRACK_BIT_X) == enabled);
		CHECK(_underground_reservations.Claims().contains(slow->index) == (enabled && crossing_layers));
		if (!crossing_layers || signal > 19) CHECK(HasReservedTracks(at(signal - 1), TRACK_BIT_X) == enabled);
		if (!crossing_layers || signal >= 19) CHECK_FALSE(HasReservedTracks(at(signal), TRACK_BIT_X));
		if (enabled && crossing_layers) {
			const auto &path = _underground_reservations.Claims().at(slow->index);
			REQUIRE(path.end > 0);
			CHECK(path.route[path.end - 1].tile == at(std::min(signal - 1, 18U)));
			CHECK(path.HasJoinedExit(at(18)) == (signal > 19));
		}
		return;
	}
	if (request == Request::InsideSignal) {
		const bool underground = GENERATE(false, true);
		const bool nearest = GENERATE(false, true);
		const bool occupied = GENERATE(false, true);
		CAPTURE(underground, nearest, occupied);
		if (underground) {
			crossing(14);
			_buried_tracks.at({0, at(17)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		} else {
			signal_at(17);
		}
		if (occupied && underground) {
			REQUIRE(_underground_reservations.Restore(fast->index, {{at(17), TRACKDIR_X_SW, 0, 0}}, 0));
		} else {
			REQUIRE(TryReserveRailTrack(at(occupied ? 17 : 19), TRACK_X));
		}
		REQUIRE(slow->current_order.IsType(OT_NOTHING));
		const bool booked = nearest ? YapfTrainFindNearestSafeTile(slow, at(origin), TRACKDIR_X_SW, false) : TryPathReserve(slow);
		CHECK(HasReservedTracks(at(19), TRACK_BIT_X) == !occupied);
		if (occupied) {
			CHECK_FALSE(booked);
			CHECK_FALSE(HasReservedTracks(at(13), TRACK_BIT_X));
			CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
			if (underground) {
				CHECK(_underground_reservations.Claims().contains(fast->index));
			} else {
				CHECK(HasReservedTracks(at(17), TRACK_BIT_X));
			}
			return;
		}
		REQUIRE(booked);
		CHECK(HasReservedTracks(at(13), TRACK_BIT_X));
		if (underground) {
			REQUIRE(_underground_reservations.Claims().contains(slow->index));
			const auto &claim = _underground_reservations.Claims().at(slow->index);
			CHECK(claim.route[claim.end - 1].tile == at(16));
			CHECK_FALSE(claim.HasJoinedExit(at(18)));
		} else {
			CHECK(HasReservedTracks(at(16), TRACK_BIT_X));
			CHECK_FALSE(HasReservedTracks(at(17), TRACK_BIT_X));
		}
		return;
	}
	if (request == Request::NearSignal) {
		const bool underground = GENERATE(false, true);
		const uint offset = GENERATE(1U, 2U, 3U, 4U, 5U);
		const bool next_block = offset == 1 ? GENERATE(false, true) : false;
		CAPTURE(next_block);
		if (next_block) {
			if (underground) crossing(25);
			signal_at(36);
		}
		const bool occupied = GENERATE(false, true);
		const bool nearest = GENERATE(false, true);
		CAPTURE(underground, offset, occupied, nearest);
		if (underground) crossing(14);
		const uint signal = 18 + offset;
		signal_at(signal);
		const uint blocker = next_block ? 32 : signal + 2;
		REQUIRE(TryReserveRailTrack(at(blocker), TRACK_X));
		if (occupied) REQUIRE(TryReserveRailTrack(at(19), TRACK_X));
		REQUIRE(slow->current_order.IsType(OT_NOTHING));
		const bool booked = nearest ? YapfTrainFindNearestSafeTile(slow, at(origin), TRACKDIR_X_SW, false) : TryPathReserve(slow);
		CHECK(HasReservedTracks(at(blocker), TRACK_BIT_X));
		CHECK(HasReservedTracks(at(19), TRACK_BIT_X) == (occupied || (booked && offset > 1)));
		CHECK(HasReservedTracks(at(signal), TRACK_BIT_X) == (occupied && offset == 1));
		CHECK(booked == !occupied);
		CHECK(HasReservedTracks(at(13), TRACK_BIT_X) == !occupied);
		if (underground && !occupied) {
			REQUIRE(_underground_reservations.Claims().contains(slow->index));
			const auto &claim = _underground_reservations.Claims().at(slow->index);
			CHECK(claim.end == 5);
			CHECK(claim.HasJoinedExit(at(18)) == (offset > 1));
		} else {
			CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
		}
		return;
	}
	const uint count = GENERATE(0U, 2U, 5U);
	std::vector<uint> entrances;
	/* Abutting mouths form an interior pair. Only a real intervening
	 * surface stretch needs a separate native reservation. */
	const bool abutting = count == 2 && GENERATE(false, true);
	for (uint i = 0; i < count; ++i) entrances.push_back(14 + (abutting ? 5 : 7) * i);
	CAPTURE(abutting);
	const bool blocked = GENERATE(false, true);
	for (uint start : entrances) {
		crossing(start);
		REQUIRE(CanUseUndergroundEntrance(slow, at(start)));
		REQUIRE(FindUndergroundConnections(at(start)).exits.contains(at(start + 4)));
	}
	constexpr uint signal = 50;
	signal_at(signal);
	Station *target = Station::Create(at(signal + 5));
	target->owner = _current_company;
	target->facilities = {StationFacility::Train};
	target->train_station = TileArea(target->xy, 1, 1);
	target->rect.BeforeAddTile(target->xy, StationRect::ADD_FORCE);
	MakeRailStation(target->xy, _current_company, target->index, Axis::X, 0, RAILTYPE_RAIL);
	CAPTURE(entrances.size(), blocked, request);
	AutoRestoreBackup no_temporary(_settings_game.vehicle.train_no_depot_temporary_stop, true);
	if (request == Request::FreeToEnd || request == Request::SafeToEnd) {
		/* Without a signal the last legal waiting point is just before the
		 * non-target depot, even when the search crosses a layer boundary. */
		MakeRailDepot(at(signal), _current_company, DepotID{0}, DiagDirection::NE, RAILTYPE_RAIL);
		REQUIRE(IsSafeWaitingPosition(slow, at(signal - 1), TRACKDIR_X_SW, true));
	}
	/* Keep long-reserve from booking the following block in the
	 * full train request. No case may take the occupied rail. */
	REQUIRE(TryReserveRailTrack(at(signal + 2), TRACK_X));
	if (blocked) REQUIRE(TryReserveRailTrack(at(signal - 3), TRACK_X));
	if (request == Request::Station) {
		slow->current_order.MakeGoToStation(target->index);
		slow->dest_tile = target->xy;
		PBSTileInfo end;
		bool found = false;
		YapfTrainChooseTrack(slow, at(12), DiagDirection::SW, TRACK_BIT_X, found, true, &end, nullptr);
		CAPTURE(found, TileX(end.tile));
		CHECK(end.okay == !blocked);
		if (!blocked) CHECK(end.tile == at(signal - 1));
	} else {
		REQUIRE(slow->current_order.IsType(OT_NOTHING));
		const bool booked = (request == Request::Safe || request == Request::SafeToEnd) ?
				YapfTrainFindNearestSafeTile(slow, at(origin), TRACKDIR_X_SW, false) : TryPathReserve(slow);
		REQUIRE(booked == !blocked);
		if (!blocked) REQUIRE(HasReservedTracks(at(signal - 1), TRACK_BIT_X));
	}
	CHECK(HasReservedTracks(at(origin), TRACK_BIT_X));
	CHECK(HasReservedTracks(at(signal - 3), TRACK_BIT_X));
	for (uint x = (request == Request::ToEntry ? 14 : origin + 1); x < signal; ++x) {
		if (x != signal - 3 && IsPlainRailTile(at(x)) && GetTileZ(at(x)) == 0) {
			CAPTURE(x);
			CHECK(HasReservedTracks(at(x), TRACK_BIT_X) == !blocked);
		}
	}
	CHECK(HasReservedTracks(at(signal + 2), TRACK_BIT_X));
	CHECK_FALSE(HasReservedTracks(at(signal), TRACK_BIT_X));
	if (!entrances.empty() && !blocked) {
		REQUIRE(_underground_reservations.Claims().contains(slow->index));
		const auto &claim = _underground_reservations.Claims().at(slow->index);
		for (uint start : entrances) {
			CHECK(claim.HasJoinedExit(at(start + 4)) == (!abutting || start == entrances.back()));
			if (abutting && start != entrances.front()) continue;
			/* The surface follower ends here, but the directed railway continues.
			 * This must also hold before the braking preview has been rebuilt. */
			CHECK_FALSE(IsSafeWaitingPosition(slow, at(start - 1), TRACKDIR_X_SW, true, false));
		}
		CHECK(claim.end == 5 * entrances.size());
	} else {
		CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
	}
}

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "PBS - reversing before joined portals releases the surface continuation", "[portal-reverse]")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	AutoRestoreBackup<UndergroundReservations> reservations(_underground_reservations, UndergroundReservations{});
	AutoRestoreBackup<BuriedTrackMap> rails(_buried_tracks, BuriedTrackMap{});
	AutoRestoreBackup portals(_unfinished_portals, std::map<TileIndex, uint32_t>{});
	auto at = [](uint x) { return TileXY(x, 12); };
	auto crossing = [&](uint start) {
		for (uint x : {start, start + 4}) {
			SetTileType(at(x), TileType::Object);
			SetTileOwner(at(x), _current_company);
			_unfinished_portals.emplace(at(x), 0);
		}
		for (uint x = start + 1; x <= start + 4; ++x) {
			SetTileHeight(at(x), 1);
			SetTileHeight(TileXY(x, 13), 1);
		}
		std::vector<UndergroundRouteStep> route;
		for (uint x = start; x <= start + 4; ++x) {
			if (x > start && x < start + 4) {
				_buried_tracks.emplace(std::pair{0, at(x)}, BuriedTrack{at(x), 0, 0, TRACK_BIT_X, _current_company.base()});
			}
			route.push_back({at(x), TRACKDIR_X_SW, 0, 0});
		}
		return route;
	};
	Place(slow, 11, 12);
	slow->cur_speed = 0;
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	for (uint x = 11; x <= 30; ++x) MakeRailNormal(at(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrack(at(11), TRACK_X));
	REQUIRE(_underground_reservations.TryReserve(slow->index, crossing(12)));
	_underground_reservations.SetJoinedExit(slow->index, at(16));
	for (uint x = 17; x <= 23; ++x) REQUIRE(TryReserveRailTrack(at(x), TRACK_X));
	bool joined = false;
	SECTION("the following crossing also has a booked exit") {
		REQUIRE(_underground_reservations.TryReserveFollowingPortal(slow->index, crossing(24)));
		_underground_reservations.SetJoinedExit(slow->index, at(28));
		joined = true;
	}
	SECTION("the following crossing is unclaimed") { crossing(24); }
	REQUIRE(TryReserveRailTrack(at(29), TRACK_X));
	REQUIRE(CmdReverseTrainDirection(DoCommandFlag::Execute, slow->index, false).Succeeded());
	CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
	for (uint x = 17; x <= 23; ++x) CHECK(GetReservedTrackbits(at(x)) == TRACK_BIT_NONE);
	CHECK(GetReservedTrackbits(at(29)) == (joined ? TRACK_BIT_NONE : TRACK_BIT_X));
}

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "PBS - internal signal retries only within a freshly cleared block")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	const TileIndex entrance = TileXY(12, 12), exit = TileXY(21, 12);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	for (uint x = 13; x < 21; ++x) SetBridgeMiddle(TileXY(x, 12), Axis::X);
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeSignalSimulationExit(exit);
	SetTunnelBridgeSignalSimulationSpacing(entrance, 4);
	SetTunnelBridgeSignalSimulationSpacing(exit, 4);
	SetTunnelBridgeExitSignalState(exit, SignalState::Green);
	Place(slow, 12, 12);
	slow->track = TRACK_BIT_WORMHOLE;
	slow->x_pos = 16 * TILE_SIZE - 1;
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	slow->flags.Set(VehicleRailFlag::Stuck);
	AutoRestoreBackup<bool> headless{_network_dedicated, true};
	AutoRestoreBackup<uint8_t> backoff{_settings_game.pf.path_backoff_interval, 20};
	AutoRestoreBackup<uint8_t> pbs_wait{_settings_game.pf.wait_for_pbs_path, 20};
	slow->gcache.cached_weight = 100;
	slow->wait_counter = _settings_game.pf.path_backoff_interval - 1;
	slow->lookahead = std::make_unique<TrainReservationLookAhead>();
	auto &ahead = *slow->lookahead;
	AutoRestoreBackup expert(_settings_game.vehicle.realistic_braking_aspect_limited, uint8_t{TRBALM_ON});
	slow->cur_speed = 0;
	slow->tunnel_bridge_tile_ctr = 0;
	slow->vehstatus.Reset(VehState::Stopped);
	ahead.reservation_end_tile = entrance;
	ahead.reservation_end_trackdir = TRACKDIR_X_SW;
	ahead.reservation_end_position = 5 * TILE_SIZE - 1;
	ahead.lookahead_end_position = ahead.reservation_end_position;
	ahead.tunnel_bridge_reserved_tiles = 8;
	ahead.flags.Set(TrainReservationLookAheadFlag::TunnelBridgeExitFree);
	bool resume = false;
	SECTION("clear only as far as the exit signal") { resume = true; }
	SECTION("intermediate block can reopen before the last block") {
		SetTunnelBridgeSignalSimulationSpacing(entrance, 2);
		SetTunnelBridgeSignalSimulationSpacing(exit, 2);
		slow->tunnel_bridge_signal_num = 1;
		ahead.flags.Reset(TrainReservationLookAheadFlag::TunnelBridgeExitFree);
		ahead.tunnel_bridge_reserved_tiles = 3;
		ahead.reservation_end_position = ahead.lookahead_end_position = ahead.current_position - 1;
		Place(fast, 12, 12);
		fast->track = TRACK_BIT_WORMHOLE;
		fast->x_pos = 19 * TILE_SIZE;
		SECTION("the next signal is clear") { resume = true; }
		SECTION("the tail still touches the following boundary") { fast->x_pos = 18 * TILE_SIZE; }
		SECTION("a restriction still controls the wait") { slow->flags.Set(VehicleRailFlag::WaitingRestriction); }
		SECTION("a different track direction cannot authorize movement") { ahead.reservation_end_trackdir = TRACKDIR_X_NE; }
	}
	SECTION("a closer train invalidates the cached clearance") {
		Place(fast, 12, 12);
		fast->track = TRACK_BIT_WORMHOLE;
		fast->x_pos += 7 * TILE_SIZE;
	}
	SECTION("waiting for a restriction") { slow->flags.Set(VehicleRailFlag::WaitingRestriction); }
	REQUIRE(slow->Tick());
	CHECK(slow->flags.Test(VehicleRailFlag::Stuck) == !resume);
	CHECK_FALSE(HasAcrossTunnelBridgeReservation(exit));
}

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "PBS - stopped simulated block retries require a usable own exit")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	const TileIndex entrance = TileXY(12, 12), exit = TileXY(21, 12);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	for (uint x = 13; x < 21; ++x) SetBridgeMiddle(TileXY(x, 12), Axis::X);
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeSignalSimulationExit(exit);
	SetTunnelBridgeSignalSimulationSpacing(entrance, 4);
	SetTunnelBridgeSignalSimulationSpacing(exit, 4);
	SetTunnelBridgeExitSignalState(exit, SignalState::Green);
	Place(slow, 12, 12);
	slow->track = TRACK_BIT_WORMHOLE;
	slow->x_pos = 16 * TILE_SIZE - 1;
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	slow->flags.Set(VehicleRailFlag::Stuck);
	slow->wait_counter = 20;
	slow->lookahead = std::make_unique<TrainReservationLookAhead>();
	auto &ahead = *slow->lookahead;
	ahead.reservation_end_tile = exit;
	ahead.reservation_end_trackdir = TRACKDIR_X_SW;
	ahead.reservation_end_position = 6 * TILE_SIZE;
	ahead.lookahead_end_position = ahead.reservation_end_position;
	bool resume = false;
	SECTION("exit booked by the stopped train") { resume = true; }
	SECTION("exit belongs to a closer train") {
		Place(fast, 12, 12);
		fast->track = TRACK_BIT_WORMHOLE;
		fast->x_pos += 7 * TILE_SIZE;
	}
	SECTION("waiting for a restriction") { slow->flags.Set(VehicleRailFlag::WaitingRestriction); }
	SECTION("no remaining distance") { ahead.reservation_end_position = ahead.current_position; }
	SECTION("lookahead alone is not a booking") {
		CHECK_FALSE(TryPathReserve(slow));
		CHECK(slow->flags.Test(VehicleRailFlag::Stuck));
		return;
	}
	REQUIRE(TryReserveRailTrack(exit, TRACK_X));
	const Train *owner = GetTrainForReservation(exit, TRACK_X);
	REQUIRE(owner != nullptr);
	CHECK(TryPathReserve(slow) == resume);
	CHECK(slow->flags.Test(VehicleRailFlag::Stuck) == !resume);
	CHECK(slow->wait_counter == (resume ? 0 : 20));
	CHECK(GetTrainForReservation(exit, TRACK_X) == owner);
}

TEST_CASE_METHOD(AutomaticYieldNativeLayoutFixture, "Automatic yield - removing bridge signals safely refreshes detector topology")
{
	const TileIndex entrance = TileXY(12,12), exit = TileXY(16,12);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	SetBridgeMiddle(TileXY(13,12), Axis::X);
	SetBridgeMiddle(TileXY(14,12), Axis::X);
	SetBridgeMiddle(TileXY(15,12), Axis::X);
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeSignalSimulationExit(exit);
	SECTION("remove a plain simulated signal") {
		REQUIRE(CmdRemoveSingleSignal(DoCommandFlag::Execute, entrance, TRACK_X, RemoveSignalFlags::NoRemoveRestricted).Succeeded());
		CHECK_FALSE(IsTunnelBridgeWithSignalSimulation(entrance));
		CHECK_FALSE(IsTunnelBridgeWithSignalSimulation(exit));
	}
	SECTION("notification after removal remains idempotent") {
		ClrTunnelBridgeSignalSimulationEntrance(entrance);
		ClrTunnelBridgeSignalSimulationExit(exit);
		AutoYieldSignalChanged(entrance, TRACK_X);
		AutoYieldSignalChanged(exit, TRACK_X);
		AutoYieldSignalChanged(entrance, TRACK_X);
		CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	}
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - ordinary bridges do not read simulated signal fields")
{
	if (GENERATE(false, true)) UseExitOnly();
	Register(slow); Register(medium);
	MakeRailBridgeRamp(TileXY(12,12), _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(TileXY(16,12), _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding));
	CHECK((Execute(slow,10,10).flags & TRPRF_DENY) != 0);
	SECTION("a foreign train in the bridge prevents proof") {
		Train *occupant=MakeActor(12,12,100);occupant->track=TRACK_BIT_WORMHOLE;
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	}
	SECTION("an unattributed bridge reservation prevents proof") {
		REQUIRE(TryReserveRailTrack(TileXY(12,12),TRACK_X));
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	}
	SECTION("signal simulation requires an empty unreserved span") {
		SetTunnelBridgeSignalSimulationEntrance(TileXY(12,12));
		SetTunnelBridgeSignalSimulationExit(TileXY(16,12));
		CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
		REQUIRE(TryReserveRailTrack(TileXY(12,12),TRACK_X));
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	}
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - reverse one way signals cannot prove an available siding")
{
	UseExitOnly();
	Register(slow); Register(medium);
	const uint x = GENERATE(17u, 19u);
	const SignalType type = GENERATE(SignalType::Block, SignalType::PathOneWay);
	BackSignal(x, type);
	CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding));
	CHECK((Execute(slow,10,10).flags & TRPRF_DENY) == 0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - reverse passable PBS preserves existing back face restrictions")
{
	UseExitOnly();
	Register(slow); Register(medium);
	const uint x = GENERATE(17u, 19u);
	BackSignal(x, SignalType::Path);
	bool denied = false;
	SECTION("plain reverse PBS") {}
	SECTION("reverse PBS denies its facing direction") {
		denied = true;
		auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(x,12), TRACK_X), true);
		TraceRestrictInstructionItem deny{}; deny.SetType(TRIT_PF_DENY);
		program->items = {deny.AsProgramItem()};
		REQUIRE(program->Validate().Succeeded());
		InvalidateAutoYieldAreas(); UpdateAutoYieldAreas();
	}
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding) == !denied);
	CHECK(((Execute(slow,10,10).flags & TRPRF_DENY) != 0) == !denied);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - exit markers require one signal face in the departure direction")
{
	UseExitOnly();
	Register(slow); Register(medium);
	SECTION("exit faces the wrong way") { SetPresentSignals(TileXY(18,12), SignalAlongTrackdir(TRACKDIR_X_NE)); }
	SECTION("exit has both faces") { SetPresentSignals(TileXY(18,12), SignalAlongTrackdir(TRACKDIR_X_NE) | SignalAlongTrackdir(TRACKDIR_X_SW)); }
	InvalidateAutoYieldAreas(); UpdateAutoYieldAreas();
	CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::FreeSiding));
	CHECK((Execute(slow,10,10).flags & TRPRF_DENY) == 0);
	CHECK((Execute(slow,18,12).flags & TRPRF_WAIT_AT_PBS) == 0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - an empty alternative siding avoids unnecessary evacuation")
{
	const bool exit_only = GENERATE(false, true);
	if (exit_only) UseExitOnly();
	UpperSiding(exit_only);
	Register(slow); Register(medium); Register(fast);
	Place(medium,14,12);
	Execute(medium,exit_only ? 18 : 10,12,TRPISP_ACQUIRE);
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(medium,18,12).flags & TRPRF_WAIT_AT_PBS) != 0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - a train past the fork must not evict a siding occupant")
{
	const bool exit_only = GENERATE(false, true);
	if (exit_only) UseExitOnly();
	Register(slow); Register(medium); Register(fast);
	Place(medium,14,12); Execute(medium,exit_only ? 18 : 10,12,TRPISP_ACQUIRE);
	Place(slow,9,10);
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(medium,18,12).flags & TRPRF_WAIT_AT_PBS) != 0);
	CHECK((Execute(slow,10,10).flags & TRPRF_WAIT_AT_PBS) == 0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - evacuation cannot cut ahead of a faster train already passing")
{
	const uint fast_x = GENERATE(9u, 12u);
	Register(slow); Register(medium); Register(fast);
	Train *rear = MakeActor(4,10,220); Register(rear);
	Place(fast,fast_x,10);
	Place(medium,14,12); Execute(medium,10,12,TRPISP_ACQUIRE);
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(medium,18,12).flags & TRPRF_WAIT_AT_PBS) != 0);
	Execute(fast,27,10,TRPISP_RELEASE_BACK);
	Place(fast,30,10);
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - eviction requires an eligible unblocked incoming route")
{
	const bool exit_only = GENERATE(false, true);
	if (exit_only) UseExitOnly();
	Register(slow); Register(medium); Register(fast);
	bool common_route = true;
	Place(medium,14,12); Execute(medium,exit_only ? 18 : 10,12,TRPISP_ACQUIRE);
	SECTION("another train blocks the incoming branch") {
		Train *blocker = MakeActor(12,12,30); blocker->vehstatus.Set(VehState::Stopped);
	}
	SECTION("ordinary restriction denies the incoming branch") {
		BackSignal(11,SignalType::Path);
		auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(11,12),TRACK_X),true);
		TraceRestrictInstructionItem deny{}; deny.SetType(TRIT_PF_DENY);
		program->items = {deny.AsProgramItem()};
		REQUIRE(program->Validate().Succeeded());
		InvalidateAutoYieldAreas(); UpdateAutoYieldAreas();
	}
	SECTION("incoming train cannot fit") { slow->gcache.cached_total_length = 20 * TILE_SIZE; }
	SECTION("only the departing train can use the rail type after the merge") {
		common_route = false;
		medium->railtypes.Set(RAILTYPE_ELECTRIC);
		medium->compatible_railtypes.Set(RAILTYPE_ELECTRIC);
		MakeRailNormal(TileXY(23,10),_current_company,TRACK_BIT_X,RAILTYPE_ELECTRIC);
	}
	SECTION("outgoing route is occupied") {
		Train *blocker = MakeActor(22,10,30); blocker->vehstatus.Set(VehState::Stopped);
	}
	GameRandomSeedChecker random_checker;
	const auto members = membership->occupants;
	auto *lane = Resource(MakeTraceRestrictRefId(TileXY(exit_only ? 18 : 10,12),TRACK_X));
	REQUIRE(lane != nullptr);
	const auto claims = lane->occupants;
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK(((Execute(medium,18,12).flags & TRPRF_WAIT_AT_PBS) != 0) == common_route);
	CHECK(membership->occupants == members);
	CHECK(lane->occupants == claims);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - a departure proposal never releases live reservations or lane claims")
{
	const bool exit_only = GENERATE(false, true);
	if (exit_only) UseExitOnly();
	Register(slow); Register(medium); Register(fast);
	Place(medium,14,12); Execute(medium,exit_only ? 18 : 10,12,TRPISP_ACQUIRE);
	REQUIRE(TryReserveRailTrack(TileXY(14,12),TRACK_X));
	REQUIRE(GetTrainForReservation(TileXY(14,12),TRACK_X) == medium);
	const auto members = membership->occupants;
	auto *lane = Resource(MakeTraceRestrictRefId(TileXY(exit_only ? 18 : 10,12),TRACK_X));
	REQUIRE(lane != nullptr);
	const auto claims = lane->occupants;
	GameRandomSeedChecker random_checker;
	for (uint i = 0; i < 8; i++) {
		CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
		CHECK((Execute(slow,10,10).flags & TRPRF_WAIT_AT_PBS) != 0);
		CHECK(GetReservedTrackbits(TileXY(14,12)) == TRACK_BIT_X);
		CHECK(membership->occupants == members);
		CHECK(lane->occupants == claims);
	}
	CHECK(random_checker.Check());
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - only the selected incoming train waits for the departure proposal")
{
	Register(slow); Register(medium); Register(fast);
	Place(slow,9,10);
	Train *incoming = MakeActor(7,10,80); Register(incoming);
	Place(medium,14,12); Execute(medium,10,12,TRPISP_ACQUIRE);
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(incoming,10,10).flags & TRPRF_WAIT_AT_PBS) != 0);
	CHECK((Execute(slow,10,10).flags & TRPRF_WAIT_AT_PBS) == 0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - existing membership survives incomplete downstream roles")
{
	UseExitOnly(); Register(slow); Register(medium);
	SECTION("only exit becomes double faced") {
		SetPresentSignals(TileXY(18,12),SignalAlongTrackdir(TRACKDIR_X_NE) | SignalAlongTrackdir(TRACKDIR_X_SW));
	}
	SECTION("main marker is removed") {
		GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(10,10),TRACK_X),false)->items.clear();
	}
	SECTION("exit marker is removed") {
		GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X),false)->items.clear();
	}
	InvalidateAutoYieldAreas(); UpdateAutoYieldAreas();
	GameRandomSeedChecker random_checker;
	Register(slow); Register(medium);
	CHECK(membership->IsOccupant(slow->index));
	CHECK(membership->IsOccupant(medium->index));
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK((Execute(slow,18,12).flags & TRPRF_WAIT_AT_PBS) == 0);
	Execute(slow,27,10,TRPISP_RELEASE_BACK);
	CHECK_FALSE(membership->IsOccupant(slow->index));
	CHECK(membership->IsOccupant(medium->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - a dirty registry defers new reservation registration until rebuilt")
{
	InvalidateAutoYieldAreas();
	Execute(slow,3,10,TRPISP_ACQUIRE_TEMP_STATE);
	CHECK(membership->occupants.empty());
	Register(slow);
	CHECK_FALSE(membership->IsOccupant(slow->index));
	UpdateAutoYieldAreas();
	Register(slow);
	CHECK(membership->IsOccupant(slow->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - multiple approach markers keep their shared area active")
{
	UseExitOnly();
	Marker(5,10,AutoYieldRole::Approach);
	Register(slow); Register(medium);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,10,10).flags & TRPRF_DENY) != 0);
	const auto members = membership->occupants;
	Execute(slow,5,10,TRPISP_RELEASE_FRONT);
	Execute(medium,5,10,TRPISP_RELEASE_FRONT);
	CHECK(membership->occupants == members);
	Execute(slow,18,12,TRPISP_PBS_RES_END_ACQUIRE);
	CHECK((Execute(medium,3,10).flags & TRPRF_WAIT_AT_PBS) == 0);
	CHECK((Execute(medium,5,10).flags & TRPRF_WAIT_AT_PBS) == 0);
	CHECK((Execute(fast,5,10).flags & TRPRF_WAIT_AT_PBS) == 0);
	Execute(slow,27,10,TRPISP_RELEASE_BACK);
	CHECK_FALSE(membership->IsOccupant(slow->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - multiple approach thresholds use the strictest value independent of tile order")
{
	const bool strict_first = GENERATE(false, true);
	Marker(3,10,AutoYieldRole::Approach,membership->index.base(),(strict_first ? 50u : 5u) << 16);
	Marker(5,10,AutoYieldRole::Approach,membership->index.base(),(strict_first ? 5u : 50u) << 16);
	medium->vcache.cached_max_speed = 140;
	Register(slow); Register(medium);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster));
	Register(fast);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - repeated approach crossings never consume another capacity slot")
{
	Marker(5,10,AutoYieldRole::Approach);
	membership->max_occupancy = 1;
	Register(slow);
	Execute(slow,5,10,TRPISP_RELEASE_FRONT);
	CHECK(membership->occupants.size() == 1);
	CHECK((Execute(medium,5,10).flags & TRPRF_WAIT_AT_PBS) != 0);
	Execute(medium,5,10,TRPISP_RELEASE_FRONT);
	CHECK_FALSE(membership->IsOccupant(medium->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

class AutomaticYieldPlatformFixture : public AutomaticYieldFixture {
protected:
	Station *platform_station = nullptr;
	Station *passing_target = nullptr;
	~AutomaticYieldPlatformFixture() { _station_pool.CleanPool(); }
	void SetupPlatform(bool exit_only)
	{
		if (exit_only) UseExitOnly();
		UpperSiding(exit_only);
		platform_station = Station::Create(TileXY(11,12));
		platform_station->owner = _current_company;
		platform_station->facilities = {StationFacility::Train};
		platform_station->train_station = TileArea(platform_station->xy, 5, 1);
		platform_station->rect.BeforeAddTile(platform_station->xy, StationRect::ADD_FORCE);
		platform_station->rect.BeforeAddTile(TileXY(15,12), StationRect::ADD_FORCE);
		for (uint x = 11; x <= 15; x++) MakeRailStation(TileXY(x,12),_current_company,platform_station->index,Axis::X,0,RAILTYPE_RAIL);
		Marker(18,12,AutoYieldRole::Exit,membership->index.base(),TEST_YIELD_CONFIG | AUTO_YIELD_PLATFORM);
	}
	void PassStation(Train *v)
	{
		/* A train passing this platform heads to a real station beyond Clear;
		 * naming the siding's own station would require it to use that siding. */
		if (passing_target == nullptr) {
			passing_target = Station::Create(TileXY(35,10)); passing_target->owner=_current_company;
			passing_target->facilities={StationFacility::Train}; passing_target->train_station=TileArea(passing_target->xy,4,1);
			for(uint x=35;x<=38;x++)MakeRailStation(TileXY(x,10),_current_company,passing_target->index,Axis::X,0,RAILTYPE_RAIL);
		}
		v->current_order.MakeGoToStation(passing_target->index);
		v->current_order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
	}
};

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - passing trains prefer a usable ordinary siding")
{
	const bool exit_only = GENERATE(false,true);
	SetupPlatform(exit_only);
	PassStation(slow); Register(slow); Register(medium);
	GameRandomSeedChecker random_checker;
	const auto platform = Execute(slow,exit_only ? 18 : 10,12);
	CHECK((platform.flags & TRPRF_DENY) != 0);
	CHECK((Execute(slow,exit_only ? 18 : 10,8).flags & TRPRF_DENY) == 0);
	CHECK((Execute(slow,10,10).flags & TRPRF_DENY) != 0);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - platform fallback does not wait for an unusable ordinary siding")
{
	const bool exit_only = GENERATE(false,true);
	SetupPlatform(exit_only);
	PassStation(slow); Register(slow); Register(medium);
	SECTION("ordinary siding occupied") { Place(fast,14,8); fast->vehstatus.Set(VehState::Stopped); }
	SECTION("ordinary siding claimed") {
		auto *lane = Resource(MakeTraceRestrictRefId(TileXY(exit_only ? 18 : 10,8),TRACK_X));
		REQUIRE(lane != nullptr); REQUIRE(lane->Occupy(fast));
	}
	SECTION("ordinary siding blocked by reverse one way signal") {
		Marker(14,8,AutoYieldRole::Approach,INVALID_TRACE_RESTRICT_SLOT_ID.base());
		GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(14,8),TRACK_X),false)->items.clear();
		SetPresentSignals(TileXY(14,8),SignalAlongTrackdir(TRACKDIR_X_NE));
		SetSignalType(TileXY(14,8),TRACK_X,SignalType::PathOneWay);
		InvalidateAutoYieldAreas(); UpdateAutoYieldAreas();
	}
	CHECK((Execute(slow,exit_only ? 18 : 10,12).flags & TRPRF_DENY) == 0);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - scheduled stops and coupling destinations remain eligible")
{
	const bool exit_only = GENERATE(false,true);
	SetupPlatform(exit_only);
	Register(slow); Register(medium);
	SECTION("scheduled station stop") { slow->current_order.MakeGoToStation(platform_station->index); }
	SECTION("intermediate stop is allowed") { slow->current_order.MakeGoToStation(StationID{123}); slow->current_order.SetNonStopType(ONSF_STOP_EVERYWHERE); }
	SECTION("coupling target") { slow->current_order.MakeGoToCouple(); }
	SECTION("waiting for coupling") { slow->current_order.MakeWaitCouple(); }
	CHECK((Execute(slow,exit_only ? 18 : 10,12).flags & TRPRF_DENY) == 0);
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - a committed platform route is not rejected after ordinary capacity frees")
{
	const bool exit_only = GENERATE(false,true);
	SetupPlatform(exit_only);
	PassStation(slow); Register(slow); Register(medium);
	Place(fast,14,8); fast->vehstatus.Set(VehState::Stopped);
	Execute(slow,exit_only ? 18 : 10,12,TRPISP_ACQUIRE);
	REQUIRE(Resource(MakeTraceRestrictRefId(TileXY(exit_only ? 18 : 10,12),TRACK_X))->IsOccupant(slow->index));
	Place(fast,30,10);
	CHECK((Execute(slow,18,12).flags & TRPRF_DENY) == 0);
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - station work cannot freeze ordinary traffic or incoming coupling")
{
	const bool exit_only = GENERATE(false,true);
	SetupPlatform(exit_only);
	Register(slow); Register(medium);
	Place(medium,14,12);
	Execute(medium,exit_only ? 18 : 10,12,TRPISP_ACQUIRE);
	medium->last_station_visited = platform_station->index;
	SECTION("full load") { medium->current_order.MakeLoading(true); medium->current_order.SetLoadType(OrderLoadType::FullLoad); }
	SECTION("waiting coupling") { medium->current_order.MakeWaitCouple(); }
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK((Execute(fast,3,10).flags & TRPRF_WAIT_AT_PBS) == 0);
	Register(fast);
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK(membership->IsOccupant(medium->index));
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(exit_only ? 18 : 10,12),TRACK_X))->IsOccupant(medium->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - an unclaimed loading train is identified on its actual platform")
{
	SetupPlatform(true);
	Register(slow); Register(medium);
	Place(medium,14,12);
	medium->last_station_visited = platform_station->index;
	medium->current_order.MakeLoading(true);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK((Execute(fast,3,10).flags & TRPRF_WAIT_AT_PBS) == 0);
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - marking one platform does not change unmarked tracks at the same station")
{
	SetupPlatform(true);
	platform_station->train_station = TileArea(TileXY(11,8),5,5);
	platform_station->rect.BeforeAddTile(TileXY(14,8),StationRect::ADD_FORCE);
	MakeRailStation(TileXY(14,8),_current_company,platform_station->index,Axis::X,0,RAILTYPE_RAIL);
	Register(slow); Register(medium);
	Place(medium,14,8);
	Execute(medium,18,8,TRPISP_ACQUIRE);
	medium->last_station_visited = platform_station->index;
	medium->current_order.MakeLoading(true);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK((Execute(fast,3,10).flags & TRPRF_WAIT_AT_PBS) == 0);
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - authoritative commands preserve slot IDs and normalise lane flags")
{
	SetupPlatform(true);
	const TileIndex tile = TileXY(18,12);
	const auto ref = MakeTraceRestrictRefId(tile,TRACK_X);
	const uint32_t config = TEST_YIELD_CONFIG | AUTO_YIELD_PLATFORM;
	REQUIRE(CmdProgramSignalTraceRestrict({},tile,TRACK_X,TRDCT_MODIFY_DUAL_ITEM,0,TEST_YIELD_CONFIG,"").Succeeded());
	CHECK(GetTraceRestrictProgram(ref,false)->items[1].base() == config);
	REQUIRE(CmdProgramSignalTraceRestrict(DoCommandFlag::Execute,tile,TRACK_X,TRDCT_MODIFY_DUAL_ITEM,0,TEST_YIELD_CONFIG,"").Succeeded());
	CHECK(GetTraceRestrictProgram(ref,false)->items[1].base() == TEST_YIELD_CONFIG);
	REQUIRE(CmdProgramSignalTraceRestrict(DoCommandFlag::Execute,tile,TRACK_X,TRDCT_MODIFY_DUAL_ITEM,0,config,"").Succeeded());
	CHECK(GetTraceRestrictProgram(ref,false)->items[1].base() == config);
	CHECK(TraceRestrictInstructionItem(GetTraceRestrictProgram(ref,false)->items[0].base()).GetValueAsSlot() == membership->index);
	TraceRestrictInstructionItem approach(GetTraceRestrictProgram(ref,false)->items[0].base());
	approach.SetAuxField(to_underlying(AutoYieldRole::Approach));
	REQUIRE(CmdProgramSignalTraceRestrict(DoCommandFlag::Execute,tile,TRACK_X,TRDCT_MODIFY_ITEM,0,approach.base(),"").Succeeded());
	CHECK((GetTraceRestrictProgram(ref,false)->items[1].base() & AUTO_YIELD_PLATFORM) == 0);
	CHECK(CmdProgramSignalTraceRestrict({},tile,TRACK_X,TRDCT_MODIFY_DUAL_ITEM,0,config,"").Failed());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - a long train with its front beyond the platform can finish station work")
{
	SetupPlatform(true);
	Register(slow); Register(medium);
	Place(medium,19,12);
	Train *rear = MakeTrain(); medium->SetNext(rear);
	rear->owner = _current_company; rear->track = TRACK_BIT_X; rear->direction = Direction::SW;
	Place(rear,14,12);
	medium->last_station_visited = platform_station->index;
	medium->current_order.MakeLoading(true);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK((Execute(fast,3,10).flags & TRPRF_WAIT_AT_PBS) == 0);
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - program copying retains the platform option")
{
	SetupPlatform(true);
	REQUIRE(CmdProgramSignalTraceRestrictMgmt(DoCommandFlag::Execute,TileXY(18,8),TRACK_X,TRMDCT_PROG_COPY,TileXY(18,12),TRACK_X).Succeeded());
	auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(18,8),TRACK_X),false);
	REQUIRE(program != nullptr);
	CHECK((program->items[1].base() & AUTO_YIELD_PLATFORM) != 0);
	CHECK(program->Validate().Succeeded());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - complex alternatives cannot consume the budget needed for safe waiting")
{
	SetupPlatform(true);
	PassStation(slow); Register(slow); Register(medium);
	Place(fast,14,8); fast->vehstatus.Set(VehState::Stopped);
	for (uint y = 20; y <= 56; y += 4) {
		for (uint x = 1; x <= 60; x++) {
			MakeRailNormal(TileXY(x,y),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
			MakeRailNormal(TileXY(x,y-2),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		}
		MakeRailNormal(TileXY(1,y),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(1,y-1),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(1,y-2),_current_company,TRACK_BIT_LOWER,RAILTYPE_RAIL);
		Marker(60,y,AutoYieldRole::Exit);
	}
	const auto result = Execute(slow,18,12,TRPISP_PBS_RES_END_ACQUIRE);
	CHECK((result.flags & TRPRF_WAIT_AT_PBS) != 0);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X))->IsOccupant(slow->index));
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - unknown legacy platform geometry cannot force station work to vacate")
{
	SetupPlatform(false);
	GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X),false)->items.clear();
	Marker(24,10,AutoYieldRole::Exit,membership->index.base(),TEST_YIELD_CONFIG | AUTO_YIELD_PLATFORM);
	Register(slow); Register(medium); Register(fast);
	Train *blocker = MakeActor(14,8,30); blocker->vehstatus.Set(VehState::Stopped);
	Place(medium,14,12); Execute(medium,10,12,TRPISP_ACQUIRE);
	medium->last_station_visited = platform_station->index;
	medium->current_order.MakeLoading(true);
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(slow,10,10).flags & TRPRF_WAIT_AT_PBS) == 0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - Wangjia detector does not close behind an occupied siding")
{
	const bool exit_only = GENERATE(false, true);
	if (exit_only) UseExitOnly();
	Register(slow); Register(medium);
	Place(slow,14,12);
	Execute(slow,exit_only ? 18 : 10,12,TRPISP_ACQUIRE);
	auto *lane = Resource(MakeTraceRestrictRefId(TileXY(exit_only ? 18 : 10,12),TRACK_X));
	REQUIRE(lane->IsOccupant(slow->index));
	Place(fast,2,10);
	GameRandomSeedChecker random_checker;
	SECTION("capacity available: a new fast train may enter") {
		CHECK((Execute(fast,3,10).flags & TRPRF_WAIT_AT_PBS) == 0);
		TraceRestrictSlotTemporaryState temporary; temporary.PushToChangeStack();
		CHECK((Execute(fast,3,10,TRPISP_ACQUIRE_TEMP_STATE).flags & TRPRF_WAIT_AT_PBS) == 0);
		CHECK(membership->IsOccupant(fast->index));
		temporary.PopFromChangeStackApplyTemporaryChanges(fast);
		Execute(fast,3,10,TRPISP_RELEASE_FRONT);
		CHECK(membership->IsOccupant(fast->index));
	}
	SECTION("capacity available: admission does not depend on speed") {
		fast->vcache.cached_max_speed = 80;
		CHECK((Execute(fast,3,10).flags & TRPRF_WAIT_AT_PBS) == 0);
	}
	SECTION("full source still stops new trains") {
		membership->max_occupancy = 2;
		CHECK((Execute(fast,3,10).flags & TRPRF_WAIT_AT_PBS) != 0);
		Execute(fast,3,10,TRPISP_RELEASE_FRONT);
		CHECK_FALSE(membership->IsOccupant(fast->index));
		CHECK((Execute(medium,3,10).flags & TRPRF_WAIT_AT_PBS) == 0);
	}
	CHECK(lane->IsOccupant(slow->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - a needed fallback ignores numeric penalties without bypassing safety")
{
	const bool exit_only = GENERATE(false,true);
	SetupPlatform(exit_only);
	PassStation(slow); Register(slow); Register(medium);
	Place(fast,14,8); fast->vehstatus.Set(VehState::Stopped);
	const uint x = exit_only ? 18 : 10;
	auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(x,12),TRACK_X),false);
	TraceRestrictInstructionItem penalty{0}; penalty.SetType(TRIT_PF_PENALTY); penalty.SetValue(60000);
	program->items.insert(program->items.begin(),penalty.AsProgramItem());
	program->items.push_back(penalty.AsProgramItem());
	REQUIRE(program->Validate().Succeeded());
	GameRandomSeedChecker random_checker;
	SECTION("slow train must use the safe empty platform despite penalties on both sides of the marker") {
		CHECK((Execute(slow,10,10).flags & TRPRF_DENY) != 0);
		const auto out = Execute(slow,x,12);
		CHECK(out.penalty == 0);
		CHECK((out.flags & TRPRF_DENY) == 0);
	}
	SECTION("unnecessary or unregistered diversions retain penalties") {
		medium->vcache.cached_max_speed = 100;
		CHECK(Execute(slow,x,12).penalty == 120000);
		membership->Vacate(slow);
		CHECK(Execute(slow,x,12).penalty == 120000);
	}
	SECTION("ordinary space retains ordinary preference") {
		Place(fast,30,10);
		const auto out = Execute(slow,x,12);
		CHECK((out.flags & TRPRF_DENY) != 0);
		CHECK(out.penalty == 120000);
	}
	SECTION("short platform cannot gain preference") {
		slow->gcache.cached_total_length = 40 * TILE_SIZE;
		CHECK(Execute(slow,x,12).penalty == 120000);
		CHECK((Execute(slow,10,10).flags & TRPRF_DENY) == 0);
	}
	SECTION("occupied platform is protected") {
		Train *blocker = MakeActor(13,12,80); blocker->vehstatus.Set(VehState::Stopped);
		CHECK(Execute(slow,x,12).penalty == 120000);
		CHECK((Execute(slow,10,10).flags & TRPRF_DENY) == 0);
	}
	SECTION("claimed platform is protected") {
		auto *lane = Resource(MakeTraceRestrictRefId(TileXY(x,12),TRACK_X));
		REQUIRE(lane->Occupy(fast));
		CHECK(Execute(slow,x,12).penalty == 120000);
		CHECK((Execute(slow,10,10).flags & TRPRF_DENY) == 0);
	}
	SECTION("an occupied shared departure still allows safe parking") {
		Train *blocker = MakeActor(25,10,80); blocker->vehstatus.Set(VehState::Stopped);
		CHECK(Execute(slow,x,12).penalty == 120000);
		CHECK((Execute(slow,10,10).flags & TRPRF_DENY) != 0);
	}
	SECTION("physical parking occupancy cannot justify forcing the platform") {
		Train *blocker = MakeActor(14,12,80); blocker->vehstatus.Set(VehState::Stopped);
		CHECK((Execute(slow,10,10).flags & TRPRF_DENY) == 0);
	}
	SECTION("mandatory station and coupling tasks keep their own rules") {
		slow->current_order.MakeGoToStation(platform_station->index);
		CHECK(Execute(slow,x,12).penalty == 120000);
		slow->current_order.MakeGoToCouple();
		CHECK(Execute(slow,x,12).penalty == 120000);
	}
	SECTION("global switch disables the cost override") {
		_settings_game.vehicle.automatic_yield = false;
		CHECK(Execute(slow,x,12).penalty == 120000);
	}
	SECTION("explicit deny remains authoritative") {
		TraceRestrictInstructionItem deny{0}; deny.SetType(TRIT_PF_DENY);
		program->items.push_back(deny.AsProgramItem());
		REQUIRE(program->Validate().Succeeded());
		CHECK((Execute(slow,x,12).flags & TRPRF_DENY) != 0);
	}
	SECTION("explicit PBS waiting is not cancelled") {
		TraceRestrictInstructionItem wait{0}; wait.SetType(TRIT_WAIT_AT_PBS);
		program->items.push_back(wait.AsProgramItem());
		REQUIRE(program->Validate().Succeeded());
		CHECK((Execute(slow,x,12).flags & TRPRF_WAIT_AT_PBS) != 0);
	}
	CHECK(random_checker.Check());
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldWideFixture, "Automatic yield - Dezhou main admission and evacuation share their route proofs")
{
	const bool exit_only = GENERATE(false,true);
	for (const auto &[x,y] : {std::pair{10,10},{10,12},{18,12},{27,10}}) {
		auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(x,y),TRACK_X),false);
		REQUIRE(program != nullptr); program->items.clear(); REQUIRE(program->Validate().Succeeded());
	}
	for (uint x=1; x<=240; x++) MakeRailNormal(TileXY(x,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	for (uint x=208; x<=220; x++) MakeRailNormal(TileXY(x,12),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(208,10),_current_company,TRACK_BIT_X|TRACK_BIT_RIGHT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(208,11),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(208,12),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(220,12),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(220,11),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(220,10),_current_company,TRACK_BIT_X|TRACK_BIT_LOWER,RAILTYPE_RAIL);
	Marker(3,10,AutoYieldRole::Approach);
	Marker(210,10,AutoYieldRole::Main);
	if (!exit_only) Marker(210,12,AutoYieldRole::Siding);
	Marker(218,12,AutoYieldRole::Exit);
	Marker(227,10,AutoYieldRole::Clear);
	SB(_m[TileXY(233,10)].m5,6,2,to_underlying(RailTileType::Signals));
	SetPresentSignals(TileXY(233,10),SignalAlongTrackdir(TRACKDIR_X_SW));
	SetSignalType(TileXY(233,10),TRACK_X,SignalType::Path);
	Place(slow,30,10); Place(medium,214,12); Place(fast,1,10);
	Register(slow); Register(medium); Register(fast);
	Execute(medium,exit_only ? 218 : 210,12,TRPISP_ACQUIRE);
	REQUIRE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	GameRandomSeedChecker random_checker;
	const auto main=Execute(slow,210,10);
	CHECK((main.flags&TRPRF_WAIT_AT_PBS)!=0);
	CHECK((main.flags&TRPRF_PBS_RES_END_WAIT)!=0);
	CHECK_FALSE(IsWaitingPositionFreeTraceRestrictExecute(GetExistingTraceRestrictProgram(TileXY(210,10),TRACK_X),slow,TileXY(210,10),TRACKDIR_X_SW));
	CHECK((main.flags&TRPRF_DENY)==0); // Wait for the selected departure; do not force entry into an occupied siding.
	CHECK((Execute(medium,218,12).flags&TRPRF_WAIT_AT_PBS)==0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldWideFixture, "Automatic yield turnover - equal speed distance boundary is thirty-two route tiles")
{
	const bool exit_only = GENERATE(false,true);
	for (const auto &[x,y] : {std::pair{10,10},{10,12},{18,12},{27,10}}) {
		auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(x,y),TRACK_X),false);
		REQUIRE(program != nullptr); program->items.clear(); REQUIRE(program->Validate().Succeeded());
	}
	for (uint x=1; x<=240; x++) MakeRailNormal(TileXY(x,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	for (uint x=208; x<=220; x++) MakeRailNormal(TileXY(x,12),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(208,10),_current_company,TRACK_BIT_X|TRACK_BIT_RIGHT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(208,11),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(208,12),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(220,12),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(220,11),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(220,10),_current_company,TRACK_BIT_X|TRACK_BIT_LOWER,RAILTYPE_RAIL);
	Marker(3,10,AutoYieldRole::Approach);
	Marker(210,10,AutoYieldRole::Main);
	if (!exit_only) Marker(210,12,AutoYieldRole::Siding);
	Marker(218,12,AutoYieldRole::Exit);
	Marker(227,10,AutoYieldRole::Clear);
	const bool near=GENERATE(false,true);
	SB(_m[TileXY(233,10)].m5,6,2,to_underlying(RailTileType::Signals));
	SetPresentSignals(TileXY(233,10),SignalAlongTrackdir(TRACKDIR_X_SW));
	SetSignalType(TileXY(233,10),TRACK_X,SignalType::Path);
	slow->vcache.cached_max_speed=medium->vcache.cached_max_speed=100;
	Place(slow,near?180:179,10);Place(medium,214,12);Place(fast,80,10);fast->cur_speed=20;
	Register(slow);Register(medium);Register(fast);
	Execute(medium,exit_only?218:210,12,TRPISP_ACQUIRE);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate)==!near);
	/* Turnover has the 32-tile boundary, but this remote express cannot
	 * justify withholding an ordinary safe departure. */
	CHECK((Execute(medium,218,12).flags&TRPRF_WAIT_AT_PBS)==0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield turnover - equal nearby trains move only to break a confirmed stopped queue")
{
	slow->vcache.cached_max_speed=medium->vcache.cached_max_speed=100;
	Register(slow);Register(medium);Register(fast);
	Place(medium,14,12);Execute(medium,10,12,TRPISP_ACQUIRE);
	bool may_turn=true;
	SECTION("stopped follower physically blocked behind the stopped arrival") { }
	SECTION("priority follower is still moving") { fast->cur_speed=20;may_turn=false; }
	SECTION("incoming train is still moving") { slow->cur_speed=20;may_turn=false; }
	SECTION("siding train is slower than incoming") { medium->vcache.cached_max_speed=80;may_turn=false; }
	SECTION("siding train is still carrying out a coupling wait") { medium->current_order.MakeWaitCouple();may_turn=false; }
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate)==may_turn);
	CHECK(((Execute(medium,18,12).flags&TRPRF_WAIT_AT_PBS)==0)==may_turn);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield turnover - highest design speed precedes passenger preference")
{
	UpperSiding(false);
	Train *passenger=MakeActor(14,8,120);
	AutoRestoreBackup passenger_class(CargoSpec::Get(0)->classes,CargoClasses{CargoClass::Passengers});
	AutoRestoreBackup freight_class(CargoSpec::Get(1)->classes,CargoClasses{CargoClass::Bulk});
	passenger->cargo_type=CargoType{0};passenger->cargo_cap=10;
	medium->cargo_type=CargoType{1};medium->cargo_cap=10;
	Train *expected=medium;
	SECTION("a slower passenger cannot precede a faster safe freight departure") { }
	SECTION("fastest passenger among passenger candidates leaves") { medium->cargo_type=CargoType{0};expected=medium; }
	SECTION("passenger slower than incoming cannot be selected") { slow->vcache.cached_max_speed=140;expected=medium; }
	Register(slow);Register(medium);Register(fast);Register(passenger);
	Place(medium,14,12);Execute(medium,10,12,TRPISP_ACQUIRE);Execute(passenger,10,8,TRPISP_ACQUIRE);
	fast->cur_speed=20;
	DistantExpress(fast);

	CAPTURE(expected->index, slow->vcache.cached_max_speed, medium->vcache.cached_max_speed, passenger->vcache.cached_max_speed);
	CHECK(EvaluateAutoYield(expected,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK_FALSE(EvaluateAutoYield(expected==medium?passenger:medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield full lanes - the closest conflicting arrival precedes a slower train farther ahead")
{
	AutoRestoreBackup<int8_t> debug(_debug_levels[size_t(DebugLevelID::yapf)], std::getenv("PXP_YIELD_TEST_DEBUG") ? 7 : _debug_levels[size_t(DebugLevelID::yapf)]);
	UpperSiding(false);
	Train *occupant=MakeActor(14,8,180),*nearest=MakeActor(6,10,140);
	Register(slow);Register(medium);Register(fast);Register(occupant);Register(nearest);
	Place(medium,14,12);Execute(medium,10,12,TRPISP_ACQUIRE);Execute(occupant,10,8,TRPISP_ACQUIRE);
	DistantExpress(fast);fast->cur_speed=40;
	const auto farther=Execute(slow,10,10),closer=Execute(nearest,10,10);
	CHECK((farther.flags&TRPRF_WAIT_AT_PBS)==0);
	CHECK((closer.flags&TRPRF_WAIT_AT_PBS)==0); // Its actual ingress is still occupied by the front train.
	Place(slow,30,10);Execute(slow,27,10,TRPISP_RELEASE_BACK);
	CHECK((Execute(nearest,10,10).flags&TRPRF_WAIT_AT_PBS)!=0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield full lanes - an arrival as fast as the fastest occupant retains the main exception")
{
	UpperSiding(false);
	Train *other=MakeActor(14,8,100);
	slow->vcache.cached_max_speed=160;
	Register(slow);Register(medium);Register(fast);Register(other);
	Place(medium,14,12);Execute(medium,10,12,TRPISP_ACQUIRE);Execute(other,10,8,TRPISP_ACQUIRE);
	DistantExpress(fast);fast->cur_speed=40;
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK_FALSE(EvaluateAutoYield(other,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(slow,10,10).flags&TRPRF_WAIT_AT_PBS)==0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield full lanes - equal design speeds release the farthest safe occupant")
{
	UpperSiding(false);
	Train *ahead=MakeActor(15,8,100);
	medium->vcache.cached_max_speed=100;
	Register(slow);Register(medium);Register(fast);Register(ahead);
	Place(medium,14,12);Execute(medium,10,12,TRPISP_ACQUIRE);Execute(ahead,10,8,TRPISP_ACQUIRE);
	medium->cur_speed=80;DistantExpress(fast);fast->cur_speed=40;
	CHECK(EvaluateAutoYield(ahead,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield split exits - only proven independent corridors relax priority")
{
	for (uint x=1; x<=40; x++) MakeRailNormal(TileXY(x,20),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Marker(3,20,AutoYieldRole::Approach); Marker(10,20,AutoYieldRole::Main); Marker(27,20,AutoYieldRole::Clear);
	Place(slow,9,10); Place(fast,7,20);
	Register(slow); Register(fast);
	[[maybe_unused]] bool independent = true;
	bool confirmed_conflict = false;
	SECTION("separate directed exits do not create a speed wait") { }
	SECTION("a waiting siding can leave toward its separate exit") { Place(slow,14,12); }
	SECTION("an unresolved split preserves the original waiting rule") {
		MakeRailNormal(TileXY(15,20),_current_company,TRACK_BIT_X|TRACK_BIT_RIGHT,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(15,21),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(15,22),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
		independent=false;
	}
	SECTION("an owned PBS branch resolves the split without running pathfinding") {
		MakeRailNormal(TileXY(15,20),_current_company,TRACK_BIT_X|TRACK_BIT_RIGHT,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(15,21),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(15,22),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
		for(uint x=7;x<=27;x++)REQUIRE(TryReserveRailTrack(TileXY(x,20),TRACK_X));
	}
	SECTION("an unowned reserved branch is not a route decision") {
		MakeRailNormal(TileXY(15,20),_current_company,TRACK_BIT_X|TRACK_BIT_RIGHT,RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(TileXY(15,20),TRACK_X)); independent=false;
	}
	SECTION("a gap cannot use a rear reservation to choose a future branch") {
		MakeRailNormal(TileXY(15,20),_current_company,TRACK_BIT_X|TRACK_BIT_RIGHT,RAILTYPE_RAIL);
		for(uint x=14;x<=27;x++)REQUIRE(TryReserveRailTrack(TileXY(x,20),TRACK_X)); independent=false;
	}
	SECTION("a future level crossing is still a conflict between different exits") {
		confirmed_conflict = true; // Native crossing regression also proves the actual wait and tail release.
		MakeRailNormal(TileXY(20,20),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
		for(uint y=1;y<20;y++)MakeRailNormal(TileXY(20,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20,10),_current_company,TRACK_BIT_X|TRACK_BIT_Y,RAILTYPE_RAIL);
		const TileIndex clear=TileXY(20,3);
		SB(_m[clear].m5,6,2,to_underlying(RailTileType::Signals));SetPresentSignals(clear,SignalAlongTrackdir(TRACKDIR_Y_NW));SetSignalType(clear,TRACK_Y,SignalType::Path);
		auto *program=GetTraceRestrictProgram(MakeTraceRestrictRefId(clear,TRACK_Y),true);
		TraceRestrictInstructionItem item{};item.SetType(TRIT_AUTO_YIELD_CLEAR);item.SetValue(membership->index);
		program->items={item.AsProgramItem()};REQUIRE(program->Validate().Succeeded());InvalidateAutoYieldAreas();UpdateAutoYieldAreas();independent=false;
	}
	SECTION("a long unresolved body exhausts optional proof without granting priority") {
		Train *part=fast;
		for(uint i=0;i<260;i++){Train *tail=MakeActor(7,20,200);tail->SetMultiheaded();part->SetNext(tail);part=tail;}independent=false;
	}
	SECTION("a shared exit retains the priority wait") {
		confirmed_conflict = true;
		MakeRailNormal(TileXY(20,20),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
		for(uint y=11;y<20;y++)MakeRailNormal(TileXY(20,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		independent=false;
	}
	SECTION("the fast train tail still on the slow route retains the wait") {
		confirmed_conflict = true;
		Train *tail=MakeActor(12,10,200);tail->SetMultiheaded();fast->SetNext(tail);independent=false;
	}
	SECTION("an unfinished route is unknown") {
		MakeRailNormal(TileXY(25,20),_current_company,TRACK_BIT_RIGHT,RAILTYPE_RAIL);independent=false;
	}
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait)==confirmed_conflict);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield target prediction - only a uniquely reachable mandatory target resolves a fork")
{
	for (uint x=1; x<=40; x++) MakeRailNormal(TileXY(x,20),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Marker(3,20,AutoYieldRole::Approach); Marker(10,20,AutoYieldRole::Main); Marker(27,20,AutoYieldRole::Clear);
	MakeRailNormal(TileXY(15,20),_current_company,TRACK_BIT_X|TRACK_BIT_RIGHT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(15,21),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(15,22),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
	Station *target=Station::Create(TileXY(40,20));
	target->owner=_current_company; target->facilities={StationFacility::Train};
	target->train_station=TileArea(target->xy,1,1);target->rect.BeforeAddTile(target->xy,StationRect::ADD_FORCE);
	MakeRailStation(target->xy,_current_company,target->index,Axis::X,0,RAILTYPE_RAIL);
	Place(slow,9,10); Place(fast,7,20);
	fast->current_order.MakeGoToStation(target->index);
	Register(slow); Register(fast);
	bool independent=true;
	bool confirmed_conflict=false;
	SECTION("a single reachable station target identifies the exit before reservation") { }
	SECTION("a waypoint is also a mandatory target") {
		Waypoint *waypoint=Waypoint::Create(TileXY(39,20));waypoint->owner=_current_company;
		MakeRailWaypoint(waypoint->xy,_current_company,waypoint->index,Axis::X,0,RAILTYPE_RAIL);
		fast->current_order.MakeGoToWaypoint(waypoint->index);
	}
	SECTION("an explicit depot is a physical target") {
		MakeRailDepot(TileXY(40,20),_current_company,DepotID{0},DiagDirection::NE,RAILTYPE_RAIL);
		fast->current_order.MakeGoToDepot(DepotID{0},{});
	}
	SECTION("nearest depot does not bind to a stale explicit destination") {
		fast->current_order.MakeGoToDepot(DepotID{0},{},ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS,ODATFB_NEAREST_DEPOT);independent=false;
	}
	SECTION("an unspecified target preserves the old waiting rule") { fast->current_order.MakeDummy();independent=false; }
	SECTION("multiple branches reaching the target remain ambiguous") {
		for(uint x=16;x<20;x++)MakeRailNormal(TileXY(x,22),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20,22),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20,21),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20,20),_current_company,TRACK_BIT_X|TRACK_BIT_LOWER,RAILTYPE_RAIL);independent=false;
	}
	SECTION("different exits rejoining after clearance do not prove a unique target route") {
		for(uint x=16;x<30;x++)MakeRailNormal(TileXY(x,22),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		Marker(27,22,AutoYieldRole::Clear);
		MakeRailNormal(TileXY(30,22),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(30,21),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(30,20),_current_company,TRACK_BIT_X|TRACK_BIT_LOWER,RAILTYPE_RAIL);independent=false;
	}
	SECTION("a loop in an alternative cannot be mistaken for a dead end") {
		MakeRailNormal(TileXY(15,22),_current_company,TRACK_BIT_LEFT|TRACK_BIT_LOWER,RAILTYPE_RAIL);
		for(uint x=16;x<30;x++)MakeRailNormal(TileXY(x,22),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(30,22),_current_company,TRACK_BIT_RIGHT,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(30,23),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(30,24),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
		for(uint x=16;x<30;x++)MakeRailNormal(TileXY(x,24),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(15,24),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(15,23),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);independent=false;
	}
	SECTION("a non-target depot may reverse and is never a dead-end proof") {
		MakeRailDepot(TileXY(15,22),_current_company,DepotID{1},DiagDirection::NW,RAILTYPE_RAIL);independent=false;
	}
	SECTION("a long unresolved alternative is unknown, not unreachable") {
		for(uint x=16;x<60;x++)MakeRailNormal(TileXY(x,22),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(60,22),_current_company,TRACK_BIT_RIGHT,RAILTYPE_RAIL);
		for(uint y=23;y<50;y++)MakeRailNormal(TileXY(60,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(60,50),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
		for(uint x=1;x<60;x++)MakeRailNormal(TileXY(x,50),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);independent=false;
	}
	SECTION("a shared tail still prevents early independence") {
		confirmed_conflict=true;
		Train *tail=MakeActor(12,10,200);tail->SetMultiheaded();fast->SetNext(tail);independent=false;
	}
	SECTION("a mandatory target inside the area may change the next route") {
		MakeRailStation(TileXY(22,20),_current_company,target->index,Axis::X,0,RAILTYPE_RAIL);independent=false;
	}
	GameRandomSeedChecker random_checker;
	const auto order_index=fast->cur_real_order_index;
	const auto destination=fast->dest_tile;
	const auto flags=fast->flags;
	const auto occupants=membership->occupants;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait)==confirmed_conflict);
	if(independent){
		/* Predictions cannot survive an active target change, even within the
		 * same tick. No order advancement or cross-evaluation cache is allowed. */
		Station *other=Station::Create(TileXY(40,10));other->owner=_current_company;
		MakeRailStation(other->xy,_current_company,other->index,Axis::X,0,RAILTYPE_RAIL);
		fast->current_order.MakeGoToStation(other->index);
		/* The changed target is unreachable on this independent line: unknown
		 * must not manufacture a shared resource. */
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	}
	CHECK(fast->cur_real_order_index==order_index);
	CHECK(fast->dest_tile==destination);CHECK(fast->flags==flags);
	CHECK(membership->occupants==occupants);
	CHECK(ValidateVehicleTileHash(slow));CHECK(ValidateVehicleTileHash(fast));
	for(uint x=1;x<=40;x++)CHECK(GetReservedTrackbits(TileXY(x,20))==TRACK_BIT_NONE);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield independent feeders - a free last lane precedes future capacity pressure")
{
	UpperSiding(false);
	slow->vcache.cached_max_speed=120; medium->vcache.cached_max_speed=120;
	Train *following=MakeActor(5,10,140);
	Place(medium,14,12);
	slow->cur_speed=20; medium->cur_speed=20; following->cur_speed=20; fast->cur_speed=20;
	Register(slow); Register(medium); Register(following); Register(fast);
	Execute(medium,10,12,TRPISP_ACQUIRE);
	SECTION("two independent approaches require three lane turns") { }
	SECTION("a second exit does not disable capacity turnover on a shared exit") {
		for(uint x=1;x<=40;x++)MakeRailNormal(TileXY(x,20),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		Marker(27,20,AutoYieldRole::Clear);
	}
	SECTION("without the third demand the normal equal speed rule remains") { membership->Vacate(following); }
	SECTION("manual cancellation excludes the candidate") { membership->Vacate(medium); }
	SECTION("loading cannot be interrupted") { medium->current_order.MakeLoading(true); }
	SECTION("an occupied alternative still leaves the upper lane free") { MakeActor(9,12,120); }
	DistantExpress(fast); DistantExpress(following,3);

	GameRandomSeedChecker random_checker;
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield non-members - normal diversion uses the remaining physically free lane")
{
	UpperSiding(false);medium->vcache.cached_max_speed=80;
	Train *outside=MakeActor(14,8,120);
	Register(slow);Register(medium);Register(fast);
	bool parking_free=true;
	SECTION("a non-member standing in the siding consumes its place") { }
	SECTION("a manually cancelled occupant still consumes its physical place") {
		Register(outside);Execute(outside,10,8,TRPISP_ACQUIRE);membership->Vacate(outside);
	}
	SECTION("a reversing non-member still occupies the siding") { outside->flags.Set(VehicleRailFlag::Reversing); }
	SECTION("a backwards moving non-member still occupies the siding") { outside->direction=Direction::NE;outside->cur_speed=32; }
	SECTION("a reversed train may reserve a place before physically entering it") {
		MakeRailNormal(TileXY(19,8),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		Place(outside,19,8);outside->direction=Direction::NE;
		for(uint x=12;x<=19;x++)REQUIRE(TryReserveRailTrack(TileXY(x,8),TRACK_X));
	}
	SECTION("another company's parked train is protected") { outside->owner=CompanyID{2};outside->vehstatus.Set(VehState::Stopped); }
	SECTION("an unknown reservation still blocks a physically empty siding") {
		Place(outside,30,20);MakeRailNormal(outside->tile,_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(TileXY(14,8),TRACK_X));
	}
	SECTION("the tail of a non-member also consumes the place") {
		Place(outside,30,20);MakeRailNormal(outside->tile,_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		Train *tail=MakeActor(14,8,120);tail->SetMultiheaded();outside->SetNext(tail);
	}
	SECTION("two genuinely free places preserve the original allocation") {
		Place(outside,30,20);MakeRailNormal(outside->tile,_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	}
	SECTION("two physical occupants leave no free parking despite empty claims") { MakeActor(14,12,50);parking_free=false; }
	const auto members=membership->occupants;GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding)==parking_free);
	CHECK(((Execute(slow,10,10).flags&TRPRF_DENY)!=0)==parking_free);
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK(membership->occupants==members);CHECK_FALSE(membership->IsOccupant(outside->index));
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,8),TRACK_X))->occupants.empty());
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield non-members - full-lane turnover requires every legal parking alternative unavailable")
{
	UpperSiding(false);
	MakeRailNormal(TileXY(6,10),_current_company,TRACK_BIT_X|TRACK_BIT_UPPER,RAILTYPE_RAIL);
	for(uint y=7;y<=9;y++)MakeRailNormal(TileXY(6,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(6,6),_current_company,TRACK_BIT_LOWER,RAILTYPE_RAIL);
	for(uint x=7;x<22;x++)MakeRailNormal(TileXY(x,6),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(22,6),_current_company,TRACK_BIT_RIGHT,RAILTYPE_RAIL);
	for(uint y=7;y<=9;y++)MakeRailNormal(TileXY(22,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(22,10),_current_company,TRACK_BIT_X|TRACK_BIT_LEFT,RAILTYPE_RAIL);
	Marker(10,6,AutoYieldRole::Siding);Marker(18,6,AutoYieldRole::Exit);
	medium->vcache.cached_max_speed=120;Place(medium,14,12);
	Place(slow,5,10);Place(fast,3,10);
	Train *arrival=MakeActor(4,10,140);Train *outside=MakeActor(14,6,120);
	Register(slow);Register(medium);Register(arrival);Register(fast);Execute(medium,10,12,TRPISP_ACQUIRE);
	slow->cur_speed=medium->cur_speed=fast->cur_speed=arrival->cur_speed=20;
	bool evacuate=false;
	SECTION("a non-member plus three demands cannot consume a still empty upper lane") { }
	SECTION("a reversing outside occupant consumes the same capacity") { outside->flags.Set(VehicleRailFlag::Reversing); }
	SECTION("an opposite-direction departure also consumes the place") { outside->direction=Direction::NE;outside->cur_speed=32; }
	SECTION("foreign occupancy is equally physical") { outside->owner=CompanyID{2}; }
	SECTION("manual cancellation does not make the lane physically empty") {
		Register(outside);Execute(outside,10,6,TRPISP_ACQUIRE);membership->Vacate(outside);
	}
	SECTION("without the outside occupant no extra turnover is needed") {
		Place(outside,30,20);MakeRailNormal(outside->tile,_current_company,TRACK_BIT_X,RAILTYPE_RAIL);evacuate=false;
	}
	SECTION("all remaining parking physically occupied requires actual turnover") { MakeActor(14,8,120);evacuate=true; }
	const auto members=membership->occupants;GameRandomSeedChecker random_checker;
	DistantExpress(fast); DistantExpress(arrival,3);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding)==!evacuate);
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate)==evacuate);
	CHECK_FALSE(EvaluateAutoYield(outside,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK(membership->occupants==members);CHECK_FALSE(membership->IsOccupant(outside->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield selected departures - prefer a free main before the siding fork")
{
	UseExitOnly(); Place(medium,7,10); Place(slow,5,10);
	medium->current_order.MakeGoToDepot(DepotID{0}, {});
	Register(slow); Register(medium); Register(fast);
	Execute(medium,18,12,TRPISP_ACQUIRE);
	bool prefer_main = true;
	SECTION("a selected depot bound departure can use the main") { }
	SECTION("a blocked main retains the siding route") { MakeRailNormal(TileXY(11,10),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL); prefer_main=false; }
	SECTION("a mandatory waypoint retains its route") { medium->current_order.MakeGoToWaypoint(StationID{0}); prefer_main=false; }
	SECTION("an unresolved station destination retains its route") { medium->current_order.MakeGoToStation(StationID{0}); prefer_main=false; }
	SECTION("an equal speed train still required to wait does not bypass") { medium->vcache.cached_max_speed=100; medium->cur_speed=20; slow->cur_speed=20; fast->cur_speed=20; prefer_main=false; }
	GameRandomSeedChecker random_checker;
	CHECK(((Execute(medium,10,10).flags&TRPRF_DENY)==0)==prefer_main);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X))->IsOccupant(medium->index));
	CHECK(GetReservedTrackbits(TileXY(10,10))==TRACK_BIT_NONE);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield capacity pressure - clear the eligible slow train farthest from its follower")
{
	UpperSiding(false);
	Train *upper = MakeActor(16,8,160);
	Place(medium,14,12);
	Register(slow); Register(medium); Register(upper); Register(fast);
	Execute(medium,10,12,TRPISP_ACQUIRE); Execute(upper,10,8,TRPISP_ACQUIRE);
	Train *expected = upper;
	SECTION("the farther train clears before the nearer equal speed train") { }
	SECTION("capacity pressure can clear an equal speed train before a queue stops") {
		slow->vcache.cached_max_speed=160; medium->cur_speed=20; upper->cur_speed=20; slow->cur_speed=20;
		DistantExpress(fast);
	}
	SECTION("blocked exits retain their protection") { MakeRailNormal(TileXY(19,8),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL); expected=medium; }
	SECTION("station work cannot be interrupted") { upper->current_order.MakeLoading(true); expected=medium; }
	SECTION("manual membership cancellation remains authoritative") { membership->Vacate(upper); expected=medium; }
	SECTION("a siding train slower than the arrival is ineligible") { upper->vcache.cached_max_speed=80; expected=medium; }
	SECTION("an already passing fast train still prevents both departures") { Place(fast,12,10); expected=nullptr; }
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(upper,membership->index.base(),AutoYieldCondition::Evacuate)==(expected==upper));
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate)==(expected==medium));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield turnover - equal speed clears platforms before ordinary sidings")
{
	const bool exit_only = GENERATE(false, true);
	SetupPlatform(exit_only); PassStation(slow);
	Train *upper = MakeActor(14, 8, 160);
	AutoRestoreBackup passenger_class(CargoSpec::Get(0)->classes, CargoClasses{CargoClass::Passengers});
	AutoRestoreBackup freight_class(CargoSpec::Get(1)->classes, CargoClasses{CargoClass::Bulk});
	medium->cargo_type = CargoType{1}; medium->cargo_cap = 10;
	upper->cargo_type = CargoType{0}; upper->cargo_cap = 10;
	Train *expected = medium;
	SECTION("platform freight before ordinary passenger at equal speed") { }
	SECTION("two platforms prefer the passenger") {
		Marker(18, 8, AutoYieldRole::Exit, membership->index.base(), TEST_YIELD_CONFIG | AUTO_YIELD_PLATFORM);
		expected = upper;
	}
	SECTION("ordinary sidings retain passenger preference") {
		Marker(18, 12, AutoYieldRole::Exit); expected = upper;
	}
	SECTION("a platform doing station work is never cleared") {
		medium->current_order.MakeLoading(true); medium->last_station_visited = platform_station->index;
		expected = upper;
	}
	SECTION("a platform with no safe exit is never cleared") {
		MakeRailNormal(TileXY(19, 12), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
		expected = upper;
	}
	Register(slow); Register(medium); Register(fast); Register(upper);
	Place(medium, 14, 12);
	Execute(medium, exit_only ? 18 : 10, 12, TRPISP_ACQUIRE);
	Execute(upper, exit_only ? 18 : 10, 8, TRPISP_ACQUIRE);
	fast->cur_speed = 20;
	DistantExpress(fast);

	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(expected, membership->index.base(), AutoYieldCondition::Evacuate));
	CHECK_FALSE(EvaluateAutoYield(expected == medium ? upper : medium, membership->index.base(), AutoYieldCondition::Evacuate));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield turnover - following stopping passengers clear the fastest suitable platform")
{
	const bool exit_only = GENERATE(false, true);
	SetupPlatform(exit_only); PassStation(slow);
	Train *upper = MakeActor(14, 8, 120);
	AutoRestoreBackup passenger_class(CargoSpec::Get(0)->classes, CargoClasses{CargoClass::Passengers});
	AutoRestoreBackup freight_class(CargoSpec::Get(1)->classes, CargoClasses{CargoClass::Bulk});
	medium->cargo_type = CargoType{1}; medium->cargo_cap = 10;
	upper->cargo_type = CargoType{0}; upper->cargo_cap = 10;
	fast->cargo_type = CargoType{0}; fast->cargo_cap = 10;
	fast->current_order.MakeGoToStation(platform_station->index);
	for (uint x = 11; x <= 15; x++) MakeRailStation(TileXY(x, 8), _current_company, platform_station->index, Axis::X, 0, RAILTYPE_RAIL);
	platform_station->train_station = TileArea(TileXY(11, 8), 5, 5);
	platform_station->rect.BeforeAddTile(TileXY(11, 8), StationRect::ADD_FORCE);
	Marker(18, 8, AutoYieldRole::Exit, membership->index.base(), TEST_YIELD_CONFIG | AUTO_YIELD_PLATFORM);
	Train *expected = medium;
	const char *scenario = "fastest";
	SECTION("fastest platform freight before a slower platform passenger") { }
	SECTION("equal speed platforms clear the passenger first") { scenario = "equal"; upper->vcache.cached_max_speed = 160; expected = upper; }
	SECTION("ordinary freight cannot take the requested platform turn") { scenario = "ordinary"; Marker(18, 12, AutoYieldRole::Exit); expected = upper; }
	SECTION("loading platform freight cannot be forced out") {
		scenario = "loading"; medium->current_order.MakeLoading(true); medium->last_station_visited = platform_station->index; expected = nullptr;
	}
	SECTION("a non-stopping passenger uses the highest safe design speed policy") { scenario = "nonstop"; PassStation(fast); expected = medium; }
	Register(slow); Register(medium); Register(fast); Register(upper);
	Place(medium, 14, 12);
	Execute(medium, exit_only ? 18 : 10, 12, TRPISP_ACQUIRE);
	Execute(upper, exit_only ? 18 : 10, 8, TRPISP_ACQUIRE);
	fast->cur_speed = 20;
	if (fast->current_order.GetNonStopType() == ONSF_NO_STOP_AT_ANY_STATION) DistantExpress(fast);

	GameRandomSeedChecker random_checker;
	CAPTURE(exit_only, scenario);
	CHECK(EvaluateAutoYield(medium, membership->index.base(), AutoYieldCondition::Evacuate) == (expected == medium));
	CHECK(EvaluateAutoYield(upper, membership->index.base(), AutoYieldCondition::Evacuate) == (expected == upper));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield turnover - a slower stopping passenger cannot release a platform before a passing express")
{
	const bool exit_only = GENERATE(false, true);
	SetupPlatform(exit_only);
	Train *upper = MakeActor(14, 8, 120);
	AutoRestoreBackup passenger_class(CargoSpec::Get(0)->classes, CargoClasses{CargoClass::Passengers});
	slow->cargo_type = CargoType{0}; slow->cargo_cap = 10;
	slow->current_order.MakeGoToStation(platform_station->index);
	Train *rear = MakeActor(2, 10, 220);
	Register(slow); Register(medium); Register(fast); Register(upper); Register(rear);
	Place(medium, 14, 12);
	Execute(medium, exit_only ? 18 : 10, 12, TRPISP_ACQUIRE);
	Execute(upper, exit_only ? 18 : 10, 8, TRPISP_ACQUIRE);
	Place(fast, 12, 10);
	GameRandomSeedChecker random_checker;
	CHECK_FALSE(EvaluateAutoYield(medium, membership->index.base(), AutoYieldCondition::Evacuate));
	CHECK_FALSE(EvaluateAutoYield(upper, membership->index.base(), AutoYieldCondition::Evacuate));
	CHECK((Execute(medium, 18, 12).flags & TRPRF_WAIT_AT_PBS) != 0);
	Place(fast, 30, 10); Execute(fast, 27, 10, TRPISP_RELEASE_BACK);
	CHECK(EvaluateAutoYield(medium, membership->index.base(), AutoYieldCondition::Evacuate));
	CHECK_FALSE(EvaluateAutoYield(upper, membership->index.base(), AutoYieldCondition::Evacuate));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield station access - fastest scheduled arrival can free its occupied platform")
{
	const bool exit_only = GENERATE(false, true);
	SetupPlatform(exit_only);
	slow->vcache.cached_max_speed = 160;
	medium->vcache.cached_max_speed = 120;
	fast->vcache.cached_max_speed = 100;
	slow->current_order.MakeGoToStation(platform_station->index);
	bool release = true;
	const char *scenario = "";
	SECTION("a free ordinary siding cannot replace the required platform") { scenario = "a free ordinary siding cannot replace the required platform"; }
	SECTION("completed empty locomotive must also free a required platform") { scenario = "completed empty locomotive must also free a required platform"; medium->cargo_cap = 0; slow->cargo_cap = 0; }
	SECTION("loading must finish normally") { scenario = "loading must finish normally"; medium->current_order.MakeLoading(true); medium->last_station_visited = platform_station->index; release = false; }
	SECTION("an occupant must first complete its own reserved station stop") { medium->current_order.MakeGoToStation(platform_station->index); release = false; }
	SECTION("coupling must finish normally") { scenario = "coupling must finish normally"; medium->current_order.MakeWaitCouple(); release = false; }
	SECTION("a blocked platform exit cannot release") { scenario = "a blocked platform exit cannot release"; MakeRailNormal(TileXY(19, 12), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL); release = false; }
	SECTION("a physically blocked arrival cannot evict another train") { scenario = "a physically blocked arrival cannot evict another train"; Train *blocker = MakeActor(8, 11, 50); blocker->track = TRACK_BIT_Y; release = false; }
	SECTION("a non-stopping train does not demand the platform") { scenario = "a non-stopping train does not demand the platform"; PassStation(slow); release = false; }
	SECTION("an unrelated station does not demand the platform") { scenario = "an unrelated station does not demand the platform"; slow->current_order.MakeGoToStation(StationID{123}); release = false; }
	SECTION("a free suitable platform needs no turnover") { scenario = "a free suitable platform needs no turnover";
		for (uint x = 11; x <= 15; x++) MakeRailStation(TileXY(x, 8), _current_company, platform_station->index, Axis::X, 0, RAILTYPE_RAIL);
		platform_station->train_station = TileArea(TileXY(11, 8), 5, 5);
		platform_station->rect.BeforeAddTile(TileXY(11, 8), StationRect::ADD_FORCE);
		Marker(18, 8, AutoYieldRole::Exit, membership->index.base(), TEST_YIELD_CONFIG | AUTO_YIELD_PLATFORM);
		release = false;
	}
	Register(slow); Register(medium); Register(fast);
	Place(medium, 14, 12); Execute(medium, exit_only ? 18 : 10, 12, TRPISP_ACQUIRE);
	GameRandomSeedChecker random_checker;
	CAPTURE(exit_only, scenario);
	CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::NeedsSiding));
	CHECK(EvaluateAutoYield(medium, membership->index.base(), AutoYieldCondition::Evacuate) == release);
	const auto result = Execute(medium, 18, 12);
	if (release) CHECK((result.flags & TRPRF_WAIT_AT_PBS) == 0);
	CHECK((result.flags & TRPRF_DENY) == 0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform turnover - an unconfirmed neighbouring route cannot veto station access")
{
	const bool exit_only = GENERATE(false, true);
	SetupPlatform(exit_only);
	slow->vcache.cached_max_speed=160; medium->vcache.cached_max_speed=120;
	slow->current_order.MakeGoToStation(platform_station->index);
	Register(slow); Register(medium); Place(medium,14,12);
	Execute(medium,exit_only?18:10,12,TRPISP_ACQUIRE);
	for(uint x=1;x<=40;x++)MakeRailNormal(TileXY(x,30),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	auto *neighbour=TraceRestrictSlot::Create(_current_company);neighbour->max_occupancy=16;
	Marker(3,30,AutoYieldRole::Approach,neighbour->index.base());
	Marker(10,30,AutoYieldRole::Main,neighbour->index.base());
	Marker(18,32,AutoYieldRole::Exit,neighbour->index.base());
	Marker(27,30,AutoYieldRole::Clear,neighbour->index.base());
	auto *uncertain=Marker(6,30,AutoYieldRole::Approach,neighbour->index.base());
	TraceRestrictInstructionItem deny{};deny.SetType(TRIT_PF_DENY);uncertain->items={deny.AsProgramItem()};
	REQUIRE(uncertain->Validate().Succeeded());InvalidateAutoYieldAreas();UpdateAutoYieldAreas();
	Place(fast,4,30);REQUIRE(neighbour->Occupy(fast));
	bool release=true;
	SECTION("no confirmed conflict leaves the native platform departure available") {}
	SECTION("a saved valid dependency survives an incomplete forecast") {
		/* A real possible merge is hidden by the temporary restriction.
		 * A permanently disconnected corridor is a positive cancellation. */
		auto *block=Marker(5,30,AutoYieldRole::Approach,neighbour->index.base());block->items={deny.AsProgramItem()};REQUIRE(block->Validate().Succeeded());
		MakeRailNormal(TileXY(6,30),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
		for(uint y=11;y<30;y++)MakeRailNormal(TileXY(6,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(6,10),_current_company,TRACK_BIT_X|TRACK_BIT_LOWER,RAILTYPE_RAIL);
		for(auto *slot:TraceRestrictSlot::Iterate())if(slot->automatic_yield_area==membership->index.base()+1&&slot->automatic_yield_signal==MakeTraceRestrictRefId(TileXY(exit_only?18:10,12),TRACK_X)&&slot->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets))REQUIRE(slot->Occupy(fast));
		release=false;
	}
	GameRandomSeedChecker random;
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate)==release);
	CHECK_FALSE(membership->IsOccupant(fast->index));
	CHECK(neighbour->IsOccupant(fast->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield station access - another passing express still blocks the platform turnover")
{
	const bool exit_only = GENERATE(false, true);
	SetupPlatform(exit_only);
	slow->vcache.cached_max_speed = 160; medium->vcache.cached_max_speed = 120;
	slow->current_order.MakeGoToStation(platform_station->index);
	Register(slow); Register(medium); Register(fast);
	Place(medium, 14, 12); Execute(medium, exit_only ? 18 : 10, 12, TRPISP_ACQUIRE);
	Place(fast, 12, 10);
	CHECK_FALSE(EvaluateAutoYield(medium, membership->index.base(), AutoYieldCondition::Evacuate));
	CHECK((Execute(medium, 18, 12).flags & TRPRF_WAIT_AT_PBS) != 0);
	Place(fast, 30, 10); Execute(fast, 27, 10, TRPISP_RELEASE_BACK);
	CHECK(EvaluateAutoYield(medium, membership->index.base(), AutoYieldCondition::Evacuate));
	const auto main = Execute(slow, 10, 10);
	CHECK((main.flags & (TRPRF_WAIT_AT_PBS | TRPRF_PBS_RES_END_WAIT)) == (TRPRF_WAIT_AT_PBS | TRPRF_PBS_RES_END_WAIT));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield station access - occupied platforms retain fastest then passenger selection")
{
	const bool exit_only = GENERATE(false, true);
	SetupPlatform(exit_only);
	for (uint x = 11; x <= 15; x++) MakeRailStation(TileXY(x, 8), _current_company, platform_station->index, Axis::X, 0, RAILTYPE_RAIL);
	platform_station->train_station = TileArea(TileXY(11, 8), 5, 5);
	platform_station->rect.BeforeAddTile(TileXY(11, 8), StationRect::ADD_FORCE);
	Marker(18, 8, AutoYieldRole::Exit, membership->index.base(), TEST_YIELD_CONFIG | AUTO_YIELD_PLATFORM);
	slow->vcache.cached_max_speed = 180; slow->current_order.MakeGoToStation(platform_station->index);
	medium->vcache.cached_max_speed = 140; fast->vcache.cached_max_speed = 100;
	Train *upper = MakeActor(14, 8, 120);
	AutoRestoreBackup passenger_class(CargoSpec::Get(0)->classes, CargoClasses{CargoClass::Passengers});
	AutoRestoreBackup freight_class(CargoSpec::Get(1)->classes, CargoClasses{CargoClass::Bulk});
	upper->cargo_type = CargoType{0}; upper->cargo_cap = 10;
	medium->cargo_type = CargoType{1}; medium->cargo_cap = 10;
	Train *expected = medium;
	SECTION("fastest ready platform leaves even when the requester is faster") { }
	SECTION("passenger wins only at equal speed") { upper->vcache.cached_max_speed = 140; expected = upper; }
	SECTION("fastest platform still loading cannot be forced out") {
		medium->current_order.MakeLoading(true); medium->last_station_visited = platform_station->index;
		medium->current_order.SetLoadType(OrderLoadType::FullLoadAny); expected = upper;
	}
	Register(slow); Register(medium); Register(fast); Register(upper);
	Place(medium, 14, 12); Execute(medium, exit_only ? 18 : 10, 12, TRPISP_ACQUIRE);
	Execute(upper, exit_only ? 18 : 10, 8, TRPISP_ACQUIRE);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(expected, membership->index.base(), AutoYieldCondition::Evacuate));
	CHECK_FALSE(EvaluateAutoYield(expected == medium ? upper : medium, membership->index.base(), AutoYieldCondition::Evacuate));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield allocation - catching ranks do not cancel available normal parking")
{
	medium->vcache.cached_max_speed=slow->vcache.cached_max_speed;
	Place(medium,6,10);Register(slow);Register(medium);Register(fast);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::NeedsSiding));
	medium->vcache.cached_max_speed=120;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::NeedsSiding));
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield turnover - equal stopped queues recover with platform only and mixed sidings")
{
	const uint layout=GENERATE(0u,1u,2u);
	SetupPlatform(true);PassStation(slow);
	if(layout==0)Marker(18,12,AutoYieldRole::Exit);
	if(layout==1)Marker(18,8,AutoYieldRole::Exit,membership->index.base(),TEST_YIELD_CONFIG|AUTO_YIELD_PLATFORM);
	slow->vcache.cached_max_speed=medium->vcache.cached_max_speed=100;
	Train *blocker=MakeActor(14,8,50);blocker->vehstatus.Set(VehState::Stopped);
	Register(slow);Register(medium);Register(fast);Place(medium,14,12);Execute(medium,18,12,TRPISP_ACQUIRE);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(medium,18,12).flags&TRPRF_WAIT_AT_PBS)==0);
	medium->current_order.MakeLoading(true);medium->last_station_visited=platform_station->index;
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - a departing tail retains the incoming train's turn until clearance")
{
	const bool exit_only = GENERATE(false,true);
	if (exit_only) UseExitOnly();
	Register(slow); Register(medium); Register(fast);
	Place(medium,14,12); Execute(medium,exit_only ? 18 : 10,12,TRPISP_ACQUIRE);
	Train *rear = MakeTrain(); medium->SetNext(rear);
	rear->owner = _current_company; rear->track = TRACK_BIT_X; rear->direction = Direction::SW;
	Train *middle = MakeTrain(); medium->SetNext(middle); middle->SetNext(rear);
	middle->owner = _current_company; middle->track = TRACK_BIT_X; middle->direction = Direction::SW;
	Place(medium,30,10); Place(middle,27,10); Place(rear,25,10);
	medium->gcache.cached_total_length = 6 * TILE_SIZE;
	REQUIRE(membership->IsOccupant(medium->index));
	CHECK((Execute(slow,10,10).flags & TRPRF_WAIT_AT_PBS) != 0);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(exit_only ? 18 : 10,12),TRACK_X))->IsOccupant(medium->index));
	Execute(medium,27,10,TRPISP_RELEASE_BACK);
	Place(middle,29,10); Place(rear,29,10);
	CHECK_FALSE(membership->IsOccupant(medium->index));
	CHECK((Execute(slow,10,10).flags & TRPRF_DENY) != 0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - route proofs distinguish own junction reservations from foreign ones")
{
	medium->vcache.cached_max_speed = fast->vcache.cached_max_speed; // Isolate PBS ownership from scarcity ranking.
	Register(slow); Register(medium); Register(fast);
	REQUIRE(TryReserveRailTrack(TileXY(8,10),TRACK_X));
	REQUIRE(TryReserveRailTrack(TileXY(9,10),TRACK_X));
	SECTION("own main reservation does not conceal the diverging siding") {
		REQUIRE(TryReserveRailTrack(TileXY(7,10),TRACK_X));
		REQUIRE(GetTrainForReservation(TileXY(8,10),TRACK_X) == slow);
		CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
		CHECK((Execute(slow,10,10).flags & TRPRF_DENY) != 0);
	}
	SECTION("another train's main reservation is still protected") {
		Place(medium,9,10);
		REQUIRE(GetTrainForReservation(TileXY(8,10),TRACK_X) == medium);
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	}
	SECTION("unattributed crossing reservation is still protected") {
		CHECK(GetTrainForReservation(TileXY(8,10),TRACK_X) == nullptr);
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	}
	CHECK(GetReservedTrackbits(TileXY(8,10)) == TRACK_BIT_X);
	CHECK(GetReservedTrackbits(TileXY(9,10)) == TRACK_BIT_X);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield - ordinary platform and mixed layouts share safe waiting and turnover")
{
	const bool exit_only = GENERATE(false,true);
	const uint layout = GENERATE(0u,1u,2u); // Ordinary only, platform only, mixed.
	SetupPlatform(exit_only); PassStation(slow);
	if (layout == 0) Marker(18,12,AutoYieldRole::Exit);
	if (layout == 1) {
		for (uint x=11; x<=15; x++) MakeRailStation(TileXY(x,8),_current_company,platform_station->index,Axis::X,0,RAILTYPE_RAIL);
		platform_station->train_station = TileArea(TileXY(11,8),5,5);
		platform_station->rect.BeforeAddTile(TileXY(11,8),StationRect::ADD_FORCE);
		Marker(18,8,AutoYieldRole::Exit,membership->index.base(),TEST_YIELD_CONFIG|AUTO_YIELD_PLATFORM);
	}
	Register(slow); Register(medium); Register(fast);
	Place(medium,14,12); Execute(medium,exit_only ? 18 : 10,12,TRPISP_ACQUIRE);
	GameRandomSeedChecker random_checker;
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(medium,18,12).flags&TRPRF_WAIT_AT_PBS)!=0);
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	Train *blocker = MakeActor(14,8,30); blocker->vehstatus.Set(VehState::Stopped);
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(slow,10,10).flags&TRPRF_WAIT_AT_PBS)!=0);
	Place(medium,30,10); Execute(medium,27,10,TRPISP_RELEASE_BACK);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield - a proven opposing train does not keep a siding waiting")
{
	Register(slow); Register(fast);
	medium->vehstatus.Set(VehState::Stopped);
	GameRandomSeedChecker random_checker;
	SECTION("opposing faster train remains in the same source slot") {
		fast->direction = Direction::NE;
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
		CHECK((Execute(slow,18,12).flags&TRPRF_WAIT_AT_PBS)==0);
		fast->direction = Direction::SW;
		CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
		fast->direction = Direction::NE;
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	}
	SECTION("a following fast train still has priority") {
		CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	}
	SECTION("a faster train between Main and Clear is still passing") {
		Place(fast,15,10);
		CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	}
	SECTION("a passing fast train remains protected until its tail clears") {
		Place(fast,30,10);
	Train *tail = MakeActor(27,10,200); tail->SetWagon(); fast->SetNext(tail);
		CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
		Execute(fast,27,10,TRPISP_RELEASE_BACK);
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	}
	CHECK(membership->IsOccupant(slow->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(random_checker.Check());
}


class AutomaticYieldMultipleMainFixture : public AutomaticYieldFixture {
protected:
	void ParallelBranch()
	{
		UpperSiding(true);
		GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(18,8),TRACK_X),false)->items.clear();
		MakeRailNormal(TileXY(18,8), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		Marker(10,8,AutoYieldRole::Main);
	}
	void IndependentApproach(uint row = 16)
	{
		for (uint x=1;x<24;x++) MakeRailNormal(TileXY(x,row),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(24,row),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
		for (uint y=11;y<row;y++) MakeRailNormal(TileXY(24,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(24,10),_current_company,TRACK_BIT_X|TRACK_BIT_LOWER,RAILTYPE_RAIL);
		Marker(3,row,AutoYieldRole::Approach);
		Marker(10,row,AutoYieldRole::Main);
	}};

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield multi-main - an unrelated main does not disable the area")
{
	Marker(10,16,AutoYieldRole::Main);
	Register(slow);Register(fast);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield multi-main - separate approaches merging at a common exit share priority")
{
	IndependentApproach();
	Place(fast,2,16);
	Register(slow);Register(fast);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	// Once waiting in a shared siding, the merging fast train still has priority.
	Place(slow,14,12);Execute(slow,10,12,TRPISP_ACQUIRE);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Evacuate));
	Execute(fast,27,10,TRPISP_RELEASE_BACK);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield multi-main - usable parallel main avoids a diversion but blocked tracks do not")
{
	ParallelBranch();Register(slow);Register(fast);
	bool parallel_free=false;
	SECTION("a free parallel track can carry normal traffic") { parallel_free=true; }
	SECTION("an occupant beyond the parallel main prevents bypass") { Place(medium,14,8);medium->vehstatus.Set(VehState::Stopped); }
	SECTION("an unknown PBS owner prevents bypass") { SetTrackReservation(TileXY(14,8),TRACK_BIT_X); }
	SECTION("a disconnected parallel track prevents bypass") { MakeRailNormal(TileXY(14,8),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL); }
	SECTION("ordinary path restrictions still apply") {
		auto *p=Marker(14,8,AutoYieldRole::Approach,INVALID_TRACE_RESTRICT_SLOT_ID.base());
		TraceRestrictInstructionItem deny{};deny.SetType(TRIT_PF_DENY);p->items={deny.AsProgramItem()};REQUIRE(p->Validate().Succeeded());
		InvalidateAutoYieldAreas();UpdateAutoYieldAreas();
	}
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding)==!parallel_free);
	CHECK(((Execute(slow,10,10).flags&TRPRF_DENY)!=0)==!parallel_free);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield multi-main - serial markers are not a parallel escape route")
{
	Marker(14,10,AutoYieldRole::Main);Register(slow);Register(fast);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	Place(slow,12,10);
	/* The follower remains a conflict through the second serial control,
	 * but a train already beyond the siding fork must not be held there. */
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,14,10).flags&(TRPRF_DENY|TRPRF_WAIT_AT_PBS))==0);
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield multi-main - a proven merging follower allows safe siding turnover")
{
	IndependentApproach();Place(fast,2,16);Register(slow);Register(fast);Register(medium);
	Place(medium,14,12);Execute(medium,10,12,TRPISP_ACQUIRE);
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate)); // Independent close approach has priority.
	DistantExpress(fast,2,16);fast->cur_speed=20;
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(slow,10,10).flags&TRPRF_WAIT_AT_PBS)!=0);
	// A real faster follower on the same main can still trigger a safe turnover.
	Place(fast,4,10);fast->cur_speed=0;slow->cur_speed=0;
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(slow,10,10).flags&TRPRF_WAIT_AT_PBS)!=0);
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield merging mains - common-exit distances and positive topology proofs control admission")
{
	IndependentApproach(); Place(fast,2,16); Place(medium,1,30);medium->vehstatus.Set(VehState::Stopped);
	bool should_yield = true;
	SECTION("another feeder has a faster following train") { }
	SECTION("distance to its own Main is shorter but distance to the common exit is longer") { Place(slow,1,10);Place(fast,5,16); }
	SECTION("fast train passed its own Main but has not caught up at the merge") { Place(fast,11,16); }
	SECTION("fast train is already ahead at the common exit") { Place(fast,20,16);should_yield=false; }
	SECTION("disconnected feeder cannot create a shared bottleneck") { MakeRailNormal(TileXY(24,12),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);should_yield=false; }
	SECTION("downstream route choice is not a proven common bottleneck") { MakeRailNormal(TileXY(14,16),_current_company,TRACK_BIT_X | TRACK_BIT_RIGHT,RAILTYPE_RAIL);MakeRailNormal(TileXY(14,17),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);should_yield=false; }
	SECTION("an ordinary restriction forbids the other feeder's continuation") {
		auto *program=Marker(14,16,AutoYieldRole::Approach,INVALID_TRACE_RESTRICT_SLOT_ID.base());
		TraceRestrictInstructionItem deny{};deny.SetType(TRIT_PF_DENY);program->items={deny.AsProgramItem()};REQUIRE(program->Validate().Succeeded());
		InvalidateAutoYieldAreas();UpdateAutoYieldAreas();should_yield=false;
	}
	SECTION("opposing train on the other feeder has no priority") { fast->direction=Direction::NE;should_yield=false; }
	SECTION("stopped train on the other feeder has no priority") { fast->vehstatus.Set(VehState::Stopped);should_yield=false; }
	SECTION("equal speed empty train on another feeder has no priority") { fast->vcache.cached_max_speed=100;should_yield=false; }
	Register(slow);Register(fast);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding)==should_yield);
	CHECK(((Execute(slow,10,10).flags & TRPRF_DENY)!=0)==should_yield);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield merging mains - equal speed passenger priority still requires proximity")
{
	const bool nearby = GENERATE(false,true);
	const uint row = nearby ? 16 : 26;
	IndependentApproach(row);Place(fast,2,row);
	fast->vcache.cached_max_speed=100;
	AutoRestoreBackup passenger_class(CargoSpec::Get(0)->classes,CargoClasses{CargoClass::Passengers});
	fast->cargo_type=CargoType{0};fast->cargo_cap=10;
	fast->cargo.Append(CargoPacket::Create(uint16_t{1},uint16_t{0},StationID::Invalid(),TileIndex{0},Money{0}));
	Register(slow);Register(fast);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding)==nearby);
	CHECK(((Execute(slow,10,10).flags & TRPRF_DENY)!=0)==nearby);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield merging mains - rail edits and disconnected feeders cannot retain merge proofs")
{
	IndependentApproach();DistantExpress(fast,2,16);fast->cur_speed=20;Register(slow);Register(fast);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	MakeRailNormal(TileXY(24,12),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	Register(medium);Place(medium,14,12);Execute(medium,10,12,TRPISP_ACQUIRE);
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(slow,10,10).flags & TRPRF_WAIT_AT_PBS)==0);
	MakeRailNormal(TileXY(24,12),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield multi-main - marker cap keeps rebuild and evaluation bounded")
{
	const uint mains=GENERATE(16u,17u);
	for(uint i=1;i<mains;i++)Marker(2+i,20,AutoYieldRole::Main);
	Register(slow);Register(fast);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding)==(mains==16));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}


TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield multi-main - a third free branch is checked after a blocked alternative")
{
	ParallelBranch();
	// A Main on the former siding supplies a third route, with a separate
	// exit-only lower siding so that all three roles remain valid.
	GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X),false)->items.clear();
	GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X),false)->items.clear();
	MakeRailNormal(TileXY(18,12),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Marker(10,12,AutoYieldRole::Main);
	// Keep an unreachable but valid siding exit: it must not affect the bypass proof.
	Marker(18,20,AutoYieldRole::Exit);
	Register(slow);Register(fast);
	Place(medium,14,8);medium->vehstatus.Set(VehState::Stopped);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,10,10).flags&(TRPRF_DENY|TRPRF_WAIT_AT_PBS))==0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield multi-main - rebuilding preserves exclusive claims and manual opt out")
{
	ParallelBranch();Register(slow);Register(fast);
	Execute(slow,10,12,TRPISP_ACQUIRE);
	const auto lane_id=Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->index;
	const auto slot_count=TraceRestrictSlot::GetNumItems();
	ResetAutoYieldAreas();UpdateAutoYieldAreas();
	CHECK(TraceRestrictSlot::GetNumItems()==slot_count);
	CHECK(TraceRestrictSlot::Get(lane_id)->IsOccupant(slow->index));
	CHECK((Execute(fast,10,12,TRPISP_ACQUIRE).flags&TRPRF_WAIT_AT_PBS)!=0);
	REQUIRE(CmdRemoveVehicleTraceRestrictSlot(DoCommandFlag::Execute,membership->index,slow->index).Succeeded());
	CHECK_FALSE(TraceRestrictSlot::Get(lane_id)->IsOccupant(slow->index));
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}


TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield multi-main - stable choices do not depend on slot registration order")
{
	ParallelBranch();
	Place(medium,14,8);medium->vehstatus.Set(VehState::Stopped);
	const bool reverse=GENERATE(false,true);
	if(reverse){Register(fast);Register(slow);}else{Register(slow);Register(fast);}
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	CHECK(GetRailReservationTrackBits(TileXY(14,8))==TRACK_BIT_NONE);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}


TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield speed cap - both trains are clamped before threshold and waiting comparisons")
{
	const uint cap=GENERATE(1u,100u,124u,125u,160u,65535u);
	Marker(3,10,AutoYieldRole::Approach,membership->index.base(),TEST_YIELD_CONFIG|cap);
	Register(slow);Register(medium);
	const bool faster=cap>=125;
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster)==faster);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait)==faster);
	CHECK(((Execute(slow,10,10).flags&TRPRF_DENY)!=0)==faster);
	CHECK(slow->GetDisplayMaxSpeed()==100);CHECK(medium->GetDisplayMaxSpeed()==160);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield speed cap - default rail limits are read live and zero is unlimited")
{
	const uint16_t cap=GENERATE(0,100,124,125,160,65535);
	AutoRestoreBackup<uint16_t> rail_limit(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->max_speed,cap);
	Register(slow);Register(medium);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster)==(cap==0||cap>=125));
	// Rail conversion/NewGRF changes must not require re-saving the signal program.
	const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->max_speed=100;
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->max_speed=0;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield speed cap - manual mode overrides the rail default")
{
	AutoRestoreBackup<uint16_t> rail_limit(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->max_speed,80);
	Marker(3,10,AutoYieldRole::Approach,membership->index.base(),TEST_YIELD_CONFIG|160);
	Register(slow);Register(medium);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster));
	Marker(3,10,AutoYieldRole::Approach);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield speed cap - multiple detectors use the lowest cap independent of marker order")
{
	const bool reverse=GENERATE(false,true);
	Marker(3,10,AutoYieldRole::Approach,membership->index.base(),TEST_YIELD_CONFIG|(reverse?160:100));
	Marker(5,10,AutoYieldRole::Approach,membership->index.base(),TEST_YIELD_CONFIG|(reverse?100:160));
	Register(slow);Register(medium);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster));
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)==0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield speed cap - equal clamped speeds cannot trigger eviction")
{
	Register(slow);Register(medium);Register(fast);
	Place(medium,14,12);Execute(medium,10,12,TRPISP_ACQUIRE);
	REQUIRE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	Marker(3,10,AutoYieldRole::Approach,membership->index.base(),TEST_YIELD_CONFIG|100);
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK((Execute(slow,10,10).flags&TRPRF_WAIT_AT_PBS)==0);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->IsOccupant(medium->index));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield speed cap - commands preserve cap on edits and copies and reset it on role changes")
{
	const TileIndex tile=TileXY(3,10);
	const auto *program=GetExistingTraceRestrictProgram(tile,TRACK_X);
	const uint32_t config=(30u<<16)|160u;
	REQUIRE(CmdProgramSignalTraceRestrict({},tile,TRACK_X,TRDCT_MODIFY_DUAL_ITEM,0,config,"").Succeeded());
	CHECK(program->items[1].base()==TEST_YIELD_CONFIG);
	REQUIRE(CmdProgramSignalTraceRestrict(DoCommandFlag::Execute,tile,TRACK_X,TRDCT_MODIFY_DUAL_ITEM,0,config,"").Succeeded());
	CHECK(program->items[1].base()==config);
	REQUIRE(CmdProgramSignalTraceRestrictMgmt(DoCommandFlag::Execute,TileXY(10,10),TRACK_X,TRMDCT_PROG_COPY,tile,TRACK_X).Succeeded());
	CHECK(GetExistingTraceRestrictProgram(TileXY(10,10),TRACK_X)->items[1].base()==config);
	TraceRestrictInstructionItem item(program->items[0].base());
	item.SetAuxField(to_underlying(AutoYieldRole::Main));
	REQUIRE(CmdProgramSignalTraceRestrict(DoCommandFlag::Execute,tile,TRACK_X,TRDCT_MODIFY_ITEM,0,item.base(),"").Succeeded());
	item.SetAuxField(to_underlying(AutoYieldRole::Approach));
	REQUIRE(CmdProgramSignalTraceRestrict(DoCommandFlag::Execute,tile,TRACK_X,TRDCT_MODIFY_ITEM,0,item.base(),"").Succeeded());
	CHECK(program->items[1].base()==AUTO_YIELD_DEFAULT_CONFIG);
	CHECK(CmdProgramSignalTraceRestrict({},tile,TRACK_X,TRDCT_MODIFY_DUAL_ITEM,0,(1001u<<16)|160,"").Failed());
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield speed cap - clamped equality applies to multi-main shared exits")
{
	IndependentApproach();Place(fast,2,16);Register(slow);Register(fast);
	Marker(3,10,AutoYieldRole::Approach,membership->index.base(),TEST_YIELD_CONFIG|100);
	Place(slow,14,12);Execute(slow,10,12,TRPISP_ACQUIRE);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK((Execute(slow,18,12).flags&TRPRF_WAIT_AT_PBS)==0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield speed cap - mph and kmh input conversion does not leak into game state")
{
	const uint internal=160;
	const uint8_t unit=GENERATE(0,1,2,3);
	AutoRestoreBackup<uint8_t> units(_settings_game.locale.units_velocity,unit);
	AutoRestoreBackup new_units(_settings_newgame.locale.units_velocity,unit);
	const uint displayed=ConvertKmhishSpeedToDisplaySpeed(internal,VehicleType::Train);
	const uint round_trip=ConvertDisplaySpeedToKmhishSpeed(displayed,VehicleType::Train);
	CHECK(round_trip>0);CHECK(round_trip<=UINT16_MAX);
	Marker(3,10,AutoYieldRole::Approach,membership->index.base(),TEST_YIELD_CONFIG|internal);
	Register(slow);Register(medium);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster));
	CHECK(GetExistingTraceRestrictProgram(TileXY(3,10),TRACK_X)->items[1].base()==(TEST_YIELD_CONFIG|160));
}


class AutomaticYieldPassengerFixture : public AutomaticYieldFixture {
protected:
	AutoRestoreBackup<CargoClasses> passenger_class{CargoSpec::Get(0)->classes,CargoClasses{CargoClass::Passengers}};
	AutoRestoreBackup<CargoClasses> freight_class{CargoSpec::Get(1)->classes,CargoClasses{CargoClass::Bulk}};
	void Load(Train *v, CargoType cargo=CargoType{0}) {
		v->cargo_type=cargo;v->cargo_cap=10;
		v->cargo.Append(CargoPacket::Create(uint16_t{1},uint16_t{0},StationID::Invalid(),TileXY(1,1),Money{0}));
	}
};

TEST_CASE_METHOD(AutomaticYieldPassengerFixture, "Automatic yield passenger priority - only equal effective speeds prefer loaded passenger trains")
{
	bool expected=true;
	SECTION("identical actual maximum speeds") { fast->vcache.cached_max_speed=100;Load(fast); }
	SECTION("identical clamped speeds") { Marker(3,10,AutoYieldRole::Approach,membership->index.base(),TEST_YIELD_CONFIG|100);Load(fast); }
	SECTION("slower passenger train cannot outrank freight") { fast->vcache.cached_max_speed=80;Load(fast);expected=false; }
	SECTION("empty passenger train gets no special priority") { fast->vcache.cached_max_speed=100;fast->cargo_type=CargoType{0};fast->cargo_cap=10;expected=false; }
	SECTION("loaded freight gets no passenger priority") { fast->vcache.cached_max_speed=100;Load(fast,CargoType{1});expected=false; }
	SECTION("both trains carry passengers") { fast->vcache.cached_max_speed=100;Load(fast);Load(slow);expected=false; }
	Register(slow);Register(fast);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding)==expected);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait)==expected);
	CHECK(((Execute(slow,10,10).flags&TRPRF_DENY)!=0)==expected);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPassengerFixture, "Automatic yield passenger priority - unloading is reflected in the next evaluation")
{
	fast->vcache.cached_max_speed=100;Load(fast);Register(slow);Register(fast);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	fast->cargo.Truncate();
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	Load(fast);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
}

TEST_CASE_METHOD(AutomaticYieldPassengerFixture, "Automatic yield passenger priority - payload on following parts counts")
{
	fast->vcache.cached_max_speed=100;
	Train *coach=MakeTrain();coach->SetWagon();coach->owner=fast->owner;fast->SetNext(coach);Load(coach);
	Register(slow);Register(fast);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK_FALSE(EvaluateAutoYield(fast,membership->index.base(),AutoYieldCondition::MustWait));
}


TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield defaults - new detectors use five percent and rail speed while existing values survive")
{
	CHECK(AUTO_YIELD_DEFAULT_CONFIG==(5u<<16));
	TraceRestrictInstructionItem item{};item.SetType(TRIT_AUTO_YIELD_AREA);item.SetAuxField(to_underlying(AutoYieldRole::Approach));item.SetValue(membership->index);
	REQUIRE(CmdProgramSignalTraceRestrict(DoCommandFlag::Execute,TileXY(10,10),TRACK_X,TRDCT_INSERT_ITEM,0,item.base(),"").Succeeded());
	CHECK(GetExistingTraceRestrictProgram(TileXY(10,10),TRACK_X)->items[1].base()==AUTO_YIELD_DEFAULT_CONFIG);
	CHECK(GetExistingTraceRestrictProgram(TileXY(3,10),TRACK_X)->items[1].base()==TEST_YIELD_CONFIG);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield defaults - five percent threshold is applied after the cap")
{
	const uint cap=GENERATE(100,104,105,160);
	Marker(3,10,AutoYieldRole::Approach,membership->index.base(),AUTO_YIELD_DEFAULT_CONFIG|cap);
	Register(slow);Register(fast);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding)==(cap>=105));
}


TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield speed cap - the detector uses its own track on mixed rail type tiles")
{
	AutoRestoreBackup<uint16_t> primary_limit(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->max_speed,0);
	AutoRestoreBackup<uint16_t> secondary_limit(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_ELECTRIC))->max_speed,100);
	const TileIndex tile=TileXY(3,20);
	MakeRailNormal(tile,_current_company,TRACK_BIT_HORZ,RAILTYPE_RAIL);SetSecondaryRailType(tile,RAILTYPE_ELECTRIC);
	SB(_m[tile].m5,6,2,to_underlying(RailTileType::Signals));
	SetPresentSignals(tile,SignalAlongTrackdir(TrackToTrackdir(TRACK_LOWER)));SetSignalType(tile,TRACK_LOWER,SignalType::Path);
	auto *p=GetTraceRestrictProgram(MakeTraceRestrictRefId(tile,TRACK_LOWER),true);
	TraceRestrictInstructionItem item{};item.SetType(TRIT_AUTO_YIELD_AREA);item.SetAuxField(to_underlying(AutoYieldRole::Approach));item.SetValue(membership->index);
	p->items={item.AsProgramItem(),TraceRestrictProgramItem{AUTO_YIELD_DEFAULT_CONFIG}};
	REQUIRE(p->Validate().Succeeded());InvalidateAutoYieldAreas();UpdateAutoYieldAreas();
	Register(slow);Register(fast);
	CHECK(GetRailTypeByTrack(tile,TRACK_LOWER)==RAILTYPE_ELECTRIC);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Faster));
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
}


TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield speed cap - converting a single word action safely creates the default secondary word")
{
	const TileIndex tile=TileXY(10,10);
	auto *p=GetTraceRestrictProgram(MakeTraceRestrictRefId(tile,TRACK_X),false);
	TraceRestrictInstructionItem deny{};deny.SetType(TRIT_PF_DENY);p->items={deny.AsProgramItem()};p->items.shrink_to_fit();REQUIRE(p->Validate().Succeeded());
	TraceRestrictInstructionItem detector{};detector.SetType(TRIT_AUTO_YIELD_AREA);detector.SetAuxField(to_underlying(AutoYieldRole::Approach));detector.SetValue(membership->index);
	GameRandomSeedChecker random_checker;
	REQUIRE(CmdProgramSignalTraceRestrict({},tile,TRACK_X,TRDCT_MODIFY_ITEM,0,detector.base(),"").Succeeded());
	CHECK(p->items.size()==1);
	REQUIRE(CmdProgramSignalTraceRestrict(DoCommandFlag::Execute,tile,TRACK_X,TRDCT_MODIFY_ITEM,0,detector.base(),"").Succeeded());
	REQUIRE(p->items.size()==2);
	CHECK(p->items[1].base()==AUTO_YIELD_DEFAULT_CONFIG);CHECK(p->Validate().Succeeded());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPassengerFixture, "Automatic yield passenger proximity - only nearby same speed followers cause a diversion")
{
	const uint gap = GENERATE(10u,17u,18u,40u);
	for(uint x=28;x<=110;x++) MakeRailNormal(TileXY(x,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Marker(27,10,AutoYieldRole::Approach);
	Marker(80,10,AutoYieldRole::Main);Marker(100,10,AutoYieldRole::Clear);
	fast->vcache.cached_max_speed=100;Load(fast);
	Place(slow,60,10);Place(fast,60-gap,10);Register(slow);Register(fast);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding)==(gap<=17));
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait)==(gap<=17));
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPassengerFixture, "Automatic yield passenger proximity - opposite directions never gain a proximity priority")
{
	fast->vcache.cached_max_speed=100;Load(fast);fast->direction=Direction::NE;
	Register(slow);Register(fast);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
}

TEST_CASE_METHOD(AutomaticYieldPassengerFixture, "Automatic yield passenger priority - a short unload does not flicker the passenger classification")
{
	fast->vcache.cached_max_speed=100;Load(fast);Register(slow);Register(fast);
	fast->current_order.MakeLoading(true);fast->cargo.Truncate();
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	fast->current_order.MakeGoToStation(StationID{123});
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - a short priority stop does not release a waiting train")
{
	SetupPlatform(true);Register(slow);Register(medium);
	Place(slow,14,8);Execute(slow,18,8,TRPISP_ACQUIRE);
	Place(medium,14,12);Execute(medium,18,12,TRPISP_ACQUIRE);
	medium->last_station_visited=platform_station->index;medium->current_order.MakeLoading(true);
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK((Execute(slow,18,8).flags&TRPRF_WAIT_AT_PBS)!=0);
	CHECK_FALSE(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate));
	SECTION("bounded short stop") {
		medium->current_order_time=255;
		CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
		medium->current_order_time=256;
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	}
	SECTION("full load cannot hold the area forever") {
		medium->current_order.SetLoadType(OrderLoadType::FullLoad);
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	}
	SECTION("a manual stop releases priority") {
		medium->vehstatus.Set(VehState::Stopped);
		CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	}
	CHECK(random_checker.Check());CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield platform - turnover cannot bypass a short higher priority station stop")
{
	SetupPlatform(true);Register(slow);Register(medium);Register(fast);
	Place(slow,14,8);Execute(slow,18,8,TRPISP_ACQUIRE);
	Place(medium,14,12);Execute(medium,18,12,TRPISP_ACQUIRE);
	medium->last_station_visited=platform_station->index;medium->current_order.MakeLoading(true);
	fast->vcache.cached_max_speed=80;
	Train *follower=MakeActor(1,10,200);Register(follower);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::Evacuate));
	CHECK((Execute(slow,18,8).flags&TRPRF_WAIT_AT_PBS)!=0);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield reservation - pending transactions preserve cancellation and capacity")
{
	TraceRestrictSlot *pending=Resource(AUTO_YIELD_PENDING_REF);REQUIRE(pending!=nullptr);
	TraceRestrictSlotTemporaryState temporary;temporary.PushToChangeStack();
	Execute(fast,3,10,TRPISP_ACQUIRE_TEMP_STATE);
	Execute(fast,10,12,TRPISP_ACQUIRE_TEMP_STATE);
	CHECK(membership->IsOccupant(fast->index));CHECK(pending->IsOccupant(fast->index));
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->IsOccupant(fast->index));
	temporary.PopFromChangeStackRevertTemporaryChanges(fast->index);
	CHECK(membership->occupants.empty());CHECK(pending->occupants.empty());
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->occupants.empty());
	CHECK_FALSE(fast->vehicle_flags.Test(VehicleFlag::HaveSlot));
	temporary.PushToChangeStack();Execute(fast,3,10,TRPISP_ACQUIRE_TEMP_STATE);
	temporary.PopFromChangeStackApplyTemporaryChanges(fast);
	CHECK(membership->IsOccupant(fast->index));CHECK(pending->IsOccupant(fast->index));
	SECTION("manual source cancellation removes pending and crossing does not reclaim") {
		membership->Vacate(fast);Execute(fast,3,10,TRPISP_RELEASE_FRONT);
		CHECK(membership->occupants.empty());CHECK(pending->occupants.empty());
	}
	SECTION("an unreserved cancelled path is reconciled") {
		AutoRestoreBackup ticks(_state_ticks,StateTicks{0});AutoYieldGameTick();
		CHECK(membership->occupants.empty());CHECK(pending->occupants.empty());
	}
	SECTION("turning the feature off releases pending claims") {
		_settings_game.vehicle.automatic_yield=false;AutoYieldSettingsChanged();
		CHECK(membership->occupants.empty());CHECK(pending->occupants.empty());
	}
	SECTION("a full source cannot create an orphan pending claim") {
		membership->max_occupancy=1;
		TraceRestrictSlotTemporaryState blocked;blocked.PushToChangeStack();
		CHECK((Execute(medium,3,10,TRPISP_ACQUIRE_TEMP_STATE).flags&TRPRF_WAIT_AT_PBS)!=0);
		CHECK_FALSE(membership->IsOccupant(medium->index));CHECK_FALSE(pending->IsOccupant(medium->index));
		blocked.PopFromChangeStackApplyTemporaryChanges(medium);
		CHECK_FALSE(medium->vehicle_flags.Test(VehicleFlag::HaveSlot));
	}
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield reservation - an owned path registers before entry and survives until physical confirmation")
{
	Place(slow,2,10);
	for(uint x=2;x<=4;x++)REQUIRE(TryReserveRailTrack(TileXY(x,10),TRACK_X));
	REQUIRE(GetTrainForReservation(TileXY(3,10),TRACK_X)==slow);
	Execute(slow,3,10,TRPISP_ACQUIRE);
	TraceRestrictSlot *pending=Resource(AUTO_YIELD_PENDING_REF);REQUIRE(pending!=nullptr);
	CHECK(membership->IsOccupant(slow->index));CHECK(pending->IsOccupant(slow->index));
	AutoRestoreBackup ticks(_state_ticks,StateTicks{0});AutoYieldGameTick();
	CHECK(membership->IsOccupant(slow->index));
	Execute(slow,3,10,TRPISP_RELEASE_FRONT);
	CHECK(pending->occupants.empty());
	for(uint x=2;x<=4;x++)UnreserveRailTrack(TileXY(x,10),TRACK_X);
	AutoYieldGameTick();CHECK(membership->IsOccupant(slow->index));
	Execute(slow,27,10,TRPISP_RELEASE_BACK);
	CHECK(membership->occupants.empty());CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield reservation - an awaited express keeps its pending entry during a temporary PBS gap")
{
	Place(fast,2,10);
	Execute(fast,3,10,TRPISP_PBS_RES_END_ACQUIRE);
	Register(slow);
	Place(slow,14,12);
	Execute(slow,10,12,TRPISP_ACQUIRE);
	TraceRestrictSlot *targets=nullptr;
	for (auto *slot : TraceRestrictSlot::Iterate()) if (slot->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets) && slot->IsOccupant(fast->index)) targets=slot;
	REQUIRE(targets!=nullptr);
	REQUIRE(Resource(AUTO_YIELD_PENDING_REF)->IsOccupant(fast->index));
	bool retained=true;
	SECTION("a train waiting for a new PBS route remains a contender") {}
	SECTION("an express that reverses away releases its old entry") { fast->direction=Direction::NE; retained=false; }
	SECTION("manual source cancellation is authoritative") { membership->Vacate(fast); retained=false; }
	SECTION("a stopped express no longer keeps the slow train waiting") { fast->vehstatus.Set(VehState::Stopped); retained=false; }
	GameRandomSeedChecker random_checker;
	AutoRestoreBackup ticks(_state_ticks,StateTicks{0});AutoYieldGameTick();
	CHECK(membership->IsOccupant(fast->index)==retained);
	CHECK(Resource(AUTO_YIELD_PENDING_REF)->IsOccupant(fast->index)==retained);
	CHECK(targets->IsOccupant(fast->index)==retained);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield pre-fork refresh - protected reservations remain untouched")
{
	const uint last = GENERATE(9u,14u);
	Register(slow); Register(medium);
	slow->current_order.MakeGoToStation(StationID{0});
	for (uint x = 7; x <= last; x++) REQUIRE(TryReserveRailTrack(TileXY(x,10), TRACK_X));
	SECTION("the feature is disabled") { _settings_game.vehicle.automatic_yield = false; }
	SECTION("manual slot cancellation is authoritative") { membership->Vacate(slow); }
	SECTION("a manually stopped train keeps its route") { slow->vehstatus.Set(VehState::Stopped); }
	SECTION("a reversing train keeps its route") { slow->flags.Set(VehicleRailFlag::Reversing); }
	SECTION("a player forcing a signal retains control") { slow->force_proceed = TFP_SIGNAL; }
	SECTION("a committed siding claim is not reconsidered") { REQUIRE(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->Occupy(slow)); }
	SECTION("coupling work is not reconsidered") { slow->current_order.MakeWaitCouple(); }
	GameRandomSeedChecker random_checker;
	AutoRestoreBackup ticks(_state_ticks, StateTicks{(8 - (slow->index.base() & 7)) & 7});
	AutoYieldGameTick();
	for (uint x = 7; x <= last; x++) CHECK(GetReservedTrackbits(TileXY(x,10)) == TRACK_BIT_X);
	CHECK(GetReservedTrackbits(TileXY(10,12)) == TRACK_BIT_NONE);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield pre-fork refresh - a reservation beyond Main no longer commits the straight branch")
{
	Station *target=Station::Create(TileXY(40,10));target->owner=_current_company;
	target->facilities={StationFacility::Train};target->train_station=TileArea(target->xy,1,1);
	target->rect.BeforeAddTile(target->xy,StationRect::ADD_FORCE);
	MakeRailStation(target->xy,_current_company,target->index,Axis::X,0,RAILTYPE_RAIL);
	slow->current_order.MakeGoToStation(target->index);slow->dest_tile=target->xy;
	Register(slow);Register(medium);
	for(uint x=7;x<=14;x++)REQUIRE(TryReserveRailTrack(TileXY(x,10),TRACK_X));
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	REQUIRE(TrainReservationPassesThroughTile(slow,TileXY(10,10),TRACK_X));
	GameRandomSeedChecker random_checker;
	AutoRestoreBackup ticks(_state_ticks,StateTicks{(8-(slow->index.base()&7))&7});
	AutoYieldGameTick();
	CHECK_FALSE(TrainReservationPassesThroughTile(slow,TileXY(10,10),TRACK_X));
	/* This minimal actor may fail the normal PBS safe-end check. Either a
	 * committed siding or its normal failed-reservation stop is safe; it must
	 * never retain the now-invalid straight reservation past the fork. */
	const bool siding_reserved=TrainReservationPassesThroughTile(slow,TileXY(10,12),TRACK_X);
	const bool claimed=Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->IsOccupant(slow->index);
	CHECK(siding_reserved==claimed);
	CHECK((siding_reserved || slow->flags.Test(VehicleRailFlag::Stuck)));
	CHECK(slow->tile==TileXY(7,10));
	CHECK(slow->current_order.GetDestination()==target->index);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield forward proofs - depot turnarounds are not a siding still ahead")
{
	MakeRailDepot(TileXY(1,10),_current_company,DepotID{0},DiagDirection::SW,RAILTYPE_RAIL);
	MakeRailDepot(TileXY(40,10),_current_company,DepotID{1},DiagDirection::NE,RAILTYPE_RAIL);
	for(uint x=20;x<=21;x++)MakeRailNormal(TileXY(x,20),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Place(fast,20,20);Place(medium,21,20);Place(slow,25,10);
	slow->current_order.MakeGoToDepot(DepotID{1},{});slow->dest_tile=TileXY(40,10);
	Register(slow);
	GameRandomSeedChecker random_checker;
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield depot - departing reservations register and temporary failures roll back")
{
	slow->track = TRACK_BIT_DEPOT;
	bool allowed = true;
	SECTION("a moving depot departure can register") { }
	SECTION("a parked train does not register") { slow->vehstatus.Set(VehState::Stopped); allowed = false; }
	SECTION("a crashed train does not register") { slow->vehstatus.Set(VehState::Crashed); allowed = false; }
	GameRandomSeedChecker random_checker;
	TraceRestrictSlot *pending = Resource(AUTO_YIELD_PENDING_REF); REQUIRE(pending != nullptr);
	TraceRestrictSlotTemporaryState temporary; temporary.PushToChangeStack();
	Execute(slow, 3, 10, TRPISP_ACQUIRE_TEMP_STATE);
	CHECK(membership->IsOccupant(slow->index) == allowed);
	temporary.PopFromChangeStackRevertTemporaryChanges(slow->index);
	CHECK(membership->occupants.empty()); CHECK(pending->occupants.empty());
	Execute(slow, 3, 10, TRPISP_PBS_RES_END_ACQUIRE);
	CHECK(membership->IsOccupant(slow->index) == allowed);
	CHECK(pending->IsOccupant(slow->index) == allowed);
	CHECK_FALSE(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::MustWait));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield depot - reconciliation preserves only a live reserved departure")
{
	Place(slow, 1, 10); slow->track = TRACK_BIT_DEPOT;
	Place(fast, 30, 20); Place(medium, 31, 20);
	MakeRailDepot(TileXY(1, 10), _current_company, DepotID{0}, DiagDirection::SW, RAILTYPE_RAIL);
	for (uint x = 1; x <= 4; x++) REQUIRE(TryReserveRailTrack(TileXY(x, 10), TRACK_X));
	REQUIRE(TrainReservationPassesThroughTile(slow, TileXY(3, 10), TRACK_X));
	CHECK_FALSE(TrainReservationPassesThroughTile(slow, TileXY(3, 10), TRACK_Y));
	CHECK(TrainReservationPassesThroughTile(slow, TileXY(3, 10)));
	CHECK(GetTrainForReservation(TileXY(3, 10), TRACK_X) == nullptr);
	Execute(slow, 3, 10, TRPISP_PBS_RES_END_ACQUIRE);
	TraceRestrictSlot *pending = Resource(AUTO_YIELD_PENDING_REF); REQUIRE(pending != nullptr);
	REQUIRE(membership->IsOccupant(slow->index)); REQUIRE(pending->IsOccupant(slow->index));
	bool retained = true;
	SECTION("a valid departure survives the cleanup tick") { }
	SECTION("a cancelled path releases its pending membership") { UnreserveRailTrack(TileXY(3, 10), TRACK_X); retained = false; }
	SECTION("a stopped depot train releases its pending membership") { slow->vehstatus.Set(VehState::Stopped); retained = false; }
	GameRandomSeedChecker random_checker;
	AutoRestoreBackup ticks(_state_ticks, StateTicks{0}); AutoYieldGameTick();
	CHECK(membership->IsOccupant(slow->index) == retained);
	CHECK(pending->IsOccupant(slow->index) == retained);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield reservation - private automatic slots accept foreign trains without changing ordinary permissions")
{
	AutoRestoreBackup sharing(_settings_game.economy.infrastructure_sharing[0],true);
	slow->owner=CompanyID{1};fast->owner=CompanyID{2};
	REQUIRE_FALSE(membership->flags.Test(TraceRestrictSlot::Flag::Public));
	CHECK_FALSE(membership->IsUsableByOwner(slow->owner));
	Register(slow);Register(fast);
	CHECK(membership->IsOccupant(slow->index));CHECK(membership->IsOccupant(fast->index));
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	Execute(slow,10,12,TRPISP_ACQUIRE);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->IsOccupant(slow->index));
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	Execute(slow,27,10,TRPISP_RELEASE_BACK);
	CHECK_FALSE(membership->IsOccupant(slow->index));
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->occupants.empty());
	CHECK_FALSE(membership->flags.Test(TraceRestrictSlot::Flag::Public));
	CHECK_FALSE(membership->IsUsableByOwner(fast->owner));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield reservation - downstream edits release pending without evicting entered members")
{
	Execute(fast,3,10,TRPISP_PBS_RES_END_ACQUIRE);Register(slow);
	CHECK(Resource(AUTO_YIELD_PENDING_REF)->IsOccupant(fast->index));
	GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X),false)->items.clear();
	InvalidateAutoYieldAreas();UpdateAutoYieldAreas();
	CHECK_FALSE(membership->IsOccupant(fast->index));CHECK(membership->IsOccupant(slow->index));
	CHECK(Resource(AUTO_YIELD_PENDING_REF)==nullptr);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldPassengerFixture, "Automatic yield parallel exit - a nearby ready passenger siding precedes equal speed main freight")
{
	UseExitOnly();fast->vcache.cached_max_speed=100;Load(fast);
	Register(slow);Register(fast);Place(slow,9,10);Place(fast,17,12);
	Execute(fast,18,12,TRPISP_PBS_RES_END_ACQUIRE);
	const bool blocked=GENERATE(false,true);
	if(blocked){
		auto*p=Marker(23,10,AutoYieldRole::Approach);
		TraceRestrictInstructionItem deny{};deny.SetType(TRIT_PF_DENY);p->items={deny.AsProgramItem()};
		REQUIRE(p->Validate().Succeeded());InvalidateAutoYieldAreas();UpdateAutoYieldAreas();
	}
	GameRandomSeedChecker random_checker;
	const auto main=Execute(slow,10,10);
	CHECK(((main.flags&TRPRF_WAIT_AT_PBS)!=0)==!blocked);
	CHECK(((main.flags&TRPRF_PBS_RES_END_WAIT)!=0)==!blocked);
	CHECK((main.flags&TRPRF_DENY)==0);
	CHECK((Execute(fast,18,12).flags&TRPRF_WAIT_AT_PBS)==0);
	CHECK(random_checker.Check());CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldPassengerFixture, "Automatic yield parallel exit - a waiting passenger cannot block diversion to a free siding")
{
 UseExitOnly();fast->vcache.cached_max_speed=100;Load(fast);
 UpperSiding(true);
 Register(slow);Register(fast);Register(medium);
 Place(slow,7,10);Place(fast,17,12);Place(medium,5,10);
 Execute(fast,18,12,TRPISP_PBS_RES_END_ACQUIRE);
 REQUIRE(EvaluateAutoYield(fast,membership->index.base(),AutoYieldCondition::MustWait));
 REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
 GameRandomSeedChecker random_checker;
 /* Deny Main to select the empty siding. A plain wait here would commit
  * the freight to Main and hold the faster follower its passenger awaits. */
 CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
 CHECK((Execute(fast,18,12).flags&TRPRF_WAIT_AT_PBS)!=0);
 CHECK(random_checker.Check());CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield candidate Main - reject a slow detour onto a fast feeder before merging")
{
 UseExitOnly();ParallelBranch();
 for(uint x=1;x<8;x++)MakeRailNormal(TileXY(x,8),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
 MakeRailNormal(TileXY(8,8),_current_company,TRACK_BIT_X|TRACK_BIT_LOWER,RAILTYPE_RAIL);
 Place(slow,7,10);Place(fast,2,8);Place(medium,35,10);
 Register(slow);Register(fast);
 /* Ambiguous exits prevent the older unique-common-clearance heuristic.
  * The candidate Main itself still proves the attempted shared approach. */
 Marker(29,10,AutoYieldRole::Clear);
 bool full=false;
 SECTION("a free siding allows diversion before the merge") {}
 SECTION("a full siding cannot create an unreproducible turnover wait") {Place(medium,14,12);medium->vehstatus.Set(VehState::Stopped);full=true;}
 GameRandomSeedChecker random_checker;
 const auto main=Execute(slow,10,8);
 CHECK(((main.flags&TRPRF_DENY)!=0)==!full);
 if(full)CHECK((main.flags&TRPRF_PBS_RES_END_WAIT)==0);
 else CHECK((Execute(slow,18,12).flags&TRPRF_DENY)==0);
 CHECK(random_checker.Check());CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldMultipleMainFixture, "Automatic yield destination merge - a second main cannot hide a shared forward destination outlet")
{
 UseExitOnly();IndependentApproach();
 MakeRailNormal(TileXY(14,16),_current_company,TRACK_BIT_X|TRACK_BIT_RIGHT,RAILTYPE_RAIL);
 MakeRailNormal(TileXY(14,17),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
 MakeRailNormal(TileXY(14,18),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
 for(uint x=15;x<20;x++)MakeRailNormal(TileXY(x,18),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
 MakeRailDepot(TileXY(20,18),_current_company,DepotID{1},DiagDirection::NE,RAILTYPE_RAIL);
 MakeRailDepot(TileXY(40,10),_current_company,DepotID{0},DiagDirection::NE,RAILTYPE_RAIL);
 slow->current_order.MakeGoToDepot(DepotID{0},{});fast->current_order.MakeGoToDepot(DepotID{0},{});
 Place(fast,2,16);Register(slow);Register(fast);
 bool expected=true,full=false;
 SECTION("the active forward destinations share a directed clearance") {}
 SECTION("nearest depot is not an explicit target") {fast->current_order.MakeGoToDepot(DepotID{0},{},ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS,ODATFB_NEAREST_DEPOT);expected=false;}
 SECTION("another destination does not establish the same outlet") {fast->current_order.MakeGoToDepot(DepotID{1},{});expected=false;}
 SECTION("different directed clearances do not establish a common outlet") {Marker(18,18,AutoYieldRole::Clear);fast->current_order.MakeGoToDepot(DepotID{1},{});expected=false;}
 SECTION("ordinary restrictions still block the destination forecast") {
  auto*p=Marker(18,16,AutoYieldRole::Approach,INVALID_TRACE_RESTRICT_SLOT_ID.base());TraceRestrictInstructionItem deny{};deny.SetType(TRIT_PF_DENY);p->items={deny.AsProgramItem()};REQUIRE(p->Validate().Succeeded());InvalidateAutoYieldAreas();UpdateAutoYieldAreas();expected=false;
 }
 SECTION("opposing traffic has no forward destination forecast") {fast->direction=Direction::NE;expected=false;}
 SECTION("manual cancellation still opts out") {membership->Vacate(fast);expected=false;}
 SECTION("equal speed trains gain no new priority") {fast->vcache.cached_max_speed=100;expected=false;}
 SECTION("a disconnected merge cannot create a forecast") {MakeRailNormal(TileXY(24,12),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);expected=false;}
 SECTION("multiple forward outlets to the same target remain ambiguous") {UpperSiding(true);Marker(19,12,AutoYieldRole::Clear);expected=false;}
 SECTION("a siding ending at another clearance cannot justify the diversion") {Marker(19,12,AutoYieldRole::Clear);expected=false;}
 SECTION("a short siding cannot be forced to hold a long train") {slow->gcache.cached_total_length=20*TILE_SIZE;expected=false;}
 SECTION("a full siding cannot be forced open") {Place(medium,14,12);medium->vehstatus.Set(VehState::Stopped);full=true;expected=false;}
 GameRandomSeedChecker random_checker;
 CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding)==expected);
 const auto main=Execute(slow,10,10);
 CHECK(((main.flags&TRPRF_DENY)!=0)==(expected&&!full));
 if(full)CHECK((main.flags&TRPRF_PBS_RES_END_WAIT)==0);
 CHECK(random_checker.Check());CHECK(TraceRestrictSlot::ValidateVehicleIndex());
 if(expected&&!full){
  fast->current_order.MakeGoToDepot(DepotID{1},{});
  CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
  fast->current_order.MakeGoToDepot(DepotID{0},{});
  CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
 }
}


TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield registration - simulated bridge detectors retain timing and rollback")
{
	const auto mode = GENERATE(AutoYieldRegistration::Reservation, AutoYieldRegistration::Front, AutoYieldRegistration::Tail);
	const bool entrance = GENERATE(false, true);
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t(GENERATE(TBM_ORIGINAL, TBM_REALISTIC)));
	Marker(3,10,AutoYieldRole::Approach,membership->index.base(),AUTO_YIELD_DEFAULT_CONFIG | (uint32_t(to_underlying(mode)) << 26));
	MakeRailBridgeRamp(TileXY(3,10), _current_company, 0, entrance ? DiagDirection::SW : DiagDirection::NE, RAILTYPE_RAIL, false);
	if (entrance) SetTunnelBridgeSignalSimulationEntrance(TileXY(3,10));
	else SetTunnelBridgeSignalSimulationExit(TileXY(3,10));
	MakeRailBridgeRamp(TileXY(entrance ? 5 : 1,10), _current_company, 0, entrance ? DiagDirection::NE : DiagDirection::SW, RAILTYPE_RAIL, false);
	SetBridgeMiddle(TileXY(entrance ? 4 : 2,10), Axis::X);
	if (entrance) SetTunnelBridgeSignalSimulationExit(TileXY(5,10));
	else SetTunnelBridgeSignalSimulationEntrance(TileXY(1,10));
	SetTunnelBridgeRestrictedSignal(TileXY(3,10), true);
	InvalidateAutoYieldAreas(); UpdateAutoYieldAreas();
	REQUIRE(Resource(AUTO_YIELD_PENDING_REF) != nullptr);
	GameRandomSeedChecker random_checker;
	{
		TraceRestrictProgramInput input(TileXY(3,10), TRACKDIR_X_NE, nullptr, nullptr);
		input.permitted_slot_operations = TRPISP_RELEASE_FRONT | TRPISP_RELEASE_BACK;
		TraceRestrictProgramResult out;
		GetExistingTraceRestrictProgram(input.tile,TRACK_X)->Execute(slow,input,out);
		CHECK_FALSE(membership->IsOccupant(slow->index));
	}
	{
		TraceRestrictSlotTemporaryState temporary; temporary.PushToChangeStack();
		Execute(slow,3,10,TRPISP_ACQUIRE_TEMP_STATE);
		CHECK(membership->IsOccupant(slow->index) == (mode == AutoYieldRegistration::Reservation));
		temporary.PopFromChangeStackRevertTemporaryChanges(slow->index);
		CHECK_FALSE(membership->IsOccupant(slow->index));
	}
	Execute(slow,3,10,TRPISP_PBS_RES_END_ACQUIRE);
	CHECK(membership->IsOccupant(slow->index) == (mode == AutoYieldRegistration::Reservation));
	Execute(slow,3,10,TRPISP_RELEASE_FRONT);
	CHECK(membership->IsOccupant(slow->index) == (mode != AutoYieldRegistration::Tail));
	Execute(slow,3,10,TRPISP_RELEASE_BACK);
	REQUIRE(membership->IsOccupant(slow->index));
	CHECK_FALSE(Resource(AUTO_YIELD_PENDING_REF)->IsOccupant(slow->index));
	Register(medium);
	Execute(medium,3,10,TRPISP_RELEASE_BACK);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	Execute(slow,27,10,TRPISP_RELEASE_BACK);
	CHECK_FALSE(membership->IsOccupant(slow->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
	if (mode == AutoYieldRegistration::Reservation) {
		membership->Vacate(slow);
		Execute(slow,3,10,TRPISP_RELEASE_FRONT);
		CHECK(membership->IsOccupant(slow->index) == (_settings_game.vehicle.train_braking_model != TBM_REALISTIC));
		membership->Vacate(slow);
	}
	CHECK(random_checker.Check());
}


TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield independent exits - a forbidden depot return cannot block a separate departure")
{
	for (uint x = 1; x <= 40; x++) MakeRailNormal(TileXY(x,20),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Marker(3,20,AutoYieldRole::Approach); Marker(10,20,AutoYieldRole::Main); Marker(27,20,AutoYieldRole::Clear);
	MakeRailNormal(TileXY(15,20),_current_company,TRACK_BIT_X | TRACK_BIT_RIGHT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(15,21),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailDepot(TileXY(15,22),_current_company,DepotID{1},DiagDirection::NW,RAILTYPE_RAIL);
	const TileIndex gate = TileXY(15,21);
	SB(_m[gate].m5,6,2,to_underlying(RailTileType::Signals));
	SetPresentSignals(gate,SignalAlongTrackdir(TRACKDIR_Y_SE));
	SetSignalType(gate,TRACK_Y,SignalType::PathOneWay);
	const bool station_target = GENERATE(false,true);
	if (station_target) {
		Station *target = Station::Create(TileXY(40,20)); target->owner = _current_company;
		target->facilities = {StationFacility::Train}; target->train_station = TileArea(target->xy,1,1);
		target->rect.BeforeAddTile(target->xy,StationRect::ADD_FORCE);
		MakeRailStation(target->xy,_current_company,target->index,Axis::X,0,RAILTYPE_RAIL);
		slow->current_order.MakeGoToStation(target->index);
	} else {
		MakeRailDepot(TileXY(40,20),_current_company,DepotID{0},DiagDirection::NE,RAILTYPE_RAIL);
		slow->current_order.MakeGoToDepot(DepotID{0},{});
	}
	Place(slow,7,20); Place(fast,9,10); Register(slow); Register(fast);
	[[maybe_unused]] bool independent = true;
	bool confirmed_conflict = false;
	SECTION("one-way return blocked: different exits can move together") { }
	SECTION("a passable reverse signal retains ambiguity") { SetSignalType(gate,TRACK_Y,SignalType::Path); independent = false; }
	SECTION("a missing return signal retains ambiguity") { MakeRailNormal(gate,_current_company,TRACK_BIT_Y,RAILTYPE_RAIL); independent = false; }
	SECTION("changing the target to this depot invalidates independence") { slow->current_order.MakeGoToDepot(DepotID{1},{}); independent = false; }
	SECTION("the passing train still has a conflicting tail") {
		confirmed_conflict = true;
		Train *tail = MakeActor(12,20,200); tail->SetMultiheaded(); fast->SetNext(tail); independent = false;
	}
	SECTION("a route merging before the clearance remains protected") {
		MakeRailNormal(TileXY(20,10),_current_company,TRACK_BIT_X | TRACK_BIT_RIGHT,RAILTYPE_RAIL);
		for (uint y = 11; y < 20; y++) MakeRailNormal(TileXY(20,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20,20),_current_company,TRACK_BIT_X | TRACK_BIT_LEFT,RAILTYPE_RAIL);
		independent = false;
	}
	GameRandomSeedChecker random_checker;
	const auto order = slow->current_order;
	const auto flags = slow->flags;
	const auto members = membership->occupants;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait) == confirmed_conflict);
	CHECK(slow->current_order.GetType() == order.GetType());
	CHECK(slow->current_order.GetDestination() == order.GetDestination());
	CHECK(slow->flags == flags); CHECK(membership->occupants == members);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}


TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield station access - a free platform does not require a free departure to avoid eviction")
{
	const bool exit_only = GENERATE(false,true);
	SetupPlatform(exit_only);
	for (uint x = 11; x <= 15; x++) MakeRailStation(TileXY(x,8),_current_company,platform_station->index,Axis::X,0,RAILTYPE_RAIL);
	platform_station->rect.BeforeAddTile(TileXY(11,8),StationRect::ADD_FORCE);
	platform_station->train_station = TileArea(TileXY(11,8),5,5);
	Marker(18,8,AutoYieldRole::Exit,membership->index.base(),TEST_YIELD_CONFIG | AUTO_YIELD_PLATFORM);
	slow->current_order.MakeGoToStation(platform_station->index);
	medium->current_order.MakeGoToDepot(DepotID{0},{});
	Place(medium,14,8); Register(slow); Register(medium); Register(fast);
	Execute(medium,exit_only ? 18 : 10,8,TRPISP_PBS_RES_END_ACQUIRE);
	for (uint x = 14; x < 20; x++) REQUIRE(TryReserveRailTrack(TileXY(x,8),TRACK_X));
	REQUIRE(TryReserveRailTrack(TileXY(20,8),TRACK_RIGHT));
	REQUIRE(TryReserveRailTrack(TileXY(20,9),TRACK_Y));
	REQUIRE(TryReserveRailTrack(TileXY(20,10),TRACK_LEFT));
	for (uint x = 21; x <= 27; x++) REQUIRE(TryReserveRailTrack(TileXY(x,10),TRACK_X));
	REQUIRE(GetTrainForReservation(TileXY(24,10),TRACK_X) == medium);
	bool must_evict = false;
	SECTION("safe free platform remains usable while its departure is reserved") { }
	SECTION("a nonmember physically occupies the otherwise free platform") {
		Train *blocker = MakeActor(14,12,80); blocker->vehstatus.Set(VehState::Stopped); must_evict = true;
	}
	SECTION("an unattributed reservation still occupies the platform") {
		SetRailStationReservation(TileXY(14,12),true); must_evict = true;
	}
	SECTION("a committed platform claim is not an empty place") {
		REQUIRE(Resource(MakeTraceRestrictRefId(TileXY(exit_only ? 18 : 10,12),TRACK_X))->Occupy(fast)); must_evict = true;
	}
	SECTION("a permanently disconnected platform exit cannot count as available") {
		MakeRailNormal(TileXY(20,12),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL); must_evict = true;
	}
	SECTION("a forbidden onward route cannot masquerade as usable parking") {
		auto *program = Marker(19,12,AutoYieldRole::Approach,INVALID_TRACE_RESTRICT_SLOT_ID.base());
		TraceRestrictInstructionItem deny{}; deny.SetType(TRIT_PF_DENY);
		program->items = {deny.AsProgramItem()}; REQUIRE(program->Validate().Succeeded());
		InvalidateAutoYieldAreas(); UpdateAutoYieldAreas(); must_evict = true;
	}
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate) == must_evict);
	if (!must_evict) {
		const auto main = Execute(slow,10,10);
		/* Rejection of Main is a diversion, not a demand to evict the other
		 * platform: a free parking route is legal with a busy shared exit. */
		CHECK(((main.flags & (TRPRF_WAIT_AT_PBS | TRPRF_PBS_RES_END_WAIT)) == 0 || (main.flags & TRPRF_DENY) != 0));
		CHECK((Execute(slow,exit_only ? 18 : 10,12).flags & TRPRF_DENY) == 0);
		CHECK((Execute(medium,18,8).flags & TRPRF_WAIT_AT_PBS) != 0);
	}
	CHECK(GetTrainForReservation(TileXY(24,10),TRACK_X) == medium);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(exit_only ? 18 : 10,8),TRACK_X))->IsOccupant(medium->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}


TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield compound inlets - bypass curves do not erase exclusive parking")
{
	UseExitOnly();
	MakeRailNormal(TileXY(14,10),_current_company,TRACK_BIT_X | TRACK_BIT_RIGHT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(14,11),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(14,12),_current_company,TRACK_BIT_X | TRACK_BIT_UPPER | TRACK_BIT_LEFT,RAILTYPE_RAIL);
	Register(slow); Register(fast);
	bool free = true;
	SECTION("an empty exclusive segment beyond the compound merge is usable") { }
	SECTION("physical nonmember occupancy is still counted") { Place(medium,16,12); free = false; }
	SECTION("a reversing foreign train still occupies the lane") { Place(medium,16,12); medium->direction = Direction::NE; medium->owner = CompanyID{1}; free = false; }
	SECTION("an unattributed reservation is still counted") { REQUIRE(TryReserveRailTrack(TileXY(16,12),TRACK_X)); free = false; }
	SECTION("the excluded junction cannot supply missing parking length") { slow->gcache.cached_total_length = 48; free = false; }
	SECTION("another train's lane claim remains authoritative") {
		REQUIRE(Resource(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X))->Occupy(medium)); free = false;
	}
	SECTION("an excluded crossing cannot supply missing parking length") {
		MakeRailNormal(TileXY(14,12),_current_company,TRACK_BIT_X | TRACK_BIT_Y,RAILTYPE_RAIL); slow->gcache.cached_total_length = 48; free = false;
	}
	SECTION("an occupied excluded junction still blocks admission") { Place(medium,14,12); medium->track = TRACK_BIT_LEFT; free = false; }
	SECTION("a crossing junction reservation still blocks admission") { REQUIRE(TryReserveRailTrack(TileXY(14,12),TRACK_LEFT)); free = false; }
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding) == free);
	CHECK(((Execute(slow,10,10).flags & TRPRF_DENY) != 0) == free);
	CHECK(membership->IsOccupant(slow->index));
	CHECK_FALSE(Resource(MakeTraceRestrictRefId(TileXY(18,12),TRACK_X))->IsOccupant(slow->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield parking segments - all compound boundaries use exclusive space")
{
	const bool exit_only = GENERATE(false, true);
	const uint extra = GENERATE(Catch::Generators::range(1u,32u));
	if (exit_only) UseExitOnly();
	const TrackBits tracks = static_cast<TrackBits>(TRACK_BIT_X | (extra << 1));
	MakeRailNormal(TileXY(14,12),_current_company,tracks,RAILTYPE_RAIL);
	Register(slow); Register(fast);
	bool free = true;
	SECTION("an empty segment after any junction or crossing is usable") { }
	SECTION("the boundary cannot lengthen a short segment") { slow->gcache.cached_total_length=48; free=false; }
	SECTION("physical occupancy on the boundary still prevents admission") { Place(medium,14,12); free=false; }
	SECTION("another reservation on the boundary still prevents admission") { REQUIRE(TryReserveRailTrack(TileXY(14,12),TRACK_X)); free=false; }
	SECTION("a main marker at the boundary cannot become parking") { Marker(14,12,AutoYieldRole::Main); SetTrackBits(TileXY(14,12),tracks); free=false; }
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding)==free);
	CHECK(((Execute(slow,10,10).flags & TRPRF_DENY)!=0)==free);
	CHECK(Resource(MakeTraceRestrictRefId(TileXY(exit_only ? 18 : 10,12),TRACK_X))->occupants.empty());
	CHECK(membership->IsOccupant(slow->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex()); CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield parking segments - bends use actual full and half tile lengths")
{
	const bool exit_only = GENERATE(false,true);
	if (exit_only) UseExitOnly();
	MakeRailNormal(TileXY(12,12),_current_company,TRACK_BIT_RIGHT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(12,13),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(12,14),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
	for (uint x=13;x<16;x++) MakeRailNormal(TileXY(x,14),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(16,14),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(16,13),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(16,12),_current_company,TRACK_BIT_LOWER,RAILTYPE_RAIL);
	Register(slow); Register(fast);
	const uint space = exit_only ? 200 : 160;
	bool free=true;
	SECTION("a train and its margin fit exactly") { slow->gcache.cached_total_length=space-TILE_SIZE; }
	SECTION("one pixel too long does not fit") { slow->gcache.cached_total_length=space-TILE_SIZE+1; free=false; }
	SECTION("a foreign train on a bend still blocks entry") { Place(medium,12,12);medium->track=TRACK_BIT_RIGHT;free=false; }
	SECTION("a bend reservation still blocks entry") { REQUIRE(TryReserveRailTrack(TileXY(12,12),TRACK_RIGHT));free=false; }
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding)==free);
	CHECK(((Execute(slow,10,10).flags & TRPRF_DENY)!=0)==free);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}


TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield lifecycle - missed clearance and reversed entry release only after the entire body leaves")
{
	Register(slow);
	const bool reversed = GENERATE(false, true);
	const bool tail_inside = GENERATE(false, true);
	Place(slow, reversed ? 1 : 30, 10);
	if (reversed) slow->direction = Direction::NE;
	if (tail_inside) {
		Train *tail = MakeActor(reversed ? 4 : 26, 10, 100);
		tail->SetWagon(); tail->direction = slow->direction; slow->SetNext(tail);
	}
	AutoRestoreBackup tick(_state_ticks, StateTicks{64});
	AutoYieldGameTick();
	CHECK(membership->IsOccupant(slow->index) == tail_inside);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldWideFixture, "Automatic yield conflict - a remote express on the same outlet does not hold a ready departure indefinitely")
{
	for (uint x=41; x<200; x++) MakeRailNormal(TileXY(x,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(27,10),TRACK_X),false)->items.clear();
	Marker(190,10,AutoYieldRole::Clear);
	Place(slow,180,10); Place(fast,30,10); Register(slow); Register(fast);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	Place(fast,177,10);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield departure - clearing the area marker is not releasing the express native block")
{
	DistantExpress(fast);
	Place(fast, 40, 4); fast->direction = Direction::NE;
	Place(slow, 18, 12); slow->cur_speed = 0;
	Register(slow); Register(fast);
	REQUIRE(Resource(MakeTraceRestrictRefId(TileXY(10, 12), TRACK_X))->Occupy(slow));
	/* No saved wait edge: this is an ordinary station departure considering
	 * its first arriving express. The block continues beyond Clear at 27. */
	GameRandomSeedChecker random;
	CHECK(EvaluateAutoYield(slow, membership->index.base(), AutoYieldCondition::MustWait));
	CHECK((Execute(slow, 18, 12).flags & TRPRF_WAIT_AT_PBS) != 0);
	CHECK(random.Check());
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

class AutomaticYieldTransformFixture : public AutomaticYieldFixture {
protected:
	uint transform = 0;
	TileIndex Mapped(uint x, uint y) const
	{
		if (transform & 1) x = 63-x;
		if (transform & 2) y = 63-y;
		if (transform & 4) std::swap(x,y);
		return TileXY(x,y);
	}
	DiagDirection MapDir(DiagDirection dir) const
	{
		int x=0,y=0;
		switch(dir) { case DiagDirection::NE:x=-1;break;case DiagDirection::SW:x=1;break;case DiagDirection::SE:y=1;break;default:y=-1;break; }
		if(transform&1)x=-x;if(transform&2)y=-y;if(transform&4)std::swap(x,y);
		return x<0?DiagDirection::NE:x>0?DiagDirection::SW:y>0?DiagDirection::SE:DiagDirection::NW;
	}
	Trackdir MapTrackdir(Trackdir td) const
	{
		for (Trackdir out=TRACKDIR_BEGIN;out<TRACKDIR_END;out++) if(IsValidTrackdir(out) &&
			TrackdirToExitdir(out)==MapDir(TrackdirToExitdir(td)) &&
			TrackdirToExitdir(ReverseTrackdir(out))==MapDir(TrackdirToExitdir(ReverseTrackdir(td)))) return out;
		return INVALID_TRACKDIR;
	}
	void Transform(uint value)
	{
		transform=value;
		struct Rail { uint x,y; TrackBits bits; decltype(TraceRestrictProgram::items) program; };
		std::vector<Rail> rails;
		for(uint y=1;y<63;y++)for(uint x=1;x<63;x++) {
			const auto tile=TileXY(x,y);if(!IsPlainRailTile(tile))continue;
			Rail item{x,y,GetTrackBits(tile),{}};
			if(auto *p=GetExistingTraceRestrictProgram(tile,TRACK_X))item.program=p->items;
			rails.push_back(item);
		}
		ClearTraceRestrictMapping();
		for(const auto &rail:rails)MakeClear(TileXY(rail.x,rail.y),ClearGround::Grass,0);
		for(const auto &rail:rails) {
			TrackBits bits=TRACK_BIT_NONE;
			for(Track tr=TRACK_X;tr<TRACK_END;tr++)if(rail.bits&TrackToTrackBits(tr))bits|=TrackToTrackBits(TrackdirToTrack(MapTrackdir(TrackToTrackdir(tr))));
			const auto tile=Mapped(rail.x,rail.y);MakeRailNormal(tile,_current_company,bits,RAILTYPE_RAIL);
			if(rail.program.empty())continue;
			const auto td=MapTrackdir(TRACKDIR_X_SW);const auto track=TrackdirToTrack(td);
			SB(_m[tile].m5,6,2,to_underlying(RailTileType::Signals));SetPresentSignals(tile,SignalAlongTrackdir(td));SetSignalType(tile,track,SignalType::Path);
			auto*p=GetTraceRestrictProgram(MakeTraceRestrictRefId(tile,track),true);p->items=rail.program;REQUIRE(p->Validate().Succeeded());
		}
		for(Train*v:{slow,medium,fast}) {
			const auto tile=Mapped(TileX(v->tile),TileY(v->tile));
			const auto td=MapTrackdir(TRACKDIR_X_SW);v->track=TrackToTrackBits(TrackdirToTrack(td));v->direction=DiagDirToDir(TrackdirToExitdir(td));
			Place(v,TileX(tile),TileY(tile));
		}
		InvalidateAutoYieldAreas();UpdateAutoYieldAreas();
	}
};

TEST_CASE_METHOD(AutomaticYieldTransformFixture, "Automatic yield generated topology - mirrored and rotated parking preserves safety and deterministic decisions")
{
	const uint seed=GENERATE(range(1u,33u));
	const uint orientation=GENERATE(range(0u,8u));
	const bool exit_only=GENERATE(false,true);
	const bool second_lane=(seed&4)!=0;
	if(second_lane)UpperSiding(exit_only);
	if(seed&8){
		for(uint x=1;x<=40;x++)MakeRailNormal(TileXY(x,24),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		Marker(3,24,AutoYieldRole::Approach);Marker(10,24,AutoYieldRole::Main);Marker(27,24,AutoYieldRole::Clear);
	}
	slow->vcache.cached_max_speed=80+(seed%5)*20;fast->vcache.cached_max_speed=slow->vcache.cached_max_speed+100;
	slow->gcache.cached_total_length=8+(seed%4)*16;
	if(exit_only)UseExitOnly();
	Transform(orientation);
	// Local reproducible generation never consumes the simulation RNG.
	const uint scenario=(seed*1664525u+1013904223u)%4;
	CAPTURE(seed,orientation,scenario,exit_only);
	GameRandomSeedChecker random_checker;
	const auto blocked=Mapped(14,12);
	if(scenario==1)slow->gcache.cached_total_length=1024;
	if(scenario==2){Place(medium,TileX(blocked),TileY(blocked));medium->vehstatus.Set(VehState::Stopped);}
	if(scenario==3)REQUIRE(TryReserveRailTrack(blocked,TrackdirToTrack(MapTrackdir(TRACKDIR_X_SW))));
	membership->Occupy(slow);membership->Occupy(fast);
	const auto before=membership->occupants;
	for(uint repeat=0;repeat<3;repeat++) {
		CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding)==(scenario!=1 && (scenario==0 || second_lane)));
		CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	}
	CHECK(membership->occupants==before);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield topology - incomparable clearance distances cannot create a merging threat")
{
	for(uint x=1;x<=40;x++)MakeRailNormal(TileXY(x,20),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Marker(3,20,AutoYieldRole::Approach);Marker(10,20,AutoYieldRole::Main);Marker(27,20,AutoYieldRole::Clear);
	Station *station=Station::Create(TileXY(21,20));station->owner=_current_company;
	station->facilities={StationFacility::Train};station->train_station=TileArea(station->xy,4,1);
	for(uint x=21;x<=24;x++)MakeRailStation(TileXY(x,20),_current_company,station->index,Axis::X,0,RAILTYPE_RAIL);
	Place(fast,4,20);Register(slow);Register(fast);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK((Execute(slow,10,10).flags&(TRPRF_DENY|TRPRF_WAIT_AT_PBS))==0);
}

TEST_CASE_METHOD(AutomaticYieldTransformFixture, "Automatic yield lifecycle - outward boundary cleanup is invariant under eight map transforms")
{
	const uint orientation=GENERATE(range(0u,8u));
	const bool reversing=GENERATE(false,true);
	Transform(orientation);
	membership->Occupy(slow);
	const auto tile=Mapped(reversing?1:30,10);
	Place(slow,TileX(tile),TileY(tile));
	const auto td=MapTrackdir(reversing?TRACKDIR_X_NE:TRACKDIR_X_SW);
	slow->direction=DiagDirToDir(TrackdirToExitdir(td));
	AutoRestoreBackup tick(_state_ticks,StateTicks{64});
	AutoYieldGameTick();
	CHECK_FALSE(membership->IsOccupant(slow->index));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield diagnostics - enabling logs cannot change admission or saved state")
{
	Register(slow); Register(fast);
	const auto members=membership->occupants;
	GameRandomSeedChecker random_checker;
	const auto before=Execute(slow,10,10);
	AutoRestoreBackup<int8_t> debug(_debug_levels[size_t(DebugLevelID::yapf)],int8_t{7});
	const auto after=Execute(slow,10,10);
	CHECK(before.flags==after.flags);CHECK(before.penalty==after.penalty);
	CHECK(membership->occupants==members);CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield conflict - an unfinished station target before Main cannot invent a following route")
{
	Station *station=Station::Create(TileXY(5,10));station->owner=_current_company;
	station->facilities={StationFacility::Train};station->train_station=TileArea(station->xy,2,1);
	for(uint x=5;x<=6;x++)MakeRailStation(TileXY(x,10),_current_company,station->index,Axis::X,0,RAILTYPE_RAIL);
	fast->current_order.MakeGoToStation(station->index);
	Register(slow);Register(fast);
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,10,10).flags&(TRPRF_DENY|TRPRF_WAIT_AT_PBS))==0);
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield conflict - alternative station platforms cannot invent a bypass Main approach")
{
	SetupPlatform(true);
	for(uint x=11;x<=15;x++)MakeRailStation(TileXY(x,8),_current_company,platform_station->index,Axis::X,0,RAILTYPE_RAIL);
	fast->current_order.MakeGoToStation(platform_station->index);
	Place(slow,9,10); // Its whole body is past the station's inbound split.
	Register(slow);Register(fast);
	GameRandomSeedChecker random_checker;
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	CHECK((Execute(slow,10,10).flags&(TRPRF_DENY|TRPRF_WAIT_AT_PBS))==0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield turnover - the next PBS stopping point must fit the whole departing tail beyond Clear")
{
	medium->gcache.cached_total_length=8*TILE_SIZE;
	Place(medium,14,12);DistantExpress(fast);fast->cur_speed=40;
	Register(slow);Register(medium);Register(fast);Execute(medium,10,12,TRPISP_ACQUIRE);
	bool safe=false;
	SECTION("a nearby signal does not fit the whole tail") {}
	SECTION("a proved additional block fits the whole tail") {
		SB(_m[TileXY(39,10)].m5,6,2,to_underlying(RailTileType::Signals));
		SetPresentSignals(TileXY(39,10),SignalAlongTrackdir(TRACKDIR_X_SW));
		SetSignalType(TileXY(39,10),TRACK_X,SignalType::Path);safe=true;
	}
	GameRandomSeedChecker random_checker;
	CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::Evacuate)==safe);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random_checker.Check());
}


TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield regression - committed targets survive temporary route uncertainty")
{
 const bool exit_only = GENERATE(false,true);
 if(exit_only) UseExitOnly();
 Register(slow);Register(fast);
 const uint x=exit_only?18:10;
 Place(slow,14,12);
 Execute(slow,x,12,TRPISP_PBS_RES_END_ACQUIRE);
 TraceRestrictSlot *targets=nullptr;
 for(auto *slot:TraceRestrictSlot::Iterate())if(slot->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets))targets=slot;
 REQUIRE(targets!=nullptr);REQUIRE(targets->IsOccupant(fast->index));
 CHECK_FALSE(targets->IsOccupant(slow->index));
 CHECK(TraceRestrictSlot::ValidateVehicleIndex());
 // A temporary restriction beyond the merge prevents proving either outlet.
 auto *program=Marker(23,10,AutoYieldRole::Main);
 TraceRestrictInstructionItem deny{};deny.SetType(TRIT_PF_DENY);
 program->items={deny.AsProgramItem()};REQUIRE(program->Validate().Succeeded());
 InvalidateAutoYieldAreas();UpdateAutoYieldAreas();
 REQUIRE(targets->IsOccupant(fast->index));
 CHECK((Execute(slow,18,12).flags&TRPRF_WAIT_AT_PBS)!=0);
 SECTION("fast tail clears") { Execute(fast,27,10,TRPISP_RELEASE_BACK); }
 SECTION("fast membership cancelled") { membership->Vacate(fast); }
 SECTION("fast deleted") { TraceRestrictRemoveVehicleFromAllSlots(fast->index); }
 SECTION("slow membership cancelled") { membership->Vacate(slow); }
 CHECK(targets->occupants.empty());
 CHECK((Execute(slow,18,12).flags&TRPRF_WAIT_AT_PBS)==0);
 CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield regression - speculative lane search cannot record another vehicle")
{
 UseExitOnly();Register(slow);Register(fast);
 TraceRestrictSlot *targets=nullptr;
 for(auto *slot:TraceRestrictSlot::Iterate())if(slot->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets))targets=slot;
 REQUIRE(targets!=nullptr);
 TraceRestrictSlotTemporaryState temporary;
 temporary.PushToChangeStack();
 Execute(slow,18,12,TRPISP_ACQUIRE_TEMP_STATE);
 CHECK(targets->occupants.empty());
 temporary.PopFromChangeStackRevertTemporaryChanges(slow->index);
 CHECK(targets->occupants.empty());
 CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield conflict resources - a foreign detector can request the common route without joining our slot")
{
 for(uint x=1;x<6;x++)MakeRailNormal(TileXY(x,8),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
 MakeRailNormal(TileXY(6,8),_current_company,TRACK_BIT_RIGHT,RAILTYPE_RAIL);
 MakeRailNormal(TileXY(6,9),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
 MakeRailNormal(TileXY(6,10),_current_company,TRACK_BIT_X|TRACK_BIT_LEFT,RAILTYPE_RAIL);
 auto *foreign=TraceRestrictSlot::Create(_current_company);foreign->max_occupancy=16;
 Marker(3,8,AutoYieldRole::Approach,foreign->index.base());
 Marker(4,8,AutoYieldRole::Main,foreign->index.base());
 Marker(4,6,AutoYieldRole::Exit,foreign->index.base());
 auto *clear=GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(27,10),TRACK_X),false);
 TraceRestrictInstructionItem extra{};extra.SetType(TRIT_AUTO_YIELD_CLEAR);extra.SetValue(foreign->index);
 clear->items.push_back(extra.AsProgramItem());REQUIRE(clear->Validate().Succeeded());
 InvalidateAutoYieldAreas();UpdateAutoYieldAreas();
 Place(fast,4,8);Register(slow);REQUIRE(foreign->Occupy(fast));
 CHECK_FALSE(membership->IsOccupant(fast->index));
 CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
 CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
 Place(slow,14,12);Execute(slow,10,12,TRPISP_PBS_RES_END_ACQUIRE);
 CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
 foreign->Vacate(fast);
 CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
 for(auto*s:TraceRestrictSlot::Iterate())if(s->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets))CHECK_FALSE(s->IsOccupant(fast->index));
 CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield parking - a reserved shared exit cannot turn an empty siding into an occupied lane")
{
 Register(slow);Register(fast);
 REQUIRE(TryReserveRailTrack(TileXY(24,10),TRACK_X));
 const auto reserved=GetReservedTrackbits(TileXY(24,10));
 CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
 CHECK(GetReservedTrackbits(TileXY(24,10))==reserved);
 CHECK(Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->occupants.empty());
 CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield saved dependency cycle - only a safe deterministic departure falls back to PBS")
{
 UpperSiding(false);
 AutoRestoreBackup<uint16_t> rail_cap(const_cast<RailTypeInfo*>(GetRailTypeInfo(RAILTYPE_RAIL))->max_speed,uint16_t{0});
 auto *second=TraceRestrictSlot::Create(_current_company);second->max_occupancy=16;
 auto *approach=GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(3,10),TRACK_X),false);
 approach->items[1]=TraceRestrictProgramItem{TEST_YIELD_CONFIG|100};REQUIRE(approach->Validate().Succeeded());
 for(auto *program:TraceRestrictProgram::Iterate()) {
  auto copies=program->items;
  for(auto iter:program->IterateInstructions()) {
   auto item=iter.Instruction();item.SetValue(second->index);copies.push_back(item.AsProgramItem());
   if(item.GetType()!=TRIT_AUTO_YIELD_CLEAR)copies.emplace_back(iter.Secondary()&0xffff0000u);
  }
  program->items=std::move(copies);REQUIRE(program->Validate().Succeeded());
 }
 InvalidateAutoYieldAreas();UpdateAutoYieldAreas();
 AutoRestoreBackup passenger_class(CargoSpec::Get(0)->classes,CargoClasses{CargoClass::Passengers});
 medium->vcache.cached_max_speed=160;fast->vcache.cached_max_speed=120;
 fast->cargo_type=CargoType{0};fast->cargo_cap=10;
 fast->cargo.Append(CargoPacket::Create(uint16_t{1},uint16_t{0},StationID::Invalid(),TileIndex{0},Money{0}));
 Place(medium,14,12);Place(fast,14,8);
 REQUIRE(membership->Occupy(medium));REQUIRE(membership->Occupy(fast));REQUIRE(second->Occupy(medium));REQUIRE(second->Occupy(fast));
 auto lane_ref=MakeTraceRestrictRefId(TileXY(10,12),TRACK_X),upper_ref=MakeTraceRestrictRefId(TileXY(10,8),TRACK_X);
 for(auto*s:TraceRestrictSlot::Iterate()) {
  if(s->automatic_yield_area==membership->index.base()+1&&s->automatic_yield_signal==lane_ref)REQUIRE(s->Occupy(s->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets)?fast:medium));
  if(s->automatic_yield_area==second->index.base()+1&&s->automatic_yield_signal==upper_ref)REQUIRE(s->Occupy(s->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets)?medium:fast));
 }
 bool safe=true;
 SECTION("a proved free departure breaks the logical cycle"){}
 SECTION("a conflicting reservation must retain native protection"){REQUIRE(TryReserveRailTrack(TileXY(24,10),TRACK_X));safe=false;}
 CHECK(EvaluateAutoYield(medium,membership->index.base(),AutoYieldCondition::MustWait));
 CHECK(EvaluateAutoYield(fast,second->index.base(),AutoYieldCondition::MustWait)==!safe);
 CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldWideFixture, "Automatic yield long approach - a confirmed follower beyond 256 nodes still diverts into free parking")
{
	const uint gap = GENERATE(255u, 257u, 300u);
	for (auto *program : TraceRestrictProgram::Iterate()) {
		program->items.clear(); REQUIRE(program->Validate().Succeeded());
	}
	MakeRailNormal(TileXY(8,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(20,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	for(uint x=41;x<=380;x++)MakeRailNormal(TileXY(x,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	for(uint x=328;x<=340;x++)MakeRailNormal(TileXY(x,12),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(328,10),_current_company,TRACK_BIT_X|TRACK_BIT_RIGHT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(328,11),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(328,12),_current_company,TRACK_BIT_LEFT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(340,12),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(340,11),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(340,10),_current_company,TRACK_BIT_X|TRACK_BIT_LOWER,RAILTYPE_RAIL);
	Marker(3,10,AutoYieldRole::Approach);Marker(330,10,AutoYieldRole::Main);
	Marker(330,12,AutoYieldRole::Siding);Marker(338,12,AutoYieldRole::Exit);Marker(347,10,AutoYieldRole::Clear);
	Place(slow,326,10);Place(fast,330-gap,10);
	Register(slow);Register(fast);
	bool divert=true;
	SECTION("free parking is used"){}
	SECTION("another train's reservation still prevents admission") { REQUIRE(TryReserveRailTrack(TileXY(334,12),TRACK_X));divert=false; }
	SECTION("an actually disconnected follower does not impose a wait") { MakeRailNormal(TileXY(100,20),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);Place(fast,100,20);divert=false; }
	GameRandomSeedChecker random;
	CHECK(((Execute(slow,330,10).flags&TRPRF_DENY)!=0)==divert);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

TEST_CASE_METHOD(AutomaticYieldPlatformFixture, "Automatic yield pre-fork refresh - a reachable siding is not an already reserved siding")
{
	Station *target=Station::Create(TileXY(40,10));target->owner=_current_company;
	target->facilities={StationFacility::Train};target->train_station=TileArea(target->xy,1,1);
	target->rect.BeforeAddTile(target->xy,StationRect::ADD_FORCE);
	MakeRailStation(target->xy,_current_company,target->index,Axis::X,0,RAILTYPE_RAIL);
	Place(slow,5,10);Place(medium,2,10);
	slow->current_order.MakeGoToStation(target->index);slow->dest_tile=target->xy;
	Register(slow);Register(medium);
	for(uint x=5;x<=6;x++)REQUIRE(TryReserveRailTrack(TileXY(x,10),TRACK_X));
	REQUIRE(FollowTrainReservation(slow,nullptr,FollowTrainReservationFlag::OkayUnused).tile==TileXY(6,10));
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	REQUIRE_FALSE(slow->flags.Test(VehicleRailFlag::Stuck));
	GameRandomSeedChecker random;
	AutoRestoreBackup ticks(_state_ticks,StateTicks{(8-(slow->index.base()&7))&7});
	AutoYieldGameTick();
	/* Either the native safe-end reservation succeeds into the siding, or
	 * native PBS reports its ordinary failed-reservation stop. It must not
	 * retain the old branch decision simply because both exits are reachable. */
	const bool siding=TrainReservationPassesThroughTile(slow,TileXY(10,12),TRACK_X);
	CHECK(siding==Resource(MakeTraceRestrictRefId(TileXY(10,12),TRACK_X))->IsOccupant(slow->index));
	CHECK((siding||slow->flags.Test(VehicleRailFlag::Stuck)));
	CHECK(slow->tile==TileXY(5,10));CHECK(slow->current_order.GetDestination()==target->index);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Automatic yield continuous waiting - a later express is retained after the first tail clears")
{
	Register(slow);Register(fast);
	Place(slow,14,12);slow->cur_speed=0;
	Execute(slow,10,12,TRPISP_PBS_RES_END_ACQUIRE);
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	DistantExpress(medium);medium->cur_speed=20;Register(medium);
	AutoRestoreBackup tick(_state_ticks,StateTicks{(8-(slow->index.base()&7))&7});
	AutoYieldGameTick();
	TraceRestrictSlot*targets=nullptr;
	for(auto*s:TraceRestrictSlot::Iterate())if(s->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets))targets=s;
	REQUIRE(targets!=nullptr);
	CHECK(targets->IsOccupant(fast->index));
	CHECK(targets->IsOccupant(medium->index));
	membership->Vacate(fast);
	CHECK_FALSE(targets->IsOccupant(fast->index));
	CHECK(targets->IsOccupant(medium->index));
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	membership->Vacate(medium);
	CHECK(targets->occupants.empty());
	CHECK_FALSE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());
}

TEST_CASE_METHOD(AutomaticYieldWideFixture, "Automatic yield split admission - prove the candidate destination after bypassing an irrelevant head branch")
{
	const bool exit_only=GENERATE(false,true);
	if(exit_only)UseExitOnly();
	for(uint x=41;x<=280;x++)MakeRailNormal(TileXY(x,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(15,10),_current_company,TRACK_BIT_X|TRACK_BIT_UPPER,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(15,9),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(15,8),_current_company,TRACK_BIT_LOWER,RAILTYPE_RAIL);
	for(uint x=16;x<=280;x++)MakeRailNormal(TileXY(x,8),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
	Marker(27,8,AutoYieldRole::Clear);
	for(auto [train,row]:{std::pair{slow,10u},std::pair{fast,8u}}){
		Station*station=Station::Create(TileXY(260,row));station->owner=_current_company;
		station->facilities={StationFacility::Train};station->train_station=TileArea(station->xy,1,1);
		station->rect.BeforeAddTile(station->xy,StationRect::ADD_FORCE);
		MakeRailStation(station->xy,_current_company,station->index,Axis::X,0,RAILTYPE_RAIL);
		train->current_order.MakeGoToStation(station->index);train->dest_tile=station->xy;
	}
	Register(slow);Register(fast);
	GameRandomSeedChecker random;
	CHECK((Execute(slow,10,10).flags&TRPRF_DENY)!=0);
	/* After their actual paths split, the siding rejoins only the slow
	 * train's own continuation. The express's separate exit must not hold it. */
	Place(slow,14,12);Place(fast,16,8);
	CHECK((Execute(slow,18,12).flags&TRPRF_WAIT_AT_PBS)==0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

class AutomaticYieldStationRouteFixture : public AutomaticYieldFixture {
protected:
	AutoRestoreBackup<bool> forbid_turns{_settings_game.pf.forbid_90_deg,true};
	Station *stop, *common_goal, *separate_goal;
	AutomaticYieldStationRouteFixture()
	{
		REQUIRE(OrderList::GetNumItems()==0);
		for (uint x=1;x<=40;x++) MakeRailNormal(TileXY(x,6),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20,6),_current_company,TRACK_BIT_X|TRACK_BIT_RIGHT,RAILTYPE_RAIL);
		for(uint y=7;y<10;y++)MakeRailNormal(TileXY(20,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
		MakeRailNormal(TileXY(20,10),_current_company,TRACK_BIT_X|TRACK_BIT_LEFT|TRACK_BIT_LOWER,RAILTYPE_RAIL);
		Marker(3,6,AutoYieldRole::Approach);Marker(10,6,AutoYieldRole::Main);Marker(27,6,AutoYieldRole::Clear);
		stop=StationAt(12,6);common_goal=StationAt(35,10);separate_goal=StationAt(35,6);
		slow->current_order.MakeGoToStation(common_goal->index);slow->dest_tile=common_goal->xy;
		Place(fast,4,6);
		Order first;first.MakeGoToStation(stop->index);
		fast->orders=OrderList::Create(Order(first),fast);fast->primary_order=fast->orders->index;
		Order next;next.MakeGoToStation(common_goal->index);fast->orders->InsertOrderAt(std::move(next),1);
		fast->current_order=first;fast->dest_tile=stop->xy;fast->cur_real_order_index=0;fast->cur_implicit_order_index=0;
		Register(slow);Register(fast);
	}
	~AutomaticYieldStationRouteFixture()
	{
		fast->orders=nullptr;fast->primary_order=OrderListID::Invalid();slow->orders=nullptr;slow->primary_order=OrderListID::Invalid();_orderlist_pool.CleanPool();
	}
	Station *StationAt(uint x,uint y)
	{
		Station*s=Station::Create(TileXY(x,y));s->owner=_current_company;s->facilities={StationFacility::Train};
		s->train_station=TileArea(s->xy,1,1);s->rect.BeforeAddTile(s->xy,StationRect::ADD_FORCE);
		MakeRailStation(s->xy,_current_company,s->index,Axis::X,0,RAILTYPE_RAIL);return s;
	}
};

TEST_CASE_METHOD(AutomaticYieldStationRouteFixture,"Automatic yield station continuation - next destination determines the shared exit without changing orders")
{
	bool yield=true;
	SECTION("station stop followed by the shared exit"){}
	SECTION("a different destination beyond the stop uses the independent exit"){
		fast->GetOrder(1)->MakeGoToStation(separate_goal->index);yield=false;
	}
	SECTION("an unresolved conditional after the stop is not a route prediction"){
		fast->GetOrder(1)->MakeConditional(0);fast->GetOrder(1)->SetConditionVariable(OrderConditionVariable::LoadPercentage);yield=false;
	}
	SECTION("coupling after the stop must not be skipped"){
		fast->GetOrder(1)->MakeWaitCouple();yield=false;
	}
	SECTION("the end of an executed schedule cannot loop to its first station"){
		Order home_order;home_order.MakeGoToStation(separate_goal->index);
		fast->primary_order=OrderList::Create(std::move(home_order),fast)->index;
		fast->GetOrder(0)->MakeGoToStation(common_goal->index);fast->GetOrder(1)->MakeGoToStation(stop->index);
		fast->cur_real_order_index=1;fast->cur_implicit_order_index=1;yield=false;
	}
	const auto old_current=fast->current_order;const auto old_tile=fast->dest_tile;
	const auto old_real=fast->cur_real_order_index,old_implicit=fast->cur_implicit_order_index;
	GameRandomSeedChecker random;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding)==yield);
	CHECK(((Execute(slow,10,10).flags&TRPRF_DENY)!=0)==yield);
	CHECK(fast->current_order.GetType()==old_current.GetType());CHECK(fast->current_order.GetDestination()==old_current.GetDestination());
	CHECK(fast->dest_tile==old_tile);CHECK(fast->cur_real_order_index==old_real);CHECK(fast->cur_implicit_order_index==old_implicit);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

TEST_CASE_METHOD(AutomaticYieldStationRouteFixture,"Automatic yield station continuation - a candidate platform serves the stop before forecasting its exit")
{
	const bool exit_only=GENERATE(false,true);
	if(exit_only)UseExitOnly();
	Station*station=StationAt(14,12);
	Marker(18,12,AutoYieldRole::Exit,membership->index.base(),TEST_YIELD_CONFIG|AUTO_YIELD_PLATFORM);
	Order first;first.MakeGoToStation(station->index);
	slow->orders=OrderList::Create(Order(first),slow);slow->primary_order=slow->orders->index;
	Order next;next.MakeGoToStation(common_goal->index);slow->orders->InsertOrderAt(std::move(next),1);
	slow->current_order=first;slow->dest_tile=station->xy;
	GameRandomSeedChecker random;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::FreeSiding));
	CHECK(slow->current_order.GetDestination()==station->index);CHECK(slow->cur_real_order_index==0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

TEST_CASE_METHOD(AutomaticYieldStationRouteFixture,"Automatic yield station continuation - a conditional departure during loading does not clear a saved wait")
{
	Marker(11,6,AutoYieldRole::Siding);
	Marker(18,6,AutoYieldRole::Exit,membership->index.base(),TEST_YIELD_CONFIG|AUTO_YIELD_PLATFORM);
	Place(fast,12,6);fast->last_station_visited=stop->index;fast->current_order.MakeLoading(true);
	Place(slow,14,12);slow->cur_speed=0;
	Execute(slow,10,12,TRPISP_ACQUIRE);
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	fast->GetOrder(1)->MakeConditional(0);fast->GetOrder(1)->SetConditionVariable(OrderConditionVariable::LoadPercentage);
	GameRandomSeedChecker random;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK(fast->current_order.IsType(OT_LOADING));CHECK(fast->cur_real_order_index==0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

class AutomaticYieldLongDestinationFixture : public AutomaticYieldWideFixture {
protected:
	AutoRestoreBackup<bool> forbid_turns{_settings_game.pf.forbid_90_deg,true};
	AutomaticYieldLongDestinationFixture()
	{
		REQUIRE(OrderList::GetNumItems()==0);
		for(uint x=41;x<=420;x++)MakeRailNormal(TileXY(x,10),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);
		std::array<StationID,2> stations{};
		for(uint i=0;i<stations.size();i++){
			Station*s=Station::Create(TileXY(380+i*20,10));s->owner=_current_company;s->facilities={StationFacility::Train};
			s->train_station=TileArea(s->xy,1,1);s->rect.BeforeAddTile(s->xy,StationRect::ADD_FORCE);
			MakeRailStation(s->xy,_current_company,s->index,Axis::X,0,RAILTYPE_RAIL);stations[i]=s->index;
		}
		Order first;first.MakeGoToStation(stations[0]);slow->orders=OrderList::Create(Order(first),slow);slow->primary_order=slow->orders->index;
		Order next;next.MakeGoToStation(stations[1]);slow->orders->InsertOrderAt(std::move(next),1);
		slow->current_order=first;slow->dest_tile=TileXY(380,10);fast->current_order=first;fast->dest_tile=slow->dest_tile;
	}
	~AutomaticYieldLongDestinationFixture(){slow->orders=nullptr;slow->primary_order=OrderListID::Invalid();_orderlist_pool.CleanPool();}
};

TEST_CASE_METHOD(AutomaticYieldLongDestinationFixture,"Automatic yield distant destinations - committing a diversion retains the confirmed follower")
{
	const bool exit_only=GENERATE(false,true);
	if(exit_only)UseExitOnly();
	DistantExpress(fast);fast->cur_speed=40;slow->cur_speed=40;
	Register(slow);Register(fast);
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::NeedsSiding));
	GameRandomSeedChecker random;
	Execute(slow,exit_only?18:10,12,TRPISP_PBS_RES_END_ACQUIRE);
	bool saved=false;
	for(const auto*s:TraceRestrictSlot::Iterate())if(s->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets)&&s->IsOccupant(fast->index))saved=true;
	CHECK(saved);
	Place(slow,14,12);slow->cur_speed=0;
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	CHECK((Execute(slow,18,12).flags&TRPRF_WAIT_AT_PBS)!=0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

TEST_CASE_METHOD(AutomaticYieldLongDestinationFixture,"Automatic yield distant destinations - late confirmed main arrivals survive the first express")
{
	const bool exit_only=GENERATE(false,true);if(exit_only)UseExitOnly();
	Register(slow);Register(fast);Execute(slow,exit_only?18:10,12,TRPISP_PBS_RES_END_ACQUIRE);
	Place(slow,14,12);slow->cur_speed=0;
	REQUIRE(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait));
	for(uint x=1;x<=200;x++){MakeRailNormal(TileXY(x,22),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);MakeRailNormal(TileXY(x,4),_current_company,TRACK_BIT_X,RAILTYPE_RAIL);}
	for(uint y=5;y<22;y++)MakeRailNormal(TileXY(200,y),_current_company,y==10?TRACK_BIT_X|TRACK_BIT_Y:TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(200,22),_current_company,TRACK_BIT_UPPER,RAILTYPE_RAIL);MakeRailNormal(TileXY(200,4),_current_company,TRACK_BIT_RIGHT,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(1,4),_current_company,TRACK_BIT_LOWER,RAILTYPE_RAIL);for(uint y=5;y<10;y++)MakeRailNormal(TileXY(1,y),_current_company,TRACK_BIT_Y,RAILTYPE_RAIL);
	MakeRailNormal(TileXY(1,10),_current_company,TRACK_BIT_X|TRACK_BIT_LEFT,RAILTYPE_RAIL);
	Place(medium,170,22);medium->cur_speed=40;medium->current_order=slow->current_order;medium->dest_tile=slow->dest_tile;
	bool conflict=true;
	SECTION("a positively reachable common main retains the later express"){}
	SECTION("a disconnected feeder creates no new waiting relation"){MakeClear(TileXY(200,21),ClearGround::Grass,0);conflict=false;}
	SECTION("a mandatory stop before Main remains unresolved"){
		Station*s=Station::Create(TileXY(190,22));s->owner=_current_company;s->facilities={StationFacility::Train};s->train_station=TileArea(s->xy,1,1);s->rect.BeforeAddTile(s->xy,StationRect::ADD_FORCE);MakeRailStation(s->xy,_current_company,s->index,Axis::X,0,RAILTYPE_RAIL);medium->current_order.MakeGoToStation(s->index);medium->dest_tile=s->xy;conflict=false;
	}
	Register(medium);GameRandomSeedChecker random;
	AutoRestoreBackup tick(_state_ticks,StateTicks{(8-(slow->index.base()&7))&7});AutoYieldGameTick();
	bool saved=false;for(const auto*s:TraceRestrictSlot::Iterate())if(s->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets)&&s->IsOccupant(medium->index))saved=true;
	CHECK(saved==conflict);
	membership->Vacate(fast);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait)==conflict);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

TEST_CASE_METHOD(AutomaticYieldStationRouteFixture,"Automatic yield station continuation - short loading protects the matching exit but not an independent route")
{
	Marker(11,6,AutoYieldRole::Siding);
	Marker(18,6,AutoYieldRole::Exit,membership->index.base(),TEST_YIELD_CONFIG|AUTO_YIELD_PLATFORM);
	Place(fast,12,6);fast->last_station_visited=stop->index;fast->current_order.MakeLoading(true);fast->current_order_time=0;
	Place(slow,14,12);slow->cur_speed=0;
	bool wait=true;
	SECTION("normal short loading preserves priority at its next shared resource"){}
	SECTION("the next destination is independent"){
		fast->GetOrder(1)->MakeGoToStation(separate_goal->index);wait=false;
	}
	SECTION("full load does not hold other traffic indefinitely"){
		fast->current_order.SetLoadType(OrderLoadType::FullLoad);wait=false;
	}
	SECTION("long station work keeps its existing timeout protection"){
		fast->current_order_time=300;wait=false;
	}
	GameRandomSeedChecker random;
	Execute(slow,10,12,TRPISP_ACQUIRE);
	CAPTURE(wait,fast->current_order.GetLoadType(),fast->current_order_time);
	CHECK(EvaluateAutoYield(slow,membership->index.base(),AutoYieldCondition::MustWait)==wait);
	CHECK(((Execute(slow,18,12).flags&TRPRF_WAIT_AT_PBS)!=0)==wait);
	CHECK(fast->current_order.IsType(OT_LOADING));CHECK(fast->cur_real_order_index==0);CHECK(fast->cur_implicit_order_index==0);
	CHECK(TraceRestrictSlot::ValidateVehicleIndex());CHECK(random.Check());
}

#include "auto_yield_topology_proof.inc"
#include "auto_yield_outlet_candidates.inc"
#include "auto_yield_mixed_platform.inc"
#include "auto_yield_depot_reservation.inc"

TEST_CASE_METHOD(AutomaticYieldFixture, "PBS reservation - a split partner behind cannot block departure but a part ahead still does")
{
	const bool towards_ne = GENERATE(false, true);
	const bool ahead = GENERATE(false, true);
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_ORIGINAL});
	Place(slow, 23, 10); Place(fast, 23, 10); Place(medium, 45, 10);
	Station *station = Station::Create(slow->tile);
	station->owner = _current_company;
	station->facilities = {StationFacility::Train};
	station->train_station = TileArea(station->xy, 1, 1);
	station->rect.BeforeAddTile(station->xy, StationRect::ADD_FORCE);
	MakeRailStation(station->xy, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	SB(_m[TileXY(12, 10)].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(TileXY(12, 10), SignalAlongTrackdir(TRACKDIR_X_NE));
	SetSignalType(TileXY(12, 10), TRACK_X, SignalType::Path);
	slow->current_order.MakeDummy(); fast->current_order.MakeDummy();
	slow->flags.Set(VehicleRailFlag::JustDecoupled);
	fast->flags.Set(VehicleRailFlag::SameDirDecouplePending);
	slow->direction = towards_ne ? Direction::NE : Direction::SW;
	fast->direction = ReverseDir(slow->direction);
	slow->gcache.cached_veh_length = fast->gcache.cached_veh_length = 2;
	const int delta = towards_ne ? -1 : 1;
	slow->x_pos = 23 * TILE_SIZE + ((ahead == towards_ne) ? 12 : 4);
	fast->x_pos = slow->x_pos + (ahead ? 11 : -11) * delta;
	for (uint x = 13; x <= 32; x++) REQUIRE(TryReserveRailTrack(TileXY(x, 10), TRACK_X));
	const auto origin = FollowTrainReservation(slow);
	REQUIRE(origin.okay);
	REQUIRE(origin.tile == TileXY(towards_ne ? 13 : 32, 10));
	GameRandomSeedChecker random;
	CHECK(FindForeignTrainOnReservation(slow) == (ahead ? fast : nullptr));
	CHECK(((TryPathReserveWithResultFlags(slow, true, false) & TPRRF_RESERVATION_OK) != 0) == !ahead);
	CHECK(slow->flags.Test(VehicleRailFlag::Stuck) == ahead);
	CHECK(random.Check());
	for (Train *train : {slow, fast, medium}) CHECK(ValidateVehicleTileHash(train));
}

/** A goto-couple train directly behind an unclaimed waiting partner. */
class CoupleBlockingPartnerFixture : public TrainDecoupleFixture {
protected:
	AutoRestoreBackup<CompanyID> company_backup{_current_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<uint8_t> length_limit{_settings_game.vehicle.max_train_length, uint8_t{8}};
	AutoRestoreBackup<RailTypes> rail_direct{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->compatible_railtypes, RailTypes{RAILTYPE_RAIL}};
	AutoRestoreBackup<RailTypes> rail_power{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->powered_railtypes, RailTypes{RAILTYPE_RAIL}};
	AutoRestoreBackup<RailTypes> rail_compatibility{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->indirect_compatible_railtypes, RailTypes{RAILTYPE_RAIL}};
	/* Unloaded settings are zero; the stuck retry cadence divides by this. */
	AutoRestoreBackup<uint8_t> backoff{_settings_game.pf.path_backoff_interval, 20};
	Train *moving;
	Train *waiting;
	Station *station;

	CoupleBlockingPartnerFixture()
	{
		REQUIRE(Company::GetNumItems() == 0);
		REQUIRE(Station::GetNumItems() == 0);
		ResetVehicleHash();
		AllocateMap(64, 64);
		_current_company = Company::Create()->index;
		for (uint x = 9; x <= 12; x++) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		station = Station::Create(TileXY(12, 10));
		station->owner = _current_company;
		station->facilities = {StationFacility::Train};
		station->train_station = TileArea(station->xy, 1, 1);
		station->rect.BeforeAddTile(station->xy, StationRect::ADD_FORCE);
		MakeRailStation(station->xy, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
		moving = MakeTrain();
		waiting = MakeTrain();
		Place(moving, 10);
		Place(waiting, 12);
		for (Train *train : {moving, waiting}) {
			train->SetFrontEngine();
			train->owner = _current_company;
			train->track = TRACK_BIT_X;
			train->direction = Direction::SW;
			train->compatible_railtypes.Set(RAILTYPE_RAIL);
			train->railtypes.Set(RAILTYPE_RAIL);
			train->vcache.cached_max_speed = 120;
			train->gcache.cached_total_length = VEHICLE_LENGTH;
		}
		moving->current_order.MakeGoToCouple();
		moving->current_order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
		waiting->current_order.MakeWaitCouple();
		waiting->current_order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
		waiting->last_station_visited = station->index;
		/* Both consists have their current tile reserved. The waiting train
		 * occupies the only exit line, exactly where the approach starts. */
		REQUIRE(TryReserveRailTrack(moving->tile, TRACK_X));
		REQUIRE(TryReserveRailTrack(waiting->tile, TRACK_X));
	}

	~CoupleBlockingPartnerFixture()
	{
		/* Platform edits queue signal updates. Flush them on this map before
		 * another test can reuse the same tile for a different structure. */
		UpdateSignalsInBuffer();
		_vehicle_pool.CleanPool();
		ResetVehicleHash();
		_orderlist_pool.CleanPool();
		_station_pool.CleanPool();
		_company_pool.CleanPool();
		ClearOrderDestinationRefcountMap();
		DeallocateMap();
	}

	void Place(Train *train, uint x)
	{
		train->tile = TileXY(x, 10);
		train->x_pos = x * TILE_SIZE + 8;
		train->y_pos = 10 * TILE_SIZE + 8;
		train->z_pos = 0;
		UpdateVehicleTileHash(train, false);
	}
};

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "PBS - a detached engine owns its departure signal ahead of a reserved platform", "[pbs-platform-owner]")
{
	const TileIndex signal = TileXY(10, 10);
	Place(moving, 11);
	moving->direction = Direction::NE;
	moving->current_order.Free();
	REQUIRE(TryReserveRailTrack(moving->tile, TRACK_X));
	SB(_m[signal].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(signal, SignalAlongTrackdir(TRACKDIR_X_NE));
	SetSignalType(signal, TRACK_X, SignalType::Path);
	SetSignalStateByTrackdir(signal, TRACKDIR_X_NE, SignalState::Green);
	REQUIRE(TrainReservationPassesThroughTrackdir(moving, signal, TRACKDIR_X_NE));
	CHECK(GetTrainForReservation(signal, TRACK_X) == moving);
	CHECK(GetTrainForReservation(waiting->tile, TRACK_X) == waiting);
	CHECK(HasForeignConsistOnTile(moving, waiting->tile, TRACK_X));
	CHECK_FALSE(HasForeignConsistOnTile(moving, signal, TRACK_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "PBS - departure signal just past the platform must not bypass the points clearance check")
{
	const TileIndex gate = TileXY(13, 10), points = TileXY(14, 10);
	const TileIndex entrance = TileXY(18, 10), exit = TileXY(35, 10);
	for (uint x = 13; x < 18; ++x) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(points, _current_company, TRACK_BIT_X | TRACK_BIT_Y, RAILTYPE_RAIL);
	SB(_m[gate].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(gate, SignalAlongTrackdir(TRACKDIR_X_SW));
	SetSignalType(gate, TRACK_X, SignalType::Path);
	REQUIRE(Tunnel::CanAllocateItem());
	const auto *tunnel = Tunnel::Create(entrance, exit, 0, false);
	auto cleanup = scope_guard([] { _tunnel_pool.CleanPool(); });
	MakeRailTunnel(entrance, _current_company, tunnel->index, DiagDirection::SW, RAILTYPE_RAIL);
	MakeRailTunnel(exit, _current_company, tunnel->index, DiagDirection::NE, RAILTYPE_RAIL);
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeSignalSimulationExit(exit);
	SetTunnelBridgeSignalSimulationSpacing(entrance, 9);
	SetTunnelBridgeSignalSimulationSpacing(exit, 9);
	SetTunnelBridgeEntranceSignalState(entrance, SignalState::Red);
	Place(waiting, 18);
	waiting->track = TRACK_BIT_WORMHOLE;
	waiting->vehstatus.Set(VehState::Hidden);
	waiting->x_pos += 8 * TILE_SIZE;
	moving->current_order.Free();
	Place(moving, 12);
	moving->gcache.cached_total_length = 3 * TILE_SIZE + 1;
	REQUIRE_FALSE(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));

	SECTION("plain approach with a signal before the points and a road crossing at the mouth") {
		MakeRailNormal(station->xy, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		SetSignalType(gate, TRACK_X, SignalType::Block);
		MakeRoadCrossing(TileXY(17, 10), _current_company, OWNER_NONE, _current_company, Axis::Y,
				RAILTYPE_RAIL, ROADTYPE_ROAD, INVALID_ROADTYPE, TownID::Invalid());
		CHECK_FALSE(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
		CHECK(GetReservedTrackbits(points) == TRACK_BIT_NONE);
		SECTION("the signal protects two adjacent switches on the same straight route") {
			Place(moving, 11);
			MakeRailNormal(gate, _current_company, TRACK_BIT_X | TRACK_BIT_Y, RAILTYPE_RAIL);
			SB(_m[station->xy].m5, 6, 2, to_underlying(RailTileType::Signals));
			SetPresentSignals(station->xy, SignalAlongTrackdir(TRACKDIR_X_SW));
			SetSignalType(station->xy, TRACK_X, SignalType::Block);
			CHECK_FALSE(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
			MakeRailNormal(gate, _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
			CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
		}
		SECTION("short train fits on the approach") {
			moving->gcache.cached_total_length = 3 * TILE_SIZE;
			CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
		}
		SECTION("the signal faces the other way") {
			SetPresentSignals(gate, SignalAlongTrackdir(TRACKDIR_X_NE));
			CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
		}
		SECTION("already past the protecting signal") {
			Place(moving, 15);
			CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
		}
		SECTION("no space restriction after the tunnel clears") {
			Place(waiting, 36);
			waiting->track = TRACK_BIT_X;
			SetTunnelBridgeEntranceSignalState(entrance, SignalState::Green);
			CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
		}
		return;
	}

	Place(moving, 13);
	Train *rear = MakeTrain();
	rear->owner = moving->owner;
	rear->direction = moving->direction;
	Place(rear, 12);
	moving->SetNext(rear);
	REQUIRE(TryReserveRailTrack(gate, TRACK_X));
	CHECK_FALSE(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
	CHECK(GetReservedTrackbits(points) == TRACK_BIT_NONE);
	CHECK(GetReservedTrackbits(gate) == TRACK_BIT_X);
	SECTION("exact fit") {
		moving->gcache.cached_total_length = 3 * TILE_SIZE;
		CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
	}
	SECTION("clear tunnel") {
		Place(waiting, 36);
		waiting->track = TRACK_BIT_X;
		SetTunnelBridgeEntranceSignalState(entrance, SignalState::Green);
		CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
	}
	SECTION("no conflicting points") {
		MakeRailNormal(points, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
	}
	SECTION("no platform behind this signal") {
		MakeRailNormal(station->xy, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
	}
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "PBS - retry from inside a native tunnel after the leader clears the next block", "[native-retry]")
{
	AutoRestoreBackup<uint8_t> braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	AutoRestoreBackup<bool> headless(_network_dedicated, true);
	const bool expert = GENERATE(false, true);
	AutoRestoreBackup<uint8_t> limited(_settings_game.vehicle.realistic_braking_aspect_limited, expert);
	const auto at = [](uint x) { return TileXY(x, 10); };
	REQUIRE(Tunnel::CanAllocateItem());
	auto *t = Tunnel::Create(at(13), at(35), 0, false);
	auto cleanup = scope_guard([] { _tunnel_pool.CleanPool(); });
	MakeRailTunnel(at(13), _current_company, t->index, DiagDirection::SW, RAILTYPE_RAIL);
	MakeRailTunnel(at(35), _current_company, t->index, DiagDirection::NE, RAILTYPE_RAIL);
	for (uint x = 36; x < 62; x++) MakeRailNormal(at(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	for (uint x : {36, 44, 55}) {
		SB(_m[at(x)].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(at(x), SignalAlongTrackdir(TRACKDIR_X_SW));
		SetSignalType(at(x), TRACK_X, SignalType::Path);
	}

	/* Move the two fixture trains from their original platform approach. */
	for (auto *v : {moving, waiting}) {
		UnreserveRailTrack(v->tile, TRACK_X);
		v->current_order.Free();
		v->gcache.cached_weight = 100;
		v->gcache.cached_power = 1000;
		v->gcache.cached_max_track_speed = 120;
		v->acceleration = 8;
		v->tcache.cached_deceleration = 4;
		v->tcache.cached_uncapped_decel = 4;
		v->tcache.cached_tflags |= TCF_RL_BRAKING;
		v->cur_speed = 120;
	}
	Place(moving, 13);
	moving->x_pos += 17 * TILE_SIZE;
	moving->track = TRACK_BIT_WORMHOLE;
	moving->vehstatus.Set(VehState::Hidden);
	Place(waiting, 42);
	REQUIRE(TryReserveRailTrack(at(13), TRACK_X));
	REQUIRE(TryReserveRailTrack(at(35), TRACK_X));
	for (uint x = 42; x <= 43; x++) REQUIRE(TryReserveRailTrack(at(x), TRACK_X));
	FillTrainReservationLookAhead(moving);
	FillTrainReservationLookAhead(waiting);
	REQUIRE(TryPathReserve(waiting, true));
	REQUIRE(HasReservedTracks(at(44), TRACK_BIT_X));
	REQUIRE(moving->lookahead);
	REQUIRE(moving->lookahead->reservation_end_tile == at(35));

	/* Tile 43 alone is insufficient. The following PBS signal on 44 must
	 * also be clear before the follower may reserve from 36 through 43. */
	int clear = -1, extended = -1, prior = -1;
	bool blocked = false;
	REQUIRE(GetTrainForReservation(at(44), TRACK_X) == waiting);
	for (int i = 0; i < 160; i++) {
		REQUIRE(waiting->Tick());
		if (prior < 0 && !HasReservedTracks(at(43), TRACK_BIT_X)) prior = i;
		const bool free = IsWaitingPositionFree(moving, at(43), TRACKDIR_X_SW, true);
		if (prior >= 0 && HasReservedTracks(at(44), TRACK_BIT_X)) {
			REQUIRE_FALSE(free);
			REQUIRE(GetTrainForReservation(at(44), TRACK_X) == waiting);
			blocked = true;
		}
		if (clear < 0 && free) clear = i;
		REQUIRE(moving->Tick());
		REQUIRE(moving->lookahead);
		if (moving->lookahead->reservation_end_tile != at(35)) {
			extended = i;
			break;
		}
		for (uint j = 36; j < 42; j++) REQUIRE_FALSE(HasReservedTracks(at(j), TRACK_BIT_X));
	}
	CAPTURE(prior, clear, extended);
	REQUIRE(blocked);
	REQUIRE(prior > 0);
	REQUIRE(clear > prior);
	REQUIRE(moving->cur_speed < 120);
	REQUIRE(moving->lookahead->reservation_end_tile == at(43));
	REQUIRE(extended >= clear);
	REQUIRE(extended - clear <= 16);
	REQUIRE(moving->track == TRACK_BIT_WORMHOLE);
	REQUIRE(GetTrainForReservation(at(36), TRACK_X) == moving);
	REQUIRE(GetTrainForReservation(waiting->tile, TRACK_X) == waiting);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "PBS - native tunnel interior waits resume without booking the exit")
{
	AutoRestoreBackup<uint8_t> braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	AutoRestoreBackup<uint8_t> pbs_wait(_settings_game.pf.wait_for_pbs_path, 20);
	AutoRestoreBackup<bool> headless(_network_dedicated, true);

	const TileIndex entrance = TileXY(13, 10), exit = TileXY(22, 10);
	REQUIRE(Tunnel::CanAllocateItem());
	const auto *tunnel = Tunnel::Create(entrance, exit, 0, false);
	auto cleanup = scope_guard([] { _tunnel_pool.CleanPool(); });
	MakeRailTunnel(entrance, _current_company, tunnel->index, DiagDirection::SW, RAILTYPE_RAIL);
	MakeRailTunnel(exit, _current_company, tunnel->index, DiagDirection::NE, RAILTYPE_RAIL);
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeSignalSimulationExit(exit);

	SetTunnelBridgeSignalSimulationSpacing(entrance, 4);
	SetTunnelBridgeSignalSimulationSpacing(exit, 4);
	SetTunnelBridgeExitSignalState(exit, SignalState::Red);
	AutoRestoreBackup<uint8_t> backoff(_settings_game.pf.path_backoff_interval, 20);
	Train *train = MakeTrain();
	train->SetFrontEngine();
	train->owner = _current_company;
	train->compatible_railtypes.Set(RAILTYPE_RAIL);
	train->railtypes.Set(RAILTYPE_RAIL);
	train->vcache.cached_max_speed = 120;
	train->gcache.cached_total_length = VEHICLE_LENGTH;
	train->gcache.cached_weight = 100;
	train->gcache.cached_power = 1000;
	train->gcache.cached_max_track_speed = 120;
	train->acceleration = 8;
	train->tcache.cached_deceleration = 4;
	train->tcache.cached_uncapped_decel = 4;
	train->current_order.Free();
	train->tile = entrance;
	train->x_pos = (TileX(entrance) + 1) * TILE_SIZE + 8;
	train->y_pos = TileY(entrance) * TILE_SIZE + 8;
	train->z_pos = 0;
	train->track = TRACK_BIT_WORMHOLE;
	train->direction = Direction::SW;
	train->vehstatus.Set(VehState::Hidden);
	train->cur_speed = 0;
	train->flags.Set(VehicleRailFlag::Stuck);
	UpdateVehicleTileHash(train, false);

	train->tcache.cached_tflags |= TCF_RL_BRAKING;
	train->wait_counter = 0;
	train->tunnel_bridge_tile_ctr = 2;
	const auto x = train->x_pos;

	SECTION("route restriction still applies") {
		train->flags.Set(VehicleRailFlag::WaitingRestriction);
		REQUIRE(train->Tick());
		CHECK(train->flags.Test(VehicleRailFlag::Stuck));
		CHECK(train->flags.Test(VehicleRailFlag::WaitingRestriction));
		CHECK(train->x_pos == x);
	}
	SECTION("a stale path wait cannot trap the train inside a clear block") {
		REQUIRE(train->Tick());
		CHECK_FALSE(train->flags.Test(VehicleRailFlag::Stuck));
		CHECK(train->wait_counter == 0);
		for (uint i = 1; i < 40 && train->x_pos == x; ++i) REQUIRE(train->Tick());
		CHECK(train->cur_speed > 0);
		for (uint i = 40; i < 160 && train->x_pos == x; ++i) REQUIRE(train->Tick());
		CHECK(train->x_pos > x);
		CHECK(train->tile == entrance);
	}
	CHECK_FALSE(HasAcrossTunnelBridgeReservation(exit));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Train movement - a follower brakes on the platform when its predecessor has passed the end")
{
	const bool overhang = GENERATE(false, true);
	Train *part = MakeTrain();
	moving->SetNext(part);
	moving->current_order.MakeGoToStation(station->index);
	moving->current_order.SetStopLocation(OrderStopLocation::FarEnd);
	moving->gcache.cached_total_length = 2 * VEHICLE_LENGTH;
	moving->cur_speed = 20;
	moving->flags.Set(VehicleRailFlag::BeyondPlatformEnd, overhang);
	Place(moving, 13);
	Place(part, 12);
	part->direction = Direction::SW;
	part->owner = moving->owner;
	/* After this step the part is one pixel short of the stop at offset 12. */
	part->x_pos = 12 * TILE_SIZE + 10;
	REQUIRE(TrainController(part, nullptr, false));
	CHECK(part->x_pos == 12 * TILE_SIZE + 11);
	CHECK(moving->vehstatus.Test(VehState::TrainSlowing) == overhang);
	CHECK(moving->cur_speed == (overhang ? 5 : 20));
	CHECK(ValidateVehicleTileHash(part));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - waiting maintains existing reservations and restores missing ones")
{
	waiting->orders = OrderList::Create(Order(waiting->current_order), waiting);
	waiting->primary_order = waiting->orders->index;
	waiting->couple_body_hold = true;
	if (GENERATE(false, true)) UnreserveRailTrack(waiting->tile, TRACK_X);
	REQUIRE(waiting->Tick());
	CHECK(waiting->current_order.IsType(OT_WAIT_COUPLE));
	CHECK(HasReservedTracks(waiting->tile, TRACK_BIT_X));
	CHECK(HasReservedTracks(moving->tile, TRACK_BIT_X));
	CHECK_FALSE(HasReservedTracks(TileXY(11, 10), TRACK_BIT_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Train spacing - a stopped consist only corrects a displaced middle wagon")
{
	Train *middle = MakeTrain(), *tail = MakeTrain();
	for (Train *v : {middle, tail}) {
		v->ClearEngine();
		v->SetWagon();
		v->owner = moving->owner;
		v->direction = moving->direction;
		v->railtypes = moving->railtypes;
	}
	Place(middle, 10);
	Place(tail, 9);
	moving->SetNext(middle);
	middle->SetNext(tail);
	BindTrainPrimary(moving, moving);
	moving->gcache.cached_total_length = 3 * VEHICLE_LENGTH;
	moving->current_order.MakeWaiting();
	moving->current_order.SetWaitTime(64);
	moving->current_order.SetWaitTimetabled(true);

	const bool backwards = GENERATE(false, true);
	for (Train *v : {moving, middle, tail}) v->vehicle_flags.Set(VehicleFlag::DrivingBackwards, backwards);
	const int start = moving->x_pos;
	const int expected = start - int(VEHICLE_LENGTH);
	const int offset = GENERATE(-1, 0, 1);
	/* With offset -1 the correction crosses a tile boundary. */
	middle->x_pos = expected + offset;
	middle->tile = TileVirtXY(middle->x_pos, middle->y_pos);
	middle->UpdatePosition();
	const bool bent = GENERATE(false, true);
	if (bent) tail->direction = Direction::S;
	REQUIRE(moving->Tick());
	CHECK(moving->x_pos == start);
	CHECK(middle->x_pos == expected + (bent ? offset : 0));
	CHECK(middle->tile == TileVirtXY(middle->x_pos, middle->y_pos));
	CHECK(tail->x_pos == start - 2 * int(VEHICLE_LENGTH));
	for (const Train *v : {moving, middle, tail}) CHECK(ValidateVehicleTileHash(v));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - goto couple claims a waiting partner blocking the line")
{
	GameRandomSeedChecker random_checker;
	ClearCoupleSearchLastFail();
	/* The first extension stops at the waiting train before the target search
	 * has run. The approach must claim that partner and reserve up to it. */
	REQUIRE(TryPathReserve(moving));
	CHECK(moving->couple_target == waiting->index);
	CHECK(GetCoupleClaimant(waiting) == moving);
	CHECK(GetRailReservationTrackBits(TileXY(11, 10)) != TRACK_BIT_NONE);
	CHECK(random_checker.Check());
	for (Train *train : {moving, waiting}) CHECK(ValidateVehicleTileHash(train));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - reserve the approach past an occupied parallel track", "[couple-parallel]")
{
	/* Force a choice at a turnout, then turn back onto the station axis
	 * through one half of a tile shared with an unrelated train. */
	const bool vertical = GENERATE(true, false);
	const uint y = vertical ? 9 : 11;
	const Track turn = vertical ? TRACK_RIGHT : TRACK_UPPER;
	const Track approach = vertical ? TRACK_LEFT : TRACK_LOWER;
	const TileIndex junction = TileXY(10, y);
	const TileIndex shared = TileXY(10, 10);
	const TileIndex origin = TileXY(9, y);
	UnreserveRailTrack(moving->tile, TRACK_X);
	MakeRailNormal(origin, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(junction, _current_company, TRACK_BIT_X | TrackToTrackBits(turn), RAILTYPE_RAIL);
	TrackBits tracks = vertical ? TRACK_BIT_VERT : TRACK_BIT_HORZ;
	/* A second exit can conflict with the neighbour even when our exit is clear. */
	if (GENERATE(false, true)) tracks |= TRACK_BIT_Y;
	MakeRailNormal(shared, _current_company, tracks, RAILTYPE_RAIL);
	YapfNotifyTrackLayoutChange(shared, TRACK_Y);
	moving->tile = origin;
	moving->x_pos = 9 * TILE_SIZE + 8;
	moving->y_pos = y * TILE_SIZE + 8;
	UpdateVehicleTileHash(moving, false);
	REQUIRE(TryReserveRailTrack(origin, TRACK_X));
	moving->couple_target = waiting->index;
	ClaimCoupleTarget(moving, waiting, 0);
	REQUIRE(GetCoupleClaimant(waiting) == moving);

	Train *other = MakeTrain();
	other->SetFrontEngine();
	other->owner = _current_company;
	other->direction = vertical ? Direction::S : Direction::W;
	Place(other, 10);
	GameRandomSeedChecker random_checker;
	SECTION("the other track and its reservation remain intact") {
		other->track = TrackToTrackBits(turn);
		const bool reserved = GENERATE(false, true);
		if (reserved) REQUIRE(TryReserveRailTrack(shared, turn));
		CHECK(IsCoupleApproachPathClearTo(moving, waiting));
		CHECK(TryPathReserve(moving, true));
		CHECK(HasReservedTracks(junction, TrackToTrackBits(turn)));
		CHECK(GetRailReservationTrackBits(shared) == (TrackToTrackBits(approach) | (reserved ? other->track : TRACK_BIT_NONE)));
		CHECK(HasReservedTracks(TileXY(11, 10), TRACK_BIT_X));
	}
	SECTION("an unreserved train on the requested track still blocks the approach") {
		other->track = TrackToTrackBits(approach);
		CHECK_FALSE(IsCoupleApproachPathClearTo(moving, waiting));
		CHECK_FALSE(TryPathReserve(moving, true));
		CHECK(GetRailReservationTrackBits(shared) == TRACK_BIT_NONE);
		CHECK(GetRailReservationTrackBits(junction) == TRACK_BIT_NONE);
		CHECK_FALSE(HasReservedTracks(TileXY(11, 10), TRACK_BIT_X));
	}
	CHECK(GetCoupleClaimant(waiting) == moving);
	CHECK(HasReservedTracks(origin, TRACK_BIT_X));
	CHECK(HasReservedTracks(waiting->tile, TRACK_BIT_X));
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - an unreserved crossing train still blocks the approach", "[couple-parallel]")
{
	const TileIndex crossing = TileXY(11, 10);
	MakeRailNormal(crossing, _current_company, TRACK_BIT_CROSS, RAILTYPE_RAIL);
	moving->couple_target = waiting->index;
	ClaimCoupleTarget(moving, waiting, 0);
	Train *other = MakeTrain();
	other->SetFrontEngine();
	other->owner = _current_company;
	other->direction = Direction::SE;
	other->track = TRACK_BIT_Y;
	Place(other, 11);
	CHECK_FALSE(IsCoupleApproachPathClearTo(moving, waiting));
	CHECK_FALSE(TryPathReserve(moving, true));
	CHECK(GetRailReservationTrackBits(crossing) == TRACK_BIT_NONE);
	CHECK(HasReservedTracks(moving->tile, TRACK_BIT_X));
	CHECK(HasReservedTracks(waiting->tile, TRACK_BIT_X));
	CHECK(GetCoupleClaimant(waiting) == moving);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - revoking contact brakes on the protected approach", "[couple-abort]")
{
	AutoRestoreBackup acceleration(_settings_game.vehicle.train_acceleration_model, AccelerationModel::Original);
	AutoRestoreBackup<uint8_t> braking(_settings_game.vehicle.train_braking_model, GENERATE(TBM_ORIGINAL, TBM_REALISTIC));
	GameRandomSeedChecker random_checker;
	ClearCoupleSearchLastFail();
	waiting->vcache.cached_max_speed = 160;
	moving->gcache.cached_max_track_speed = 120;
	moving->gcache.cached_weight = 100;
	moving->gcache.cached_power = 1000;
	moving->acceleration = 8;
	moving->tcache.cached_deceleration = 4;
	moving->tcache.cached_uncapped_decel = 4;
	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) moving->tcache.cached_tflags |= TCF_RL_BRAKING;
	REQUIRE(TryPathReserve(moving));
	REQUIRE(GetCoupleClaimant(waiting) == moving);
	moving->cur_speed = 80;
	const TileIndex approach = TileXY(11, 10);

	SECTION("a compatible edit keeps the live pair")
	{
		moving->current_order.SetCoupleRejectFaster(true);
		moving->GetCurrentMaxSpeedInfoAndUpdate();
		CHECK_FALSE(moving->flags.Test(VehicleRailFlag::CoupleApproachBraking));
		CHECK(GetCoupleClaimant(waiting) == moving);
	}

	SECTION("an incompatible edit cancels contact, but not the braking path")
	{
		moving->current_order.SetCoupleRejectSlower(true);
		REQUIRE(GetCoupleClaimant(waiting) == nullptr);
		moving->GetCurrentMaxSpeedInfo();
		CHECK(moving->couple_target == waiting->index);
		CHECK(waiting->couple_claimant == moving->index);
		CHECK_FALSE(moving->flags.Test(VehicleRailFlag::CoupleApproachBraking));

		moving->GetCurrentMaxSpeedInfoAndUpdate();
		CHECK(moving->flags.Test(VehicleRailFlag::CoupleApproachBraking));
		CHECK(moving->couple_target == VehicleID::Invalid());
		CHECK(waiting->couple_claimant == VehicleID::Invalid());
		CHECK(moving->cur_speed > 0);
	}

	SECTION("an abort in the last tile still brakes short of physical contact")
	{
		moving->gcache.cached_veh_length = waiting->gcache.cached_veh_length = 2;
		moving->current_order.SetCoupleRejectSlower(true);
		Place(moving, 11);
		moving->x_pos = waiting->x_pos - 7 - 2;
		moving->GetCurrentMaxSpeedInfoAndUpdate();
		REQUIRE(moving->flags.Test(VehicleRailFlag::CoupleApproachBraking));
		CHECK(moving->cur_speed < 80);
		CHECK(moving->cur_speed > 0);

		Place(moving, 12);
		moving->x_pos = waiting->x_pos - 1 - 2;
		const uint16_t before = moving->cur_speed;
		moving->GetCurrentMaxSpeedInfo();
		CHECK(moving->cur_speed == before);
		moving->GetCurrentMaxSpeedInfoAndUpdate();
		CHECK(moving->cur_speed == 0);
		CHECK(waiting->couple_claimant == VehicleID::Invalid());
		CHECK(GetReservedTrackbits(waiting->tile) == TRACK_BIT_X);
	}

	SECTION("the abort guard ignores traffic on another level or behind us")
	{
		Place(moving, 12);
		moving->gcache.cached_veh_length = waiting->gcache.cached_veh_length = 2;
		CancelTrainCoupleCheckpoint(moving);
		moving->x_pos = waiting->x_pos - 3;
		moving->z_pos = waiting->z_pos + TILE_HEIGHT;
		moving->GetCurrentMaxSpeedInfoAndUpdate();
		CHECK(moving->cur_speed == 80);
		moving->z_pos = waiting->z_pos;
		moving->direction = Direction::NE;
		moving->GetCurrentMaxSpeedInfoAndUpdate();
		CHECK(moving->cur_speed == 80);
	}

	SECTION("abandoning a stale pair never cancels a successor's claim")
	{
		Train *next = MakeTrain();
		next->owner = moving->owner;
		next->current_order = moving->current_order;
		next->couple_target = waiting->index;
		waiting->couple_claimant = next->index;
		REQUIRE(GetCoupleClaimant(waiting) == next);
		CancelTrainCoupleCheckpoint(moving);
		CHECK(GetCoupleClaimant(waiting) == next);
		CHECK(moving->flags.Test(VehicleRailFlag::CoupleApproachBraking));
	}

	CHECK(HasReservedTracks(moving->tile, TRACK_BIT_X));
	CHECK(HasReservedTracks(approach, TRACK_BIT_X));
	CHECK(HasReservedTracks(waiting->tile, TRACK_BIT_X));
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - a depot diversion can only coast off protected points", "[couple-abort]")
{
	AutoRestoreBackup acceleration(_settings_game.vehicle.train_acceleration_model, AccelerationModel::Original);
	const TileIndex points = TileXY(8, 10);
	MakeRailNormal(points, _current_company, TRACK_BIT_X | TRACK_BIT_Y, RAILTYPE_RAIL);
	Place(moving, 8);
	for (uint x : {8, 9, 11}) REQUIRE(TryReserveRailTrack(TileXY(x, 10), TRACK_X));
	waiting->couple_body_hold = true;
	moving->current_order.MakeGoToDepot(DepotID{0}, {});
	moving->flags.Set(VehicleRailFlag::CoupleApproachBraking);
	moving->cur_speed = 12;
	moving->acceleration = 96;
	REQUIRE(moving->CanCoastOffCoupleTurnout());

	SECTION("a low speed is maintained, never increased")
	{
		moving->UpdateSpeed({120, 120});
		CHECK(moving->cur_speed == 12);
		moving->UpdateSpeed({120, 8});
		CHECK(moving->cur_speed < 12);
	}
	SECTION("a stop, reverse or a missing reservation cancels coasting")
	{
		moving->cur_speed = 0;
		CHECK_FALSE(moving->CanCoastOffCoupleTurnout());
		moving->cur_speed = 12;
		moving->vehstatus.Set(VehState::Stopped);
		CHECK_FALSE(moving->CanCoastOffCoupleTurnout());
		moving->vehstatus.Reset(VehState::Stopped);
		moving->flags.Set(VehicleRailFlag::Reversing);
		CHECK_FALSE(moving->CanCoastOffCoupleTurnout());
		moving->flags.Reset(VehicleRailFlag::Reversing);
		UnreserveRailTrack(TileXY(10, 10), TRACK_X);
		CHECK_FALSE(moving->CanCoastOffCoupleTurnout());
	}
	SECTION("an already passed signal behind a moving cab does not split the turnout")
	{
		MakeRailNormal(points, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(points, TRACK_X));
		CHECK_FALSE(moving->CanCoastOffCoupleTurnout());
		const TileIndex next = TileXY(9, 10);
		MakeRailNormal(next, _current_company, TRACK_BIT_X | TRACK_BIT_Y, RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(next, TRACK_X));
		SB(_m[points].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(points, SignalAlongTrackdir(TRACKDIR_X_SW));
		SetSignalType(points, TRACK_X, SignalType::Path);
		SetSignalStateByTrackdir(points, TRACKDIR_X_SW, SignalState::Red);
		CHECK(moving->CanCoastOffCoupleTurnout());
	}
	SECTION("there is no authority to cross even a green signal while coasting")
	{
		const TileIndex signal = TileXY(9, 10);
		SB(_m[signal].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(signal, SignalAlongTrackdir(TRACKDIR_X_SW));
		SetSignalType(signal, TRACK_X, SignalType::Path);
		SetSignalStateByTrackdir(signal, TRACKDIR_X_SW, SignalState::Green);
		CHECK_FALSE(moving->CanCoastOffCoupleTurnout());
	}
	CHECK(HasReservedTracks(points, TRACK_BIT_X));
	CHECK(HasReservedTracks(waiting->tile, TRACK_BIT_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - cancelled approach releases only the proven gap at rest", "[couple-abort]")
{
	ClearCoupleSearchLastFail();
	REQUIRE(TryPathReserve(moving));
	const TileIndex gap = TileXY(11, 10);
	CancelTrainCoupleCheckpoint(moving);
	waiting->couple_body_hold = true;
	moving->cur_speed = 10;
	CHECK_FALSE(TryReleaseTrainReservationForHold(moving));
	REQUIRE(HasReservedTracks(gap, TRACK_BIT_X));
	moving->cur_speed = 0;

	SECTION("preserve both physical consists")
	{
		CHECK(TryReleaseTrainReservationForHold(moving));
		CHECK_FALSE(HasReservedTracks(gap, TRACK_BIT_X));
	}
	SECTION("a waiting order alone does not prove the reservation boundary")
	{
		waiting->couple_body_hold = false;
		CHECK_FALSE(TryReleaseTrainReservationForHold(moving));
		CHECK(HasReservedTracks(gap, TRACK_BIT_X));
	}
	SECTION("a third train blocks withdrawal")
	{
		Train *other = MakeTrain();
		other->SetFrontEngine();
		other->owner = moving->owner;
		other->track = TRACK_BIT_X;
		other->direction = Direction::SW;
		Place(other, 11);
		CHECK_FALSE(TryReleaseTrainReservationForHold(moving));
		CHECK(HasReservedTracks(gap, TRACK_BIT_X));
	}
	CHECK(HasReservedTracks(moving->tile, TRACK_BIT_X));
	CHECK(HasReservedTracks(waiting->tile, TRACK_BIT_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - a cancelled approach on a bridge protects the span while another engine takes over", "[couple-span]")
{
	const TileIndex entrance = TileXY(6, 10), exit = TileXY(10, 10);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	for (uint x = 7; x < 10; ++x) SetBridgeMiddle(TileXY(x, 10), Axis::X);
	for (TileIndex tile : {entrance, exit, TileXY(11, 10)}) REQUIRE(TryReserveRailTrack(tile, TRACK_X));
	Place(moving, 6);
	moving->track = TRACK_BIT_WORMHOLE;
	moving->x_pos += 2 * TILE_SIZE;
	moving->flags.Set(VehicleRailFlag::CoupleApproachBraking);
	waiting->couple_body_hold = true;
	TrainHoldReservation proof;
	CHECK_FALSE(GetTrainHoldReservation(moving, proof));

	SECTION("only the empty approach beyond the exit becomes available")
	{
		CHECK(TryReleaseTrainReservationForHold(moving));
		CHECK_FALSE(HasReservedTracks(TileXY(11, 10), TRACK_BIT_X));
	}
	SECTION("a second vehicle on the span makes the approach ambiguous")
	{
		Train *other = MakeTrain();
		other->SetFrontEngine();
		other->owner = moving->owner;
		other->track = TRACK_BIT_WORMHOLE;
		other->direction = Direction::NE;
		Place(other, 10);
		CHECK_FALSE(TryReleaseTrainReservationForHold(moving));
		CHECK(HasReservedTracks(TileXY(11, 10), TRACK_BIT_X));
	}
	SECTION("a simulated block cannot use the unsignalled proof")
	{
		SetTunnelBridgeSignalSimulationEntrance(entrance);
		SetTunnelBridgeSignalSimulationExit(exit);
		CHECK_FALSE(TryReleaseTrainReservationForHold(moving));
		CHECK(HasReservedTracks(TileXY(11, 10), TRACK_BIT_X));
	}
	for (TileIndex tile : {entrance, exit, waiting->tile}) CHECK(HasReservedTracks(tile, TRACK_BIT_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - reserved approach recognises a claimed rear vehicle")
{
	Train *rear = MakeTrain();
	rear->owner = waiting->owner;
	rear->track = TRACK_BIT_X;
	rear->direction = waiting->direction;
	waiting->SetNext(rear);
	Place(rear, 11);
	station->train_station = TileArea(TileXY(11, 10), 2, 1);
	station->rect.BeforeAddTile(rear->tile, StationRect::ADD_FORCE);
	MakeRailStation(rear->tile, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	waiting->gcache.cached_total_length += VEHICLE_LENGTH;
	REQUIRE(rear->Primary() == waiting);
	REQUIRE(TryReserveRailTrack(rear->tile, TRACK_X));
	moving->couple_target = rear->index;
	ClaimCoupleTarget(moving, waiting, 0);
	REQUIRE(GetCoupleClaimant(waiting) == moving);
	/* The reserved approach reports the blocking consist's primary. */
	REQUIRE(FindForeignTrainOnReservation(moving) == waiting);
	GameRandomSeedChecker random_checker;
	SECTION("valid partner rear permits the reserved approach") {
		CHECK(TryPathReserve(moving, true));
		CHECK_FALSE(moving->flags.Test(VehicleRailFlag::Stuck));
	}
	SECTION("unrelated consist on the same approach still blocks") {
		Train *obstruction = MakeTrain();
		obstruction->SetFrontEngine();
		obstruction->owner = waiting->owner;
		obstruction->track = TRACK_BIT_X;
		Place(obstruction, 10);
		obstruction->x_pos += 6;
		CHECK_FALSE(TryPathReserve(moving, true));
		CHECK(moving->flags.Test(VehicleRailFlag::Stuck));
	}
	CHECK(GetCoupleClaimant(waiting) == moving);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - preflight finds a newly detached wagon controller behind its physical front")
{
	waiting->current_order.Free();
	RebuildVehicleTickCaches();
	auto cleanup = scope_guard([] { InvalidateVehicleTickCaches(); ClearVehicleTickCaches(); });
	REQUIRE_FALSE(HasPotentialCoupleTarget(moving));

	Train *controller = MakeTrain();
	controller->owner = waiting->owner;
	Place(controller, 12);
	controller->ClearEngine();
	controller->SetFrontWagon();
	waiting->ClearEngine();
	waiting->SetNext(controller);
	BindTrainPrimary(waiting, controller);
	controller->current_order.MakeWaitCouple();
	controller->current_order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	InvalidateVehicleTickCaches();
	REQUIRE(waiting->Primary() == controller);
	CHECK(HasPotentialCoupleTarget(moving));
	RebuildVehicleTickCaches();
	CHECK(HasPotentialCoupleTarget(moving));
	controller->current_order.Free();
	CHECK_FALSE(HasPotentialCoupleTarget(moving));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - a clear approach wins but an obstructed sole target remains eligible")
{
	Train *near = MakeTrain();
	near->SetFrontEngine();
	near->owner = waiting->owner;
	near->direction = waiting->direction;
	near->vcache.cached_max_speed = waiting->vcache.cached_max_speed;
	Place(near, 11);
	station->train_station = TileArea(near->tile, 2, 1);
	station->rect.BeforeAddTile(near->tile, StationRect::ADD_FORCE);
	MakeRailStation(near->tile, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);

	GameRandomSeedChecker random_checker;
	REQUIRE_FALSE(IsCoupleApproachPathClearTo(moving, waiting));
	CHECK(ResolveCoupleTargetStation(moving, waiting->tile, TRACKDIR_X_SW, true) == waiting);
	near->current_order = waiting->current_order;
	REQUIRE(IsCoupleApproachPathClearTo(moving, near));
	CHECK(ResolveCoupleTargetStation(moving, waiting->tile, TRACKDIR_X_SW, true) == near);
	CHECK(moving->couple_target == VehicleID::Invalid());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - direction preflight observes live target conditions without caching")
{
	RebuildVehicleTickCaches();
	auto cleanup = scope_guard([] { InvalidateVehicleTickCaches(); ClearVehicleTickCaches(); });
	GameRandomSeedChecker random_checker;
	REQUIRE(HasPotentialCoupleTarget(moving));
	SECTION("manually stopped partner resumes in the same tick") {
		waiting->vehstatus.Set(VehState::Stopped);
		CHECK_FALSE(HasPotentialCoupleTarget(moving));
		waiting->vehstatus.Reset(VehState::Stopped);
	}
	SECTION("new waiting order is visible in the same tick") {
		waiting->current_order.Free();
		CHECK_FALSE(HasPotentialCoupleTarget(moving));
		waiting->current_order.MakeWaitCouple();
		waiting->current_order.SetCoupleSlot(TraceRestrictSlotID::Invalid());
	}
	SECTION("station restriction must match") {
		moving->current_order.SetCoupleStation(StationID{62});
		CHECK_FALSE(HasPotentialCoupleTarget(moving));
		moving->current_order.SetCoupleStation(station->index);
	}
	SECTION("another valid exclusive claim blocks the candidate") {
		Train *other = MakeTrain();
		other->SetFrontEngine();
		other->owner = moving->owner;
		other->current_order = moving->current_order;
		other->couple_target = waiting->index;
		waiting->couple_claimant = other->index;
		CHECK_FALSE(HasPotentialCoupleTarget(moving));
		waiting->couple_claimant = VehicleID::Invalid();
	}
	CHECK(HasPotentialCoupleTarget(moving));
	CHECK(random_checker.Check());
	CHECK(GetCoupleClaimant(waiting) == nullptr);
	CHECK(moving->couple_target == VehicleID::Invalid());
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - a newly eligible partner does not inherit a failed search", "[couple-retry]")
{
	ClearCoupleSearchLastFail();
	auto cleanup = scope_guard([]() {
		ClearCoupleSearchLastFail();
		_tracerestrictslot_pool.CleanPool();
	});
	/* A choice before the station requires a partner search instead of
	 * finding a blocking train while extending a straight reservation. */
	MakeRailNormal(TileXY(11, 10), _current_company, DiagdirReachesTracks(DiagDirection::SW), RAILTYPE_RAIL);
	GameRandomSeedChecker random_checker;
	auto *slot = TraceRestrictSlot::Create(_current_company, VehicleType::Train);
	slot->max_occupancy = 1;
	moving->current_order.SetCoupleSlot(slot->index);
	REQUIRE_FALSE(HasPotentialCoupleTarget(moving));
	REQUIRE_FALSE(TryPathReserve(moving));
	CHECK(_couple_search_last_fail.count(moving->index) == 0);
	CHECK(GetCoupleClaimant(waiting) == nullptr);
	CHECK_FALSE(HasReservedTracks(TileXY(11, 10), TRACK_BIT_X));

	REQUIRE(slot->Occupy(waiting));
	REQUIRE(HasPotentialCoupleTarget(moving));
	REQUIRE(TryPathReserve(moving));
	CHECK(GetCoupleClaimant(waiting) == moving);
	CHECK(moving->couple_target == waiting->index);
	CHECK(HasReservedTracks(TileXY(11, 10), TRACK_BIT_X));
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - an unreachable eligible partner still throttles path searches", "[couple-retry]")
{
	ClearCoupleSearchLastFail();
	auto cleanup = scope_guard([]() { ClearCoupleSearchLastFail(); });
	/* Both branches turn away from the waiting train. */
	const auto tracks = DiagdirReachesTracks(DiagDirection::SW) & ~TRACK_BIT_X;
	MakeRailNormal(TileXY(11, 10), _current_company, tracks, RAILTYPE_RAIL);
	REQUIRE(HasPotentialCoupleTarget(moving));
	CHECK_FALSE(TryPathReserve(moving));
	CHECK(_couple_search_last_fail.count(moving->index) == 1);
	CHECK(GetCoupleClaimant(waiting) == nullptr);
	CHECK(HasReservedTracks(waiting->tile, TRACK_BIT_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - a reverse checkpoint waits before reserving the next waypoint", "[checkpoint-slot]")
{
	AutoRestoreBackup reserve(_settings_game.pf.reserve_paths, true);
	for (uint x = 3; x < 9; ++x) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	const TileIndex signal = TileXY(5, 10);
	SB(_m[signal].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(signal, SignalAlongTrackdir(TRACKDIR_X_NE));
	SetSignalType(signal, TRACK_X, SignalType::Path);

	auto waypoint = [&](uint x) {
		auto *wp = Waypoint::Create(TileXY(x, 10));
		wp->owner = _current_company;
		wp->facilities.Set(StationFacility::Train);
		wp->train_station = TileArea(wp->xy, 1, 1);
		MakeRailWaypoint(wp->xy, _current_company, wp->index, Axis::X, 0, RAILTYPE_RAIL);
		return wp;
	};
	auto *checkpoint = waypoint(9);
	auto *next = waypoint(4);
	Order reverse, via, couple(moving->current_order);
	reverse.MakeGoToWaypoint(checkpoint->index);
	reverse.SetWaypointFlags({OrderWaypointFlag::Reverse});
	via.MakeGoToWaypoint(next->index);
	couple.SetCoupleCheckPoint(checkpoint->index);
	moving->orders = OrderList::Create(std::move(reverse), moving);
	moving->orders->InsertOrderAt(Order(via), 1);
	moving->orders->InsertOrderAt(std::move(couple), 2);
	moving->primary_order = moving->orders->index;
	moving->cur_real_order_index = moving->cur_implicit_order_index = 1;
	moving->current_order = via;
	moving->dest_tile = next->xy;
	moving->gcache.cached_power = 1000;
	moving->reverse_distance = 1;

	const bool pending = GENERATE(false, true);
	if (pending) moving->flags.Set(VehicleRailFlag::CoupleCheckReversePending);
	REQUIRE_FALSE(TrainController(moving, nullptr, true));
	REQUIRE(moving->GetMovingFront()->GetVehicleTrackdir() == TRACKDIR_X_NE);
	CHECK(moving->reverse_distance == 0);
	CHECK(HasReservedTracks(moving->tile, TRACK_BIT_X));
	CHECK(HasReservedTracks(waiting->tile, TRACK_BIT_X));
	CHECK(HasReservedTracks(TileXY(8, 10), TRACK_BIT_X) == !pending);
	CHECK_FALSE(moving->flags.Test(VehicleRailFlag::Stuck));
	CHECK(IsWaitingAtCoupleCheckpoint(moving) == pending);
	moving->current_order.MakeWaiting();
	CHECK(IsWaitingAtCoupleCheckpoint(moving) == pending);
	CancelTrainCoupleCheckpoint(moving);
	CHECK_FALSE(IsWaitingAtCoupleCheckpoint(moving));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - a blocked checkpoint caller can claim before its PBS retry", "[checkpoint-slot]")
{
	AutoRestoreBackup<uint8_t> pbs_wait{_settings_game.pf.wait_for_pbs_path, 20};
	ClearCoupleSearchLastFail();
	RebuildVehicleTickCaches();
	auto cleanup = scope_guard([]() {
		ClearCoupleSearchLastFail();
		InvalidateVehicleTickCaches();
		ClearVehicleTickCaches();
		_tracerestrictslot_pool.CleanPool();
	});
	auto *slot = TraceRestrictSlot::Create(_current_company, VehicleType::Train);
	slot->max_occupancy = 1;
	auto *point = Station::Create(moving->tile);
	point->owner = _current_company;
	point->facilities = {StationFacility::Train};
	point->train_station = TileArea(point->xy, 1, 1);
	point->rect.BeforeAddTile(point->xy, StationRect::ADD_FORCE);
	MakeRailStation(point->xy, _current_company, point->index, Axis::X, 0, RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrack(moving->tile, TRACK_X));
	moving->current_order.SetCoupleSlot(slot->index);
	moving->current_order.SetCoupleCheckPoint(point->index);
	bool eligible = false;
	SECTION("ready") { eligible = true; }
	SECTION("different checkpoint") { moving->current_order.SetCoupleCheckPoint(station->index); }
	SECTION("stopped carrier") { waiting->vehstatus.Set(VehState::Stopped); }
	SECTION("no path") { MakeRailNormal(TileXY(11, 10), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL); }
	moving->orders = OrderList::Create(Order(moving->current_order), moving);
	moving->primary_order = moving->orders->index;
	moving->SetDestTile(INVALID_TILE);
	moving->flags.Set(VehicleRailFlag::Stuck);
	moving->wait_counter = 1;
	GameRandomSeedChecker random_checker;
	REQUIRE(moving->Tick());
	CHECK(GetCoupleClaimant(waiting) == nullptr);
	REQUIRE(slot->Occupy(waiting));
	REQUIRE(moving->Tick());
	CHECK(GetCoupleClaimant(waiting) == (eligible ? moving : nullptr));
	CHECK(moving->couple_target == (eligible ? waiting->index : VehicleID::Invalid()));
	CHECK_FALSE(HasReservedTracks(TileXY(11, 10), TRACK_BIT_X));
	CHECK(HasReservedTracks(waiting->tile, TRACK_BIT_X));
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - unchanged blocked orders use native reservation retry cadence")
{
	moving->orders = OrderList::Create(Order(moving->current_order), moving);
	moving->primary_order = moving->orders->index;
	moving->SetDestTile(INVALID_TILE);
	moving->flags.Set(VehicleRailFlag::Stuck);
	moving->wait_counter = GENERATE(0, 1, 19, 20, 21);
	bool expected = moving->wait_counter % 20 == 0;
	SECTION("unchanged blocked command") {}
	SECTION("new command still checks immediately") { moving->current_order.Free(); expected = true; }
	SECTION("edited command still checks immediately") { moving->current_order.SetCoupleStation(StationID{62}); expected = true; }
	SECTION("unblocked train still checks immediately") { moving->flags.Reset(VehicleRailFlag::Stuck); expected = true; }
	SECTION("force proceed still checks immediately") { moving->force_proceed = TFP_STUCK; expected = true; }
	const auto counter = moving->wait_counter;
	GameRandomSeedChecker random_checker;
	INFO("counter=" << counter << " force=" << uint(moving->force_proceed) << " type=" << uint(moving->current_order.GetType()) << " stuck=" << moving->flags.Test(VehicleRailFlag::Stuck) << " equal=" << moving->orders->GetOrderAt(0)->Equals(moving->current_order));
	CHECK(ProcessOrders(moving) == expected);
	CHECK(moving->wait_counter == counter);
	CHECK(moving->couple_target == VehicleID::Invalid());
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - moving claimed trains recheck direction on distributed native retries")
{
	AutoRestoreBackup ticks(_scaled_tick_counter, uint64_t(GENERATE(0, 1, 19, 20, 21)));
	moving->orders = OrderList::Create(Order(moving->current_order), moving);
	moving->primary_order = moving->orders->index;
	moving->cur_speed = 80;
	moving->SetDestTile(INVALID_TILE);
	moving->couple_target = waiting->index;
	ClaimCoupleTarget(moving, waiting, 0);
	REQUIRE(GetCoupleClaimant(waiting) == moving);
	bool expected = _scaled_tick_counter % 20 == moving->index.base() % 20;
	SECTION("valid claim while moving") {}
	SECTION("no selected partner") { moving->couple_target = VehicleID::Invalid(); expected = false; }
	SECTION("partner no longer waiting") { waiting->current_order.Free(); expected = false; }
	SECTION("native reverse already braking") { moving->flags.Set(VehicleRailFlag::Reversing); expected = false; }
	SECTION("this claim was already checked") { moving->flags.Set(VehicleRailFlag::CoupleDirectionChecked); expected = false; }
	SECTION("just decoupled still prohibits reversing") { moving->flags.Set(VehicleRailFlag::JustDecoupled); expected = false; }
	SECTION("depot exit retains native direction handling") { moving->track = TRACK_BIT_DEPOT; expected = false; }
	SECTION("line-end-only setting retains its restriction") {
		AutoRestoreBackup allowed(_settings_game.difficulty.train_flip_reverse_allowed, TrainFlipReversingAllowed::EndOfLineOnly);
		CHECK_FALSE(ProcessOrders(moving));
		return;
	}
	SECTION("zero retry setting is safe") {
		AutoRestoreBackup<uint8_t> zero_backoff(_settings_game.pf.path_backoff_interval, 0);
		expected = true;
		GameRandomSeedChecker random_checker;
		CHECK(ProcessOrders(moving) == expected);
		CHECK(moving->cur_speed == 80);
		CHECK(random_checker.Check());
		return;
	}
	GameRandomSeedChecker random_checker;
	CHECK(ProcessOrders(moving) == expected);
	CHECK(moving->cur_speed == 80);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - only a new claim resets its completed direction check")
{
	moving->couple_target = waiting->index;
	moving->flags.Set(VehicleRailFlag::CoupleDirectionChecked);
	ClaimCoupleTarget(moving, waiting, 10);
	CHECK_FALSE(moving->flags.Test(VehicleRailFlag::CoupleDirectionChecked));
	moving->flags.Set(VehicleRailFlag::CoupleDirectionChecked);
	ClaimCoupleTarget(moving, waiting, 20);
	CHECK(moving->flags.Test(VehicleRailFlag::CoupleDirectionChecked));
	CHECK(GetCoupleClaimant(waiting) == moving);
	CancelTrainCoupleCheckpoint(moving);
	CHECK_FALSE(moving->flags.Test(VehicleRailFlag::CoupleDirectionChecked));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - NewGRF cache reload preserves a live mid-chain carrier and its claim")
{
	Train *head = MakeTrain();
	head->ClearEngine(); head->SetWagon(); head->owner = waiting->owner;
	head->track = TRACK_BIT_X; head->direction = waiting->direction;
	Place(head, 12);
	Train *rear = MakeTrain();
	rear->ClearEngine(); rear->SetWagon(); rear->owner = waiting->owner;
	rear->track = TRACK_BIT_X; rear->direction = waiting->direction;
	Place(rear, 12);
	head->SetNext(waiting); waiting->SetNext(rear);
	if (GENERATE(false, true)) {
		waiting->ClearFrontEngine(); waiting->ClearEngine();
		waiting->SetWagon(); waiting->SetFrontWagon();
	}
	for (Train *part : {head, waiting, rear}) part->SetPrimary(waiting);
	moving->SetPrimary(moving);
	moving->couple_target = rear->index;
	ClaimCoupleTarget(moving, waiting, 100);
	REQUIRE(GetCoupleClaimant(waiting) == moving);
	GameRandomSeedChecker random_checker;
	const auto reserved = GetReservedTrackbits(station->xy);
	for (uint repeat = 0; repeat < 2; repeat++) {
		AfterLoadVehiclesPhase1(false);
		for (const Train *part : {head, waiting, rear}) {
			CHECK(part->Primary() == waiting);
			CHECK(part->First() == head);
			CHECK(part->Last() == rear);
		}
		CHECK(GetCoupleClaimant(waiting) == moving);
		CHECK(moving->couple_target == rear->index);
		CHECK(waiting->current_order.IsType(OT_WAIT_COUPLE));
		CHECK(GetReservedTrackbits(station->xy) == reserved);
	}
	/* A later formation change must replace the preceding reload's temporary
	 * marker too, rather than pinning the old carrier forever. */
	for (Train *part : {head, waiting, rear}) part->SetPrimary(head);
	AfterLoadVehiclesPhase1(false);
	for (const Train *part : {head, waiting, rear}) CHECK(part->Primary() == head);
	CHECK(random_checker.Check());
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple - waiting company mask allows several companies without bypassing approach filters")
{
 const uint16_t owner = 1U << low->owner.base();
 waiting->current_order.SetWaitCoupleCompanyMask(owner | (1U << (MAX_COMPANIES - 1)));
 CHECK(waiting->current_order.GetWaitCoupleCompanyMask() == (owner | (1U << (MAX_COMPANIES - 1))));
 CHECK(GetCoupleCandidateResult(low, low->current_order, waiting, waiting->tile, false) != CoupleCandidateResult::WaitingCompany);
 waiting->current_order.SetWaitCoupleCompanyMask(1U << (MAX_COMPANIES - 1));
 CHECK(GetCoupleCandidateResult(low, low->current_order, waiting, waiting->tile, false) == CoupleCandidateResult::WaitingCompany);
 waiting->current_order.SetWaitCoupleCompany(low->owner.base() + 1);
 CHECK(waiting->current_order.GetWaitCoupleCompanyMask() == owner);
 waiting->current_order.SetWaitCoupleCompanyMask(0);
 CHECK(GetCoupleCandidateResult(low, low->current_order, waiting, waiting->tile, false) != CoupleCandidateResult::WaitingCompany);
 waiting->current_order.SetWaitCoupleTraction(3);
 CHECK(waiting->current_order.GetWaitCoupleTraction() == 3);
 waiting->current_order.SetWaitCoupleCompanyMask(owner);
 CHECK(waiting->current_order.GetWaitCoupleTraction() == 3);
 Order copy = waiting->current_order;
 CHECK(copy.GetWaitCoupleCompanyMask() == owner);
 CHECK(copy.GetWaitCoupleTraction() == 3);
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple - waiting wagons filter approaching consist horsepower before ranking")
{
	const auto mode = GENERATE(WaitCouplePowerMode::Any, WaitCouplePowerMode::Greater, WaitCouplePowerMode::Less, WaitCouplePowerMode::Equal);
	const uint32_t actual = GENERATE(3999, 4000, 4001, 90000);
	low->gcache.cached_power = actual;
	waiting->current_order.SetWaitCouplePowerMode(mode);
	waiting->current_order.SetWaitCouplePowerValue(4000);
	const Order copy = waiting->current_order;
	REQUIRE(copy.GetWaitCouplePowerMode() == mode);
	REQUIRE(copy.GetWaitCouplePowerValue() == 4000);
	const bool matches = mode == WaitCouplePowerMode::Any ||
			(mode == WaitCouplePowerMode::Greater && actual > 4000) ||
			(mode == WaitCouplePowerMode::Less && actual < 4000) ||
			(mode == WaitCouplePowerMode::Equal && actual == 4000);
	const auto result = GetCoupleCandidateResult(low, low->current_order, waiting, waiting->tile, false);
	CHECK((result != CoupleCandidateResult::WaitPartnerPower) == matches);
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple - waiting slot gates targets and returns only acquired membership")
{
 auto cleanup = scope_guard([](){ _tracerestrictslot_pool.CleanPool(); });
 auto *slot = TraceRestrictSlot::Create(_current_company, VehicleType::Train);
 slot->max_occupancy = 1;
 waiting->current_order.SetWaitCoupleSlot(slot->index);
 SECTION("full slot excludes a waiting target until capacity is free") {
  REQUIRE(slot->Occupy(low));
  UpdateWaitCoupleSlot(waiting);
  CHECK_FALSE(slot->IsOccupant(waiting->index));
  CHECK(GetCoupleCandidateResult(strong, strong->current_order, waiting, waiting->tile, false) == CoupleCandidateResult::NotWaiting);
  slot->Vacate(low);
  UpdateWaitCoupleSlot(waiting);
  CHECK(slot->IsOccupant(waiting->index));
  CHECK(waiting->wait_couple_acquired_slot == slot->index);
  waiting->current_order.MakeDummy();
  UpdateWaitCoupleSlot(waiting);
  CHECK_FALSE(slot->IsOccupant(waiting->index));
  CHECK(waiting->wait_couple_acquired_slot == TraceRestrictSlotID::Invalid());
 }
 SECTION("an existing unrelated membership survives cancellation") {
  REQUIRE(slot->Occupy(waiting));
  UpdateWaitCoupleSlot(waiting);
  CHECK(waiting->wait_couple_acquired_slot == TraceRestrictSlotID::Invalid());
  waiting->current_order.MakeDummy();UpdateWaitCoupleSlot(waiting);
  CHECK(slot->IsOccupant(waiting->index));
 }
 SECTION("company filter coexists with the optional slot") {
  waiting->current_order.SetWaitCoupleCompanyMask(1U << low->owner.base());
  UpdateWaitCoupleSlot(waiting);
  CHECK(waiting->current_order.GetWaitCoupleSlot() == slot->index);
  CHECK(GetCoupleCandidateResult(low, low->current_order, waiting, waiting->tile, false) != CoupleCandidateResult::NotWaiting);
 }
}
TEST_CASE_METHOD(CouplePowerFixture, "Couple - company clicks are applied as synchronized toggles")
{
 Company *other = Company::Create();
 Order wait;wait.MakeWaitCouple();
 REQUIRE(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(low->index, VehicleOrderID{0}, wait)).Succeeded());
 auto modify = [&](uint16_t data, DoCommandFlags flags) { return CmdModifyOrder(flags,OrderTargetType::Vehicle,low->index.base(),VehicleOrderID{0},MOF_WAIT_COUPLE_COMPANY,data,INVALID_CARGO,{}); };
 const uint16_t first=0x8000+low->owner.base(),second=0x8000+other->index.base();
 REQUIRE(modify(first,{}).Succeeded()); CHECK(low->GetOrder(0)->GetWaitCoupleCompanyMask()==0);
 REQUIRE(modify(first,DoCommandFlag::Execute).Succeeded());
 REQUIRE(modify(second,DoCommandFlag::Execute).Succeeded());
 CHECK(low->GetOrder(0)->GetWaitCoupleCompanyMask()==((1U<<low->owner.base())|(1U<<other->index.base())));
 REQUIRE(modify(first,DoCommandFlag::Execute).Succeeded());
 CHECK(low->GetOrder(0)->GetWaitCoupleCompanyMask()==(1U<<other->index.base()));
 REQUIRE(modify(0,DoCommandFlag::Execute).Succeeded());CHECK(low->GetOrder(0)->GetWaitCoupleCompanyMask()==0);
 CHECK(modify(0x8000+MAX_COMPANIES,DoCommandFlag::Execute).Failed());
}

TEST_CASE_METHOD(TrainDecoupleFixture, "Train v4 load recovers only a uniquely matching missing articulated base")
{
 AutoRestoreBackup feature(_sl_xv_feature_versions[XSLFI_TRAIN_UNIT_MAIN], uint16_t{4});
 Train *base=MakeTrain(), *p1=MakeTrain(), *p2=MakeTrain(), *wrong=MakeTrain(), *own=MakeTrain();
 base->SetNext(p1);p1->SetNext(p2);p2->SetNext(wrong);wrong->SetNext(own);
 p1->SetArticulatedPart();p2->SetArticulatedPart();own->SetArticulatedPart();
 wrong->engine_type=own->engine_type=EngineID{uint16_t(engine->index.base()+1)};
 for(Train*t:{p1,p2,wrong,own})t->SetSavedUnitMainID(wrong->index.base()+1);
 base->SetSavedUnitMainID(0);
 RebuildTrainUnitMains();
 CHECK(base->GetUnitMain()==base);CHECK(p1->GetUnitMain()==base);CHECK(p2->GetUnitMain()==base);
 CHECK(wrong->GetUnitMain()==wrong);CHECK(own->GetUnitMain()==wrong);
 CHECK(base->Next()==p1);CHECK(p2->Next()==wrong);
}

TEST_CASE_METHOD(CouplePowerFixture, "Couple - shared waiting slot command never allocates in shared-list order")
{
 auto cleanup=scope_guard([](){_tracerestrictslot_pool.CleanPool();});
 auto *slot=TraceRestrictSlot::Create(_current_company,VehicleType::Train);slot->max_occupancy=1;
 Order wait;wait.MakeWaitCouple();
 REQUIRE(CmdInsertOrder(DoCommandFlag::Execute,InsertOrderCmdData(low->index,VehicleOrderID{0},wait)).Succeeded());
 strong->orders=low->orders;strong->AddToShared(low);
 low->current_order=wait;strong->current_order=wait;
 auto modify=[&](DoCommandFlags flags){return CmdModifyOrder(flags,OrderTargetType::Vehicle,low->index.base(),VehicleOrderID{0},MOF_WAIT_COUPLE_SLOT,slot->index.base(),INVALID_CARGO,{});};
 REQUIRE(modify({}).Succeeded());CHECK(slot->occupants.empty());
 REQUIRE(modify(DoCommandFlag::Execute).Succeeded());CHECK(slot->occupants.empty());
 CHECK(low->current_order.GetWaitCoupleSlot()==slot->index);CHECK(strong->current_order.GetWaitCoupleSlot()==slot->index);
 UpdateWaitCoupleSlot(low);UpdateWaitCoupleSlot(strong);
 CHECK(slot->IsOccupant(low->index));CHECK_FALSE(slot->IsOccupant(strong->index));
}

TEST_CASE("External cargo policy - depot flags, copy, waiting and cargo selection are independent")
{
 Order order; order.MakeGoToDepot(DepotID{1}, {OrderDepotTypeFlag::PartOfOrders});
 order.SetDepotExtraFlags(OrderDepotExtraFlags{}.Set(OrderDepotExtraFlag::ExternalTrip));
 const auto original_action = order.GetDepotActionType();
 const auto original_type = order.GetDepotOrderType();
 order.SetExternalReturnDepot(DepotID{7});
 order.SetLoadType(OrderLoadType::CargoTypeLoad);
 order.SetUnloadType(OrderUnloadType::CargoTypeUnload);
 order.SetLoadType(OrderLoadType::FullLoad, CargoType{0});
 order.SetLoadType(OrderLoadType::NoLoad, CargoType{1});
 order.SetUnloadType(OrderUnloadType::NoUnload, CargoType{1});
 CHECK(order.GetDepotActionType() == original_action);
 CHECK(order.GetDepotOrderType() == original_type);
 Order copy = order; copy.MakeWaiting();
 CHECK(copy.GetCargoLoadType(CargoType{0}) == OrderLoadType::FullLoad);
 CHECK(copy.GetCargoLoadType(CargoType{1}) == OrderLoadType::NoLoad);
 CHECK(copy.GetCargoUnloadType(CargoType{1}) == OrderUnloadType::NoUnload);
 CHECK(copy.GetExternalReturnDepot() == DepotID{7});
 order.SetLoadType(OrderLoadType::NoLoad);
 CHECK(copy.GetLoadType() == OrderLoadType::CargoTypeLoad);
}


TEST_CASE("External CargoDist - retain cargo routed elsewhere and sell only the terminal share")
{
 const size_t initial_packets = CargoPacket::GetNumItems();
 AllocateMap(64,64);
 const CargoType cargo{0};
 AutoRestoreBackup spec(*CargoSpec::Get(cargo),*CargoSpec::Get(cargo));
 AutoRestoreBackup distribution(_settings_game.linkgraph.distribution_per_cargo[cargo], DistributionType::Symmetric);
 *CargoSpec::Get(cargo)=CargoSpec{};
 CargoSpec::Get(cargo)->current_payment=1048576;
 CargoSpec::Get(cargo)->bitnum=0;
 CargoSpec::Get(cargo)->transit_periods[0]=10;CargoSpec::Get(cargo)->transit_periods[1]=10;
 VehicleCargoList list;
 auto cleanup=scope_guard([&]{list.Truncate();DeallocateMap();});
 const StationID source{1}, destination{2}, other{3};
 auto*packet=CargoPacket::Create(uint16_t(100),uint16_t(5),source,TileXY(10,10),Money(0));
 packet->UpdateLoadingTile(TileXY(10,10));list.Append(packet);
 GoodsEntry goods;
 goods.CreateData().flows.insert(FlowStat(source,other,100));
 Money income=0;
 CHECK(list.DeliverToExternal(100,cargo,TileXY(20,10),9,10,income,destination,&goods)==0);
 CHECK(list.StoredCount()==100);CHECK(income==0);
 goods.CreateData().flows.erase(source);
 goods.CreateData().flows.insert(FlowStat(source,destination,100));
 CHECK(list.DeliverToExternal(30,cargo,TileXY(20,10),9,10,income,destination,&goods)==30);
 CHECK(list.StoredCount()==70);CHECK(income>0);
 const auto earned=income;
 goods.CreateData().flows.erase(source);goods.CreateData().flows.insert(FlowStat(source,other,100));
 CHECK(list.DeliverToExternal(70,cargo,TileXY(20,10),9,10,income,destination,&goods)==0);
 CHECK(list.StoredCount()==70);CHECK(income==earned);
 _settings_game.linkgraph.distribution_per_cargo[cargo]=DistributionType::Manual;
 CHECK(list.DeliverToExternal(70,cargo,TileXY(20,10),9,10,income,destination,&goods)==70);
 CHECK(list.StoredCount()==0);CHECK(income>earned);
 CHECK(CargoPacket::GetNumItems()==initial_packets);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Diagonal station - decoupling requires one continuous occupied platform", "[diagonal-station]")
{
	const TileIndex first = TileXY(20, 20), bend = TileXY(20, 21), last = TileXY(21, 21);
	for (TileIndex t : {first, bend, last}) MakeRailStation(t, _current_company, station->index, t == last ? Axis::X : Axis::Y, 0, RAILTYPE_RAIL);
	SetDiagonalRailStationTracks(bend, TRACK_BIT_VERT, TRACK_BIT_LEFT);
	Train *middle = MakeTrain(), *tail = MakeTrain();
	moving->SetNext(middle);
	middle->SetNext(tail);
	moving->tile = first; moving->track = TRACK_BIT_Y;
	middle->tile = bend; middle->track = TRACK_BIT_LEFT;
	tail->tile = last; tail->track = TRACK_BIT_X;
	CHECK(TrainFitStation(moving));
	std::swap(moving->tile, tail->tile);
	std::swap(moving->track, tail->track);
	CHECK(TrainFitStation(moving));
	middle->track = TRACK_BIT_RIGHT;
	CHECK_FALSE(TrainFitStation(moving));
	SetDiagonalRailStationTracks(bend, TRACK_BIT_VERT, TRACK_BIT_VERT);
	CHECK_FALSE(TrainFitStation(moving));
	MakeRailNormal(bend, _current_company, TRACK_BIT_LEFT, RAILTYPE_RAIL);
	middle->track = TRACK_BIT_LEFT;
	CHECK_FALSE(TrainFitStation(moving));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Diagonal station - YAPF scores the entire bent platform and charges only traversed track", "[diagonal-station]")
{
	AutoRestoreBackup settings(_settings_game.pf.yapf, AutoRestoreBackupNoNewValueTag{});
	auto &costs = _settings_game.pf.yapf;
	costs.rail_shorter_platform_penalty = 4000;
	costs.rail_curve45_penalty = 100;
	costs.rail_shorter_platform_per_tile_penalty = 0;
	costs.rail_longer_platform_penalty = 800;
	costs.rail_longer_platform_per_tile_penalty = 0;
	costs.rail_station_penalty = 0;
	const TileIndex origin = TileXY(20, 20), fork = TileXY(21, 20);
	MakeRailNormal(origin, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(fork, _current_company, TRACK_BIT_X | TRACK_BIT_RIGHT, RAILTYPE_RAIL);
	auto platform = [&](uint x, uint y, Track track) {
		TileIndex t = TileXY(x, y);
		MakeRailStation(t, _current_company, station->index, track == TRACK_Y ? Axis::Y : Axis::X, 0, RAILTYPE_RAIL);
		if (track == TRACK_LEFT) SetDiagonalRailStationTracks(t, TRACK_BIT_LEFT, TRACK_BIT_LEFT);
	};
	/* Straight arm: 32 steps. Turning arm: 16 + 8 + 3 * 16 = 72 steps. */
	platform(22, 20, TRACK_X);
	platform(23, 20, TRACK_X);
	for (uint y : {21u, 22u}) MakeRailNormal(TileXY(21, y), _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
	platform(21, 23, TRACK_Y);
	platform(21, 24, TRACK_LEFT);
	for (uint x = 22; x <= 24; ++x) platform(x, 24, TRACK_X);
	const TileIndex beyond = TileXY(25, 24);
	MakeRailNormal(beyond, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	station->train_station = TileArea(TileXY(21, 20), 4, 5);
	moving->current_order.MakeGoToStation(station->index);
	auto route = [&](Track rejected = INVALID_TRACK, TileIndex target = INVALID_TILE) {
		return YapfTrainPlanRoute(moving, origin, TRACKDIR_X_SW, 100, [&](TileIndex tile, Trackdir td) {
			return tile != fork || TrackdirToTrack(td) != rejected;
		}, target);
	};
	moving->gcache.cached_total_length = 32;
	const auto short_small = route(TRACK_RIGHT);
	const auto bent_small = route(TRACK_X);
	REQUIRE(short_small.complete);
	REQUIRE(bent_small.complete);
	const auto best_small = route();
	REQUIRE(best_small.complete);
	CHECK(best_small.path.back().tile == TileXY(23, 20));
	moving->gcache.cached_total_length = 72;
	const auto short_long = route(TRACK_RIGHT);
	const auto bent_long = route(TRACK_X);
	REQUIRE(short_long.complete);
	REQUIRE(bent_long.complete);
	CAPTURE(short_small.cost, bent_small.cost, short_long.cost, bent_long.cost);
	CHECK(short_long.cost - short_small.cost == 4000);
	CHECK(bent_small.cost - bent_long.cost == 800);
	const auto best = route();
	REQUIRE(best.complete);
	CHECK(best.path.back().tile == TileXY(21, 23));
	CHECK(best.cost == bent_long.cost);
	const auto pass = route(TRACK_X, beyond);
	REQUIRE(pass.complete);
	costs.rail_station_penalty = 37;
	CHECK(route(TRACK_X).cost == best.cost);
	CHECK(route(TRACK_X, beyond).cost - pass.cost == 5 * 37);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Diagonal station - stop once along a bent platform in either direction", "[diagonal-station]")
{
	std::vector<RailPlatformPosition> path;
	TileIndex tile = TileXY(20, 20);
	for (Trackdir td : {TRACKDIR_Y_SE, TRACKDIR_LEFT_S, TRACKDIR_X_SW, TRACKDIR_X_SW, TRACKDIR_RIGHT_S, TRACKDIR_Y_SE}) {
		const RailPlatformPosition p{tile, td};
		MakeRailStation(tile, _current_company, station->index, p.GetTrack() == TRACK_X ? Axis::X : Axis::Y, 0, RAILTYPE_RAIL);
		if (!IsDiagonalTrackdir(td)) SetDiagonalRailStationTracks(tile, TRACK_BIT_VERT, TRACK_BIT_VERT);
		path.push_back(p);
		tile = p.Next().tile;
	}
	if (GENERATE(false, true)) {
		std::reverse(path.begin(), path.end());
		for (auto &p : path) p = p.Reverse();
	}
	const auto mode = GENERATE(OrderStopLocation::NearEnd, OrderStopLocation::Middle, OrderStopLocation::FarEnd);
	moving->current_order.MakeGoToStation(station->index);
	moving->current_order.SetStopLocation(mode);
	moving->gcache.cached_total_length = 32;
	const int expected = mode == OrderStopLocation::NearEnd ? 28 : mode == OrderStopLocation::Middle ? 52 : 76;
	int progress = 0;
	for (const auto &p : path) {
		moving->tile = p.tile;
		moving->direction = TrackdirToDirection(p.td);
		moving->track = TrackToTrackBits(p.GetTrack());
		int remaining, total;
		CHECK(GetTrainStopLocation(station->index, p.tile, moving, false, &remaining, &total) == expected);
		REQUIRE(total == 80);
		CHECK(remaining == total - progress);
		GetNewVehiclePosResult gp{};
		VehicleEnterTileCoordinates(gp, ReverseDiagDir(TrackdirToExitdir(p.Reverse().td)), p.GetTrack());
		const auto delta = TileIndexDiffCByDir(moving->direction);
		for (int i = 0; i < p.PieceLength(); ++i, ++progress) {
			const auto result = VehicleEnterTile(moving, p.tile, gp.x + i * delta.x, gp.y + i * delta.y);
			CHECK(result.Test(VehicleEnterTileState::EnteredStation) == (progress == expected));
		}
	}
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Diagonal station - a continuous mixed blueprint joins locally", "[diagonal-station]")
{
	AutoRestoreBackup local(_local_company, _current_company);
	AutoRestoreBackup headless(_network_dedicated, true);
	AutoRestoreBackup distant(_settings_game.station.distant_join_stations, false);
	AutoRestoreBackup spread(_settings_game.station.station_spread, uint8_t{16});
	if (StationClass::GetClassCount() == 0) StationClass::Reset();
	Company *company = Company::Get(_current_company);
	company->avail_railtypes.Set(RAILTYPE_RAIL);
	company->clear_limit = 64U << 16;
	company->money = 100000;
	Town *town = Town::Create(TileXY(35, 35));
	RebuildTownKdtree();
	auto clear_town = scope_guard([&] {
		for (Station *st : Station::Iterate()) {
			if (st->town == town) st->town = nullptr;
		}
		_town_pool.CleanPool();
		RebuildTownKdtree();
	});

	const RailPlatformPosition first{TileXY(20, 20), GENERATE(TRACKDIR_UPPER_E, TRACKDIR_LEFT_S)};
	const auto end = first.Next().Next().Next();
	const auto approach = first.Reverse().Next();
	const Axis axis = DiagDirToAxis(TrackdirToExitdir(approach.Reverse().td));
	MakeRailStation(approach.tile, _current_company, station->index, axis, 0, RAILTYPE_RAIL);
	for (auto p = first; p.tile != end.tile; p = p.Next()) {
		const TrackBits bit = TrackToTrackBits(p.GetTrack());
		MakeRailStation(p.tile, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
		SetDiagonalRailStationTracks(p.tile, bit, bit);
	}
	const TileArea source(approach.tile, first.Next().Next().tile);
	const TileIndex target = TileXY(30, 30);
	const TileIndex unrelated = TileXY(29, 30);
	MakeRailStation(unrelated, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	BlueprintPasteData data;
	CopyAreaToBlueprint(source, data.blueprint);
	REQUIRE(data.blueprint.station_tiles.size() == 4);
	const auto pasted_result = Command<Commands::PasteBlueprint>::Do(DoCommandFlag::Execute, target, data);
	CAPTURE(pasted_result.GetErrorMessage().base());
	REQUIRE(pasted_result.Succeeded());
	const auto first_offset = data.blueprint.station_tiles.front().offset;
	const TileIndex first_pasted = TileAddXY(target, first_offset.x, first_offset.y);
	REQUIRE(IsRailStationTile(first_pasted));
	const StationID pasted = GetStationIndex(first_pasted);
	CHECK(pasted != station->index);
	for (const auto &piece : data.blueprint.station_tiles) {
		const TileIndex tile = TileAddXY(target, piece.offset.x, piece.offset.y);
		REQUIRE(IsRailStationTile(tile));
		CHECK(GetStationIndex(tile) == pasted);
	}
	CHECK(GetStationIndex(unrelated) == station->index);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Diagonal station - adjacent signal survives conversion and stays on its track", "[diagonal-station]")
{
	AutoRestoreBackup headless(_network_dedicated, true);
	AutoRestoreBackup spread(_settings_game.station.station_spread, uint8_t{32});
	AutoRestoreBackup distant(_settings_game.station.distant_join_stations, true);
	AutoRestoreBackup styles(_enabled_new_signal_styles_mask, uint16_t{1});
	const bool build_signal_first = GENERATE(true, false);
	const TileIndex tile = TileXY(20, 20);
	MakeRailNormal(tile, _current_company, TRACK_BIT_HORZ, RAILTYPE_RAIL);
	const auto build_signal = [&](Track track) {
		return CmdBuildSingleSignal(DoCommandFlag::Execute, tile, track, SignalType::PathOneWay, SignalVariant::Electric,
				0, 1, BuildSignalFlags::None, SignalCycleGroups{}, 0, SignalAlongTrackdir(TrackToTrackdir(track)));
	};
	if (build_signal_first) REQUIRE(build_signal(TRACK_LOWER).Succeeded());
	REQUIRE(CmdBuildDiagonalRailStation(DoCommandFlag::Execute, tile, tile, TRACK_UPPER, station->index, true).Succeeded());
	if (!build_signal_first) REQUIRE(build_signal(TRACK_LOWER).Succeeded());
	CHECK(build_signal(TRACK_UPPER).Failed());
	CHECK(HasPbsSignalOnTrackdir(tile, TRACKDIR_LOWER_E));
	CHECK_FALSE(HasSignalOnTrack(tile, TRACK_UPPER));
	CHECK(ScriptRail::GetRailStationDirection(tile) == ScriptRail::RAILTRACK_INVALID);
	CHECK(ScriptRail::GetRailStationPlatformTracks(tile) == ScriptRail::RAILTRACK_NW_NE);
	CHECK(ScriptRail::GetRailStationDirection(station->xy) == ScriptRail::RAILTRACK_NE_SW);
	CHECK(ScriptRail::GetRailStationPlatformTracks(station->xy) == ScriptRail::RAILTRACK_NE_SW);
	CHECK(GetSignalStateByTrackdir(tile, TRACKDIR_LOWER_E) == SignalState::Red);
	REQUIRE(TryReserveRailTrack(tile, TRACK_UPPER, false));
	REQUIRE(TryReserveRailTrack(tile, TRACK_LOWER, false));
	UnreserveRailTrack(tile, TRACK_UPPER);
	CHECK(GetReservedTrackbits(tile) == TRACK_BIT_LOWER);
	UnreserveRailTrack(tile, TRACK_LOWER);
	REQUIRE(CmdRemoveSingleSignal(DoCommandFlag::Execute, tile, TRACK_LOWER, RemoveSignalFlags::None).Succeeded());
	CHECK_FALSE(HasSignals(tile));
	REQUIRE(build_signal(TRACK_LOWER).Succeeded());
	REQUIRE(CmdRemoveDiagonalRailStation(DoCommandFlag::Execute, tile, tile, TRACK_UPPER, true).Succeeded());
	CHECK(IsPlainRailTile(tile));
	CHECK(HasPbsSignalOnTrackdir(tile, TRACKDIR_LOWER_E));
	CHECK_FALSE(HasSignalOnTrack(tile, TRACK_UPPER));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Diagonal station - preserves the rail heights across sloped platforms", "[diagonal-station]")
{
	AutoRestoreBackup headless(_network_dedicated, true);
	AutoRestoreBackup spread(_settings_game.station.station_spread, uint8_t{32});
	AutoRestoreBackup slopes(_settings_game.construction.build_on_slopes, true);
	AutoRestoreBackup distant(_settings_game.station.distant_join_stations, true);
	const TileIndex tile = TileXY(20, 20);
	SetTileHeight(tile, 1);
	SetTileHeight(TileAddXY(tile, 1, 0), 1);
	SetTileHeight(TileAddXY(tile, 0, 1), 1);
	const Slope slope = GetTileSlope(tile);
	Track track = INVALID_TRACK;
	for (Track candidate : SetTrackBitIterator(TRACK_BIT_HORZ | TRACK_BIT_VERT)) {
		if (GetRailFoundation(slope, TrackToTrackBits(candidate)) == Foundation::Leveled) {
			track = candidate;
			break;
		}
	}
	REQUIRE(track != INVALID_TRACK);
	MakeRailNormal(tile, _current_company, TrackToTrackBits(track), RAILTYPE_RAIL);
	const auto flags = DoCommandFlag::Execute;
	REQUIRE(CmdBuildDiagonalRailStation(flags, tile, tile, track, station->index, true).Succeeded());
	AutoRestoreBackup autoslope(_settings_game.construction.autoslope, true);
	AutoRestoreBackup map_height(_settings_game.construction.map_height_limit, uint8_t{16});
	Company::Get(_current_company)->terraform_limit = 16U << 16;
	const auto terraform = CmdTerraformLand(flags, TileAddXY(tile, 1, 1), SLOPE_N, true);
	CAPTURE(terraform.GetErrorMessage().base());
	CHECK(terraform.Succeeded());
	CHECK(IsDiagonalRailStationTile(tile));
	CHECK(GetTileMaxZ(tile) == 1);
	const TileIndex half = TileXY(24, 24);
	SetTileHeight(half, 1);
	MakeRailNormal(half, _current_company, TRACK_BIT_HORZ, RAILTYPE_RAIL);
	REQUIRE(GetRailFoundation(GetTileSlope(half), TRACK_BIT_HORZ) == HalftileFoundation(Corner::N));
	const auto upper_z = GetSlopePixelZ(TileX(half) * TILE_SIZE + 4, TileY(half) * TILE_SIZE + 4, true);
	const auto lower_z = GetSlopePixelZ(TileX(half) * TILE_SIZE + 12, TileY(half) * TILE_SIZE + 12, true);
	REQUIRE(upper_z == lower_z + TILE_HEIGHT);
	const RailPlatformPosition lower{half, TRACKDIR_LOWER_E};
	const auto next = lower.Next();
	MakeRailNormal(next.tile, _current_company, TrackToTrackBits(next.GetTrack()), RAILTYPE_RAIL);
	REQUIRE(GetTileSlope(next.tile) == SLOPE_FLAT);
	REQUIRE(CmdBuildDiagonalRailStation(flags, half, next.tile, lower.GetTrack(), station->index, true).Succeeded());
	CHECK(CmdBuildDiagonalRailStation(flags, half, half, TRACK_UPPER, station->index, true).Succeeded());
	CHECK(GetRailStationPlatformBits(half) == TRACK_BIT_HORZ);
	CHECK(GetSlopePixelZ(TileX(half) * TILE_SIZE + 4, TileY(half) * TILE_SIZE + 4, true) == upper_z);
	CHECK(GetSlopePixelZ(TileX(half) * TILE_SIZE + 12, TileY(half) * TILE_SIZE + 12, true) == lower_z);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Diagonal station - clearance agrees on both bridge construction orders", "[diagonal-station]")
{
	AutoRestoreBackup headless(_network_dedicated, true);
	AutoRestoreBackup slopes(_settings_game.construction.build_on_slopes, true);
	AutoRestoreBackup spread(_settings_game.station.station_spread, uint8_t{32});
	AutoRestoreBackup distant(_settings_game.station.distant_join_stations, true);
	AutoRestoreBackup bridge_spec(_bridge[0], AutoRestoreBackupNoNewValueTag{});
	AutoRestoreBackup replacement_spec(_bridge[1], AutoRestoreBackupNoNewValueTag{});
	AutoRestoreBackup bridge_height(_settings_game.construction.max_bridge_height, uint8_t{16});
	AutoRestoreBackup bridge_length(_settings_game.construction.max_bridge_length, uint16_t{16});
	Company *company = Company::Get(_current_company);
	company->avail_railtypes.Set(RAILTYPE_RAIL);
	company->clear_limit = 64U << 16;
	const bool bridge_first = GENERATE(true, false);
	const int scenario = GENERATE(0, 1, 2);
	const TileIndex tile = TileXY(20, 20);
	const TileIndex north = TileXY(17, 20);
	const TileIndex south = TileXY(23, 20);
	_bridge[0].avail_year = CalTime::Year{0};
	_bridge[0].min_length = 1;
	_bridge[0].max_length = 16;
	ClrBit(_bridge[0].ctrl_flags, BSCF_INVALID_PILLAR_FLAGS);
	std::ranges::fill(_bridge[0].pillar_flags, scenario == 2 ? BPPF_EDGE_NE : BPPF_ALL_CORNERS);
	for (TileIndex end : {north, south}) {
		for (TileIndex corner : TileArea(end, 2, 2)) SetTileHeight(corner, scenario == 1 ? 0 : 1);
	}
	MakeRailNormal(tile, _current_company, TRACK_BIT_UPPER, RAILTYPE_RAIL);
	auto build_bridge = [&](BridgeType type = 0) {
		return CmdBuildBridge(DoCommandFlag::Execute, south, north, TransportType::Rail, type, RAILTYPE_RAIL, BuildBridgeFlags::None);
	};
	auto build_platform = [&] {
		return CmdBuildDiagonalRailStation(DoCommandFlag::Execute, tile, tile, TRACK_UPPER, station->index, true);
	};
	if (bridge_first) {
		const auto result = build_bridge();
		CAPTURE(result.GetErrorMessage().base());
		REQUIRE(result.Succeeded());
	} else {
		REQUIRE(build_platform().Succeeded());
	}
	const CommandCost result = bridge_first ? build_platform() : build_bridge();
	CAPTURE(result.GetErrorMessage().base());
	if (scenario == 0) {
		REQUIRE(result.Succeeded());
		_bridge[1] = _bridge[0];
		++_bridge[1].speed;
		std::ranges::fill(_bridge[1].pillar_flags, BPPF_EDGE_NE);
		CHECK(build_bridge(1).GetErrorMessage() == STR_ERROR_BRIDGE_PILLARS_OBSTRUCT_STATION);
		std::ranges::fill(_bridge[1].pillar_flags, BPPF_ALL_CORNERS);
		CHECK(build_bridge(1).Succeeded());
	} else {
		REQUIRE(result.Failed());
		CHECK(result.GetErrorMessage() == (scenario == 1 ? STR_ERROR_BRIDGE_TOO_LOW_FOR_STATION : STR_ERROR_BRIDGE_PILLARS_OBSTRUCT_STATION));
	}
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Diagonal station - removing a platform ignores an occupied bare lane", "[diagonal-station]")
{
	AutoRestoreBackup headless(_network_dedicated, true);
	AutoRestoreBackup spread(_settings_game.station.station_spread, uint8_t{32});
	AutoRestoreBackup distant(_settings_game.station.distant_join_stations, true);
	const bool area = GENERATE(true, false);
	const bool keep_rail = GENERATE(true, false);
	const TileIndex tile = TileXY(20, 20);
	MakeRailNormal(tile, _current_company, TRACK_BIT_HORZ, RAILTYPE_RAIL);
	REQUIRE(CmdBuildDiagonalRailStation(DoCommandFlag::Execute, tile, tile, TRACK_UPPER, station->index, true).Succeeded());
	moving->tile = tile;
	moving->track = TRACK_BIT_LOWER;
	moving->x_pos = TileX(tile) * TILE_SIZE + 12;
	moving->y_pos = TileY(tile) * TILE_SIZE + 12;
	UpdateVehicleTileHash(moving, false);
	const CommandCost result = area ?
			CmdRemoveFromRailStation(DoCommandFlag::Execute, tile, tile, keep_rail) :
			CmdRemoveDiagonalRailStation(DoCommandFlag::Execute, tile, tile, TRACK_UPPER, keep_rail);
	REQUIRE(result.Succeeded());
	CHECK(IsPlainRailTile(tile));
	CHECK(GetTrackBits(tile) == (keep_rail ? TRACK_BIT_HORZ : TRACK_BIT_LOWER));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Diagonal station - a bare lane does not complete a via order or a coupling checkpoint", "[diagonal-station]")
{
	const bool on_platform = GENERATE(false, true);
	const TileIndex tile = TileXY(20, 20);
	MakeRailStation(tile, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	SetDiagonalRailStationTracks(tile, TRACK_BIT_HORZ, TRACK_BIT_UPPER);
	moving->tile = tile;
	moving->track = on_platform ? TRACK_BIT_UPPER : TRACK_BIT_LOWER;
	moving->direction = Direction::E;
	moving->last_station_visited = StationID::Invalid();
	moving->SetDestTile(station->xy);
	Order via;
	via.MakeGoToStation(station->index);
	via.SetNonStopType(ONSF_NO_STOP_AT_DESTINATION_STATION);
	moving->current_order = via;
	moving->orders = OrderList::Create(Order(via), moving);
	moving->primary_order = moving->orders->index;

	SECTION("via order") {
		Order stop;
		stop.MakeGoToStation(station->index);
		moving->orders->InsertOrderAt(std::move(stop), 1);
		ProcessOrders(moving);
		CHECK(moving->cur_real_order_index == (on_platform ? 1 : 0));
		CHECK(moving->current_order.GetNonStopType() == (on_platform ? ONSF_STOP_EVERYWHERE : ONSF_NO_STOP_AT_DESTINATION_STATION));
	}
	SECTION("ahead-of-time coupling check") {
		Order couple;
		couple.MakeGoToCouple();
		couple.SetCoupleCheckPoint(station->index);
		moving->orders->InsertOrderAt(std::move(couple), 1);
		bool at_checkpoint = false;
		TrainShouldWaitForCoupleAtCheckpoint(moving, &at_checkpoint);
		CHECK(at_checkpoint == on_platform);
	}
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Diagonal station - half pieces pay the same removal fee per platform length", "[diagonal-station]")
{
	AutoRestoreBackup clear_station(_price[Price::ClearStationRail], Money{50});
	AutoRestoreBackup clear_track(_price[Price::ClearRail], Money{-70});
	const TileIndex ordinary = TileXY(20, 20);
	MakeRailStation(ordinary, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	const RailPlatformPosition first{TileXY(22, 20), TRACKDIR_UPPER_E};
	const auto last = first.Next();
	for (auto p : {first, last}) {
		const TrackBits bit = TrackToTrackBits(p.GetTrack());
		MakeRailStation(p.tile, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
		SetDiagonalRailStationTracks(p.tile, bit, bit);
	}
	const auto normal = CmdRemoveFromRailStation({}, ordinary, ordinary, true);
	const auto area = CmdRemoveFromRailStation({}, first.tile, last.tile, true);
	const auto lane = CmdRemoveDiagonalRailStation({}, first.tile, last.tile, first.GetTrack(), true);
	REQUIRE(normal.Succeeded());
	REQUIRE(area.Succeeded());
	REQUIRE(lane.Succeeded());
	CHECK(normal.GetCost() == 120);
	CHECK(area.GetCost() == normal.GetCost());
	CHECK(lane.GetCost() == normal.GetCost());
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Diagonal station - staggered parallel platforms follow the selected track", "[diagonal-station]")
{
	AutoRestoreBackup headless(_network_dedicated, true);
	AutoRestoreBackup spread(_settings_game.station.station_spread, uint8_t{32});
	AutoRestoreBackup distant(_settings_game.station.distant_join_stations, true);
	const Trackdir td = GENERATE(TRACKDIR_UPPER_E, TRACKDIR_LEFT_S);
	const bool lay_parallel_first = GENERATE(true, false);
	Company::Get(_current_company)->avail_railtypes.Set(RAILTYPE_RAIL);
	const RailPlatformPosition start{TileXY(20, 20), td};
	const TrackBits parallel = td == TRACKDIR_UPPER_E ? TRACK_BIT_HORZ : TRACK_BIT_VERT;
	auto ahead = [](RailPlatformPosition p, int count) {
		while (count-- > 0) p = p.Next();
		return p;
	};
	const RailPlatformPosition shared = ahead(start, 2);
	const RailPlatformPosition short_start{shared.tile, NextTrackdir(shared.td)};
	CHECK(CmdBuildDiagonalRailStation({}, start.tile, start.tile, INVALID_TRACK, station->index, true).Failed());
	CHECK(CmdBuildDiagonalRailStation({}, start.tile, INVALID_TILE, start.GetTrack(), station->index, true).Failed());
	auto lay = [&](RailPlatformPosition first, int count, DoCommandFlags flags) {
		return CmdBuildRailroadTrack(flags | DoCommandFlag::Auto, ahead(first, count - 1).tile, first.tile, RAILTYPE_RAIL, first.GetTrack(), BuildRailTrackFlags::None, true);
	};
	REQUIRE(lay(start, 7, DoCommandFlag::Execute).Succeeded());
	if (lay_parallel_first) {
		REQUIRE(lay(short_start, 3, DoCommandFlag::Execute).Succeeded());
	}
	auto build = [&](RailPlatformPosition first, int count) {
		const TileIndex end = ahead(first, count - 1).tile;
		const auto quote = CmdBuildDiagonalRailStation({}, first.tile, end, first.GetTrack(), station->index, true);
		REQUIRE(quote.Succeeded());
		CHECK_FALSE(first.IsPlatform());
		const auto result = CmdBuildDiagonalRailStation(DoCommandFlag::Execute, first.tile, end, first.GetTrack(), station->index, true);
		REQUIRE(result.Succeeded());
		CHECK(result.GetCost() == quote.GetCost());
	};
	build(start, 7);
	CHECK(shared.IsPlatform());
	CHECK_FALSE(short_start.IsPlatform());
	if (!lay_parallel_first) {
		const auto quote = lay(short_start, 3, {});
		REQUIRE(quote.Succeeded());
		CHECK(GetRailStationTrackBits(shared.tile) == TrackToTrackBits(shared.GetTrack()));
		SetRailStationReservation(shared.tile, shared.GetTrack(), true);
		const auto result = lay(short_start, 3, DoCommandFlag::Execute);
		REQUIRE(result.Succeeded());
		CHECK(result.GetCost() == quote.GetCost());
		CHECK(GetStationReservationTrackBits(shared.tile) == TrackToTrackBits(shared.GetTrack()));
		CHECK_FALSE(short_start.IsPlatform());
		SetRailStationReservation(shared.tile, shared.GetTrack(), false);
	}
	CHECK(GetRailStationTrackBits(shared.tile) == parallel);
	build(short_start, 3);
	REQUIRE(shared.Count() == 7);
	REQUIRE(short_start.Count() == 3);
	CHECK(shared.CountAhead() == 5);
	CHECK(shared.Reverse().CountAhead() == 3);

	/* Coupling can nudge a vehicle across a piece boundary in either direction. */
	moving->tile = start.tile;
	moving->track = TrackToTrackBits(start.GetTrack());
	moving->direction = TrackdirToDirection(td);
	const int origin_x = TileX(start.tile) * TILE_SIZE + (parallel == TRACK_BIT_HORZ ? 3 : 11);
	const int origin_y = TileY(start.tile) * TILE_SIZE + (parallel == TRACK_BIT_HORZ ? 4 : 3);
	moving->x_pos = origin_x;
	moving->y_pos = origin_y;
	const auto step = TileIndexDiffCByDir(moving->direction);
	TrainMoveToPosition(moving, origin_x + 8 * step.x, origin_y + 8 * step.y);
	CHECK(moving->tile == start.Next().tile);
	CHECK(moving->GetVehicleTrackdir() == start.Next().td);
	TrainMoveToPosition(moving, origin_x, origin_y);
	CHECK(moving->GetVehicleTrackdir() == td);

	const auto enter = start.Reverse().Next().Reverse();
	MakeRailNormal(enter.tile, _current_company, TrackToTrackBits(enter.GetTrack()), RAILTYPE_RAIL);
	CFollowTrackRail follower(moving);
	REQUIRE(follower.Follow(enter.tile, enter.td));
	CHECK(follower.new_tile == ahead(start, 6).tile);
	CHECK(follower.new_td_bits == TrackdirToTrackdirBits(ahead(start, 6).td));
	CHECK(follower.tiles_skipped == 6);
	SetRailStationPlatformReservation(start.tile, start.td, true);
	CHECK(GetStationReservationTrackBits(shared.tile) == TrackToTrackBits(shared.GetTrack()));
	REQUIRE(TryReserveRailTrack(shared.tile, short_start.GetTrack(), false));
	SetRailStationPlatformReservation(start.tile, start.td, false);
	CHECK(GetStationReservationTrackBits(shared.tile) == TrackToTrackBits(short_start.GetTrack()));
	UnreserveRailTrack(shared.tile, short_start.GetTrack());

	waiting->tile = shared.tile;
	waiting->track = TrackToTrackBits(shared.GetTrack());
	waiting->direction = TrackdirToDirection(shared.td);
	UpdateVehicleTileHash(waiting, false);
	CHECK_FALSE(IsRailStationPlatformFree(moving, start.tile, start.td));
	CHECK(IsRailStationPlatformFree(moving, short_start.tile, short_start.td));
	CHECK(ResolveCoupleTargetStation(moving, ahead(short_start, 2).tile, ahead(short_start, 2).td, true) == nullptr);

	moving->current_order.MakeGoToStation(station->index);
	moving->current_order.SetStopLocation(OrderStopLocation::FarEnd);
	for (auto end : {ahead(start, 6), start.Reverse()}) {
		moving->tile = end.tile;
		moving->track = TrackToTrackBits(end.GetTrack());
		moving->direction = TrackdirToDirection(end.td);
		int remaining, total;
		int stop = GetTrainStopLocation(station->index, end.tile, moving, false, &remaining, &total);
		CHECK(total == 56);
		CHECK(remaining == 8);
		CHECK(stop == total - static_cast<int>(VEHICLE_LENGTH / 2));
		int x = end.GetTrack() == TRACK_LOWER || end.GetTrack() == TRACK_LEFT ? 8 : 0;
		int y = end.GetTrack() == TRACK_LOWER || end.GetTrack() == TRACK_RIGHT ? 8 : 0;
		for (int i = 0; i < 8; ++i) {
			const int wx = x + i;
			const int wy = y + (parallel == TRACK_BIT_HORZ ? 7 - i : i);
			const auto result = VehicleEnterTile(moving, end.tile, wx, wy);
			CHECK(result.Test(VehicleEnterTileState::EnteredStation) == (GetTrainStraightTrackOffset(moving->direction, wx, wy) == stop % 8));
		}
	}
	auto remove = [&](RailPlatformPosition first, int count, bool keep) {
		return CmdRemoveDiagonalRailStation(DoCommandFlag::Execute, first.tile, ahead(first, count - 1).tile, first.GetTrack(), keep);
	};
	CHECK(remove(shared, 1, true).Failed());
	REQUIRE(remove(short_start, 3, true).Succeeded());
	CHECK(shared.Count() == 7);
	CHECK_FALSE(short_start.IsPlatform());
	CHECK(GetRailStationTrackBits(shared.tile) == parallel);
	CHECK(GetStationIndex(shared.tile) == station->index);
	REQUIRE(CmdRemoveSingleRail(DoCommandFlag::Execute, shared.tile, short_start.GetTrack()).Succeeded());
	CHECK(shared.IsPlatform());
	CHECK(GetRailStationTrackBits(shared.tile) == TrackToTrackBits(shared.GetTrack()));
	CHECK(CmdRemoveSingleRail({}, shared.tile, shared.GetTrack()).Failed());
	REQUIRE(lay(short_start, 1, DoCommandFlag::Execute).Succeeded());
	/* Remove the first lane at a shared tile and also remove its rail.
	 * A single remaining secondary track must keep its electric rail type. */
	waiting->tile = station->xy;
	waiting->track = TRACK_BIT_X;
	UpdateVehicleTileHash(waiting, false);
	build(short_start, 3);
	SetSecondaryRailType(shared.tile, RAILTYPE_ELECTRIC);
	REQUIRE(remove(shared, 1, false).Succeeded());
	CHECK(GetRailStationPlatformBits(shared.tile) == TrackToTrackBits(short_start.GetTrack()));
	CHECK(GetRailStationTrackBits(shared.tile) == TrackToTrackBits(short_start.GetTrack()));
	CHECK(GetRailType(shared.tile) == RAILTYPE_ELECTRIC);
	CHECK(GetTileRailTypeByTrack(shared.tile, short_start.GetTrack()) == RAILTYPE_ELECTRIC);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Buried diagonal station - selected rail and station tile counts", "[diagonal-station]")
{
	AutoRestoreBackup headless(_network_dedicated, true);
	AutoRestoreBackup spread(_settings_game.station.station_spread, uint8_t{32});
	AutoRestoreBackup distant(_settings_game.station.distant_join_stations, false);
	AutoRestoreBackup buried_tracks(_buried_tracks, BuriedTrackMap{});
	constexpr int16_t level = -1;
	const RailPlatformPosition first{TileXY(13, 10), TRACKDIR_UPPER_E};
	const auto middle = first.Next();
	const auto last = middle.Next();
	const auto label = FlattenNewGRFLabel(GetRailTypeInfo(RAILTYPE_RAIL)->label);
	Company *company = Company::Get(_current_company);
	company->avail_railtypes.Set(RAILTYPE_RAIL);
	const auto initial_count = company->infrastructure.station;
	for (const auto part : {first, middle, last}) {
		_buried_tracks.emplace(std::pair{int(level), part.tile}, BuriedTrack{part.tile, level, label, TRACK_BIT_HORZ, _current_company.base()});
	}
	const Track bypass = TrackdirToTrack(NextTrackdir(first.td));
	const auto signal = TrackdirToTrackdirBits(TrackToTrackdir(bypass));
	_buried_tracks.at({level, first.tile}).signals = signal;

	const auto id = station->index;
	auto build = [&](RailPlatformPosition p, TileIndex end) {
		return CmdBuriedFacility(DoCommandFlag::Execute, p.tile, end, level, Axis::X, STAT_CLASS_DFLT, 0, RAILTYPE_RAIL, id, true, p.GetTrack());
	};
	REQUIRE(build(first, last.tile).Succeeded());
	CHECK(company->infrastructure.station == initial_count + 3);
	CHECK(GetBuriedPlatformLength(level, middle, id.base()) == 3 * (TILE_SIZE / 2));
	CHECK_FALSE(GetBuriedPlatformPosition(UndergroundRouteStep{first.tile, TrackToTrackdir(bypass), level, level}, id.base()).has_value());

	const RailPlatformPosition other{last.tile, NextTrackdir(last.td)};
	REQUIRE(build(other, other.tile).Succeeded());
	CHECK(company->infrastructure.station == initial_count + 3);
	REQUIRE(CmdRemoveBuriedFacility(DoCommandFlag::Execute, first.tile, level, false, last.tile, false, first.GetTrack()).Succeeded());
	CHECK(company->infrastructure.station == initial_count + 1);
	CHECK(_buried_tracks.at({level, first.tile}).bits == TrackToTrackBits(bypass));
	CHECK(_buried_tracks.at({level, first.tile}).signals == signal);
	CHECK(IsBuriedPlatformPosition(level, other, id.base()));

	REQUIRE(CmdRemoveBuriedFacility(DoCommandFlag::Execute, other.tile, level, false, other.tile, true, other.GetTrack()).Succeeded());
	CHECK(company->infrastructure.station == initial_count);
	CHECK(_buried_tracks.at({level, other.tile}).bits == TrackToTrackBits(other.GetTrack()));
	CHECK(station->train_station.Contains(station->xy));
	CHECK_FALSE(station->buried_levels.contains(level));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Buried station bulldozer - whole selected level and platform tracks only", "[buried-station-clear]")
{
	AutoRestoreBackup headless(_network_dedicated, true);
	AutoRestoreBackup local(_local_company, OWNER_NONE);
	AutoRestoreBackup spread(_settings_game.station.station_spread, uint8_t{32});
	AutoRestoreBackup distant(_settings_game.station.distant_join_stations, true);
	AutoRestoreBackup buried_tracks(_buried_tracks, BuriedTrackMap{});
	AutoRestoreBackup buried_roads(_buried_roads, BuriedRoadMap{});
	AutoRestoreBackup corners(_underground_corners, decltype(_underground_corners){});
	AutoRestoreBackup reservations(_underground_reservations, UndergroundReservations{});
	AutoRestoreBackup clear_station(_price[Price::ClearStationRail], Money{50});
	AutoRestoreBackup clear_rail(_price[Price::ClearRail], Money{70});
	AutoRestoreBackup clear_signals(_price[Price::ClearSignals], Money{30});
	constexpr int16_t level = -2, lower = -4;
	const RailPlatformPosition first{TileXY(13, 10), TRACKDIR_UPPER_E};
	const auto next = first.Next(), last = next.Next();
	const TileIndex road = TileXY(16, 11), approach = TileXY(17, 11), remote = TileXY(18, 11), remote_end = TileXY(19, 11);
	const auto id = station->index;
	const auto surface = station->xy;
	Company *company = Company::Get(_current_company);
	company->avail_railtypes.Set(RAILTYPE_RAIL);
	if (StationClass::GetClassCount() == 0) StationClass::Reset();
	if (GetRailTypeInfo(RAILTYPE_RAIL)->label.Empty()) ResetRailTypes();
	const auto label = FlattenNewGRFLabel(GetRailTypeInfo(RAILTYPE_RAIL)->label);
	auto lay = [&](int16_t z, TileIndex tile, TrackBits bits) {
		_buried_tracks.emplace(std::pair{int(z), tile}, BuriedTrack{tile, z, label, static_cast<uint8_t>(bits), company->index.base()});
	};
	for (const auto &p : {first, next, last}) lay(level, p.tile, TRACK_BIT_HORZ);
	for (TileIndex tile : {approach, remote, remote_end}) lay(level, tile, TRACK_BIT_X);
	lay(lower, first.tile, TRACK_BIT_X);
	_buried_roads.emplace(std::pair{int(level), road}, BuriedRoad{road, level, ROAD_X.base(), company->index.base(), to_underlying(ROADTYPE_ROAD)});

	const auto initial_count = company->infrastructure.station;
	auto build = [&](TileIndex start, TileIndex end, int16_t z, Track track) {
		return CmdBuriedFacility(DoCommandFlag::Execute, start, end, z, Axis::X, STAT_CLASS_DFLT, 0, RAILTYPE_RAIL, id, true, track);
	};
	REQUIRE(build(first.tile, last.tile, level, first.GetTrack()).Succeeded());
	REQUIRE(build(last.tile, last.tile, level, TrackdirToTrack(NextTrackdir(last.td))).Succeeded());
	REQUIRE(build(remote, remote_end, level, INVALID_TRACK).Succeeded());
	REQUIRE(build(first.tile, first.tile, lower, INVALID_TRACK).Succeeded());
	const Trackdir bypass = NextTrackdir(first.td);
	const auto signal = TrackdirToTrackdirBits(bypass);
	_buried_tracks.at({level, first.tile}).signals = signal;
	REQUIRE(_underground_reservations.Restore(moving->index, {{first.tile, bypass, level, level}}, 0));
	/* A locally lowered cut exposes the actual platform below the selected slice. */
	constexpr int16_t cut = level + 1;
	const TileArea selected(first.tile, next.tile);
	for (TileIndex corner : TileArea(selected.tile, selected.w + 1, selected.h + 1)) _underground_corners.emplace(std::pair{int(cut), corner}, level);
	auto clear = [&](DoCommandFlags flags, TileIndex end) { return CmdClearBuriedArea(flags, end, first.tile, cut, false); };
	auto check_unchanged = [&] {
		for (TileIndex tile : {first.tile, next.tile, last.tile, remote, remote_end}) CHECK(_buried_tracks.at({level, tile}).facility == id.base());
		CHECK(company->infrastructure.station == initial_count + 6);
	};

	_buried_tracks.at({level, remote}).owner = OWNER_NONE.base();
	CHECK(clear(DoCommandFlag::Execute, first.tile).GetErrorMessage() == STR_ERROR_OWNED_BY);
	check_unchanged();
	_buried_tracks.at({level, remote}).owner = company->index.base();

	const std::vector<UndergroundRouteStep> route{{approach, TRACKDIR_X_SW, level, level}, {remote, TRACKDIR_X_SW, level, level}};
	for (size_t end : {1, 2}) {
		/* The distant platform blocks clearing both when reserved and when only planned. */
		REQUIRE(_underground_reservations.Restore(waiting->index, route, 0, end));
		CHECK(clear(DoCommandFlag::Execute, first.tile).GetErrorMessage() == STR_ERROR_TRAIN_IN_THE_WAY);
		check_unchanged();
		REQUIRE(_underground_reservations.ReleaseThrough(waiting->index, route.size()));
	}

	const auto estimate = clear({}, next.tile); // Two touched tiles must not charge for the same floor twice.
	REQUIRE(estimate.Succeeded());
	CHECK(estimate.GetCost() == Money{6 * (50 + 70)});
	check_unchanged();
	const auto result = clear(DoCommandFlag::Execute, first.tile);
	REQUIRE(result.Succeeded());
	CHECK(result.GetCost() == estimate.GetCost());
	CHECK(company->infrastructure.station == initial_count + 1);
	CHECK_FALSE(station->buried_levels.contains(level));
	CHECK(station->buried_levels.contains(lower));
	CHECK(station->facilities.Test(StationFacility::Train));
	CHECK(GetStationIndex(surface) == id);
	CHECK(_buried_tracks.at({lower, first.tile}).facility == id.base());
	CHECK(_buried_roads.contains({level, road}));
	CHECK(_buried_tracks.at({level, approach}).bits == TRACK_BIT_X);
	CHECK_FALSE(_buried_tracks.contains({level, last.tile}));
	CHECK_FALSE(_buried_tracks.contains({level, remote}));
	CHECK_FALSE(_buried_tracks.contains({level, remote_end}));
	CHECK(_buried_tracks.at({level, next.tile}).facility == UINT16_MAX);
	const auto &remaining = _buried_tracks.at({level, first.tile});
	CHECK(remaining.facility == UINT16_MAX);
	CHECK(remaining.bits == TrackToTrackBits(TrackdirToTrack(bypass)));
	CHECK(remaining.signals == signal);
	CHECK(_underground_reservations.IsDirectionReserved(first.tile, level, bypass));
}

class BuriedTrainMovementFixture : public CoupleBlockingPartnerFixture {
protected:
	static constexpr int16_t level = -2;
	AutoRestoreBackup<bool> headless{_network_dedicated, true};
	AutoRestoreBackup<BuriedTrackMap> tracks{_buried_tracks, BuriedTrackMap{}};
	AutoRestoreBackup<UndergroundReservations> reservations{_underground_reservations, UndergroundReservations{}};
	/* Unloaded settings are zero; the stuck timeout divides by this. */
	AutoRestoreBackup<uint8_t> pbs_wait{_settings_game.pf.wait_for_pbs_path, 20};

	TileIndex PlaceBuried(Train *train, uint x, int offset, StationID platform = StationID::Invalid(), uint y = 10)
	{
		if (GetRailTypeInfo(RAILTYPE_RAIL)->label.Empty()) ResetRailTypes();
		const TileIndex tile = TileXY(x, y);
		const auto label = FlattenNewGRFLabel(GetRailTypeInfo(RAILTYPE_RAIL)->label);
		auto &rail = _buried_tracks.emplace(std::pair{int(level), tile}, BuriedTrack{tile, level, label, TRACK_BIT_X, _current_company.base()}).first->second;
		rail.facility = platform.base();
		/* Leave the logical tile (and hash entry) at a remote mouth. */
		train->x_pos = x * TILE_SIZE + offset;
		train->y_pos = y * TILE_SIZE + TILE_SIZE / 2;
		train->z_pos = level * int(TILE_HEIGHT);
		train->vehstatus.Set(VehState::Hidden);
		train->flags.Set(VehicleRailFlag::OnBuriedTrack);
		train->cur_speed = 0;
		REQUIRE(_underground_reservations.Restore(train->index, {{tile, TRACKDIR_X_SW, level, level}}, 0));
		return tile;
	}
};

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Buried couple - follow the physical track and level through a parallel turn", "[couple-parallel][underground-movement]")
{
	const bool vertical = GENERATE(true, false);
	const uint y = vertical ? 9 : 11;
	AutoRestoreBackup acceleration(_settings_game.vehicle.train_acceleration_model, AccelerationModel::Original);
	AutoRestoreBackup<uint8_t> braking(_settings_game.vehicle.train_braking_model, GENERATE(TBM_ORIGINAL, TBM_REALISTIC));
	GameRandomSeedChecker random_checker;
	ClearCoupleSearchLastFail();
	waiting->vcache.cached_max_speed = 160;
	moving->gcache.cached_max_track_speed = 120;
	moving->gcache.cached_weight = 100;
	moving->gcache.cached_power = 1000;
	moving->acceleration = 8;
	moving->tcache.cached_deceleration = 4;
	moving->tcache.cached_uncapped_decel = 4;
	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) moving->tcache.cached_tflags |= TCF_RL_BRAKING;
	AutoRestoreBackup search_nodes(_settings_game.pf.yapf.max_search_nodes, uint32_t{2048});
	const TileIndex start = PlaceBuried(moving, 23, TILE_SIZE / 2, StationID::Invalid(), y);
	const TileIndex goal = PlaceBuried(waiting, 26, TILE_SIZE / 2, station->index);
	station->buried_level = level;
	station->buried_levels.insert(level);
	station->train_station.Add(goal);
	moving->orders = OrderList::Create(Order(moving->current_order), moving);
	moving->primary_order = moving->orders->index;
	moving->couple_target = waiting->index;
	ClaimCoupleTarget(moving, waiting, 0);
	REQUIRE(GetCoupleClaimant(waiting) == moving);

	const auto label = _buried_tracks.at({level, start}).label;
	const TileIndex shared = TileXY(24, 10);
	const Trackdir turn = vertical ? TRACKDIR_RIGHT_S : TRACKDIR_UPPER_W;
	const Trackdir approach = vertical ? TRACKDIR_LEFT_S : TRACKDIR_LOWER_W;
	auto lay = [&](TileIndex tile, int16_t z, TrackBits bits) {
		_buried_tracks.emplace(std::pair{int(z), tile}, BuriedTrack{tile, z, label, static_cast<uint8_t>(bits), _current_company.base()});
	};
	lay(TileXY(24, y), level, TRACK_BIT_X | TrackToTrackBits(TrackdirToTrack(turn)));
	const bool turnout = GENERATE(false, true);
	const TrackBits parallel = vertical ? TRACK_BIT_VERT : TRACK_BIT_HORZ;
	lay(shared, level, turnout ? (parallel | TRACK_BIT_Y) : parallel);
	lay(TileXY(25, 10), level, TRACK_BIT_CROSS);

	UndergroundRouteStep occupied{shared, turn, level, level};
	bool blocked = false;
	SECTION("other half of the same tile") {}
	SECTION("same track at a different height") {
		occupied = {shared, approach, level - 2, level - 2};
		lay(shared, level - 2, TrackToTrackBits(TrackdirToTrack(approach)));
	}
	SECTION("same track at the same height") {
		occupied.direction = approach;
		blocked = true;
	}
	SECTION("crossing at the same height") {
		occupied = {TileXY(25, 10), TRACKDIR_Y_SE, level, level};
		blocked = true;
	}

	Train *other = MakeTrain();
	other->SetFrontEngine();
	other->owner = _current_company;
	Place(other, TileX(occupied.tile));
	other->track = TrackToTrackBits(TrackdirToTrack(occupied.direction));
	other->direction = TrackdirToDirection(occupied.direction);
	other->z_pos = occupied.entry_level * int(TILE_HEIGHT);
	other->vehstatus.Set(VehState::Hidden);
	other->flags.Set(VehicleRailFlag::OnBuriedTrack);
	REQUIRE(_underground_reservations.Restore(other->index, {occupied}, 0));
	REQUIRE(GetTrainBuriedPosition(other).has_value());
	REQUIRE(GetTrainBuriedPosition(moving).has_value());
	REQUIRE(GetTrainBuriedPosition(waiting).has_value());
	REQUIRE(GetBuriedPlatformPosition(*GetTrainBuriedPosition(waiting), station->index.base()).has_value());
	REQUIRE(GetBuriedCoupleContactEnds(moving).size() == 1);
	CAPTURE(vertical, turnout, blocked, _settings_game.vehicle.train_braking_model);
	const auto &claims = _underground_reservations.Claims();
	if (blocked) {
		CHECK_FALSE(ExtendUndergroundStationJourney(moving));
		CHECK(claims.at(moving->index).end == 1);
		CHECK(GetCoupleClaimant(waiting) == moving);
	} else {
		REQUIRE(ExtendUndergroundStationJourney(moving));
		const auto &route = claims.at(moving->index);
		REQUIRE(route.end >= 3);
		CHECK(route.route[2].tile == shared);
		CHECK(route.route[2].direction == approach);
		for (int i = 0; i < 1024 && waiting->Primary() != moving; ++i) REQUIRE(moving->Tick());
		CAPTURE(moving->x_pos, moving->y_pos, moving->cur_speed);
		CHECK(waiting->Primary() == moving);
		CHECK_FALSE(claims.contains(waiting->index));
	}
	REQUIRE(claims.contains(other->index));
	CHECK(_underground_reservations.IsDirectionReserved(occupied.tile, occupied.entry_level, occupied.direction));
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Buried train couples at the actual buffer despite the distant portal hash", "[underground-movement]")
{
	PlaceBuried(moving, 24, TILE_SIZE - 1);
	PlaceBuried(waiting, 25, VEHICLE_LENGTH - 1, station->index);
	moving->orders = OrderList::Create(Order(moving->current_order), moving);
	moving->primary_order = moving->orders->index;
	moving->couple_target = waiting->index;
	waiting->couple_claimant = moving->index;
	REQUIRE(GetCoupleClaimant(waiting) == moving);
	REQUIRE(VehiclesNearTileXY<VehicleType::Train>(moving->x_pos, moving->y_pos, VEHICLE_LENGTH).begin() ==
			VehiclesNearTileXY<VehicleType::Train>(moving->x_pos, moving->y_pos, VEHICLE_LENGTH).end());

	for (int i = 0; i < 32 && waiting->Primary() != moving; ++i) REQUIRE(moving->Tick());
	CHECK(waiting->Primary() == moving);
	CHECK_FALSE(_underground_reservations.Claims().contains(waiting->index));
	CHECK(waiting->x_pos - moving->x_pos == VEHICLE_LENGTH);
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Buried waypoint - hold a coupling checkpoint on the occupied layer", "[checkpoint-slot][buried-waypoint]")
{
	enum class Arrival { Via, ShortVia, Stop, Reverse };
	const auto arrival = GENERATE(Arrival::Via, Arrival::ShortVia, Arrival::Stop, Arrival::Reverse);
	AutoRestoreBackup<uint8_t> braking(_settings_game.vehicle.train_braking_model, GENERATE(TBM_ORIGINAL, TBM_REALISTIC));
	CAPTURE(_settings_game.vehicle.train_braking_model);
	CAPTURE(static_cast<int>(arrival));
	AutoRestoreBackup acceleration(_settings_game.vehicle.train_acceleration_model, AccelerationModel::Original);
	const TileIndex approach = PlaceBuried(moving, 24, TILE_SIZE - 1);
	const TileIndex marker = TileXY(25, 10);
	const TileIndex runout = TileXY(26, 10);
	const TileIndex occupied = PlaceBuried(waiting, 27, TILE_SIZE / 2);
	waiting->current_order.Free();
	const auto label = _buried_tracks.at({level, approach}).label;
	for (TileIndex tile : {marker, runout}) {
		_buried_tracks.emplace(std::pair{int(level), tile}, BuriedTrack{tile, level, label, TRACK_BIT_X, _current_company.base()});
	}
	auto *wp = Waypoint::Create(marker);
	wp->owner = _current_company;
	wp->facilities.Set(StationFacility::Train);
	wp->train_station = TileArea(marker, 1, 1);
	wp->buried_level = level;
	wp->buried_levels.insert(level);
	_buried_tracks.at({level, marker}).facility = wp->index.base();

	REQUIRE(_underground_reservations.ReleaseThrough(moving->index, 1));
	std::vector<UndergroundRouteStep> route{
			{approach, TRACKDIR_X_SW, level, level}, {marker, TRACKDIR_X_SW, level, level},
			{runout, TRACKDIR_X_SW, level, level}};
	if (arrival == Arrival::Via) {
		/* A rolling probe stops at the normal marker. With three units the rear
		 * still occupies the approach there; a single unit clears it. */
		const TileIndex before = TileXY(23, 10);
		_buried_tracks.emplace(std::pair{int(level), before}, BuriedTrack{before, level, label, TRACK_BIT_X, _current_company.base()});
		route.insert(route.begin(), UndergroundRouteStep{before, TRACKDIR_X_SW, level, level});
		Train *last = moving;
		for (int i = 0; i < 2; ++i) {
			Train *rear = MakeTrain();
			rear->owner = moving->owner;
			rear->tile = moving->tile;
			rear->direction = moving->direction;
			rear->x_pos = last->x_pos - int(VEHICLE_LENGTH);
			rear->y_pos = moving->y_pos;
			rear->z_pos = moving->z_pos;
			rear->vehstatus.Set(VehState::Hidden);
			rear->flags.Set(VehicleRailFlag::OnBuriedTrack);
			last->SetNext(rear);
			rear->SetPrimary(moving);
			last = rear;
		}
		moving->gcache.cached_total_length = 3 * VEHICLE_LENGTH;
	}
	REQUIRE(_underground_reservations.Restore(moving->index, route, 0));
	Order probe, couple(moving->current_order);
	probe.MakeGoToWaypoint(wp->index);
	probe.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
	if (arrival == Arrival::Reverse) probe.SetWaypointFlags({OrderWaypointFlag::Reverse});
	if (arrival == Arrival::Stop) probe.SetWaypointFlags({OrderWaypointFlag::Stop});
	couple.SetCoupleCheckPoint(wp->index);
	moving->orders = OrderList::Create(Order(probe), moving);
	moving->orders->InsertOrderAt(std::move(couple), 1);
	moving->primary_order = moving->orders->index;
	moving->current_order = probe;
	moving->dest_tile = marker;
	moving->gcache.cached_weight = 100;
	moving->gcache.cached_power = 1000;
	moving->gcache.cached_max_track_speed = 120;
	moving->cur_speed = 18;
	moving->acceleration = 8;
	moving->tcache.cached_deceleration = 100;
	moving->tcache.cached_uncapped_decel = 100;
	moving->tcache.cached_max_curve_speed = 120;

	bool rolling = false;
	for (int i = 0; i < 250 && !IsWaitingAtCoupleCheckpoint(moving); ++i) {
		REQUIRE(moving->Tick());
		if (arrival != Arrival::Via && arrival != Arrival::ShortVia) continue;
		if (TileVirtXY(moving->x_pos, moving->y_pos) != marker) continue;
		if (moving->cur_speed > 0) rolling = true;
		const Train *last = moving->GetMovingBack();
		const int rear = last->x_pos - (last->gcache.cached_veh_length + 1) / 2;
		const auto &path = _underground_reservations.Claims().at(moving->index);
		REQUIRE(path.first < path.end);
		CHECK(path.route[path.first].tile == TileVirtXY(rear, last->y_pos));
	}
	CAPTURE(moving->x_pos, moving->cur_speed, moving->reverse_distance, int(moving->current_order.GetType()));
	REQUIRE(IsWaitingAtCoupleCheckpoint(moving));
	const auto held = moving->x_pos;
	for (int i = 0; i < 64; ++i) REQUIRE(moving->Tick());
	CHECK(moving->x_pos == held);
	CHECK(IsWaitingAtCoupleCheckpoint(moving));
	CHECK((moving->GetMovingFront()->GetMovingDirection() == Direction::NE) == (arrival == Arrival::Reverse));
	const auto &claim = _underground_reservations.Claims().at(moving->index);
	/* Never trim the approach while the rear occupies it, retain an empty
	 * approach after clearance, or keep the unused route beyond the nose. */
	if (arrival == Arrival::Via || arrival == Arrival::ShortVia) {
		CHECK(rolling);
		CHECK(held == 26 * TILE_SIZE - int(VEHICLE_LENGTH) / 2);
	}
	REQUIRE(claim.end > claim.first);
	CHECK(claim.route[claim.end - 1].tile == TileVirtXY(held, moving->y_pos));
	if (arrival == Arrival::Via) CHECK(claim.route[claim.first].tile == approach);
	if (arrival == Arrival::ShortVia) CHECK(claim.route[claim.first].tile == marker);
	CHECK(_underground_reservations.Claims().at(waiting->index).route.front().tile == occupied);
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Buried station - select the departure end after coupling before reserving", "[buried-couple-exit]")
{
	const bool behind = GENERATE(false, true);
	const bool overhang = GENERATE(false, true);
	CAPTURE(behind, overhang);
	AutoRestoreBackup allowed(_settings_game.difficulty.train_flip_reverse_allowed, TrainFlipReversingAllowed::All);

	const TileIndex first = PlaceBuried(moving, 24, TILE_SIZE - 1, overhang ? StationID::Invalid() : station->index);
	const TileIndex second = PlaceBuried(waiting, 25, VEHICLE_LENGTH - 1, station->index);
	const auto label = _buried_tracks.at({level, first}).label;
	if (!overhang) station->train_station.Add(first);
	station->train_station.Add(second);
	station->buried_level = level;
	station->buried_levels.insert(level);
	const TileIndex goal = TileXY(behind ? 16 : 33, 10);
	auto *destination = Station::Create(goal);
	destination->owner = _current_company;
	destination->facilities.Set(StationFacility::Train);
	destination->train_station = TileArea(goal, 1, 1);
	destination->buried_level = level;
	destination->buried_levels.insert(level);
	for (uint x = 14; x <= 35; ++x) {
		const auto tile = TileXY(x, 10);
		if (tile == first || tile == second) continue;
		auto &rail = _buried_tracks.emplace(std::pair{int(level), tile}, BuriedTrack{tile, level, label, TRACK_BIT_X, _current_company.base()}).first->second;
		if (x == 21 || x == 28) rail.signals = TrackdirToTrackdirBits(x == 21 ? TRACKDIR_X_NE : TRACKDIR_X_SW);
		if (tile == goal) rail.facility = destination->index.base();
	}

	Order next;
	next.MakeGoToStation(destination->index);
	moving->orders = OrderList::Create(Order(moving->current_order), moving);
	moving->orders->InsertOrderAt(Order(next), 1);
	moving->primary_order = moving->orders->index;
	moving->couple_target = waiting->index;
	waiting->couple_claimant = moving->index;
	waiting->couple_claim_cost = 37;
	for (int i = 0; i < 32 && waiting->Primary() != moving; ++i) REQUIRE(moving->Tick());
	REQUIRE(waiting->Primary() == moving);
	CHECK(moving->couple_target == VehicleID::Invalid());
	CHECK(waiting->couple_claimant == VehicleID::Invalid());
	CHECK(waiting->couple_claim_cost == 0);
	CHECK_FALSE(_underground_reservations.Claims().contains(waiting->index));
	REQUIRE(moving->current_order.IsType(OT_GOTO_STATION));
	CHECK(moving->current_order.GetDestination() == destination->index);
	CHECK(TrainFitStation(moving->First()) == !overhang);
	/* Compare physical positions. The join can change the primary and may
	 * finish its reversal before the end of the tick. */
	const auto start = moving->x_pos + waiting->x_pos;
	for (int i = 0; i < 64 && moving->x_pos + waiting->x_pos == start; ++i) REQUIRE(moving->Tick());
	const auto distance = moving->x_pos + waiting->x_pos - start;
	CAPTURE(distance, moving->x_pos, waiting->x_pos, moving->cur_speed);
	CHECK((behind ? -distance : distance) > 0);
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Buried station - a reversing consist fits the same platform as on the surface", "[buried-stop-fit]")
{
	const bool backwards = GENERATE(false, true);
	CAPTURE(backwards);
	const TileIndex platform = PlaceBuried(moving, 24, 0, station->index);
	station->train_station.Add(platform);
	station->buried_level = level;
	station->buried_levels.insert(level);
	const auto label = _buried_tracks.at({level, platform}).label;
	const auto td = backwards ? TRACKDIR_X_NE : TRACKDIR_X_SW;
	const TileIndex before = TileXY(backwards ? 25 : 23, 10);
	const TileIndex after = TileXY(backwards ? 23 : 25, 10);
	for (TileIndex tile : {before, after}) {
		_buried_tracks.emplace(std::pair{int(level), tile}, BuriedTrack{tile, level, label, TRACK_BIT_X, _current_company.base()});
	}
	REQUIRE(_underground_reservations.ReleaseThrough(moving->index, 1));
	const std::vector<UndergroundRouteStep> route{
		{before, td, level, level}, {platform, td, level, level}, {after, td, level, level}};
	REQUIRE(_underground_reservations.Restore(moving->index, route, 0));

	/* Two short end pieces and two intermediate parts exactly fill one tile. */
	Train *part = moving;
	for (const auto &[offset, length] : {std::pair{0, 2}, {4, 6}, {10, 6}, {14, 2}}) {
		if (offset != 0) {
			Train *next = MakeTrain();
			part->SetNext(next);
			part = next;
			part->SetPrimary(moving);
		}
		part->owner = moving->owner;
		part->tile = moving->tile;
		part->direction = Direction::SW;
		part->track = TRACK_BIT_X;
		part->x_pos = 24 * TILE_SIZE + (backwards ? 17 : 12) - offset;
		part->y_pos = moving->y_pos;
		part->z_pos = moving->z_pos;
		part->gcache.cached_veh_length = length;
		part->vehicle_flags.Set(VehicleFlag::DrivingBackwards, backwards);
		part->vehstatus.Set(VehState::Hidden);
		part->flags.Set(VehicleRailFlag::OnBuriedTrack);
	}
	moving->gcache.cached_total_length = TILE_SIZE;
	moving->gcache.cached_weight = 100;
	moving->gcache.cached_power = 1000;
	moving->gcache.cached_max_track_speed = 120;
	moving->tcache.cached_deceleration = 100;
	moving->tcache.cached_uncapped_decel = 100;
	moving->tcache.cached_max_curve_speed = 120;
	moving->current_order.MakeGoToStation(station->index);
	moving->orders = OrderList::Create(Order(moving->current_order), moving);
	moving->primary_order = moving->orders->index;
	moving->cur_speed = 6;
	moving->acceleration = 8;
	Train *front = moving->GetMovingFront();
	int ahead, length;
	const int expected = GetTrainStopLocation(station->index, station->xy, front, false, &ahead, &length, td);
	REQUIRE(length == TILE_SIZE);
	for (int tick = 0; tick < 128 && moving->last_station_visited != station->index; ++tick) REQUIRE(moving->Tick());
	REQUIRE(moving->last_station_visited == station->index);
	const int x = front->x_pos - 24 * TILE_SIZE;
	CHECK((backwards ? length - 1 - x : x) == expected);
	CHECK(TrainFitStation(moving));
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Buried train held at its last reserved pixel is stuck like one at a red signal", "[underground-movement]")
{
	PlaceBuried(moving, 24, TILE_SIZE - 1);
	bool stuck = true;
	SECTION("blocked path") { moving->orders = OrderList::Create(Order(moving->current_order), moving); }
	SECTION("force proceed is not reported as stuck") {
		moving->orders = OrderList::Create(Order(moving->current_order), moving);
		moving->force_proceed = TFP_SIGNAL;
		stuck = false;
	}
	/* A tick restores the current order from the list, so only a train without any has none. */
	SECTION("train without an order list is not reported as stuck") { moving->current_order.Free(); stuck = false; }
	for (int i = 0; i < 4; ++i) {
		REQUIRE(moving->Tick());
		CHECK(moving->cur_speed == 0);
		CHECK(moving->flags.Test(VehicleRailFlag::Stuck) == stuck);
	}
	/* A retry on the native cadence finds the same hold and keeps the flag. */
	for (int i = 0; i < _settings_game.pf.path_backoff_interval + 2; ++i) REQUIRE(moving->Tick());
	CHECK(moving->flags.Test(VehicleRailFlag::Stuck) == stuck);
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "PBS - retain the previous underground indication on a braking-distance retry", "[buried-signal-history]")
{
	enum class Indication { Normal, Short, Opposite, Missing, Occupied };
	const auto indication = GENERATE(Indication::Normal, Indication::Short, Indication::Opposite, Indication::Missing, Indication::Occupied);
	CAPTURE(indication);
	AutoRestoreBackup expert(_settings_game.vehicle.realistic_braking_aspect_limited, static_cast<uint8_t>(TRBALM_ON));
	AutoRestoreBackup<uint8_t> aspects(_extra_aspects, 2);
	AutoRestoreBackup<uint8_t> distance(_default_signal_style_lookahead_extra_aspects, indication == Indication::Short ? 0 : 2);
	AutoRestoreBackup<uint8_t> backoff(_settings_game.pf.path_backoff_interval, 20);
	const auto here = PlaceBuried(moving, 24, TILE_SIZE / 2);
	const auto label = _buried_tracks.at({level, here}).label;
	std::vector<UndergroundRouteStep> route;
	for (uint i = 20; i <= 33; ++i) {
		const auto tile = TileXY(i, 10);
		auto &rail = _buried_tracks.emplace(std::pair{int(level), tile}, BuriedTrack{tile, level, label, TRACK_BIT_X, _current_company.base()}).first->second;
		if (i == 21 && indication != Indication::Missing) {
			rail.signals = TrackdirToTrackdirBits(indication == Indication::Opposite ? TRACKDIR_X_NE : TRACKDIR_X_SW);
		}
		if (i >= 28) rail.signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		route.push_back({tile, TRACKDIR_X_SW, level, level});
	}
	REQUIRE(_underground_reservations.ReleaseThrough(moving->index, 1));
	REQUIRE(_underground_reservations.Restore(moving->index, route, 0, 8));
	if (indication == Indication::Occupied) PlaceBuried(waiting, 28, TILE_SIZE - 1);
	moving->current_order.Free();
	moving->tcache.cached_tflags |= TCF_RL_BRAKING;
	moving->cur_speed = moving->vcache.cached_max_speed = moving->gcache.cached_max_track_speed = 80;
	moving->tcache.cached_max_curve_speed = 80;
	moving->tcache.cached_deceleration = moving->tcache.cached_uncapped_decel = 40;
	moving->tick_counter = 16;
	REQUIRE(moving->lookahead == nullptr);
	REQUIRE(moving->Tick());
	const auto &claims = _underground_reservations.Claims();
	const auto &claim = claims.at(moving->index);
	/* The next head is outside the 24-pixel sighting range. Only the
	 * directed indication at 21 can authorise these two extra blocks. */
	CHECK(claim.end == (indication == Indication::Normal ? 10 : 8));
	if (indication == Indication::Occupied) CHECK(claims.at(waiting->index).end == 1);
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "PBS - renew several short blocks at an interior signal", "[buried-short-blocks]")
{
	/* Start just before a visible indication. Several short blocks are
	 * already held. A scheduled backoff must not be needed for this pass. */
	enum class Guard { Clear, Occupied, Program, ShortAspect, Limited, LongAspect };
	const auto guard = GENERATE(Guard::Clear, Guard::Occupied, Guard::Program, Guard::ShortAspect, Guard::Limited, Guard::LongAspect);
	CAPTURE(guard);
	const bool limited = guard == Guard::ShortAspect || guard == Guard::Limited || guard == Guard::LongAspect;
	AutoRestoreBackup expert(_settings_game.vehicle.realistic_braking_aspect_limited, static_cast<uint8_t>(limited ? TRBALM_ON : TRBALM_OFF));
	AutoRestoreBackup<uint8_t> aspects(_extra_aspects, guard == Guard::LongAspect ? 5 : 2);
	AutoRestoreBackup<uint8_t> distance(_default_signal_style_lookahead_extra_aspects, guard == Guard::ShortAspect ? 0 : _extra_aspects);
	AutoRestoreBackup<uint8_t> backoff(_settings_game.pf.path_backoff_interval, 20);
	const auto here = PlaceBuried(moving, 24, TILE_SIZE - 1);
	const auto label = _buried_tracks.at({level, here}).label;
	std::vector<UndergroundRouteStep> route{{here, TRACKDIR_X_SW, level, level}};
	for (uint i = 25; i <= 35; ++i) {
		const auto tile = TileXY(i, 10);
		auto &rail = _buried_tracks.emplace(std::pair{int(level), tile}, BuriedTrack{tile, level, label, TRACK_BIT_X, _current_company.base()}).first->second;
		rail.signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		route.push_back({tile, TRACKDIR_X_SW, level, level});
	}
	REQUIRE(_underground_reservations.ReleaseThrough(moving->index, 1));
	REQUIRE(_underground_reservations.Restore(moving->index, route, 0, 4));
	if (guard == Guard::Occupied) PlaceBuried(waiting, 30, TILE_SIZE - 1);
	const auto gate = TileXY(29, 10);
	auto &program_id = _buried_tracks.at({level, gate}).signal_programs[TRACK_X];
	auto *program = guard == Guard::Program ? TraceRestrictProgram::Create() : nullptr;
	if (program != nullptr) {
		program_id = program->index.base() + 1;
		program->IncrementRefCount({MakeTraceRestrictRefId(gate, TRACK_X), level});
	}
	auto cleanup = scope_guard([&] {
		if (program == nullptr) return;
		program_id = 0;
		program->DecrementRefCount({MakeTraceRestrictRefId(gate, TRACK_X), level});
	});
	moving->current_order.Free();
	moving->tcache.cached_tflags |= TCF_RL_BRAKING;
	moving->cur_speed = moving->vcache.cached_max_speed = moving->gcache.cached_max_track_speed = 80;
	moving->tcache.cached_deceleration = moving->tcache.cached_uncapped_decel = 40;
	moving->tick_counter = 5;
	REQUIRE(TrainController(moving, nullptr, false));
	REQUIRE(moving->x_pos == 25 * TILE_SIZE);
	const auto &claims = _underground_reservations.Claims();
	const auto &claim = claims.at(moving->index);
	/* Braking at 80 with deceleration 40 requires five tiles from the
	 * first unseen indication at 27, if the aspect and the route permit. */
	uint last = 31;
	if (guard == Guard::ShortAspect) last = 27;
	if (guard == Guard::Limited || guard == Guard::Occupied || guard == Guard::Program) last = 28;
	CHECK(TileX(claim.route.at(claim.end - 1).tile) == last);
	if (guard == Guard::Occupied) CHECK(claims.at(waiting->index).end == 1);
	if (guard == Guard::Program) CHECK(program_id == program->index.base() + 1);
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "PBS - an unassigned train brakes and retries at a real underground signal", "[underground-movement][buried-retry]")
{
	AutoRestoreBackup reverse_at_signals(_settings_game.pf.reverse_at_signals, false);
	const TileIndex held = PlaceBuried(moving, 24, TILE_SIZE - 4);
	const TileIndex signal = PlaceBuried(waiting, 25, TILE_SIZE - 1);
	_buried_tracks.at({level, signal}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
	REQUIRE(_underground_reservations.ReleaseThrough(moving->index, 1));
	REQUIRE(_underground_reservations.Restore(moving->index,
			{{held, TRACKDIR_X_SW, level, level}, {signal, TRACKDIR_X_SW, level, level}}, 0, 1));
	moving->current_order.Free();
	moving->gcache.cached_weight = 100;
	moving->gcache.cached_power = 1000;
	moving->gcache.cached_max_track_speed = 120;
	moving->tcache.cached_max_curve_speed = 120;
	moving->tcache.cached_deceleration = 4;
	moving->tcache.cached_uncapped_decel = 4;
	moving->tcache.cached_tflags |= TCF_RL_BRAKING;
	moving->acceleration = 8;
	moving->cur_speed = 80;
	REQUIRE(moving->lookahead == nullptr);
	const auto limit = moving->GetCurrentMaxSpeedInfo();
	CHECK(limit.strict_max_speed < 80);
	CHECK(limit.strict_max_speed == limit.advisory_max_speed);
	moving->x_pos = 25 * TILE_SIZE - 1;
	moving->cur_speed = 15;
	moving->progress = 0;
	REQUIRE(moving->Tick());
	CHECK(moving->cur_speed != 0);
	for (int i = 0; i < 16 && moving->cur_speed != 0; ++i) REQUIRE(moving->Tick());
	CHECK(moving->cur_speed == 0);
	CHECK(moving->flags.Test(VehicleRailFlag::Stuck));
	CHECK(moving->x_pos == 25 * TILE_SIZE - 1);
	CHECK(_underground_reservations.Claims().at(moving->index).end == 1);
	CHECK(_underground_reservations.Claims().contains(waiting->index));
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Buried train clears the stuck flag once its reservation reaches on", "[underground-movement]")
{
	AutoRestoreBackup reverse_at_signals(_settings_game.pf.reverse_at_signals, false);
	const TileIndex held = PlaceBuried(moving, 24, TILE_SIZE - 1);
	const TileIndex next = TileXY(25, 10);
	const auto label = _buried_tracks.at({level, held}).label;
	_buried_tracks.emplace(std::pair{int(level), next}, BuriedTrack{next, level, label, TRACK_BIT_X, _current_company.base()});
	moving->current_order.MakeGoToStation(station->index);
	moving->orders = OrderList::Create(Order(moving->current_order), moving);
	moving->primary_order = moving->orders->index;
	moving->gcache.cached_weight = 100;
	moving->gcache.cached_power = 1000;
	moving->gcache.cached_max_track_speed = 120;
	moving->acceleration = 8;
	REQUIRE(moving->Tick());
	REQUIRE(moving->flags.Test(VehicleRailFlag::Stuck));

	REQUIRE(_underground_reservations.ReleaseThrough(moving->index, 1));
	REQUIRE(_underground_reservations.Restore(moving->index, {{held, TRACKDIR_X_SW, level, level}, {next, TRACKDIR_X_SW, level, level}}, 0));
	bool cleared = false;
	for (int i = 0; i < 2 * _settings_game.pf.path_backoff_interval + 2 && !cleared; ++i) {
		REQUIRE(moving->Tick());
		cleared = !moving->flags.Test(VehicleRailFlag::Stuck);
	}
	CHECK(cleared);
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Buried train waiting on a couple partner that is not ready is stuck", "[underground-movement]")
{
	PlaceBuried(moving, 24, TILE_SIZE - 1);
	PlaceBuried(waiting, 25, VEHICLE_LENGTH - 1, station->index);
	moving->orders = OrderList::Create(Order(moving->current_order), moving);
	moving->primary_order = moving->orders->index;
	moving->couple_target = waiting->index;
	waiting->couple_claimant = moving->index;
	waiting->couple_claim_cost = 37;
	REQUIRE(GetCoupleClaimant(waiting) == moving);
	/* A moving partner is never coupled into. */
	waiting->cur_speed = 10;
	for (int i = 0; i < 4; ++i) REQUIRE(moving->Tick());
	CHECK(waiting->Primary() != moving);
	CHECK(moving->couple_target == waiting->index);
	CHECK(waiting->couple_claimant == moving->index);
	CHECK(waiting->couple_claim_cost == 37);
	CHECK(moving->flags.Test(VehicleRailFlag::Stuck));

	waiting->cur_speed = 0;
	for (int i = 0; i < 32 && waiting->Primary() != moving; ++i) REQUIRE(moving->Tick());
	REQUIRE(waiting->Primary() == moving);
	CHECK(moving->couple_target == VehicleID::Invalid());
	CHECK(waiting->couple_claimant == VehicleID::Invalid());
	CHECK(waiting->couple_claim_cost == 0);
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Buried train finishes a waypoint runout on its last reserved pixel", "[underground-movement]")
{
	const TileIndex tile = PlaceBuried(moving, 24, TILE_SIZE - 1);
	moving->current_order.Free();
	moving->reverse_distance = 1;
	moving->flags.Set(VehicleRailFlag::Stuck);
	REQUIRE(moving->Tick());
	CHECK(moving->reverse_distance == 0);
	CHECK(moving->GetMovingDirection() == Direction::NE);
	const auto position = GetTrainBuriedPosition(moving);
	REQUIRE(position.has_value());
	CHECK(position->tile == tile);
	CHECK(position->direction == TRACKDIR_X_NE);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "YAPF can look past an underground order to a surface waypoint", "[waypoint-route-override]")
{
	const auto origin = TileXY(20, 20), marker = TileXY(24, 20);
	for (uint x = 20; x < 24; ++x) MakeRailNormal(TileXY(x, 20), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	auto *via = Waypoint::Create(marker);
	via->owner = _current_company;
	via->facilities.Set(StationFacility::Train);
	via->train_station = TileArea(marker, 1, 1);
	MakeRailWaypoint(marker, _current_company, via->index, Axis::X, 0, RAILTYPE_RAIL);
	moving->current_order.MakeGoToStation(station->index);
	const auto planned = YapfTrainPlanRoute(moving, origin, TRACKDIR_X_SW, 100, {}, INVALID_TILE, INVALID_TRACKDIR,
			100, std::nullopt, {}, via->index);
	REQUIRE(planned.complete);
	REQUIRE_FALSE(planned.path.empty());
	CHECK(planned.path.back().tile == marker);
	CHECK(moving->current_order.GetDestination() == station->index);
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Underground via orders do not end a route or grant the signal beyond it", "[underground-movement][buried-waypoint]")
{
	const TileIndex here = PlaceBuried(moving, 24, TILE_SIZE / 2);
	const TileIndex marker = TileXY(25, 10);
	const TileIndex boundary = TileXY(27, 10);
	const TileIndex destination = TileXY(30, 10);
	const auto label = _buried_tracks.at({level, here}).label;
	for (uint x = 25; x <= 30; ++x) {
		const auto tile = TileXY(x, 10);
		_buried_tracks.emplace(std::pair{int(level), tile}, BuriedTrack{tile, level, label, TRACK_BIT_X, _current_company.base()});
	}
	_buried_tracks.at({level, boundary}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
	Waypoint *waypoint = Waypoint::Create(marker);
	waypoint->owner = _current_company;
	waypoint->facilities.Set(StationFacility::Train);
	waypoint->train_station = TileArea(marker, 1, 1);
	waypoint->buried_level = level;
	waypoint->buried_levels.insert(level);
	_buried_tracks.at({level, marker}).facility = waypoint->index.base();
	station->buried_level = level;
	station->buried_levels.insert(level);
	station->train_station.Add(destination);
	_buried_tracks.at({level, destination}).facility = station->index.base();

	Order via;
	via.MakeGoToWaypoint(waypoint->index);
	via.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
	auto expected = destination;
	SECTION("follow the next order, including the signal in the unbooked route") {}
	SECTION("keep the explicit stop") {
		via.SetWaypointFlags({OrderWaypointFlag::Stop});
		expected = marker;
	}
	SECTION("keep the timetabled wait") {
		via.SetWaitTime(20);
		via.SetWaitTimetabled(true);
		expected = marker;
	}
	SECTION("reserve room to reverse, not the next order") {
		via.SetWaypointFlags({OrderWaypointFlag::Reverse});
		moving->gcache.cached_total_length = TILE_SIZE;
		expected = TileXY(26, 10);
	}
	Order next;
	next.MakeGoToStation(station->index);
	moving->orders = OrderList::Create(Order(via), moving);
	moving->orders->InsertOrderAt(Order(next), 1);
	moving->primary_order = moving->orders->index;
	moving->cur_real_order_index = 0;
	moving->current_order = via;
	moving->dest_tile = marker;
	PlaceBuried(waiting, 28, TILE_SIZE / 2);
	REQUIRE(ExtendUndergroundStationJourney(moving));
	const auto &claims = GetExtraplanarReservations().Claims();
	const auto &claim = claims.at(moving->index);
	REQUIRE(claim.route.size() >= 2);
	CHECK(claim.route[1].tile == marker);
	CHECK(claim.route.back().tile == expected);
	CHECK(claim.end == 1);
	CHECK(claims.at(waiting->index).route.front().tile == TileXY(28, 10));
	CHECK(moving->cur_real_order_index == 0);
	CHECK(moving->current_order.GetDestination() == waypoint->index);
	CHECK(moving->dest_tile == marker);
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Buried waypoint departure keeps a successful PBS retry on any tick", "[underground-movement][buried-waypoint][buried-retry]")
{
	AutoRestoreBackup reverse_at_signals(_settings_game.pf.reverse_at_signals, false);
	AutoRestoreBackup acceleration(_settings_game.vehicle.train_acceleration_model, AccelerationModel::Original);
	const TileIndex here = PlaceBuried(moving, 24, TILE_SIZE - 1);
	const TileIndex signal = TileXY(25, 10);
	const TileIndex target = TileXY(36, 10);
	const auto label = _buried_tracks.at({level, here}).label;
	for (TileIndex tile : {signal, target}) {
		_buried_tracks.emplace(std::pair{int(level), tile}, BuriedTrack{tile, level, label, TRACK_BIT_X, _current_company.base()});
	}
	/* The next via point is in another tunnel, beyond the current underground search. */
	for (TileIndex tile : {here, target}) {
		Waypoint *wp = Waypoint::Create(tile);
		wp->owner = _current_company;
		wp->facilities.Set(StationFacility::Train);
		wp->train_station = TileArea(tile, 1, 1);
		wp->buried_level = level;
		wp->buried_levels.insert(level);
		_buried_tracks.at({level, tile}).facility = wp->index.base();
	}
	moving->last_station_visited = StationID{_buried_tracks.at({level, here}).facility};
	const StationID destination{_buried_tracks.at({level, target}).facility};
	moving->current_order.MakeGoToWaypoint(destination);
	moving->current_order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
	moving->orders = OrderList::Create(Order(moving->current_order), moving);
	moving->primary_order = moving->orders->index;
	moving->dest_tile = target;
	moving->gcache.cached_weight = 100;
	moving->gcache.cached_power = 1000;
	moving->gcache.cached_max_track_speed = 120;
	moving->tcache.cached_max_curve_speed = 120;
	moving->acceleration = 8;

	const int start = moving->x_pos;
	const bool occupied = GENERATE(false, true);
	if (occupied) PlaceBuried(waiting, 25, TILE_SIZE / 2);
	_buried_tracks.at({level, signal}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
	REQUIRE(_underground_reservations.ReleaseThrough(moving->index, 1));
	REQUIRE(_underground_reservations.Restore(moving->index,
			{{here, TRACKDIR_X_SW, level, level}, {signal, TRACKDIR_X_SW, level, level}}, 0, occupied ? 1 : 2));
	moving->flags.Set(VehicleRailFlag::Stuck);
	moving->wait_counter = _settings_game.pf.path_backoff_interval - 1;
	moving->tick_counter = GENERATE(0, 3, 7, 11, 15);
	CAPTURE(occupied, moving->tick_counter);
	REQUIRE(moving->Tick());
	CHECK(moving->current_order.GetDestination() == destination);
	CHECK(moving->flags.Test(VehicleRailFlag::Stuck) == occupied);
	const auto &claims = _underground_reservations.Claims();
	if (occupied) {
		CHECK(moving->cur_speed == 0);
		CHECK(claims.at(moving->index).end == 1);
		CHECK(claims.at(waiting->index).route.front().tile == signal);
	} else {
		CHECK(moving->wait_counter == 0);
		/* A 1/256 speed increment need not show as a whole speed unit yet. */
		for (int i = 0; i < 100 && moving->x_pos == start; ++i) {
			++moving->tick_counter;
			REQUIRE(moving->Tick());
		}
		CAPTURE(moving->subspeed, moving->GetCurrentMaxSpeed());
		CHECK(moving->cur_speed > 0);
		CHECK(moving->x_pos > start);
	}
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "Buried reverse waypoint runs and continues the timetable", "[underground-movement]")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	AutoRestoreBackup acceleration(_settings_game.vehicle.train_acceleration_model, AccelerationModel::Original);
	enum class Start { Approaching, ExecutingScheduleAtWaypoint, LegacyAtBuffer };
	const auto start = GENERATE(Start::Approaching, Start::ExecutingScheduleAtWaypoint, Start::LegacyAtBuffer);
	const bool timed = GENERATE(false, true);
	const TileIndex approach = PlaceBuried(moving, 24, TILE_SIZE - 1);
	const TileIndex marker = TileXY(25, 10);
	const TileIndex runout = TileXY(26, 10);
	const TileIndex destination = TileXY(23, 10);
	const auto label = _buried_tracks.at({level, approach}).label;
	for (TileIndex tile : {marker, runout, destination}) {
		_buried_tracks.emplace(std::pair{int(level), tile}, BuriedTrack{tile, level, label, TRACK_BIT_X, _current_company.base()});
	}
	Waypoint *waypoint = Waypoint::Create(marker);
	waypoint->owner = _current_company;
	waypoint->facilities.Set(StationFacility::Train);
	waypoint->train_station = TileArea(marker, 1, 1);
	waypoint->buried_level = level;
	waypoint->buried_levels.insert(level);
	_buried_tracks.at({level, marker}).facility = waypoint->index.base();
	station->buried_level = level;
	station->buried_levels.insert(level);
	station->train_station.Add(destination);
	_buried_tracks.at({level, destination}).facility = station->index.base();

	Train *rear = MakeTrain();
	rear->owner = moving->owner;
	rear->tile = moving->tile;
	rear->direction = moving->direction;
	rear->z_pos = moving->z_pos;
	rear->y_pos = moving->y_pos;
	rear->vehstatus.Set(VehState::Hidden);
	rear->flags.Set(VehicleRailFlag::OnBuriedTrack);
	moving->SetNext(rear);
	rear->SetPrimary(moving);
	if (start == Start::ExecutingScheduleAtWaypoint) moving->x_pos = 25 * TILE_SIZE + 2;
	if (start == Start::LegacyAtBuffer) moving->x_pos = 27 * TILE_SIZE - 1 - VEHICLE_LENGTH / 2;
	rear->x_pos = moving->x_pos - int(VEHICLE_LENGTH);
	moving->gcache.cached_total_length = 2 * VEHICLE_LENGTH;
	moving->gcache.cached_weight = 100;
	moving->gcache.cached_power = 1000;
	moving->gcache.cached_max_track_speed = 120;
	moving->cur_speed = start == Start::Approaching ? 18 : 0;
	moving->acceleration = 8;
	moving->tcache.cached_deceleration = 100;
	moving->tcache.cached_uncapped_decel = 100;
	moving->tcache.cached_max_curve_speed = 120;

	REQUIRE(_underground_reservations.ReleaseThrough(moving->index, 1));
	const std::vector<UndergroundRouteStep> route{
		{approach, TRACKDIR_X_SW, level, level}, {marker, TRACKDIR_X_SW, level, level}, {runout, TRACKDIR_X_SW, level, level}};
	REQUIRE(_underground_reservations.Restore(moving->index, route, 0));
	Order reverse;
	reverse.MakeGoToWaypoint(waypoint->index);
	reverse.SetNonStopType(ONSF_NO_STOP_AT_DESTINATION_STATION);
	reverse.SetWaypointFlags({OrderWaypointFlag::Reverse});
	if (timed) {
		reverse.SetWaitTime(8);
		reverse.SetWaitTimetabled(true);
	}
	Order next;
	next.MakeGoToStation(station->index);
	if (start == Start::ExecutingScheduleAtWaypoint) {
		OrderList *schedule = OrderList::Create();
		schedule->SetCompany(_current_company);
		schedule->InitializePlayerCreated();
		schedule->InsertOrderAt(Order(reverse), 0);
		schedule->InsertOrderAt(Order(next), 1);
		Order execute;
		execute.MakeExecuteSchedule();
		execute.SetDestination(DestinationID{schedule->index.base()});
		moving->orders = OrderList::Create(std::move(execute), moving);
		moving->current_order.Free();
	} else {
		moving->orders = OrderList::Create(Order(reverse), moving);
		moving->orders->InsertOrderAt(Order(next), 1);
		moving->current_order = reverse;
		moving->dest_tile = marker;
	}
	moving->primary_order = moving->orders->index;
	if (start == Start::LegacyAtBuffer) {
		moving->last_station_visited = waypoint->index;
		moving->reverse_distance = VEHICLE_LENGTH / 2;
		if (timed) {
			moving->current_order.MakeWaiting();
		} else {
			moving->IncrementImplicitOrderIndex();
			moving->UpdateRealOrderIndex();
			moving->current_order = next;
			moving->dest_tile = destination;
		}
	}
	bool armed = moving->reverse_distance != 0;
	bool reversed = false;
	bool executed_schedule = false;
	for (int i = 0; i < 500 && moving->last_station_visited != station->index; ++i) {
		REQUIRE(moving->First()->Tick());
		armed |= moving->reverse_distance > 0;
		reversed |= moving->GetMovingFront()->GetMovingDirection() == Direction::NE;
		executed_schedule |= moving->IsExecutingSchedule();
	}
	if (start == Start::ExecutingScheduleAtWaypoint) CHECK(executed_schedule);
	CAPTURE(timed, static_cast<int>(start), moving->reverse_distance, moving->cur_speed, moving->GetCurrentMaxSpeed(), moving->acceleration,
			moving->GetMovingFront()->x_pos, int(moving->current_order.GetType()));
	CHECK(armed);
	CHECK(reversed);
	CHECK(moving->last_station_visited == station->index);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Old underground workshop waypoints retain their depot identity and door", "[buried-depot-migration]")
{
	REQUIRE(_buried_tracks.empty());
	REQUIRE(Depot::GetNumItems() == 0);
	auto cleanup = scope_guard([] {
		_station_pool.CleanPool();
		_depot_pool.CleanPool();
		_buried_tracks.clear();
	});
	const TileIndex tile = TileXY(25, 25);
	auto *surface = Depot::Create(tile);
	MakeRailDepot(tile, _current_company, surface->index, DiagDirection::NE, RAILTYPE_RAIL);
	SetDepotReservation(tile, true);
	auto add_workshop = [&](int16_t level, DiagDirection dir) {
		auto *wp = Waypoint::Create(tile);
		wp->owner = _current_company;
		wp->buried_level = level;
		wp->facilities.Set(StationFacility::Train);
		wp->train_station = TileArea(tile, 1, 1);
		auto &rail = _buried_tracks[{level, tile}];
		rail = BuriedTrack{tile, level, FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL), static_cast<uint8_t>(TrackToTrackBits(DiagDirToDiagTrack(dir))), _current_company.base()};
		rail.facility = wp->index.base();
		rail.style = (to_underlying(dir) << 1) | 1;
		auto *d = Depot::Create(tile);
		d->buried_level = level;
		return d;
	};
	const auto *upper = add_workshop(15, DiagDirection::SW);
	const auto *lower = add_workshop(-1, DiagDirection::NE);
	auto &rail = _buried_tracks.at({-1, tile});
	const StationID marker{rail.facility};
	slow->current_order.MakeGoToDepot(lower->index, {OrderDepotTypeFlag::PartOfOrders});
	SECTION("both levels migrate once, without changing a depot order or surface protection") {
		CHECK_FALSE(ValidateBuriedRailDepots());
		REQUIRE(MigrateLegacyBuriedRailDepots());
		REQUIRE(MigrateLegacyBuriedRailDepots());
		CHECK(ValidateBuriedRailDepots());
		CHECK(FindBuriedRailDepot(tile, 15) == upper);
		CHECK(FindBuriedRailDepot(tile, -1) == lower);
		CHECK(GetOrderedBuriedRailDepot(slow->current_order) == lower);
		CHECK(_buried_tracks.at({15, tile}).depot_facing == DiagDirection::SW);
		CHECK(rail.depot_facing == DiagDirection::NE);
		CHECK_FALSE(Waypoint::IsValidID(marker));
		CHECK(HasDepotReservation(tile));
		CHECK(Depot::GetNumItems() == 3);
	}
	SECTION("legacy stop destinations and their explicit timetable survive in both order copies") {
		auto &visit = slow->current_order;
		visit.MakeGoToWaypoint(marker);
		visit.SetWaypointFlags({OrderWaypointFlag::Stop});
		visit.SetNonStopType(ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
		visit.SetWaitTime(1);
		visit.SetWaitTimetabled(true);
		visit.SetTravelTime(467);
		visit.SetTravelTimetabled(true);
		slow->orders = OrderList::Create(Order(visit), slow);
		slow->primary_order = slow->orders->index;
		auto release_orders = scope_guard([&] { DeleteVehicleOrders(slow); });
		REQUIRE(MigrateLegacyBuriedRailDepots());
		for (const auto *order : {&visit, slow->orders->GetOrderAt(0)}) {
			REQUIRE(GetOrderedBuriedRailDepot(*order) == lower);
			CHECK(order->GetDepotOrderType().Test(OrderDepotTypeFlag::PartOfOrders));
			CHECK(order->GetDepotActionType() == ODATF_SERVICE_ONLY);
			CHECK(order->GetTimetabledWait() == 1);
			CHECK(order->GetTimetabledTravel() == 467);
			CHECK(order->GetNonStopType() == ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
		}
	}
	SECTION("ambiguous data must not partially convert the first level") {
		SECTION("ordinary waypoint") { rail.style = 0; }
		SECTION("wrong axis") { rail.bits = TRACK_BIT_Y; }
		SECTION("wrong level") { Waypoint::Get(marker)->buried_level = 0; }
		SECTION("duplicate depot") { Depot::Create(tile)->buried_level = -1; }
		SECTION("waypoint still in use") { slow->current_order.MakeGoToWaypoint(marker); }
		CHECK_FALSE(MigrateLegacyBuriedRailDepots());
		CHECK_FALSE(_buried_tracks.at({15, tile}).IsDepot());
		CHECK(Waypoint::IsValidID(marker));
		CHECK(rail.facility == marker.base());
	}
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Rotate an underground depot without replacing it or disturbing another layer", "[buried-depot-rotate]")
{
	AutoRestoreBackup headless(_network_dedicated, true);
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	Company::Get(_current_company)->avail_railtypes.Set(RAILTYPE_RAIL);
	Town::Create(TileXY(32, 32));
	RebuildTownKdtree();
	auto cleanup = scope_guard([] {
		_underground_reservations = {};
		_depot_pool.CleanPool();
		_buried_tracks.clear();
		_town_pool.CleanPool();
		RebuildTownKdtree();
	});
	const auto tile = TileXY(25, 25);
	const int16_t level = -2;
	auto *surface = Depot::Create(tile);
	MakeRailDepot(tile, _current_company, surface->index, DiagDirection::NE, RAILTYPE_RAIL);
	SetDepotReservation(tile, true);
	const auto exec = DoCommandFlag::Execute;
	REQUIRE(CmdBuildBuriedRailDepot(exec, tile, -1, RAILTYPE_RAIL, DiagDirection::SW).Succeeded());
	REQUIRE(CmdBuildBuriedRailDepot(exec, tile, level, RAILTYPE_RAIL, DiagDirection::SW).Succeeded());
	auto *shop = GetBuriedRailDepot(tile, level);
	REQUIRE(shop != nullptr);
	const auto id = shop->index;
	shop->name = "Deep workshop";
	Order visit;
	visit.MakeGoToDepot(id, {OrderDepotTypeFlag::PartOfOrders});
	auto rotate = [&](DoCommandFlags flags, DiagDirection dir) { return CmdBuildBuriedRailDepot(flags, tile, level, RAILTYPE_RAIL, dir); };
	const auto &door = _buried_tracks.at({level, tile});
	for (const auto dir : {DiagDirection::NW, DiagDirection::NE, DiagDirection::SE, DiagDirection::SW}) {
		const auto before = door.depot_facing;
		const auto cost = rotate({}, dir);
		REQUIRE(cost.Succeeded());
		CHECK(door.depot_facing == before);
		const auto result = rotate(exec, dir);
		REQUIRE(result.Succeeded());
		CHECK(cost.GetCost() == result.GetCost());
		CHECK(door.depot_facing == dir);
		CHECK(door.bits == TrackToTrackBits(DiagDirToDiagTrack(dir)));
		CHECK(GetOrderedBuriedRailDepot(visit) == shop);
		CHECK(shop->index == id);
		CHECK(shop->name == "Deep workshop");
		CHECK(Depot::GetNumItems() == 3);
		CHECK(ValidateBuriedRailDepots());
		CHECK(HasDepotReservation(tile));
		CHECK(GetRailDepotDirection(tile) == DiagDirection::NE);
		CHECK(_buried_tracks.at({-1, tile}).depot_facing == DiagDirection::SW);
	}
	REQUIRE(_underground_reservations.Restore(slow->index, {{tile, TRACKDIR_X_NE, level, level}}, 0));
	CHECK(rotate(exec, DiagDirection::NE).Failed());
	CHECK(door.depot_facing == DiagDirection::SW);
	CHECK(_underground_reservations.Claims().contains(slow->index));
	_underground_reservations = {};
	Place(slow, 25, 25);
	slow->z_pos = level * int(TILE_HEIGHT);
	slow->track = TRACK_BIT_DEPOT;
	slow->vehstatus.Set(VehState::Hidden);
	slow->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
	CHECK(rotate(exec, DiagDirection::NE).Failed());
	CHECK(rotate(exec, DiagDirection::SW).Succeeded());
	CHECK(rotate(exec, DiagDirection::SW).GetCost() == 0);
	CHECK(door.depot_facing == DiagDirection::SW);
	CHECK(CmdBuildBuriedRailDepot(exec, tile, -1, RAILTYPE_RAIL, DiagDirection::NW).Succeeded());
	CHECK(GetShelteredBuriedRailDepot(*slow) == shop);

	/* A sale can be undone by buying again in the same workshop. Closing
	 * the surface or the other buried window must not discard its orders. */
	REQUIRE(OrderBackup::GetNumItems() == 0);
	auto clear_backup = scope_guard([&] { OrderBackup::ResetWorkshop(id); });
	OrderBackup::Backup(slow, ClientID::Server);
	REQUIRE(OrderBackup::GetNumItems() == 1);
	OrderBackup::Reset(tile, false);
	OrderBackup::Reset(tile, false, GetBuriedRailDepot(tile, -1)->index);
	CHECK(OrderBackup::GetNumItems() == 1);
	OrderBackup::Reset(tile, false, id);
	CHECK(OrderBackup::GetNumItems() == 0);

	/* After the tail clears the door the stored tile still names the depot. */
	slow->flags.Reset(VehicleRailFlag::ShelteredInBuriedDepot);
	slow->flags.Set(VehicleRailFlag::OnBuriedTrack);
	slow->track = TRACK_BIT_X;
	slow->x_pos = TileX(tile) * TILE_SIZE + TILE_SIZE / 2;
	slow->y_pos = TileY(tile) * TILE_SIZE + TILE_SIZE / 2;
	CHECK(rotate(exec, DiagDirection::NE).Failed());
	slow->x_pos += 3 * TILE_SIZE;
	CHECK(rotate(exec, DiagDirection::NE).Succeeded());
	CHECK(GetOrderedBuriedRailDepot(visit) == shop);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Native workshop identities are layer specific and survive reindexing", "[buried-depot-native]")
{
	REQUIRE(_buried_tracks.empty());
	REQUIRE(Depot::GetNumItems() == 0);
	AutoRestoreBackup headless(_network_dedicated, true);
	Town::Create(TileXY(32, 32));
	RebuildTownKdtree();
	auto cleanup = scope_guard([] {
		_depot_pool.CleanPool();
		_buried_tracks.clear();
		_town_pool.CleanPool();
		RebuildTownKdtree();
	});
	AutoRestoreBackup spread(_settings_game.station.station_spread, uint8_t{16});
	if (StationClass::GetClassCount() == 0) StationClass::Reset();
	Company::Get(_current_company)->avail_railtypes.Set(RAILTYPE_RAIL);
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	const auto tile = TileXY(25, 25);
	auto *surface = Depot::Create(tile);
	MakeRailDepot(tile, _current_company, surface->index, DiagDirection::NE, RAILTYPE_RAIL);
	SetDepotReservation(tile, true);
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	for (int16_t level : {-1, -2, -3, -4}) {
		const auto dir = static_cast<DiagDirection>(-1 - level);
		const auto bits = static_cast<uint8_t>(TrackToTrackBits(DiagDirToDiagTrack(dir)));
		_buried_tracks.emplace(std::pair{level, tile}, BuriedTrack{tile, level, label, bits, _current_company.base()});
		const auto before = Depot::GetNumItems();
		const auto preview = CmdBuildBuriedRailDepot({}, tile, level, RAILTYPE_RAIL, dir);
		REQUIRE(preview.Succeeded());
		CHECK(Depot::GetNumItems() == before);
		CHECK_FALSE(ResolveRailDepotIdentity(tile, level).has_value());
		const auto built = CmdBuildBuriedRailDepot(DoCommandFlag::Execute, tile, level, RAILTYPE_RAIL, dir);
		REQUIRE(built.Succeeded());
		CHECK(built.GetCost() == preview.GetCost());
		const auto *d = FindBuriedRailDepot(tile, level);
		REQUIRE(d != nullptr);
		CHECK(d != surface);
		CHECK(d->buried_level == level);
		Order visit;
		visit.MakeGoToDepot(d->index, {OrderDepotTypeFlag::PartOfOrders});
		CHECK(GetOrderedBuriedRailDepot(visit) == d);
		visit.SetDepotActionType(ODATFB_HALT);
		CHECK(GetOrderedBuriedRailDepot(visit) == d);
		visit.SetDepotActionType(ODATFB_NEAREST_DEPOT);
		CHECK(GetOrderedBuriedRailDepot(visit) == nullptr);
		visit.MakeGoToDepot(surface->index, {OrderDepotTypeFlag::PartOfOrders});
		CHECK(GetOrderedBuriedRailDepot(visit) == nullptr);
		CHECK(ResolveRailDepotIdentity(tile, level)->id == d->index);
		CHECK(_buried_tracks.at({level, tile}).depot == d->index.base());
		CHECK(_buried_tracks.at({level, tile}).depot_facing == dir);
		CHECK(HasDepotReservation(tile));
		CHECK(Depot::GetByTile(tile) == surface);
	}
	CHECK(Depot::GetNumItems() == 5);
	CHECK(ValidateBuriedRailDepots());
	CHECK(CmdBuildBuriedRailDepot({}, tile, INT16_MIN, RAILTYPE_RAIL, DiagDirection::SW).Failed());
	CHECK(CmdBuildBuriedRailDepot({}, tile, -2, RAILTYPE_RAIL, DiagDirection::Invalid).Failed());
	const auto removed = FindBuriedRailDepot(tile, -2)->index;
	const auto adjacent = FindBuriedRailDepot(tile, -1)->index;
	/* A vehicle window sends a temporary order. Neither a stale layer nor
	 * the surface depot at this XY can substitute for the chosen depot. */
	const auto send = [&](DoCommandFlags flags, int16_t z, DepotID target, bool service) {
		return CmdSendTrainToBuriedDepot(flags, tile, z, target, slow->index, service);
	};
	const auto before = slow->current_order.GetType();
	CHECK(send({}, -2, removed, true).Succeeded());
	CHECK(send(DoCommandFlag::Execute, -2, adjacent, true).Failed());
	CHECK(send(DoCommandFlag::Execute, -2, surface->index, false).Failed());
	CHECK(slow->current_order.GetType() == before);
	REQUIRE(send(DoCommandFlag::Execute, -2, removed, false).Succeeded());
	CHECK(slow->current_order.GetDestination() == removed);
	CHECK((slow->current_order.GetDepotActionType() & ODATFB_HALT) != 0);
	REQUIRE(send(DoCommandFlag::Execute, -1, adjacent, true).Succeeded());
	CHECK(slow->current_order.GetDestination() == adjacent);
	CHECK((slow->current_order.GetDepotActionType() & ODATFB_HALT) == 0);
	CHECK(slow->SendToDepot(DoCommandFlag::Execute, {DepotCommandFlag::Cancel}).Succeeded());
	CHECK_FALSE(slow->current_order.IsType(OT_GOTO_DEPOT));
	CHECK(BuriedDepotBoardNumber(removed) != BuriedDepotBoardNumber(adjacent));
	CHECK(BuriedDepotBoardNumber(removed) != static_cast<int32_t>(0x80000000U | tile.base()));
	auto release_orders = scope_guard([&] {
		DeleteVehicleOrders(slow);
		DeleteVehicleOrders(medium);
	});
	Order scheduled;
	scheduled.MakeGoToDepot(removed, {OrderDepotTypeFlag::PartOfOrders});
	slow->orders = OrderList::Create(Order(scheduled), slow);
	slow->primary_order = slow->orders->index;
	scheduled.SetDepotActionType(ODATFB_NEAREST_DEPOT);
	medium->orders = OrderList::Create(Order(scheduled), medium);
	medium->primary_order = medium->orders->index;
	auto listed = [&](DepotID id) {
		VehicleList vehicles;
		REQUIRE(GenerateVehicleSortList(&vehicles, VehicleListIdentifier(VehicleListType::Depot, VehicleType::Train, _current_company, id)));
		return vehicles;
	};
	CHECK(listed(removed) == VehicleList{slow});
	CHECK(listed(adjacent).empty());
	CHECK(listed(surface->index).empty());
	Place(slow, 25, 25);
	slow->z_pos = -2 * int(TILE_HEIGHT);
	slow->track = TRACK_BIT_DEPOT;
	slow->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
	CHECK(CmdRemoveBuriedRailDepot({}, tile, -2, true).Failed());
	Place(slow, 26, 25);
	REQUIRE(CmdRemoveBuriedRailDepot(DoCommandFlag::Execute, tile, -2, true).Succeeded());
	CHECK_FALSE(Depot::IsValidID(removed));
	CHECK(send(DoCommandFlag::Execute, -2, removed, true).Failed());
	CHECK(listed(removed).empty());
	CHECK(Depot::GetNumItems() == 4);
	CHECK(HasDepotReservation(tile));
	CHECK(FindBuriedRailDepot(tile, -1) != nullptr);

	/* Company removal drops all three remaining underground identities
	 * without touching the independent surface depot at the same XY. */
	ChangeOwnerOfBuriedRail(_current_company, INVALID_OWNER);
	CHECK_FALSE(Depot::IsValidID(adjacent));
	CHECK(Depot::GetNumItems() == 1);
	CHECK(Depot::GetByTile(tile) == surface);
	CHECK(HasDepotReservation(tile));
	CHECK(ValidateBuriedRailDepots());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Buried signal - use an empty branch up to its signal when the common outlet is occupied", "[buried-branch-retry]")
{
	enum class Layout { NoSignal, TwoRoads, ThreeRoads, BlockedSignal, OccupiedMiddleSignal, OpposingMain };
	const auto layout = GENERATE(Layout::NoSignal, Layout::TwoRoads, Layout::ThreeRoads, Layout::BlockedSignal, Layout::OccupiedMiddleSignal, Layout::OpposingMain);
	enum class Target { Surface, Underground, Via, Workshop };
	const auto target = GENERATE(Target::Surface, Target::Underground, Target::Via, Target::Workshop);
	CAPTURE(layout, target);
	/* A legal route must not depend on how an occupied tile is priced. */
	AutoRestoreBackup cost(_settings_game.pf.yapf.rail_pbs_cross_penalty, 0u);
	const bool exit_signal = layout != Layout::NoSignal;
	const bool three_roads = layout == Layout::ThreeRoads || layout == Layout::OccupiedMiddleSignal || layout == Layout::OpposingMain;
	const bool available = exit_signal && layout != Layout::BlockedSignal;
	REQUIRE(_buried_tracks.empty());
	REQUIRE(_unfinished_portals.empty());
	REQUIRE(Depot::GetNumItems() == 0);
	auto cleanup = scope_guard([] {
		_buried_tracks.clear();
		_unfinished_portals.clear();
		_depot_pool.CleanPool();
	});
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	auto add = [&](uint x, uint y, TrackBits bits, bool signal = false) {
		const auto tile = TileXY(x, y);
		auto &rail = _buried_tracks.emplace(std::pair{0, tile}, BuriedTrack{tile, 0, label, static_cast<uint8_t>(bits), _current_company.base()}).first->second;
		if (signal) rail.signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
	};
	/* The plan uses the direct road. A detour can safely hold the train
	 * short of the merge only with a free facing signal. A second turnout
	 * checks that the entire block is tested, not just the first obstruction. */
	auto step = [](uint x, uint y = 20) { return UndergroundRouteStep{TileXY(x, y), TRACKDIR_X_SW, 0, 0}; };
	std::vector<UndergroundRouteStep> plan;
	for (uint x = 17; x < 37; ++x) {
		add(x, 20, x == 20 ? TRACK_BIT_X | TRACK_BIT_RIGHT : x == 30 ? TRACK_BIT_X | TRACK_BIT_LOWER : TRACK_BIT_X, x == 18 || x == 28);
		plan.push_back(step(x));
	}
	add(20, 21, TRACK_BIT_LEFT);
	for (uint x = 21; x < 30; ++x) {
		TrackBits tracks = TRACK_BIT_X;
		if (three_roads && x == 22) tracks |= TRACK_BIT_RIGHT;
		if (three_roads && x == 29) tracks |= TRACK_BIT_LOWER;
		add(x, 21, tracks, exit_signal && x == 28);
	}
	if (three_roads) {
		add(22, 22, TRACK_BIT_LEFT);
		for (uint x = 23; x < 29; ++x) add(x, 22, TRACK_BIT_X, x == 28);
		add(29, 22, TRACK_BIT_UPPER);
	}
	add(30, 21, TRACK_BIT_UPPER);
	Place(slow, 17, 20);
	slow->cur_speed = 0;
	slow->flags.Set(VehicleRailFlag::OnBuriedTrack);
	if (target == Target::Surface) {
		const auto mouth = TileXY(37, 20);
		SetTileHeight(mouth, 1);
		SetTileHeight(TileXY(37, 21), 1);
		SetTileOwner(mouth, _current_company);
		_unfinished_portals.emplace(mouth, label);
		plan.push_back(step(37));
		REQUIRE(IsBuriedPortalExit(plan.back()));
		for (uint x = 38; x < 42; ++x) MakeRailNormal(TileXY(x, 20), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		auto *goal = Station::Create(TileXY(42, 20));
		goal->owner = _current_company;
		goal->facilities = {StationFacility::Train};
		goal->train_station = TileArea(goal->xy, 1, 1);
		goal->rect.BeforeAddTile(goal->xy, StationRect::ADD_FORCE);
		MakeRailStation(goal->xy, _current_company, goal->index, Axis::X, 0, RAILTYPE_RAIL);
		slow->current_order.MakeGoToStation(goal->index);
		slow->dest_tile = goal->xy;
	} else {
		const auto tile = TileXY(36, 20);
		auto &rail = _buried_tracks.at({0, tile});
		slow->dest_tile = tile;
		if (target == Target::Workshop) {
			auto *depot = Depot::Create(tile);
			depot->buried_level = 0;
			rail.depot = depot->index.base();
			rail.depot_facing = DiagDirection::NE;
			slow->current_order.MakeGoToDepot(depot->index, {OrderDepotTypeFlag::PartOfOrders});
		} else {
			BaseStation *goal;
			if (target == Target::Via) {
				goal = Waypoint::Create(tile);
				slow->current_order.MakeGoToWaypoint(goal->index);
			} else {
				goal = Station::Create(tile);
				slow->current_order.MakeGoToStation(goal->index);
			}
			goal->owner = _current_company;
			goal->buried_level = 0;
			goal->buried_levels.insert(0);
			goal->facilities.Set(StationFacility::Train);
			goal->train_station = TileArea(tile, 1, 1);
			rail.facility = goal->index.base();
		}
	}
	REQUIRE(_underground_reservations.Restore(slow->index, plan, 0, 1));
	auto blocking = step(25);
	if (layout == Layout::OpposingMain) blocking.direction = ReverseTrackdir(blocking.direction);
	REQUIRE(_underground_reservations.Restore(medium->index, {blocking}, 0));
	REQUIRE(_underground_reservations.Restore(fast->index, {step(33)}, 0));
	const auto middle = step(layout == Layout::ThreeRoads || layout == Layout::OpposingMain ? 25 : 28, 21);
	Train *other = nullptr;
	if (three_roads || layout == Layout::BlockedSignal) {
		other = MakeActor(6, 10, 100);
		REQUIRE(_underground_reservations.Restore(other->index, {middle}, 0));
	}
	REQUIRE_FALSE(_underground_reservations.ExtendAtSignal(slow->index));
	CHECK(ReplanBlockedUndergroundSignal(slow) == available);
	const auto &claims = _underground_reservations.Claims();
	const auto &current = claims.at(slow->index);
	REQUIRE(current.end > current.first);
	CHECK(current.route[current.first].tile == plan.front().tile);
	if (available) {
		CHECK(current.route[current.end - 1].tile == TileXY(27, three_roads ? 22 : 21));
		CHECK_FALSE(_underground_reservations.ExtendAtSignal(slow->index));
	} else {
		CHECK(current.end == 1);
		REQUIRE(current.route.size() == plan.size());
		for (size_t i = 0; i < plan.size(); ++i) CHECK(current.route[i].tile == plan[i].tile);
	}
	if (other != nullptr) {
		CHECK_FALSE(_underground_reservations.IsFreeFor(slow->index, middle));
		CHECK(_underground_reservations.IsFreeFor(other->index, middle));
	}
	CHECK(_underground_reservations.HasOpposingReservation(slow->index, step(25)) == (layout == Layout::OpposingMain));
	CHECK_FALSE(_underground_reservations.IsFreeFor(slow->index, step(25)));
	CHECK_FALSE(_underground_reservations.IsFreeFor(slow->index, step(33)));
	CHECK(_underground_reservations.IsFreeFor(medium->index, step(25)));
	CHECK(_underground_reservations.IsFreeFor(fast->index, step(33)));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "YAPF separates a surface depot from two underground depots at the same XY", "[buried-depot-route]")
{
	REQUIRE(_buried_tracks.empty());
	REQUIRE(_unfinished_portals.empty());
	REQUIRE(Depot::GetNumItems() == 0);
	auto cleanup = scope_guard([] {
		_depot_pool.CleanPool();
		_buried_tracks.clear();
		_unfinished_portals.clear();
	});
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	const auto origin = TileXY(20, 20), fork = TileXY(21, 20), mouth = TileXY(24, 20), goal = TileXY(28, 20);
	/* Straight into the portal. The other branch reaches only the surface depot. */
	auto rail = [&](uint x, uint y, TrackBits bits) { MakeRailNormal(TileXY(x, y), _current_company, bits, RAILTYPE_RAIL); };
	for (uint x = 20; x < 24; ++x) rail(x, 20, TRACK_BIT_X);
	rail(21, 20, TRACK_BIT_X | TRACK_BIT_RIGHT);
	for (uint y = 21; y < 24; ++y) {
		rail(21, y, TRACK_BIT_Y);
		rail(28, y, TRACK_BIT_Y);
	}
	rail(21, 24, TRACK_BIT_LEFT);
	for (uint x = 22; x < 28; ++x) rail(x, 24, TRACK_BIT_X);
	rail(28, 24, TRACK_BIT_UPPER);
	auto *surface = Depot::Create(goal);
	MakeRailDepot(goal, _current_company, surface->index, DiagDirection::SE, RAILTYPE_RAIL);
	SetTileHeight(TileXY(25, 20), 1);
	SetTileHeight(TileXY(25, 21), 1);
	SetTileOwner(mouth, _current_company);
	_unfinished_portals.emplace(mouth, label);
	const TileIndex portal_neighbour = TileXY(23, 20);
	REQUIRE(GetUndergroundApproach(portal_neighbour, TRACKDIR_X_SW) == mouth);
	MakeRailDepot(portal_neighbour, _current_company, surface->index, DiagDirection::NE, RAILTYPE_RAIL);
	CHECK(GetUndergroundApproach(portal_neighbour, TRACKDIR_X_SW) == INVALID_TILE);
	MakeRailDepot(portal_neighbour, _current_company, surface->index, DiagDirection::SW, RAILTYPE_RAIL);
	CHECK(GetUndergroundApproach(portal_neighbour, TRACKDIR_X_SW) == mouth);
	rail(23, 20, TRACK_BIT_X);
	const auto workshop = [&](int16_t level) {
		auto *d = Depot::Create(goal);
		d->buried_level = level;
		for (uint x = 25; x <= 28; ++x) {
			const auto tile = TileXY(x, 20);
			_buried_tracks.emplace(std::pair{level, tile}, BuriedTrack{tile, level, label, static_cast<uint8_t>(TRACK_BIT_X), _current_company.base()});
		}
		auto &track = _buried_tracks.at({level, goal});
		track.depot = d->index.base();
		track.depot_facing = DiagDirection::NE;
		return d;
	};
	auto *accessible = workshop(0);
	auto *isolated = workshop(-2);
	Place(slow, 20, 20);
	{
		/* An unassigned train can reach the facing workshop across plain
		 * track, but cannot pass through the rear of an intervening depot. */
		slow->current_order.Free();
		REQUIRE(slow->GetNumOrders() == 0);
		const auto distant = UndergroundStationApproach(slow, portal_neighbour, TRACKDIR_X_SW);
		REQUIRE(distant.size() == 5);
		CHECK(distant.back().tile == goal);
		CHECK(distant.back().entry_level == 0);
		const TileIndex door = TileXY(25, 20);
		auto *door_depot = Depot::Create(door);
		door_depot->buried_level = 0;
		auto &track = _buried_tracks.at({0, door});
		AutoRestoreBackup depot_marker(track.depot, door_depot->index.base());
		AutoRestoreBackup facing(track.depot_facing, DiagDirection::NE);
		const auto entry = UndergroundStationApproach(slow, portal_neighbour, TRACKDIR_X_SW);
		REQUIRE(entry.size() == 2);
		CHECK(entry.front().tile == mouth);
		CHECK(entry.back().tile == door);
		const auto departure = PlanBuriedRailDepotDeparture(*slow, door, 0);
		REQUIRE(departure.size() == 2);
		CHECK(departure.back().tile == mouth);
		track.depot_facing = DiagDirection::SW;
		CHECK(UndergroundStationApproach(slow, portal_neighbour, TRACKDIR_X_SW).empty());
		CHECK(PlanBuriedRailDepotDeparture(*slow, goal, 0).size() == 4);
		track.depot_facing = DiagDirection::NE;
		CHECK(PlanBuriedRailDepotDeparture(*slow, goal, 0).empty());
	}
	slow->SetDestTile(goal);
	const auto route = [&](const Depot *target) {
		slow->current_order.MakeGoToDepot(target->index, {OrderDepotTypeFlag::PartOfOrders});
		return YapfTrainPlanRoute(slow, origin, TRACKDIR_X_SW, 100);
	};
	const auto above = route(surface);
	REQUIRE(above.complete);
	CHECK(above.path.back().tile == goal);
	CHECK(std::ranges::any_of(above.path, [&](const auto &step) { return step.tile == fork && TrackdirToTrack(step.trackdir) == TRACK_RIGHT; }));
	SetDepotReservation(goal, true);
	const auto below = route(accessible);
	REQUIRE(below.complete);
	CHECK(below.path.back().tile == TileXY(23, 20));
	CHECK(std::ranges::any_of(below.path, [&](const auto &step) { return step.tile == fork && TrackdirToTrack(step.trackdir) == TRACK_X; }));
	CHECK_FALSE(route(isolated).complete);

	/* A nearest search must compare actual costs, not just the common XY,
	 * and must not inherit the last explicit (unreachable) order. */
	const auto nearest = [&](int budget = 0) { return YapfTrainFindDepotFrom(slow, origin, TRACKDIR_X_SW, budget); };
	const auto found = nearest();
	REQUIRE(found.buried_depot == accessible->index);
	CHECK(found.tile == goal);
	CHECK_FALSE(found.reverse);
	REQUIRE(found.best_length > 1);
	CHECK(nearest(found.best_length - 1).best_length == UINT_MAX);
	CHECK(nearest(found.best_length).buried_depot == accessible->index);
	{ // A second underground branch competes on cost and direction.
		auto &junction = _buried_tracks.at({0, TileXY(26, 20)});
		AutoRestoreBackup branches(junction.bits, static_cast<uint8_t>(junction.bits | TRACK_BIT_RIGHT));
		const auto branch = [&](uint y) {
			const TileIndex tile = TileXY(26, y);
			auto *d = Depot::Create(tile);
			d->buried_level = 0;
			auto &track = _buried_tracks.emplace(std::pair{0, tile}, BuriedTrack{tile, 0, label, static_cast<uint8_t>(TRACK_BIT_Y), _current_company.base()}).first->second;
			track.depot = d->index.base();
			track.depot_facing = DiagDirection::NW;
			return d;
		};
		const auto *near = branch(21);
		const auto *equal = branch(22);
		CHECK(nearest().buried_depot == near->index);
		CHECK(nearest().best_length + YAPF_TILE_LENGTH == found.best_length);
		/* Turn the short stop into ordinary track to expose the equal-cost
		 * pair. The original straight track is enumerated first. */
		auto &short_track = _buried_tracks.at({0, near->xy});
		short_track.depot = UINT16_MAX;
		short_track.depot_facing = DiagDirection::Invalid;
		CHECK(nearest().buried_depot == accessible->index);
		CHECK(nearest().best_length == found.best_length);
		auto &straight = _buried_tracks.at({0, TileXY(27, 20)});
		straight.signals = TrackdirToTrackdirBits(TRACKDIR_X_NE);
		straight.one_way = TRACK_BIT_X;
		CHECK(nearest().buried_depot == equal->index);
		CHECK(nearest().best_length == found.best_length);
		CHECK(nearest(found.best_length - 1).best_length == UINT_MAX);
		straight.signals = TRACKDIR_BIT_NONE;
		straight.one_way = TRACK_BIT_NONE;
		CHECK(nearest().buried_depot == accessible->index);
		CHECK(slow->current_order.GetDestination() == isolated->index);
		CHECK(HasDepotReservation(goal));
		CHECK(_underground_reservations.Claims().empty());
	}
	{
		REQUIRE(slow->current_order.GetDestination() == isolated->index);
		const Order original(slow->current_order);
		auto restore_order = scope_guard([&] { slow->current_order = original; });
		/* The workshop alone belongs to the other company. Its surface
		 * neighbour, approach and portal still belong to this train. */
		AutoRestoreBackup sharing(_settings_game.economy.infrastructure_sharing[0], false);
		auto &rail = _buried_tracks.at({0, goal});
		const auto *depot = FindBuriedRailDepot(goal, 0);
		REQUIRE(depot == accessible);
		AutoRestoreBackup track_owner(rail.owner, uint8_t{1});
		CHECK_FALSE(route(accessible).complete);
		CHECK(nearest().buried_depot == DepotID::Invalid());
		CHECK(CmdBuriedDepotStartStop({}, goal, 0, depot->index, true).Failed());
		_settings_game.economy.infrastructure_sharing[0] = true;
		CHECK(route(accessible).complete);
		CHECK(nearest().buried_depot == accessible->index);
		CHECK(CmdBuriedDepotStartStop({}, goal, 0, depot->index, true).Succeeded());
		CHECK(CmdBuriedDepotMassAutoReplace({}, goal, 0, depot->index).Succeeded());
		CHECK(CmdBuriedDepotStartStop({}, goal, -2, depot->index, true).Failed());
	}
	auto &approach = _buried_tracks.at({0, TileXY(26, 20)});
	approach.one_way = TRACK_BIT_X;
	approach.signals = TrackdirToTrackdirBits(TRACKDIR_X_NE);
	const auto blocked = nearest();
	CHECK(blocked.buried_depot == DepotID::Invalid());
	CHECK(blocked.tile == surface->xy);
	CHECK(blocked.best_length > found.best_length);
	approach.one_way = TRACK_BIT_NONE;
	approach.signals = TRACKDIR_BIT_NONE;
	auto *nearby = Depot::Create(TileXY(21, 22));
	MakeRailDepot(nearby->xy, _current_company, nearby->index, DiagDirection::NW, RAILTYPE_RAIL);
	YapfNotifyTrackLayoutChange(nearby->xy, TRACK_Y);
	const auto closer = nearest();
	CHECK(closer.buried_depot == DepotID::Invalid());
	CHECK(closer.tile == nearby->xy);
	CHECK(closer.best_length < found.best_length);
	CHECK(slow->current_order.GetDestination() == isolated->index);
	CHECK(HasDepotReservation(goal));
	CHECK(_underground_reservations.Claims().empty());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Buried workshop is not a waypoint construction target", "[buried-depot]")
{
	AutoRestoreBackup distant(_settings_game.station.distant_join_stations, true);
	AutoRestoreBackup spread(_settings_game.station.station_spread, uint8_t{16});
	if (StationClass::GetClassCount() == 0) StationClass::Reset();
	Company::Get(_current_company)->avail_railtypes.Set(RAILTYPE_RAIL);
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	REQUIRE(ValParamRailType(RAILTYPE_RAIL));
	REQUIRE(GetRailTypeByLabel(RAILTYPE_LABEL_RAIL) == RAILTYPE_RAIL);
	REQUIRE(_buried_tracks.empty());
	auto cleanup = scope_guard([] {
		_buried_tracks.clear();
		_depot_pool.CleanPool();
	});

	const auto depot_tile = TileXY(25, 25);
	const auto gap_tile = TileXY(25, 26);
	const auto label = FlattenNewGRFLabel(GetRailTypeInfo(RAILTYPE_RAIL)->label);
	auto add_rail = [&](TileIndex tile, int16_t level) -> BuriedTrack & {
		return _buried_tracks.emplace(std::pair{level, tile}, BuriedTrack{tile, level, label, static_cast<uint8_t>(TRACK_BIT_X), _current_company.base()}).first->second;
	};
	auto *depot = Depot::Create(depot_tile);
	depot->buried_level = 0;
	auto &depot_rail = add_rail(depot_tile, 0);
	depot_rail.depot = depot->index.base();
	depot_rail.depot_facing = DiagDirection::SW;
	add_rail(depot_tile, -1);
	add_rail(gap_tile, 0);

	CHECK(FindBuriedRailDepot(depot_tile, 0) == depot);
	CHECK(FindBuriedRailDepot(gap_tile, 0) == nullptr);
	CHECK(FindBuriedRailDepot(depot_tile, -1) == nullptr);
	CHECK(FindBuriedRailDepot(depot_tile, INT16_MIN) == nullptr);
	CHECK(ValidateBuriedRailDepots());

	const auto build = [&](TileIndex tile, int16_t level, bool adjacent) {
		return CmdBuriedFacility({}, tile, tile, level, Axis::X, STAT_CLASS_WAYP, 0, RAILTYPE_RAIL, StationID::Invalid(), adjacent, INVALID_TRACK);
	};
	CHECK(build(depot_tile, 0, true).Failed());
	CHECK(build(depot_tile, 0, false).Failed());
	CHECK(GetAdjacentBuriedFacilities(TileArea(gap_tile, 1, 1), 0, _current_company, true).empty());

	const auto depot_id = depot->index;
	REQUIRE(CmdRemoveBuriedRailDepot({}, depot_tile, 0, true).Succeeded());
	CHECK(Depot::IsValidID(depot_id));
	REQUIRE(CmdRemoveBuriedRailDepot(DoCommandFlag::Execute, depot_tile, 0, true).Succeeded());
	CHECK_FALSE(Depot::IsValidID(depot_id));
	CHECK(FindBuriedRailDepot(depot_tile, 0) == nullptr);
	CHECK(_buried_tracks.at({0, depot_tile}).bits == TRACK_BIT_X);
	CHECK(ValidateBuriedRailDepots());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "PBS - straight extensions respect the back of one-way signal setting", "[buried-no-route]")
{
	const bool enabled = GENERATE(false, true);
	AutoRestoreBackup setting(_settings_game.pf.back_of_one_way_pbs_waiting_point, enabled);
	const auto last = TileXY(32, 12);
	MakeRailNormal(last, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	BackSignal(33, SignalType::PathOneWay);
	CHECK(IsSafeWaitingPosition(slow, last, TRACKDIR_X_SW, true) == enabled);
	CHECK_FALSE(IsSafeWaitingPosition(slow, last, TRACKDIR_X_SW, false));
	CHECK(HasOnewaySignalBlockingTrackdir(TileXY(33, 12), TRACKDIR_X_SW));
	SetPresentSignals(TileXY(33, 12), SignalAlongTrackdir(TRACKDIR_X_SW));
	CHECK(IsSafeWaitingPosition(slow, last, TRACKDIR_X_SW, true));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Legacy buried depot departure plans from the depot layer and facing", "[buried-depot-departure]")
{
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	REQUIRE(_buried_tracks.empty());
	REQUIRE(_underground_reservations.Claims().empty());
	auto cleanup = scope_guard([] {
		_buried_tracks.clear();
		_depot_pool.CleanPool();
	});

	const TileIndex center = TileXY(25, 25);
	const auto add_rail = [&](TileIndex tile, int16_t level) -> BuriedTrack & {
		const auto label = FlattenNewGRFLabel(GetRailTypeInfo(RAILTYPE_RAIL)->label);
		return _buried_tracks.emplace(std::pair{level, tile}, BuriedTrack{tile, level, label, static_cast<uint8_t>(TRACK_BIT_X), _current_company.base()}).first->second;
	};
	const auto add_depot = [&](TileIndex tile, int16_t level, DiagDirection dir) {
		auto *d = Depot::Create(tile);
		d->buried_level = level;
		auto &rail = add_rail(tile, level);
		rail.depot = d->index.base();
		rail.depot_facing = (dir >= DiagDirection::End ? DiagDirection::NE : dir);
		rail.style = 0;
		return d;
	};
	const auto add_waypoint = [&](TileIndex tile, int16_t level, uint16_t style) {
		auto *wp = Waypoint::Create(tile);
		wp->owner = _current_company;
		wp->buried_level = level;
		wp->buried_levels.insert(level);
		wp->facilities.Set(StationFacility::Train);
		wp->train_station = TileArea(tile, 1, 1);
		auto &rail = add_rail(tile, level);
		rail.facility = wp->index.base();
		rail.style = style;
		return wp->index;
	};
	constexpr auto facing = std::array{DiagDirection::SW, DiagDirection::NE};
	constexpr auto levels = std::array<int16_t, 2>{0, -2};
	std::array<TileIndex, 2> steps, goals;
	std::array<StationID, 2> targets;
	for (size_t i = 0; i < facing.size(); ++i) {
		steps[i] = TileAddByDiagDir(center, facing[i]);
		goals[i] = TileAddByDiagDir(steps[i], facing[i]);
		add_depot(center, levels[i], facing[i]);
		add_rail(steps[i], levels[i]);
		targets[i] = add_waypoint(goals[i], levels[i], 0);
	}
	MakeRailNormal(center, _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrack(center, TRACK_Y, false));
	for (size_t i = 0; i < facing.size(); ++i) {
		slow->current_order.MakeGoToWaypoint(targets[i]);
		const auto identity = ResolveRailDepotIdentity(center, levels[i]);
		REQUIRE(identity.has_value());
		CHECK(identity->level == levels[i]);
		CHECK(identity->id == _buried_tracks.at({levels[i], center}).depot);
		CHECK_FALSE(ResolveRailDepotIdentity(center, std::nullopt).has_value());
		const auto plan = PlanBuriedRailDepotDeparture(*slow, center, levels[i]);
		REQUIRE(plan.size() == 3);
		CHECK(plan.front().tile == center);
		CHECK(plan.front().direction == DiagDirToDiagTrackdir(facing[i]));
		CHECK(plan[1].tile == steps[i]);
		CHECK(plan.back().tile == goals[i]);
		CHECK(plan.back().entry_level == levels[i]);
		CHECK(PlanBuriedRailDepotDeparture(*slow, center, levels[1 - i]).empty());
	}
	/* A through order cannot cross either face of a depot. A direct order
	 * may enter only through the door, independently on both layers. */
	for (size_t i = 0; i < facing.size(); ++i) {
		_buried_tracks.erase({levels[i], steps[i]});
		auto *middle = add_depot(steps[i], levels[i], facing[i]);
		auto &rail = _buried_tracks.at({levels[i], steps[i]});
		for (const auto door : facing) {
			rail.depot_facing = door;
			slow->current_order.MakeGoToWaypoint(targets[i]);
			CHECK(PlanBuriedRailDepotDeparture(*slow, center, levels[i]).empty());
			slow->current_order.MakeGoToDepot(middle->index, {OrderDepotTypeFlag::PartOfOrders});
			const auto direct = PlanBuriedRailDepotDeparture(*slow, center, levels[i]);
			CHECK(direct.size() == (door == facing[i] ? 0 : 2));
		}
		rail.depot = UINT16_MAX;
		rail.depot_facing = DiagDirection::Invalid;
		slow->current_order.MakeGoToWaypoint(targets[i]);
	}
	_buried_tracks.at({levels[1], steps[1]}).one_way = TRACK_BIT_X;
	_buried_tracks.at({levels[1], steps[1]}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
	CHECK(PlanBuriedRailDepotDeparture(*slow, center, levels[1]).empty());
	_buried_tracks.at({levels[1], center}).depot_facing = static_cast<DiagDirection>(9 >> 1);
	CHECK(PlanBuriedRailDepotDeparture(*slow, center, levels[1]).empty());
	CHECK(_underground_reservations.Claims().empty());
	CHECK(GetReservedTrackbits(center) == TRACK_BIT_Y);

	SECTION("An unassigned train can reach a plain buffer and return without creating orders") {
		slow->current_order.Free();
		REQUIRE(slow->GetNumOrders() == 0);
		_buried_tracks.at({0, goals[0]}).facility = UINT16_MAX;
		for (int x = 28; x <= 42; ++x) add_rail(TileXY(x, 25), 0);
		const auto route = PlanBuriedRailDepotDeparture(*slow, center, 0);
		REQUIRE(!route.empty());
		CHECK(route.back().tile == TileXY(42, 25));
		CHECK(slow->GetNumOrders() == 0);
		CHECK(_underground_reservations.Claims().empty());
		CHECK(GetReservedTrackbits(center) == TRACK_BIT_Y);
	}

	SECTION("A disconnected order keeps its identity and can use a real turnaround") {
		slow->current_order.MakeGoToWaypoint(targets[1]);
		_buried_tracks.at({0, goals[0]}).facility = UINT16_MAX;
		for (int x = 28; x <= 42; ++x) add_rail(TileXY(x, 25), 0);
		uint64_t cost = 0;
		CHECK(PlanBuriedRailDepotDeparture(*slow, center, 0, &cost).empty());
		CHECK(cost == UINT64_MAX);
		const auto buffer = PlanBuriedRailDepotDeparture(*slow, center, 0);
		REQUIRE_FALSE(buffer.empty());
		CHECK(buffer.back().tile == TileXY(42, 25));
		AutoRestoreBackup back(_settings_game.pf.back_of_one_way_pbs_waiting_point, false);
		auto &reverse = _buried_tracks.at({0, TileXY(39, 25)});
		reverse.one_way = TRACK_BIT_X;
		reverse.signals = TrackdirToTrackdirBits(TRACKDIR_X_NE);
		CHECK(PlanBuriedRailDepotDeparture(*slow, center, 0).empty());
		_settings_game.pf.back_of_one_way_pbs_waiting_point = true;
		const auto allowed = PlanBuriedRailDepotDeparture(*slow, center, 0);
		REQUIRE_FALSE(allowed.empty());
		CHECK(allowed.back().tile == TileXY(38, 25));
		_settings_game.pf.back_of_one_way_pbs_waiting_point = false;
		_buried_tracks.at({0, TileXY(34, 25)}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
		const auto head = PlanBuriedRailDepotDeparture(*slow, center, 0);
		REQUIRE_FALSE(head.empty());
		CHECK(head.back().tile == TileXY(33, 25));
		CHECK(slow->current_order.GetDestination().ToStationID() == targets[1]);
		CHECK(_underground_reservations.Claims().empty());
		CHECK(GetReservedTrackbits(center) == TRACK_BIT_Y);
	}
	SECTION("A blocked first signal does not leave a depot-only claim") {
		slow->current_order.MakeGoToWaypoint(targets[0]);
		slow->tile = center;
		slow->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
		slow->track = TRACK_BIT_DEPOT;
		slow->vehstatus.Set(VehState::Hidden);
		slow->cur_speed = slow->subspeed = 0;
		slow->x_pos = TileX(center) * TILE_SIZE + TILE_SIZE / 2;
		slow->y_pos = TileY(center) * TILE_SIZE + TILE_SIZE / 2;
		slow->z_pos = 0;
		const auto release = [](VehicleID owner) {
			const auto &claims = _underground_reservations.Claims();
			const auto found = claims.find(owner);
			if (found != claims.end()) _underground_reservations.ReleaseThrough(owner, found->second.route.size());
		};
		auto release_claims = scope_guard([&] { release(slow->index); release(fast->index); });
		const UndergroundRouteStep outbound{steps[0], TRACKDIR_X_SW, 0, 0};
		_buried_tracks.at({0, steps[0]}).signals = TrackdirToTrackdirBits(outbound.direction);
		REQUIRE(PlanBuriedRailDepotDeparture(*slow, center, 0).size() == 3);
		REQUIRE(_underground_reservations.Restore(fast->index, {outbound}, 0));
		CHECK_FALSE(_underground_reservations.TryReserveDepotDeparture(*slow, center, 0));
		CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
		CHECK(_underground_reservations.IsDirectionReserved(steps[0], 0, TRACKDIR_X_SW));
		CHECK(_underground_reservations.Claims().contains(fast->index));
		CHECK(slow->track == TRACK_BIT_DEPOT);
		CHECK(slow->vehstatus.Test(VehState::Hidden));
		CHECK(slow->cur_speed == 0);
		CHECK(GetReservedTrackbits(center) == TRACK_BIT_Y);
		release(fast->index);

		CHECK_FALSE(_underground_reservations.TryReserveDepotDeparture(*slow, center, -2));
		REQUIRE(_underground_reservations.TryReserveDepotDeparture(*slow, center, 0));
		const auto &claim = _underground_reservations.Claims().at(slow->index);
		CHECK(claim.first == 0);
		REQUIRE(claim.end >= 2);
		CHECK(claim.route[1].tile == outbound.tile);
		CHECK(claim.route[1].direction == outbound.direction);
		CHECK(claim.route[1].entry_level == outbound.entry_level);
		CHECK_FALSE(_underground_reservations.TryReserveDepotDeparture(*slow, center, 0));
		CHECK(GetReservedTrackbits(center) == TRACK_BIT_Y);
	}
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Drive-through buried depots between back-to-back workshops", "[buried-depot-through]")
{
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	AutoRestoreBackup drive_through(_settings_game.vehicle.drive_through_train_depot, true);
	AutoRestoreBackup no_temporary(_settings_game.vehicle.train_no_depot_temporary_stop, false);
	AutoRestoreBackup flip_allowed(_settings_game.difficulty.train_flip_reverse_allowed, TrainFlipReversingAllowed::All);
	REQUIRE(_buried_tracks.empty());
	REQUIRE(_underground_reservations.Claims().empty());
	auto cleanup = scope_guard([] {
		_buried_tracks.clear();
		_depot_pool.CleanPool();
		_station_pool.CleanPool();
	});

	const auto add_rail = [&](TileIndex tile) -> BuriedTrack & {
		const auto label = FlattenNewGRFLabel(GetRailTypeInfo(RAILTYPE_RAIL)->label);
		return _buried_tracks.emplace(std::pair{0, tile}, BuriedTrack{tile, 0, label, static_cast<uint8_t>(TRACK_BIT_X), _current_company.base()}).first->second;
	};
	const auto add_depot = [&](TileIndex tile, DiagDirection dir) {
		auto *d = Depot::Create(tile);
		d->buried_level = 0;
		auto &rail = add_rail(tile);
		rail.depot = d->index.base();
		rail.depot_facing = dir;
		return d;
	};
	const auto add_waypoint = [&](TileIndex tile) {
		auto *wp = Waypoint::Create(tile);
		wp->owner = _current_company;
		wp->buried_level = 0;
		wp->buried_levels.insert(0);
		wp->facilities.Set(StationFacility::Train);
		wp->train_station = TileArea(tile, 1, 1);
		auto &rail = add_rail(tile);
		rail.facility = wp->index.base();
		return wp;
	};

	const TileIndex tile_a = TileXY(25, 25);
	const TileIndex tile_b = TileAddByDiagDir(tile_a, DiagDirection::SW);
	const auto *ahead = add_waypoint(TileAddByDiagDir(tile_a, DiagDirection::NE));
	const auto *behind = add_waypoint(TileAddByDiagDir(tile_b, DiagDirection::SW));
	auto *a = add_depot(tile_a, DiagDirection::NE);
	auto *b = add_depot(tile_b, DiagDirection::SW);

	const auto set_sheltered = [&](const Depot &depot) {
		slow->tile = depot.xy;
		slow->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
		slow->track = TRACK_BIT_DEPOT;
		slow->vehstatus.Set(VehState::Hidden);
		slow->z_pos = depot.buried_level * int(TILE_HEIGHT);
		slow->x_pos = TileX(depot.xy) * TILE_SIZE + TILE_SIZE / 2;
		slow->y_pos = TileY(depot.xy) * TILE_SIZE + TILE_SIZE / 2;
		slow->cur_speed = slow->subspeed = 0;
		slow->UpdatePosition();
	};

	/* The target lies behind the pair: depart through the rear workshop.
	 * The surface entry flip leaves the train reversed until it relocates. */
	set_sheltered(*a);
	slow->vehicle_flags.Set(VehicleFlag::DrivingBackwards);
	slow->flags.Set(VehicleRailFlag::Reversed);
	slow->current_order.MakeGoToWaypoint(behind->index);
	CHECK(PlanBuriedRailDepotDeparture(*slow, tile_a, 0).empty());
	REQUIRE_FALSE(PlanBuriedRailDepotDeparture(*slow, tile_b, 0).empty());
	CHECK(ChooseThroughBuriedRailDepot(*slow, *a) == b);
	CHECK(slow->tile == tile_b);
	CHECK(slow->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot));
	CHECK_FALSE(slow->flags.Test(VehicleRailFlag::Reversed));
	CHECK_FALSE(slow->vehicle_flags.Test(VehicleFlag::DrivingBackwards));
	CHECK(slow->direction == DiagDirToDir(DiagDirection::SW));
	CHECK(slow->track == TRACK_BIT_DEPOT);
	CHECK(slow->vehstatus.Test(VehState::Hidden));
	CHECK(GetShelteredBuriedRailDepot(*slow) == b);
	CHECK(slow->x_pos == TileX(tile_b) * TILE_SIZE + TILE_SIZE / 2);
	CHECK(slow->y_pos == TileY(tile_b) * TILE_SIZE + TILE_SIZE / 2);
	CHECK(slow->z_pos == 0);

	/* The target lies ahead: depart from the current workshop unchanged. */
	set_sheltered(*a);
	slow->current_order.MakeGoToWaypoint(ahead->index);
	REQUIRE_FALSE(PlanBuriedRailDepotDeparture(*slow, tile_a, 0).empty());
	CHECK(ChooseThroughBuriedRailDepot(*slow, *a) == a);
	CHECK(slow->tile == tile_a);
	CHECK(GetShelteredBuriedRailDepot(*slow) == a);

	/* Without the setting the rear workshop is never used. */
	_settings_game.vehicle.drive_through_train_depot = false;
	slow->current_order.MakeGoToWaypoint(behind->index);
	CHECK(ChooseThroughBuriedRailDepot(*slow, *a) == a);
	CHECK(slow->tile == tile_a);

	/* Full tick run through the pair. A train that may not flip over goes out with the end first that came in last, and the rest of it has to follow. */
	const bool longer = GENERATE(false, true);
	if (longer) {
		_settings_game.difficulty.train_flip_reverse_allowed = TrainFlipReversingAllowed::None;
		slow->SetNext(medium);
		medium->ClearFrontEngine();
		for (Train *u : {slow, medium}) u->gcache.cached_veh_length = VEHICLE_LENGTH;
		slow->gcache.cached_total_length = 2 * VEHICLE_LENGTH;
	}
	_settings_game.vehicle.drive_through_train_depot = true;
	set_sheltered(*a);
	if (longer) {
		medium->tile = slow->tile;
		medium->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
		medium->track = TRACK_BIT_DEPOT;
		medium->vehstatus.Set(VehState::Hidden);
		medium->vehicle_flags.Set(VehicleFlag::DrivingBackwards);
		medium->x_pos = slow->x_pos;
		medium->y_pos = slow->y_pos;
		medium->UpdatePosition();
	}
	slow->vehicle_flags.Set(VehicleFlag::DrivingBackwards);
	slow->flags.Set(VehicleRailFlag::Reversed);
	slow->current_order.MakeGoToWaypoint(behind->index);
	DeleteVehicleOrders(slow);
	slow->orders = OrderList::Create(Order(slow->current_order), slow);
	slow->primary_order = slow->orders->index;
	auto order_cleanup = scope_guard([&] { DeleteVehicleOrders(slow); });
	slow->gcache.cached_power = 1000;
	slow->gcache.cached_weight = 100;
	slow->vehstatus.Reset(VehState::Stopped);
	BindTrainPrimary(slow, slow);
	if (longer) REQUIRE(slow->GetMovingFront() == medium);
	for (int i = 0; i < 100 && slow->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot); ++i) {
		REQUIRE(slow->Tick());
	}
	if (longer) {
		CHECK(slow->GetMovingFront() == slow);
		CHECK(medium->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot));
		for (int i = 0; i < 100 && medium->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot); ++i) REQUIRE(slow->Tick());
		CHECK_FALSE(medium->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot));
		CHECK(medium->tile == tile_b);
	}
	CHECK(slow->tile == tile_b);
	CHECK_FALSE(slow->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Cloning a template uses the selected train workshop even below a reserved surface depot", "[buried-template]")
{
	REQUIRE(_buried_tracks.empty());
	REQUIRE(TemplateVehicle::GetNumItems() == 0);
	AutoRestoreBackup headless(_network_dedicated, true);
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	AutoRestoreBackup limit(_settings_game.vehicle.max_trains, UnitID{100});
	AutoRestoreBackup price(_price[Price::BuildVehicleTrain], Money{10000});
	AutoRestoreBackup funds(_settings_game.difficulty.infinite_money, false);
	auto *company = Company::Get(_current_company);
	company->avail_railtypes.Set(RAILTYPE_RAIL);
	company->money = 1000000;
	engine->company_avail.Set(_current_company);
	engine->info.cargo_type = CargoType{0};
	slow->cargo_type = engine->info.cargo_type;
	engine->info.climates.Set(_settings_game.game_creation.landscape);
	engine->VehInfo<RailVehicleInfo>().railtypes.Set(RAILTYPE_RAIL);
	engine->VehInfo<RailVehicleInfo>().cost_factor = 128;
	SavedRandomSeeds saved;
	SaveRandomSeeds(&saved);
	Town::Create(TileXY(32, 32));
	RebuildTownKdtree();
	auto cleanup = scope_guard([&] {
		RestoreRandomSeeds(saved);
		_template_pool.CleanPool();
		_vehicle_pool.CleanPool();
		_depot_pool.CleanPool();
		_buried_tracks.clear();
		_town_pool.CleanPool();
		RebuildTownKdtree();
	});
	const TileIndex tile = TileXY(25, 25);
	auto *surface = Depot::Create(tile);
	MakeRailDepot(tile, _current_company, surface->index, DiagDirection::NE, RAILTYPE_RAIL);
	SetDepotReservation(tile, true);
	const auto exec = DoCommandFlag::Execute;
	for (int16_t z : {-1, -2}) REQUIRE(CmdBuildBuriedRailDepot(exec, tile, z, RAILTYPE_RAIL, DiagDirection::SW).Succeeded());
	const auto *upper = FindBuriedRailDepot(tile, -1);
	const auto *lower = FindBuriedRailDepot(tile, -2);
	REQUIRE(upper != nullptr);
	REQUIRE(lower != nullptr);
	BindTrainPrimary(slow, slow);
	const auto *tv = TemplateVehicleFromVirtualTrain(slow);
	REQUIRE(tv != nullptr);
	const auto count = Train::GetNumItems();
	CHECK(CmdCloneBuriedRailVehicleFromTemplate(exec, tile, -2, upper->index, tv->index).Failed());
	CHECK(CmdCloneBuriedRailVehicleFromTemplate(exec, tile, -1, lower->index, tv->index).Failed());
	CHECK(CmdCloneBuriedRailVehicleFromTemplate(exec, tile, -2, surface->index, tv->index).Failed());
	CHECK(CmdCloneBuriedRailVehicleFromTemplate(exec, tile, -2, lower->index, TemplateID::Invalid()).Failed());
	CHECK(CmdCloneBuriedRailVehicleFromTemplate(exec, TileXY(26, 25), -2, lower->index, tv->index).Failed());
	REQUIRE(IsEngineBuildable(engine->index, VehicleType::Train, _current_company));
	SavedRandomSeeds before, after;
	SaveRandomSeeds(&before);
	const auto quote = CmdCloneBuriedRailVehicleFromTemplate({}, tile, -2, lower->index, tv->index);
	SaveRandomSeeds(&after);
	REQUIRE(quote.Succeeded());
	REQUIRE(quote.GetCost() > 0);
	const auto native = CmdCloneVehicleFromTemplate({}, tile, tv->index);
	REQUIRE(native.Succeeded());
	CHECK(native.GetCost() == quote.GetCost());
	CHECK(before.random.state[0] == after.random.state[0]);
	CHECK(before.random.state[1] == after.random.state[1]);
	CHECK(Train::GetNumItems() == count);
	{
		AutoRestoreBackup insufficient(company->money, Money{0});
		CHECK(CmdCloneBuriedRailVehicleFromTemplate(exec, tile, -2, lower->index, tv->index).Failed());
		CHECK(Train::GetNumItems() == count);
	}
	const auto built = CmdCloneBuriedRailVehicleFromTemplate(exec, tile, -2, lower->index, tv->index);
	REQUIRE(built.Succeeded());
	CHECK(built.GetCost() == quote.GetCost());
	REQUIRE(built.GetResultData<VehicleID>().has_value());
	const auto *copy = Train::Get(*built.GetResultData<VehicleID>());
	CHECK(GetShelteredBuriedRailDepot(*copy) == lower);
	CHECK(copy->IsStoppedInDepot());
	CHECK(copy->engine_type == slow->engine_type);
	CHECK_FALSE(copy->IsVirtual());
	CHECK(Train::GetNumItems() == count + 1);
	CHECK(HasDepotReservation(tile));
	CHECK(TemplateVehicle::GetNumItems() == 1);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Template replacement reuses stock only on the incoming depot layer", "[buried-depot-replacement]")
{
	const auto tile = TileXY(25, 25);
	Place(slow, 25, 25);
	Place(medium, 25, 25);
	slow->track = medium->track = TRACK_BIT_DEPOT;
	slow->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
	medium->vehstatus.Set(VehState::Hidden);
	medium->SetFreeWagon();
	TemplateDepotVehicles donors;
	donors.Init(tile);
	REQUIRE(donors.vehicles.count(medium->index) == 1);
	CHECK(donors.ContainsEngine(medium->engine_type, slow) == nullptr);
	medium->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
	CHECK(donors.ContainsEngine(medium->engine_type, slow) == medium);
	medium->z_pos += TILE_HEIGHT;
	CHECK(donors.ContainsEngine(medium->engine_type, slow) == nullptr);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "A sheltered legacy buried depot arrival services once without clearing the surface depot", "[buried-depot-arrival]")
{
	REQUIRE(_buried_tracks.empty());
	REQUIRE(_underground_reservations.Claims().empty());
	const TileIndex tile = TileXY(25, 25);
	constexpr int16_t level = -2;
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	auto *surface = Depot::Create(tile);
	MakeRailDepot(tile, _current_company, surface->index, DiagDirection::NE, RAILTYPE_ELECTRIC);
	SetDepotReservation(tile, true);

	auto *depot = Depot::Create(tile);
	depot->buried_level = level;
	const auto label = FlattenNewGRFLabel(GetRailTypeInfo(RAILTYPE_RAIL)->label);
	auto &rail = _buried_tracks.emplace(std::pair{level, tile}, BuriedTrack{tile, level, label, static_cast<uint8_t>(TRACK_BIT_X), _current_company.base()}).first->second;
	rail.depot = depot->index.base();
	rail.depot_facing = DiagDirection::SW;

	Train *tail = MakeTrain();
	tail->owner = slow->owner;
	slow->SetNext(tail);
	auto cleanup = scope_guard([&] {
		if (auto it = _underground_reservations.Claims().find(slow->index); it != _underground_reservations.Claims().end()) {
			_underground_reservations.ReleaseThrough(slow->index, it->second.route.size());
		}
		_buried_tracks.clear();
		slow->SetNext(nullptr);
		delete depot;
		delete surface;
	});

	for (Train *part : {slow, tail}) {
		Place(part, 25, 25);
		part->z_pos = level * int(TILE_HEIGHT);
		part->vehstatus.Set(VehState::Hidden);
	}
	slow->track = TRACK_BIT_DEPOT;
	tail->track = TRACK_BIT_X;
	const auto check_capture = [&](std::optional<int16_t> front_level, std::optional<int16_t> rear_level) {
		const auto fleet = DebugPort::CaptureTrains({"client", "game", true, false, 1, 1});
		const auto it = std::ranges::find(fleet->trains, slow->index.base(), &DebugPort::TrainData::id);
		REQUIRE(it != fleet->trains.end());
		CHECK(it->depot);
		CHECK_FALSE(it->head_buried);
		CHECK(it->head_depot_level == front_level);
		CHECK(it->tail_depot_level == rear_level);
	};
	check_capture(std::nullopt, std::nullopt);
	/* An unmarked surface vehicle must never acquire underground identity. */
	CHECK(GetShelteredBuriedRailDepot(*slow) == nullptr);
	CHECK(slow->GetDepotFacing() == DiagDirection::NE);
	CHECK(slow->GetRunningRailType() == RAILTYPE_ELECTRIC);
	slow->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
	CHECK(GetShelteredBuriedRailDepot(*slow) == depot);
	CHECK(slow->GetDepotFacing() == DiagDirection::SW);
	check_capture(level, std::nullopt);
	CHECK(slow->GetRunningRailType() == RAILTYPE_RAIL);
	VehicleList engines, wagons;
	BuildDepotVehicleList(VehicleType::Train, tile, &engines, &wagons);
	CHECK(engines.empty());
	CHECK(wagons.empty());
	const auto upper = ResolveRailDepotIdentity(tile, std::nullopt);
	const auto lower = ResolveRailDepotIdentity(tile, level);
	REQUIRE(upper.has_value());
	REQUIRE(lower.has_value());
	CHECK(upper->id == surface->index);
	CHECK(lower->id == depot->index);
	CHECK_FALSE(ResolveRailDepotIdentity(tile, 0).has_value());
	BuildRailDepotVehicleList(*lower, &engines, &wagons);
	REQUIRE(engines.size() == 1);
	CHECK(engines.front() == slow);
	slow->flags.Reset(VehicleRailFlag::ShelteredInBuriedDepot);
	BuildRailDepotVehicleList(*upper, &engines, nullptr);
	REQUIRE(engines.size() == 1);
	CHECK(engines.front() == slow);
	BuildRailDepotVehicleList(*lower, &engines, nullptr);
	CHECK(engines.empty());
	slow->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
	BuildRailDepotVehicleList(*upper, &engines, &wagons);
	CHECK(engines.empty());
	auto stale = *lower;
	stale.id = surface->index;
	engines.push_back(slow);
	BuildRailDepotVehicleList(stale, &engines, &engines, true);
	CHECK(engines.empty());
	CHECK(GetShelteredBuriedRailDepot(*tail) == nullptr);
	slow->current_order.MakeGoToDepot(depot->index, {});
	slow->breakdown_chance = 19;
	/* The slope-approach save owns the line through the depot and on to
	 * the following station. Keep the shorter terminal-only case too. */
	const bool through = GENERATE(false, true);
	std::vector<UndergroundRouteStep> approach{{tile, TRACKDIR_X_SW, level, level}};
	if (through) {
		approach.insert(approach.begin(), {TileXY(24, 25), TRACKDIR_X_SW, level, level});
		approach.push_back({TileXY(26, 25), TRACKDIR_X_SW, level, level});
	}
	REQUIRE(_underground_reservations.Restore(slow->index, approach, 0));

	CHECK_FALSE(CompleteBuriedRailDepotArrival(*slow, tile, level));
	CHECK(slow->breakdown_chance == 19);
	REQUIRE(_underground_reservations.Claims().contains(slow->index));
	CHECK(_underground_reservations.Claims().at(slow->index).end == approach.size());
	tail->track = TRACK_BIT_DEPOT;
	tail->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
	check_capture(level, level);
	CHECK_FALSE(CompleteBuriedRailDepotArrival(*slow, tile, 0));
	CHECK(CmdBuriedDepotSellAll({}, tile, level, DepotID::Invalid()).Failed());
	CHECK(CmdBuriedDepotMassAutoReplace({}, tile, level, DepotID::Invalid()).Failed());
	CHECK(CmdBuriedDepotMassAutoReplace({}, tile, 0, depot->index).Failed());
	CHECK(CmdBuriedDepotStartStop({}, tile, 0, depot->index, true).Failed());
	CHECK(CmdCloneBuriedRailVehicle({}, tile, level, DepotID::Invalid(), slow->index, true).Failed());
	CHECK(CmdBuildBuriedRailVehicle({}, tile, 0, depot->index, slow->engine_type, false, INVALID_CARGO, ClientID::Invalid).Failed());
	{
		AutoRestoreBackup stopped_speed(slow->cur_speed, decltype(slow->cur_speed){0});
		CHECK(slow->IsChainInDepot());
		AutoRestoreBackup saved_status(slow->vehstatus, AutoRestoreBackupNoNewValueTag{});
		slow->vehstatus.Set(VehState::Stopped);
		REQUIRE(slow->IsStoppedInDepot());
		const DepotCommandFlags sell{DepotCommandFlag::Specific, DepotCommandFlag::Sell};
		CHECK(slow->SendToDepot({}, sell, tile).Failed());
		CHECK(slow->SendToDepot({}, sell, tile, depot->index).Succeeded());
		tail->flags.Reset(VehicleRailFlag::ShelteredInBuriedDepot);
		CHECK_FALSE(slow->IsChainInDepot());
		tail->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
	}
	slow->current_order.SetDepotOrderType({OrderDepotTypeFlag::PartOfOrders});
	slow->current_order.SetDepotActionType(ODATFB_NEAREST_DEPOT);
	CHECK_FALSE(CompleteBuriedRailDepotArrival(*slow, tile, level));
	slow->current_order.SetDepotActionType(ODATF_SERVICE_ONLY);
	slow->current_order.SetDepotOrderType({});

	if (through) {
		/* A route preview through this depot is insufficient without ownership. */
		REQUIRE(_underground_reservations.ReleaseThrough(slow->index, approach.size()));
		REQUIRE(_underground_reservations.Restore(slow->index, approach, 0, 1));
		CHECK_FALSE(CompleteBuriedRailDepotArrival(*slow, tile, level));
		CHECK(slow->breakdown_chance == 19);
		REQUIRE(_underground_reservations.ReleaseThrough(slow->index, approach.size()));
		auto disconnected = approach;
		disconnected.back().tile = TileXY(27, 25);
		REQUIRE(_underground_reservations.Restore(slow->index, disconnected, 0));
		CHECK_FALSE(CompleteBuriedRailDepotArrival(*slow, tile, level));
		CHECK(slow->breakdown_chance == 19);
		CHECK(HasDepotReservation(tile));
		REQUIRE(_underground_reservations.ReleaseThrough(slow->index, disconnected.size()));
		REQUIRE(_underground_reservations.Restore(slow->index, approach, 0));
	}
	REQUIRE(CompleteBuriedRailDepotArrival(*slow, tile, level));
	CHECK(slow->breakdown_chance == 0);
	CHECK(slow->date_of_last_service == EconTime::CurDate());
	CHECK(slow->date_of_last_service_newgrf == CalTime::CurDate());
	CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
	CHECK(HasDepotReservation(tile));
	slow->breakdown_chance = 17; // Detect a second call on the same game date.
	CHECK_FALSE(CompleteBuriedRailDepotArrival(*slow, tile, level));
	CHECK(slow->breakdown_chance == 17);
	CHECK(HasDepotReservation(tile));

	AutoRestoreBackup format(_savegame_format, std::string{"none"});
	AutoRestoreBackup cursor(_cursor.sprites, std::vector<CursorSprite>{{0, 0, 0, 0}});
	const auto snapshot_has_shelter_feature = [&] {
		auto snapshot = std::make_shared<CoupleSnapshotCapture>();
		REQUIRE(SaveWithFilter(snapshot, false, SMF_NET_SERVER) == SaveLoadResult::Ok);
		const std::string feature = "pxp_buried_depot_shelter";
		return std::search(snapshot->bytes.begin(), snapshot->bytes.end(), feature.begin(), feature.end()) != snapshot->bytes.end();
	};
	CHECK(snapshot_has_shelter_feature());
	for (Train *part : {slow, tail}) part->flags.Reset(VehicleRailFlag::ShelteredInBuriedDepot);
	CHECK_FALSE(snapshot_has_shelter_feature());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Buried workshop takes each vehicle at its centre and holds the speed limit", "[buried-depot-movement]")
{
	REQUIRE(_buried_tracks.empty());
	REQUIRE(_underground_reservations.Claims().empty());
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	const auto tile = TileXY(25, 25);
	const bool adjacent = GENERATE(false, true);
	const int16_t level = adjacent ? 0 : -2;
	const auto mouth = TileXY(24, 25);
	REQUIRE(_unfinished_portals.empty());
	auto *depot = Depot::Create(tile);
	depot->buried_level = level;
	Train *tail = MakeTrain();
	tail->owner = slow->owner;
	slow->SetNext(tail);
	auto cleanup = scope_guard([&] {
		if (auto it = _underground_reservations.Claims().find(slow->index); it != _underground_reservations.Claims().end()) {
			_underground_reservations.ReleaseThrough(slow->index, it->second.route.size());
		}
		_buried_tracks.clear();
		slow->SetNext(nullptr);
		delete depot;
		if (adjacent) _unfinished_portals.erase(mouth);
	});
	std::vector<UndergroundRouteStep> approach;
	for (uint x : {24, 25, 26}) {
		if (adjacent && x == 26) break;
		const TileIndex here = TileXY(x, 25);
		const auto label = FlattenNewGRFLabel(GetRailTypeInfo(RAILTYPE_RAIL)->label);
		auto &rail = _buried_tracks.emplace(std::pair{level, here}, BuriedTrack{here, level, label, static_cast<uint8_t>(TRACK_BIT_X), _current_company.base()}).first->second;
		if (here == tile) {
			rail.depot = depot->index.base();
			rail.depot_facing = DiagDirection::NE;
		}
		approach.push_back({here, TRACKDIR_X_SW, level, level});
	}
	if (adjacent) {
		SetTileHeight(TileXY(25, 25), 1);
		SetTileHeight(TileXY(25, 26), 1);
		SetTileOwner(mouth, _current_company);
		_unfinished_portals.emplace(mouth, _buried_tracks.at({level, mouth}).label);
		REQUIRE(IsBuriedPortal(approach.front()));
		REQUIRE_FALSE(IsBuriedPortalExit(approach.front()));
		REQUIRE(approach.back().Continues(approach.front()));
	}
	REQUIRE(_underground_reservations.Restore(slow->index, approach, 0));
	for (Train *part : {slow, tail}) {
		Place(part, 25, 25);
		part->direction = Direction::SW;
		part->z_pos = level * int(TILE_HEIGHT);
		part->vehstatus.Set(VehState::Hidden);
		part->flags.Set(VehicleRailFlag::OnBuriedTrack);
	}
	const int centre = slow->x_pos;
	if (!adjacent) {
		const int restored = GENERATE(0, 1, 2);
		if (restored == 1) // Cannot exit through the back wall.
		{
			slow->x_pos = centre + TILE_SIZE / 2 - 1;
			slow->cur_speed = 20;
			CHECK_FALSE(TrainController(slow, nullptr, false));
			CHECK(slow->x_pos == centre + TILE_SIZE / 2 - 1);
			CHECK(slow->cur_speed == 0);
			return;
		}
		if (restored == 2) // Cannot enter from the back.
		{
			_buried_tracks.at({level, tile}).depot_facing = DiagDirection::SW;
			slow->x_pos = centre - TILE_SIZE / 2 - 1;
			slow->tile = mouth;
			slow->cur_speed = 20;
			CHECK_FALSE(TrainController(slow, nullptr, false));
			CHECK(slow->x_pos == centre - TILE_SIZE / 2 - 1);
			CHECK(slow->cur_speed == 0);
			return;
		}
	}
	slow->x_pos--;
	const int spacing = slow->CalcNextVehicleOffset();
	tail->x_pos = slow->x_pos - spacing;
	slow->current_order.MakeGoToDepot(depot->index, {});
	slow->breakdown_chance = 19;
	slow->flags.Reset(VehicleRailFlag::ConsistSpeedReduction);
	REQUIRE(TrainController(slow, nullptr, false));
	REQUIRE(GetShelteredBuriedRailDepot(*slow) == depot);
	CHECK(slow->flags.Test(VehicleRailFlag::ConsistSpeedReduction));
	CHECK_FALSE(slow->flags.Test(VehicleRailFlag::OnBuriedTrack));
	CHECK(slow->x_pos == centre);
	CHECK(tail->x_pos == centre - spacing);
	CHECK_FALSE(CompleteBuriedRailDepotArrival(*slow, tile, level));
	CHECK(slow->breakdown_chance == 19);
	for (int i = 0; i < spacing; ++i) {
		REQUIRE(IsTrainOnBuriedRail(tail));
		REQUIRE(TrainController(tail, nullptr, false));
	}
	REQUIRE(GetShelteredBuriedRailDepot(*tail) == depot);
	REQUIRE(CompleteBuriedRailDepotArrival(*slow, tile, level));
	CHECK(slow->breakdown_chance == 0);
	CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Train stuck - a native structure signal wait does not lock a train inside the tunnel")
{
	AutoRestoreBackup<uint8_t> braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	AutoRestoreBackup<uint8_t> pbs_wait(_settings_game.pf.wait_for_pbs_path, 20);
	AutoRestoreBackup<bool> headless(_network_dedicated, true);

	const TileIndex entrance = TileXY(13, 10), exit = TileXY(15, 10);
	REQUIRE(Tunnel::CanAllocateItem());
	const auto *tunnel = Tunnel::Create(entrance, exit, 0, false);
	auto cleanup = scope_guard([] { _tunnel_pool.CleanPool(); });
	MakeRailTunnel(entrance, _current_company, tunnel->index, DiagDirection::SW, RAILTYPE_RAIL);
	MakeRailTunnel(exit, _current_company, tunnel->index, DiagDirection::NE, RAILTYPE_RAIL);
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeSignalSimulationExit(exit);

	Train *train = MakeTrain();
	train->SetFrontEngine();
	train->owner = _current_company;
	train->compatible_railtypes.Set(RAILTYPE_RAIL);
	train->railtypes.Set(RAILTYPE_RAIL);
	train->vcache.cached_max_speed = 120;
	train->gcache.cached_total_length = VEHICLE_LENGTH;
	train->gcache.cached_weight = 100;
	train->gcache.cached_power = 1000;
	train->gcache.cached_max_track_speed = 120;
	train->acceleration = 8;
	train->current_order.Free();
	train->tile = entrance;
	train->x_pos = TileX(entrance) * TILE_SIZE + 8;
	train->y_pos = TileY(entrance) * TILE_SIZE + 8;
	train->z_pos = 0;
	train->track = TRACK_BIT_WORMHOLE;
	train->direction = Direction::SW;
	train->vehstatus.Set(VehState::Hidden);
	train->cur_speed = 0;
	train->flags.Set(VehicleRailFlag::Stuck);
	UpdateVehicleTileHash(train, false);

	SECTION("Ordinary simulated signal wait") {
		REQUIRE(train->Tick());
		CHECK_FALSE(train->flags.Test(VehicleRailFlag::Stuck));
	}
	SECTION("A restriction is not a stale structure wait") {
		AutoRestoreBackup<uint8_t> backoff(_settings_game.pf.path_backoff_interval, 10);
		train->flags.Set(VehicleRailFlag::WaitingRestriction);
		REQUIRE(train->Tick());
		CHECK(train->flags.Test(VehicleRailFlag::WaitingRestriction));
		CHECK(train->flags.Test(VehicleRailFlag::Stuck));
		CHECK(train->cur_speed == 0);
	}
}

class BridgeDeckTrainFixture : public TrainDecoupleFixture {
protected:
	AutoRestoreBackup<CompanyID> current{_current_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<bool> headless{_network_dedicated, true};
	AutoRestoreBackup<bool> slopes{_settings_game.construction.build_on_slopes, true};
	AutoRestoreBackup<uint8_t> max_height{_settings_game.construction.max_bridge_height, uint8_t{16}};
	AutoRestoreBackup<uint16_t> max_length{_settings_game.construction.max_bridge_length, uint16_t{16}};
	AutoRestoreBackup<uint8_t> spread{_settings_game.station.station_spread, uint8_t{16}};
	AutoRestoreBackup<BridgeSpec> bridge_spec{_bridge[0], AutoRestoreBackupNoNewValueTag{}};

	TileIndex north{}, south{}, deck{};
	StationID station;

	BridgeDeckTrainFixture()
	{
		REQUIRE(Company::GetNumItems() == 0);
		REQUIRE(Station::GetNumItems() == 0);
		ResetVehicleHash();
		AllocateMap(64, 64);
		north = TileXY(10, 10);
		south = TileXY(17, 10);
		deck = TileXY(12, 10);
		if (GetRailTypeInfo(RAILTYPE_RAIL)->label.Empty()) ResetRailTypes();
		if (StationClass::GetClassCount() == 0) StationClass::Reset();
		Company *company = Company::Create();
		_current_company = _local_company = company->index;
		company->money = 1000000;
		company->clear_limit = 64U << 16;
		company->avail_railtypes.Set(RAILTYPE_RAIL);
		Town::Create(TileXY(32, 32));
		RebuildTownKdtree();
		RebuildStationKdtree();

		_bridge[0].avail_year = CalTime::MIN_YEAR;
		_bridge[0].min_length = 1;
		_bridge[0].max_length = 16;
		ClrBit(_bridge[0].ctrl_flags, BSCF_INVALID_PILLAR_FLAGS);
		std::ranges::fill(_bridge[0].pillar_flags, BPPF_ALL_CORNERS);
		for (TileIndex end : {north, south}) {
			for (TileIndex corner : TileArea(end, 2, 2)) SetTileHeight(corner, 1);
		}

		auto result = Command<Commands::BuildBridge>::Do(DoCommandFlag::Execute, south, north, TransportType::Rail, 0, RAILTYPE_RAIL, BuildBridgeFlags::None);
		CAPTURE(result.GetErrorMessage().base());
		REQUIRE(result.Succeeded());
		result = Command<Commands::BridgePlatform>::Do(DoCommandFlag::Execute, deck, 4, false, NEW_STATION, true, STAT_CLASS_DFLT, 0, 1);
		CAPTURE(result.GetErrorMessage().base());
		REQUIRE(result.Succeeded());
		const Station *platform = GetBridgePlatform(deck);
		REQUIRE(platform != nullptr);
		station = platform->index;
	}

	~BridgeDeckTrainFixture()
	{
		/* Don't leave bridge-centre updates pointing into the next fixture's map. */
		UpdateSignalsInBuffer();
		_vehicle_pool.CleanPool();
		ResetVehicleHash();
		_station_pool.CleanPool();
		_town_pool.CleanPool();
		RebuildStationKdtree();
		RebuildTownKdtree();
		_company_pool.CleanPool();
		ClearOrderDestinationRefcountMap();
		DeallocateMap();
	}

	Train *MakeBridgeCar(uint x)
	{
		Train *car = MakeTrain();
		car->SetFrontEngine();
		car->owner = _current_company;
		car->tile = north;
		car->track = TRACK_BIT_WORMHOLE;
		car->direction = Direction::E;
		car->x_pos = x * TILE_SIZE + 8;
		car->y_pos = TileY(deck) * TILE_SIZE + 8;
		car->z_pos = TILE_HEIGHT;
		return car;
	}
};

TEST_CASE_METHOD(BridgeDeckTrainFixture, "Bridge station - stop at the vehicle centre without a second prediction margin", "[deck-stop-fit]")
{
	const bool backwards = GENERATE(false, true);
	CAPTURE(backwards);
	Train *car = MakeBridgeCar(TileX(deck));
	car->direction = backwards ? Direction::SW : Direction::NE;
	car->vehicle_flags.Set(VehicleFlag::DrivingBackwards, backwards);
	car->gcache.cached_total_length = car->gcache.cached_veh_length = 2;
	car->gcache.cached_weight = 100;
	car->gcache.cached_power = 1000;
	car->gcache.cached_max_track_speed = 120;
	car->vcache.cached_max_speed = 120;
	car->tcache.cached_max_curve_speed = 120;
	car->current_order.MakeGoToStation(station);
	car->current_order.SetStopLocation(OrderStopLocation::FarEnd);
	car->orders = OrderList::Create(Order(car->current_order), car);
	car->primary_order = car->orders->index;
	car->cur_speed = 6;
	car->acceleration = 8;
	for (int tick = 0; tick < 128 && car->last_station_visited != station; ++tick) REQUIRE(car->Tick());
	REQUIRE(car->last_station_visited == station);
	CHECK(car->x_pos == int(TileX(deck) * TILE_SIZE) + (backwards ? 1 : 0));
	CHECK(TrainFitStation(car));
}

TEST_CASE_METHOD(BridgeDeckTrainFixture, "Train fit - a consist wholly on a bridge platform fits and reports the deck station")
{
	Train *head = MakeBridgeCar(12), *middle = MakeBridgeCar(13), *tail = MakeBridgeCar(14);
	head->SetNext(middle);
	middle->SetNext(tail);

	CHECK(TrainFitStation(head));
	CHECK(GetTrainCouplingStation(head) == station);
}

TEST_CASE_METHOD(BridgeDeckTrainFixture, "Train fit - a car beyond the bridge platform end does not fit")
{
	Train *head = MakeBridgeCar(12), *tail = MakeBridgeCar(16);
	head->SetNext(tail);

	CHECK_FALSE(TrainFitStation(head));
	CHECK(GetTrainCouplingStation(head) != station);
}

TEST_CASE_METHOD(BridgeDeckTrainFixture, "Train fit - a car outside the bridge wormhole does not fit")
{
	Train *head = MakeBridgeCar(12), *tail = MakeBridgeCar(13);
	tail->track = TRACK_BIT_X;
	head->SetNext(tail);

	CHECK_FALSE(TrainFitStation(head));
}

TEST_CASE_METHOD(BridgeDeckTrainFixture, "Train fit - a consist on the bridge ramp does not fit the deck station")
{
	Train *head = MakeBridgeCar(12), *tail = MakeBridgeCar(13);
	for (Train *car : {head, tail}) {
		car->x_pos = TileX(north) * TILE_SIZE + 8;
		car->y_pos = TileY(north) * TILE_SIZE + 8;
	}
	head->SetNext(tail);

	CHECK_FALSE(TrainFitStation(head));
}

TEST_CASE_METHOD(BuriedTrainMovementFixture, "A train that is told to turn round and stands astride a mouth goes on", "[underground-movement]")
{
	Train *middle = MakeTrain(), *rear = MakeTrain();
	for (Train *wagon : {middle, rear}) {
		wagon->ClearEngine();
		wagon->SetWagon();
		wagon->owner = moving->owner;
		wagon->direction = moving->direction;
		wagon->track = TRACK_BIT_X;
		wagon->tile = moving->tile;
		wagon->y_pos = moving->y_pos;
	}
	moving->SetNext(middle);
	middle->SetNext(rear);
	BindTrainPrimary(moving, moving);
	PlaceBuried(moving, 20, 12);
	middle->x_pos = moving->x_pos - VEHICLE_LENGTH;
	rear->x_pos = middle->x_pos - VEHICLE_LENGTH;
	for (Train *wagon : {middle, rear}) wagon->z_pos = moving->z_pos;
	rear->vehstatus.Set(VehState::Hidden);
	rear->flags.Set(VehicleRailFlag::OnBuriedTrack);

	/* The part in the middle is not inside. The train cannot turn there, and it does not wait there for ever either. */
	const Direction ahead = moving->GetMovingDirection();
	moving->flags.Set(VehicleRailFlag::Reversing);
	REQUIRE(CmdReverseTrainDirection(DoCommandFlag::Execute, moving->index, false).Succeeded());
	CHECK(moving->GetMovingDirection() == ahead);
	CHECK_FALSE(moving->flags.Test(VehicleRailFlag::Reversing));
}

/** A line with a passage below ground in it. A train stands before the passage and has booked its way through it, up to the end of the line. */
class PassageFixture : public AutomaticYieldFixture {
protected:
	static constexpr uint ROW = 20, IN = 10, OUT = 15, END = 40;

	PassageFixture()
	{
		for (uint x = 1; x <= END; ++x) if (x < IN || x > OUT) MakeRailNormal(TileXY(x, ROW), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		for (uint x = IN + 1; x <= OUT; ++x) for (uint y : {ROW, ROW + 1}) SetTileHeight(TileXY(x, y), 1);
		for (uint x : {IN, OUT}) _unfinished_portals.emplace(TileXY(x, ROW), 0);
		const auto passage = Passage();
		REQUIRE(IsBuriedPortal(passage.front()));
		REQUIRE_FALSE(IsBuriedPortalExit(passage.front()));
		REQUIRE(IsBuriedPortalExit(passage.back()));

		Place(slow, 5, ROW);
		for (uint x = 5; x <= END; ++x) if (x < IN || x > OUT) REQUIRE(TryReserveRailTrack(TileXY(x, ROW), TRACK_X));
		REQUIRE(_underground_reservations.Restore(slow->index, passage, 0));
		_underground_reservations.SetJoinedExit(slow->index, TileXY(OUT, ROW));
	}

	~PassageFixture() { _unfinished_portals.clear(); }

	/** The way below ground, from its entrance to its exit. */
	static std::vector<UndergroundRouteStep> Passage(uint to = OUT)
	{
		std::vector<UndergroundRouteStep> passage;
		for (uint x = IN; x <= to; ++x) passage.push_back({TileXY(x, ROW), TRACKDIR_X_SW, 0, 0});
		return passage;
	}

	/** The passage is booked only up to a signal in it, so it has no way out yet, and nothing behind it is the train's. */
	void BookUpToSignal()
	{
		REQUIRE(_underground_reservations.ReleaseThrough(slow->index, OUT - IN + 1));
		REQUIRE(_underground_reservations.Restore(slow->index, Passage(), 0, 3));
	}

	void GoBelow(Train *v, uint x)
	{
		this->Place(v, x, ROW);
		v->vehstatus.Set(VehState::Hidden);
		v->flags.Set(VehicleRailFlag::OnBuriedTrack);
	}

	/** How many pieces are booked between two tiles of the line. */
	static uint Booked(uint from, uint to)
	{
		uint n = 0;
		for (uint x = from; x <= to; ++x) if (GetReservedTrackbits(TileXY(x, ROW)) != TRACK_BIT_NONE) ++n;
		return n;
	}
};

TEST_CASE_METHOD(PassageFixture, "A train below the ground keeps its hands off the surface above the depot it came from")
{
	this->BookUpToSignal();
	this->GoBelow(slow, 12);
	slow->tile = TileXY(25, ROW);
	const uint booked = Booked(1, END);
	FreeTrainTrackReservation(slow);
	CHECK(Booked(1, END) == booked);
}
